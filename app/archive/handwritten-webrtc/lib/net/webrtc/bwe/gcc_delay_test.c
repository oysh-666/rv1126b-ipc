/**
 * @file    gcc_delay_test.c
 * @brief   延迟梯度 + 过载检测单元测试（关卡 9）
 * @author  oysh
 * @date    2026-09-20
 *
 * 运行：
 *   gcc -std=gnu11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
 *       -Iapp/lib/net/webrtc/bwe \
 *       app/lib/net/webrtc/bwe/gcc_delay_test.c \
 *       app/lib/net/webrtc/bwe/gcc_delay.c \
 *       -o /tmp/gcc_test -lm
 *   /tmp/gcc_test
 *
 * ==================== 测试策略 ====================
 *
 *   这个模块的难点不在代码量，而在**数值语义**（单位、量纲、
 *   累积效应）。所以测试分三类：
 *
 *   ① **公式正确性** —— Δd 算对了没（含各种必须跳过的情形）
 *   ② **物理直觉** —— 畅通/堆积/消散三种场景能否给出正确判断
 *   ③ **参数语义** —— 阈值自适应方向对不对（快速放宽、缓慢收紧）
 *
 *   ⚠️ ③ 尤其重要：那是"反直觉"的地方，写反了很难从
 *      行为上看出来（系统仍能跑，只是容易饿死或反应迟钝）。
 */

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

/* ================================================================
 * 测试 1：梯度公式（Δd = 到达间隔 - 发送间隔）
 * ================================================================ */

static void test_gradient_formula(void)
{
    gcc_delay_gradient_t st_g;
    int64_t              s64_d = 0;

    printf("\n===== 测试 1：梯度公式 =====\n");

    /* ---- ① 第一个包：不产出梯度 ---- */
    gcc_gradient_init(&st_g);
    CHECK(0 == gcc_gradient_accumulate(&st_g, 100u, 1000000LL, 5000000LL,
                                       &s64_d),
          "★ 第一个包不产出梯度（没有'上一个'可减）");
    CHECK(1 == st_g.b_has_last, "第一个包被记为'上一个'");

    /* ---- ② 畅通：发送间隔 == 到达间隔 → Δd = 0 ----
     *   发送：包100 在 1000ms，包101 在 1010ms（间隔 10ms）
     *   到达：包100 在 5000ms，包101 在 5010ms（间隔 10ms）
     *   → Δd = 10 - 10 = 0 */
    CHECK(1 == gcc_gradient_accumulate(&st_g, 101u, 1010000LL, 5010000LL,
                                       &s64_d),
          "第二个包产出梯度");
    CHECK(0 == s64_d, "★ 畅通场景 Δd = 0（发送 10ms == 到达 10ms）");

    /* ---- ③ 拥塞：到达变慢 → Δd > 0 ----
     *   发送 10ms，到达 15ms → Δd = +5ms */
    CHECK(1 == gcc_gradient_accumulate(&st_g, 102u, 1020000LL, 5025000LL,
                                       &s64_d),
          "第三个包产出梯度");
    CHECK(5000LL == s64_d,
          "★★ 拥塞场景 Δd = +5000µs（到达 15ms - 发送 10ms）");

    /* ---- ④ 消散：到达变快 → Δd < 0 ----
     *   发送 10ms，到达 6ms → Δd = -4ms */
    CHECK(1 == gcc_gradient_accumulate(&st_g, 103u, 1030000LL, 5031000LL,
                                       &s64_d),
          "第四个包产出梯度");
    CHECK(-4000LL == s64_d,
          "★ 消散场景 Δd = -4000µs（队列在排空）");

    /* ---- ⑤ ★★ 核心特性：时钟偏差被消掉 ----
     *   让"到达时钟"整体偏移 1 小时（模拟发送/接收时钟不同步），
     *   Δd 应该【完全不变】—— 因为公式里只有差值。*/
    gcc_gradient_init(&st_g);
    (void)gcc_gradient_accumulate(&st_g, 1u, 0LL, 3600000000LL, &s64_d);
    (void)gcc_gradient_accumulate(&st_g, 2u, 10000LL, 3600010000LL, &s64_d);
    CHECK(0 == s64_d,
          "★★ 时钟整体偏移 1 小时后 Δd 仍为 0（偏差被差值消掉）");

    /* 再验证一个"偏移 + 真实拥塞"的组合 */
    (void)gcc_gradient_accumulate(&st_g, 3u, 20000LL, 3600025000LL, &s64_d);
    CHECK(5000LL == s64_d,
          "★★ 有偏移时仍能测出 +5000µs 的真实拥塞");
}

/* ================================================================
 * 测试 2：必须跳过的情形（★ 都会产出假梯度）
 * ================================================================ */

static void test_gradient_skip_cases(void)
{
    gcc_delay_gradient_t st_g;
    int64_t              s64_d = 0;

    printf("\n===== 测试 2：必须跳过的情形 =====\n");

    /* ---- ① ★★ 序号不连续（丢包）----
     *   这是最重要的一条：丢包时不跳过的话，
     *   (arr_i - arr_{i-1}) 里会混入空档时间。*/
    gcc_gradient_init(&st_g);
    (void)gcc_gradient_accumulate(&st_g, 100u, 0LL, 0LL, &s64_d);
    CHECK(0 == gcc_gradient_accumulate(&st_g, 105u, 5000LL, 5000LL, &s64_d),
          "★★ 序号从 100 跳到 105（中间丢了 4 个）→ 跳过，不产出梯度");
    CHECK(1u == st_g.u32_gap_count, "丢包跳过被计数");

    /* 跳过之后，紧接着的连续包应该恢复正常 */
    CHECK(1 == gcc_gradient_accumulate(&st_g, 106u, 10000LL, 10000LL, &s64_d),
          "★ 丢包后恢复连续 → 重新开始产出梯度");

    /* ---- ② 时钟回退（到达时刻倒退）---- */
    gcc_gradient_init(&st_g);
    (void)gcc_gradient_accumulate(&st_g, 1u, 1000LL, 5000LL, &s64_d);
    CHECK(0 == gcc_gradient_accumulate(&st_g, 2u, 2000LL, 4000LL, &s64_d),
          "★ 到达时刻倒退（4000 < 5000）→ 跳过");

    /* ---- ③ 跨度过大（反馈丢失后的跨周期配对）---- */
    gcc_gradient_init(&st_g);
    (void)gcc_gradient_accumulate(&st_g, 1u, 0LL, 0LL, &s64_d);
    CHECK(0 == gcc_gradient_accumulate(&st_g, 2u, 2000000LL, 2000000LL,
                                       &s64_d),
          "★ 间隔 2 秒（> 1 秒上限）→ 跳过（时钟漂移会污染）");

    /* ---- ④ 序号回绕是【正常】的，不该被当丢包 ----
     *   twcc 序号是 16 位，65535 → 0 是正常回绕。
     *   ⚠️ 用 (uint16)(last+1) == seq 判断能正确处理回绕；
     *      如果写成 `last + 1 == seq`（int 比较）就会误判。*/
    gcc_gradient_init(&st_g);
    (void)gcc_gradient_accumulate(&st_g, 65535u, 0LL, 0LL, &s64_d);
    CHECK(1 == gcc_gradient_accumulate(&st_g, 0u, 5000LL, 5000LL, &s64_d),
          "★★ 序号回绕 65535 → 0 被正确识别为连续（不是丢包）");
    CHECK(0u == st_g.u32_gap_count, "回绕不计入丢包");
}

/* ================================================================
 * 测试 3：Kalman 滤波（抗抖动）
 * ================================================================ */

static void test_kalman(void)
{
    gcc_kalman_t st_k;
    int64_t      s64_est;

    printf("\n===== 测试 3：Kalman 滤波 =====\n");

    gcc_kalman_init(&st_k);
    CHECK(0 == st_k.s64_estimate_us, "初始估计 = 0");

    /* ★★ 验证"方差 vs 标准差"的初始化
     *   字段名是 estimate_error，但存的是【方差】（0.1² = 0.01）。
     *   如果忘了平方（存 0.1），初始增益会偏大。
     *
     *   算一下初始增益（第一次测量时）：
     *     估计不确定性 = 0.01 + 0.001 = 0.011
     *     测量噪声初始 = 0，但会被更新成 max(..., 1) = 1
     *     增益 = 0.011 / (0.011 + 1) ≈ 0.0109
     *
     *   ⚠️ 注意：因为测量噪声被 clamp 到 >= 1，
     *      初始增益其实很小（~1%），意味着【滤波很保守】。
     *      这是有意的：刚开始不确定，宁可慢慢跟随。
     */
    s64_est = gcc_kalman_update(&st_k, 10000LL);   /* 输入 +10ms */
    CHECK(s64_est > 0, "第一个测量让估计变正");
    CHECK(s64_est < 10000LL,
          "★ 第一次估计远小于测量值（增益小 = 保守滤波）");

    /* ---- 持续输入同一值 → 估计应该逐步收敛到它 ---- */
    {
        int32_t i;

        for (i = 0; i < 200; i++)
        {
            (void)gcc_kalman_update(&st_k, 10000LL);
        }

        s64_est = gcc_kalman_get_estimate_us(&st_k);
        printf("  （200 次 +10ms 输入后估计 = %lld µs）\n",
               (long long)s64_est);

        CHECK(s64_est > 5000LL,
              "★ 持续同向输入后估计收敛到接近 10000µs");
    }

    /* ---- ★ 单个尖峰不该主导估计（抗抖动）---- */
    {
        gcc_kalman_t st_k2;
        int64_t      s64_before;
        int64_t      s64_after;

        gcc_kalman_init(&st_k2);

        /* 先让它收敛到 0 附近 */
        {
            int32_t i;
            for (i = 0; i < 300; i++)
            {
                (void)gcc_kalman_update(&st_k2, 0LL);
            }
        }

        s64_before = gcc_kalman_get_estimate_us(&st_k2);

        /* 一个巨大的尖峰（+500ms）*/
        (void)gcc_kalman_update(&st_k2, 500000LL);
        s64_after = gcc_kalman_get_estimate_us(&st_k2);

        printf("  （尖峰 +500ms 前估计 = %lld，后 = %lld）\n",
               (long long)s64_before, (long long)s64_after);

        CHECK(s64_after < 100000LL,
              "★★ 单个 +500ms 尖峰不会让估计跳到 500ms（抗抖动生效）");
    }
}

/* ================================================================
 * 测试 4：过载检测的状态机
 * ================================================================ */

static void test_overuse_detection(void)
{
    gcc_overuse_t st_o;
    gcc_usage_t   en_use;
    int64_t       s64_t = 1000000LL;    /* 从 1 秒开始 */

    printf("\n===== 测试 4：过载检测 =====\n");

    gcc_overuse_init(&st_o);

    /* ---- ① 前几次不该判过载（样本太少）---- */
    en_use = gcc_overuse_detect(&st_o, 0, s64_t);
    CHECK(GCC_USAGE_NORMAL == en_use,
          "★ 第 1 个样本 → NORMAL（没有趋势可言）");

    s64_t += 10000LL;
    en_use = gcc_overuse_detect(&st_o, 0, s64_t);
    CHECK(GCC_USAGE_NORMAL == en_use, "梯度为 0 → NORMAL");

    /* ---- ② 持续正梯度 → 应该判过载 ---- */
    {
        int32_t     i;
        int32_t     b_got_over = 0;

        /* 模拟持续拥塞：每个包 +2ms，且估计还在增长 */
        for (i = 0; i < 40; i++)
        {
            int64_t s64_est = (int64_t)(i + 1) * 1000LL;    /* 持续增长 */

            s64_t += 10000LL;   /* 每 10ms 一个包 */
            en_use = gcc_overuse_detect(&st_o, s64_est, s64_t);

            if (GCC_USAGE_OVER == en_use)
            {
                b_got_over = 1;
            }
        }

        CHECK(0 != b_got_over, "★★ 持续增长的正梯度 → 最终判定过载");
        CHECK(st_o.u32_over_count > 0u, "过载计数 > 0");
    }

    /* ---- ③ 负梯度 → 判低载 ---- */
    {
        gcc_overuse_t st_o2;
        int32_t       i;
        int32_t       b_got_under = 0;

        gcc_overuse_init(&st_o2);
        s64_t = 2000000LL;

        for (i = 0; i < 20; i++)
        {
            s64_t += 10000LL;
            en_use = gcc_overuse_detect(&st_o2, -20000LL, s64_t);

            if (GCC_USAGE_UNDER == en_use)
            {
                b_got_under = 1;
            }
        }

        CHECK(0 != b_got_under, "★ 负梯度 → 判定低载（队列在消散）");
    }

    /* ---- ④ ★★ 单次尖峰不该判过载（需要"持续"）----
     *   这是 overuse_time / increasing_counter 的作用。*/
    {
        gcc_overuse_t st_o3;
        gcc_usage_t   en_first;

        gcc_overuse_init(&st_o3);
        s64_t = 3000000LL;

        /* 先喂 2 个正常样本，使 num_deltas >= 2 */
        (void)gcc_overuse_detect(&st_o3, 0, s64_t);
        s64_t += 10000LL;
        (void)gcc_overuse_detect(&st_o3, 0, s64_t);

        /* 一个巨大的正梯度（远超阈值），但只有一次 */
        s64_t += 10000LL;
        en_first = gcc_overuse_detect(&st_o3, 100000LL, s64_t);

        CHECK(GCC_USAGE_OVER != en_first,
              "★★ 单个尖峰不判过载（需要持续超阈值 > 10ms）");
    }
}

/* ================================================================
 * 测试 5：阈值自适应（★ 方向最容易写反）
 * ================================================================ */

static void test_adaptive_threshold(void)
{
    gcc_overuse_t st_o;
    int64_t       s64_thresh_init;
    int64_t       s64_t = 1000000LL;
    int64_t       s64_thresh_after_high;
    int64_t       s64_thresh_after_low;

    printf("\n===== 测试 5：阈值自适应（方向验证）=====\n");

    gcc_overuse_init(&st_o);
    s64_thresh_init = gcc_threshold_get_us(&st_o);
    CHECK(GCC_THRESH_INIT_US == s64_thresh_init,
          "初始阈值 = 12.5ms");

    /* ================================================================
     * ① ★★ 持续【超出】阈值 → 阈值应该【上调】
     *
     *   这就是"防饥饿"机制：链路本身抖动大时必须放宽阈值，
     *   否则会一直误判拥塞 → 码率被压死。
     *
     *   ⚠️ 方向写反（超阈值时反而下调）会导致：
     *      阈值越来越小 → 越来越容易判拥塞 → 码率一路下探 → 饥饿。
     *
     *   ★★ 测试数据必须【现实】—— 这里用 300µs 的梯度
     *      （= 每个包多排 0.3ms 队，是真实的轻度拥塞量级）
     *
     *   ⚠️ 我第一版用了 10000µs（10ms/包）：
     *      累积 60 步后 t = 600ms，远超 `thresh + 15ms` ——
     *      直接命中"异常值跳过"逻辑（那是防止误判的保护），
     *      阈值自然一动不动，测试就"失败"了。
     *      → **不是实现错，是测试数据不现实**。
     * ================================================================ */
    {
        int32_t i;

        for (i = 0; i < 500; i++)
        {
            s64_t += 20000LL;       /* 每 20ms 一个包 */
            /* 300µs 梯度 → 累积 60 步 = 18ms > 12.5ms 阈值 */
            (void)gcc_overuse_detect(&st_o, 300LL, s64_t);
        }
    }

    s64_thresh_after_high = gcc_threshold_get_us(&st_o);
    printf("  （持续超阈值后阈值 = %lld µs，初始 %lld）\n",
           (long long)s64_thresh_after_high, (long long)s64_thresh_init);

    CHECK(s64_thresh_after_high > s64_thresh_init,
          "★★ 持续超阈值 → 阈值【上调】（防饥饿）");

    /* ================================================================
     * ② ★★ 测量值小 → 阈值应该【下调】（缓慢收紧回敏感）
     * ================================================================ */
    {
        gcc_overuse_t st_o2;
        int64_t       s64_before;
        int32_t       i;

        gcc_overuse_init(&st_o2);
        s64_t = 5000000LL;

        /* 先把阈值推高（用现实量级的梯度）*/
        for (i = 0; i < 500; i++)
        {
            s64_t += 20000LL;
            (void)gcc_overuse_detect(&st_o2, 300LL, s64_t);
        }

        s64_before = gcc_threshold_get_us(&st_o2);

        /* 再喂很小的测量值（远小于阈值）→ 应该缓慢下调 */
        for (i = 0; i < 3000; i++)
        {
            s64_t += 20000LL;
            (void)gcc_overuse_detect(&st_o2, 10LL, s64_t);
        }

        s64_thresh_after_low = gcc_threshold_get_us(&st_o2);
        printf("  （小测量值前 %lld → 后 %lld µs）\n",
               (long long)s64_before, (long long)s64_thresh_after_low);

        CHECK(s64_thresh_after_low < s64_before,
              "★★ 测量值小时 → 阈值【下调】（收回敏感度）");
    }

    /* ================================================================
     * ③ ★★ 不对称性验证：上调应【明显快于】下调（约 55 倍）
     *
     *   这是参数设计意图的直接验证（比跑状态机更清晰）。
     *   如果两个系数写反了，这里会失败。
     * ================================================================ */
    CHECK(GCC_THRESH_K_UP > (GCC_THRESH_K_DOWN * 50.0),
          "★★ k_up / k_down 的比值 > 50（快速放宽、缓慢收紧）");

    /* ---- ④ 阈值必须被夹在 [6ms, 600ms] ---- */
    {
        gcc_overuse_t st_o3;
        int32_t       i;
        int64_t       s64_min_seen;
        int64_t       s64_max_seen;

        gcc_overuse_init(&st_o3);
        s64_t = 9000000LL;
        s64_min_seen = gcc_threshold_get_us(&st_o3);
        s64_max_seen = s64_min_seen;

        /* 交替极端值，看阈值是否越界 */
        for (i = 0; i < 3000; i++)
        {
            int64_t s64_v = ((0 == (i % 2)) ? 14000LL : 0LL);
            int64_t s64_cur;

            s64_t += 20000LL;
            (void)gcc_overuse_detect(&st_o3, s64_v, s64_t);

            s64_cur = gcc_threshold_get_us(&st_o3);
            if (s64_cur < s64_min_seen)
            {
                s64_min_seen = s64_cur;
            }
            if (s64_cur > s64_max_seen)
            {
                s64_max_seen = s64_cur;
            }
        }

        printf("  （阈值范围：%lld ~ %lld µs）\n",
               (long long)s64_min_seen, (long long)s64_max_seen);

        CHECK(s64_min_seen >= GCC_THRESH_MIN_US,
              "★ 阈值不低于下限 6ms");
        CHECK(s64_max_seen <= GCC_THRESH_MAX_US,
              "★ 阈值不超过上限 600ms");
    }
}

/* ================================================================
 * 测试 6：重置语义（新客户端接入）
 * ================================================================ */

static void test_reset(void)
{
    gcc_overuse_t        st_o;
    gcc_delay_gradient_t st_g;
    int64_t              s64_t = 1000000LL;
    int64_t              s64_d = 0;

    printf("\n===== 测试 6：重置语义 =====\n");

    gcc_overuse_init(&st_o);
    gcc_gradient_init(&st_g);

    /* 让它积累一些状态 */
    (void)gcc_gradient_accumulate(&st_g, 1u, 0LL, 0LL, &s64_d);
    (void)gcc_gradient_accumulate(&st_g, 2u, 10000LL, 10000LL, &s64_d);
    (void)gcc_overuse_detect(&st_o, 5000LL, s64_t);

    CHECK(1 == st_g.b_has_last, "重置前有'上一个'状态");

    gcc_reset_all(&st_o, &st_g);

    CHECK(0 == st_g.b_has_last, "★ 重置后'上一个'被清掉");
    CHECK(0u == st_g.u32_gap_count, "重置后丢包计数清零");
    CHECK(0 == st_g.s64_last_arrival_us, "重置后到达时刻清零");
    CHECK(GCC_THRESH_INIT_US == gcc_threshold_get_us(&st_o),
          "重置后阈值回到初值");
    CHECK(0u == st_o.u32_over_count, "重置后过载计数清零");

    /* ★★ 这个重置为什么必需：
     *    不重置的话，"上一个包的到达时刻"是【旧客户端】的，
     *    新客户端的第一个包减它 → 巨大的假梯度 → 立刻误判严重拥塞
     *    → 码率被砸到底。
     *    这里验证重置确实清掉了那个状态。*/
    (void)gcc_gradient_accumulate(&st_g, 500u, 999999000LL, 1000000000LL,
                                  &s64_d);
    CHECK(0 == s64_d,
          "★★ 重置后第一个包不产出梯度（防跨会话假梯度）");
}

/* ================================================================
 * 测试 7：端到端场景（畅通 → 拥塞 → 恢复）
 * ================================================================ */

static void test_end_to_end_scenario(void)
{
    gcc_kalman_t         st_k;
    gcc_overuse_t        st_o;
    gcc_delay_gradient_t st_g;
    int64_t              s64_send   = 0;
    int64_t              s64_arrive = 0;
    int64_t              s64_now    = 1000000LL;
    int32_t              i;
    int32_t              over_phase1;
    int32_t              over_phase2;
    uint32_t             u32_over_before;

    printf("\n===== 测试 7：端到端场景（畅通 → 拥塞）=====\n");

    gcc_kalman_init(&st_k);
    gcc_overuse_init(&st_o);
    gcc_gradient_init(&st_g);

    /* ---- 阶段 1：畅通（发送间隔 == 到达间隔，都是 10ms）---- */
    for (i = 0; i < 100; i++)
    {
        int64_t s64_d = 0;

        s64_send   += 10000LL;
        s64_arrive += 10000LL;      /* 同样的速度 → 无排队 */
        s64_now    += 10000LL;

        if (0 != gcc_gradient_accumulate(&st_g, (uint16_t)i, s64_send,
                                         s64_arrive, &s64_d))
        {
            int64_t s64_est = gcc_kalman_update(&st_k, s64_d);

            (void)gcc_overuse_detect(&st_o, s64_est, s64_now);
        }
    }

    over_phase1 = (int32_t)st_o.u32_over_count;
    printf("  （畅通阶段：过载判定 %d 次）\n", over_phase1);

    CHECK(0 == over_phase1, "★★ 畅通阶段不判过载（Δd 恒为 0）");

    /* ---- 阶段 2：持续拥塞（到达比发送慢，且越来越慢）---- */
    u32_over_before = st_o.u32_over_count;

    for (i = 100; i < 200; i++)
    {
        int64_t s64_d      = 0;
        int64_t s64_extra  = (int64_t)(i - 100) * 200LL;   /* 逐渐堆积 */

        s64_send   += 10000LL;
        s64_arrive += 10000LL + 200LL + s64_extra / 50LL;
        s64_now    += 10000LL;

        if (0 != gcc_gradient_accumulate(&st_g, (uint16_t)i, s64_send,
                                         s64_arrive, &s64_d))
        {
            int64_t s64_est = gcc_kalman_update(&st_k, s64_d);

            (void)gcc_overuse_detect(&st_o, s64_est, s64_now);
        }
    }

    over_phase2 = (int32_t)(st_o.u32_over_count - u32_over_before);
    printf("  （拥塞阶段：过载判定 %d 次，阈值升到 %lld µs）\n",
           over_phase2, (long long)gcc_threshold_get_us(&st_o));

    CHECK(over_phase2 > 0,
          "★★ 持续拥塞阶段判定过载（Δd 持续为正）");

    /* ★ 阈值应该因为"测量持续超阈值"而被放宽了 */
    CHECK(gcc_threshold_get_us(&st_o) > GCC_THRESH_INIT_US,
          "★★ 拥塞后阈值被放宽（自适应生效）");
}

/* ================================================================
 * ★★★ 到达分组（P0）—— 上板调优的核心修复
 * ================================================================
 *
 *   ★★ 为什么这一节必须认真测：
 *
 *     这是"上板实测抓出的根因"对应的修复。原来的逐包算法
 *     **单测全通过**（因为测试数据是理想的、没有 250µs 量化噪声），
 *     但上板就锯齿。
 *
 *     ⚠️ 所以这里的测试要**模拟真实的量化**：
 *       把到达时刻取整到 250µs 的整数倍 —— 复现上板的条件。
 *       这样测试才有意义（否则又是"测了但没测到"）。
 */

/** 把微秒取整到 250µs（模拟 TWCC 的量化）*/
static int64_t quant250(int64_t s64_us)
{
    return ((s64_us + 125) / 250) * 250;
}

static void test_grouping(void)
{
    gcc_group_t          st_grp;
    gcc_delay_gradient_t st_g;
    gcc_group_stats_t    st_stats;
    int64_t              s64_dep_dep;
    int64_t              s64_dep_arr;
    int64_t              s64_delta;
    int32_t              s32_got;
    int32_t              i;

    printf("\n===== 到达分组（P0）=====\n");

    /* ================================================================
     * ① 同一突发的包必须归为一组
     *
     * 构造：一顿 tick 内发 5 个包（出发间隔 200µs），
     *       到达时也被一起收到（到达间隔 200µs）→ 应全部同组。
     * ================================================================ */
    gcc_group_init(&st_grp);
    gcc_gradient_init(&st_g);

    {
        int32_t s32_produced = 0;

        for (i = 0; i < 5; i++)
        {
            s32_got = gcc_group_feed(&st_grp, 1000000 + i * 200,
                                     5000000 + i * 200, &s64_dep_dep,
                                     &s64_dep_arr);
            if (0 != s32_got)
            {
                s32_produced++;
            }
        }

        CHECK(0 == s32_produced,
              "★ 5 个紧凑的包全部归为同一组（未产出）");
    }

    /* ---- 再来一个"隔得远"的包 → 触发产出上一组 ----
     * ★ 间隔 50000µs（50ms）远大于出发阈值 1000µs 与到达阈值 3000µs
     *   → 必然开新组（把上面那组"封口"）*/
    s32_got = gcc_group_feed(&st_grp, 1000000 + 50000, 5000000 + 50000,
                             &s64_dep_dep, &s64_dep_arr);

    CHECK(1 == s32_got, "★★ 第 6 个包间隔 50ms → 触发产出上一组");

    CHECK(1000000 == (int32_t)s64_dep_dep,
          "★★ 产出的是【组首包】的出发时刻（不是组尾！）");

    CHECK(5000000 == (int32_t)s64_dep_arr,
          "★★ 产出的是【组首包】的到达时刻");

    printf("       产出组首时刻：dep=%lld arr=%lld（组内 5 包）\n",
           (long long)s64_dep_dep, (long long)s64_dep_arr);

    gcc_group_get_stats(&st_grp, &st_stats);

    printf("       统计：组数=%u 包数=%u 最大组包数=%u 平均每组=%.1f\n",
           st_stats.u32_groups_out, st_stats.u32_packets_in,
           st_stats.u32_max_grp_pkts,
           st_stats.u32_avg_pkt_per_group_x10 / 10.0);

    CHECK(st_stats.u32_max_grp_pkts >= 5u,
          "★ 统计记录了最大组包数（排障用）");

    /* ================================================================
     * ② ★★★ 关键对比：物理真实的模型下，逐包 vs 分组
     *
     * ⚠️⚠️ 第一版这个测试**写错了**（用了 200µs 的包间隔），
     *      导致"分组法反而更差"的**错误**结论。
     *      走弯路后确认了真正的机理，这里记录清楚：
     *
     * 【真实的出发/到达模式】
     *
     *   pacer 是**突发式**的（5ms tick，每次发 3 个包）：
     *
     *     出发：  [包1 包2 包3]  50µs   ...5ms...   [包4 包5 包6]
     *     到达：    └─ 被【串行化延迟】拉开 ─┘
     *
     *   串行化延迟（serialization delay）= 包长 / 瓶颈带宽：
     *     · 局域网 1Gbps → 1200B×8/1Gbps = **9.6µs**（可忽略）
     *     · 限速 4Mbps   → 1200B×8/4Mbps  = **2400µs**（显著！）
     *
     * 【逐包法为什么会产生假拥塞信号】
     *
     *   在 4Mbps 限速下（4Mbps 正是我们的目标码率！）：
     *
     *     突发【内】：出发间隔 50µs  vs  到达间隔 2400µs
     *                 → Δd = +2350µs   ★ 假阳性！
     *     突发【间】：出发间隔 5000µs vs 到达间隔 5000µs
     *                 → Δd = 0
     *
     *   ★ 交替出现（+2350, +2350, 0, +2350, +2350, 0, ...）
     *     → 剧烈振荡 → 被当成"排队延迟在波动" → 误判拥塞！
     *
     *   ⚠️ 而且这不是"噪声"，是**系统性的偏差**——
     *      每次突发都会产生同样的假信号，Kalman 也滤不掉。
     *
     * 【分组法怎么解决】
     *
     *   突发内 3 个包归为一组，只用**组首包**：
     *     组首出发间隔 = 5000µs
     *     组首到达间隔 = 5000µs
     *     → Δd = 0  ✓
     *
     *   ★★ **串行化延迟被完全跳过** —— 因为它是"突发内部"的现象，
     *      而不是"网络排队"。这正是分组的意义所在。
     *
     * 【本测试的模型】
     *
     *   · pacer tick = 5ms，每 tick 发 3 个包（间隔 50µs）
     *   · 瓶颈带宽 = 4Mbps → 串行化延迟 2400µs
     *   · 到达时刻 = 出发时刻 + 固定网络延迟 + 串行化排位
     *   · 到达时刻 **量化到 250µs**（TWCC 的真实精度）
     * ================================================================ */
    {
        const int64_t  s64_TICK_US   = 5000;    /* pacer tick */
        const int64_t  s64_GAP_IN    = 50;      /* 突发内出发间隔 */
        const int64_t  s64_SER_US    = 2400;    /* 4Mbps 串行化延迟 */
        const int64_t  s64_NET_DELAY = 1000;    /* 固定网络延迟 */
        const int      s32_PER_BURST = 3;       /* 每 tick 的包数 */
        const int      s32_BURSTS    = 200;     /* 总突发数 */

        int64_t s64_pkt_sum_abs = 0;
        int32_t s32_pkt_n       = 0;
        int64_t s64_grp_sum_abs = 0;
        int32_t s32_grp_n       = 0;
        gcc_delay_gradient_t st_g2;
        gcc_group_t          st_grp2;
        int32_t              b;
        int32_t              k;

        gcc_gradient_init(&st_g2);
        gcc_group_init(&st_grp2);

        for (b = 0; b < s32_BURSTS; b++)
        {
            for (k = 0; k < s32_PER_BURST; k++)
            {
                /* 出发：tick 起点 + 突发内偏移 */
                int64_t s64_send = 2000000 + (int64_t)b * s64_TICK_US +
                                   (int64_t)k * s64_GAP_IN;

                /* 到达：网络延迟 + 串行化排位（第 k 个包排 k 个位置）
                 * ★ 这就是"突发被拉成串"的物理原因 */
                int64_t s64_arr_raw = s64_send + s64_NET_DELAY +
                                      (int64_t)k * s64_SER_US;

                /* ★ 量化到 250µs（TWCC 的真实精度） */
                int64_t s64_arr_q = quant250(s64_arr_raw);

                uint16_t u16_seq = (uint16_t)(b * s32_PER_BURST + k);

                /* ---- 逐包法 ---- */
                {
                    int64_t s64_d = 0;

                    if (0 != gcc_gradient_accumulate(&st_g2, u16_seq, s64_send,
                                                     s64_arr_q, &s64_d))
                    {
                        s64_pkt_sum_abs += (s64_d < 0) ? -s64_d : s64_d;
                        s32_pkt_n++;
                    }
                }

                /* ---- 分组法 ---- */
                {
                    int64_t s64_dd = 0;
                    int64_t s64_da = 0;

                    if (0 != gcc_group_feed(&st_grp2, s64_send, s64_arr_q,
                                            &s64_dd, &s64_da))
                    {
                        int64_t s64_d = 0;

                        if (0 != gcc_group_to_gradient(&st_grp2, &st_g2, s64_dd,
                                                       s64_da, &s64_d))
                        {
                            s64_grp_sum_abs += (s64_d < 0) ? -s64_d : s64_d;
                            s32_grp_n++;
                        }
                    }
                }
            }
        }

        {
            double d_pkt_avg = (s32_pkt_n > 0)
                               ? (double)s64_pkt_sum_abs / (double)s32_pkt_n
                               : 0.0;
            double d_grp_avg = (s32_grp_n > 0)
                               ? (double)s64_grp_sum_abs / (double)s32_grp_n
                               : 0.0;

            printf("\n       ★★★ 物理模型（pacer 突发 + 4Mbps 串行化 + 250µs 量化）\n");
            printf("          逐包法：n=%d  平均|Δd| = %.0f µs\n", s32_pkt_n,
                   d_pkt_avg);
            printf("          分组法：n=%d  平均|Δd| = %.0f µs\n", s32_grp_n,
                   d_grp_avg);
            printf("          降噪倍数：%.1f×\n",
                   (d_grp_avg > 0.0) ? d_pkt_avg / d_grp_avg : 0.0);

            /* ================================================================
             * ⚠️⚠️ 强断言：分组法必须【真的产出样本】
             *
             *   为什么必须显式断言这一条（我踩过的坑）：
             *     第一版测试时分组法的 n=0（因为阈值 8000 > tick 5000
             *     → 全部包归成一个永不结束的组 → 零产出）。
             *     而 "平均|Δd| = 0 < 300" 这条断言**依然通过**了 ——
             *     ★ 零产出的"完美降噪"把功能完全失效伪装成了成功。
             *
             *   ★★ 教训：凡是有"平均值/比率"类断言，**必须同时断言
             *      样本数足够** —— 否则"没有数据"会被当成"数据很好"。
             * ================================================================ */
            CHECK(s32_grp_n > 100,
                  "★★★ 分组法产出了足够多的样本（★ 不能是 0 —— "
                  "零产出会让平均值断言假通过）");

            /* ★ 相邻两个组应该差不多一 tick 一个（不是一帧一个）*/
            CHECK(s32_grp_n > (s32_pkt_n / 10),
                  "★★ 组数不能太少（否则说明阈值过大，把跨 tick 的包也合并了）");

            /* ★★ 逐包法：串行化延迟造成的假信号
             *    理论值 ≈ (2400-50)×2/3 + 0×1/3 ≈ 1567µs */
            CHECK(d_pkt_avg > 1000.0,
                  "★★★ 逐包法平均|Δd| > 1000µs —— 这是【串行化延迟】"
                  "造成的系统性假信号（不是随机噪声，Kalman 滤不掉）");

            /* ★★★ 分组法：串行化被跳过，只剩 250µs 量化的残余 */
            CHECK(d_grp_avg < 300.0,
                  "★★★ 分组法平均|Δd| < 300µs —— 串行化延迟被跳过，"
                  "只剩量化残余");

            CHECK(d_grp_avg < (d_pkt_avg / 3.0),
                  "★★★ 分组法噪声【低于逐包法的 1/3】（P0 的目的达成）");
        }
    }

    /* ================================================================
     * ③ ★ 真拥塞必须【仍能被检出】（不能因降噪而变瞎）
     *
     * 构造：后半段链路开始排队（到达间隔 > 发送间隔），
     *       验证分组法能算出【正】的 Δd。
     *       ⚠️ 只测"噪声变小"是不够的 —— 必须证明信号还在。
     * ================================================================ */
    {
        gcc_group_t st_grp3;
        gcc_delay_gradient_t st_g3;
        int64_t s64_send = 3000000;
        int64_t s64_arr;
        int64_t s64_total_d = 0;
        int32_t s32_n = 0;

        gcc_group_init(&st_grp3);
        gcc_gradient_init(&st_g3);

        for (i = 0; i < 300; i++)
        {
            int64_t s64_dd = 0;
            int64_t s64_da = 0;

            if (0 == (i % 30))
            {
                s64_send = 3000000 + (i / 30) * 33333;
            }
            else
            {
                s64_send += 200;
            }

            /* ★ 拥塞：从第 150 包开始，每帧到达都晚一点点（队列堆积）*/
            s64_arr = s64_send + 3000;
            if (i > 150)
            {
                s64_arr += (int64_t)((i - 150) / 30) * 2000;  /* 每帧 +2ms */
            }

            if (0 != gcc_group_feed(&st_grp3, s64_send, s64_arr, &s64_dd,
                                    &s64_da))
            {
                int64_t s64_d = 0;

                if (0 != gcc_group_to_gradient(&st_grp3, &st_g3, s64_dd,
                                               s64_da, &s64_d))
                {
                    s64_total_d += s64_d;
                    s32_n++;
                }
            }
        }

        printf("\n       ★ 拥塞场景（每帧到达 +2ms）\n");
        printf("          分组法：n=%d  累计Δd = %lld µs\n", s32_n,
               (long long)s64_total_d);

        CHECK(s32_n > 5, "★ 产出足够多的组样本");
        CHECK(s64_total_d > 0,
              "★★★ 累计 Δd > 0 —— 拥塞信号【仍被检出】"
              "（降噪没有把信号一起滤掉）");
    }

    /* ================================================================
     * ④ 边界：时刻回退 / 跨度过大
     * ================================================================ */
    {
        gcc_group_t st_grp4;
        gcc_delay_gradient_t st_g4;

        gcc_group_init(&st_grp4);
        gcc_gradient_init(&st_g4);

        /* 第一组不产出 */
        (void)gcc_group_feed(&st_grp4, 1000000, 2000000, &s64_dep_dep,
                             &s64_dep_arr);
        CHECK(0 == gcc_group_to_gradient(&st_grp4, &st_g4, 1000000, 2000000,
                                     &s64_delta),
          "★ 第一组不产出 Δd（没有上一组可减）");

        /* ★ 跨度过大（> 200ms）→ 跳过 */
        CHECK(0 == gcc_group_to_gradient(&st_grp4, &st_g4, 1000000 + 300000,
                                         2000000 + 300000, &s64_delta),
              "★★ 组间隔 > 200ms → 跳过（跨周期配对，时钟漂移污染）");

        /* ★ 时刻回退 → 跳过 */
        CHECK(0 == gcc_group_to_gradient(&st_grp4, &st_g4, 900000, 1900000,
                                         &s64_delta),
              "★ 出发时刻回退 → 跳过");
    }

    /* ---- NULL 不崩 ---- */
    gcc_group_init(NULL);
    (void)gcc_group_feed(NULL, 0, 0, NULL, NULL);
    (void)gcc_group_to_gradient(NULL, NULL, 0, 0, NULL);
    gcc_group_get_stats(NULL, NULL);
    printf("  \033[32mok\033[0m   ★ 所有 NULL 入参都不崩\n");
    g_total++;

    return;
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("================================================\n");
    printf("  GCC 延迟梯度 + 过载检测单测（关卡 9）\n");
    printf("================================================\n");

    test_gradient_formula();
    test_gradient_skip_cases();
    test_kalman();
    test_overuse_detection();
    test_adaptive_threshold();
    test_reset();
    test_end_to_end_scenario();
    test_grouping();

    printf("\n================================================\n");
    if (0 == g_failed)
    {
        printf("  \033[32m全部通过\033[0m：%d 项断言\n", g_total);
    }
    else
    {
        printf("  \033[31m失败 %d / %d\033[0m 项断言\n", g_failed, g_total);
    }
    printf("================================================\n");

    return (0 == g_failed) ? 0 : 1;
}
