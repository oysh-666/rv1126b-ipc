/**
 * @file    wrtc_gcc.c
 * @brief   GCC 带宽估计 —— `rtpgccbwe` 的逐行 C 移植（见 wrtc_gcc.h 的移植原则）
 * @author  oysh
 * @date    2026-11-02
 *
 * @par 阅读方式
 * 本文件按 Rust 原版的组织顺序分段，每段开头标出对应位置：
 * @code
 *   §1  Samples            ← imp/linear_regression_estimator/linear_regression.rs
 *   §2  PacketGroup        ← imp.rs 168~240
 *   §3  KalmanEstimator    ← imp/kalman_estimator.rs 36~70
 *   §4  LinearRegression   ← imp/linear_regression_estimator.rs 80~120
 *   §5  Detector           ← imp.rs 348~680
 *   §6  EMA                ← imp.rs 683~711
 *   §7  State 控制律        ← imp.rs 783~1075
 *   §8  顶层 API
 * @endcode
 *
 * ⚠️ 类型转换位置是**最容易出错**的地方，本文件对每处截断都写了注释。
 *    Rust 的 `f64 as u32/i64` 是**饱和转换**（NaN→0，溢出→上界），
 *    C 的直接转换是**未定义/回绕**，所以必须用本文件里的 `f64_to_u32()` /
 *    `f64_to_i64()` 包装 —— 这不是"优化"，是**保持语义一致**。
 */

#include "lib/net/wrtc/wrtc_gcc.h"

#include <math.h>
#include <string.h>

/* ============================ 转换工具 ============================ */

/** `f64 as u32` 的 Rust 语义：饱和转换，NaN → 0
 *
 * ★ 必须如此：`effective_bitrate()` 在窗口只有一个包时 duration=0，
 *   除法得 `inf`，Rust 得到 `u32::MAX`；C 直接转会**未定义**。*/
static uint32_t f64_to_u32(double f64_v)
{
    if (!(f64_v > 0.0))         /* NaN 与 <=0 都落到这里 */
    {
        return 0u;
    }
    if (f64_v >= 4294967295.0)
    {
        return 0xFFFFFFFFu;
    }
    return (uint32_t)f64_v;
}

/** `f64 as i64` 的 Rust 语义：饱和转换，NaN → 0 */
static int64_t f64_to_i64(double f64_v)
{
    if (f64_v != f64_v)         /* NaN */
    {
        return 0;
    }
    if (f64_v >= 9223372036854775807.0)
    {
        return INT64_MAX;
    }
    if (f64_v <= -9223372036854775808.0)
    {
        return INT64_MIN;
    }
    return (int64_t)f64_v;
}

/** `Duration::whole_milliseconds()` —— i64 毫秒，**向零截断** */
static int64_t ns_to_ms(int64_t s64_ns)
{
    return s64_ns / 1000000;
}

/** `Duration::whole_microseconds()` —— i64 微秒，**向零截断** */
static int64_t ns_to_us(int64_t s64_ns)
{
    return s64_ns / 1000;
}

/** `Duration::whole_days()` —— 用于时间戳回绕检测 */
static int64_t ns_to_days(int64_t s64_ns)
{
    return s64_ns / INT64_C(86400000000000);
}

/** `Duration::abs()` */
static int64_t ns_abs(int64_t s64_ns)
{
    return (s64_ns < 0) ? -s64_ns : s64_ns;
}

/** `Ord::clamp` */
static uint32_t u32_clamp(uint32_t u32_v, uint32_t u32_lo, uint32_t u32_hi)
{
    if (u32_v < u32_lo)
    {
        return u32_lo;
    }
    if (u32_v > u32_hi)
    {
        return u32_hi;
    }
    return u32_v;
}

/* ================================================================
 * §1  Samples —— linear_regression.rs 第 10~85 行
 * ================================================================ */

static void samples_init(wrtc_gcc_samples_t *pst_s)
{
    pst_s->u32_len  = 0u;
    pst_s->u32_head = 0u;
}

static uint32_t samples_len(const wrtc_gcc_samples_t *pst_s)
{
    return pst_s->u32_len;
}

/** `Samples::full()` —— 长度**等于**上限（不是大于）*/
static int32_t samples_full(const wrtc_gcc_samples_t *pst_s)
{
    return (WRTC_GCC_LR_SAMPLES_MAX_LEN == pst_s->u32_len) ? 1 : 0;
}

/**
 * @brief   取第 i 个样本，**i=0 为最新**（对应 VecDeque 的 front）
 *
 * ★ 遍历顺序必须与 Rust 一致：`slope()` 里是浮点累加，
 *   换顺序会得到**不同**的舍入结果。这不是吹毛求疵 —— 对拍时会是最后一位的差异。
 */
static const wrtc_gcc_sample_t *samples_at(const wrtc_gcc_samples_t *pst_s,
                                           uint32_t u32_i)
{
    uint32_t u32_idx = (pst_s->u32_head + WRTC_GCC_LR_SAMPLES_MAX_LEN - u32_i)
                       % WRTC_GCC_LR_SAMPLES_MAX_LEN;

    return &pst_s->ast_buf[u32_idx];
}

/**
 * @brief   `Samples::push()` —— 满了先 `pop_back()` 再 `push_front()`
 *
 * 环形数组实现：`u32_head` 指向最新；向前推一格即写入新值。
 * 满的时候这一格恰好是**最老**的那个（正好被覆盖）= 等价于 pop_back。
 */
static void samples_push(wrtc_gcc_samples_t *pst_s, double f64_x, double f64_y)
{
    pst_s->u32_head = (pst_s->u32_head + 1u) % WRTC_GCC_LR_SAMPLES_MAX_LEN;
    pst_s->ast_buf[pst_s->u32_head].f64_x = f64_x;
    pst_s->ast_buf[pst_s->u32_head].f64_y = f64_y;

    if (pst_s->u32_len < WRTC_GCC_LR_SAMPLES_MAX_LEN)
    {
        pst_s->u32_len++;
    }
}

/**
 * @brief   `Samples::slope()` —— 简单线性回归的斜率
 *
 * @return 1 = 有斜率（*pf64_out 已填）；0 = 样本不足或分母为 0
 *
 * 算式逐行照抄 linear_regression.rs 第 33~62 行。
 */
static int32_t samples_slope(const wrtc_gcc_samples_t *pst_s, double *pf64_out)
{
    double   f64_len;
    double   f64_x_mean = 0.0;
    double   f64_y_mean = 0.0;
    double   f64_num    = 0.0;
    double   f64_denum  = 0.0;
    uint32_t u32_i;

    f64_len = (double)samples_len(pst_s);
    if (f64_len < 2.0)
    {
        return 0;
    }

    for (u32_i = 0u; u32_i < pst_s->u32_len; u32_i++)
    {
        const wrtc_gcc_sample_t *pst_one = samples_at(pst_s, u32_i);

        f64_x_mean += pst_one->f64_x;
        f64_y_mean += pst_one->f64_y;
    }
    f64_x_mean /= f64_len;
    f64_y_mean /= f64_len;

    for (u32_i = 0u; u32_i < pst_s->u32_len; u32_i++)
    {
        const wrtc_gcc_sample_t *pst_one = samples_at(pst_s, u32_i);
        double                   f64_dx  = pst_one->f64_x - f64_x_mean;
        double                   f64_dy  = pst_one->f64_y - f64_y_mean;

        f64_num   += f64_dx * f64_dy;
        f64_denum += f64_dx * f64_dx;
    }

    if (0.0 != f64_denum)
    {
        *pf64_out = f64_num / f64_denum;
        return 1;
    }
    return 0;
}

/* ================================================================
 * §2  PacketGroup —— imp.rs 第 168~240 行
 * ================================================================ */

/** `PacketGroup::default()` */
static void group_default(wrtc_gcc_group_t *pst_g)
{
    pst_g->u64_departure_ns      = 0;
    pst_g->u64_arrival_ns        = 0;
    pst_g->b_has_arrival         = 0;
    pst_g->u32_n                 = 0u;
    pst_g->u64_first_arrival_ns  = 0;
    pst_g->u64_last_departure_ns = 0;
}

/**
 * `PacketGroup::add()` —— imp.rs 第 191~204 行
 *
 * ★ 注意 `if self.departure.is_zero()`：判的是**值是否为 0**，
 *   不是"是否已设置"。照抄 —— 虽然 departure 真为 0 的概率极低，
 *   但改了就和原版不等价了。
 *
 * ★ 新增的两个字段（`first_arrival` / `last_departure`）语义对齐
 *   libwebrtc `InterArrivalDelta`，见 `group_belongs_to_burst()`。
 */
static void group_add(wrtc_gcc_group_t *pst_g,
                      const wrtc_gcc_packet_t *pst_pkt)
{
    if (0 == pst_g->u64_departure_ns)
    {
        pst_g->u64_departure_ns = pst_pkt->u64_departure_ns;
    }

    if (0 == pst_g->b_has_arrival)
    {
        pst_g->u64_arrival_ns       = pst_pkt->u64_arrival_ns;
        pst_g->u64_first_arrival_ns = pst_pkt->u64_arrival_ns;
    }
    else if (pst_pkt->u64_arrival_ns > pst_g->u64_arrival_ns)
    {
        pst_g->u64_arrival_ns = pst_pkt->u64_arrival_ns;
    }
    pst_g->b_has_arrival = 1;

    /* ★ 最新发送时刻：逐包取 max（对应 C++ 里
     *   `group.send_time = std::max(group.send_time, send_time)`）*/
    if (pst_pkt->u64_departure_ns > pst_g->u64_last_departure_ns)
    {
        pst_g->u64_last_departure_ns = pst_pkt->u64_departure_ns;
    }

    pst_g->u32_n++;
}

/** `inter_departure_time_pkt()` —— T(i) 的发出时刻差 */
static int64_t group_inter_departure_pkt(const wrtc_gcc_group_t *pst_g,
                                         const wrtc_gcc_packet_t *pst_pkt)
{
    return pst_pkt->u64_departure_ns - pst_g->u64_departure_ns;
}

/**
 * @brief   `InterArrivalDelta::BelongsToBurst()` —— **逐行移植**
 *
 * @par 上游原文（`modules/congestion_controller/goog_cc/inter_arrival_delta.cc:123`）
 * @code
 *   bool InterArrivalDelta::BelongsToBurst(Timestamp arrival_time,
 *                                          Timestamp send_time) const {
 *     TimeDelta arrival_time_delta =
 *         arrival_time - current_timestamp_group_.complete_time;
 *     TimeDelta send_time_delta = send_time - current_timestamp_group_.send_time;
 *     if (send_time_delta.IsZero())
 *       return true;
 *     TimeDelta propagation_delta = arrival_time_delta - send_time_delta;
 *     if (propagation_delta < TimeDelta::Zero() &&
 *         arrival_time_delta <= kBurstDeltaThreshold &&
 *         arrival_time - current_timestamp_group_.first_arrival <
 *             kMaxBurstDuration)
 *       return true;
 *     return false;
 *   }
 * @endcode
 *
 * @par 三个条件的物理含义
 * @code
 *   ⓪ send_time_delta == 0
 *        两个包**同一时刻发出** ⇒ 必然是 pacer 一次批处理出来的，
 *        中间不可能夹着网络排队 ⇒ 无条件同组。
 *        这是最硬的保证：同一批永不被拆开。
 *
 *   ① propagation_delta < 0
 *        到达间隔 < 发出间隔 ⇒ 比"发送节奏"还紧凑
 *        ⇒ 网络在这两个包之间**没有引入额外排队**
 *        （d(i) = arrival_delta - send_delta 就是延迟梯度）
 *
 *   ② arrival_time_delta <= 5ms
 *        两个包到达间隔极短 ⇒ 视觉/缓冲层面属于"同一瞬间"
 *
 *   ③ arrival - first_arrival < 100ms          ← ★ 本移植此前缺失
 *        整个组跨度不能超过 100ms。缺了它，
 *        「① + ②」可以被无限累积：只要包一直紧挨着到，
 *        就能把任意长的突发并成一组，导致组的
 *        departure 取首包、arrival 取末包 ⇒ 跨组求差得到巨大的假负梯度。
 * @endcode
 *
 * @par 为什么 ① 和 ② 必须同时成立
 * 单独看 ②（到达间隔小）在**发送侧就是突发**时是必然成立的 ——
 * 但那种情况 ① 会 >0（网络把包拉开了），所以不算 burst。
 * 只有「发得紧 **且** 到得也紧」才是真正的链路空转。
 *
 * @return  1 = 与当前组同属一个突发（不结束组）
 */
static int32_t group_belongs_to_burst(const wrtc_gcc_group_t *pst_g,
                                      const wrtc_gcc_packet_t *pst_pkt)
{
    int64_t s64_arr_delta;
    int64_t s64_dep_delta;
    int64_t s64_prop_delta;
    int64_t s64_span_from_first;

    /* ★ 前置条件：组里已有包。调用方已保证（`b_has_arrival != 0`），
     *   这里再防一次 —— 否则下面的减法会用到 0 作基准。*/
    if (0 == pst_g->b_has_arrival)
    {
        return 1;
    }

    s64_arr_delta = (int64_t)pst_pkt->u64_arrival_ns
                    - (int64_t)pst_g->u64_arrival_ns;
    s64_dep_delta = (int64_t)pst_pkt->u64_departure_ns
                    - (int64_t)pst_g->u64_last_departure_ns;

    /* ---- ⓪ 同一时刻发出 ⇒ 必定同组 ---- */
    if (0 == s64_dep_delta)
    {
        return 1;
    }

    s64_prop_delta      = s64_arr_delta - s64_dep_delta;
    s64_span_from_first = (int64_t)pst_pkt->u64_arrival_ns
                          - (int64_t)pst_g->u64_first_arrival_ns;

    /* ---- ① + ② + ③ ---- */
    if ((s64_prop_delta < 0)
        && (s64_arr_delta <= (int64_t)WRTC_GCC_BURST_TIME_NS)
        && (s64_span_from_first < (int64_t)WRTC_GCC_MAX_BURST_NS))
    {
        return 1;
    }

    return 0;
}

/** `inter_arrival_time()` —— 组间到达差 */
static int64_t group_inter_arrival(const wrtc_gcc_group_t *pst_cur,
                                   const wrtc_gcc_group_t *pst_prev)
{
    return pst_cur->u64_arrival_ns - pst_prev->u64_arrival_ns;
}

/** `inter_departure_time()` —— 组间发出差 */
static int64_t group_inter_departure(const wrtc_gcc_group_t *pst_cur,
                                     const wrtc_gcc_group_t *pst_prev)
{
    return pst_cur->u64_departure_ns - pst_prev->u64_departure_ns;
}

/** `inter_delay_variation()` —— 组间延迟变化 d(i)，GCC 的核心输入 */
static int64_t group_inter_delay_variation(const wrtc_gcc_group_t *pst_cur,
                                           const wrtc_gcc_group_t *pst_prev)
{
    return group_inter_arrival(pst_cur, pst_prev)
           - group_inter_departure(pst_cur, pst_prev);
}

/* ================================================================
 * §3  KalmanEstimator —— imp/kalman_estimator.rs 第 36~70 行
 * ================================================================ */

/** `KalmanEstimator::default()` */
static void kalman_init(wrtc_gcc_kalman_t *pst_k)
{
    pst_k->u64_measure_ns             = 0;
    pst_k->f64_gain                   = 0.0;
    pst_k->f64_measurement_uncertainty = 0.0;
    pst_k->f64_estimate_error         = WRTC_GCC_KALMAN_INITIAL_ERROR_COVARIANCE;
    pst_k->u64_estimate_ns            = 0;
}

/**
 * `KalmanEstimator::update()` —— 逐行照抄
 *
 * @par 三个"看不懂但必须照抄"的点
 * ① `alpha = 0.99^(30 / (1000*5*1e6))` —— 指数约 6e-9，alpha ≈ 1.0
 *    （精确到 double 精度内就是 1.0）。上游注释说明它本该用 f_max 计算，
 *    但"没有找到任何实现真的用它"。
 * ② `zms` 先把 z 截断到**微秒**再除以 1000 —— 不是直接 ns/1e6。
 *    这个截断会让 zms 有 1µs 粒度，影响后续平方项。
 * ③ `.max(1.0)` 作用在**整个**更新式外面。
 */
static void kalman_update(wrtc_gcc_kalman_t *pst_k,
                          const wrtc_gcc_group_t *pst_prev,
                          const wrtc_gcc_group_t *pst_cur)
{
    int64_t s64_z;
    double  f64_zms;
    double  f64_alpha;
    double  f64_root;
    double  f64_root3;
    double  f64_estimate_uncertainty;

    pst_k->u64_measure_ns = group_inter_delay_variation(pst_cur, pst_prev);

    s64_z   = pst_k->u64_measure_ns - pst_k->u64_estimate_ns;
    f64_zms = (double)ns_to_us(s64_z) / 1000.0;

    /* ★ 注意常数：0.99 = 1 - CHI(0.01)，这是 ONE_MINUS_CHI.powf(..) */
    f64_alpha = pow(1.0 - WRTC_GCC_KALMAN_CHI,
                    30.0 / (1000.0 * 5.0 * 1000000.0));
    f64_root  = sqrt(pst_k->f64_measurement_uncertainty);
    f64_root3 = 3.0 * f64_root;

    if (f64_zms > f64_root3)
    {
        pst_k->f64_measurement_uncertainty =
            f64_alpha * pst_k->f64_measurement_uncertainty
            + (1.0 - f64_alpha) * (f64_root3 * f64_root3);
    }
    else
    {
        pst_k->f64_measurement_uncertainty =
            f64_alpha * pst_k->f64_measurement_uncertainty
            + (1.0 - f64_alpha) * (f64_zms * f64_zms);
    }
    if (pst_k->f64_measurement_uncertainty < 1.0)
    {
        pst_k->f64_measurement_uncertainty = 1.0;
    }

    f64_estimate_uncertainty = pst_k->f64_estimate_error + WRTC_GCC_KALMAN_Q;
    pst_k->f64_gain          = f64_estimate_uncertainty
                               / (f64_estimate_uncertainty
                                  + pst_k->f64_measurement_uncertainty);
    pst_k->u64_estimate_ns  += f64_to_i64(pst_k->f64_gain * f64_zms * 1000000.0);
    pst_k->f64_estimate_error =
        (1.0 - pst_k->f64_gain) * f64_estimate_uncertainty;
}

/* ================================================================
 * §4  LinearRegressionEstimator —— imp/linear_regression_estimator.rs
 * ================================================================ */

/** `LinearRegressionEstimator::with_samples_max_len()` */
static void lr_init(wrtc_gcc_lr_t *pst_lr)
{
    pst_lr->u64_estimate_ns    = 0;
    pst_lr->u64_measure_ns     = 0;
    pst_lr->u64_accumulated_ns = 0;
    pst_lr->u64_smoothed_ns    = 0;
    samples_init(&pst_lr->st_samples);
}

/**
 * `LinearRegressionEstimator::update()` —— 逐行照抄
 *
 * @par ★★ 最容易抄错的地方：`Duration * f64` 会**各自截断**
 * Rust 的 `0.9 * smoothed + 0.1 * accumulated` 不是"算完再截断一次"，
 * 而是：
 * @code
 *   t1 = Duration::nanoseconds((smoothed_ns   as f64 * 0.9) as i64)
 *   t2 = Duration::nanoseconds((accumulated_ns as f64 * 0.1) as i64)
 *   smoothed = t1 + t2
 * @endcode
 * 两次截断。合并成一次会累积出毫秒级偏差。
 *
 * @par 还有 `1.0 - 0.9` 的浮点值
 * `1f64 - 0.9f64` 在 IEEE754 里 = `0.09999999999999998`，
 * **不是** 0.1。写成字面量 0.1 就会与原版不同。
 */
static void lr_update(wrtc_gcc_lr_t *pst_lr,
                      const wrtc_gcc_group_t *pst_prev,
                      const wrtc_gcc_group_t *pst_cur)
{
    double  f64_c_smooth;
    double  f64_c_acc;
    int64_t s64_t1;
    int64_t s64_t2;
    double  f64_slope;

    pst_lr->u64_measure_ns = group_inter_delay_variation(pst_cur, pst_prev);
    pst_lr->u64_accumulated_ns += pst_lr->u64_measure_ns;

    /* ★ 两次独立截断，见上面注释 */
    f64_c_smooth = WRTC_GCC_LR_SMOOTHING_FACTOR;             /* 0.9 */
    f64_c_acc    = 1.0 - WRTC_GCC_LR_SMOOTHING_FACTOR;       /* 0.09999999999999998 */

    s64_t1 = f64_to_i64((double)pst_lr->u64_smoothed_ns * f64_c_smooth);
    s64_t2 = f64_to_i64((double)pst_lr->u64_accumulated_ns * f64_c_acc);

    pst_lr->u64_smoothed_ns = s64_t1 + s64_t2;

    /* ★ 组到达时刻（`group.arrival.unwrap()`）—— 调用前已保证有值 */
    samples_push(&pst_lr->st_samples,
                 (double)pst_cur->u64_arrival_ns / 1000000000.0,
                 (double)pst_lr->u64_smoothed_ns / 1000000000.0);

    /* ★ 样本不足时不动 estimate（避免开头斜率剧烈跳动）*/
    if ((0 != samples_full(&pst_lr->st_samples)) &&
        (0 != samples_slope(&pst_lr->st_samples, &f64_slope)))
    {
        /* 斜率无量纲，但这里"当作毫秒"用 —— 上游明确这么写 */
        pst_lr->u64_estimate_ns =
            f64_to_i64(f64_slope * 1000000.0)
            * (int64_t)WRTC_GCC_LR_GAIN;
    }
}

/* ================================================================
 * §5  Detector —— imp.rs 第 348~680 行
 * ================================================================ */

/**
 * `Detector::new()` —— imp.rs 第 349~375 行
 *
 * ⚠️ 上游 `last_use_detector_update: Instant::now()` 是**构造时刻**；
 *    这里必须传进来，否则首次 `overuse_filter()` 的 `delta` 会算成
 *    "从 0 到现在"，导致 `increasing_duration` 一步跨到阈值之上。
 */
static void detector_init(wrtc_gcc_detector_t *pst_d, int32_t e_estimator,
                          uint64_t u64_now_ns)
{
    memset(pst_d, 0, sizeof(*pst_d));

    group_default(&pst_d->st_group);
    group_default(&pst_d->st_prev_group);
    pst_d->b_has_prev_group = 0;

    pst_d->u32_window_n = 0u;

    pst_d->b_has_last_loss_update = 0;
    pst_d->u64_last_loss_update_ns = 0u;
    pst_d->f64_loss_average        = 0.0;

    pst_d->e_estimator = e_estimator;
    kalman_init(&pst_d->st_kalman);
    lr_init(&pst_d->st_lr);

    pst_d->u64_threshold_ns            = WRTC_GCC_INITIAL_DEL_VAR_TH_NS;
    pst_d->b_has_last_threshold_update = 0;
    pst_d->u64_last_threshold_update_ns = 0u;
    pst_d->s64_num_deltas              = 0;

    pst_d->u64_last_use_detector_update_ns = u64_now_ns;
    pst_d->u32_increasing_counter          = 0u;
    pst_d->u64_last_overuse_estimate_ns    = 0;
    pst_d->u64_increasing_duration_ns      = 0;

    pst_d->u32_rtts_n    = 0u;
    pst_d->u32_rtts_head = 0u;

    pst_d->e_usage = (int32_t)WRTC_GCC_USAGE_NORMAL;

    pst_d->u64_twcc_extended_seqnum = 0u;
}

/**
 * @brief   `estimation_impl.estimate()` / `.measure()` 的分派
 */
static int64_t detector_estimate_ns(const wrtc_gcc_detector_t *pst_d)
{
    if ((int32_t)WRTC_GCC_EST_LINEAR == pst_d->e_estimator)
    {
        return pst_d->st_lr.u64_estimate_ns;
    }
    return pst_d->st_kalman.u64_estimate_ns;
}

/*
 * ★ 上游还有 `estimator_impl.measure()`，但它**只**用于 Debug 打印和
 *   `gst::log!` 诊断输出（imp.rs 第 333~347、665~675 行），不参与任何计算。
 *   本模块不移植那些日志，故该访问器无需存在 —— 删掉可避免 -Wunused-function，
 *   且不影响任何算式。
 */

/** `estimator_impl.update()` 的分派 */
static void detector_estimator_update(wrtc_gcc_detector_t *pst_d,
                                      const wrtc_gcc_group_t *pst_prev,
                                      const wrtc_gcc_group_t *pst_cur)
{
    if ((int32_t)WRTC_GCC_EST_LINEAR == pst_d->e_estimator)
    {
        lr_update(&pst_d->st_lr, pst_prev, pst_cur);
    }
    else
    {
        kalman_update(&pst_d->st_kalman, pst_prev, pst_cur);
    }
}

/** `newest_packet_in_window_ts()` —— 最大 seqnum 那包的到达时刻 */
static int64_t detector_newest_ts(const wrtc_gcc_detector_t *pst_d)
{
    return pst_d->ast_window[pst_d->u32_window_n - 1u].u64_arrival_ns;
}

/** `oldest_packet_in_window_ts()` —— 最小 seqnum 那包的到达时刻 */
static int64_t detector_oldest_ts(const wrtc_gcc_detector_t *pst_d)
{
    return pst_d->ast_window[0].u64_arrival_ns;
}

/** 从窗口移除下标 0（最老）的包 */
static void detector_window_remove_oldest(wrtc_gcc_detector_t *pst_d)
{
    if (pst_d->u32_window_n <= 1u)
    {
        pst_d->u32_window_n = 0u;
        return;
    }

    (void)memmove(&pst_d->ast_window[0], &pst_d->ast_window[1],
                  (size_t)(pst_d->u32_window_n - 1u)
                  * sizeof(pst_d->ast_window[0]));
    pst_d->u32_window_n--;
}

/**
 * `evict_old_packets()` —— imp.rs 第 389~410 行
 *
 * @par 两个循环的用途不同
 * ① 正常淘汰：窗口跨度超过 **1000ms** 就丢最老的
 * ② 回绕保护：若最新包的到达时刻**早于**最老的超过 1 天，
 *    说明 remote-ts 发生了回绕（24bit 参考时间溢出），整窗作废
 *    —— 不这么做内存会一直涨且数据全错。
 *
 * ★ 照抄一个细节：两个循环都用**当前的** oldest/newest 重算条件
 *   （每轮删除后值会变），所以不能缓存到循环外。
 */
static void detector_evict_old(wrtc_gcc_detector_t *pst_d)
{
    int64_t s64_newest;

    while (pst_d->u32_window_n > 1u)
    {
        s64_newest = detector_newest_ts(pst_d);
        if (!((s64_newest > detector_oldest_ts(pst_d)) &&
              ((s64_newest - detector_oldest_ts(pst_d))
               > WRTC_GCC_PACKETS_RECEIVED_WINDOW_NS)))
        {
            break;
        }
        detector_window_remove_oldest(pst_d);
    }

    while (pst_d->u32_window_n > 1u)
    {
        s64_newest = detector_newest_ts(pst_d);
        if (!((s64_newest < detector_oldest_ts(pst_d)) &&
              (ns_to_days(detector_oldest_ts(pst_d) - s64_newest) > 0)))
        {
            break;
        }
        detector_window_remove_oldest(pst_d);
    }
}

/**
 * `update_last_received_packets()` —— 按 **seqnum 有序**插入
 *
 * ★ 上游是 `BTreeMap<u64, Packet>`：
 *   · 同一 seqnum 重复到达 → **覆盖**（`insert` 语义）
 *   · 迭代顺序按 seqnum 升序
 *   这里用升序数组 + 二分查找复刻，语义一致。
 *
 * ⚠️ 硬上限保护（上游没有，因为 BTreeMap 无限）：
 *   淘汰之后仍满 → 说明 1s 窗口内超过 1024 包（>8.5 Mbps@1500B），
 *   此时丢弃最老的再插入，保证内存有界且仍然按时间淘汰。
 */
static void detector_window_insert(wrtc_gcc_detector_t *pst_d,
                                   const wrtc_gcc_packet_t *pst_pkt)
{
    uint32_t u32_lo = 0u;
    uint32_t u32_hi = pst_d->u32_window_n;
    uint32_t u32_mid;

    /* 二分找插入点（lower_bound）*/
    while (u32_lo < u32_hi)
    {
        u32_mid = u32_lo + (u32_hi - u32_lo) / 2u;
        if (pst_d->ast_window[u32_mid].u64_seqnum < pst_pkt->u64_seqnum)
        {
            u32_lo = u32_mid + 1u;
        }
        else
        {
            u32_hi = u32_mid;
        }
    }

    if ((u32_lo < pst_d->u32_window_n) &&
        (pst_d->ast_window[u32_lo].u64_seqnum == pst_pkt->u64_seqnum))
    {
        /* 重复 seqnum → 覆盖 */
        pst_d->ast_window[u32_lo] = *pst_pkt;
        return;
    }

    if (pst_d->u32_window_n >= WRTC_GCC_PKT_WINDOW_MAX)
    {
        detector_window_remove_oldest(pst_d);
        if (u32_lo > 0u)
        {
            u32_lo--;
        }
    }

    if (u32_lo < pst_d->u32_window_n)
    {
        (void)memmove(&pst_d->ast_window[u32_lo + 1u],
                      &pst_d->ast_window[u32_lo],
                      (size_t)(pst_d->u32_window_n - u32_lo)
                      * sizeof(pst_d->ast_window[0]));
    }
    pst_d->ast_window[u32_lo] = *pst_pkt;
    pst_d->u32_window_n++;
}

/**
 * `effective_bitrate()` —— imp.rs 第 422~444 行
 *
 * ★★ 这是整个算法里**最重要的观测量**：对端在最近 1 秒里实际收到多少。
 *
 * @par 两个用法（都不是诊断）
 * ① `delay_control()` 过载时：`min(est×0.95, BETA×effective)`
 *    —— 保证不会降到自己"实际发不到"的速率以下
 * ② `compute_increased_rate()` 增速上限：`1.5×effective`
 *    —— 不许一次涨过实测吞吐的 1.5 倍
 *
 * ⚠️ 窗口里只有 1 个包时 `duration == 0` ⇒ 除零。
 *    上游得 `inf`，`as u32` 饱和成 `u32::MAX`。本实现用
 *    `f64_to_u32()` 保持同样行为（**不是**改成 0）。
 */
static uint32_t detector_effective_bitrate(const wrtc_gcc_detector_t *pst_d)
{
    int64_t  s64_duration;
    double   f64_bits = 0.0;
    uint32_t u32_i;

    if (0u == pst_d->u32_window_n)
    {
        return 0u;
    }

    s64_duration = detector_newest_ts(pst_d) - detector_oldest_ts(pst_d);

    for (u32_i = 0u; u32_i < pst_d->u32_window_n; u32_i++)
    {
        f64_bits += (double)pst_d->ast_window[u32_i].u32_size;
    }
    f64_bits *= 8.0;

    return f64_to_u32(f64_bits
                      / ((double)s64_duration / 1000000000.0));
}

/**
 * `update_rtts()` —— imp.rs 第 450~461 行
 *
 * ⚠️ 名字叫 RTT，实际算的是 `now - departure` 的**最小值**，
 *    也就是"这批包从发出到现在过了多久"。上游就这么写的，照抄。
 *    （真正的 RTT 需要 RTCP 的 LSR/DLSR，这里没有。）
 */
static void detector_update_rtts(wrtc_gcc_detector_t *pst_d,
                                 const wrtc_gcc_packet_t *apkt, uint32_t u32_n,
                                 uint64_t u64_now_ns)
{
    int64_t  s64_rtt = INT64_MAX;
    uint32_t u32_i;

    for (u32_i = 0u; u32_i < u32_n; u32_i++)
    {
        int64_t s64_one = (int64_t)u64_now_ns
                          - apkt[u32_i].u64_departure_ns;

        if (s64_one < s64_rtt)
        {
            s64_rtt = s64_one;
        }
    }

    /* push_back + 超长时 pop_front */
    if (pst_d->u32_rtts_n < WRTC_GCC_ROUND_TRIP_TIME_WINDOW_SIZE)
    {
        pst_d->au64_rtts[pst_d->u32_rtts_n] = s64_rtt;
        pst_d->u32_rtts_n++;
    }
    else
    {
        (void)memmove(&pst_d->au64_rtts[0], &pst_d->au64_rtts[1],
                      (WRTC_GCC_ROUND_TRIP_TIME_WINDOW_SIZE - 1u)
                      * sizeof(pst_d->au64_rtts[0]));
        pst_d->au64_rtts[WRTC_GCC_ROUND_TRIP_TIME_WINDOW_SIZE - 1u] = s64_rtt;
    }
}

/** `rtt()` —— imp.rs 第 463~472 行（空窗时 Rust 得 NaN→0）*/
static int64_t detector_rtt_ns(const wrtc_gcc_detector_t *pst_d)
{
    double   f64_sum = 0.0;
    uint32_t u32_i;

    if (0u == pst_d->u32_rtts_n)
    {
        return 0;
    }

    for (u32_i = 0u; u32_i < pst_d->u32_rtts_n; u32_i++)
    {
        f64_sum += (double)pst_d->au64_rtts[u32_i];
    }

    return f64_to_i64(f64_sum / (double)pst_d->u32_rtts_n);
}

/**
 * `compute_loss_average()` —— imp.rs 第 567~580 行
 *
 * 指数加权：新丢包率权重随时间间隔衰减。
 * `exp(-Δt_ms)` 的语义是"上次更新在 Δt 毫秒前，旧值衰减 e^-Δt"。
 *
 * ⚠️ 注意 `-Duration.whole_milliseconds() as f64`：Δt=5ms → exp(-5)=0.0067，
 *    旧值几乎全丢，立刻跟随新值。Δt=1ms → exp(-1)=0.37。
 */
static void detector_compute_loss_average(wrtc_gcc_detector_t *pst_d,
                                          double f64_loss_fraction,
                                          uint64_t u64_now_ns)
{
    if (0 != pst_d->b_has_last_loss_update)
    {
        double f64_dt_ms = (double)ns_to_ms(
            (int64_t)(u64_now_ns - pst_d->u64_last_loss_update_ns));

        pst_d->f64_loss_average =
            f64_loss_fraction
            + exp(-f64_dt_ms) * (pst_d->f64_loss_average - f64_loss_fraction);
    }

    pst_d->u64_last_loss_update_ns = u64_now_ns;
    pst_d->b_has_last_loss_update  = 1;
}

/**
 * `update_threshold()` —— imp.rs 第 610~640 行
 *
 * @par 这是 GCC 里最"玄"的一段，必须照抄
 * @code
 *   if |estimate| > threshold + 15ms:   ← 一次性大跳变，重置基准后**直接返回**
 *        last_threshold_update = now; return;
 *   k = (|estimate| < threshold) ? K_D : K_U
 *   Δt = min(now - last, 100ms)
 *   d  = |estimate| - threshold
 *   add = k * d_ms * Δt_ms
 *   threshold += add * 100 * 1000   （纳秒）
 *   clamp(6ms, 600ms)
 * @endcode
 *
 * @par 三个关键点
 * ① `abs_estimate > threshold + MAX_M_MINUS_DEL_VAR_TH` 时**不更新阈值**，
 *    只把基准时间推到 now。这是"剧烈变化不参与自适应"—— 否则一个尖峰
 *    会把阈值抬到 600ms 上限，之后彻底失去检测能力。
 * ② `k` 取 K_D(1.8e-4) 还是 K_U(1e-2)，**相差 55 倍** ⇒ 阈值下降极慢、
 *    上升极快。这是非对称的，故意如此。
 * ③ `add * 100 * 1000` 那个换算 —— 上游就这么乘的，照抄。
 */
static void detector_update_threshold(wrtc_gcc_detector_t *pst_d,
                                      int64_t s64_estimate_ns,
                                      uint64_t u64_now_ns)
{
    /* ================================================================
     * ★★★ 阈值自适应系数 —— 对齐 libwebrtc `TrendlineEstimator`
     *
     * @par 上游原文（`modules/congestion_controller/goog_cc/trendline_estimator.cc`）
     * @code
     *   TrendlineEstimator::TrendlineEstimator(...)
     *       : k_up_(0.0087), k_down_(0.039), ...          // 第 173~174 行
     *
     *   void TrendlineEstimator::UpdateThreshold(double modified_trend,
     *                                            int64_t now_ms) {
     *     if (fabs(modified_trend) > threshold_ + kMaxAdaptOffsetMs) {
     *       // Avoid adapting the threshold to big latency spikes, ...
     *       last_update_ms_ = now_ms;
     *       return;
     *     }
     *     const double k = fabs(modified_trend) < threshold_ ? k_down_ : k_up_;
     *     const int64_t kMaxTimeDeltaMs = 100;
     *     int64_t time_delta_ms = std::min(now_ms - last_update_ms_,
     *                                      kMaxTimeDeltaMs);
     *     threshold_ += k * (fabs(modified_trend) - threshold_) * time_delta_ms;
     *     threshold_ = SafeClamp(threshold_, 6.f, 600.f);
     *     last_update_ms_ = now_ms;
     *   }
     * @endcode
     *
     * @par 单位换算：为什么本文件里的 k 值比上游大 10 倍
     * 上游 `threshold_` 是 **ms**（double），本文件是 **ns**（uint64）。
     * 第 950 行附近的实际运算是：
     * @code
     *   d_ms = (|est|_ns - th_ns) / 1e6
     *   th_ns += k * d_ms * dt_ms * 1e5
     *   ⇒ th_ns += k * 0.1 * (|est|_ns - th_ns) * dt_ms
     *   ⇒ th_ms += k * 0.1 * d_ms * dt_ms
     * @endcode
     * 与上游 `th_ms += k_lib * d_ms * dt_ms` 对比 ⇒ `k_lib = k_us × 0.1`
     * @code
     *   上游 0.0087 → 本文件 0.087
     *   上游 0.039  → 本文件 0.39
     * @endcode
     *
     * @par 此前本文件的值（0.01 / 0.00018）错在哪 —— 数量级错误
     * @code
     *   k_u = 0.01      → 等效上游 0.0010   （上游 0.0087，小 8.7×）
     *   k_d = 0.00018   → 等效上游 0.000018 （上游 0.039，小 2167×）
     * @endcode
     *
     * @par 为什么这个错误是致命的
     * 上游的设计意图是 **`k_down > k_up`（0.039 > 0.0087，差 4.5 倍）**：
     * @code
     *   估计值小 ⇒ 阈值应**快速回落到**估计值附近 ⇒ 检测保持灵敏
     *   估计值大 ⇒ 阈值只**缓慢上调** ⇒ 不被单次尖峰废掉
     * @endcode
     * 而 `0.00018` 让 `k_down` 比 `k_up` 小 555 倍 —— **方向完全反了**：
     * @code
     *   阈值涨上去就几乎下不来
     *   ⇒ 检测器灵敏度单调退化
     *   ⇒ `over` 永远是 0（实测日志 `over=0 under=0` 全程成立）
     *   ⇒ 只剩丢包控制器在干活 ⇒ 靠真丢包才发现拥塞，已经晚了
     * @endcode
     * 实测佐证（2026-11-02 的历史日志）：`th_us` 从 53382 一路涨到
     * 58589 且从未回落 —— 当时归因为"漏掉减法"，补了减法后
     * 方向对了但**幅度仍小 2167 倍**，所以 `th_us` 现在贴在 6ms 下限附近。
     *
     * @par 为什么贴在下限反而不算错
     * 千兆内网 `estimate` 常只有 ±0.1ms，阈值会迅速收敛到远小于 6ms 的值，
     * 被 `SafeClamp(…, 6, 600)` 钳在下限 —— 这与上游行为一致。
     * 只有在真实拥塞（estimate 涨到几十 ms）时，正确的大 `k_up` 才会
     * 让阈值跟上，`k_down` 才会让它回落。**这正是我们缺的能力。**
     * ================================================================ */
    const double f64_k_u          = 0.087;   /* 上游 0.0087 × 10 */
    const double f64_k_d          = 0.39;    /* 上游 0.039  × 10 */
    int64_t      s64_abs_estimate;
    int64_t      s64_time_delta_ns;
    int64_t      s64_time_delta_ms;
    int64_t      s64_d_ms;
    double       f64_k;
    double       f64_add;

    if (0 == pst_d->b_has_last_threshold_update)
    {
        pst_d->u64_last_threshold_update_ns = u64_now_ns;
        pst_d->b_has_last_threshold_update  = 1;
    }

    s64_abs_estimate = ns_abs(s64_estimate_ns);

    if (s64_abs_estimate
        > (pst_d->u64_threshold_ns + WRTC_GCC_MAX_M_MINUS_DEL_VAR_TH_NS))
    {
        pst_d->u64_last_threshold_update_ns = u64_now_ns;
        return;
    }

    f64_k = (s64_abs_estimate < pst_d->u64_threshold_ns) ? f64_k_d : f64_k_u;

    s64_time_delta_ns = (int64_t)(u64_now_ns
                                  - pst_d->u64_last_threshold_update_ns);
    if (s64_time_delta_ns > WRTC_GCC_DELAY_UPDATE_INTERVAL_NS)
    {
        s64_time_delta_ns = WRTC_GCC_DELAY_UPDATE_INTERVAL_NS;   /* MAX_TIME_DELTA */
    }
    s64_time_delta_ms = ns_to_ms(s64_time_delta_ns);

    /* ★★ d = |estimate| − threshold（**有符号**，Rust 原文 `let d =
     *    abs_estimate - self.threshold;`）
     *
     * @par 这里曾经抄错（2026-11-02 实测发现）
     * 第一版写成 `s64_d_ms = ns_to_ms(s64_abs_estimate);` —— 漏掉了
     * 减阈值。后果**极其隐蔽**：
     *   · estimate 通常只有几毫秒，远小于阈值（初始 12.5ms，可涨到 600ms）
     *     所以正确的 d 应该**恒为负** ⇒ 阈值持续向 6ms 下限收缩
     *   · 漏掉减法后 d 恒为正 ⇒ 阈值**单调上涨**，永不回落
     *   · 实测证据：`th_us` 从 53382 一路涨到 58589 且从不下降
     *     ⇒ 检测器灵敏度持续退化 ⇒ `over` 永远是 0
     *     ⇒ 最后只剩丢包控制器在干活（靠真丢包才发现拥塞）
     *
     * @par 为什么这个错误在单测里没暴露
     * 单测 [⑥] 用的是 "d(i)=+1ms/组" 的强信号，即便阈值上涨，
     * 放大后的估计仍能超过它。而真机上是 ±50µs 的弱信号，
     * 阈值一旦漂高就彻底失去检测能力。**弱信号场景才是真正的考验。*/
    s64_d_ms = ns_to_ms(s64_abs_estimate - (int64_t)pst_d->u64_threshold_ns);

    f64_add = f64_k * (double)s64_d_ms * (double)s64_time_delta_ms;

    pst_d->u64_threshold_ns += f64_to_i64(f64_add * 100.0 * 1000.0);

    if (pst_d->u64_threshold_ns < WRTC_GCC_MIN_THRESHOLD_NS)
    {
        pst_d->u64_threshold_ns = WRTC_GCC_MIN_THRESHOLD_NS;
    }
    if (pst_d->u64_threshold_ns > WRTC_GCC_MAX_THRESHOLD_NS)
    {
        pst_d->u64_threshold_ns = WRTC_GCC_MAX_THRESHOLD_NS;
    }

    pst_d->u64_last_threshold_update_ns = u64_now_ns;
}

/**
 * `compare_threshold()` —— imp.rs 第 582~608 行
 *
 * @par ★★ 那个 `min(num_deltas, 60)` 放大因子
 * 上游注释坦白写着：
 * > It is unclear where that factor is coming from but all implementations
 * > we found have it (libwebrtc, pion, jitsi...), and the algorithm does
 * > not work without it.
 *
 * 含义：估计值（单组延迟变化）太小，直接跟阈值比永远判不出过载。
 * 所以按"已经累积了多少个 delta"放大，最多放大 60 倍。
 * **删掉它算法就不工作了** —— 这是必须照抄的头号理由。
 *
 * ⚠️ `num_deltas` 从 1 开始（先自增再判断），所以前两次调用返回 Normal。
 */
static int32_t detector_compare_threshold(wrtc_gcc_detector_t *pst_d,
                                          int64_t *ps64_amplified_out,
                                          uint64_t u64_now_ns)
{
    /* FIXME(上游原文保留): 见函数注释 */
    const int64_t s64_max_deltas = 60;

    int64_t s64_estimate;
    int64_t s64_amp;
    int32_t e_usage;

    pst_d->s64_num_deltas += 1;

    if (pst_d->s64_num_deltas < 2)
    {
        *ps64_amplified_out = detector_estimate_ns(pst_d);
        return (int32_t)WRTC_GCC_USAGE_NORMAL;
    }

    s64_estimate = detector_estimate_ns(pst_d);
    s64_amp      = s64_estimate
                  * ((pst_d->s64_num_deltas < s64_max_deltas)
                         ? pst_d->s64_num_deltas
                         : s64_max_deltas);

    if (s64_amp > pst_d->u64_threshold_ns)
    {
        e_usage = (int32_t)WRTC_GCC_USAGE_OVER;
    }
    else if (s64_amp < -pst_d->u64_threshold_ns)
    {
        e_usage = (int32_t)WRTC_GCC_USAGE_UNDER;
    }
    else
    {
        e_usage = (int32_t)WRTC_GCC_USAGE_NORMAL;
    }

    detector_update_threshold(pst_d, s64_amp, u64_now_ns);

    *ps64_amplified_out = s64_amp;
    return e_usage;
}
/**
 * `overuse_filter()` —— imp.rs 第 642~680 行
 *
 * @par 为什么要"持续 10ms 且至少 2 次"才认定过载
 * 单次 Over 很可能是一个大包（I 帧）造成的瞬时抖动。
 * 要求 `increasing_duration > 10ms` **且** `counter > 1` **且**
 * 放大估计值还在**继续变大**（`amp > last_overuse_estimate`），
 * 三条同时满足才切到 `usage = Over`。
 *
 * @par 这个滤波器对 I 帧尖峰的影响
 * I 帧在 30fps 下每 1 秒来一次，单帧延迟变化可能瞬间远超阈值；
 * 但"持续 10ms 以上 + 连续增大"的门槛会把它过滤掉一部分
 * —— 这是 GCC 对突发流量的天然抗性，也是我们依赖的性质。
 */
static void detector_overuse_filter(wrtc_gcc_detector_t *pst_d,
                                    uint64_t u64_now_ns)
{
    int64_t  s64_amp       = 0;
    int32_t  e_th_usage;
    uint64_t u64_delta_ns;

    e_th_usage = detector_compare_threshold(pst_d, &s64_amp, u64_now_ns);

    u64_delta_ns = u64_now_ns - pst_d->u64_last_use_detector_update_ns;
    pst_d->u64_last_use_detector_update_ns = u64_now_ns;

    if ((int32_t)WRTC_GCC_USAGE_OVER == e_th_usage)
    {
        pst_d->u64_increasing_duration_ns += (int64_t)u64_delta_ns;
        pst_d->u32_increasing_counter++;

        if ((pst_d->u64_increasing_duration_ns > WRTC_GCC_OVERUSE_TIME_TH_NS)
            && (pst_d->u32_increasing_counter > 1u)
            && (s64_amp > pst_d->u64_last_overuse_estimate_ns))
        {
            pst_d->e_usage = (int32_t)WRTC_GCC_USAGE_OVER;
        }
    }
    else
    {
        pst_d->u64_increasing_duration_ns = 0;
        pst_d->u32_increasing_counter     = 0u;
        pst_d->e_usage                    = e_th_usage;
    }

    pst_d->u64_last_overuse_estimate_ns = s64_amp;
}

/**
 * `Detector::update()` —— imp.rs 第 474~565 行
 *
 * ★★ **整个算法的入口**，也是最容易抄错的一段。四个关键动作：
 *
 * @par ① seqnum 展开（16bit → 64bit）
 * TWCC 序号只有 16 位会回绕。这里用"离上一次最近的解释"展开：
 * 若与上次差值 > 32767（半个空间），说明跨过了 65536 边界。
 * ⚠️ 这是**就地改写传进来的数组**（照抄 `pkt.seqnum = seqnum`）。
 *
 * @par ② 5.2 预过滤 —— 把包聚成"组"
 * @code
 *   仍然属于当前组的条件（任一满足）:
 *     a) 发出间隔 < BURST_TIME(5ms)                      ← 同一帧/同一突发
 *     b) 到达间隔 < BURST_TIME 且 d(i) < 0                ← RFC 5.2 原话
 *   否则：结束当前组，交给估计器
 * @endcode
 *
 * @par ③ 乱序与"反馈太晚"的处理
 *   · `arrival < group.arrival`  → 忽略（乱序到达）
 *   · `departure < group.departure` → 忽略（反馈来晚，无法归组）
 *
 * @par ④ 组结束后**同时**跑估计器和过载检测
 * 上游顺序是 `estimator.update()` → `overuse_filter()`，
 * 不可交换：overuse_filter 读的是刚更新过的 estimate。
 */
static void detector_update(wrtc_gcc_detector_t *pst_d,
                            wrtc_gcc_packet_t *apkt, uint32_t u32_n,
                            uint64_t u64_now_ns)
{
    double   f64_lost_packets = 0.0;
    uint32_t u32_n_packets;
    uint32_t u32_i;

    detector_update_rtts(pst_d, apkt, u32_n, u64_now_ns);

    u32_n_packets = u32_n;      /* ★ Rust 在循环**之前**取 len */

    for (u32_i = 0u; u32_i < u32_n; u32_i++)
    {
        wrtc_gcc_packet_t *pst_pkt = &apkt[u32_i];
        uint64_t           u64_seqnum;

        /* ---- ① seqnum 展开 ---- */
        u64_seqnum = pst_pkt->u64_seqnum
                     + (pst_d->u64_twcc_extended_seqnum & ~(uint64_t)0xFFFFu);

        if (u64_seqnum < pst_d->u64_twcc_extended_seqnum)
        {
            uint64_t u64_diff = pst_d->u64_twcc_extended_seqnum - u64_seqnum;

            if (u64_diff > (uint64_t)INT16_MAX)
            {
                u64_seqnum += (uint64_t)1u << 16;
            }
        }
        else
        {
            uint64_t u64_diff = u64_seqnum - pst_d->u64_twcc_extended_seqnum;

            if (u64_diff > (uint64_t)INT16_MAX)
            {
                if (u64_seqnum < ((uint64_t)1u << 16))
                {
                    /* 上游此处 eprintln! 后**仍然继续**（不自增也不返回）*/
                }
                else
                {
                    u64_seqnum -= (uint64_t)1u << 16;
                }
            }
        }

        if (u64_seqnum > pst_d->u64_twcc_extended_seqnum)
        {
            pst_d->u64_twcc_extended_seqnum = u64_seqnum;
        }

        pst_pkt->u64_seqnum = u64_seqnum;

        /* ---- 丢失的包只计数，不参与分组 ---- */
        if (0 == pst_pkt->u64_arrival_ns)
        {
            f64_lost_packets += 1.0;
            continue;
        }

        detector_window_insert(pst_d, pst_pkt);
        detector_evict_old(pst_d);

        /* ---- ② 第一包直接建组 ---- */
        if (0 == pst_d->st_group.b_has_arrival)
        {
            group_add(&pst_d->st_group, pst_pkt);
            continue;
        }

        /* ---- ③ 乱序：到达时刻更早 ---- */
        if (pst_pkt->u64_arrival_ns < pst_d->st_group.u64_arrival_ns)
        {
            continue;
        }

        /* ---- 发出时刻倒退的包无法归组（反馈太晚）---- */
        if (pst_pkt->u64_departure_ns >= pst_d->st_group.u64_departure_ns)
        {
            /* ★★ 分组判定：**完整对齐 libwebrtc `InterArrivalDelta`**
             *
             * @par 上游 `NewTimestampGroup()`
             * @code
             *   if (current_timestamp_group_.IsFirstPacket())      return false;
             *   if (BelongsToBurst(arrival_time, send_time))       return false;
             *   return send_time - first_send_time > send_time_group_length_;  // 5ms
             * @endcode
             *
             * @par 此前本移植的写法（rust 版 / RFC 5.2 两条）
             * @code
             *   a) departure - first_departure < 5ms           → 同组
             *   b) arrival - max_arrival < 5ms && d(i) < 0     → 同组
             * @endcode
             * 条件 a) 等价于上游最后那条 `send_time - first_send_time <= 5ms`，
             * 条件 b) 等价于上游 `BelongsToBurst` 的 ①+②，**但缺 ③ 的 100ms 上限**。
             *
             * @par 缺 ③ 的后果（实测形态）
             * @code
             *   100KB I 帧，若逐包间隔都 <5ms（pacer 批处理时正是如此）
             *   ⇒ 83 个包并成 1 组
             *   ⇒ 组 departure 取首包、arrival 取末包（跨度 213ms）
             *   ⇒ 与上一组求差得 d(i) ≈ -213ms（假 Underusing）
             *   ⇒ Trendline 认为链路空转 ⇒ 码率继续上调
             * @endcode
             * ⇒ 现在改为：**先调 `group_belongs_to_burst()`（含 ③），
             *   再退回「距首包发送 ≤5ms」判定**，与上游顺序一致。*/
            if (0 != group_belongs_to_burst(&pst_d->st_group, pst_pkt))
            {
                group_add(&pst_d->st_group, pst_pkt);
                continue;
            }

            /* 上游 `send_time - first_send_time > send_time_group_length`
             * 才结束组；否则仍属同一组（同一帧的后续分片）。*/
            if (group_inter_departure_pkt(&pst_d->st_group, pst_pkt)
                <= WRTC_GCC_BURST_TIME_NS)
            {
                group_add(&pst_d->st_group, pst_pkt);
                continue;
            }

            /* ---- 组结束：mem::take ---- */
            {
                wrtc_gcc_group_t st_done = pst_d->st_group;

                group_default(&pst_d->st_group);

                if (0 != pst_d->b_has_prev_group)
                {
                    wrtc_gcc_group_t st_prev = pst_d->st_prev_group;

                    pst_d->st_prev_group     = st_done;
                    pst_d->b_has_prev_group  = 1;

                    /* 5.3 到达时间滤波器 */
                    detector_estimator_update(pst_d, &st_prev, &st_done);
                    /* 5.4 过载检测器 */
                    detector_overuse_filter(pst_d, u64_now_ns);
                }
                else
                {
                    pst_d->st_prev_group    = st_done;
                    pst_d->b_has_prev_group = 1;
                }
            }
        }
        /* else: 反馈来晚了，忽略（上游打 debug 日志）*/
    }

    detector_compute_loss_average(pst_d,
                                  f64_lost_packets / (double)u32_n_packets,
                                  u64_now_ns);
}

/* ================================================================
 * §6  ExponentialMovingAverage —— imp.rs 第 683~711 行
 * ================================================================ */

static void ema_reset(wrtc_gcc_ema_t *pst_e)
{
    pst_e->b_has_average  = 0;
    pst_e->f64_average    = 0.0;
    pst_e->f64_variance   = 0.0;
    pst_e->f64_standard_dev = 0.0;
}

static void ema_update(wrtc_gcc_ema_t *pst_e, double f64_value)
{
    const double f64_f = WRTC_GCC_MOVING_AVERAGE_SMOOTHING_FACTOR;

    if (0 != pst_e->b_has_average)
    {
        double f64_avg_diff = f64_value - pst_e->f64_average;

        pst_e->f64_variance =
            (1.0 - f64_f)
            * (pst_e->f64_variance + f64_f * f64_avg_diff * f64_avg_diff);
        pst_e->f64_standard_dev = sqrt(pst_e->f64_variance);
        pst_e->f64_average      = pst_e->f64_average + (f64_f * f64_avg_diff);
    }
    else
    {
        pst_e->f64_average   = f64_value;
        pst_e->b_has_average = 1;
    }
}

/**
 * `estimate_is_close()` —— 值是否落在 `avg ± 3σ`
 *
 * ★ 返回 true 表示"实测吞吐稳定在均值附近"⇒ 走**加法**增；
 *   返回 false 表示"吞吐在明显变化"⇒ 走**乘法**增（×1.08）。
 *   这是 AIMD 里区分「稳定期慢涨」与「变化期快涨」的开关。
 */
static int32_t ema_estimate_is_close(const wrtc_gcc_ema_t *pst_e,
                                     uint32_t u32_value)
{
    double f64_lo;
    double f64_hi;

    if (0 == pst_e->b_has_average)
    {
        return 0;
    }

    f64_lo = pst_e->f64_average
             - WRTC_GCC_STANDARD_DEVIATION_CLOSE_NUM * pst_e->f64_standard_dev;
    f64_hi = pst_e->f64_average
             + WRTC_GCC_STANDARD_DEVIATION_CLOSE_NUM * pst_e->f64_standard_dev;

    /* Rust 的 `lo..hi` 是**左闭右开** */
    return (((double)u32_value >= f64_lo) && ((double)u32_value < f64_hi)) ? 1 : 0;
}

/* ================================================================
 * §7  State 控制律 —— imp.rs 第 783~1075 行
 * ================================================================ */

/** `State::default()` —— imp.rs 第 757~780 行 */
void wrtc_gcc_init(wrtc_gcc_t *pst_g, wrtc_gcc_bitrate_t u32_bps,
                   uint64_t u64_now_ns)
{
    if (NULL == pst_g)
    {
        return;
    }

    memset(pst_g, 0, sizeof(*pst_g));

    if (0u == u32_bps)
    {
        u32_bps = WRTC_GCC_EST_BITRATE_DEFAULT;
    }

    pst_g->u32_target_bitrate_on_delay = u32_bps;
    pst_g->u32_target_bitrate_on_loss  = u32_bps;
    pst_g->u32_estimated_bitrate       = u32_bps;

    pst_g->b_has_last_increase_on_delay = 0;   /* Option::None */
    pst_g->u64_last_increase_on_delay_ns = 0u;
    pst_g->u64_last_decrease_on_delay_ns = u64_now_ns;

    pst_g->u64_last_increase_on_loss_ns = u64_now_ns;
    pst_g->u64_last_decrease_on_loss_ns = u64_now_ns;

    ema_reset(&pst_g->st_ema);

    pst_g->e_last_control_op = (int32_t)WRTC_GCC_OP_INCREASE;  /* "Initial increase" */

    pst_g->u32_min_bitrate = WRTC_GCC_MIN_BITRATE_DEFAULT;
    pst_g->u32_max_bitrate = WRTC_GCC_MAX_BITRATE_DEFAULT;

    pst_g->e_estimator = (int32_t)WRTC_GCC_EST_KALMAN;
    detector_init(&pst_g->st_detector, pst_g->e_estimator, u64_now_ns);
}

void wrtc_gcc_set_limits(wrtc_gcc_t *pst_g, wrtc_gcc_bitrate_t u32_min,
                         wrtc_gcc_bitrate_t u32_max)
{
    if (NULL == pst_g)
    {
        return;
    }
    pst_g->u32_min_bitrate = u32_min;
    pst_g->u32_max_bitrate = u32_max;
}

/**
 * `wrtc_gcc_set_estimator()` —— 对应 `set_property("estimator")`
 *
 * ⚠️ 上游只替换 `estimator_impl` 的 Box，**不清空**其他状态。
 *    照抄：这里也只改枚举，不动 kalman/lr 的已有数值。
 */
void wrtc_gcc_set_estimator(wrtc_gcc_t *pst_g, int32_t e_kind)
{
    if (NULL == pst_g)
    {
        return;
    }
    pst_g->e_estimator             = e_kind;
    pst_g->st_detector.e_estimator = e_kind;
}

/**
 * `set_bitrate()` —— imp.rs 第 943~996 行
 *
 * @par 为什么两个控制器各自持有 target，最后取 min
 * 延迟控制器和丢包控制器是**独立**的闭环，互不覆盖：
 *   · 网络排队 → 延迟控制器降 `target_on_delay`
 *   · 真丢包   → 丢包控制器降 `target_on_loss`
 * 取 min ⇒ 谁更严格听谁的。若共用一个变量，两路会互相"拉回去"。
 *
 * @par `prev_bitrate` 在 clamp **之前**取
 * 上游用 `min(target_delay, target_loss)` 的**原始值**作比较基准。
 * 若两个 target 都超出 [min,max]，clamp 后可能不变 ⇒ 返回 false（不通知）。
 * 这是刻意的：避免在饱和区反复触发编解码器重配。
 *
 * @return 1 = `estimated_bitrate` 发生变化
 */
static int32_t state_set_bitrate(wrtc_gcc_t *pst_g,
                                 wrtc_gcc_bitrate_t u32_bitrate,
                                 int32_t e_ctrl)
{
    wrtc_gcc_bitrate_t u32_prev;
    wrtc_gcc_bitrate_t u32_min;
    wrtc_gcc_bitrate_t u32_max;
    wrtc_gcc_bitrate_t u32_target;

    u32_prev = (pst_g->u32_target_bitrate_on_delay
                < pst_g->u32_target_bitrate_on_loss)
                   ? pst_g->u32_target_bitrate_on_delay
                   : pst_g->u32_target_bitrate_on_loss;

    /* ★ 照抄上游保护：min > max 时两者都用 max，避免 clamp 的未定义区间 */
    if (pst_g->u32_min_bitrate <= pst_g->u32_max_bitrate)
    {
        u32_min = pst_g->u32_min_bitrate;
        u32_max = pst_g->u32_max_bitrate;
    }
    else
    {
        u32_min = pst_g->u32_max_bitrate;
        u32_max = pst_g->u32_max_bitrate;
    }

    if ((int32_t)WRTC_GCC_CTRL_LOSS == e_ctrl)
    {
        pst_g->u32_target_bitrate_on_loss = u32_clamp(u32_bitrate, u32_min,
                                                      u32_max);
    }
    else
    {
        pst_g->u32_target_bitrate_on_delay = u32_clamp(u32_bitrate, u32_min,
                                                       u32_max);
    }

    u32_target = (pst_g->u32_target_bitrate_on_delay
                  < pst_g->u32_target_bitrate_on_loss)
                     ? pst_g->u32_target_bitrate_on_delay
                     : pst_g->u32_target_bitrate_on_loss;
    u32_target = u32_clamp(u32_target, u32_min, u32_max);

    if (u32_target == u32_prev)
    {
        return 0;
    }

    pst_g->u32_estimated_bitrate = u32_target;
    return 1;
}

/**
 * `compute_increased_rate()` —— imp.rs 第 835~941 行
 *
 * @par 两条增长路径（AIMD 的 AI 部分，但分两档）
 *
 * **路径 A：加法增（实测吞吐稳定，`ema.estimate_is_close()` 为真）**
 * @code
 *   bits_per_frame   = target / 30              ← 硬编码 30fps！
 *   packets_per_frame= ceil(bits_per_frame / (1200*8))
 *   avg_packet_bits  = bits_per_frame / packets_per_frame
 *   response_time_ms = 100 + rtt
 *   alpha            = 0.5 * min(Δt / response_time, 1.0)
 *   increase         = max(1000, min(alpha*avg_packet_bits,
 *                                    max(1.5*effective - target, 160)))
 *   → target + increase
 * @endcode
 * 意图：每轮最多涨约半个包的时间量，且**绝不超过实测吞吐的 1.5 倍**。
 * 那个 `max(...,160)` 是"至少涨 160 bit"，防止在低码率下完全不涨。
 *
 * **路径 B：乘法增（吞吐在变化，EMA 不可信）**
 * @code
 *   eta  = 1.08 ^ min(Δt/1000, 1.0)      ← 每秒最多 ×1.08
 *   rate = eta * target
 *   清空 EMA                              ← ★ 关键，让下轮重新建立基线
 *   若 rate > 1.5*effective 且 1.5*effective > target → 用 1.5*effective
 *   若 rate < target → 不涨（return None）
 *   否则 → rate
 * @endcode
 *
 * @par ⚠️ 为什么 `Δt < 100ms` 时直接 return None
 * `DELAY_UPDATE_INTERVAL` 限制增速率 —— 反馈可能 10ms 一个，
 * 不限制的话每个反馈都涨一次，10 倍超额。
 *
 * @return 1 = 有新的目标码率（*pu32_out 已填）；0 = 不涨
 */
static int32_t state_compute_increased_rate(wrtc_gcc_t *pst_g,
                                            uint64_t u64_now_ns,
                                            wrtc_gcc_bitrate_t *pu32_out)
{
    double   f64_target;
    uint32_t u32_effective;
    double   f64_time_since_ms;

    f64_target    = (double)pst_g->u32_target_bitrate_on_delay;
    u32_effective = detector_effective_bitrate(&pst_g->st_detector);

    if (0 == pst_g->b_has_last_increase_on_delay)
    {
        f64_time_since_ms = 0.0;
    }
    else
    {
        int64_t s64_dt = (int64_t)(u64_now_ns
                                   - pst_g->u64_last_increase_on_delay_ns);

        if (s64_dt < WRTC_GCC_DELAY_UPDATE_INTERVAL_NS)
        {
            return 0;       /* ★ 限速：两次增速之间至少 100ms */
        }
        f64_time_since_ms = (double)ns_to_ms(s64_dt);
    }

    pst_g->u64_last_increase_on_delay_ns = u64_now_ns;
    pst_g->b_has_last_increase_on_delay  = 1;

    if (0 != ema_estimate_is_close(&pst_g->st_ema, u32_effective))
    {
        /* ---------------- 路径 A：加法增 ---------------- */
        double f64_bits_per_frame;
        double f64_packets_per_frame;
        double f64_avg_packet_size_bits;
        double f64_rtt_ms;
        double f64_response_time_ms;
        double f64_alpha;
        double f64_threshold_on_effective;
        double f64_inner;
        double f64_increase;

        f64_bits_per_frame    = f64_target / 30.0;
        f64_packets_per_frame = ceil(f64_bits_per_frame / (1200.0 * 8.0));
        f64_avg_packet_size_bits = f64_bits_per_frame / f64_packets_per_frame;

        f64_rtt_ms = (double)ns_to_ms(
            detector_rtt_ns(&pst_g->st_detector));
        f64_response_time_ms = 100.0 + f64_rtt_ms;

        f64_alpha = 0.5 * (((f64_time_since_ms / f64_response_time_ms) < 1.0)
                               ? (f64_time_since_ms / f64_response_time_ms)
                               : 1.0);

        f64_threshold_on_effective = 1.5 * (double)u32_effective;

        f64_inner = f64_threshold_on_effective - f64_target;
        if (f64_inner < 160.0)
        {
            f64_inner = 160.0;
        }

        {
            double f64_a = f64_alpha * f64_avg_packet_size_bits;

            f64_increase = (f64_a < f64_inner) ? f64_a : f64_inner;
        }
        if (f64_increase < 1000.0)
        {
            f64_increase = 1000.0;
        }

        pst_g->e_last_control_op = (int32_t)WRTC_GCC_OP_INCREASE;
        *pu32_out = f64_to_u32(f64_target + f64_increase);
        return 1;
    }

    /* ---------------- 路径 B：乘法增 ---------------- */
    {
        double f64_tmp;
        double f64_eta;
        double f64_rate;
        double f64_received_max;

        f64_tmp = f64_time_since_ms / 1000.0;
        if (f64_tmp > 1.0)
        {
            f64_tmp = 1.0;
        }
        f64_eta  = pow(1.08, f64_tmp);
        f64_rate = f64_eta * f64_target;

        ema_reset(&pst_g->st_ema);      /* ★ 重建基线 */

        /* 上游 assert!(rate >= target) —— eta >= 1 恒成立，无需运行时检查 */

        f64_received_max = 1.5 * (double)u32_effective;

        if ((f64_rate > f64_received_max) &&
            (f64_received_max > f64_target))
        {
            pst_g->e_last_control_op = (int32_t)WRTC_GCC_OP_INCREASE;
            *pu32_out = f64_to_u32(f64_received_max);
            return 1;
        }

        if (f64_rate < f64_target)
        {
            return 0;
        }

        pst_g->e_last_control_op = (int32_t)WRTC_GCC_OP_INCREASE;
        *pu32_out = f64_to_u32(f64_rate);
        return 1;
    }
}

/**
 * `loss_control()` —— imp.rs 第 998~1030 行
 *
 * @par 三条区间
 * @code
 *   loss > 10%  →  ×(1 - 0.5*loss)     （10%→×0.95，50%→×0.75）
 *   loss <  2%  →  ×1.05
 *   其间        →  不动
 * @endcode
 * 都由 `LOSS_UPDATE_INTERVAL(200ms)` 限速。
 *
 * @par ⚠️ 两个时间戳是**分开**的
 * `last_increase_on_loss` 与 `last_decrease_on_loss` 各自独立，
 * 否则"刚降完不许升"会变成"降完必须等 200ms 才能再降"——
 * 在持续丢包时响应变慢一倍。
 */
static int32_t state_loss_control(wrtc_gcc_t *pst_g, uint64_t u64_now_ns)
{
    double f64_loss;
    double f64_factor;
    uint32_t u32_new;

    f64_loss = pst_g->st_detector.f64_loss_average;

    if ((f64_loss > WRTC_GCC_LOSS_DECREASE_THRESHOLD) &&
        ((int64_t)(u64_now_ns - pst_g->u64_last_decrease_on_loss_ns)
         > WRTC_GCC_LOSS_UPDATE_INTERVAL_NS))
    {
        f64_factor = 1.0 - (0.5 * f64_loss);

        pst_g->e_last_control_op = (int32_t)WRTC_GCC_OP_DECREASE;
        pst_g->u64_last_decrease_on_loss_ns = u64_now_ns;

        u32_new = f64_to_u32((double)pst_g->u32_target_bitrate_on_loss
                             * f64_factor);
        return state_set_bitrate(pst_g, u32_new, (int32_t)WRTC_GCC_CTRL_LOSS);
    }

    if ((f64_loss < WRTC_GCC_LOSS_INCREASE_THRESHOLD) &&
        ((int64_t)(u64_now_ns - pst_g->u64_last_increase_on_loss_ns)
         > WRTC_GCC_LOSS_UPDATE_INTERVAL_NS))
    {
        pst_g->e_last_control_op = (int32_t)WRTC_GCC_OP_INCREASE;
        pst_g->u64_last_increase_on_loss_ns = u64_now_ns;

        u32_new = f64_to_u32((double)pst_g->u32_target_bitrate_on_loss
                             * WRTC_GCC_LOSS_INCREASE_FACTOR);
        return state_set_bitrate(pst_g, u32_new, (int32_t)WRTC_GCC_CTRL_LOSS);
    }

    return 0;
}

/**
 * `delay_control()` —— imp.rs 第 1032~1077 行
 *
 * @par 三态行为
 * @code
 *   Normal: 仅当上次是 Increase/Hold → compute_increased_rate() 后升
 *           （上次是 Decrease 就保持不动 —— 刚降完先观察一轮）
 *   Over  : 每 100ms 降一次，target = min(est×0.95, 0.85×effective)
 *           同时 ema.update(effective)  ← 把降码率那一刻的实测值记为基线
 *   Under : 仅当上次是 Increase → 升（"网络比我们以为的更空"）
 * @endcode
 *
 * @par ★ Over 分支为什么是 `min(est*0.95, BETA*effective)`
 *   · `est*0.95` 是"温和降 5%"
 *   · `0.85*effective` 是"降到实测吞吐的 85%"（硬上限）
 * 取 min ⇒ **谁更低听谁的**。第二条存在的意义：
 *   如果编码器实际只发出了 1Mbps，而我们的 est 是 4Mbps，
 *   那么 `est*0.95 = 3.8Mbps` 根本没用 —— 真正能把队列排空的
 *   目标是贴近实测值。这是 GCC 收敛性的关键。
 *
 * @par 末尾 `last_control_op = Hold`
 * 三个分支都没有 return 时说明"这轮什么都没做"，
 * 记成 Hold 让 Normal 分支下一轮仍然允许升速。
 */
static int32_t state_delay_control(wrtc_gcc_t *pst_g, uint64_t u64_now_ns)
{
    switch ((wrtc_gcc_usage_e)pst_g->st_detector.e_usage)
    {
        case WRTC_GCC_USAGE_NORMAL:
            if (((int32_t)WRTC_GCC_OP_INCREASE == pst_g->e_last_control_op) ||
                ((int32_t)WRTC_GCC_OP_HOLD == pst_g->e_last_control_op))
            {
                wrtc_gcc_bitrate_t u32_new = 0u;

                if (0 != state_compute_increased_rate(pst_g, u64_now_ns,
                                                      &u32_new))
                {
                    return state_set_bitrate(pst_g, u32_new,
                                             (int32_t)WRTC_GCC_CTRL_DELAY);
                }
            }
            break;

        case WRTC_GCC_USAGE_OVER:
            if ((int64_t)(u64_now_ns - pst_g->u64_last_decrease_on_delay_ns)
                > WRTC_GCC_DELAY_UPDATE_INTERVAL_NS)
            {
                uint32_t u32_effective =
                    detector_effective_bitrate(&pst_g->st_detector);
                double   f64_a = (double)pst_g->u32_estimated_bitrate * 0.95;
                double   f64_b = WRTC_GCC_BETA * (double)u32_effective;
                double   f64_target = (f64_a < f64_b) ? f64_a : f64_b;

                pst_g->e_last_control_op = (int32_t)WRTC_GCC_OP_DECREASE;

                ema_update(&pst_g->st_ema, (double)u32_effective);

                pst_g->u64_last_decrease_on_delay_ns = u64_now_ns;

                return state_set_bitrate(pst_g, f64_to_u32(f64_target),
                                         (int32_t)WRTC_GCC_CTRL_DELAY);
            }
            break;

        case WRTC_GCC_USAGE_UNDER:
            if ((int32_t)WRTC_GCC_OP_INCREASE == pst_g->e_last_control_op)
            {
                wrtc_gcc_bitrate_t u32_new = 0u;

                if (0 != state_compute_increased_rate(pst_g, u64_now_ns,
                                                      &u32_new))
                {
                    return state_set_bitrate(pst_g, u32_new,
                                             (int32_t)WRTC_GCC_CTRL_DELAY);
                }
            }
            break;

        default:
            break;
    }

    pst_g->e_last_control_op = (int32_t)WRTC_GCC_OP_HOLD;
    return 0;
}

/* ================================================================
 * §8  顶层 API
 * ================================================================ */

/**
 * @brief   喂一批 TWCC 反馈包
 *
 * 对应上游 srcpad `event_function` 里处理 `RTPTWCCPackets` 的那段
 * （imp.rs 第 1213~1245 行）：`detector.update()` → `delay_control()`
 * → `loss_control()`，任一返回 true 就 `notify("estimated-bitrate")`。
 *
 * @par 顺序不可交换
 * `delay_control()` 会改 `last_control_op`，而 `loss_control()` 又依赖
 * 之前的状态；上游就是先 delay 后 loss，照抄。
 */
int32_t wrtc_gcc_on_packets(wrtc_gcc_t *pst_g, wrtc_gcc_packet_t *apkt,
                            uint32_t u32_n, uint64_t u64_now_ns)
{
    int32_t b_delay_changed;
    int32_t b_loss_changed;

    if ((NULL == pst_g) || (NULL == apkt) || (0u == u32_n))
    {
        /* ★ 上游对空数组会算 0/0 = NaN 并污染 loss_average，
         *   但它在 event_function 里已先判 `!packets.is_empty()`。
         *   这里等价地在入口挡住。*/
        return 0;
    }

    pst_g->u64_feedbacks++;
    pst_g->u64_packets += (uint64_t)u32_n;

    detector_update(&pst_g->st_detector, apkt, u32_n, u64_now_ns);

    /* ★ 记录最近一次的放大估计与状态计数（**仅诊断**）：
     *   这两个值是判断"为什么不降"的唯一证据 ——
     *   看得到 amplified 与 threshold 的差距，才知道是
     *   (a) 估计太小 还是 (b) 阈值被抬太高。*/
    pst_g->s64_last_amplified_ns =
        pst_g->st_detector.u64_last_overuse_estimate_ns;
    if ((int32_t)WRTC_GCC_USAGE_OVER == pst_g->st_detector.e_usage)
    {
        pst_g->u64_over_cnt++;
    }
    else if ((int32_t)WRTC_GCC_USAGE_UNDER == pst_g->st_detector.e_usage)
    {
        pst_g->u64_under_cnt++;
    }

    b_delay_changed = state_delay_control(pst_g, u64_now_ns);
    b_loss_changed  = state_loss_control(pst_g, u64_now_ns);

    if ((0 != b_delay_changed) || (0 != b_loss_changed))
    {
        pst_g->u64_bitrate_changes++;
        return 1;
    }
    return 0;
}

wrtc_gcc_bitrate_t wrtc_gcc_get_bitrate(const wrtc_gcc_t *pst_g)
{
    if (NULL == pst_g)
    {
        return 0u;
    }
    return pst_g->u32_estimated_bitrate;
}

wrtc_gcc_usage_e wrtc_gcc_get_usage(const wrtc_gcc_t *pst_g)
{
    if (NULL == pst_g)
    {
        return WRTC_GCC_USAGE_NORMAL;
    }
    return (wrtc_gcc_usage_e)pst_g->st_detector.e_usage;
}

wrtc_gcc_bitrate_t wrtc_gcc_get_effective_bitrate(const wrtc_gcc_t *pst_g)
{
    if (NULL == pst_g)
    {
        return 0u;
    }
    return detector_effective_bitrate(&pst_g->st_detector);
}

double wrtc_gcc_get_threshold_ms(const wrtc_gcc_t *pst_g)
{
    if (NULL == pst_g)
    {
        return 0.0;
    }
    return (double)pst_g->st_detector.u64_threshold_ns / 1000000.0;
}

double wrtc_gcc_get_estimate_us(const wrtc_gcc_t *pst_g)
{
    if (NULL == pst_g)
    {
        return 0.0;
    }
    return (double)detector_estimate_ns(&pst_g->st_detector) / 1000.0;
}

double wrtc_gcc_get_amplified_us(const wrtc_gcc_t *pst_g)
{
    if (NULL == pst_g)
    {
        return 0.0;
    }
    return (double)pst_g->s64_last_amplified_ns / 1000.0;
}

int64_t wrtc_gcc_get_num_deltas(const wrtc_gcc_t *pst_g)
{
    if (NULL == pst_g)
    {
        return 0;
    }
    return pst_g->st_detector.s64_num_deltas;
}

double wrtc_gcc_get_loss_ratio(const wrtc_gcc_t *pst_g)
{
    if (NULL == pst_g)
    {
        return 0.0;
    }
    return pst_g->st_detector.f64_loss_average;
}
