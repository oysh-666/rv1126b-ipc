/**
 * @file    gcc_delay.c
 * @brief   延迟梯度 + 过载检测实现（关卡 9）
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== 与参考实现逐项对照 ====================
 *
 *   pion/interceptor/pkg/gcc/：
 *     · kalman.go              → gcc_kalman_update()
 *     · adaptive_threshold.go  → gcc_overuse_detect() 里的阈值调整
 *     · overuse_detector.go    → gcc_overuse_detect() 的状态机
 *
 *   ⚠️ 单位统一为【微秒】的整数（int64）——
 *      pion 用 time.Duration（纳秒）。换成微秒是因为：
 *        · 我们的时钟源（clock_gettime / TWCC 的 250µs 单位）精度就是微秒
 *        · 1000 倍的范围足够，且避免纳秒溢出的心智负担
 *      ⚠️ 但 Kalman 内部用 double 算（没有别的选择）——
 *         换算时要注意单位一致（见 kalman 里的 zms）。
 */

#include "gcc_delay.h"

#include <math.h>
#include <string.h>

/* ============================ 单调时钟 ============================ */

#include <time.h>

/** 取单调微秒。
 *  ★ 必须用 CLOCK_MONOTONIC —— 系统时间可能被 NTP 调整（回跳），
 *    那会让"时间差"变成负数或巨大值，彻底毁掉梯度计算。*/
int64_t gcc_now_us(void)
{
    struct timespec st_ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);

    return ((int64_t)st_ts.tv_sec * 1000000LL) +
           ((int64_t)st_ts.tv_nsec / 1000LL);
}

/* ============================ 生命周期 ============================ */

void gcc_kalman_init(gcc_kalman_t *pst_k)
{
    if (NULL == pst_k)
    {
        return;
    }

    memset(pst_k, 0, sizeof(*pst_k));

    pst_k->d_gain                  = 0.0;
    pst_k->s64_estimate_us         = 0;
    pst_k->d_process_uncertainty   = GCC_KALMAN_PROCESS_NOISE;

    /* ★★ 注意这里是【平方】—— 字段名说的是"error"（标准差），
     *    但存进去的是【方差】。pion 的注释写得很明确：
     *      "Only need variance from now on"
     *
     *    ⚠️ 如果忘了平方（直接存 0.1），初始增益会偏大，
     *       启动阶段对新测量过度信任 → 初期码率抖动明显。*/
    pst_k->d_estimate_error = GCC_KALMAN_INIT_ERROR * GCC_KALMAN_INIT_ERROR;
    pst_k->d_measurement_uncertainty = 0.0;

    return;
}

void gcc_threshold_init(gcc_threshold_t *pst_t)
{
    if (NULL == pst_t)
    {
        return;
    }

    memset(pst_t, 0, sizeof(*pst_t));

    pst_t->s64_thresh_us       = GCC_THRESH_INIT_US;
    pst_t->s64_last_update_us  = 0;     /* 0 = 还没调过（懒初始化）*/
    pst_t->u32_num_deltas      = 0;

    return;
}

void gcc_overuse_init(gcc_overuse_t *pst_o)
{
    if (NULL == pst_o)
    {
        return;
    }

    memset(pst_o, 0, sizeof(*pst_o));

    gcc_threshold_init(&pst_o->st_thresh);

    return;
}

void gcc_gradient_init(gcc_delay_gradient_t *pst_g)
{
    if (NULL == pst_g)
    {
        return;
    }

    memset(pst_g, 0, sizeof(*pst_g));

    return;
}

void gcc_reset_all(gcc_overuse_t *pst_o, gcc_delay_gradient_t *pst_g)
{
    if (NULL != pst_o)
    {
        gcc_overuse_init(pst_o);
    }

    if (NULL != pst_g)
    {
        gcc_gradient_init(pst_g);
    }

    return;
}

/* ============================ 梯度累积 ============================ */

int32_t gcc_gradient_accumulate(gcc_delay_gradient_t *pst_g, uint16_t u16_seq,
                                int64_t s64_send_us, int64_t s64_arrive_us,
                                int64_t *ps64_delta_us)
{
    int64_t s64_d_arrive;
    int64_t s64_d_send;

    if (NULL == pst_g)
    {
        return 0;
    }

    /* ---- ① 第一个包：没有"上一个"，无法做差 ---- */
    if (0 == pst_g->b_has_last)
    {
        pst_g->s64_last_arrival_us = s64_arrive_us;
        pst_g->s64_last_send_us    = s64_send_us;
        pst_g->u16_last_seq        = u16_seq;
        pst_g->b_has_last          = 1;

        return 0;
    }

    /* ================================================================
     * ② ★★ 序号必须连续 —— 否则跳过
     *
     * 中间有丢包/乱序时，(arr_i - arr_{i-1}) 里混入了"空档时间"，
     * 那不是排队延迟。
     *
     * ⚠️ 这个检查的后果比看起来重要：
     *    漏掉它的话，**丢包（=真拥塞）反而会算出【负】的梯度**
     *    （因为跳过的包让时间差变大但被误算），
     *    于是系统在最该降速的时候选择了提速 —— 完全反向。
     * ================================================================ */
    if ((uint16_t)(pst_g->u16_last_seq + 1u) != u16_seq)
    {
        pst_g->u32_gap_count++;

        /* 把当前包作为新的"上一个"，但不产出梯度 */
        pst_g->s64_last_arrival_us = s64_arrive_us;
        pst_g->s64_last_send_us    = s64_send_us;
        pst_g->u16_last_seq        = u16_seq;

        return 0;
    }

    /* ---- ③ 时钟回退 / 跨度过大 → 跳过 ---- */
    s64_d_arrive = s64_arrive_us - pst_g->s64_last_arrival_us;
    s64_d_send   = s64_send_us - pst_g->s64_last_send_us;

    if ((s64_d_arrive < 0) || (s64_d_send < 0))
    {
        /* 到达时刻回退（乱序）或发送时刻回退（不该发生）*/
        pst_g->s64_last_arrival_us = s64_arrive_us;
        pst_g->s64_last_send_us    = s64_send_us;
        pst_g->u16_last_seq        = u16_seq;

        return 0;
    }

    /* ★ 跨度太大（> 1 秒）：多半是反馈丢失后的"跨周期配对"，
     *   两端时钟的漂移差异会污染结果。跳过。*/
    if ((s64_d_arrive > 1000000LL) || (s64_d_send > 1000000LL))
    {
        pst_g->s64_last_arrival_us = s64_arrive_us;
        pst_g->s64_last_send_us    = s64_send_us;
        pst_g->u16_last_seq        = u16_seq;

        return 0;
    }

    /* ================================================================
     * ★★★ 核心公式：Δd = 到达间隔 - 发送间隔
     *
     *   ≈ 0  → 畅通
     *   > 0  → 队列在堆积（拥塞）
     *   < 0  → 队列在消散
     * ================================================================ */
    if (NULL != ps64_delta_us)
    {
        *ps64_delta_us = s64_d_arrive - s64_d_send;
    }

    /* ---- 推进"上一个" ---- */
    pst_g->s64_last_arrival_us = s64_arrive_us;
    pst_g->s64_last_send_us    = s64_send_us;
    pst_g->u16_last_seq        = u16_seq;

    return 1;
}

/* ============================ Kalman 滤波 ============================ */

int64_t gcc_kalman_update(gcc_kalman_t *pst_k, int64_t s64_measured)
{
    double d_z;
    double d_z_ms;
    double d_estimate_uncertainty;

    if (NULL == pst_k)
    {
        return s64_measured;
    }

    /* ---- 测量残差（单位：毫秒的 double）----
     * ★ pion 里的做法：把 Duration 除以 1000 得到"毫秒数"作为
     *   与测量噪声同一量纲的无量纲数，算完再乘回去。
     *   ⚠️ 这里单位必须与 measurement_uncertainty 一致，
     *      否则增益的数值会完全错（虽然方向还对）。*/
    d_z = (double)(s64_measured - pst_k->s64_estimate_us);
    d_z_ms = d_z / 1000.0;

    /* ================================================================
     * ★★ 自适应更新测量噪声
     *
     * 思路：残差越大，说明"测量越不可信"，于是把 measurement_uncertainty
     *       调大 → 下轮的 Kalman 增益变小 → 更慢地跟随新测量。
     *
     * alpha 是衰减因子（让旧的不确定性缓慢淡出）：
     *   alpha = (1 - chi)^(30/5) = (0.999)^6 ≈ 0.994
     * ================================================================ */
    {
        double d_alpha = pow((1.0 - GCC_KALMAN_CHI), 30.0 / (1000.0 * 5.0));
        double d_root  = sqrt(pst_k->d_measurement_uncertainty);
        double d_root3 = 3.0 * d_root;

        /* ★ 残差超过 3 倍标准差时，额外"惩罚"一次 ——
         *   这是"异常值检测"：极端残差说明环境在变，
         *   该更谨慎。*/
        if (d_z_ms > d_root3)
        {
            double d_a = (d_alpha * pst_k->d_measurement_uncertainty) +
                         ((1.0 - d_alpha) * d_root3 * d_root3);

            pst_k->d_measurement_uncertainty = (d_a > 1.0) ? d_a : 1.0;
        }

        {
            double d_b = (d_alpha * pst_k->d_measurement_uncertainty) +
                         ((1.0 - d_alpha) * d_z_ms * d_z_ms);

            pst_k->d_measurement_uncertainty = (d_b > 1.0) ? d_b : 1.0;
        }
    }

    /* ---- 标准 Kalman 三步 ---- */

    /* ① 预测：不确定性 = 估计误差 + 过程噪声 */
    d_estimate_uncertainty = pst_k->d_estimate_error +
                             pst_k->d_process_uncertainty;

    /* ② 增益：新测量该被信任多少
     *    不确定性大（我们不知道自己准不准）→ 增益大 → 更信任测量
     *    测量噪声大（测量本身不可信）→ 增益小 → 更信任历史 */
    pst_k->d_gain = d_estimate_uncertainty /
                    (d_estimate_uncertainty +
                     pst_k->d_measurement_uncertainty);

    /* ③ 更新估计 */
    pst_k->s64_estimate_us +=
        (int64_t)(pst_k->d_gain * d_z_ms * 1000.0);

    /* ④ 更新估计误差（方差）*/
    pst_k->d_estimate_error = (1.0 - pst_k->d_gain) * d_estimate_uncertainty;

    return pst_k->s64_estimate_us;
}

/* ============================ 阈值自适应调整 ============================ */

/**
 * @brief 根据测量值调整阈值（★ 防饥饿的关键）
 *
 * @param pst_t        阈值状态
 * @param s64_abs_us   测量值的绝对值（微秒）
 * @param s64_now_us   当前时刻
 *
 * @note ★★ 调整方向的不对称是本函数的核心：
 *
 *   | 情况 | 系数 | 效果 |
 *   |---|---|---|
 *   | 测量【超出】阈值 | k_up = 0.01 | 阈值**快速上调** |
 *   | 测量在阈值内 | k_down = 0.00018 | 阈值**缓慢下调** |
 *
 *   比值 ≈ 55:1 —— 为什么要这么不对称：
 *
 *     · 如果链路本身抖动大（比如 WiFi 偶发突发），而阈值太小，
 *       会**持续误判拥塞** → 码率被压到很低 → 视频糊成马赛克
 *       → 这就是"GCC 饥饿"（starvation）。
 *       所以一旦发现"测量总是超阈值"，要【立刻】放宽阈值。
 *
 *     · 反之，阈值不能一直宽 —— 那样真拥塞时反应迟钝。
 *       所以要慢慢收紧回合理水平。
 *
 *   一句话：**宁可迟钝一点，也不能把码率饿死**。
 */
static void threshold_update(gcc_threshold_t *pst_t, int64_t s64_abs_us,
                             int64_t s64_now_us)
{
    int64_t s64_time_delta;
    double  d_add;
    double  d_k;
    int64_t s64_thresh;

    if (NULL == pst_t)
    {
        return;
    }

    /* ---- 懒初始化时间基准 ---- */
    if (0 == pst_t->s64_last_update_us)
    {
        pst_t->s64_last_update_us = s64_now_us;
        return;
    }

    /* ---- 跳过大异常值 ----
     * ★ 如果测量值比阈值大出 15ms 以上，那不是"阈值该放宽"，
     *   而是环境突变（甚至可能是测量错误）。
     *   ⚠️ 用它调阈值会把阈值推得虚高 → 之后真拥塞也测不出来。*/
    if (s64_abs_us > (pst_t->s64_thresh_us + GCC_THRESH_SKIP_ABOVE_US))
    {
        pst_t->s64_last_update_us = s64_now_us;
        return;
    }

    /* ---- 选系数：超阈值用快系数，否则用慢系数 ---- */
    d_k = (s64_abs_us < pst_t->s64_thresh_us) ? GCC_THRESH_K_DOWN
                                              : GCC_THRESH_K_UP;

    /* ---- 时间步长（★ 上限 100ms）----
     * 为什么要上限：如果两个包间隔很久（比如 500ms），
     * 直接按 500ms 算会让阈值一次跳太多。
     * 上限让"长时间不更新"的后果可控。*/
    s64_time_delta = s64_now_us - pst_t->s64_last_update_us;
    if (s64_time_delta > GCC_THRESH_MAX_TIME_DELTA_US)
    {
        s64_time_delta = GCC_THRESH_MAX_TIME_DELTA_US;
    }
    if (s64_time_delta < 0)
    {
        s64_time_delta = 0;
    }

    /* ---- 调整量 = k × (|测量| - 阈值) × 时间步长 ----
     * ★ 注意是"测量与阈值的差"，不是测量本身 ——
     *   这样测量在阈值附近时调整量自然趋近 0（收敛）。*/
    d_add = d_k * (double)(s64_abs_us - pst_t->s64_thresh_us) / 1000.0 *
            (double)s64_time_delta / 1000.0;

    /* ★ 1000 倍换算：d_add 的量纲是"毫秒×毫秒"，乘 1000 转回微秒 */
    s64_thresh = pst_t->s64_thresh_us + (int64_t)(d_add * 1000.0);

    /* ---- 夹到 [min, max] ---- */
    if (s64_thresh < GCC_THRESH_MIN_US)
    {
        s64_thresh = GCC_THRESH_MIN_US;
    }
    if (s64_thresh > GCC_THRESH_MAX_US)
    {
        s64_thresh = GCC_THRESH_MAX_US;
    }

    pst_t->s64_thresh_us      = s64_thresh;
    pst_t->s64_last_update_us = s64_now_us;

    return;
}

/* ============================ 到达分组（P0）============================ */

/**
 * @brief 初始化分组器
 */
void gcc_group_init(gcc_group_t *pst_grp)
{
    if (NULL == pst_grp)
    {
        return;
    }

    memset(pst_grp, 0, sizeof(*pst_grp));

    return;
}

/**
 * @brief 把包归组的核心判据
 *
 * @return 1 = 应该并入当前组
 *         0 = 应该开一个新组
 *
 * @note ★ 判据（与 pion 的 `arrival_group_accumulator` 同构）：
 *
 *   **出发间隔 ≤ 阈值** 且 **到达间隔 ≤ 阈值** → 同组
 *
 *   为什么**两个条件都要**：
 *
 *   · 只用出发间隔 → 网络把包拉开时（真拥塞）也会判同组，
 *     那正好把"排队延迟"这一现象抹掉了 —— 与目的相反。
 *   · 只用到达间隔 → 我们自己的 pacing 把包摊平时（出发间隔大）
 *     也会判同组，把"发射间隔"抹掉了。
 *
 *   ★ 所以"出发和到达**都**没被拉开"才说明这是**同一个突发**，
 *     这样的包之间不存在有意义的延迟差（差值全是噪声）。
 *
 *   ⚠️ 这就是 pion 注释里说的：
 *      "packets from the same burst should be grouped together"。
 */
static int32_t should_join_group(const gcc_group_t *pst_grp,
                                 int64_t s64_send_us, int64_t s64_arrive_us)
{
    int64_t s64_d_dep;
    int64_t s64_d_arr;

    if (0 == pst_grp->b_grp_open)
    {
        return 0;       /* 还没开组 → 必然开新组 */
    }

    s64_d_dep = s64_send_us - pst_grp->s64_grp_last_departure_us;
    s64_d_arr = s64_arrive_us - pst_grp->s64_grp_last_arrival_us;

    /* ★ 时刻回退（乱序）→ 不能同组（否则组的时间跨度会变负）*/
    if ((s64_d_dep < 0) || (s64_d_arr < 0))
    {
        return 0;
    }

    if ((s64_d_dep <= GCC_GROUP_DEPARTURE_GAP_US) &&
        (s64_d_arr <= GCC_GROUP_ARRIVAL_GAP_US))
    {
        return 1;
    }

    return 0;
}

int32_t gcc_group_feed(gcc_group_t *pst_grp, int64_t s64_send_us,
                       int64_t s64_arrive_us, int64_t *ps64_dep_dep,
                       int64_t *ps64_dep_arr)
{
    if (NULL == pst_grp)
    {
        return 0;
    }

    pst_grp->u32_packets_in++;

    /* ---- ① 还没开组 → 开第一个（不产出）---- */
    if (0 == pst_grp->b_grp_open)
    {
        pst_grp->s64_grp_first_departure_us = s64_send_us;
        pst_grp->s64_grp_first_arrival_us   = s64_arrive_us;
        pst_grp->s64_grp_last_departure_us  = s64_send_us;
        pst_grp->s64_grp_last_arrival_us    = s64_arrive_us;
        pst_grp->u32_grp_packets            = 1u;
        pst_grp->b_grp_open                 = 1;

        return 0;
    }

    /* ---- ② 能同组 → 累积（只更新"组尾"，组首不动）----
     *
     * ★★ 为什么只更新组尾、组首保持不变：
     *   Δd 要用**组首**的时刻。组首是"这个突发的第一个包"，
     *   它没有受到突发内部排队的影响 —— 是**最干净**的采样点。
     *   ⚠️ 如果用组尾，那个包在突发内部已经排过队了，
     *      会把突发内部的排队算成"网络排队"。*/
    if (0 != should_join_group(pst_grp, s64_send_us, s64_arrive_us))
    {
        pst_grp->s64_grp_last_departure_us = s64_send_us;
        pst_grp->s64_grp_last_arrival_us   = s64_arrive_us;
        pst_grp->u32_grp_packets++;

        if (pst_grp->u32_grp_packets > pst_grp->u32_max_grp_pkts)
        {
            pst_grp->u32_max_grp_pkts = pst_grp->u32_grp_packets;
        }

        return 0;
    }

    /* ---- ③ 不能同组 → ★ 此刻才是"上一组完成"的确定时刻 ----
     *
     * ⚠️ 注意语义：这里产出的是【刚刚结束的那个组】的时刻，
     *    而当前这个包要开新组。
     *
     *   ★ 为什么必须等到现在才知道上一组结束了：
     *     因为"组"的定义依赖"下一个包的间隔"——
     *     在下一个包到来之前，我们无法判断上一组是否延续。*/
    if (NULL != ps64_dep_dep)
    {
        *ps64_dep_dep = pst_grp->s64_grp_first_departure_us;
    }
    if (NULL != ps64_dep_arr)
    {
        *ps64_dep_arr = pst_grp->s64_grp_first_arrival_us;
    }

    pst_grp->u32_groups_out++;

    /* ---- 开新组（以当前包为首）---- */
    pst_grp->s64_grp_first_departure_us = s64_send_us;
    pst_grp->s64_grp_first_arrival_us   = s64_arrive_us;
    pst_grp->s64_grp_last_departure_us  = s64_send_us;
    pst_grp->s64_grp_last_arrival_us    = s64_arrive_us;
    pst_grp->u32_grp_packets            = 1u;
    pst_grp->b_grp_open                 = 1;

    return 1;
}

int32_t gcc_group_to_gradient(gcc_group_t *pst_grp, gcc_delay_gradient_t *pst_g,
                              int64_t s64_dep_dep, int64_t s64_dep_arr,
                              int64_t *ps64_delta_us)
{
    int64_t s64_d_dep;
    int64_t s64_d_arr;

    if ((NULL == pst_grp) || (NULL == pst_g))
    {
        return 0;
    }

    /* ---- ① 第一组：没有"上一组"可减 ---- */
    if (0 == pst_grp->b_has_prev)
    {
        pst_grp->s64_prev_departure_us = s64_dep_dep;
        pst_grp->s64_prev_arrival_us   = s64_dep_arr;
        pst_grp->b_has_prev            = 1;

        return 0;
    }

    s64_d_dep = s64_dep_dep - pst_grp->s64_prev_departure_us;
    s64_d_arr = s64_dep_arr - pst_grp->s64_prev_arrival_us;

    /* ---- ② 时钟回退 → 跳过 ---- */
    if ((s64_d_dep < 0) || (s64_d_arr < 0))
    {
        pst_grp->s64_prev_departure_us = s64_dep_dep;
        pst_grp->s64_prev_arrival_us   = s64_dep_arr;

        return 0;
    }

    /* ---- ③ 跨度过大 → 跳过（跨周期配对，时钟漂移会污染）----
     *
     * ★ 阈值 200ms 而不是逐包版的 1 秒：
     *   组间隔正常是 5~33ms（pacer tick ~ 帧间隔）。
     *   200ms 已经是很宽的余量（≈6 帧）——
     *   真到 200ms 说明中间丢了很多组，那属于"反馈断档"，
     *   两端的时钟漂移会造成虚假梯度。
     *   ⚠️ 逐包版用 1 秒是因为单包间隔很小（2ms），
     *      1 秒/K帧 的比例更宽松也合理。**粒度不同，阈值不同。**/
    if ((s64_d_dep > 200000LL) || (s64_d_arr > 200000LL))
    {
        pst_grp->s64_prev_departure_us = s64_dep_dep;
        pst_grp->s64_prev_arrival_us   = s64_dep_arr;

        return 0;
    }

    /* ---- ④ ★★★ 核心公式（与逐包版完全一样，只是输入粒度变了）---- */
    if (NULL != ps64_delta_us)
    {
        *ps64_delta_us = s64_d_arr - s64_d_dep;
    }

    /* ★ 同时推进梯度计算器的内部状态（用于统计 gap_count 等）——
     *   但不依赖它的返回值（我们不用"序号连续性"判据，见头文件说明）。*/
    (void)gcc_gradient_accumulate(pst_g, (uint16_t)pst_grp->u32_groups_out,
                                 s64_dep_dep, s64_dep_arr, NULL);

    pst_grp->s64_prev_departure_us = s64_dep_dep;
    pst_grp->s64_prev_arrival_us   = s64_dep_arr;

    return 1;
}

void gcc_group_get_stats(const gcc_group_t *pst_grp, gcc_group_stats_t *pst_out)
{
    if ((NULL == pst_grp) || (NULL == pst_out))
    {
        return;
    }

    memset(pst_out, 0, sizeof(*pst_out));

    pst_out->u32_groups_out   = pst_grp->u32_groups_out;
    pst_out->u32_packets_in   = pst_grp->u32_packets_in;
    pst_out->u32_max_grp_pkts = pst_grp->u32_max_grp_pkts;

    /* ★ 平均每组包数（×10 保留一位小数）——
     *   超过 uint32 范围的防护：包数不会这么大，但防御性写。*/
    if (pst_grp->u32_groups_out > 0u)
    {
        uint64_t u64_v = ((uint64_t)pst_grp->u32_packets_in * 10u) /
                         (uint64_t)pst_grp->u32_groups_out;

        pst_out->u32_avg_pkt_per_group_x10 = (uint32_t)u64_v;
    }

    return;
}

/* ============================ 过载检测 ============================ */

gcc_usage_t gcc_overuse_detect(gcc_overuse_t *pst_o, int64_t s64_estimate,
                               int64_t s64_now_us)
{
    gcc_usage_t en_use;
    int64_t     s64_delta_time;
    int64_t     s64_abs_est;
    int64_t     s64_t;

    if (NULL == pst_o)
    {
        return GCC_USAGE_NORMAL;
    }

    /* ---- 到上次测量的时间差（用于累积"持续时间"）---- */
    if (0 == pst_o->s64_last_update_us)
    {
        s64_delta_time = 0;
    }
    else
    {
        s64_delta_time = s64_now_us - pst_o->s64_last_update_us;
        if (s64_delta_time < 0)
        {
            s64_delta_time = 0;
        }
    }
    pst_o->s64_last_update_us = s64_now_us;

    en_use = GCC_USAGE_NORMAL;

    /* ================================================================
     * ★★ 第一步：把估计值放大 num_deltas 倍
     *
     *   t = min(num_deltas, maxDeltas) × estimate
     *
     * ⚠️ **这一步很反直觉，但必须做**：
     *
     *   单个 Δd 的量级是"毫秒级"的（比如 1~5ms），
     *   而阈值是 12.5ms —— 如果直接比，几乎永远判"正常"。
     *
     *   为什么？因为 Δd 是【每两个包】的延迟增量。
     *   拥塞是【累积】效应：如果每个包都增加 1ms，
     *   20 个包后就累积了 20ms 的排队延迟 —— 那已经很严重了。
     *
     *   所以用"累积趋势"（num_deltas × estimate）与阈值比较，
     *   而不是单次增量。
     *
     *   ★ 用 min(num_deltas, 60) 是为了：
     *     刚开始时样本少（置信度低）→ 放大倍数小；
     *     样本多了之后封顶在 60，避免放大倍数无限增长。
     * ================================================================ */
    pst_o->st_thresh.u32_num_deltas++;
    if (pst_o->st_thresh.u32_num_deltas > GCC_MAX_DELTAS)
    {
        pst_o->st_thresh.u32_num_deltas = GCC_MAX_DELTAS;
    }

    {
        uint32_t u32_n = pst_o->st_thresh.u32_num_deltas;

        if (u32_n < GCC_MAX_DELTAS)
        {
            s64_t = (int64_t)u32_n * s64_estimate;
        }
        else
        {
            s64_t = (int64_t)GCC_MAX_DELTAS * s64_estimate;
        }
    }

    /* ★ 只有 1 个样本时不判断（没有趋势可言）——
     *   与 pion 的 `if a.numDeltas < 2 { return usageNormal }` 一致。*/
    if (pst_o->st_thresh.u32_num_deltas < 2u)
    {
        return GCC_USAGE_NORMAL;
    }

    /* ---- 第二步：与阈值比较 ---- */
    if (s64_t > pst_o->st_thresh.s64_thresh_us)
    {
        /* ============================================================
         * 超阈值 → 累积"持续时间"，但不立刻判过载
         *
         * ★★ 为什么要累积而不是立刻判：
         *    单个尖峰（比如一次 GC/中断抖动）不该触发降速。
         *    必须【持续】超阈值才算真拥塞。
         * ============================================================ */
        if (0 == pst_o->s64_increasing_duration_us)
        {
            /* ★ 第一次时用 delta/2 而不是 delta ——
             *   因为我们不知道"超阈值"是从这个区间的哪个时刻开始的，
             *   取一半是保守估计（宁可晚点判过载）。*/
            pst_o->s64_increasing_duration_us = s64_delta_time / 2;
        }
        else
        {
            pst_o->s64_increasing_duration_us += s64_delta_time;
        }

        pst_o->u32_increasing_counter++;

        /* ---- 三个条件同时满足才判过载 ---- */
        if ((pst_o->s64_increasing_duration_us > GCC_OVERUSE_TIME_US) &&
            (pst_o->u32_increasing_counter > 1u))
        {
            /* ★★ 第三条：估计值【还在增长】。
             *
             * 为什么关键（见头文件说明）：
             *   如果已经停止增长（队列稳定了），说明这是"新稳态"
             *   而不是"持续恶化" → 该保持，不该继续降速。
             *   ⚠️ 漏掉这条会导致【过度反应】：
             *      每次队列稳定下来都会再降一次码率 → 震荡下探。*/
            if (s64_estimate > pst_o->s64_last_estimate_us)
            {
                en_use = GCC_USAGE_OVER;
                pst_o->u32_over_count++;
            }
        }
    }
    else if (s64_t < (0 - pst_o->st_thresh.s64_thresh_us))
    {
        /* ---- 低于负阈值 → 队列在消散 → 低载 ---- */
        pst_o->u32_increasing_counter     = 0u;
        pst_o->s64_increasing_duration_us = 0;

        en_use = GCC_USAGE_UNDER;
        pst_o->u32_under_count++;
    }
    else
    {
        /* ---- 阈值内 → 正常 ---- */
        pst_o->u32_increasing_counter     = 0u;
        pst_o->s64_increasing_duration_us = 0;

        pst_o->u32_normal_count++;
    }

    pst_o->s64_last_estimate_us = s64_estimate;

    /* ================================================================
     * 第三步：调整阈值
     *
     * ★★★ 关键：传给 threshold_update 的是【放大后的 t】，不是原始 estimate！
     *
     *   这是实测踩到的一个 bug（写错了很难从行为上看出来）：
     *
     *   原来传的是 raw estimate（毫秒级的单个 Δd，比如 1~5ms），
     *   而阈值的量纲是"累积趋势"（12.5ms）。
     *   结果：`abs_estimate < thresh` **几乎总是成立** →
     *   一直走 k_down（缓慢下调）分支 →
     *   **阈值只降不升** → 越来越容易判拥塞 → 码率一路下探 → 饥饿。
     *
     *   正确做法（对照 pion `compare()` 的最后一行）：
     *       t := min(numDeltas, maxDeltas) * estimate
     *       a.update(t)          ← 传的是 t！
     *
     *   这样 t 与阈值同量纲（都是"累积延迟趋势"），比较才有意义：
     *     · 持续拥塞 → t 很大 → 超阈值 → k_up 快速放宽 ✔
     *     · 链路干净 → t 很小 → 在阈值内 → k_down 缓慢收紧 ✔
     *
     *   ⚠️ 症状特征：系统"能用"，但一遇到持续拥塞就把码率压死，
     *      而且阈值单调下降到下限 —— 从日志上看像"阈值自适应没生效"。
     * ================================================================ */
    s64_abs_est = (s64_t < 0) ? (0 - s64_t) : s64_t;
    threshold_update(&pst_o->st_thresh, s64_abs_est, s64_now_us);

    return en_use;
}

/* ============================ 观测 ============================ */

int64_t gcc_threshold_get_us(const gcc_overuse_t *pst_o)
{
    if (NULL == pst_o)
    {
        return 0;
    }

    return pst_o->st_thresh.s64_thresh_us;
}

int64_t gcc_kalman_get_estimate_us(const gcc_kalman_t *pst_k)
{
    if (NULL == pst_k)
    {
        return 0;
    }

    return pst_k->s64_estimate_us;
}
