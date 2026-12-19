/**
 * @file    wrtc_util.c
 * @brief   wrtc 模块的公共小工具（实现）
 * @author  oysh
 * @date    2026-11-01
 *
 * 设计理由见 wrtc_util.h。本文件重点记录**一个被修掉的真 bug**。
 */

#define _GNU_SOURCE

#include "lib/net/wrtc/wrtc_util.h"

#include <errno.h>
#include <time.h>

/* ============================ 单调时钟 ============================ */

uint64_t wrtc_now_ms(void)
{
    struct timespec st_ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);

    return ((uint64_t)st_ts.tv_sec * 1000u) +
           ((uint64_t)st_ts.tv_nsec / 1000000u);
}

uint64_t wrtc_now_us(void)
{
    struct timespec st_ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);

    return ((uint64_t)st_ts.tv_sec * 1000000u) +
           ((uint64_t)st_ts.tv_nsec / 1000u);
}

/* ============================ promise 等待 ============================ */

void wrtc_wait_init(wrtc_wait_t *pst_wait)
{
    pthread_condattr_t st_attr;

    if (NULL == pst_wait)
    {
        return;
    }

    /*
     * ★★★ 必须把条件变量的时钟设成 CLOCK_MONOTONIC。
     *
     *   `pthread_cond_timedwait()` **默认用 CLOCK_REALTIME**。
     *   板子没有 RTC，开机时间经常是 1970 或 2021，且 NTP 同步会让
     *   系统时间**跳变**。用 REALTIME 做超时有两个后果：
     *     · 时钟被往回调 → 超时被无限推迟（"3 秒超时"变成几分钟）
     *     · 时钟往后跳 → 超时立刻触发（正常流程被误判成超时）
     *
     *   而我们的 deadline 是用 `CLOCK_MONOTONIC`（`wrtc_now_ms`）算的。
     *   **两边时钟不一致，deadline 就毫无意义** —— 这正是原实现的问题之一。
     *
     * ⚠️ `pthread_condattr_setclock()` 不是 POSIX 全平台都支持
     *    （macOS 就没有）。本项目只跑 Linux/glibc，成立。
     */
    (void)pthread_condattr_init(&st_attr);
    (void)pthread_condattr_setclock(&st_attr, CLOCK_MONOTONIC);

    (void)pthread_mutex_init(&pst_wait->st_lock, NULL);
    (void)pthread_cond_init(&pst_wait->st_cond, &st_attr);

    (void)pthread_condattr_destroy(&st_attr);

    pst_wait->s32_done = 0;

    return;
}

void wrtc_wait_deinit(wrtc_wait_t *pst_wait)
{
    if (NULL == pst_wait)
    {
        return;
    }

    (void)pthread_cond_destroy(&pst_wait->st_cond);
    (void)pthread_mutex_destroy(&pst_wait->st_lock);

    return;
}

void wrtc_wait_signal(wrtc_wait_t *pst_wait)
{
    if (NULL == pst_wait)
    {
        return;
    }

    (void)pthread_mutex_lock(&pst_wait->st_lock);
    pst_wait->s32_done = 1;
    (void)pthread_cond_signal(&pst_wait->st_cond);
    (void)pthread_mutex_unlock(&pst_wait->st_lock);

    return;
}

/**
 * @brief   等 promise 完成（带超时）
 *
 * @par ★★★ 这里修了一个真 bug：3 秒超时实际会等「开机时长 + 3 秒」
 *
 * 原实现：
 *
 *     uint64_t u64_deadline = now_ms() + (uint64_t)s32_timeout_ms;
 *
 *     while (0 == pst_wait->s32_done)
 *     {
 *         clock_gettime(CLOCK_REALTIME, &st_ts);          // ← 当前**墙钟**
 *         st_ts.tv_sec  += (time_t)(u64_deadline / 1000u); // ← 加上**绝对**单调值
 *         st_ts.tv_nsec += ...;
 *         pthread_cond_timedwait(..., &st_ts);
 *     }
 *
 * 两个错误叠加：
 *
 * ### 错误 ①：把「绝对时刻」当成「相对时长」加到当前时间上
 *
 * `now_ms()` 返回的是**开机以来的毫秒数**（例如开机 2 小时 = 7,200,000）。
 * 于是 `u64_deadline` ≈ 7,200,000 + 3000 = 7,203,000 ms ≈ **7203 秒**。
 * 而代码拿「当前墙钟」再加 7203 秒 ⇒ 超时点变成「2 小时后 + 3 秒」。
 *
 * **实际后果**：`WRTC_PROMISE_TIMEOUT_MS = 3000` 的"3 秒超时"
 * 在开机 2 小时的板子上变成"等 2 小时"。
 *
 * 而这恰恰是注释里声称要防的灾难：
 *
 *     "没有超时就会永久占住 HTTP 连接线程（连接数涨满后服务卡死）"
 *
 * ⇒ **防护写了，但是坏的**。这比没写更危险 ——
 *   因为读代码的人看到"有超时"就不会再怀疑这里。
 *
 * ### 错误 ②：deadline 在循环**内部**重算
 *
 * 每轮 `pthread_cond_timedwait()` 返回（含**虚假唤醒**）后，
 * 下一轮又用"新的当前时间"重算 deadline ⇒ 超时被无限推迟。
 * 即使错误 ① 不存在，频繁的虚假唤醒也能让超时永不生效。
 *
 * @par 正确做法
 *   ① deadline **只在进入循环前算一次**；
 *   ② 全程只用 `CLOCK_MONOTONIC`（与 `wrtc_wait_init` 里给条件变量
 *      设的时钟一致）；
 *   ③ `timeout_ms <= 0` 时钳到 1ms —— `pthread_cond_timedwait` 收到
 *      **过去的时间**会立刻返回 ETIMEDOUT，这正是我们想要的；
 *      而若传"0 秒"进某些实现会被理解成"永久等待"，那才是灾难。
 */
int32_t wrtc_wait_finish(wrtc_wait_t *pst_wait, int32_t s32_timeout_ms)
{
    int32_t         s32_ret = 0;
    struct timespec st_deadline;

    if (NULL == pst_wait)
    {
        return -1;
    }

    /* ★ 钳位：0 或负数一律当成"1 毫秒后超时"。
     *   ⚠️ 不要直接把 0 传下去 —— 传入"过去时刻"虽然也会返回 ETIMEDOUT，
     *      但语义不明确；而传入**超大**值（比如负 int 转 uint64）会
     *      变成几百年后，那才是真的永不超时。*/
    if (s32_timeout_ms <= 0)
    {
        s32_timeout_ms = 1;
    }

    /* ★★ deadline 只算一次，在循环**外面**。
     *    循环内重算 = 每次虚假唤醒都把超时往后推。*/
    (void)clock_gettime(CLOCK_MONOTONIC, &st_deadline);
    st_deadline.tv_sec  += (time_t)(s32_timeout_ms / 1000);
    st_deadline.tv_nsec += (long)(s32_timeout_ms % 1000) * 1000000L;

    /* 进位（tv_nsec 必须 < 1e9，否则 EINVAL）*/
    if (st_deadline.tv_nsec >= 1000000000L)
    {
        st_deadline.tv_sec  += 1;
        st_deadline.tv_nsec -= 1000000000L;
    }

    (void)pthread_mutex_lock(&pst_wait->st_lock);
    while (0 == pst_wait->s32_done)
    {
        s32_ret = pthread_cond_timedwait(&pst_wait->st_cond, &pst_wait->st_lock,
                                         &st_deadline);
        if (0 != s32_ret)
        {
            /* ★ ETIMEDOUT 是正常的超时；其它 errno 也统一当失败返回，
             *   但把值传出去便于调用方/日志区分。*/
            s32_ret = (ETIMEDOUT == s32_ret) ? -1 : -2;
            break;
        }
    }
    (void)pthread_mutex_unlock(&pst_wait->st_lock);

    return s32_ret;
}
