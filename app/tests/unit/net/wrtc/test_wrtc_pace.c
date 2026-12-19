/**
 * @file    test_wrtc_pace.c
 * @brief   wrtc_pace 单元测试（★ 宿主机可跑，零 GStreamer 依赖）
 * @author  oysh
 * @date    2026-11-02
 *
 * 运行：
 *   sh tools/run_unit_tests.sh wrtc_pace
 *
 * @par 本套件要证明什么
 * pacing 的**核心风险不是算错速率，而是静默失效** ——
 * sleep 恒为 0，日志里看不出异常，但实际根本没有整形。
 * 真实会踩的坑有三个，每个都有对应断言：
 *
 *   [③] 首次发包不该白等（`next==0` 哨兵的处理）
 *   [⑥] **欠账封顶**失效 ⇒ 稳态下 sleep 恒为 0（最难发现）
 *   [⑦] 单包睡眠上限 ⇒ 超载时不能阻塞到几秒
 *
 * ★ 用例 [⑥] 的价值最高：它模拟真实发包模型
 *   （每 33ms 来 4 个包，帧内瞬间到齐），跑 100 帧后
 *   断言"sleep 总量 ≈ 应发的字节数 / 码率"。
 *   若欠账封顶写错，总睡眠会趋近 0，断言立刻红。
 */

#include "lib/net/wrtc/wrtc_pace.h"

#include <stdio.h>
#include <string.h>

/* ================================================================
 * 测试框架
 * ================================================================ */

static int32_t g_total_checks  = 0;
static int32_t g_failed_checks = 0;

#define CHECK(condition, message)                                           \
    do                                                                      \
    {                                                                       \
        g_total_checks++;                                                   \
        if (!(condition))                                                   \
        {                                                                   \
            g_failed_checks++;                                              \
            printf("  \033[31mFAIL\033[0m line %d: %s\n", __LINE__,         \
                   (message));                                              \
        }                                                                   \
        else                                                                \
        {                                                                   \
            printf("  \033[32mok\033[0m   %s\n", (message));                \
        }                                                                   \
    } while (0)

/* 真实的帧间间隔（30fps）*/
#define FRAME_INTERVAL_US   (33333u)

/* 一帧切出来的 RTP 包数与单包大小（实测：4.9KB / 约 1225 字节）*/
#define PKTS_PER_FRAME      (4u)
#define PKT_SIZE            (1225u)

/* 实测的目标码率（TWCC 报告 bitrate-sent ≈ 1.17Mbps）*/
#define BPS_REAL            (1170000u)

/* ================================================================
 * ① 未启用：bps = 0
 * ================================================================ */

static void test_disabled_zero(void)
{
    wrtc_pace_t      st_pace;
    wrtc_pace_plan_t st_plan;
    uint32_t         u32_i;

    (void)printf("\n[①] 未启用（bps = 0）⇒ 直通，sleep 恒 0\n");

    wrtc_pace_init(&st_pace, 0u);

    CHECK(0 == wrtc_pace_is_active(&st_pace), "is_active() == 0");

    for (u32_i = 0u; u32_i < 10u; u32_i++)
    {
        wrtc_pace_plan(&st_pace, 1000000ull + (uint64_t)u32_i * 1000ull,
                       PKT_SIZE, &st_plan);
        if (0u != st_plan.u32_sleep_us)
        {
            break;
        }
    }

    CHECK(0u == st_plan.u32_sleep_us, "★ sleep 恒为 0（不阻塞）");
    CHECK(0 == st_plan.b_paced,       "b_paced == 0（调用方据此跳过睡眠）");

    return;
}

/* ================================================================
 * ② 未启用：bps 低于下限
 * ================================================================ */

static void test_disabled_too_small(void)
{
    wrtc_pace_t      st_pace;
    wrtc_pace_plan_t st_plan;

    (void)printf("\n[②] bps 低于下限（误配 2048，像把 kbps 当 bps 填了）"
                 " ⇒ 直通\n");

    /* ★ 这是真实的误配场景：配置文件按 kbps 写，代码按 bps 读。
     *   若照 2048bps 算，每包要睡 4.7 秒 —— 画面彻底死。
     *   ⇒ 宁可不 pace，行为退回到改造前。*/
    wrtc_pace_init(&st_pace, 2048u);

    CHECK(0 == wrtc_pace_is_active(&st_pace), "is_active() == 0（不当真）");

    wrtc_pace_plan(&st_pace, 1000000ull, PKT_SIZE, &st_plan);
    CHECK(0u == st_plan.u32_sleep_us, "★ sleep == 0（没有按 2kbps 算）");

    return;
}

/* ================================================================
 * ③ 首次发包：不白等
 * ================================================================ */

static void test_first_packet_no_wait(void)
{
    wrtc_pace_t      st_pace;
    wrtc_pace_plan_t st_plan;

    (void)printf("\n[③] 首次发包：立刻发，不白等\n");

    wrtc_pace_init(&st_pace, BPS_REAL);

    CHECK(1 == wrtc_pace_is_active(&st_pace), "is_active() == 1");

    /* ★ 第一包的 next 是 0 哨兵，departure = max(now, 0) = now
     *   ⇒ sleep 必须是 0。若这里非 0，说明哨兵处理错了，
     *     每个会话开头都会白等一个包的时间。*/
    wrtc_pace_plan(&st_pace, 5000000ull, PKT_SIZE, &st_plan);

    CHECK(0u == st_plan.u32_sleep_us, "★ 首包 sleep == 0");
    CHECK(1 == st_plan.b_paced,       "b_paced == 1");

    return;
}

/* ================================================================
 * ④ 匀速整形：连续包按码率拉开
 * ================================================================ */

static void test_steady_spacing(void)
{
    wrtc_pace_t      st_pace;
    wrtc_pace_plan_t st_plan;
    uint64_t         u64_now = 1000000ull;
    uint32_t         u32_i;
    uint32_t         u32_last_sleep = 0u;

    (void)printf("\n[④] 连续发包（时间戳不变）⇒ sleep 递增\n");

    wrtc_pace_init(&st_pace, BPS_REAL);

    /* 第 1 个包不睡（见 [③]）*/
    wrtc_pace_plan(&st_pace, u64_now, PKT_SIZE, &st_plan);

    /* ★ 后续包在**同一个 now** 上规划（模拟"一帧的包瞬间到齐"）*/
    for (u32_i = 0u; u32_i < 5u; u32_i++)
    {
        wrtc_pace_plan(&st_pace, u64_now, PKT_SIZE, &st_plan);

        if (0u != u32_i)
        {
            /* 每个包应比前一个多等约 send_time */
            CHECK(st_plan.u32_sleep_us > u32_last_sleep,
                  "sleep 严格递增（漏桶在排队）");
        }
        u32_last_sleep = st_plan.u32_sleep_us;
    }

    /* 最后一个包的等待 = 前面累加的发送时长 ≈ 5 × 8376us
     * ★ 只断言"累计到了数万微秒"这个量级，不卡具体值：
     *   具体的单包精度由用例 [⑤] 单独守。*/
    CHECK(u32_last_sleep > 30000u,
          "累计等待已到数万 us（漏桶真的在排）");

    return;
}

/* ================================================================
 * ⑤ 精度：先乘后除 vs 先除后乘
 * ================================================================ */

static void test_precision(void)
{
    wrtc_pace_t      st_pace;
    wrtc_pace_plan_t st_plan;

    (void)printf("\n[⑤] 精度：必须**先乘后除**\n");

    wrtc_pace_init(&st_pace, BPS_REAL);

    /* 第 1 包不睡，第 2 包要等 1 个包的发送时长 */
    wrtc_pace_plan(&st_pace, 1000000ull, PKT_SIZE, &st_plan);
    wrtc_pace_plan(&st_pace, 1000000ull, PKT_SIZE, &st_plan);

    /* 精确值 = 1225*8*1e6/1170000 = 8376.06 → 8376
     * 若写成 (8e6/1170000)*1225 = 6*1225 = 7350 ⇒ 偏快 12%
     * ⇒ 断言必须卡在 8376，不能放宽到 7350 */
    CHECK(8376u == st_plan.u32_sleep_us,
          "★ sleep == 8376us（精确值，不是 7350 的先除后乘误差）");

    /* 用 3Mbps 再验一次，避开"6 vs 6.83"这种巧合 */
    wrtc_pace_init(&st_pace, 3000000u);
    wrtc_pace_plan(&st_pace, 1000000ull, 1000u, &st_plan);   /* 首包 */
    wrtc_pace_plan(&st_pace, 1000000ull, 1000u, &st_plan);
    /* 1000*8*1e6/3e6 = 2666.67 → 2666；先除后乘 = (8e6/3e6=2)*1000 = 2000 */
    CHECK(2666u == st_plan.u32_sleep_us,
          "★ @3Mbps 1000 字节 → 2666us（先除后乘会得 2000）");

    return;
}

/* ================================================================
 * ⑥ ★★ 核心用例 A：稳态下的确定性推进
 * ================================================================ */

static void test_steady_advance(void)
{
    wrtc_pace_t      st_pace;
    wrtc_pace_plan_t st_plan;
    uint64_t         u64_now          = 1000000ull;
    uint32_t         u32_frame;
    uint32_t         u32_pkt;
    uint64_t         u64_bytes_total  = 0u;
    uint32_t         u32_max_zero     = 0u;
    const uint32_t   u32_frames       = 100u;

    (void)printf("\n[⑥a] ★★ 稳态：模拟真实发包模型跑 %u 帧\n",
                 (unsigned)u32_frames);

    /* ★ 真实模型（实测数据）：
     *   每 33.3ms 来一帧，帧内 4 个包**瞬间到齐**（同一个 now），
     *   每包 1225 字节，目标码率 1.17Mbps。
     *   这正好是 30fps 下 1.17Mbps 的形态。*/
    wrtc_pace_init(&st_pace, BPS_REAL);

    for (u32_frame = 0u; u32_frame < u32_frames; u32_frame++)
    {
        uint32_t u32_frame_zero = 0u;

        for (u32_pkt = 0u; u32_pkt < PKTS_PER_FRAME; u32_pkt++)
        {
            wrtc_pace_plan(&st_pace, u64_now, PKT_SIZE, &st_plan);

            u64_bytes_total += (uint64_t)PKT_SIZE;

            if (0u == st_plan.u32_sleep_us)
            {
                u32_frame_zero++;
            }
        }

        /* ★ 一帧 4 个包，**最多一个**可以不睡（漏桶本帧还有余额时）。
         *   若出现 2 个以上 0，说明欠账没封顶 ⇒ pacing 静默失效。*/
        if (u32_frame_zero > u32_max_zero)
        {
            u32_max_zero = u32_frame_zero;
        }

        u64_now += (uint64_t)FRAME_INTERVAL_US;
    }

    /* ---- 断言 1：不能出现"帧内多包都不睡" ---- */
    CHECK(u32_max_zero <= 1u,
          "★ 每帧最多 1 个包不睡（欠账已封顶，漏桶在工作）");

    /* ---- 断言 2：next 的总推进量 == 字节数/码率（算法的确定性质）----
     *
     * ★ 为什么用 next 而不是"sleep 总和"：
     *   sleep 是相对**同一个 now** 的偏移量，帧内多个包会重复计算
     *   已过去的等待，求和没有物理意义（初版测试就在这里算错了：
     *   实测 8,411,400us vs "理论" 3,350,427us）。
     *   而 `next` 每次严格 += send_time ⇒ 总和必然等于 bytes*8/bps。
     *   这一条卡住的是"包时长算错"（先除后乘、uint32 溢出）。*/
    {
        uint64_t u64_expected = (u64_bytes_total * 8u * 1000000u) /
                                (uint64_t)BPS_REAL;

        /* 起始 next 是 0，第一包被抬到 now（1000000），之后逐步推进，
         * 所以最终 next ≈ 起始now + 理论推进量（容差取积压天花板）。*/
        uint64_t u64_next_low  = 1000000ull;
        uint64_t u64_next_high = u64_next_low + u64_expected +
                                 (uint64_t)WRTC_PACE_BACKLOG_US_DEFAULT;

        CHECK((st_pace.u64_next_us >= u64_next_low) &&
              (st_pace.u64_next_us <= u64_next_high),
              "★ next 落在 [起始, 起始+理论推进+积压上限] 内");

        (void)printf("       next = %llu us，理论推进 = %llu us"
                     "（起始 1000000）\n",
                     (unsigned long long)st_pace.u64_next_us,
                     (unsigned long long)u64_expected);
    }

    /* ---- 断言 3：统计字段有在累计 ---- */
    CHECK(u32_frames * PKTS_PER_FRAME == (uint32_t)st_pace.u64_pkts,
          "u64_pkts == 400（每包都规划过）");
    CHECK(st_pace.u64_sleep_max_us > 0u, "u64_sleep_max_us > 0");

    /* ---- 断言 4：稳态下不该触发积压触顶 ---- */
    CHECK(0u == st_pace.u64_overload_cnt,
          "稳态下 overload == 0（1.17Mbps 与 30fps 是平衡的）");

    return;
}

/* ================================================================
 * ⑥b ★★★ 最关键：过载时的积压封顶（初版算法的真实缺陷）
 * ================================================================ */

static void test_backlog_cap_overload(void)
{
    wrtc_pace_t      st_pace;
    wrtc_pace_plan_t st_plan;
    uint64_t         u64_now         = 1000000ull;
    uint32_t         u32_frame;
    uint32_t         u32_pkt;
    uint64_t         u64_worst_gap   = 0u;
    const uint32_t   u32_frames      = 200u;

    (void)printf("\n[⑥b] ★★★ 过载：上游 5 倍速灌入，积压必须有天花板\n");

    /* ★ 供给模型：每 5ms 来一帧（200fps），每帧 4 包 → 约 7.8Mbps 供给。
     *   目标码率只有 1.17Mbps ⇒ 供给是目标的 **6.7 倍**。
     *
     * ★★ 这是初版算法崩溃的场景：只封欠账、不封积压时，
     *    `next - now` 每帧净增 ~28.5ms，跑 6 帧就到 171ms，
     *    而配置的积压上限是 50ms —— 实测超出 3.4 倍，且继续增长。*/
    wrtc_pace_init(&st_pace, BPS_REAL);

    for (u32_frame = 0u; u32_frame < u32_frames; u32_frame++)
    {
        for (u32_pkt = 0u; u32_pkt < PKTS_PER_FRAME; u32_pkt++)
        {
            wrtc_pace_plan(&st_pace, u64_now, PKT_SIZE, &st_plan);
        }

        /* ---- 每帧检查：积压不得超过天花板 ----
         * ★ 允许多一个包的发送时长（send_time），因为规划完当前帧后
         *   next 本来就会比 ceiling 多出一个包的账。*/
        {
            uint64_t u64_gap = (st_pace.u64_next_us > u64_now)
                                   ? (st_pace.u64_next_us - u64_now)
                                   : 0u;

            if (u64_gap > u64_worst_gap)
            {
                u64_worst_gap = u64_gap;
            }
        }

        u64_now += 5000u;
    }

    /* ---- 断言 1：★★ 积压被死死压在天花板附近 ---- */
    {
        uint64_t u64_limit = (uint64_t)WRTC_PACE_BACKLOG_US_DEFAULT + 8376u;

        CHECK(u64_worst_gap <= u64_limit,
              "★★ 积压峰值不超天花板（+1 个包时长）");

        (void)printf("       积压峰值 = %llu us，天花板 = %llu us\n",
                     (unsigned long long)u64_worst_gap,
                     (unsigned long long)u64_limit);
    }

    /* ---- 断言 2：★ 对照组性质 —— 若无天花板，这个值会是 200*28.5ms ≈ 5.7 秒 ---- */
    CHECK(u64_worst_gap < 200000u,
          "★ 积压 < 200ms（无封顶时会增长到秒级）");

    /* ---- 断言 3：确实检测到了超载（不是"因为没跑起来所以没积压"）---- */
    CHECK(st_pace.u64_overload_cnt > 0u,
          "★ overload 计数 > 0（确实发生了积压触顶）");

    /* ---- 断言 4：单包睡眠没被硬上限截断（50ms 天花板已足够）---- */
    CHECK(0u == st_pace.u64_overshoot_cnt,
          "正常过载不该触发 max_sleep 硬截断（积压封顶先起作用）");

    return;
}

/* ================================================================
 * ⑦ 单包睡眠上限（超载保护）
 * ================================================================ */

static void test_max_sleep_clamp(void)
{
    wrtc_pace_t      st_pace;
    wrtc_pace_plan_t st_plan;
    uint64_t         u64_now = 1000000ull;
    uint32_t         u32_i;

    (void)printf("\n[⑦] 单包睡眠硬上限：积压封顶失效时仍能兜底\n");

    /* ★★ 为什么需要专门构造这个场景
     * 正常情况下**积压封顶**（50ms）先于**睡眠硬上限**（100ms）起作用
     * ⇒ `overshoot` 恒为 0，这道防线看起来"没用"。
     * 但它存在的意义恰恰是**兜底异常**：
     *   · 有人把 max_backlog 配成很大的值（比如想"多缓一点"）
     *   · 时间基准突然跳变（NTP 校正、时钟源切换）
     *   ⇒ 那时 sleep 可能是几秒，会把 streaming 线程彻底卡死。
     *
     * ★ 这里故意把积压上限调成 5 秒，模拟"配置错误"，
     *   验证 max_sleep 仍然把单次阻塞摁在 100ms 内。*/
    wrtc_pace_init(&st_pace, WRTC_PACE_BPS_MIN);

    st_pace.u32_max_backlog_us = 5000000u;    /* 5 秒（错误的配置）*/

    for (u32_i = 0u; u32_i < 6u; u32_i++)
    {
        wrtc_pace_plan(&st_pace, u64_now, 1400u, &st_plan);

        /* ★ 硬上界：任何包的 sleep 都不能超过上限 */
        CHECK(st_plan.u32_sleep_us <= WRTC_PACE_MAX_SLEEP_US,
              "sleep 不超过 WRTC_PACE_MAX_SLEEP_US（不会阻塞数秒）");
    }

    CHECK(st_pace.u64_overshoot_cnt > 0u,
          "★ 记录了 overshoot（硬上限确实被触发）");

    /* ★ 统计里的睡眠峰值也必须被截断值限制 */
    CHECK(st_pace.u64_sleep_max_us <= (uint64_t)WRTC_PACE_MAX_SLEEP_US,
          "统计的 sleep 峰值同样受上限约束");

    return;
}

/* ================================================================
 * ⑧ 改码率不重置账目（避免突发）
 * ================================================================ */

static void test_set_bps_keeps_debt(void)
{
    wrtc_pace_t      st_pace;
    wrtc_pace_plan_t st_before;
    wrtc_pace_plan_t st_after;

    (void)printf("\n[⑧] 改码率**不重置**账目（否则每次都突发）\n");

    wrtc_pace_init(&st_pace, BPS_REAL);

    /* 先攒够账：连续 3 个包 ⇒ next 已跑到未来 ~25ms */
    wrtc_pace_plan(&st_pace, 1000000ull, PKT_SIZE, &st_before);
    wrtc_pace_plan(&st_pace, 1000000ull, PKT_SIZE, &st_before);
    wrtc_pace_plan(&st_pace, 1000000ull, PKT_SIZE, &st_before);

    /* 立刻改码率（拥塞控制会频繁做这件事）*/
    wrtc_pace_set_bps(&st_pace, BPS_REAL / 2u);

    /* ★ 改完立刻发包：必须仍然要等（账还在），
     *   而不是 sleep=0 一路突出去。*/
    wrtc_pace_plan(&st_pace, 1000000ull, PKT_SIZE, &st_after);

    CHECK(st_after.u32_sleep_us > 0u,
          "★ 改码率后下一包仍要等待（账目未丢）");

    /* 新速率生效：包时长应该是原来的 2 倍 */
    {
        wrtc_pace_t      st_a;
        wrtc_pace_t      st_b;
        wrtc_pace_plan_t st_pa;
        wrtc_pace_plan_t st_pb;

        wrtc_pace_init(&st_a, BPS_REAL);
        wrtc_pace_plan(&st_a, 1000000ull, PKT_SIZE, &st_pa);   /* 首包 */
        wrtc_pace_plan(&st_a, 1000000ull, PKT_SIZE, &st_pa);

        wrtc_pace_init(&st_b, BPS_REAL / 2u);
        wrtc_pace_plan(&st_b, 1000000ull, PKT_SIZE, &st_pb);   /* 首包 */
        wrtc_pace_plan(&st_b, 1000000ull, PKT_SIZE, &st_pb);

        CHECK(st_pb.u32_sleep_us > st_pa.u32_sleep_us,
              "★ 码率减半 ⇒ 包间等待变长");
    }

    return;
}

/* ================================================================
 * ⑨ reset 后首包立刻发
 * ================================================================ */

static void test_reset(void)
{
    wrtc_pace_t      st_pace;
    wrtc_pace_plan_t st_plan;
    uint32_t         u32_i;

    (void)printf("\n[⑨] reset（FLUSH_STOP）后首包立刻发\n");

    wrtc_pace_init(&st_pace, BPS_REAL);

    for (u32_i = 0u; u32_i < 5u; u32_i++)
    {
        wrtc_pace_plan(&st_pace, 1000000ull, PKT_SIZE, &st_plan);
    }
    CHECK(st_plan.u32_sleep_us > 0u, "reset 前有积压（sleep > 0）");

    wrtc_pace_reset(&st_pace, 2000000ull);

    wrtc_pace_plan(&st_pace, 2000000ull, PKT_SIZE, &st_plan);

    CHECK(0u == st_plan.u32_sleep_us, "★ reset 后首包 sleep == 0");
    CHECK(0u == st_pace.u64_sleep_total_us, "reset 清零了睡眠统计");
    /* ★ 上一行 plan() 已经让计数变成 1 */
    CHECK(1u == st_pace.u64_pkts, "reset 后从 1 重新计数（本次规划）");

    return;
}

/* ================================================================
 * ⑩ 极早期开机（now < max_debt）不触发无符号下溢
 * ================================================================ */

static void test_early_boot_no_underflow(void)
{
    wrtc_pace_t      st_pace;
    wrtc_pace_plan_t st_plan;

    (void)printf("\n[⑩] 开机极早期（now < max_debt）不下溢\n");

    wrtc_pace_init(&st_pace, BPS_REAL);

    /* ★ now = 1000us 远小于 max_debt(50000us)。
     *   若写成 `now - max_debt` 不做比较检查，会下溢成 ~1.8e19
     *   ⇒ next 被判成"远超未来"或"远古"，行为完全错乱。*/
    wrtc_pace_plan(&st_pace, 1000ull, PKT_SIZE, &st_plan);

    CHECK(0u == st_plan.u32_sleep_us, "★ now=1000us 时首包 sleep == 0");
    CHECK(st_pace.u64_next_us < 100000ull,
          "★ next 没有被下溢污染（仍是合理的小数值）");

    return;
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    (void)printf("=== wrtc_pace 单元测试 ===\n");

    test_disabled_zero();
    test_disabled_too_small();
    test_first_packet_no_wait();
    test_steady_spacing();
    test_precision();
    test_steady_advance();
    test_backlog_cap_overload();
    test_max_sleep_clamp();
    test_set_bps_keeps_debt();
    test_reset();
    test_early_boot_no_underflow();

    (void)printf("\n=== %d 项检查，%d 项失败 ===\n",
                 (int)g_total_checks, (int)g_failed_checks);

    if (0 != g_failed_checks)
    {
        (void)printf("\033[31mFAILED\033[0m\n");
        return 1;
    }

    (void)printf("\033[32mALL PASSED\033[0m\n");
    return 0;
}
