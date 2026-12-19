/**
 * @file    rtp_twcc_counter.c
 * @brief   线程安全的 transport-cc 序号分配器实现 —— 关卡 10
 * @author  oysh
 * @date    2026-09-21
 *
 * 设计理由全在头文件里（尤其是"为什么必须原子分配而不是读+递增"）。
 * 本文件只有几行实现 —— 这正是把复杂度集中到接口语义的好处。
 */

#include "lib/net/rtp/rtp_twcc_counter.h"

#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>

/* ============================ 实现 ============================ */

int32_t rtp_twcc_counter_init(rtp_twcc_counter_t *pst_counter, uint16_t u16_seed)
{
    if (NULL == pst_counter)
    {
        return -1;
    }

    pst_counter->u16_next = u16_seed;

    if (0 != pthread_mutex_init(&pst_counter->st_lock, NULL))
    {
        return -1;
    }

    return 0;
}

uint16_t rtp_twcc_counter_alloc(rtp_twcc_counter_t *pst_counter)
{
    uint16_t u16_got;

    if (NULL == pst_counter)
    {
        /* ⚠️ 返回 0 而不是崩溃 —— 与项目其他模块的"NULL 安全"惯例一致。
         *    调用方会把 0 填进包头，浏览器侧表现为"twcc 序号异常"，
         *    比段错误好定位得多。
         *    ★ 但这是**错误路径**，正常不该发生（构造时就绑定了计数器）。*/
        return 0u;
    }

    (void)pthread_mutex_lock(&pst_counter->st_lock);

    u16_got = pst_counter->u16_next;
    pst_counter->u16_next++;    /* ★ 16 位无符号自然回绕（65535 → 0）*/

    (void)pthread_mutex_unlock(&pst_counter->st_lock);

    return u16_got;
}

uint16_t rtp_twcc_counter_peek(const rtp_twcc_counter_t *pst_counter)
{
    uint16_t u16_val;

    if (NULL == pst_counter)
    {
        return 0u;
    }

    /* ⚠️ 这里要读 const 指针下的锁 —— 加锁本身不改数据，安全
     *   （与 webrtc_session_get_state 里转换掉 const 是同样的做法）。*/
    (void)pthread_mutex_lock((pthread_mutex_t *)&pst_counter->st_lock);
    u16_val = pst_counter->u16_next;
    (void)pthread_mutex_unlock((pthread_mutex_t *)&pst_counter->st_lock);

    return u16_val;
}

void rtp_twcc_counter_destroy(rtp_twcc_counter_t *pst_counter)
{
    if (NULL == pst_counter)
    {
        return;
    }

    (void)pthread_mutex_destroy(&pst_counter->st_lock);
}

uint32_t rtp_twcc_counter_random_seed(void)
{
    uint32_t u32_rand = 0u;

    /* ★ 优先真熵 —— 见头文件里"视频侧踩过的坑"的说明 */
    if (4u == (uint32_t)syscall(SYS_getrandom, &u32_rand, sizeof(u32_rand), 0u))
    {
        return u32_rand;
    }

    /* ---- 退路：时钟 + pid 混合 ----
     * ⚠️ 明确标注这是退路：它不是强随机，
     *    但至少"两次启动不同"，比固定值好得多。*/
    {
        struct timespec st_ts;

        (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);
        u32_rand = (uint32_t)((uint64_t)st_ts.tv_sec * 1000000007ULL +
                              (uint64_t)st_ts.tv_nsec) ^
                   (uint32_t)((uint64_t)getpid() * 2654435761ULL);
    }

    return u32_rand;
}
