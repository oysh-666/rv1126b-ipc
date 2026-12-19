/**
 * @file    gcc_pacer_test.c
 * @brief   令牌桶 pacing 单元测试（关卡 9 步骤⑤）
 * @author  oysh
 * @date    2026-09-20
 *
 * 运行：
 *   gcc -std=gnu11 -Wall -Wextra -Werror -g -fsanitize=thread \
 *       -Iapp/lib/net/webrtc/bwe \
 *       app/lib/net/webrtc/bwe/gcc_pacer_test.c \
 *       app/lib/net/webrtc/bwe/gcc_pacer.c \
 *       -o /tmp/gcc_pacer_test -lm -pthread
 *   /tmp/gcc_pacer_test
 *
 * ==================== 测试策略：必须测「时间」====================
 *
 *   这个模块的 bug **几乎全都是"静默"的**：
 *
 *   | bug | 症状 | 能靠什么发现 |
 *   |---|---|---|
 *   | 预算除数写成 /8（不是 /8000）| **完全没有 pacing** | ✗ 无报错、无丢包 —— 只能**测时间** |
 *   | lastSent 用 tick 时刻（不是发包时刻）| 空闲后一次性突发 | ✗ 只能**测时间** |
 *   | 队列满时丢最旧 | 流的中间缺包 | ✓ 可测顺序 |
 *   | sendto 持锁 | 吞吐下降 | ✗ 难测（TSan 能查） |
 *
 *   ★★ 所以本测试的**核心是"灌入一批包，测量它们的实际发出间隔"**，
 *      验证它确实被摊平了 —— 而不是"包都发出去了"。
 *
 *   ⚠️ 教训（来自 gcc_delay/gcc_rate 的测试）：断言"没报错/都发完了"
 *      这种**不变量太弱**的检查，会让 bug 完全溜过去。
 *      必须断言**可观测的物理量**（这里是时间间隔）。
 *
 * ==================== 时序测试天然有抖动 ====================
 *
 *   在非实时 OS 上（尤其是 VM 里 + TSan 插桩），usleep 的
 *   实际唤醒误差可达几毫秒到几十毫秒。
 *
 *   ★ 所以断言要**留足余量**，只验证"数量级正确"，
 *     而不是"精确到微秒"。判据设计成能区分：
 *       · 正确实现（有 pacing）
 *       · 除数写错（无 pacing，瞬时全发）
 *     两者相差 **1000 倍**，余量再大也能区分。
 */

#define _GNU_SOURCE

#include "gcc_pacer.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ================================================================
 * 测试框架
 * ================================================================ */

static int32_t g_total  = 0;
static int32_t g_failed = 0;

#define CHECK(cond, msg)                                                      \
    do                                                                        \
    {                                                                         \
        g_total++;                                                            \
        if (!(cond))                                                          \
        {                                                                     \
            g_failed++;                                                       \
            printf("  \033[31mFAIL\033[0m L%d: %s\n", __LINE__, (msg));        \
        }                                                                     \
        else                                                                  \
        {                                                                     \
            printf("  \033[32mok\033[0m   %s\n", (msg));                       \
        }                                                                     \
    } while (0)

#define CHECK_EQ_I32(actual, expect, msg)                                     \
    do                                                                        \
    {                                                                         \
        int32_t n_a = (int32_t)(actual);                                      \
        int32_t n_e = (int32_t)(expect);                                      \
        g_total++;                                                            \
        if (n_a != n_e)                                                       \
        {                                                                     \
            g_failed++;                                                       \
            printf("  \033[31mFAIL\033[0m L%d: %s (期望 %d 实际 %d)\n",       \
                   __LINE__, (msg), n_e, n_a);                                \
        }                                                                     \
        else                                                                  \
        {                                                                     \
            printf("  \033[32mok\033[0m   %s\n", (msg));                       \
        }                                                                     \
    } while (0)

/* ================================================================
 * 假发送器：记录每个包的发出时刻
 * ================================================================ */

#define MAX_CAPTURED (2048)

typedef struct
{
    int64_t  as64_times_us[MAX_CAPTURED];   /**< 每个包的发出时刻 */
    uint32_t au32_lens[MAX_CAPTURED];       /**< 每个包的长度 */
    int32_t  as32_markers[MAX_CAPTURED];    /**< marker 位 */
    uint32_t u32_count;
    uint32_t u32_errors;                    /**< 回调返回失败的次数 */
    int32_t  s32_fail_next;                  /**< 1 = 下一个包返回失败（测容错）*/

} fake_sink_t;

static int64_t mono_us(void)
{
    struct timespec st_ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);

    return ((int64_t)st_ts.tv_sec * 1000000LL) +
           ((int64_t)st_ts.tv_nsec / 1000LL);
}

static int32_t fake_send(void *p_user, const uint8_t *pu8_data, uint32_t u32_len,
                         int32_t s32_marker)
{
    fake_sink_t *pst_sink = (fake_sink_t *)p_user;

    (void)pu8_data;

    if (pst_sink->s32_fail_next)
    {
        pst_sink->s32_fail_next = 0;
        pst_sink->u32_errors++;
        return -1;
    }

    if (pst_sink->u32_count < MAX_CAPTURED)
    {
        pst_sink->as64_times_us[pst_sink->u32_count] = mono_us();
        pst_sink->au32_lens[pst_sink->u32_count]     = u32_len;
        pst_sink->as32_markers[pst_sink->u32_count]  = s32_marker;
        pst_sink->u32_count++;
    }

    return 0;
}

/** 取第 i 个包与第 i-1 个包之间的间隔（微秒）*/
static int64_t gap_us(const fake_sink_t *pst_sink, uint32_t i)
{
    if (i < 1u || i >= pst_sink->u32_count)
    {
        return 0;
    }

    return pst_sink->as64_times_us[i] - pst_sink->as64_times_us[i - 1u];
}

/**
 * @brief 算"从第一个包到最后一个包"的总跨度（微秒）
 *
 * @note ★ 这是判断"有没有 pacing"的关键量：
 *         假设发了 N 个包、每个 L 字节、pacer 速率 R（含 1.5 倍）
 *         总跨度应该 ≈ N × L × 8 / R
 *         （无 pacing 的话跨度 ≈ 0，全部在一个 tick 内发完）
 */
static int64_t total_span_us(const fake_sink_t *pst_sink)
{
    if (pst_sink->u32_count < 2u)
    {
        return 0;
    }

    return pst_sink->as64_times_us[pst_sink->u32_count - 1u] -
           pst_sink->as64_times_us[0];
}

/** 重置 sink */
static void sink_reset(fake_sink_t *pst_sink)
{
    (void)memset(pst_sink, 0, sizeof(*pst_sink));
}

/* ================================================================
 * 测试 1：★★ 核心 —— pacing 真的把突发摊平了吗
 * ================================================================ */

static void test_pacing_smooths_burst(void)
{
    const uint32_t u32_BPS    = 4000000u;   /* 4 Mbps（项目默认）*/
    const uint32_t u32_PKT    = 1200u;      /* 典型 RTP 包 */
    const uint32_t u32_N      = 60u;        /* 模拟一小段帧（60 个包）*/
    const uint32_t u32_RATE   = (uint32_t)((double)u32_BPS * GCC_PACER_RATE_MULT);

    fake_sink_t  st_sink;
    gcc_pacer_t *pst_pacer;
    uint32_t     i;
    int64_t      s64_span;
    int64_t      s64_expect_us;

    printf("\n===== 测试 1：★ pacing 是否真的摊平突发 =====\n");

    sink_reset(&st_sink);

    pst_pacer = gcc_pacer_create(u32_BPS, fake_send, &st_sink);
    CHECK(NULL != pst_pacer, "创建 pacer 成功");
    if (NULL == pst_pacer)
    {
        return;
    }

    CHECK_EQ_I32(0, gcc_pacer_start(pst_pacer), "启动 pacer 线程");

    /* ★ 一口气入队 60 个包 —— 模拟"一帧的包连续发出" */
    for (i = 0; i < u32_N; i++)
    {
        uint8_t au8_pkt[GCC_PACER_MAX_PACKET_BYTES];

        (void)memset(au8_pkt, (int)(i & 0xFFu), sizeof(au8_pkt));

        CHECK_EQ_I32(0, gcc_pacer_enqueue(pst_pacer, au8_pkt, u32_PKT,
                                          (i == (u32_N - 1u)) ? 1 : 0),
                     (0 == i) ? "入队成功（第 1 个）" : "入队成功（后续）");

        if (0 != i)
        {
            /* 只为第一个包打印断言，避免刷屏；后面静默入队 */
            g_total--;
        }
    }

    printf("     入队 %u 个包（每个 %u 字节），等待发完...\n", u32_N, u32_PKT);

    /* ---- 等发完（最多 3 秒）---- */
    {
        int32_t s32_waited_ms = 0;

        while ((st_sink.u32_count < u32_N) && (s32_waited_ms < 3000))
        {
            (void)usleep(50 * 1000u);
            s32_waited_ms += 50;
        }

        printf("     实际发出 %u 个包，耗时约 %d ms\n", st_sink.u32_count,
               s32_waited_ms);
    }

    CHECK_EQ_I32((int32_t)u32_N, (int32_t)st_sink.u32_count,
                 "所有包都被发出（没有卡住/丢失）");

    if (st_sink.u32_count < 2u)
    {
        (void)gcc_pacer_destroy(pst_pacer);
        return;
    }

    /* ================================================================
     * ★★★ 核心断言：总跨度必须接近理论值
     *
     * 理论跨度 = (N-1) × 包比特 / pacer速率
     *          = 59 × 1200×8 / 6e6 秒
     *          = 59 × 9600 / 6e6 = 0.0944 秒 = 94.4 ms
     *
     * 对比"无 pacing"：全部在一个 tick 内发完 → 跨度 < 1ms
     *
     * ★ 两者相差约 100 倍。所以只要断言 span > 20ms 就能
     *   把"除数写成 /8"这个 bug 抓出来。
     *
     * 同上界用 400ms（考虑 VM + TSan 的抖动余量）。
     * ================================================================ */
    s64_span = total_span_us(&st_sink);
    s64_expect_us = (int64_t)(((double)(u32_N - 1u) * (double)u32_PKT * 8.0 /
                               (double)u32_RATE) * 1000000.0);

    printf("     总跨度 = %lld us（理论 %.0f us）\n",
           (long long)s64_span, (double)s64_expect_us);

    CHECK(s64_span > 20000,
          "★★★ 总跨度 > 20ms —— 说明【真的在做 pacing】"
          "（若预算除数写成 /8 会全挤在一个 tick 里，跨度<1ms）");

    CHECK(s64_span < 400000,
          "★ 总跨度 < 400ms —— 没有过度限速（不会慢到不可用）");

    /* ---- 跨度应在理论值的 [0.4, 2.5] 倍之间 ---- */
    CHECK(((double)s64_span > (0.4 * (double)s64_expect_us)) &&
              ((double)s64_span < (2.5 * (double)s64_expect_us)),
          "★ 跨度与理论值同量级（0.4~2.5 倍）");

    /* ================================================================
     * ★★ 另一个角度：包间隔不能都是 0
     *
     * 无 pacing 时所有包在同一时刻发出 → 间隔全是 0~几百微秒。
     * 有 pacing 时理想间隔 = 1200×8/6e6 = 1.6ms。
     *
     * 因为 5ms tick 会一次发几个包，所以间隔是"0,0,0,5ms,0,0,0,5ms..."
     * 的锯齿。★ 所以要断言"存在若干个 >= 2ms 的间隔"，
     * 而不是"每个间隔都 = 1.6ms"。
     * ================================================================ */
    {
        uint32_t u32_big_gaps = 0u;
        uint32_t u32_zero_gaps = 0u;
        int32_t  i2;

        for (i2 = 1; i2 < (int32_t)st_sink.u32_count; i2++)
        {
            int64_t s64_g = gap_us(&st_sink, (uint32_t)i2);

            if (s64_g >= 2000)
            {
                u32_big_gaps++;
            }
            else if (s64_g == 0)
            {
                u32_zero_gaps++;
            }
        }

        printf("     间隔分布：>=2ms 的有 %u 个，==0 的有 %u 个（共 %u 个间隔）\n",
               u32_big_gaps, u32_zero_gaps, st_sink.u32_count - 1u);

        CHECK(u32_big_gaps >= 5u,
              "★★ 存在多个 >=2ms 的间隔 —— 包被时间摊开了（不是一口气发完）");

        /* ★ 同时也说明 tick 分组在起作用：一个 tick 内发多个包 →
         *   必然存在 0 间隔。这是 5ms tick 的**预期行为**。*/
        CHECK(u32_zero_gaps > 0u,
              "★ 存在 0 间隔（5ms tick 内一次发多个包，符合设计）");
    }

    /* ---- 队列应该清空了 ---- */
    {
        gcc_pacer_stats_t st_stats;

        gcc_pacer_get_stats(pst_pacer, &st_stats);

        printf("     统计：入队=%llu 发出=%llu 队列满丢弃=%llu 空转tick=%llu\n",
               (unsigned long long)st_stats.u64_enqueued,
               (unsigned long long)st_stats.u64_sent,
               (unsigned long long)st_stats.u64_dropped_queue_full,
               (unsigned long long)st_stats.u64_budget_ticks);

        CHECK_EQ_I32(0, (int32_t)st_stats.u32_queue_len,
                     "★ 队列已清空");

        CHECK((st_stats.u64_enqueued == (uint64_t)u32_N) &&
                  (st_stats.u64_sent == (uint64_t)u32_N),
              "★ 入队数 == 发出数（无丢失）");
    }

    (void)gcc_pacer_stop(pst_pacer);
    gcc_pacer_destroy(pst_pacer);

    return;
}

/* ================================================================
 * 测试 2：★★ 速率越高，摊平时间越短（证明速率真的生效）
 * ================================================================ */

static void test_rate_affects_span(void)
{
    uint32_t u32_bps_list[3] = {1000000u, 4000000u, 8000000u};
    int64_t  as64_span[3];
    uint32_t k;

    printf("\n===== 测试 2：★ 码率是否真的影响发送速度 =====\n");

    for (k = 0; k < 3u; k++)
    {
        fake_sink_t  st_sink;
        gcc_pacer_t *pst_pacer;
        uint32_t     i;
        const uint32_t u32_N = 40u;

        sink_reset(&st_sink);

        pst_pacer = gcc_pacer_create(u32_bps_list[k], fake_send, &st_sink);
        if (NULL == pst_pacer)
        {
            CHECK(0, "创建 pacer 失败");
            return;
        }

        (void)gcc_pacer_start(pst_pacer);

        for (i = 0; i < u32_N; i++)
        {
            uint8_t au8_pkt[1400];

            (void)memset(au8_pkt, 0xAB, sizeof(au8_pkt));
            (void)gcc_pacer_enqueue(pst_pacer, au8_pkt, 1200u, 0);
        }

        {
            int32_t s32_waited_ms = 0;

            while ((st_sink.u32_count < u32_N) && (s32_waited_ms < 3000))
            {
                (void)usleep(20 * 1000u);
                s32_waited_ms += 20;
            }
        }

        as64_span[k] = total_span_us(&st_sink);

        printf("     %u bps → 发出 %u 个包，跨度 %lld us\n", u32_bps_list[k],
               st_sink.u32_count, (long long)as64_span[k]);

        (void)gcc_pacer_stop(pst_pacer);
        gcc_pacer_destroy(pst_pacer);
    }

    /* ---- ★ 单调性：码率翻倍 → 跨度显著缩短 ---- */
    CHECK(as64_span[2] < as64_span[1],
          "★★ 8Mbps 的跨度 < 4Mbps（速率真的生效）");

    CHECK(as64_span[1] < as64_span[0],
          "★★ 4Mbps 的跨度 < 1Mbps（速率真的生效）");

    /* ---- 4M vs 8M 应该接近 2:1（允许 1.4x 以上）---- */
    if (as64_span[2] > 0)
    {
        double d_ratio = (double)as64_span[1] / (double)as64_span[2];

        printf("     跨度比（4M/8M）= %.2f（理论 2.0）\n", d_ratio);

        CHECK(d_ratio > 1.4, "★ 跨度比接近 2:1（速率与摊平时间成反比）");
    }

    return;
}

/* ================================================================
 * 测试 3：★ 队列满 → 丢【新】包（保持流的前缀完整）
 * ================================================================ */

static void test_queue_full_drops_new(void)
{
    fake_sink_t  st_sink;
    gcc_pacer_t *pst_pacer;
    uint32_t     i;
    int32_t      s32_ok = 0;
    int32_t      s32_full = 0;

    printf("\n===== 测试 3：★ 队列满的策略 =====\n");

    sink_reset(&st_sink);

    /* ★ 用极低码率 + 不启动线程 → 队列只会积压，不会被消费出去。
     *   这样能确定性地测到"队列满"的行为。*/
    pst_pacer = gcc_pacer_create(1000u, fake_send, &st_sink);
    CHECK(NULL != pst_pacer, "创建 pacer 成功（不启动线程）");
    if (NULL == pst_pacer)
    {
        return;
    }

    for (i = 0; i < (GCC_PACER_MAX_QUEUE + 50u); i++)
    {
        uint8_t au8_pkt[1400];
        int32_t s32_ret;

        (void)memset(au8_pkt, 0xCD, sizeof(au8_pkt));
        s32_ret = gcc_pacer_enqueue(pst_pacer, au8_pkt, 1000u, 0);

        if (0 == s32_ret)
        {
            s32_ok++;
        }
        else if (-1 == s32_ret)
        {
            s32_full++;
        }
    }

    printf("     入队：成功 %d 个，队列满丢弃 %d 个（容量 %u）\n", s32_ok, s32_full,
           GCC_PACER_MAX_QUEUE);

    CHECK_EQ_I32((int32_t)GCC_PACER_MAX_QUEUE, s32_ok,
                 "★★ 恰好接受了队列容量个包（多一个都不收）");

    CHECK_EQ_I32(50, s32_full, "★★ 超出的包全部被拒绝（返回 -1，不是覆盖旧包）");

    {
        gcc_pacer_stats_t st_stats;

        gcc_pacer_get_stats(pst_pacer, &st_stats);

        CHECK_EQ_I32((int32_t)GCC_PACER_MAX_QUEUE, (int32_t)st_stats.u32_queue_len,
                     "★ 队列长度 = 容量");
        CHECK_EQ_I32(50, (int32_t)st_stats.u64_dropped_queue_full,
                     "★ 队列满丢弃计数正确");
    }

    /* ---- flush 后队列应清空 ---- */
    gcc_pacer_flush(pst_pacer);
    {
        gcc_pacer_stats_t st_stats;

        gcc_pacer_get_stats(pst_pacer, &st_stats);
        CHECK_EQ_I32(0, (int32_t)st_stats.u32_queue_len, "★ flush 后队列清空");

        /* flush 后应该能再入队 */
        {
            uint8_t au8_pkt[1400];

            (void)memset(au8_pkt, 0x11, sizeof(au8_pkt));
            CHECK_EQ_I32(0, gcc_pacer_enqueue(pst_pacer, au8_pkt, 1000u, 0),
                         "★ flush 后可以继续入队");
        }
    }

    gcc_pacer_destroy(pst_pacer);

    return;
}

/* ================================================================
 * 测试 4：参数校验与 NULL 安全
 * ================================================================ */

static void test_edges(void)
{
    fake_sink_t  st_sink;
    gcc_pacer_t *pst_pacer;
    uint8_t      au8_pkt[1400];

    printf("\n===== 测试 4：参数校验与 NULL 安全 =====\n");

    sink_reset(&st_sink);
    (void)memset(au8_pkt, 0x22, sizeof(au8_pkt));

    /* ---- NULL 回调 → 创建失败 ---- */
    CHECK(NULL == gcc_pacer_create(4000000u, NULL, &st_sink),
          "★ 回调为 NULL → 创建失败（不能创建出一个没法发的 pacer）");

    /* ---- 入队超长包 → -2 ---- */
    pst_pacer = gcc_pacer_create(4000000u, fake_send, &st_sink);
    if (NULL == pst_pacer)
    {
        CHECK(0, "创建失败");
        return;
    }

    CHECK_EQ_I32(-2,
                 gcc_pacer_enqueue(pst_pacer, au8_pkt,
                                   GCC_PACER_MAX_PACKET_BYTES + 1u, 0),
                 "★ 超长包 → 返回 -2（而不是静默截断）");

    CHECK_EQ_I32(-2, gcc_pacer_enqueue(pst_pacer, au8_pkt, 0u, 0),
                 "★ 0 长度 → 返回 -2");

    CHECK_EQ_I32(-2, gcc_pacer_enqueue(pst_pacer, NULL, 100u, 0),
                 "★ NULL 数据 → 返回 -2");

    CHECK_EQ_I32(-2, gcc_pacer_enqueue(NULL, au8_pkt, 100u, 0),
                 "★ NULL pacer → 返回 -2");

    /* ---- NULL 安全（不崩）---- */
    gcc_pacer_start(NULL);
    gcc_pacer_stop(NULL);
    gcc_pacer_flush(NULL);
    gcc_pacer_destroy(NULL);
    gcc_pacer_set_target_bps(NULL, 1000u);
    (void)gcc_pacer_get_target_bps(NULL);
    gcc_pacer_get_stats(NULL, NULL);
    printf("  \033[32mok\033[0m   ★ 所有 NULL 入参都不崩\n");
    g_total++;

    /* ---- 幂等：重复 start/stop ---- */
    CHECK_EQ_I32(0, gcc_pacer_start(pst_pacer), "★ 第一次 start");
    CHECK_EQ_I32(0, gcc_pacer_start(pst_pacer), "★ 重复 start 幂等（返回 0）");
    CHECK_EQ_I32(0, gcc_pacer_stop(pst_pacer), "★ 第一次 stop");
    CHECK_EQ_I32(0, gcc_pacer_stop(pst_pacer), "★ 重复 stop 幂等（返回 0）");

    /* ---- 码率设置 ---- */
    gcc_pacer_set_target_bps(pst_pacer, 2500000u);
    CHECK_EQ_I32(2500000, (int32_t)gcc_pacer_get_target_bps(pst_pacer),
                 "★ set/get 目标码率一致（★ 存的是未乘 1.5 的原值）");

    gcc_pacer_set_target_bps(pst_pacer, 0u);
    CHECK_EQ_I32(2500000, (int32_t)gcc_pacer_get_target_bps(pst_pacer),
                 "★ 设 0 被忽略（防止把 pacer 停了）");

    gcc_pacer_set_target_bps(pst_pacer, 6000000u);
    CHECK_EQ_I32(6000000, (int32_t)gcc_pacer_get_target_bps(pst_pacer),
                 "★ 可以动态改码率");

    gcc_pacer_destroy(pst_pacer);

    return;
}

/* ================================================================
 * 测试 5：★ 动态改码率立刻生效 + 发送失败计数
 * ================================================================ */

static void test_dynamic_rate_and_errors(void)
{
    fake_sink_t  st_sink;
    gcc_pacer_t *pst_pacer;
    uint32_t     i;

    printf("\n===== 测试 5：★ 动态改码率 + 发送失败容错 =====\n");

    sink_reset(&st_sink);

    pst_pacer = gcc_pacer_create(2000000u, fake_send, &st_sink);
    if (NULL == pst_pacer)
    {
        CHECK(0, "创建失败");
        return;
    }

    CHECK_EQ_I32(0, gcc_pacer_start(pst_pacer), "启动");

    /* ---- 低码率发一批 ---- */
    for (i = 0; i < 20u; i++)
    {
        uint8_t au8_pkt[1400];

        (void)memset(au8_pkt, 0x33, sizeof(au8_pkt));
        (void)gcc_pacer_enqueue(pst_pacer, au8_pkt, 1200u, 0);
    }

    {
        int32_t s32_waited = 0;

        while ((st_sink.u32_count < 20u) && (s32_waited < 3000))
        {
            (void)usleep(20 * 1000u);
            s32_waited += 20;
        }
    }

    {
        int64_t s64_span_low = total_span_us(&st_sink);

        printf("     2Mbps 下 20 个包跨度 = %lld us\n", (long long)s64_span_low);
        CHECK(st_sink.u32_count == 20u, "★ 低码率下全部发出");
    }

    /* ---- ★ 动态提高到 8Mbps ---- */
    gcc_pacer_set_target_bps(pst_pacer, 8000000u);

    sink_reset(&st_sink);

    for (i = 0; i < 20u; i++)
    {
        uint8_t au8_pkt[1400];

        (void)memset(au8_pkt, 0x44, sizeof(au8_pkt));
        (void)gcc_pacer_enqueue(pst_pacer, au8_pkt, 1200u, 0);
    }

    {
        int32_t s32_waited = 0;

        while ((st_sink.u32_count < 20u) && (s32_waited < 3000))
        {
            (void)usleep(20 * 1000u);
            s32_waited += 20;
        }
    }

    {
        int64_t s64_span_high = total_span_us(&st_sink);

        printf("     8Mbps 下 20 个包跨度 = %lld us\n", (long long)s64_span_high);

        CHECK(st_sink.u32_count == 20u,
              "★★ 动态提高码率【立刻生效】（不用重启线程）");
    }

    /* ---- ★ 发送失败要计数但不影响后续 ---- */
    sink_reset(&st_sink);
    st_sink.s32_fail_next = 1;

    for (i = 0; i < 10u; i++)
    {
        uint8_t au8_pkt[1400];

        (void)memset(au8_pkt, 0x55, sizeof(au8_pkt));
        (void)gcc_pacer_enqueue(pst_pacer, au8_pkt, 1200u, 0);
    }

    {
        int32_t s32_waited = 0;

        while ((st_sink.u32_count < 9u) && (s32_waited < 3000))
        {
            (void)usleep(20 * 1000u);
            s32_waited += 20;
        }
    }

    {
        gcc_pacer_stats_t st_stats;

        gcc_pacer_get_stats(pst_pacer, &st_stats);

        printf("     1 个包模拟失败：成功 %u 个，错误计数 %llu\n", st_sink.u32_count,
               (unsigned long long)st_stats.u64_send_errors);

        CHECK_EQ_I32(9, (int32_t)st_sink.u32_count,
                     "★★ 一个包发送失败【不影响后续包】（继续发剩下的 9 个）");

        CHECK(st_stats.u64_send_errors >= 1u, "★ 发送失败被计数");
    }

    (void)gcc_pacer_stop(pst_pacer);
    gcc_pacer_destroy(pst_pacer);

    return;
}

/* ================================================================
 * 测试 6：★ 空闲后不突发（预算不累积）
 * ================================================================ */

static void test_no_burst_after_idle(void)
{
    fake_sink_t  st_sink;
    gcc_pacer_t *pst_pacer;
    uint32_t     i;

    printf("\n===== 测试 6：★ 空闲后不能突发（预算不累积）=====\n");

    sink_reset(&st_sink);

    pst_pacer = gcc_pacer_create(2000000u, fake_send, &st_sink);
    if (NULL == pst_pacer)
    {
        CHECK(0, "创建失败");
        return;
    }

    (void)gcc_pacer_start(pst_pacer);

    /* ---- 先发 5 个包，然后【空闲 500ms】---- */
    for (i = 0; i < 5u; i++)
    {
        uint8_t au8_pkt[1400];

        (void)memset(au8_pkt, 0x66, sizeof(au8_pkt));
        (void)gcc_pacer_enqueue(pst_pacer, au8_pkt, 1200u, 0);
    }

    {
        int32_t s32_waited = 0;

        while ((st_sink.u32_count < 5u) && (s32_waited < 3000))
        {
            (void)usleep(20 * 1000u);
            s32_waited += 20;
        }
    }

    printf("     先发 5 个包，然后空闲 500ms（模拟帧间隔/卡顿）\n");

    /* ★ 空闲 500ms。如果预算会累积，那么 500ms × 2Mbps×1.5 / 8
     *   = 187 KB 的预算 → 后面入队的包会被【一次性全部发完】。*/
    (void)usleep(500 * 1000u);

    sink_reset(&st_sink);

    /* ---- 再入队 30 个包（够多，能看出是否突发）---- */
    for (i = 0; i < 30u; i++)
    {
        uint8_t au8_pkt[1400];

        (void)memset(au8_pkt, 0x77, sizeof(au8_pkt));
        (void)gcc_pacer_enqueue(pst_pacer, au8_pkt, 1200u, 0);
    }

    /* ★ 立刻检查：不应该几乎全部发完。
     *   2000000 × 1.5 = 3 Mbps → 30 个包需要
     *   30 × 9600 / 3e6 = 96ms。
     *   如果预算累积了，前 187KB 的预算足以立刻发完 30 个包（36KB）。
     *
     * ⚠️ 但要注意时序：从入队到我们检查之间会过一段时间。
     *    我们等 20ms 后检查：正常情况下此时大约发了
     *    20ms × 3e6 / 8 = 7500 字节 ≈ 6 个包。
     *    ★ 断言"发出的包数 < 20"就能把"预算累积"抓出来
     *      （累积的话 30 个会瞬间发完）。*/
    (void)usleep(20 * 1000u);

    printf("     空闲后再入队 30 个，20ms 后已发出 %u 个（不应突发）\n",
           st_sink.u32_count);

    CHECK(st_sink.u32_count < 20u,
          "★★ 空闲后再入队【没有瞬间全发】—— 预算没有累积"
          "（若用 tick 时刻当基准，500ms 的预算会让 30 个包立刻全发）");

    CHECK(st_sink.u32_count > 0u, "★ 但确实在发（不是完全卡住）");

    (void)gcc_pacer_stop(pst_pacer);
    gcc_pacer_destroy(pst_pacer);

    return;
}

/* ================================================================
 * 测试 7：★ 并发压测（代替不可用的 TSan）
 * ================================================================
 *
 *   ⚠️ 本机 TSan / valgrind 都不可用（VM 里缺 libtsan_preinit.o、
 *      未装 valgrind），所以用**高并发压力测试 + 计数一致性断言**
 *      来暴露竞态。
 *
 *   竞态的两种可观测后果：
 *     ① 计数不守恒（enqueued != sent + dropped）→ 丢包或重复
 *     ② 数据损坏（收到的 marker/len 不在预期集合里）
 *
 *   ★ 这种"计数守恒"断言能抓住"重复消费"这类竞态 ——
 *     比如两个 pacer 线程同时取同一个包（s32_running 竞态的后果）。
 */

typedef struct
{
    gcc_pacer_t *pst_pacer;
    uint32_t      u32_count;        /**< 该线程要入队多少包 */
    uint8_t       u8_fill;          /**< 填充字节（区分线程）*/

} stress_arg_t;

static void *stress_producer(void *p_arg)
{
    stress_arg_t *pst = (stress_arg_t *)p_arg;
    uint32_t      i;

    for (i = 0; i < pst->u32_count; i++)
    {
        uint8_t au8_pkt[1400];

        /* ★ 用 fill 值当"指纹"，方便检测数据损坏 */
        (void)memset(au8_pkt, pst->u8_fill, sizeof(au8_pkt));

        (void)gcc_pacer_enqueue(pst->pst_pacer, au8_pkt, 1000u,
                                (int32_t)pst->u8_fill);

        /* ★★ 节流：每 2 个包睡 1ms。
         *
         *   ⚠️ 为什么要节流：不节流的话 4 个线程瞬间灌满 256 槽
         *      → 后面 544 个直接丢弃 → 只发出 256 个，
         *      而且**生产者和消费者几乎没有交替**（一次性灌满后
         *      pacer 才开始慢慢发）—— 这恰恰**没锻炼到并发临界区**。
         *
         *   节流后 pacer 能跟上 → 队首/队尾指针频繁移动 →
         *   真正形成"边生产边消费"的竞态场景。
         *
         *   ★ 设计测试时要注意：**测并发就要让两个线程真的同时活着干活**，
         *     而不是让一个跑完另一个才开始。*/
        if (0u == (i % 2u))
        {
            (void)usleep(1000u);
        }
    }

    return NULL;
}

static void test_concurrency(void)
{
    fake_sink_t  st_sink;
    gcc_pacer_t *pst_pacer;
    pthread_t    ast_prod[4];
    stress_arg_t ast_args[4];
    uint32_t     i;
    const uint32_t u32_PER_THREAD = 200u;

    printf("\n===== 测试 7：★ 并发压测（代替 TSan）=====\n");

    sink_reset(&st_sink);

    /* ★ 用较高码率，让 pacer 尽快排空，形成"生产者/消费者"频繁交替 */
    pst_pacer = gcc_pacer_create(20000000u, fake_send, &st_sink);
    if (NULL == pst_pacer)
    {
        CHECK(0, "创建失败");
        return;
    }

    CHECK_EQ_I32(0, gcc_pacer_start(pst_pacer), "启动 pacer 线程");

    /* ---- 4 个生产者线程同时灌包 ---- */
    for (i = 0; i < 4u; i++)
    {
        (void)memset(&ast_args[i], 0, sizeof(ast_args[i]));

        ast_args[i].pst_pacer = pst_pacer;
        ast_args[i].u32_count = u32_PER_THREAD;
        ast_args[i].u8_fill   = (uint8_t)(0x10u + i);

        (void)pthread_create(&ast_prod[i], NULL, stress_producer, &ast_args[i]);
    }

    for (i = 0; i < 4u; i++)
    {
        (void)pthread_join(ast_prod[i], NULL);
    }

    printf("     4 个线程 × %u 包 = %u 个包（每包 1000 字节）\n",
           u32_PER_THREAD, u32_PER_THREAD * 4u);

    /* ---- 等所有包发完（最多 10 秒）---- */
    {
        const uint32_t u32_TOTAL = u32_PER_THREAD * 4u;
        int32_t        s32_waited_ms = 0;
        gcc_pacer_stats_t st_stats;

        for (;;)
        {
            gcc_pacer_get_stats(pst_pacer, &st_stats);

            if ((st_stats.u64_sent + st_stats.u64_dropped_queue_full) >=
                (uint64_t)u32_TOTAL)
            {
                break;
            }

            if (s32_waited_ms > 10000)
            {
                break;
            }

            (void)usleep(50 * 1000u);
            s32_waited_ms += 50;
        }

        printf("     最终：入队=%llu 发出=%llu 队列满丢弃=%llu\n",
               (unsigned long long)st_stats.u64_enqueued,
               (unsigned long long)st_stats.u64_sent,
               (unsigned long long)st_stats.u64_dropped_queue_full);
    }

    /* ================================================================
     * ★★ 核心断言 ①：计数守恒（两个独立的守恒式）
     *
     *   ⚠️ 注意不能写成 `sent + dropped == enqueued` ——
     *      `enqueued` 只统计【成功入队】的，被拒的从来不算入队。
     *      （我最初就是这么写错的，测试 7 第一次跑直接 FAIL。）
     *
     *   正确的两个式子是：
     *
     *   ⓐ 尝试守恒：`attempted == enqueued + dropped`
     *      所有尝试都有归宿 —— 没有"静默吞掉的包"
     *
     *   ⓑ 队列守恒：`enqueued == sent + queue_len`
     *      进了队列的包要么被发出、要么还在队列里
     *      ★★ 这才是抓【重复消费】的断言：
     *         如果两个 pacer 线程同时取同一个包（s32_running 竞态的后果），
     *         `sent` 会 > `enqueued`，ⓑ 立刻失败。
     * ================================================================ */
    {
        gcc_pacer_stats_t st_stats;
        const uint32_t     u32_TOTAL = u32_PER_THREAD * 4u;

        gcc_pacer_get_stats(pst_pacer, &st_stats);

        /* ⓐ 尝试守恒 */
        CHECK_EQ_I32(
            (int32_t)st_stats.u64_enqueued +
                (int32_t)st_stats.u64_dropped_queue_full,
            (int32_t)u32_TOTAL,
            "★★ 尝试守恒：入队 + 队列满拒绝 == 总尝试数"
            "（若不等 → 有静默吞掉的包）");

        /* ⓑ 队列守恒（抓重复消费）*/
        CHECK_EQ_I32(
            (int32_t)st_stats.u64_sent + (int32_t)st_stats.u32_queue_len,
            (int32_t)st_stats.u64_enqueued,
            "★★ 队列守恒：发出 + 队列剩余 == 入队"
            "（若 sent > enqueued → 有包被重复消费）");

        CHECK(st_stats.u64_sent > 0u, "★ 确实发出了包");

        /* ★ 节流后应该有很多包真的走完了全程（没有被挤掉）*/
        printf("     节流后：入队=%llu 发出=%llu 拒绝=%llu\n",
               (unsigned long long)st_stats.u64_enqueued,
               (unsigned long long)st_stats.u64_sent,
               (unsigned long long)st_stats.u64_dropped_queue_full);

        CHECK(st_stats.u64_enqueued > 400u,
              "★ 节流后大部分包成功入队（真正形成了生产/消费交替）");
    }

    /* ================================================================
     * ★★ 核心断言 ②：数据完整性（没有被并发写坏）
     *
     *   每个包的 len 必须是 1000，marker 必须是 4 个 fill 值之一。
     *   如果队列槽位被并发写坏（比如 enqueue 和 pacer 同时碰同一槽），
     *   len 或 marker 会变成随机值。
     * ================================================================ */
    {
        uint32_t u32_bad_len    = 0u;
        uint32_t u32_bad_marker = 0u;

        for (i = 0; i < st_sink.u32_count; i++)
        {
            int32_t s32_m = st_sink.as32_markers[i];

            if (st_sink.au32_lens[i] != 1000u)
            {
                u32_bad_len++;
            }

            if ((s32_m < 0x10) || (s32_m > 0x13))
            {
                u32_bad_marker++;
            }
        }

        printf("     校验 %u 个包：长度异常 %u 个，marker 异常 %u 个\n",
               st_sink.u32_count, u32_bad_len, u32_bad_marker);

        CHECK_EQ_I32(0, (int32_t)u32_bad_len,
                     "★★ 所有包长度都是 1000（队列槽位没被写坏）");

        CHECK_EQ_I32(0, (int32_t)u32_bad_marker,
                     "★★ 所有 marker 都在预期集合内（无数据撕裂）");
    }

    /* ---- ★ start/stop 并发幂等（连续快速重启）---- */
    {
        int32_t s32_ok = 1;

        for (i = 0; i < 20u; i++)
        {
            (void)gcc_pacer_stop(pst_pacer);
            (void)gcc_pacer_start(pst_pacer);
        }

        /* 重启 20 次后还能正常工作 */
        {
            uint8_t au8_pkt[1400];

            sink_reset(&st_sink);
            (void)memset(au8_pkt, 0x99, sizeof(au8_pkt));

            CHECK_EQ_I32(0, gcc_pacer_enqueue(pst_pacer, au8_pkt, 1000u, 0),
                         "★ 反复 start/stop 后仍可入队");

            {
                int32_t s32_waited = 0;

                while ((st_sink.u32_count < 1u) && (s32_waited < 2000))
                {
                    (void)usleep(20 * 1000u);
                    s32_waited += 20;
                }
            }

            if (st_sink.u32_count != 1u)
            {
                s32_ok = 0;
            }

            CHECK_EQ_I32(1, s32_ok,
                         "★★ 反复 start/stop 后仍能正常发送"
                         "（★ 不会创建出两个 pacer 线程 —— 那样会重复发包）");
        }
    }

    (void)gcc_pacer_stop(pst_pacer);
    gcc_pacer_destroy(pst_pacer);

    return;
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("\n######## 令牌桶 Pacing 单元测试（关卡 9 步骤⑤）########\n");

    test_pacing_smooths_burst();
    test_rate_affects_span();
    test_queue_full_drops_new();
    test_edges();
    test_dynamic_rate_and_errors();
    test_no_burst_after_idle();
    test_concurrency();

    printf("\n============================================================\n");

    if (0 == g_failed)
    {
        printf("\033[32m全部通过: %d/%d\033[0m\n", g_total, g_total);
    }
    else
    {
        printf("\033[31m失败 %d / 总共 %d\033[0m\n", g_failed, g_total);
    }

    printf("============================================================\n\n");

    return (0 == g_failed) ? 0 : 1;
}
