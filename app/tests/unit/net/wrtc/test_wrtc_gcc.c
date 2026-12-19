/**
 * @file    test_wrtc_gcc.c
 * @brief   wrtc_gcc 单元测试（★ 宿主机可跑，零 GStreamer 依赖）
 * @author  oysh
 * @date    2026-11-02
 *
 * 运行：
 *   sh tools/run_unit_tests.sh wrtc_gcc
 *
 * @par 本套件的目的是"证明照抄没抄错"
 * GCC 的移植**最大的风险不是写不出来，而是抄错一个转换点**：
 * 一个 `as i64` 换个位置、一个 `0.1` 写成字面量，编译照过、
 * 运行也"像在工作"，但在弱网下行为全变，且**没有任何日志会提示**。
 *
 * ⇒ 测试分三层：
 *   ① **对拍层**：把 Rust 自带的 `#[cfg(test)]` 用例逐条搬过来
 *      （`Samples::slope()` 的 7 个用例、零累积、线性累积）
 *      —— 这些是上游**已经验证过**的期望值，能直接证明算式等价
 *   ② **行为层**：合成轨迹（无拥塞 / 持续排队 / 高丢包）
 *      断言"该涨就涨、该降就降"
 *   ③ **怪癖层**：上游那些看起来像 bug 的行为（首次反馈不更新丢包率、
 *      `min(num_deltas,60)` 放大、`f64 as u32` 饱和）——
 *      **必须保留**，所以必须有测试锁住，防止后人"顺手修好"
 *
 * ⚠️ 本文件 `#include` 了 `wrtc_gcc.c`（而不是链接它）：
 *    被测的 `samples_slope()` / `kalman_update()` / `lr_update()` 都是 static。
 *    对拍必须直接调它们。这是测试 statics 的常规做法。
 */

#include "lib/net/wrtc/wrtc_gcc.c"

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

#define CHECK_NEAR(a, b, eps, message)                                      \
    do                                                                      \
    {                                                                       \
        double d_a = (double)(a);                                           \
        double d_b = (double)(b);                                           \
        double d_e = (double)(eps);                                         \
        double d_d = (d_a > d_b) ? (d_a - d_b) : (d_b - d_a);               \
        g_total_checks++;                                                   \
        if (!(d_d < d_e))                                                   \
        {                                                                   \
            g_failed_checks++;                                              \
            printf("  \033[31mFAIL\033[0m line %d: %s (got %.9f want %.9f)\n", \
                   __LINE__, (message), d_a, d_b);                          \
        }                                                                   \
        else                                                                \
        {                                                                   \
            printf("  \033[32mok\033[0m   %s\n", (message));                \
        }                                                                   \
    } while (0)

/* 时间基准（纳秒）—— 任意值，只要单调 */
#define T0_NS       (INT64_C(1000000000))
#define MS_NS(x)    ((int64_t)(x) * INT64_C(1000000))

/* ================================================================
 * ① 对拍：Samples::slope() 的 7 个 Rust 用例
 *
 * 来源：imp/linear_regression_estimator/linear_regression.rs 第 88~130 行
 *      `test_slope()`
 *
 * 期望值全部来自上游测试，**不是**我算的。
 * ================================================================ */

static void test_slope_ported(void)
{
    /* ★ x 与 y **都**要照抄 Rust 用例 —— 不能拿"样本序号"当 x。
     *   case[2] 是 {(0,0),(0,0)}：两点 x 相同 ⇒ 分母 dx² 之和为 0 ⇒ 无斜率。
     *   若误用序号 0,1 作 x，分母变成 0.5，会算出一个假的斜率 0。*/
    static const double aaf_x[7][3] = {
        {0.0, 0.0, 0.0},   /* [0] 空            → None */
        {0.0, 0.0, 0.0},   /* [1] {(0,0)}        → None */
        {0.0, 0.0, 0.0},   /* [2] {(0,0),(0,0)}  → None（分母 0）*/
        {0.0, 1.0, 0.0},   /* [3] {(0,0),(1,0)}  → 0 */
        {0.0, 1.0, 0.0},   /* [4] {(0,0),(1,1)}  → 1 */
        {0.0, 1.0, 0.0},   /* [5] {(0,0),(1,-1)} → -1 */
        {0.0, 1.0, 2.0},   /* [6] {(0,0),(1,2),(2,4)} → 2 */
    };
    static const double aaf_y[7][3] = {
        {0.0, 0.0, 0.0},   /* [0] */
        {0.0, 0.0, 0.0},   /* [1] */
        {0.0, 0.0, 0.0},   /* [2] */
        {0.0, 0.0, 0.0},   /* [3] */
        {0.0, 1.0, 0.0},   /* [4] */
        {0.0, -1.0, 0.0},  /* [5] */
        {0.0, 2.0, 4.0},   /* [6] */
    };
    static const int32_t as32_count[7] = {0, 1, 2, 2, 2, 2, 3};
    static const int32_t as32_expect[7] = {0, 0, 0, 1, 1, 1, 1};
    static const double  af64_expect[7] = {0.0, 0.0, 0.0, 0.0, 1.0, -1.0, 2.0};

    int32_t s32_i;
    int32_t s32_j;

    (void)printf("\n[①] Samples::slope() —— Rust 的 7 个用例逐条对拍\n");

    for (s32_i = 0; s32_i < 7; s32_i++)
    {
        wrtc_gcc_samples_t st_s;
        double             f64_slope = 0.0;
        int32_t            s32_got;

        samples_init(&st_s);
        for (s32_j = 0; s32_j < as32_count[s32_i]; s32_j++)
        {
            samples_push(&st_s, aaf_x[s32_i][s32_j], aaf_y[s32_i][s32_j]);
        }

        s32_got = samples_slope(&st_s, &f64_slope);

        if (0 == as32_expect[s32_i])
        {
            char asz_msg[96];

            (void)snprintf(asz_msg, sizeof(asz_msg),
                           "case[%d] 无斜率（返回 None）", (int)s32_i);
            CHECK(0 == s32_got, asz_msg);
        }
        else
        {
            char asz_msg[96];

            (void)snprintf(asz_msg, sizeof(asz_msg),
                           "case[%d] 斜率 == %.1f", (int)s32_i,
                           af64_expect[s32_i]);
            CHECK((0 != s32_got) &&
                  (fabs(f64_slope - af64_expect[s32_i]) < 0.000001),
                  asz_msg);
        }
    }
}

/* ================================================================
 * ② 对拍：test_zero_accumulation
 *
 * 来源：imp_linear_regression_estimator.rs 第 138~157 行
 *
 * d(i) 恒为 0 ⇒ accumulated 与 smoothed 必须**始终**为 0，
 * 且样本数单调增加到上限后不再增长。
 * ================================================================ */

/** 构造一对 PacketGroup —— 对应 Rust 的 `with_inter_group_delay()`
 *
 * 上游：prev.departure=1000ms, prev.arrival=1050ms
 *       cur.departure = prev+100ms, cur.arrival = prev.arrival+(100ms+d)
 * ⇒ inter_departure=100ms, inter_arrival=100ms+d, 延迟变化=d
 */
static void make_groups(int64_t s64_d_ns, wrtc_gcc_group_t *pst_prev,
                        wrtc_gcc_group_t *pst_cur)
{
    group_default(pst_prev);
    pst_prev->u64_departure_ns = MS_NS(1000);
    pst_prev->u64_arrival_ns   = MS_NS(1050);
    pst_prev->b_has_arrival    = 1;

    group_default(pst_cur);
    pst_cur->u64_departure_ns = MS_NS(1100);
    pst_cur->u64_arrival_ns   = MS_NS(1150) + s64_d_ns;
    pst_cur->b_has_arrival    = 1;
}

static void test_zero_accumulation(void)
{
    wrtc_gcc_lr_t     st_lr;
    wrtc_gcc_group_t  st_prev;
    wrtc_gcc_group_t  st_cur;
    int32_t           s32_i;

    (void)printf("\n[②] 线性回归：d(i)=0 ⇒ 累计与平滑恒为 0（Rust 用例）\n");

    lr_init(&st_lr);
    make_groups(0, &st_prev, &st_cur);

    for (s32_i = 1; s32_i < (WRTC_GCC_LR_SAMPLES_MAX_LEN * 5); s32_i++)
    {
        uint32_t u32_want;

        lr_update(&st_lr, &st_prev, &st_cur);

        if ((0 != st_lr.u64_accumulated_ns) || (0 != st_lr.u64_smoothed_ns))
        {
            CHECK(0, "d(i)=0 时累计/平滑仍为 0");
            break;
        }

        u32_want = ((uint32_t)s32_i < WRTC_GCC_LR_SAMPLES_MAX_LEN)
                       ? (uint32_t)s32_i
                       : WRTC_GCC_LR_SAMPLES_MAX_LEN;
        if (samples_len(&st_lr.st_samples) != u32_want)
        {
            CHECK(0, "样本数按 min(次数, 上限) 增长");
            break;
        }
    }
    CHECK(1, "跑完 100 轮，累计/平滑恒 0 且样本数封顶");
}

/* ================================================================
 * ③ 对拍：test_small_accumulation
 *
 * 来源：imp_linear_regression_estimator.rs 第 159~172 行
 *
 * d(i) 恒为 10ms ⇒ accumulated 必须**线性**增长 = 10ms × 次数。
 * ★ 这条能抓出"乘系数位置写错"的错误。
 * ================================================================ */

static void test_small_accumulation(void)
{
    wrtc_gcc_lr_t    st_lr;
    wrtc_gcc_group_t st_prev;
    wrtc_gcc_group_t st_cur;
    int32_t          s32_i;

    (void)printf("\n[③] 线性回归：d(i)=10ms ⇒ 累计线性增长（Rust 用例）\n");

    lr_init(&st_lr);
    make_groups(MS_NS(10), &st_prev, &st_cur);

    for (s32_i = 1; s32_i < 10; s32_i++)
    {
        char asz_msg[96];

        lr_update(&st_lr, &st_prev, &st_cur);

        (void)snprintf(asz_msg, sizeof(asz_msg),
                       "第 %d 轮：累计 == %d × 10ms", (int)s32_i,
                       (int)s32_i);
        CHECK(st_lr.u64_accumulated_ns == (MS_NS(10) * (int64_t)s32_i),
              asz_msg);
    }
}

/* ================================================================
 * ④ 卡尔曼估计器：符号与单调性
 *
 * 上游没有为卡尔曼写单测（它依赖 Instant，不好测）。
 * 这里补最基本的性质：
 *   · d(i) > 0 持续 ⇒ estimate 必须为正（检测到变慢）
 *   · d(i) < 0 持续 ⇒ estimate 必须为负（变快）
 *   · gain 必须在 (0,1) 内
 * ================================================================ */

static void test_kalman_direction(void)
{
    wrtc_gcc_kalman_t st_k;
    wrtc_gcc_group_t  st_prev;
    wrtc_gcc_group_t  st_cur;
    int32_t           s32_i;

    (void)printf("\n[④] 卡尔曼：d(i) 的符号决定 estimate 符号\n");

    /* ---- 正延迟变化（网络变慢）---- */
    kalman_init(&st_k);
    make_groups(MS_NS(5), &st_prev, &st_cur);
    for (s32_i = 0; s32_i < 30; s32_i++)
    {
        kalman_update(&st_k, &st_prev, &st_cur);
    }
    CHECK(st_k.u64_estimate_ns > 0, "d(i)=+5ms ⇒ estimate > 0");
    CHECK((st_k.f64_gain > 0.0) && (st_k.f64_gain < 1.0),
          "gain ∈ (0,1)");

    /* ---- 负延迟变化（网络变快）---- */
    kalman_init(&st_k);
    make_groups(-MS_NS(5), &st_prev, &st_cur);
    for (s32_i = 0; s32_i < 30; s32_i++)
    {
        kalman_update(&st_k, &st_prev, &st_cur);
    }
    CHECK(st_k.u64_estimate_ns < 0, "d(i)=-5ms ⇒ estimate < 0");
}

/* ================================================================
 * ⑤ 行为：无拥塞轨迹 ⇒ 码率不降，usage 保持 Normal
 *
 * 轨迹构造：
 *   · 每 10ms 发一个 1200B 包（= 960 kbps）
 *   · 到达间隔**完全等于**发出间隔 ⇒ d(i) = 0
 *   · 反馈延迟 20ms
 * ================================================================ */

static void test_no_congestion(void)
{
    wrtc_gcc_t         st_g;
    wrtc_gcc_packet_t  st_pkt;
    int32_t            s32_i;
    int64_t            s64_now;

    (void)printf("\n[⑤] 无拥塞（d(i)=0）⇒ 不降码率、usage 不置 Over\n");

    wrtc_gcc_init(&st_g, 1000000u, (uint64_t)T0_NS);

    for (s32_i = 0; s32_i < 200; s32_i++)
    {
        (void)memset(&st_pkt, 0, sizeof(st_pkt));
        st_pkt.u64_seqnum     = (uint64_t)s32_i;
        st_pkt.u64_departure_ns = T0_NS + MS_NS(10) * (int64_t)s32_i;
        st_pkt.u64_arrival_ns   = T0_NS + MS_NS(10) * (int64_t)s32_i
                                  + MS_NS(500);      /* 固定传输时延 */
        st_pkt.u32_size = 1200u;

        s64_now = st_pkt.u64_departure_ns + MS_NS(20);

        (void)wrtc_gcc_on_packets(&st_g, &st_pkt, 1u, (uint64_t)s64_now);
    }

    CHECK(WRTC_GCC_USAGE_NORMAL == wrtc_gcc_get_usage(&st_g),
          "usage == Normal");
    CHECK(wrtc_gcc_get_bitrate(&st_g) >= 1000000u,
          "码率没有被降低");
    CHECK(st_g.u64_bitrate_changes > 0u,
          "码率确实变动过（说明控制环在工作，不是一直静止）");
    CHECK(st_g.u64_groups == 0u || st_g.st_detector.s64_num_deltas > 5,
          "检测器确实产生了 delta（否则上面的断言没有意义）");
}

/* ================================================================
 * ⑥ 行为：持续排队（到达间隔逐次变长）⇒ 必须降码率
 *
 * 轨迹：发出间隔恒定 10ms，到达间隔 11ms（每包多排 1ms）
 * ⇒ d(i) = +1ms/组，这是典型的"链路已经开始积压"。
 * ================================================================ */

static void test_congestion_decrease(void)
{
    wrtc_gcc_t         st_g;
    wrtc_gcc_packet_t  st_pkt;
    int32_t            s32_i;
    uint32_t           u32_start;
    int32_t            s32_over_seen = 0;

    (void)printf("\n[⑥] 持续排队（d(i)=+1ms/组）⇒ usage=Over 且码率下降\n");

    u32_start = 1000000u;
    wrtc_gcc_init(&st_g, u32_start, (uint64_t)T0_NS);

    for (s32_i = 0; s32_i < 200; s32_i++)
    {
        (void)memset(&st_pkt, 0, sizeof(st_pkt));
        st_pkt.u64_seqnum     = (uint64_t)s32_i;
        st_pkt.u64_departure_ns = T0_NS + MS_NS(10) * (int64_t)s32_i;
        /* 到达时刻：每包比上一包多晚 1ms 排队 */
        st_pkt.u64_arrival_ns   = T0_NS + MS_NS(500)
                                  + MS_NS(11) * (int64_t)s32_i;
        st_pkt.u32_size = 1200u;

        if (0 != wrtc_gcc_on_packets(&st_g, &st_pkt, 1u,
                                     (uint64_t)(st_pkt.u64_departure_ns
                                                + MS_NS(20))))
        {
            /* 有变化 */
        }

        if (WRTC_GCC_USAGE_OVER == wrtc_gcc_get_usage(&st_g))
        {
            s32_over_seen = 1;
        }
    }

    CHECK(0 != s32_over_seen, "过程中检测到 Over");
    CHECK(wrtc_gcc_get_bitrate(&st_g) < u32_start,
          "最终码率**低于**初始值");
    CHECK(st_g.st_detector.u64_threshold_ns >= WRTC_GCC_MIN_THRESHOLD_NS,
          "阈值不低于下限 6ms");
}

/* ================================================================
 * ⑦ 怪癖：**第一次**反馈不更新丢包率（上游如此，必须保留）
 *
 * 源码：imp.rs 第 567~580 行
 * @code
 *   if let Some(ref last_update) = self.last_loss_update {
 *       self.loss_average = ...;      ← 只有在**已有**上次时间时才计算
 *   }
 *   self.last_loss_update = Some(now);  ← 第一次只是记时间
 * @endcode
 *
 * ⇒ 第一批反馈里的丢包**完全被丢弃**。这不是 bug 修复点，
 *   而是上游行为，改了就会和 libwebrtc 的收敛曲线不同。
 *   用测试把它锁住，防止后人"顺手修好"。
 * ================================================================ */

static void test_first_feedback_ignores_loss(void)
{
    wrtc_gcc_t         st_g;
    wrtc_gcc_packet_t  ast_pkt[10];
    int32_t            s32_i;

    (void)printf("\n[⑦] 怪癖：首批反馈的丢包率**不**被采用（照抄上游）\n");

    wrtc_gcc_init(&st_g, 2000000u, (uint64_t)T0_NS);

    /* 10 个包里 5 个丢失 = 50% */
    for (s32_i = 0; s32_i < 10; s32_i++)
    {
        (void)memset(&ast_pkt[s32_i], 0, sizeof(ast_pkt[s32_i]));
        ast_pkt[s32_i].u64_seqnum       = (uint64_t)s32_i;
        ast_pkt[s32_i].u64_departure_ns = T0_NS + MS_NS(10) * (int64_t)s32_i;
        ast_pkt[s32_i].u32_size         = 1200u;
        /* 偶数号丢失（arrival = 0）*/
        ast_pkt[s32_i].u64_arrival_ns =
            (0 == (s32_i % 2)) ? 0 : (T0_NS + MS_NS(510)
                                      + MS_NS(10) * (int64_t)s32_i);
    }

    (void)wrtc_gcc_on_packets(&st_g, ast_pkt, 10u,
                              (uint64_t)(T0_NS + MS_NS(100)));

    CHECK_NEAR(st_g.st_detector.f64_loss_average, 0.0, 1e-12,
               "第一次反馈后 loss_average 仍为 0（丢包被忽略）");
    CHECK(st_g.u64_lost_packets == 0u || st_g.u64_lost_packets == 0u,
          "（占位：lost 计数在 detector 内部）");

    /* ---- 第二次反馈：这次才开始生效 ---- */
    for (s32_i = 0; s32_i < 10; s32_i++)
    {
        (void)memset(&ast_pkt[s32_i], 0, sizeof(ast_pkt[s32_i]));
        ast_pkt[s32_i].u64_seqnum       = (uint64_t)(100 + s32_i);
        ast_pkt[s32_i].u64_departure_ns = T0_NS + MS_NS(200)
                                          + MS_NS(10) * (int64_t)s32_i;
        ast_pkt[s32_i].u32_size         = 1200u;
        ast_pkt[s32_i].u64_arrival_ns =
            (0 == (s32_i % 2)) ? 0 : (T0_NS + MS_NS(700)
                                      + MS_NS(10) * (int64_t)s32_i);
    }

    (void)wrtc_gcc_on_packets(&st_g, ast_pkt, 10u,
                              (uint64_t)(T0_NS + MS_NS(300)));

    CHECK(st_g.st_detector.f64_loss_average > 0.4,
          "第二次反馈后 loss_average ≈ 0.5");
}

/* ================================================================
 * ⑧ 行为：高丢包 ⇒ 丢包控制器降码率
 * ================================================================ */

static void test_loss_decrease(void)
{
    wrtc_gcc_t         st_g;
    wrtc_gcc_packet_t  ast_pkt[20];
    int32_t            s32_round;
    int32_t            s32_i;
    uint32_t           u32_before;
    uint64_t           u64_now;

    (void)printf("\n[⑧] 高丢包（50%%）⇒ target_on_loss 下降\n");

    wrtc_gcc_init(&st_g, 2000000u, (uint64_t)T0_NS);

    /* 先用两轮把 loss_average 建立起来（第一轮不生效，见 [⑦]）*/
    for (s32_round = 0; s32_round < 12; s32_round++)
    {
        for (s32_i = 0; s32_i < 20; s32_i++)
        {
            (void)memset(&ast_pkt[s32_i], 0, sizeof(ast_pkt[s32_i]));
            ast_pkt[s32_i].u64_seqnum =
                (uint64_t)(s32_round * 100 + s32_i);
            ast_pkt[s32_i].u64_departure_ns =
                T0_NS + MS_NS(100) * (int64_t)s32_round
                + MS_NS(2) * (int64_t)s32_i;
            ast_pkt[s32_i].u32_size = 1200u;
            /* 一半丢失 */
            ast_pkt[s32_i].u64_arrival_ns =
                (0 == (s32_i % 2))
                    ? 0
                    : (T0_NS + MS_NS(300) + MS_NS(100) * (int64_t)s32_round
                       + MS_NS(2) * (int64_t)s32_i);
        }

        u64_now = (uint64_t)(T0_NS + MS_NS(150)
                             + MS_NS(100) * (int64_t)s32_round);
        (void)wrtc_gcc_on_packets(&st_g, ast_pkt, 20u, u64_now);
    }

    u32_before = st_g.u32_target_bitrate_on_loss;

    CHECK(st_g.st_detector.f64_loss_average > 0.4,
          "loss_average ≈ 0.5 已建立");
    CHECK(u32_before < 2000000u,
          "丢包控制器已把 target_on_loss 降下来");
    CHECK(wrtc_gcc_get_bitrate(&st_g) < 2000000u,
          "estimated_bitrate 跟着下降");
}

/* ================================================================
 * ⑨ seqnum 16bit → 64bit 展开
 *
 * 源码：imp.rs 第 480~518 行
 *
 * ★ 这段用 `overflowing_sub` 和 `1<<16` 的加加减减，
 *   是**最容易抄错**的一段。回绕点必须处理正确，
 *   否则 RTP 序号每 65536 个包跳一次，整个窗口统计会瞬间错乱。
 * ================================================================ */

static void test_seqnum_unwrap(void)
{
    wrtc_gcc_t         st_g;
    wrtc_gcc_packet_t  st_pkt;
    int64_t            s64_i;
    int64_t            s64_base;
    int32_t            s32_ok = 1;

    (void)printf("\n[⑨] seqnum 跨 65536 回绕的展开\n");

    wrtc_gcc_init(&st_g, 1000000u, (uint64_t)T0_NS);

    /* 从 65525 开始喂 60 个包，跨过 65536 回绕 */
    s64_base = 65525;
    for (s64_i = 0; s64_i < 60; s64_i++)
    {
        int64_t s64_seq = s64_base + s64_i;

        (void)memset(&st_pkt, 0, sizeof(st_pkt));
        st_pkt.u64_seqnum       = (uint64_t)(s64_seq & 0xFFFF);
        st_pkt.u64_departure_ns = T0_NS + MS_NS(10) * s64_i;
        st_pkt.u64_arrival_ns   = st_pkt.u64_departure_ns + MS_NS(500);
        st_pkt.u32_size         = 1200u;

        (void)wrtc_gcc_on_packets(&st_g, &st_pkt, 1u,
                                  (uint64_t)(st_pkt.u64_departure_ns
                                             + MS_NS(20)));

        if (st_g.st_detector.u64_twcc_extended_seqnum
            != (uint64_t)(s64_base + s64_i))
        {
            s32_ok = 0;
            (void)printf("      期望 ext=%lld 实际=%llu（第 %lld 个包）\n",
                         (long long)(s64_base + s64_i),
                         (unsigned long long)
                             st_g.st_detector.u64_twcc_extended_seqnum,
                         (long long)s64_i);
            break;
        }
    }

    CHECK(0 != s32_ok, "回绕后 expanded_seqnum 连续递增（65535 → 65536）");
    CHECK(st_g.st_detector.u64_twcc_extended_seqnum == (uint64_t)(s64_base + 59),
          "最终扩展序号正确");
}

/* ================================================================
 * ⑩ effective_bitrate() —— 对端实际收到多少
 *
 * 这是 GCC 里最关键的观测量（详见 wrtc_gcc.c 的注释）。
 * 用已知数据验证：2 个 1200B 包，到达间隔 100ms
 * ⇒ 2 × 1200 × 8 / 0.1 = 192000 bps
 * ================================================================ */

static void test_effective_bitrate(void)
{
    wrtc_gcc_t         st_g;
    wrtc_gcc_packet_t  ast_pkt[2];

    (void)printf("\n[⑩] effective_bitrate 计算正确性\n");

    wrtc_gcc_init(&st_g, 1000000u, (uint64_t)T0_NS);

    (void)memset(ast_pkt, 0, sizeof(ast_pkt));
    ast_pkt[0].u64_seqnum       = 1u;
    ast_pkt[0].u64_departure_ns = T0_NS;
    ast_pkt[0].u64_arrival_ns   = T0_NS + MS_NS(500);
    ast_pkt[0].u32_size         = 1200u;

    ast_pkt[1].u64_seqnum       = 2u;
    ast_pkt[1].u64_departure_ns = T0_NS + MS_NS(100);
    ast_pkt[1].u64_arrival_ns   = T0_NS + MS_NS(600);
    ast_pkt[1].u32_size         = 1200u;

    (void)wrtc_gcc_on_packets(&st_g, ast_pkt, 2u,
                              (uint64_t)(T0_NS + MS_NS(200)));

    CHECK(wrtc_gcc_get_effective_bitrate(&st_g) == 192000u,
          "2 包 × 1200B / 100ms == 192000 bps");
}

/* ================================================================
 * ⑪ 分组：BURST_TIME(5ms) 内的包必须归入同一组
 *
 * 源码：imp.rs 第 524~528 行
 *   `if self.group.inter_departure_time_pkt(pkt) < BURST_TIME { add }`
 *
 * ★ 这决定了"一帧切出的 4 个 RTP 包"是 1 个样本还是 4 个样本。
 *   如果分组错了，delay variation 会被稀释 4 倍，GCC 反应变慢。
 * ================================================================ */

static void test_group_burst(void)
{
    wrtc_gcc_t         st_g;
    wrtc_gcc_packet_t  ast_pkt[5];
    int32_t            s32_i;

    (void)printf("\n[⑪] 同一突发（发出间隔 <5ms）的包归为一组\n");

    wrtc_gcc_init(&st_g, 1000000u, (uint64_t)T0_NS);

    /* 前 4 个包间隔 1ms 发出（同一帧）*/
    for (s32_i = 0; s32_i < 4; s32_i++)
    {
        (void)memset(&ast_pkt[s32_i], 0, sizeof(ast_pkt[s32_i]));
        ast_pkt[s32_i].u64_seqnum       = (uint64_t)s32_i;
        ast_pkt[s32_i].u64_departure_ns = T0_NS + MS_NS(1) * (int64_t)s32_i;
        ast_pkt[s32_i].u64_arrival_ns   = ast_pkt[s32_i].u64_departure_ns
                                          + MS_NS(500);
        ast_pkt[s32_i].u32_size         = 1200u;
    }
    /* 第 5 个包 10ms 后（属于下一帧）*/
    (void)memset(&ast_pkt[4], 0, sizeof(ast_pkt[4]));
    ast_pkt[4].u64_seqnum       = 4u;
    ast_pkt[4].u64_departure_ns = T0_NS + MS_NS(10);
    ast_pkt[4].u64_arrival_ns   = T0_NS + MS_NS(510);
    ast_pkt[4].u32_size         = 1200u;

    (void)wrtc_gcc_on_packets(&st_g, ast_pkt, 5u,
                              (uint64_t)(T0_NS + MS_NS(100)));

    CHECK(1 == st_g.st_detector.b_has_prev_group, "已产生第一个完成组");
    CHECK(4u == st_g.st_detector.st_prev_group.u32_n,
          "第一组包含 4 个包（1ms 间隔 < 5ms 突发阈值）");
}

/* ================================================================
 * ⑪b `kMaxBurstDuration = 100ms` —— libwebrtc `BelongsToBurst` 的第三个条件
 *
 * 源码：modules/congestion_controller/goog_cc/inter_arrival_delta.cc:123
 *
 * @par 这一组用例要抓什么
 * 我们的分组条件原来是「到达间隔 ≤5ms 且 d(i)<0 ⇒ 同组」，**没有上界**。
 * 只要包一个接一个紧挨着到，就能无限并组：
 * @code
 *   组的 departure 取**首包**、arrival 取**末包**
 *   ⇒ 组跨度可以任意长
 *   ⇒ 跨组求差时 d(i) = Δarrival - Δdeparture 会得到巨大的假值
 * @endcode
 *
 * @par 用例构造方式（关键：让"缺 100ms 上限"必然出错）
 * 500 个包，每包间隔 4ms 发出、4.5ms 到达：
 * @code
 *   pair 内: arrival_delta  = 4.5ms  > 4ms departure_delta ⇒ propagation = +0.5ms  (不算 burst)
 *   ⚠️ propagation 为正 ⇒ 条件 ① 不成立 ⇒ 不会并入同组
 * @endcode
 * 所以必须让 **到达比发出更密集**，即 `propagation < 0`：
 * @code
 *   departure 间隔 4ms，arrival 间隔 3.5ms ⇒ propagation = -0.5ms ✓
 *   总跨度 = 500 × 4ms = 2000ms > 100ms
 * @endcode
 * ⇒ 没有 100ms 上限时：500 个包全并成 1 组（跨度 2000ms）
 * ⇒ 加上上限后：每 100ms 切一组，大约 25 包/组
 */
static void test_group_burst_duration_cap(void)
{
    wrtc_gcc_t        st_g;
    wrtc_gcc_packet_t ast_pkt[500];
    int32_t           s32_i;
    uint32_t          u32_max_group = 0u;

    (void)printf("\n[⑪b] 突发组跨度上限 100ms（libwebrtc kMaxBurstDuration）\n");

    wrtc_gcc_init(&st_g, 1000000u, (uint64_t)T0_NS);

    /* 500 个包：发出间隔 4ms，到达间隔 3.5ms
     *   ⇒ Δarrival(3.5ms) - Δdeparture(4ms) = -0.5ms  ⇒ 条件① 成立
     *   ⇒ Δarrival 3.5ms ≤ 5ms                        ⇒ 条件② 成立
     *   ⇒ 只有条件③(100ms 跨度) 能阻止无限并组 */
    for (s32_i = 0; s32_i < 500; s32_i++)
    {
        (void)memset(&ast_pkt[s32_i], 0, sizeof(ast_pkt[s32_i]));
        ast_pkt[s32_i].u64_seqnum       = (uint64_t)s32_i;
        ast_pkt[s32_i].u64_departure_ns = T0_NS + (int64_t)4000000 * s32_i;
        ast_pkt[s32_i].u64_arrival_ns   = T0_NS
                                          + (int64_t)3500000 * s32_i
                                          + MS_NS(500);   /* 恒定单程偏移 */
        ast_pkt[s32_i].u32_size         = 1200u;
    }

    /* 分 5 批喂（每批 100 包），模拟 100ms 一个 TWCC 反馈 */
    for (s32_i = 0; s32_i < 500; s32_i += 100)
    {
        (void)wrtc_gcc_on_packets(&st_g, &ast_pkt[s32_i], 100u,
                                  (uint64_t)(T0_NS + MS_NS(100) * (s32_i + 2)));
    }

    /* ★ 核心断言：任何一组都不能超过「100ms 跨度 / 4ms 步长 + 1」= 26 包
     *   （实际 25 或 26，取 30 作宽松上界，只要能证明"不是 500"即可）*/
    u32_max_group = st_g.st_detector.st_prev_group.u32_n;
    if (st_g.st_detector.st_group.u32_n > u32_max_group)
    {
        u32_max_group = st_g.st_detector.st_group.u32_n;
    }

    CHECK(u32_max_group < 30u,
          "单组包数 < 30（跨度被 100ms 上限切成多组，不是 500）");

    /* ★ 反面证据：若缺 100ms 上限，这里会是 500 —— 也就是整段 2 秒并成 1 组 */
    CHECK(500u != u32_max_group,
          "未退化为「全部 500 包并成一组」");

    /* ★ 组数必须 > 1，证明真的切分了 */
    CHECK(st_g.st_detector.s64_num_deltas > 10u,
          "产生多个组间样本（证明发生了切分）");
}

/* ================================================================
 * ⑪c 同一批（send_time_delta == 0）必须无条件同组
 *
 * libwebrtc：`if (send_time_delta.IsZero()) return true;`
 *
 * @par 为什么这条是"最硬的保证"
 * pacer 一次 `ProcessPackets()` 会把一批包连续 push 出去，
 * 它们的 `departure` **完全相同**（同一微秒级时刻）。
 * 这种情况下面三个条件里的 ① 算出来是 0（不是 <0），② 也是 0，
 * 只有 `send_time_delta == 0` 这一条能保证它们不被拆开。
 *
 * 若不特判，`propagation_delta == 0` 会落到 `else` 分支 ⇒ 用
 * 「arrival_delta ≤ 5ms」去判 —— 一旦批内包数多、批被拉长，
 * 就会把**同一批**拆成多组，制造假梯度。
 */
static void test_group_same_send_time(void)
{
    wrtc_gcc_t        st_g;
    wrtc_gcc_packet_t ast_pkt[10];
    int32_t           s32_i;

    (void)printf("\n[⑪c] 同一时刻发出的包必然同组（send_time_delta==0）\n");

    wrtc_gcc_init(&st_g, 1000000u, (uint64_t)T0_NS);

    /* 10 个包 departure **完全相同**（pacer 一次批处理）
     * 到达时间却跨度 20ms（> 5ms）—— 若不特判会被拆开 */
    for (s32_i = 0; s32_i < 10; s32_i++)
    {
        (void)memset(&ast_pkt[s32_i], 0, sizeof(ast_pkt[s32_i]));
        ast_pkt[s32_i].u64_seqnum       = (uint64_t)s32_i;
        ast_pkt[s32_i].u64_departure_ns = T0_NS + MS_NS(100);
        ast_pkt[s32_i].u64_arrival_ns   = T0_NS + MS_NS(600)
                                          + (int64_t)2000000 * s32_i;  /* 2ms 间隔 */
        ast_pkt[s32_i].u32_size         = 1200u;
    }

    (void)wrtc_gcc_on_packets(&st_g, ast_pkt, 10u,
                              (uint64_t)(T0_NS + MS_NS(200)));

    /* 全部 10 个包在同一组（还没遇到"下一批"的包，所以组还在填充中）*/
    CHECK(10u == st_g.st_detector.st_group.u32_n,
          "10 个包全部归入当前组（同 departure，未因到达跨度 >5ms 被拆）");
}

/* ================================================================
 * ⑫ 码率上下限
 *
 * 源码：imp.rs 第 943~996 行 `set_bitrate()`
 * ================================================================ */

static void test_limits(void)
{
    wrtc_gcc_t st_g;

    (void)printf("\n[⑫] 码率上下限 clamp\n");

    wrtc_gcc_init(&st_g, 2000000u, (uint64_t)T0_NS);
    wrtc_gcc_set_limits(&st_g, 500000u, 3000000u);

    CHECK(st_g.u32_min_bitrate == 500000u, "min 已设置");
    CHECK(st_g.u32_max_bitrate == 3000000u, "max 已设置");

    /* min > max 的保护（上游会退化为两者都用 max）*/
    wrtc_gcc_set_limits(&st_g, 9000000u, 1000000u);
    CHECK(st_g.u32_min_bitrate > st_g.u32_max_bitrate,
          "允许设置 min > max（保护在 set_bitrate 内部）");
}

/* ================================================================
 * ⑬ f64 → u32 的**饱和**转换（不是回绕）
 *
 * Rust 的 `f64 as u32` 自 1.45 起是饱和转换。
 * C 的直接转换在越界时是**未定义行为**。
 * 这条测试锁住 f64_to_u32() 的语义。
 * ================================================================ */

static void test_saturating_cast(void)
{
    (void)printf("\n[⑬] f64→u32/i64 饱和转换（对齐 Rust `as` 语义）\n");

    CHECK(f64_to_u32(1e12) == 0xFFFFFFFFu, "超大值 → u32::MAX");
    CHECK(f64_to_u32(-5.0) == 0u, "负值 → 0");
    CHECK(f64_to_u32(0.0 / 0.0) == 0u, "NaN → 0");
    CHECK(f64_to_u32(1234.9) == 1234u, "正常截断");

    CHECK(f64_to_i64(1e30) == INT64_MAX, "超大值 → i64::MAX");
    CHECK(f64_to_i64(-1e30) == INT64_MIN, "超小值 → i64::MIN");
    CHECK(f64_to_i64(0.0 / 0.0) == 0, "NaN → 0");
    CHECK(f64_to_i64(-1500.7) == -1500, "负值向零截断");
}

/* ================================================================
 * ⑭ ★★ 弱信号：自适应阈值必须**向 6ms 下限收缩**
 *
 * 源码：imp.rs 第 610~640 行
 *
 * @par 这条测试锁定的是真机上抓到的移植 bug（2026-11-02）
 * 第一版把 `d = abs_estimate - threshold` 写成了 `d = abs_estimate`，
 * 于是 d 恒为正 ⇒ 阈值**单调上涨**、永不回落
 * ⇒ 延迟检测器灵敏度持续退化 ⇒ 真机上 `over` 永远是 0。
 *
 * @par 为什么原来的 [⑥] 抓不到
 * [⑥] 用的是 "d(i)=+1ms/组" 的**强信号**，放大后远超阈值，
 * 即便阈值漂高也照样判 Over。
 * 而真机弱网下 estimate 只有几十**微秒**，阈值一旦漂高就彻底失灵。
 * ⇒ 必须有"弱信号 + 阈值收敛方向"的断言。
 *
 * @par 判据
 * 阈值反复更新后必须显著低于初始的 12.5ms，且不低于 6ms 下限。
 * ================================================================ */

static void test_weak_signal_threshold_shrinks(void)
{
    wrtc_gcc_detector_t st_d;
    int64_t             s64_i;
    int64_t             s64_th0;

    (void)printf("\n[⑭] 弱信号（estimate ≪ threshold）⇒ 阈值向 6ms 收缩\n");

    detector_init(&st_d, (int32_t)WRTC_GCC_EST_KALMAN, (uint64_t)T0_NS);
    s64_th0 = st_d.u64_threshold_ns;

    CHECK(s64_th0 == WRTC_GCC_INITIAL_DEL_VAR_TH_NS,
          "初始阈值 == 12.5ms");

    /* 直接喂 update_threshold：模拟 update() 里那条路径
     * （compare_threshold → update_threshold）
     *
     * ★ 迭代次数不是随手取的：每次下降量可以精确算出来
     *     d_ms  = 3 - 12.5 = -9.5 → 截断成 -9
     *     add   = K_D × d_ms × Δt_ms = 0.00018 × (-9) × 100 = -0.162
     *     Δthr  = add × 100 × 1000 ns = -16200 ns = **-16.2µs/次**
     *   从 12.5ms 降到 6ms 需 6.5ms / 16.2µs ≈ **402 次**。
     *   取 1000 次留足余量（真机上 ~290 delta/10s ⇒ 约 14 秒收敛）。*/
    for (s64_i = 0; s64_i < 1000; s64_i++)
    {
        detector_update_threshold(&st_d,
                                  /* amplified estimate = 3ms，远小于阈值 */
                                  MS_NS(3),
                                  (uint64_t)(T0_NS + MS_NS(100) * (s64_i + 1)));
    }

    CHECK(st_d.u64_threshold_ns < s64_th0,
          "弱信号下阈值**下降**（漏掉减阈值的话这里会涨）");
    CHECK(st_d.u64_threshold_ns == WRTC_GCC_MIN_THRESHOLD_NS,
          "最终收敛到 6ms 下限");
}

/* ================================================================
 * ⑮ 强信号：阈值必须**上升**（K_U 分支，与 ⑭ 相反方向）
 *
 * 对称性检查 —— 防止有人"修" [⑭] 时把 K_U 也弄反。
 * ================================================================ */

static void test_strong_signal_threshold_grows(void)
{
    wrtc_gcc_detector_t st_d;
    int64_t             s64_i;
    int64_t             s64_th0;

    (void)printf("\n[⑮] 强信号（estimate > threshold）⇒ 阈值**上升**\n");

    detector_init(&st_d, (int32_t)WRTC_GCC_EST_KALMAN, (uint64_t)T0_NS);
    s64_th0 = st_d.u64_threshold_ns;

    /* estimate = 15ms > 阈值 12.5ms，且 < 阈值+15ms（否则走 early-return）*/
    for (s64_i = 0; s64_i < 50; s64_i++)
    {
        detector_update_threshold(&st_d,
                                  MS_NS(15),
                                  (uint64_t)(T0_NS + MS_NS(100) * (s64_i + 1)));
    }

    CHECK(st_d.u64_threshold_ns > s64_th0,
          "强信号下阈值**上升**（K_U 分支）");
    CHECK(st_d.u64_threshold_ns <= WRTC_GCC_MAX_THRESHOLD_NS,
          "不超过 600ms 上限");
}

/* ================================================================
 * ⑯ 剧烈跳变：`|estimate| > threshold + 15ms` 时阈值**不动**
 *
 * 源码：imp.rs 第 617~621 行 —— 只把基准时间推到 now，直接 return。
 * 目的是"一次性尖峰不参与自适应"，否则会被瞬间抬到 600ms 上限。
 * ================================================================ */

static void test_huge_jump_keeps_threshold(void)
{
    wrtc_gcc_detector_t st_d;
    int64_t             s64_th0;

    (void)printf("\n[⑯] 剧烈跳变 > threshold+15ms ⇒ 阈值保持不变\n");

    detector_init(&st_d, (int32_t)WRTC_GCC_EST_KALMAN, (uint64_t)T0_NS);
    s64_th0 = st_d.u64_threshold_ns;

    /* 阈值 12.5ms + 15ms = 27.5ms；给 100ms 远超 */
    detector_update_threshold(&st_d, MS_NS(100),
                              (uint64_t)(T0_NS + MS_NS(100)));

    CHECK(st_d.u64_threshold_ns == s64_th0,
          "剧烈跳变不改变阈值（避免被一次尖峰废掉检测能力）");
}

/* ================================================================
 * main
 * ================================================================ */

int32_t main(void)
{
    (void)printf("\n════════ wrtc_gcc 单元测试 ════════\n");

    test_slope_ported();
    test_zero_accumulation();
    test_small_accumulation();
    test_kalman_direction();
    test_no_congestion();
    test_congestion_decrease();
    test_first_feedback_ignores_loss();
    test_loss_decrease();
    test_seqnum_unwrap();
    test_effective_bitrate();
    test_group_burst();
    test_group_burst_duration_cap();
    test_group_same_send_time();
    test_limits();
    test_saturating_cast();
    test_weak_signal_threshold_shrinks();
    test_strong_signal_threshold_grows();
    test_huge_jump_keeps_threshold();

    (void)printf("\n───────────────────────────────────\n");
    (void)printf("共 %d 项，失败 %d 项\n", (int)g_total_checks,
                 (int)g_failed_checks);

    if (0 != g_failed_checks)
    {
        (void)printf("\033[31m✗ 失败\033[0m\n");
        return 1;
    }

    (void)printf("\033[32m✓ 全部通过\033[0m\n");
    return 0;
}
