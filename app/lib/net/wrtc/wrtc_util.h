/**
 * @file    wrtc_util.h
 * @brief   wrtc 模块的公共小工具：单调时钟 + promise 等待
 * @author  oysh
 * @date    2026-11-01
 *
 * @par 为什么单独成一个模块（而不是留在 wrtc_bridge.c 里 static）
 *
 * 拆 `wrtc_bridge.c` 时，`now_ms()` 和 `wait_*` 是**每个子模块都要用**的：
 *
 *     wrtc_stats.c    用 now_ms 算"对端静默多久"
 *     wrtc_session.c  用 now_ms 算会话存活时长
 *     wrtc_video.c    用 now_us 算 RTP lag
 *     wrtc_routes.c   用 wait_* 等 create-answer
 *     wrtc_audio.c    用 now_ms 做日志节流
 *
 * 它们原本是 `static`，所以**必须先非 static 化并集中一处**，
 * 否则每个子模块都要复制一份（然后各自漂移）。
 *
 * @par 为什么它是分层的最底层
 *
 * ```
 *   wrtc_util.h          ← 只依赖 pthread / time（本文件）
 *       ↑
 *   wrtc_internal.h      ← 依赖 util + GStreamer
 *       ↑
 *   wrtc_stats / session / video / audio / routes
 *       ↑
 *   wrtc_bridge.c        ← 对外接口
 * ```
 *
 * ★ 保持这条单向依赖是**拆分能成立的前提**：
 *   若 util 反过来依赖 wrtc 类型，分层就塌了，
 *   而且会形成 include 环。
 */

#ifndef WRTC_UTIL_H_
#define WRTC_UTIL_H_

#include <pthread.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================ 单调时钟 ============================ */

/**
 * @brief   单调时钟毫秒
 *
 * @note    ★★ 用 `CLOCK_MONOTONIC` 而不是 `CLOCK_REALTIME`（`time()`）：
 *            板子**没有 RTC**，开机时间经常是 1970 或 2021，
 *            而且 NTP 同步/手动改时间会让 `CLOCK_REALTIME` **跳变**。
 *            用它算"过了多久"会在时钟回拨时得到负数（转成 uint64 就是天文数字），
 *            于是"对端静默 15000ms 判死"变成"永远是活的"或"立刻判死"。
 *
 * @note    ⚠️ `CLOCK_MONOTONIC` **不包含系统休眠时间**（Linux 上其实是包含的，
 *            精确说是 CLOCK_MONOTONIC 在 suspen 期间停走，CLOCK_BOOTTIME 才含）。
 *            本项目板子不休眠，所以无影响。
 */
uint64_t wrtc_now_ms(void);

/** 单调时钟微秒（用途同 `wrtc_now_ms`，精度更高，用于 RTP lag 诊断）*/
uint64_t wrtc_now_us(void);

/* ============================ promise 等待 ============================ */

/**
 * @brief   一次"等 GStreamer promise 完成"的同步原语
 *
 * @par 为什么需要它（GStreamer 的 promise 是异步的）
 *
 * `create-answer` / `set-remote-description` / `get-stats` 这些信号
 * 都是"发出去 + 挂一个 GstPromise 回调"，回调在 **GStreamer 自己的线程**
 * 上执行。而我们是在 **HTTP 连接线程**里需要同步等结果。
 *
 * 所以需要：条件变量 + 完成标志 + **超时**。
 *
 * @note    ★★ 超时是硬要求，不是"以防万一"：
 *            若 GStreamer 因异常没回 promise，没有超时就会
 *            **永久占住一个 HTTP 连接线程**。24 个连接占满后
 *            整个 HTTP 服务卡死，而现象是"设备还在跑、但网页打不开"。
 *            这类"静默资源耗尽"极难查 ⇒ 在结构上设防。
 */
typedef struct
{
    pthread_mutex_t st_lock;
    pthread_cond_t  st_cond;
    int32_t         s32_done;       /**< 1 = 已收到信号 */
} wrtc_wait_t;

/** 初始化（必须先调用；不初始化就 wait 是未定义行为）*/
void wrtc_wait_init(wrtc_wait_t *pst_wait);

/** 销毁（允许未初始化就调用？**不允许** —— 请与 init 配对）*/
void wrtc_wait_deinit(wrtc_wait_t *pst_wait);

/**
 * @brief   标记完成并唤醒等待者（在 GStreamer 回调线程里调用）
 * @note    可在 `wrtc_wait_deinit()` 之后被调用吗？**不可以** ——
 *          若回调在 deinit 之后才到，那是调用方的生命周期错误。
 *          本项目的防护是：所有 promise 都在会话/桥的锁外等待，
 *          而回调的两个 user_data（`wrtc_wait_t*` / `wrtc_answer_ctx_t*`）
 *          都在**栈上**，且等待函数保证"要么收到信号、要么超时"之后
 *          才返回 ⇒ deinit 一定在所有回调结束之后。
 */
void wrtc_wait_signal(wrtc_wait_t *pst_wait);

/**
 * @brief   等 promise 完成
 *
 * @param   pst_wait        已 init 的等待对象
 * @param   s32_timeout_ms  超时（毫秒）。★ 传 <= 0 会被当成"立刻超时"
 *
 * @return   0  完成（收到了 signal）
 * @return  -1  超时
 *
 * @note    ★ 超时后**仍然**要求调用方正常走清理路径 ——
 *            因为 GStreamer 那边的 promise 可能晚一点才 resolve，
 *            此时回调会写 `wrtc_wait_t`（还存在），只是没人在等。
 *            `wrtc_wait_signal` 里加锁写 `s32_done` 是安全的。
 */
int32_t wrtc_wait_finish(wrtc_wait_t *pst_wait, int32_t s32_timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* WRTC_UTIL_H_ */
