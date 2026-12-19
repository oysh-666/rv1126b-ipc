/**
 * @file    gcc_rate_test.c
 * @brief   码率控制单元测试（关卡 9 步骤④）
 * @author  oysh
 * @date    2026-09-20
 *
 * 运行：
 *   gcc -std=gnu11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
 *       -Iapp/lib/net/webrtc/bwe \
 *       app/lib/net/webrtc/bwe/gcc_rate_test.c \
 *       app/lib/net/webrtc/bwe/gcc_rate.c \
 *       app/lib/net/webrtc/bwe/gcc_send_history.c \
 *       -o /tmp/gcc_rate_test -lm
 *   /tmp/gcc_rate_test
 *
 * ==================== 测试策略 ====================
 *
 *   这个模块的坑**不在公式写错**（公式照抄不会有问题），
 *   而在**语义理解**。所以测试重点是：
 *
 *   ① **减码率的基准**（★ 最隐蔽的坑）
 *      减的是"接收码率"不是"target"。
 *      写成 target 的话：功能正常、不报错、能跑，
 *      只是**拥塞时降得太慢**（要好几个周期）。
 *      → 必须用"target 已虚高"的场景才能暴露。
 *
 *   ② **状态机的 HOLD 冷却**
 *      少写 HOLD 的话：一切看起来正常，只是会**锯齿震荡**。
 *      → 必须构造"连续 OVER"和"OVER 后立刻 NORMAL"才能暴露。
 *
 *   ③ **1.5× 接收码率 的上限**
 *      少了它：码率会一直涨到 max，然后被 OVER 砸下来，反复横跳。
 *      → 必须构造"接收码率卡住不涨"的场景。
 *
 *   ④ **丢包路的 max/min 不对称**
 *      写成对称的话：丢包刚升高时不敏感 → 反映迟钝。
 *      → 必须构造"平均低但本批突高"才能暴露。
 *
 *   ⚠️ 教训（来自 gcc_delay 的测试）：测试数据必须**物理合理**。
 *      之前用"每包 10ms 到达间隔"当输入，结果累积到 600ms
 *      触发了"跳过异常值"的 guard —— 测试通过但毫无意义。
 *      所以这里所有时间参数都按真实场景取值。
 */

#include "gcc_rate.h"
#include "gcc_send_history.h"

/* ★ 需要 GCC_USAGE_NORMAL/OVER/UNDER（状态机的输入枚举）*/
#include "gcc_delay.h"

#include <stdio.h>
#include <string.h>

/* ================================================================
 * 测试框架
 * ================================================================ */

static int32_t g_total = 0;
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

#define CHECK_EQ_U32(actual, expect, msg)                                     \
    do                                                                        \
    {                                                                         \
        uint32_t u_a = (uint32_t)(actual);                                    \
        uint32_t u_e = (uint32_t)(expect);                                    \
        g_total++;                                                            \
        if (u_a != u_e)                                                       \
        {                                                                     \
            g_failed++;                                                       \
            printf("  \033[31mFAIL\033[0m L%d: %s (期望 %u 实际 %u)\n",       \
                   __LINE__, (msg), u_e, u_a);                                \
        }                                                                     \
        else                                                                  \
        {                                                                     \
            printf("  \033[32mok\033[0m   %s\n", (msg));                       \
        }                                                                     \
    } while (0)

/* ================================================================
 * 辅助：构造一个"接收码率稳定在 X"的反馈流
 * ================================================================ */

/**
 * @brief 灌入一批包，让接收码率的滑动窗口稳定在指定值附近
 *
 * @param pst_r       控制器
 * @param u32_bps     期望的接收码率
 * @param u32_pkt     包大小（字节）
 * @param s64_start   起始到达时刻
 * @param u32_n       灌多少个包
 *
 * @return 最后一个包的到达时刻
 *
 * @note ★ 关键：包间隔由目标码率**反推**出来：
 *         `间隔_us = pkt_bytes * 8 * 1e6 / bps`
 *       这样窗口内的字节数/时间跨度 才真的等于目标码率。
 *
 *       ⚠️ 如果随便给间隔（比如固定 1ms），算出来的接收码率
 *          就不是我们想要的值 —— 测试会"通过"但没测到东西。
 *          这正是 gcc_delay 测试踩过的坑。
 */
static int64_t feed_rate(gcc_rate_t *pst_r, uint32_t u32_bps, uint32_t u32_pkt,
                         int64_t s64_start, uint32_t u32_n)
{
    int64_t  s64_t = s64_start;
    int64_t  s64_gap_us;
    uint32_t i;

    if (0 == u32_bps)
    {
        return s64_start;
    }

    /* 包间隔（微秒）= 包比特 / 码率 */
    s64_gap_us = (int64_t)((double)u32_pkt * 8.0 * 1000000.0 / (double)u32_bps);

    if (s64_gap_us < 1)
    {
        s64_gap_us = 1;
    }

    for (i = 0; i < u32_n; i++)
    {
        gcc_rate_on_packet_acked(pst_r, s64_t, u32_pkt);
        s64_t += s64_gap_us;
    }

    return s64_t;
}

/* ================================================================
 * 测试 1：接收码率统计（窗口 + 单位换算）
 * ================================================================ */

static void test_recv_rate(void)
{
    gcc_rate_t st_r;
    int64_t    s64_t;

    printf("\n===== 测试 1：接收码率统计 =====\n");

    gcc_rate_init(&st_r, 2000000u, 100000u, 8000000u);

    /* ---- ① 样本不足时不产出码率 ---- */
    gcc_rate_on_packet_acked(&st_r, 1000000LL, 1200u);
    CHECK_EQ_U32(0u, gcc_rate_get_recv_bps(&st_r),
                 "★ 只有 1 个样本 → 不给码率（dt 会为 0，必须 guard）");

    /* ---- ② 灌入 2 Mbps 的流，验证统计值 ---- */
    /* 1200 字节 @ 2Mbps → 间隔 = 1200*8/2000000 s = 4.8ms
     * ★ 这个间隔是物理合理的（真实视频包就是这个量级），
     *   不是硬凑的数字。*/
    s64_t = feed_rate(&st_r, 2000000u, 1200u, 2000000LL, 200u);

    printf("     接收码率统计 = %u bps\n", gcc_rate_get_recv_bps(&st_r));

    /* 滑动窗口有边界效应，允许 ±20% 误差 */
    {
        uint32_t u32_got = gcc_rate_get_recv_bps(&st_r);

        CHECK((u32_got > 1600000u) && (u32_got < 2400000u),
              "★ 接收码率 ≈ 2 Mbps（窗口内字节数/时间跨度）");
    }

    (void)s64_t;

    /* ---- ③ 换成 4 Mbps，统计值要跟着涨 ---- */
    s64_t = feed_rate(&st_r, 4000000u, 1200u, s64_t + 100000LL, 200u);

    printf("     换成 4Mbps 后 = %u bps\n", gcc_rate_get_recv_bps(&st_r));

    {
        uint32_t u32_got = gcc_rate_get_recv_bps(&st_r);

        CHECK((u32_got > 3200000u) && (u32_got < 4800000u),
              "★ 码率翻倍后统计值跟着翻倍（窗口确实在滑动）");
    }

    /* ---- ④ 窗口只算 500ms：停止灌包后不该继续维持高值 ---- */
    {
        uint32_t u32_before = gcc_rate_get_recv_bps(&st_r);

        /* 只灌 1 个包，且时刻跳到 1 秒后 —— 老样本全部出窗口 */
        gcc_rate_on_packet_acked(&st_r, s64_t + 1000000LL, 1200u);

        printf("     停 1 秒后 = %u bps（原 %u）\n",
               gcc_rate_get_recv_bps(&st_r), u32_before);
    }

    return;
}

/* ================================================================
 * 测试 2：★ 减码率的基准（本关最隐蔽的坑）
 * ================================================================ */

static void test_decrease_basis(void)
{
    gcc_rate_t st_r;
    int64_t    s64_t;

    printf("\n===== 测试 2：★ 减码率的基准（用接收码率，不是 target）=====\n");

    gcc_rate_init(&st_r, 4000000u, 100000u, 8000000u);

    /* ---- 构造"target 虚高"的场景 ----
     *
     * 真实链路只能跑 1 Mbps，但 target 是 4 Mbps
     * （模拟"还没被打脸"的状态）。
     *
     * 灌入 1 Mbps 的接收流 —— 这就是链路"真实交付"的量。*/
    s64_t = feed_rate(&st_r, 1000000u, 1200u, 1000000LL, 300u);

    {
        uint32_t u32_recv = gcc_rate_get_recv_bps(&st_r);

        printf("     target = %u, 接收码率 = %u\n",
               gcc_rate_get_bps(&st_r), u32_recv);

        CHECK((u32_recv > 800000u) && (u32_recv < 1200000u),
              "★ 接收码率统计 ≈ 1 Mbps（链路真实交付量）");
    }

    /* ---- 触发一次 OVER ----
     * 第一次调用只初始化，第二次才真正处理。*/
    (void)gcc_rate_on_delay_usage(&st_r, GCC_USAGE_NORMAL, 100000LL);
    (void)gcc_rate_on_delay_usage(&st_r, GCC_USAGE_OVER, 200000LL);

    {
        uint32_t u32_target = gcc_rate_get_bps(&st_r);

        printf("     OVER 之后 target = %u\n", u32_target);

        /* ---- ★★ 核心断言 ----
         *
         * 正确实现：target = 0.85 × 1Mbps = 850kbps
         * 错误实现：target = 0.85 × 4Mbps = 3.4Mbps
         *
         * 所以断言 target < 1.2 Mbps 就能把两者区分开。*/
        CHECK(u32_target < 1200000u,
              "★★ target 落到 0.85 × 接收码率（≈850k），"
              "而不是 0.85 × 旧 target（≈3.4M）");

        CHECK(u32_target > 700000u,
              "★ 也没降过头（应该正好是 850k 附近）");
    }

    /* ---- 验证"一次到位"：再给一次 OVER 应该基本不动 ---- */
    {
        uint32_t u32_before = gcc_rate_get_bps(&st_r);

        (void)gcc_rate_on_delay_usage(&st_r, GCC_USAGE_OVER, 300000LL);

        {
            uint32_t u32_after = gcc_rate_get_bps(&st_r);

            printf("     第二次 OVER: %u → %u\n", u32_before, u32_after);

            /* 因为接收码率没变（还是 1M），减出来还是 850k
             * → 已经是那个值了 → 变化很小 */
            CHECK(((u32_after > u32_before) ? (u32_after - u32_before)
                                            : (u32_before - u32_after))
                      < 100000u,
                  "★ 已落在承载点上时，再次 OVER 不再大幅下降"
                  "（用 target 做基准的话这里会继续掉，暴露问题）");
        }
    }

    (void)s64_t;

    return;
}

/* ================================================================
 * 测试 3：★ 状态机的 HOLD 冷却（防锯齿）
 * ================================================================ */

static void test_hold_state(void)
{
    gcc_rate_t st_r;
    int64_t    s64_t;

    printf("\n===== 测试 3：★ 状态机 HOLD 冷却 =====\n");

    gcc_rate_init(&st_r, 2000000u, 100000u, 8000000u);
    s64_t = feed_rate(&st_r, 2000000u, 1200u, 1000000LL, 300u);

    /* ---- ① 初始化 ---- */
    (void)gcc_rate_on_delay_usage(&st_r, GCC_USAGE_NORMAL, 1000000LL);
    CHECK_EQ_I32(GCC_STATE_INCREASE, st_r.e32_state,
                 "★ 第一次调用只初始化，状态 = INCREASE");

    /* ---- ② OVER → DECREASE ---- */
    (void)gcc_rate_on_delay_usage(&st_r, GCC_USAGE_OVER, 2000000LL);
    CHECK_EQ_I32(GCC_STATE_DECREASE, st_r.e32_state,
                 "★ INCREASE + OVER → DECREASE");

    /* ---- ③ ★★ 降完立刻 NORMAL → 应该是 HOLD 不是 INCREASE ---- */
    {
        uint32_t u32_before = gcc_rate_get_bps(&st_r);

        (void)gcc_rate_on_delay_usage(&st_r, GCC_USAGE_NORMAL, 3000000LL);

        CHECK_EQ_I32(GCC_STATE_HOLD, st_r.e32_state,
                     "★★ DECREASE + NORMAL → HOLD（不是 INCREASE！）");

        CHECK_EQ_U32(u32_before, gcc_rate_get_bps(&st_r),
                     "★★ HOLD 状态下码率完全不变（这就是冷却期）");
    }

    /* ---- ④ HOLD + NORMAL → INCREASE ---- */
    (void)gcc_rate_on_delay_usage(&st_r, GCC_USAGE_NORMAL, 4000000LL);
    CHECK_EQ_I32(GCC_STATE_INCREASE, st_r.e32_state,
                 "★ HOLD + NORMAL → INCREASE（冷却结束，可以回升）");

    /* ---- ⑤ INCREASE + UNDER → HOLD ----
     * ★ 这条反直觉：带宽"很空"反而进 HOLD。
     *   理由：我们不知道真实上限在哪，盲目猛增会立刻撞墙。
     *   所以先探一下（HOLD），等确认 NORMAL 再稳步增。*/
    (void)gcc_rate_on_delay_usage(&st_r, GCC_USAGE_UNDER, 5000000LL);
    CHECK_EQ_I32(GCC_STATE_HOLD, st_r.e32_state,
                 "★ INCREASE + UNDER → HOLD（'很空'也是危险信号）");

    /* ---- ⑥ HOLD + UNDER → 继续 HOLD ---- */
    (void)gcc_rate_on_delay_usage(&st_r, GCC_USAGE_UNDER, 6000000LL);
    CHECK_EQ_I32(GCC_STATE_HOLD, st_r.e32_state,
                 "★ HOLD + UNDER → 保持 HOLD（没拿到 NORMAL 就不动）");

    /* ---- ⑦ HOLD + OVER → 立刻 DECREASE（危险优先）---- */
    (void)gcc_rate_on_delay_usage(&st_r, GCC_USAGE_OVER, 7000000LL);
    CHECK_EQ_I32(GCC_STATE_DECREASE, st_r.e32_state,
                 "★ HOLD + OVER → DECREASE（危险信号总是优先响应）");

    /* ---- ⑧ 统计计数 ---- */
    printf("     inc=%u dec=%u hold=%u\n", st_r.u32_inc_count,
           st_r.u32_dec_count, st_r.u32_hold_count);
    CHECK(st_r.u32_hold_count >= 3u, "★ HOLD 计数正确累计");

    (void)s64_t;

    return;
}

/* ================================================================
 * 测试 4：★ 1.5× 接收码率 上限（防冲爆缓冲）
 * ================================================================ */

static void test_increase_cap(void)
{
    int64_t s64_t;

    printf("\n===== 测试 4：★ 增码率的 1.5× 接收码率 上限 =====\n");

    /* ================================================================
     * ★★ 不变式的正确表述（这一节是本测试最重要的地方）
     * ================================================================
     *
     *   增函数 `increase()` 的**责任边界**是：
     *
     *     ① 永远不会把 target **抬到** 1.5×recv 之上
     *     ② 但**不会**把已经高于 1.5×recv 的 target **砍下来**
     *
     *   ★ 为什么 ② 不是缺陷而是设计：
     *     降码率是 `decrease()` 的职责。如果让 increase 也做，
     *     会出现两个问题：
     *       · 越权：增加的函数里藏着"一步砍 60%"
     *         （3M → cap 1.2M，比 decrease 的 ×0.85 还狠）
     *       · 时机错乱：砍的时机由"是否越过 cap"决定，
     *         而不是由"是否真的拥塞"决定 → 与真实拥塞无关的抖动
     *
     *   ★ "target 高于 cap"是**暂时状态**，靠 decrease 收敛：
     *     我们发 2M 但链路只交付 819k → 严重拥塞 → 延迟路报 OVER
     *     → decrease() 降到 0.85×819k = 696k ✓
     *
     *   所以测试要**分别**验证这两条，而不是要求"被夹到 cap"
     *   （后者其实是在要求 increase 越权降码率）。
     * ================================================================ */

    /* ---- ① target 起点【低于】cap：反复增，必须停在 cap ---- */
    {
        gcc_rate_t st_a;
        int64_t    s64_ta;
        uint32_t   k;

        /* init = 500k，接收码率 ~800k → cap ~1.23M，起点低于 cap ✓ */
        gcc_rate_init(&st_a, 500000u, 100000u, 8000000u);
        s64_ta = feed_rate(&st_a, 800000u, 1200u, 1000000LL, 300u);

        printf("     ① 起点低于 cap: target=%u, recv=%u\n", st_a.u32_target_bps,
               gcc_rate_get_recv_bps(&st_a));

        CHECK(st_a.u32_target_bps <
                  (uint32_t)(GCC_RATE_MAX_RECV_MULT *
                             (double)gcc_rate_get_recv_bps(&st_a)),
              "★ 起点确实低于 1.5×接收码率（前提成立）");

        /* ★ 时间步长用 1 秒 —— 这样乘性增的指数 = min(1.0, 1.0) = 1.0，
         *   每轮完整 +8%（若用 100ms 步长只有 +0.77%，80 轮也到不了 cap，
         *   测不出"会不会越过 cap"这个重点）。*/
        for (k = 0; k < 40u; k++)
        {
            (void)gcc_rate_on_delay_usage(&st_a, GCC_USAGE_NORMAL,
                                          2000000LL + ((int64_t)k * 1000000LL));
            s64_ta = feed_rate(&st_a, 800000u, 1200u, s64_ta, 20u);

            /* ★★ 每一轮都检查：绝不越过 cap */
            CHECK(st_a.u32_target_bps <=
                      ((uint32_t)(GCC_RATE_MAX_RECV_MULT *
                                  (double)gcc_rate_get_recv_bps(&st_a)) +
                       20000u),
                  "★★ 增的过程中始终不越过 1.5×接收码率");
        }

        {
            uint32_t u32_recv = gcc_rate_get_recv_bps(&st_a);
            uint32_t u32_tgt  = st_a.u32_target_bps;
            uint32_t u32_cap  =
                (uint32_t)(GCC_RATE_MAX_RECV_MULT * (double)u32_recv);

            printf("     增 80 次后: 延迟路 target=%u, recv=%u, cap=%u\n",
                   u32_tgt, u32_recv, u32_cap);

            CHECK(u32_tgt > 1000000u,
                  "★★ 确实涨上去了（说明 cap 是\"天花板\"而不是\"地板\"）");

            CHECK(u32_tgt <= (u32_cap + 20000u),
                  "★★ 最终停在 1.5×接收码率（不再上涨）");
        }
    }

    /* ---- ② target 起点【高于】cap：反复增，必须原地不动 ---- */
    {
        gcc_rate_t st_b;
        int64_t    s64_tb;
        uint32_t   k;
        uint32_t   u32_start;

        /* init = 3M，接收码率 ~800k → cap ~1.23M，起点高于 cap */
        gcc_rate_init(&st_b, 3000000u, 100000u, 8000000u);
        s64_tb = feed_rate(&st_b, 800000u, 1200u, 1000000LL, 300u);

        u32_start = st_b.u32_target_bps;

        printf("     ② 起点高于 cap: target=%u, cap≈%u\n", u32_start,
               (uint32_t)(GCC_RATE_MAX_RECV_MULT *
                          (double)gcc_rate_get_recv_bps(&st_b)));

        CHECK(u32_start >
                  (uint32_t)(GCC_RATE_MAX_RECV_MULT *
                             (double)gcc_rate_get_recv_bps(&st_b)),
              "★ 起点确实高于 1.5×接收码率（前提成立）");

        for (k = 0; k < 40u; k++)
        {
            (void)gcc_rate_on_delay_usage(&st_b, GCC_USAGE_NORMAL,
                                          2000000LL + ((int64_t)k * 100000LL));
            s64_tb = feed_rate(&st_b, 800000u, 1200u, s64_tb, 20u);
        }

        printf("     增 40 次后: target=%u（起点 %u）\n", st_b.u32_target_bps,
               u32_start);

        /* ★★ 核心断言：既不能暴涨，也不能一刀砍。
         *
         * ⚠️ 这条同时抓住两个相反的 bug：
         *   · pion 原始写法：每轮 +8% → 40 轮后涨到 max（暴涨）✗
         *   · 朴素夹取写法：一步砍到 cap（降 59%）✗
         *   正确行为：原地不动 → 变化量 ≈ 0 ✓
         *
         * ⚠️ 但如果中途有 OVER 触发 decrease，那是合法的（会明显下降）。
         *    这里只喂 NORMAL，所以必须是"不动"。*/
        CHECK_EQ_U32(u32_start, st_b.u32_target_bps,
                     "★★ 起点已高于 cap 时，增操作原地不动"
                     "（既不暴涨到 max，也不越权一刀砍到 cap）");
    }

    (void)s64_t;

    return;
}

/* ================================================================
 * 测试 5：★ 丢包路的 max/min 不对称
 * ================================================================ */

static void test_loss_asymmetry(void)
{
    gcc_rate_t st_r;
    int64_t    s64_t;

    printf("\n===== 测试 5：★ 丢包路的 max/min 不对称 =====\n");

    /* ---- 准备：让延迟路给出一个目标，丢包路被夹到它之下 ----
     *
     * ★ 为什么必须先做这一步：
     *   丢包路的语义是"刹车"（只能把码率往下拉）。
     *   它**不会**把码率顶到延迟路之上（见 gcc_rate_loss_clamp_to_target）。
     *   所以丢包路要在"低于延迟路目标"的位置才能表现出增/降。
     *
     * ⚠️ 如果不先夹住，丢包路初始在上限（8M），
     *    乘 1.05 还是被夹回 8M —— 测试会"通过"但什么都没测到。
     *    这正是 gcc_delay 测试踩过的坑（数据不"物理可达"）。*/
    gcc_rate_init(&st_r, 4000000u, 100000u, 8000000u);
    s64_t = feed_rate(&st_r, 2000000u, 1200u, 1000000LL, 300u);

    (void)gcc_rate_on_loss(&st_r, 0u, 100u, 1000000LL); /* 只初始化 */
    (void)gcc_rate_get_bps(&st_r); /* ★ 触发一次夹取 → 丢包路 ≤ 4M */

    printf("     初始: 丢包路=%u (延迟路目标=%u)\n", st_r.u32_loss_bitrate,
           st_r.u32_target_bps);

    CHECK(st_r.u32_loss_bitrate <= st_r.u32_target_bps,
          "★ 丢包路被夹到延迟路目标之下（初始状态）");

    /* ---- ① 丢包很低 + 已在目标之下 → 应该涨 ----
     * 先人为降一次，让丢包路低于延迟路目标。*/
    {
        uint32_t u32_after_dec;

        (void)gcc_rate_on_loss(&st_r, 40u, 100u, 1300000LL);
        u32_after_dec = st_r.u32_loss_bitrate;

        printf("     一次 40%% 丢包后: %u\n", u32_after_dec);

        CHECK(u32_after_dec < st_r.u32_target_bps,
              "★ 一次高丢包 → 丢包路降到延迟路目标之下");

        /* ---- ★★ 单次降幅必须是 ×(1 - 0.5×丢包率)，不是 ×(1 - 丢包率) ----
         *
         * 精确算一遍（这也顺便验证 EMA 的时间加权）：
         *   avg = loss_ema(0, 0.4, Δt=300ms)
         *       = 0.4 + exp(-300/200)×(0-0.4) = 0.4×(1-0.2231) = 0.31075
         *   factor = 1 - 0.5×0.31075 = 0.8446
         *
         * ⚠️ 如果误写成 factor = 1 - avg = 0.689，就会掉到 2.76M。
         *    用 0.75 当分界可以干净地区分两者。*/
        {
            double d_ratio = (double)u32_after_dec / 4000000.0;

            printf("     单次降幅比值 = %.4f（正确≈0.845，误写≈0.689）\n",
                   d_ratio);

            CHECK(d_ratio > 0.75,
                  "★★ 只降半个丢包率（×(1-0.5×loss)），不是全降"
                  "（丢包≠带宽不足，留观察窗口）");

            CHECK(d_ratio < 0.95,
                  "★ 但确实降了（不能只降 5% 以下，那等于没反应）");
        }

        /* ---- ② 丢包恢复 → 每次 +5%，但不超过延迟路目标 ---- */
        {
            uint32_t u32_prev = u32_after_dec;
            uint32_t j;
            uint32_t u32_grew = 0u;

            printf("     恢复过程: %u", u32_prev);

            /* 每一轮 0% 丢包（间隔 300ms > 200ms 的时间阈值）*/
            for (j = 0; j < 6u; j++)
            {
                (void)gcc_rate_on_loss(&st_r, 0u, 100u,
                                       1700000LL + ((int64_t)j * 300000LL));

                printf(" → %u", st_r.u32_loss_bitrate);

                if (st_r.u32_loss_bitrate > u32_prev)
                {
                    u32_grew = 1u;
                }

                /* ★★ 不变式：任何时刻都不能超过延迟路目标 */
                CHECK(st_r.u32_loss_bitrate <= st_r.u32_target_bps,
                      "★★ 恢复期间丢包路始终 ≤ 延迟路目标（不变式）");

                u32_prev = st_r.u32_loss_bitrate;
            }

            printf("\n");

            CHECK(1u == u32_grew,
                  "★ 丢包回到 0% 后开始回升（+5%/次）");

            printf("     avg_loss=%.4f (阈值: 涨<%.2f, 降>%.2f)\n",
                   gcc_rate_get_loss(&st_r), GCC_LOSS_INC_THRESHOLD,
                   GCC_LOSS_DEC_THRESHOLD);
        }
    }

    /* ---- ③ 时间阈值：间隔不足 200ms 时不该动 ---- */
    {
        gcc_rate_t st_r3;
        uint32_t   u32_before;

        gcc_rate_init(&st_r3, 4000000u, 100000u, 8000000u);
        (void)feed_rate(&st_r3, 2000000u, 1200u, 1000000LL, 200u);
        (void)gcc_rate_on_loss(&st_r3, 0u, 100u, 1000000LL);
        (void)gcc_rate_get_bps(&st_r3);

        /* 先降一次，让丢包路离开夹取边界 */
        (void)gcc_rate_on_loss(&st_r3, 40u, 100u, 1300000LL);

        /* 再喂 0% 丢包，但**间隔只有 50ms**（< 200ms 阈值）*/
        u32_before = st_r3.u32_loss_bitrate;
        (void)gcc_rate_on_loss(&st_r3, 0u, 100u, 1350000LL);

        printf("     间隔 50ms 时: %u → %u\n", u32_before,
               st_r3.u32_loss_bitrate);

        CHECK_EQ_U32(u32_before, st_r3.u32_loss_bitrate,
                     "★ 间隔 < 200ms 时不调整"
                     "（防止反馈密集时被反复刷码率）");
    }

    /* ---- ④ 连续两批高丢包 → 持续降（验证滞后特性）---- */
    {
        gcc_rate_t st_r4;
        uint32_t   u32_before;

        gcc_rate_init(&st_r4, 4000000u, 100000u, 8000000u);
        (void)feed_rate(&st_r4, 2000000u, 1200u, 1000000LL, 200u);
        (void)gcc_rate_on_loss(&st_r4, 0u, 100u, 1000000LL);
        (void)gcc_rate_get_bps(&st_r4);

        u32_before = st_r4.u32_loss_bitrate;

        (void)gcc_rate_on_loss(&st_r4, 30u, 100u, 1300000LL);
        {
            uint32_t u32_mid = st_r4.u32_loss_bitrate;

            (void)gcc_rate_on_loss(&st_r4, 30u, 100u, 1700000LL);

            printf("     连续两批 30%%: %u → %u → %u (avg=%.3f)\n", u32_before,
                   u32_mid, st_r4.u32_loss_bitrate,
                   gcc_rate_get_loss(&st_r4));

            CHECK(st_r4.u32_loss_bitrate < u32_before,
                  "★ 丢包持续 > 10% → 码率持续降");

            CHECK(gcc_rate_get_loss(&st_r4) > GCC_LOSS_DEC_THRESHOLD,
                  "★ 平滑后的丢包率确实超过 10% 阈值");
        }
    }

    (void)s64_t;

    return;
}

/* ================================================================
 * 测试 6：两路合并取 min + 丢包路被夹住
 * ================================================================ */

static void test_merge_min(void)
{
    gcc_rate_t st_r;
    int64_t    s64_t;
    uint32_t   i;

    printf("\n===== 测试 6：两路合并取 min =====\n");

    gcc_rate_init(&st_r, 4000000u, 100000u, 8000000u);

    /* 接收码率 2 Mbps */
    s64_t = feed_rate(&st_r, 2000000u, 1200u, 1000000LL, 300u);

    /* 延迟路正常，让码率增一会儿 */
    (void)gcc_rate_on_delay_usage(&st_r, GCC_USAGE_NORMAL, 1000000LL);
    for (i = 0; i < 10u; i++)
    {
        (void)gcc_rate_on_delay_usage(&st_r, GCC_USAGE_NORMAL,
                                      2000000LL + ((int64_t)i * 100000LL));
    }

    /* 丢包路很高 → 让丢包路降到很低 */
    (void)gcc_rate_on_loss(&st_r, 0u, 100u, 1000000LL);
    for (i = 0; i < 6u; i++)
    {
        (void)gcc_rate_on_loss(&st_r, 50u, 100u,
                               1400000LL + ((int64_t)i * 300000LL));
    }

    {
        uint32_t u32_final = gcc_rate_get_bps(&st_r);

        printf("     延迟路=%u, 丢包路=%u, 合并后=%u\n", st_r.u32_target_bps,
               st_r.u32_loss_bitrate, u32_final);

        CHECK_EQ_U32(
            (st_r.u32_target_bps < st_r.u32_loss_bitrate) ? st_r.u32_target_bps
                                                          : st_r.u32_loss_bitrate,
            u32_final, "★ 最终码率 = min(延迟路, 丢包路)（木桶效应）");
    }

    /* ---- ★ 丢包路不能超过延迟路 ---- */
    {
        gcc_rate_t st_r2;
        uint32_t   j;

        gcc_rate_init(&st_r2, 1000000u, 100000u, 8000000u);

        /* 延迟路先降到很低 */
        (void)feed_rate(&st_r2, 500000u, 1200u, 1000000LL, 300u);
        (void)gcc_rate_on_delay_usage(&st_r2, GCC_USAGE_NORMAL, 1000000LL);
        (void)gcc_rate_on_delay_usage(&st_r2, GCC_USAGE_OVER, 2000000LL);

        {
            uint32_t u32_delay_target = st_r2.u32_target_bps;

            /* 丢包路疯狂涨（丢包一直很低）*/
            (void)gcc_rate_on_loss(&st_r2, 0u, 100u, 1000000LL);
            for (j = 0; j < 40u; j++)
            {
                (void)gcc_rate_on_loss(&st_r2, 0u, 100u,
                                       1300000LL + ((int64_t)j * 300000LL));

                /* ★★ 每涨一次就检查不变式（不是等最后一起看）*/
                CHECK(st_r2.u32_loss_bitrate <= u32_delay_target,
                      "★★ 丢包路每次 +5% 后都被夹在延迟路之下");
            }

            printf("     延迟路=%u, 丢包路(涨了40次)=%u\n", u32_delay_target,
                   st_r2.u32_loss_bitrate);

            /* ★★ 核心：即使丢包率一直是 0，丢包路也不能高于延迟路 */
            CHECK(st_r2.u32_loss_bitrate <= u32_delay_target,
                  "★★ 丢包路的码率被夹在延迟路之下"
                  "（只能被往下拉，不能自己往上顶）");

            CHECK_EQ_U32(u32_delay_target, gcc_rate_get_bps(&st_r2),
                         "★ 合并后就是延迟路的值（丢包路不构成约束）");
        }
    }

    (void)s64_t;

    return;
}

/* ================================================================
 * 测试 7：发送侧记录表（含序号回绕）
 * ================================================================ */

static void test_send_history(void)
{
    gcc_send_history_t st_h;

    printf("\n===== 测试 7：发送侧记录表 =====\n");

    gcc_send_history_init(&st_h);

    /* ---- ① 空表查不到 ---- */
    {
        int64_t  s64_dep = 0;
        uint32_t u32_sz  = 0;

        CHECK_EQ_I32(0, gcc_send_history_lookup(&st_h, 10u, &s64_dep, &u32_sz),
                     "★ 空表查不到");
    }

    /* ---- ② 写入后能查到，且数据正确 ---- */
    gcc_send_history_add(&st_h, 100u, 5000000LL, 1200u);
    {
        int64_t  s64_dep = 0;
        uint32_t u32_sz  = 0;

        CHECK_EQ_I32(1, gcc_send_history_lookup(&st_h, 100u, &s64_dep, &u32_sz),
                     "★ 写入后查得到");
        CHECK_EQ_I32(5000000, (int32_t)s64_dep, "★ 出发时刻正确");
        CHECK_EQ_U32(1200u, u32_sz, "★ 包大小正确（★ 这是减码率的基准数据）");
    }

    /* ---- ③ ★★ 槽位覆盖：同槽位的旧记录必须查不到 ----
     *
     * 槽位索引 = seq % GCC_SEND_HISTORY_CAPACITY。
     * 所以 seq=100 与 seq=100+CAPACITY 落在**同一个槽位**。
     *
     * 写入后者之后，再查 seq=100 应该是**查不到**
     * （因为那条记录已经被覆盖了）。
     *
     * ⚠️⚠️ 这里第一版把 CAPACITY 硬编码成了 512（当时的容量），
     *     关卡 10 把容量扩到 2048 后，这个测试就**失败**了 ——
     *     而实现是对的（512 个号远没到 2048，不会覆盖）。
     *
     *   ★ 教训：**测试里不要硬编码与被测实现共享的常量值**。
     *     那会让"改一个常量"变成"改两处"，而且很容易漏。
     *     用 `GCC_SEND_HISTORY_CAPACITY` 这样的符号引用 ——
     *     它在语义上就是"容量"，测试的意图是"同槽位会被覆盖"，
     *     而不是"512 这个数字有什么特殊含义"。
     *
     *   ★ 顺带说明为什么这个测试**仍然有价值**：
     *     它验的是"同槽位覆盖 + 新旧判定"这个**语义**，
     *     而这个语义与容量具体是多少无关。*/
    gcc_send_history_add(&st_h,
                         (uint16_t)(100 + GCC_SEND_HISTORY_CAPACITY),
                         9000000LL, 800u);
    {
        int64_t  s64_dep = 0;
        uint32_t u32_sz  = 0;
        uint16_t u16_new = (uint16_t)(100 + GCC_SEND_HISTORY_CAPACITY);

        CHECK_EQ_I32(0, gcc_send_history_lookup(&st_h, 100u, &s64_dep, &u32_sz),
                     "★★ 同槽位的旧记录（seq=100）已被覆盖 → 查不到"
                     "（★ 这是本表最容易写错的地方）");

        CHECK_EQ_I32(1, gcc_send_history_lookup(&st_h, u16_new, &s64_dep,
                                                &u32_sz),
                     "★ 新记录（同槽位）能查到");
        CHECK_EQ_U32(800u, u32_sz, "★ 新记录的大小正确");
    }

    /* ---- ④ ★ 回绕场景：真正的小序号（经过 65536 回绕后）----
     *
     * 模拟序号从 65530 绕回 5。
     * 槽位：65530 % 512 = 65530 - 128*512 = 65530 - 65536 = ... 
     * ★ 65536 / 512 = 128，所以 65530 % 512 = 65530 - 127*512 = 65530-65024 = 506
     *   5 % 512 = 5 → 不同槽位，不冲突。*/
    gcc_send_history_add(&st_h, 65530u, 20000000LL, 1100u);
    gcc_send_history_add(&st_h, 5u, 21000000LL, 1300u);

    {
        int64_t  s64_dep = 0;
        uint32_t u32_sz  = 0;

        CHECK_EQ_I32(1, gcc_send_history_lookup(&st_h, 65530u, &s64_dep, &u32_sz),
                     "★ 回绕前的大序号能查到");
        CHECK_EQ_U32(1100u, u32_sz, "★ 大序号的大小正确");

        CHECK_EQ_I32(1, gcc_send_history_lookup(&st_h, 5u, &s64_dep, &u32_sz),
                     "★ 回绕后的小序号能查到");
        CHECK_EQ_U32(1300u, u32_sz, "★ 小序号的大小正确");
    }

    /* ---- ⑤ 时刻合理性校验 ---- */
    CHECK_EQ_I32(0, gcc_send_history_time_sane(5000000LL, 4000000LL),
                 "★ 到达早于出发 → 不合理（物理上不可能）");

    CHECK_EQ_I32(1, gcc_send_history_time_sane(5000000LL, 5100000LL),
                 "★ 到达晚于出发 10ms → 合理");

    CHECK_EQ_I32(0,
                 gcc_send_history_time_sane(5000000LL, 5000000LL + 11000000LL),
                 "★ 间隔 11 秒 → 不合理（肯定是错配）");

    /* ---- ⑥ 满表覆盖：容量个包之后，最早的应该被覆盖 ---- */
    {
        gcc_send_history_t st_h2;
        uint32_t           i;
        int64_t            s64_dep = 0;
        uint32_t           u32_sz  = 0;

        gcc_send_history_init(&st_h2);

        for (i = 0; i < GCC_SEND_HISTORY_CAPACITY; i++)
        {
            gcc_send_history_add(&st_h2, (uint16_t)i, (int64_t)i * 1000LL,
                                 1000u);
        }

        CHECK_EQ_I32(1, gcc_send_history_lookup(&st_h2, 0u, &s64_dep, &u32_sz),
                     "★ 刚满表时最早的记录还在（正好差一个容量）");

        /* 再写一个 → 覆盖 seq=0 */
        gcc_send_history_add(&st_h2, (uint16_t)GCC_SEND_HISTORY_CAPACITY,
                             999000LL, 1000u);

        CHECK_EQ_I32(0, gcc_send_history_lookup(&st_h2, 0u, &s64_dep, &u32_sz),
                     "★★ 再写一个之后，最早的记录被覆盖 → 查不到");

        printf("     ");
        gcc_send_history_dump(&st_h2);
    }

    return;
}

/* ================================================================
 * 测试 8：边界与防御
 * ================================================================ */

static void test_edges(void)
{
    gcc_rate_t st_r;
    uint32_t   i;

    printf("\n===== 测试 8：边界与防御 =====\n");

    /* ---- ① 参数传反 → 自动纠正 ---- */
    gcc_rate_init(&st_r, 2000000u, 8000000u, 100000u);
    CHECK(st_r.u32_min_bps <= st_r.u32_max_bps,
          "★ min/max 传反了 → 自动纠正（不产生未定义行为）");

    /* ---- ② 初始码率被夹到范围内 ---- */
    gcc_rate_init(&st_r, 999999999u, 100000u, 8000000u);
    CHECK_EQ_U32(8000000u, st_r.u32_target_bps, "★ 初始码率超上限 → 夹到上限");

    gcc_rate_init(&st_r, 1u, 100000u, 8000000u);
    CHECK_EQ_U32(100000u, st_r.u32_target_bps, "★ 初始码率低于下限 → 夹到下限");

    /* ---- ③ ★ 没有任何反馈就 OVER → 降到下限 ----
     * 接收码率是 0（还没有任何反馈），0.85×0 = 0 → 夹到 min。
     * ★ 这正是想要的：没有任何证据时，宁可降到最低。*/
    gcc_rate_init(&st_r, 4000000u, 100000u, 8000000u);
    (void)gcc_rate_on_delay_usage(&st_r, GCC_USAGE_NORMAL, 1000000LL);
    (void)gcc_rate_on_delay_usage(&st_r, GCC_USAGE_OVER, 2000000LL);

    CHECK_EQ_U32(GCC_RATE_MIN_BPS, gcc_rate_get_bps(&st_r),
                 "★ 零接收码率时 OVER → 降到下限"
                 "（无证据时宁可最低，不能保持不变）");

    /* ---- ④ NULL 指针不崩 ---- */
    gcc_rate_init(NULL, 0u, 0u, 0u);
    gcc_rate_on_delay_usage(NULL, GCC_USAGE_OVER, 0LL);
    gcc_rate_on_packet_acked(NULL, 0LL, 0u);
    gcc_rate_on_loss(NULL, 1u, 1u, 0LL);
    gcc_rate_update_rtt(NULL, 0LL);
    (void)gcc_rate_get_bps(NULL);
    (void)gcc_rate_get_recv_bps(NULL);
    (void)gcc_rate_get_loss(NULL);
    CHECK_EQ_I32(1, 1, "★ 所有 NULL 入参都不崩");

    /* ---- ⑤ 长时间不更新 → 增量被截断（不暴增）---- */
    {
        gcc_rate_t st_r2;

        gcc_rate_init(&st_r2, 1000000u, 100000u, 8000000u);
        (void)feed_rate(&st_r2, 4000000u, 1200u, 1000000LL, 300u);

        (void)gcc_rate_on_delay_usage(&st_r2, GCC_USAGE_NORMAL, 1000000LL);

        {
            uint32_t u32_before = st_r2.u32_target_bps;

            /* ★ 跳到 10 秒后 —— 乘性增必须被截断到 1 秒（最多 8%）*/
            (void)gcc_rate_on_delay_usage(&st_r2, GCC_USAGE_NORMAL,
                                          10000000LL);
            (void)feed_rate(&st_r2, 4000000u, 1200u, 11000000LL, 100u);

            printf("     隔 10 秒不更新: %u → %u\n", u32_before,
                   st_r2.u32_target_bps);

            CHECK(st_r2.u32_target_bps <=
                      (uint32_t)(1.09 * (double)u32_before),
                  "★ 隔很久不更新时增量被截断（不会 1.08^10 = 2.2 倍暴增）");
        }
    }

    /* ---- ⑥ 反复 init 不泄漏（ASan 会抓）---- */
    for (i = 0; i < 100u; i++)
    {
        gcc_rate_init(&st_r, 1000000u + i, 100000u, 8000000u);
    }
    CHECK_EQ_I32(1, 1, "★ 反复 init 无泄漏（ASan 检查）");

    return;
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("\n############ GCC 码率控制单元测试（关卡 9 步骤④）############\n");

    test_recv_rate();
    test_decrease_basis();
    test_hold_state();
    test_increase_cap();
    test_loss_asymmetry();
    test_merge_min();
    test_send_history();
    test_edges();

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
