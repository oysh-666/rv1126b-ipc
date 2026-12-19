/**
 * @file    frame_pool.h
 * @brief   帧池：生产者与消费者之间传递帧所有权的有界容器
 * @author  oysh
 * @date    2026-09-14
 *
 * 设计要点（为什么是这样）：
 *
 *   1. 【零拷贝】池不拥有数据，只是"缓冲所有权"的传递者。
 *      帧内存属于帧的提供者（如 V4L2 采集缓冲），通过 dma-buf fd
 *      交给下游（编码器 mpp_buffer_import）。1080p NV12 每帧 3.1MB，
 *      30fps 走 memcpy 就是 93MB/s；4K 更是 373MB/s —— A53 上既吃
 *      CPU 又和编码器抢 DDR 带宽。
 *
 *   2. 【槽位与来源解耦】槽位是通用容器，不绑定任何具体的缓冲编号。
 *      生产者投递时只需给出一个 u32_token（对 V4L2 而言是缓冲索引），
 *      池负责记住它，回收时原样带回。
 *      ★ 池【不认识】V4L2、不认识 dma-buf 的语义，只认识 frame_buf_t。
 *        因此本模块不 include 任何 HAL 头文件。
 *      ★ 为什么不能"槽位号 ≡ 缓冲索引"：【池容量 < 缓冲数】是零拷贝
 *        的前提（要给驱动留空缓冲），一旦两者绑定，多出来的那几号
 *        缓冲就永久没有槽位可用 —— 每帧都投递失败，变成固定丢帧率。
 *
 *   3. 【一步投递】只有 push 一个入口，没有 acquire/commit 两阶段。
 *      两阶段会引入一条容易写错的失败路径（commit 失败时若忘了
 *      release，槽位永久泄漏）。合并后该路径不存在。
 *
 *   4. 【回调后绑定】帧引用计数归零时，通过回收回调通知提供者
 *      "这块缓冲可以复用了"（V4L2 场景下即 QBUF）。
 *      回调用 frame_pool_set_recycle_cb() 绑定，不在 create 时要求 ——
 *      因为回调往往需要池本身作为上下文，在 create 时要回调会导致
 *      构造顺序成环（池等回调、回调等池）。
 *
 *   5. 【有界】池容量固定，满时 push 失败（非阻塞）。
 *      生产者应当【当场丢弃并立即回收】，而不是等待：
 *      等待会把"偶尔丢一帧"放大成"整条链路卡住"。
 *
 * 典型用法：
 *
 *   ── 接线（构造 → 绑定，两阶段）──
 *   pst_pool = frame_pool_create(6);
 *   frame_pool_set_recycle_cb(pst_pool, on_recycle, pst_cap);
 *   v4l2_capture_set_sink(pst_cap, on_frame_from_cam, pst_pool);
 *
 *   ── 生产者（在 sink 回调里，跑在采集线程上）──
 *   int32_t on_frame_from_cam(void *p_ctx, const v4l2_frame_t *pst_f)
 *   {
 *       frame_buf_t st_buf;
 *       // ... 从 pst_f 填 st_buf ...
 *       // 返回非 0 = 池满，采集层会当场归还缓冲
 *       return frame_pool_push(p_ctx, pst_f->u32_token, &st_buf,
 *                              pst_f->u64_pts_us);
 *   }
 *
 *   ── 消费者（编码线程）──
 *   pst_frame = frame_pool_wait(pst_pool, 200);
 *   if (NULL != pst_frame)
 *   {
 *       frame_get_buf(pst_frame, &st_buf);
 *       // ... mpp_buffer_import(st_buf.s32_dma_fd) + 编码 ...
 *       frame_pool_release(pst_pool, pst_frame);
 *   }
 *
 *   ── 回收（release 触发回调时，在消费者线程上）──
 *   void on_recycle(uint32_t u32_token, void *p_ctx)
 *   {
 *       v4l2_capture_release((v4l2_capture_t *)p_ctx, u32_token);
 *   }
 *
 * 返回值约定：
 *     0  = 成功
 *    -1  = 参数错误
 *    -2  = 系统调用失败（errno 由被调方保留）
 *    其他负数含义见各函数说明。
 */

#ifndef FRAME_POOL_H_
#define FRAME_POOL_H_

#include "lib/media/frame/frame.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 * 1. 常量
 * ================================================================ */

/** 池容量上限。超过此值已属异常配置，且每槽位都有锁与队列开销，
 *  加上限可让配置错误当场暴露，而不是变成无意义的内存占用 */
#define FRAME_POOL_CAPACITY_MAX (32)

/* ================================================================
 * 2. 类型定义
 * ================================================================ */

/** 帧句柄（不透明，完整定义在 frame_pool.c）*/
typedef struct frame_t frame_t;

/** 帧池句柄（不透明，完整定义在 frame_pool.c）*/
typedef struct frame_pool_t frame_pool_t;

/**
 * @brief   帧回收回调 —— 帧引用计数归零时由帧池调用
 * @param   u32_token  投递时传入的回收令牌，原样带回
 * @param   p_ctx      frame_pool_set_recycle_cb 时传入的上下文
 * @return  无
 * @note    ★ 在【最后释放该帧的那个线程】上下文执行，不是池的内部线程。
 *          因此帧池的锁在本函数执行时【已释放】。
 *          ★ 实现必须极短，且【不得再调用任何 frame_pool_* 函数】——
 *            一旦调用就可能与正在等待的生产者死锁。
 *          ★ 典型实现只有一行：v4l2_capture_release(pst_cap, u32_token)。
 */
typedef void (*frame_recycle_cb)(uint32_t u32_token, void *p_ctx);

/* ================================================================
 * 3. 生命周期
 * ================================================================ */

/**
 * @brief   创建帧池
 * @param   u32_capacity  槽位数量，须在 1~FRAME_POOL_CAPACITY_MAX 之间
 * @return  成功: 池指针（须由 frame_pool_destroy 释放）;
 *          失败: NULL（参数错误或内存不足）
 * @note    非阻塞。
 *          ★ 转移内存所有权：返回的指针由调用方持有并负责释放。
 *          ★ 不在此时要求提供回收回调：回调常需以本池为上下文（甚至
 *            需要采集实例），在 create 时提供会让构造顺序成环。
 *            用 frame_pool_set_recycle_cb() 后绑定。
 */
frame_pool_t *frame_pool_create(uint32_t u32_capacity);

/**
 * @brief   绑定帧回收回调
 * @param   pst_pool  帧池，不可为 NULL
 * @param   fn_cb     回收回调，不可为 NULL
 * @param   p_ctx     回传给 fn_cb 的上下文，可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。
 *          ★ 必须在首次 frame_pool_push() 之前调用。池内不记历史帧，
 *            中途更换回调会让"旧回调已发出的帧"在新回调里归还到
 *            错误的地方。
 *          ★ 本池不接管 fn_cb / p_ctx 的生命周期，二者须比池活得久。
 */
int32_t frame_pool_set_recycle_cb(frame_pool_t *pst_pool,
                                  frame_recycle_cb fn_cb, void *p_ctx);

/**
 * @brief   销毁帧池
 * @param   pst_pool  帧池，可为 NULL（此时直接返回）
 * @return  无
 * @note    ★ 阻塞调用。
 *          ★ 前置条件：所有帧已归还（无在飞行中的帧），且没有线程
 *            阻塞在 frame_pool_wait 上。调用方须先停止生产者与消费者。
 *          ★ 释放内存所有权：本函数返回后 pst_pool 即失效。
 *          ★ 不触碰 dma-buf：它属于底层采集缓冲，由 v4l2_device_close 释放。
 */
void frame_pool_destroy(frame_pool_t *pst_pool);

/* ================================================================
 * 4. 生产者接口
 * ================================================================ */

/**
 * @brief   投递一帧（一步完成，无两阶段）
 * @param   pst_pool     帧池，不可为 NULL
 * @param   u32_token    回收令牌，回收时原样带回（V4L2 场景填缓冲索引）
 * @param   pst_buf      帧描述，不可为 NULL。结构体内容会被【拷贝】，
 *                       调用方无需保持其生命周期
 * @param   u64_pts_us   时间戳（微秒），时钟域由提供者决定
 * @return  0:  成功。帧已被池接管，将来由消费者 release 触发回收
 *          -1: 参数错误，或池满（无空闲槽位）
 * @note    ★ 非阻塞：池满时立即返回 -1，绝不等待。
 *          生产者收到 -1 后应当【当场把缓冲归还提供者】（V4L2 场景下
 *          即 v4l2_capture_release），否则该缓冲永久泄漏。
 *          绕绝不能在这里等 —— 等待会让提供者缺空缓冲而停摘，
 *          把"偶尔丢一帧"放大成"整条链路卡住"。
 *          ★ 投递成功后引用计数为 1（池持有）；消费者取走后转由
 *            消费者持有。
 *          ★ 为何没有 acquire/commit 两步：两阶段会引入"commit 失败
 *            必须记得 release"这条易错路径，忘了就永久泄漏槽位。
 *            合并成一步后该路径不存在。
 */
int32_t frame_pool_push(frame_pool_t *pst_pool, uint32_t u32_token,
                        const frame_buf_t *pst_buf, uint64_t u64_pts_us);

/* ================================================================
 * 5. 消费者接口
 * ================================================================ */

/**
 * @brief   等待并取出一帧
 * @param   pst_pool        帧池，不可为 NULL
 * @param   s32_timeout_ms  <0: 无限等待; 0: 立即返回; >0: 最多等待毫秒数
 * @return  成功: 帧指针（须由 frame_pool_release 归还）;
 *          失败: NULL（参数错误，或超时）
 * @note    ★ 阻塞调用（s32_timeout_ms 不为 0 时）。
 *          ★ 支持多消费者：同一帧不会同时分发给两个消费者，
 *            但不同帧可被不同线程并行取走。
 */
frame_t *frame_pool_wait(frame_pool_t *pst_pool, int32_t s32_timeout_ms);

/**
 * @brief   增加帧引用计数
 * @param   pst_pool   帧池，不可为 NULL
 * @param   pst_frame  帧，不可为 NULL
 * @return  无
 * @note    非阻塞。用于多消费者共用一帧（如主码流 + 抓拍同时取当前帧）。
 *          每 addref 一次必须对应一次 release。
 */
void frame_pool_addref(frame_pool_t *pst_pool, frame_t *pst_frame);

/**
 * @brief   归还帧
 * @param   pst_pool   帧池，不可为 NULL
 * @param   pst_frame  帧，可为 NULL（此时直接返回）
 * @return  无
 * @note    非阻塞。引用计数归零时触发回收回调（在【本调用线程】执行），
 *          提供者据此把缓冲标记为可复用。
 *          ★ 归还后不得再访问该帧指针。
 *          ★ 未绑定回收回调时本函数仍正常递减计数，但帧内存不会被
 *            交还给提供者 —— 生产环境必须先调 set_recycle_cb。
 */
void frame_pool_release(frame_pool_t *pst_pool, frame_t *pst_frame);

/* ================================================================
 * 6. 帧访问接口（读取不加锁：帧被持有期间数据不变）
 * ================================================================ */

/**
 * @brief   读取帧描述
 * @param   pst_frame  帧，不可为 NULL
 * @param   pst_out    输出描述，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。只读操作，整体拷贝。
 *          ★ 拷贝出的是【描述】而非内存所有权：s32_dma_fd 仍是
 *            提供者的 fd，不可 close。
 */
int32_t frame_get_buf(const frame_t *pst_frame, frame_buf_t *pst_out);

/**
 * @brief   读取帧的回收令牌
 * @param   pst_frame   帧，不可为 NULL
 * @param   pu32_token  输出令牌，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。一般不需要单独取：归还由 frame_pool_release 负责。
 *          仅在需要把帧转交给别处跟踪时使用。
 */
int32_t frame_get_token(const frame_t *pst_frame, uint32_t *pu32_token);

/**
 * @brief   读取帧时间戳
 * @param   pst_frame  帧，不可为 NULL
 * @return  时间戳（微秒）；参数错误返回 0
 * @note    非阻塞。★ 时钟域由提供者决定（V4L2 的 rkisp 为 MONOTONIC，
 *          即开机以来），不是 Unix 时间戳。需要 wall clock 时由上层
 *          在启动时记录一次偏移量自行换算。
 */
uint64_t frame_get_pts_us(const frame_t *pst_frame);

/* ================================================================
 * 7. 统计
 * ================================================================ */

/**
 * @brief   帧池统计
 */
typedef struct
{
    uint64_t u64_pushed;        /**< 投递成功的帧总数 */
    uint64_t u64_popped;        /**< 被消费者取走的帧总数 */
    uint64_t u64_push_full;     /**< 因池满导致投递失败（丢帧）的次数 */
    uint64_t u64_recycled;      /**< 完整归还（引用计数归零）的帧总数 */
    uint32_t u32_in_flight;     /**< 当前在飞行中的帧数（已投递未完整归还）*/
    uint32_t u32_capacity;      /**< 池容量（槽位数）*/

    /* ---- 瞬时状态：看背压的直接指标 ----
     * ★ 恒等式（可用来自查池是否处于自洽状态）：
     *     u32_free_count = u32_capacity - u32_in_flight
     *     u32_ready_count <= u32_in_flight
     *   若前者不成立，说明槽位在链上丢了或重复挂了；
     *   若某个消费者长期 ready_count 满，说明它来不及取帧。*/
    uint32_t u32_free_count;    /**< 空闲槽位数（还能接收几帧）*/
    uint32_t u32_ready_count;   /**< 就绪队列深度（等消费者取走的帧数）*/
} frame_pool_stats_t;

/**
 * @brief   读取帧池统计
 * @param   pst_pool  帧池，不可为 NULL
 * @param   pst_out   输出统计，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。只读操作，不会重置计数器。
 */
int32_t frame_pool_get_stats(const frame_pool_t *pst_pool,
                             frame_pool_stats_t *pst_out);

#ifdef __cplusplus
}
#endif

#endif /* FRAME_POOL_H_ */
