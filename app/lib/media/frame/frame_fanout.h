/**
 * @file    frame_fanout.h
 * @brief   帧分发器：把一路 NV12 帧分发给多路独立消费者
 * @author  oysh
 * @date    2026-09-18
 *
 * ================================================================
 * 为什么需要它
 * ================================================================
 *
 * frame_pool 是【竞争】语义：wait 会把帧从就绪链取下，
 * 一帧只能被一个消费者拿到。这对"只有编码器一个消费者"是够的，
 * 但一旦加入移动侦测、抓拍、子码流，它们就会和编码线程抢帧 ——
 * 抢输的那一方要么丢帧、要么帧率抖动。
 *
 * 而 frame_pool 恰好是【广播】语义（滑动窗口 + refs，get 不移除帧），
 * 所以 H.264 码流侧天然支持多消费者。本模块补上 NV12 侧的广播能力。
 *
 * ================================================================
 * 做法：每路消费者一个独立帧池
 * ================================================================
 *
 *   V4L2 capture ──push──> frame_fanout ──┬──> pool[0] ──wait──> 编码线程
 *                                         ├──> pool[1] ──wait──> 侦测线程
 *                                         └──> pool[n] ──wait──> ...
 *                          (token 引用计数归零 → v4l2_capture_release)
 *
 * ★ 为什么不是"一个池 + 多读者游标"：
 *   那需要 per-reader 游标、窗口驱逐、慢读者强制跳帧等一整套机制，
 *   要改 frame_pool 的核心语义（55 项断言的代码）。
 *   而"每路一个池"复用了 frame_pool 已有的引用计数与回收回调 ——
 *   frame_pool 一行都不用改，风险低得多。
 *
 * ★ 为什么帧池数 != 消费者线程数也没问题：
 *   每路池有独立锁与条件变量，各消费者互不干扰；
 *   慢的那一路自己池满丢帧（计数在 stats 里可见），
 *   不会拖慢快的那一路。
 *
 * ★ 上游缓冲的生命周期：
 *   V4L2 的一个缓冲（token）被 push 到 N 路池后，
 *   要等【所有 N 路都归还】才 release 回驱动。
 *   本模块按 token 记一个引用计数（数组长度由 create 时传入的
 *   上游缓冲数决定，不是写死的常量），归零时调用上游回收回调。
 *
 * ★ push 契约（只有一条路径，无二义）：
 *   只要参数合法，push 就【接管】该帧 —— 要么投给了各路
 *   （将来由它们归还触发回调），要么当场归还。上游唯一要做的
 *   事就是等回收回调。因此不会出现"有时要自己归还、有时不要"
 *   这种容易写错的契约。
 *
 * ★ 上限与安全性：
 *   任一路池满时该路丢帧（不会阻塞），所以某一路最多占用
 *   "该路池容量" 个 V4L2 缓冲 —— 即慢消费者最多拖走这么多个，
 *   剩余缓冲仍可供采集使用，不会把整条链路饿死。
 */

#ifndef FRAME_FANOUT_H_
#define FRAME_FANOUT_H_

#include "lib/media/frame/frame.h"
#include "lib/media/frame/frame_pool.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 * 1. 常量
 * ================================================================ */

/** 令牌数上限（> 此值说明上游缓冲配置异常，拒绝创建以尽早暴露）*/
#define FRAME_FANOUT_TOKEN_SLOTS_MAX  (64u)

/** 最大消费者路数。当前规划：编码、移动侦测、抓拍、子码流 */
#define FRAME_FANOUT_SINK_MAX       (4u)

/** 路名长度上限（含 '\0'）*/
#define FRAME_FANOUT_NAME_MAX       (16u)

/* ================================================================
 * 2. 类型定义
 * ================================================================ */

/** 分发器句柄（不透明，完整定义在 frame_fanout.c）*/
typedef struct frame_fanout_t frame_fanout_t;

/**
 * @brief   单路消费者配置
 */
typedef struct
{
    /** 路名，仅用于日志与统计（如 "encoder" / "motion"）*/
    char     str_name[FRAME_FANOUT_NAME_MAX];

    /**
     * 该路帧池的槽位数，1 ~ FRAME_POOL_CAPACITY_MAX。
     *
     * ★ 取值权衡：既决定该路"能看到多少历史帧"，也决定
     *   该路最多能占住多少个上游缓冲。
     *   - 全速消费者（编码）给 4~6：够吸收抖动，又不会让上游
     *     因缓冲被占而丢帧。
     *   - 低频消费者（移动侦测）给 2~3 即可：慢的那一路
     *     池满时自己丢帧（计入 stats），不拖累其它路。
     */
    uint32_t u32_pool_slots;
} frame_fanout_sink_config_t;

/**
 * @brief   分发器统计
 */
typedef struct
{
    uint64_t u64_pushed;        /**< 上游投递的总帧数 */
    uint64_t u64_no_sink;       /**< 无任何一路接收而当场归还的次数 */
    uint64_t u64_recycled;      /**< 所有路归还完毕、交还上游的总次数 */

    /* ---- 逐路统计 ---- */
    uint32_t u32_sink_count;                                /**< 实际路数 */
    uint64_t au64_sink_delivered[FRAME_FANOUT_SINK_MAX];    /**< 该路接收帧数 */
    uint64_t au64_sink_dropped[FRAME_FANOUT_SINK_MAX];      /**< 该路池满丢弃帧数 */
} frame_fanout_stats_t;

/* ================================================================
 * 3. 生命周期
 * ================================================================ */

/**
 * @brief   创建分发器
 * @param   u32_token_slots  上游令牌的取值范围（即上游缓冲数），须 > 0 且
 *                           不超过 FRAME_FANOUT_TOKEN_SLOTS_MAX。
 * @return  成功: 句柄（须由 frame_fanout_destroy 释放）; 失败: NULL
 * @note    非阻塞。创建时还没有任何一路，用 frame_fanout_add_sink 添加。
 *          ★ 为什么需要这个参数：本模块要按令牌记"还有几路持有"，
 *            那就必须知道令牌的取值范围。它是【上游的属性】
 *            （V4L2 场景下即设备申请了多少个缓冲），不该由本模块
 *            猜一个常量 —— 猜小了会拦掉未来更大的缓冲数，
 *            猜大了是死内存，且写死的常量会把"令牌是小整数"
 *            这个 V4L2 专属假设泄漏到通用层。
 *          ★ 变更上游缓冲数需要重建分发器（运行期不变）。
 */
frame_fanout_t *frame_fanout_create(uint32_t u32_token_slots);

/**
 * @brief   添加一路消费者（内部会建一个独立帧池）
 * @param   pst_fanout  分发器，不可为 NULL
 * @param   pst_config  该路配置，不可为 NULL
 * @return  >=0: 该路的索引（后续用 frame_fanout_get_pool 取池）
 *          -1:  参数错误
 *          -2:  路数已达 FRAME_FANOUT_SINK_MAX
 *          -3:  帧池创建失败
 * @note    ★ 必须在【第一次 push 之前】全部添加完毕。
 *          中途加路会让已经投递的帧没有对应的池，token 引用计数错乱。
 *          ★ 本函数会把该路的帧池回收回调绑到分发器，
 *            调用方不要再自行 set_recycle_cb。
 */
int32_t frame_fanout_add_sink(frame_fanout_t *pst_fanout,
                              const frame_fanout_sink_config_t *pst_config);

/**
 * @brief   取某一路的帧池（消费者拿它去 frame_pool_wait）
 * @param   pst_fanout    分发器，不可为 NULL
 * @param   u32_sink_index 路索引，来自 add_sink 的返回值
 * @return  帧池指针；索引非法返回 NULL
 * @note    非阻塞。★ 返回的池归分发器所有，调用方【不要】销毁它。
 */
frame_pool_t *frame_fanout_get_pool(const frame_fanout_t *pst_fanout,
                                    uint32_t u32_sink_index);

/**
 * @brief   取路数
 * @param   pst_fanout  分发器，可为 NULL（返回 0）
 * @return  已添加的路数
 */
uint32_t frame_fanout_get_sink_count(const frame_fanout_t *pst_fanout);

/**
 * @brief   绑定上游回收回调（V4L2 场景下即 v4l2_capture_release 的包装）
 * @param   pst_fanout  分发器，不可为 NULL
 * @param   fn_cb       回收回调，不可为 NULL
 * @param   p_context   回传给 fn_cb 的上下文
 * @return  0: 成功; -1: 参数错误
 * @note    ★ 必须在【第一次 push 之前】调用，理由同 frame_pool：
 *            中途更换会让"旧回调已发出的帧"归还到错误的地方。
 */
int32_t frame_fanout_set_recycle_cb(frame_fanout_t *pst_fanout,
                                    frame_recycle_cb fn_cb, void *p_context);

/**
 * @brief   销毁分发器（含其拥有的全部帧池）
 * @param   pst_fanout  分发器，可为 NULL（此时直接返回）
 * @note    ★ 前置条件：所有消费者线程已停止，且上游已停止 push。
 *          ★ 若销毁时仍有未归还的帧，会打日志 —— 那说明有消费者
 *            拿了帧没归还（上游缓冲泄漏）。
 */
void frame_fanout_destroy(frame_fanout_t *pst_fanout);

/* ================================================================
 * 4. 生产者接口
 * ================================================================ */

/**
 * @brief   把一帧分发给所有路（供采集 sink 调用）
 * @param   pst_fanout  分发器，不可为 NULL
 * @param   u32_token   上游回收令牌（V4L2 场景下是缓冲索引）
 * @param   pst_buf     帧描述，不可为 NULL（内容会被各池拷贝）
 * @param   u64_pts_us  时间戳（微秒）
 * @return  0:  已接管该帧（投给了各路，或当场归还了）
 *          -1:  参数错误，或令牌超出 create 时声明的范围
 * @note    ★ 非阻塞：某一路池满时该路丢帧，不影响其它路。
 *          ★ 契约只有一条：返回 0 时上游【什么都不用做】，
 *            等回收回调即可（回调保证恰好触发一次）。
 *            返回 -1 仅限令牌越界这种配置错，那时无法登记引用，
 *            上游需自行归还。
 *          ★ 在【采集线程】上下文执行，内部只有两次短临界区，
 *            不等待任何消费者。
 */
int32_t frame_fanout_push(frame_fanout_t *pst_fanout, uint32_t u32_token,
                          const frame_buf_t *pst_buf, uint64_t u64_pts_us);

/* ================================================================
 * 5. 统计
 * ================================================================ */

/**
 * @brief   读取分发器统计
 * @param   pst_fanout  分发器，不可为 NULL
 * @param   pst_out     输出统计，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。只读，不重置。
 */
int32_t frame_fanout_get_stats(const frame_fanout_t *pst_fanout,
                               frame_fanout_stats_t *pst_out);

#ifdef __cplusplus
}
#endif

#endif /* FRAME_FANOUT_H_ */
