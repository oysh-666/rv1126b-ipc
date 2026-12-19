/**
 * @file    enc_worker.h
 * @brief   编码工作单元：编码器 + 码流队列 + 线程 + 码率控制 + 统计
 * @author  oysh
 * @date    2026-10-06
 *
 * ================================================================
 * 为什么需要它
 * ================================================================
 *
 * 本模块从 media_pipeline.c 抽出。抽出的理由是【职责】而非行数：
 *
 *   原 media_pipeline.c 同时承担 7 种职责，"编排模块生命周期"
 *   只是其中之一。其中这一块属于"运行时"而非"接线"：
 *
 *     · 从帧池取帧 → 编码 → 推入队列的线程循环
 *     · 运行期改码率（原子中转 + 下限保护）
 *     · 单帧编码耗时直方图
 *     · 上述三者的线程生命周期
 *
 *   这些都是【一个编码通道自己的事】，与"哪个模块先创建"无关。
 *   留在编排层会导致：码率中转逻辑埋在 2600 行文件里无法单测。
 *
 * ★★ 抽出的同时保持一个关键属性：本模块【不认识】
 *    v4l2 / fanout / rtsp / recorder。它只知道：
 *      一个帧池、一个编码器、一个码流队列
 *    所以它可以被单测直接驱动（给假帧池 + 假 encoder 即可）。
 *
 * ================================================================
 * 双通道（主/子）语义
 * ================================================================
 *
 * 本模块被实例化两次，靠 en_controllable 区分角色：
 *
 *   ┌────────────┬──────────────┬─────────────────────────────┐
 *   │            │ 主通道        │ 子通道                       │
 *   ├────────────┼──────────────┼─────────────────────────────┤
 *   │ 消费者     │ RTSP + 录像   │ 仅 WebRTC                    │
 *   │ 码率       │ 固定          │ GCC 动态调                   │
 *   │ controllable│ 0            │ 1                            │
 *   │ 池槽位     │ 深（质量底线） │ 浅（可丢，见 fanout 配置）    │
 *   └────────────┴──────────────┴─────────────────────────────┘
 *
 * ★★ 为什么必须分两路（本模块存在的根本理由）：
 *
 *   单编码器时，GCC 拥塞 → set_bps(低) → 编码器降质，
 *   这个降质会【同时】作用到 RTSP 与录像 ——
 *   而录像（尤其事件录像）是安防产品的核心证据，
 *   它的画质绝不该被网络状况绑架（局域网的 RTSP 客户端明明不拥塞）。
 *
 *   解法不是调参数，而是给 WebRTC 一路【独立编码器】。
 *   en_controllable = 0 是硬约束：主通道的码率是产品契约的一部分，
 *   即使有人误置了 pending 值，编码线程也会拒绝（见 .c 实现）。
 *
 * ================================================================
 * 与调用方的契约
 * ================================================================
 *
 * @code
 *   // 创建（不建线程）
 *   enc_worker_t *w = enc_worker_create(&cfg);
 *
 *   // 起线程（此时才会真正从 pool 取帧）
 *   enc_worker_start(w);
 *
 *   // 运行期改码率（线程安全，非阻塞）—— 只有 controllable 的通道接受
 *   enc_worker_request_bps(w, 800000u);
 *
 *   // 观测
 *   enc_worker_get_stats(w, &st_stats);
 *   enc_worker_log_stats(w);
 *
 *   // 停止（join）与销毁
 *   enc_worker_stop(w);
 *   enc_worker_destroy(w);
 * @endcode
 *
 * @par ★ 与 fanout / encoder 的所有权关系
 *      本模块**不拥有**帧池与编码器：
 *        · 帧池由 frame_fanout 拥有（fanout 管回收）
 *        · 编码器由本模块**不**负责 destroy —— 见 enc_worker_create
 *          的参数说明（调用方保留所有权，便于共享/替换）
 *      本模块**拥有**：线程、直方图、码率状态、队列指针（不拥有队列本体）。
 */

#ifndef ENC_WORKER_H_
#define ENC_WORKER_H_

#include <stdint.h>

#include "lib/media/frame/frame_pool.h"
#include "lib/media/stream/stream_queue.h"
#include "lib/codec/video/video_encoder.h"

#ifdef __cplusplus
extern "C"
{
#endif

/** 通道名长度上限（"enc_main" / "enc_sub" 足够）*/
#define ENC_WORKER_NAME_MAX     (16u)

/** 单帧编码耗时直方图的桶数 */
#define ENC_WORKER_HIST_BUCKETS (12u)

typedef struct enc_worker_t enc_worker_t;

/**
 * @brief   创建工作单元
 * @param   pst_cfg  配置，不可为 NULL
 * @return  成功: 句柄（须由 enc_worker_destroy 释放）; 失败: NULL
 * @note    非阻塞。**不创建线程**（见 enc_worker_start）。
 *          ★ 失败时内部已回滚，调用方无需清理。
 *
 * @par 配置项
 *      @code
 *      typedef struct {
 *          frame_pool_t    *pst_pool;       // 从哪取帧（不转移所有权）
 *          video_encoder_t *pst_encoder;    // 用哪个编码器（不转移所有权）
 *          stream_queue_t  *pst_queue;      // 编码结果推给谁
 *          const char      *str_name;       // 线程名/日志前缀
 *          uint32_t         u32_bps;        // 初始目标码率（bps，>0）
 *          int32_t          s32_controllable; // 是否允许运行期改码率
 *          uint32_t         u32_bps_min;    // 码率下限；0 = 不限
 *          int32_t          s32_record_pipeline_stats; // 是否打延迟点
 *      } enc_worker_cfg_t;
 *      @endcode
 */
typedef struct
{
    frame_pool_t    *pst_pool;
    video_encoder_t *pst_encoder;
    stream_queue_t  *pst_queue;
    const char      *str_name;
    uint32_t         u32_bps;
    int32_t          s32_controllable;
    uint32_t         u32_bps_min;
    int32_t          s32_record_pipeline_stats;
} enc_worker_cfg_t;

/**
 * @brief   创建工作单元
 * @param   pst_cfg  配置，不可为 NULL；其成员须全部有效
 * @return  成功: 句柄; 失败: NULL（已打日志）
 * @note    非阻塞。不转移任何入参的所有权（本模块只持有指针）。
 *          ★ pst_cfg->str_name 会被拷贝，调用方无需保持其生命周期。
 *          ★ 不创建线程 —— 由 enc_worker_start 创建，这样调用方
 *            可以在起线程前把后续依赖都准备好。
 */
enc_worker_t *enc_worker_create(const enc_worker_cfg_t *pst_cfg);

/**
 * @brief   销毁工作单元
 * @param   pst_worker  句柄，可为 NULL（此时直接返回）
 * @note    ★ 前置条件：已 stop（未 stop 时内部会先 stop）。
 *          ★ 不销毁帧池 / 编码器 / 队列 —— 它们不属于本模块
 *            （见头文件顶部的所有权说明）。
 */
void enc_worker_destroy(enc_worker_t *pst_worker);

/**
 * @brief   启动编码线程
 * @param   pst_worker  句柄，不可为 NULL
 * @return  0: 成功（含"已在运行"，幂等）; -1: 参数错误; -2: 线程创建失败
 * @note    非阻塞。线程起来后即开始从帧池取帧编码。
 */
int32_t enc_worker_start(enc_worker_t *pst_worker);

/**
 * @brief   停止编码线程并 join
 * @param   pst_worker  句柄，可为 NULL（此时直接返回）
 * @return  0: 成功（幂等）
 * @note    阻塞，最坏等待一个取帧超时周期（200ms）。
 */
int32_t enc_worker_stop(enc_worker_t *pst_worker);

/**
 * @brief   请求修改码率（线程安全、非阻塞）
 * @param   pst_worker  句柄，不可为 NULL
 * @param   u32_bps     目标码率（bps，须 > 0）
 * @return  0:  已受理（下一帧之间的空隙生效）
 *          -1:  参数错误
 *          -2:  本通道不允许运行期改码率（controllable == 0）
 *          -3:  低于 u32_bps_min，已拒绝
 * @note    ★★ 主通道（controllable == 0）永远返回 -2 ——
 *            这是"网络拥塞不影响录像画质"的硬保证，不是建议。
 *
 *          ★ 为什么只置标志而不直接改编码器：
 *            video_encoder_set_bps() 会重建码率控制状态、可能触发 IDR，
 *            是重操作。GCC 的调用点在收包线程里，在那里做会阻塞
 *            TWCC 反馈 → BWE 反应变慢 → 反而加剧拥塞（恶性循环）。
 *            所以真正的 set_bps 由编码线程在两帧之间执行。
 *
 *          ★ 顺序：先存值再置标志 —— 反过来会让线程读到旧值。
 */
int32_t enc_worker_request_bps(enc_worker_t *pst_worker, uint32_t u32_bps);

/**
 * @brief   请求插入一个关键帧（IDR）（线程安全、非阻塞）
 *
 * @param   pst_worker  句柄，不可为 NULL
 * @return  0: 已受理（由编码线程在两帧之间插入）; -1: 参数错误
 *
 * @par 典型调用方
 * WebRTC 收到对端 PLI/FIR 时 —— 浏览器缺参考帧，不给 IDR 就只能等
 * 自然 GOP 边界（本项目 ≈ 1 秒），画面会冻结到那个时候。
 *
 * @par ★ 为什么只置标志、不当场调编码器
 * 当场调等于在**别人的线程**里插入关键帧，可能打断正在打包的那一帧
 * （时间戳/序号错乱），而且 `request_idr` 内部要跟 MPP 交互。
 * 置标志后由编码线程在两帧之间的空隙执行，是唯一安全的插入点。
 *
 * @par ★ 与 `enc_worker_request_bps` 的区别
 * 那个会拒绝主通道（`controllable == 0`），因为码率是录像画质的契约；
 * 这个**不拒绝** —— 多一个关键帧是无害的，与画质无关。
 */
int32_t enc_worker_request_idr(enc_worker_t *pst_worker);

/**
 * @brief   当前目标码率（bps）
 * @param   pst_worker  句柄，不可为 NULL
 * @return  码率；参数非法时返回 0
 * @note    ★ 这是"已生效"的值，不是 pending 值 ——
 *            用于验证码率变更是否真的落到了编码器上。
 */
uint32_t enc_worker_get_bps(const enc_worker_t *pst_worker);

/** 工作单元统计 */
typedef struct
{
    uint64_t u64_encode_frames;     /**< 成功送入编码器的帧数 */
    uint64_t u64_encode_failures;   /**< 编码失败次数 */
    uint64_t u64_wait_timeout;      /**< 取帧超时次数（空转）*/
    uint32_t u32_bps;               /**< 当前生效码率 */
    uint64_t u64_last_pts_us;       /**< 最近一帧的 PTS（判断是否在跑）*/

    /* ---- 单帧编码耗时直方图 ---- */
    uint64_t u64_hist_count;        /**< 采样总数 */
    uint64_t u64_hist_total_ns;     /**< 累计耗时（算平均用）*/
    uint64_t u64_hist_max_ns;       /**< 最大单帧耗时 */
    uint64_t au64_hist[ENC_WORKER_HIST_BUCKETS]; /**< 各区间计数 */
} enc_worker_stats_t;

/**
 * @brief   读取统计快照
 * @param   pst_worker  句柄，不可为 NULL
 * @param   pst_out     输出，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。读的是瞬态值，不保证与直方图完全同刻。
 */
int32_t enc_worker_get_stats(const enc_worker_t *pst_worker,
                             enc_worker_stats_t *pst_out);

/**
 * @brief   打印日志（一行摘要 + 直方图）
 * @param   pst_worker  句柄，可为 NULL（此时只打一行提示）
 * @note    ★ 排障要点：
 *            · u64_wait_timeout 高而 u64_hist_count 低
 *              → 编码线程在空转等帧，瓶颈不在编码，而在上游
 *            · 直方图出现长尾（如 p99 到 60ms）
 *              → 即使平均只有 15ms，每秒仍会有若干帧超时，
 *                在帧池里造成周期性积压
 */
void enc_worker_log_stats(const enc_worker_t *pst_worker);

/**
 * @brief   直方图分桶上界（毫秒），供日志格式化复用
 * @note    ★ 导出是为了让 media_pipeline 的汇总日志与这里保持一致 ——
 *            两处各写一份桶边界迟早会不一致。
 */
const uint32_t *enc_worker_get_hist_buckets(void);

#ifdef __cplusplus
}
#endif

#endif /* ENC_WORKER_H_ */
