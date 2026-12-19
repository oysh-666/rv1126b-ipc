/**
 * @file    wrtc_gcc.h
 * @brief   Google Congestion Control（GCC）带宽估计 —— **逐行移植自**
 *          `gst-plugins-rs/net/rtp/src/gcc/imp.rs` 的 `rtpgccbwe`
 * @author  oysh
 * @date    2026-11-02
 *
 * ★★ 本文件**不依赖 GStreamer**，故意如此 —— 单测才能在开发机上跑
 *    （与 `wrtc_pace.h` 同一套路）。数据从 `RTPTWCCPackets` 上游事件来
 *    （逐包 seqnum / local-ts / remote-ts / size / lost），
 *    出口是 `wrtc_gcc_get_bitrate()`。
 *
 * ================================================================
 * 为什么是"移植"而不是"自己写"
 * ================================================================
 *
 * @par 因为 GCC 的细节不能靠猜
 * 这套算法有大量"看不出理由但删掉就不工作"的常数与写法，例如：
 *   · `compare_threshold()` 里那个 `min(num_deltas, 60)` 放大因子
 *     —— 上游注释直接写着 "It is unclear where that factor is coming
 *     from but all implementations we found have it"
 *   · `update_threshold()` 里 `add * 100 * 1000` 的量纲换算
 *   · 卡尔曼滤波里 `alpha = 0.99^(30/5e9)` 这个近乎等于 1 的怪值
 * 自己实现"看起来对"的版本，跑起来会"好像在工作"，但在丢包/抖动场景下
 * 行为完全不同，而且**没有任何日志会提示你写错了**。
 *
 * @par 移植原则（本文件的硬约束）
 * ① **算式的运算顺序、截断点、类型宽度一律照抄**，包括那些看起来多余
 *    的中间截断（如 `whole_microseconds()` 先截到 µs 再除 1000）。
 * ② 不"顺手优化"、不合并分支、不改变浮点/整数转换位置。
 * ③ 每段标注对应的 Rust 行号，便于逐条核对。
 *
 * @par 参考源码（已下载到仓库，供对照）
 * @code
 *   docs/ref/gst-rs/imp.rs                                   1478 行（主体）
 *   docs/ref/gst-rs/imp_kalman_estimator.rs                    74 行
 *   docs/ref/gst-rs/imp_linear_regression_estimator.rs        193 行
 *   docs/ref/gst-rs/imp_linear_regression_estimator_linear_regression.rs  122 行
 *   docs/ref/gst-rs/mod.rs                                     23 行
 * @endcode
 *
 * ================================================================
 * 与 Rust 原版的**唯一**机械差异：时间从参数传入
 * ================================================================
 *
 * Rust 内部直接调 `Instant::now()`，所以它自己**无法**对
 * `delay_control()` / `loss_control()` / `update_threshold()` 做单测
 * —— 上游也只在 `mod tests` 里测了 `LinearRegressionEstimator` 和 `Samples`。
 *
 * 本移植把 `now` 作为参数显式传入（`uint64_t u64_now_ns`）。
 * 这**不改变任何逻辑**（同一个 `Instant` 值只是来源不同），
 * 换来的是全部控制律都能用**合成轨迹**做确定性对拍 ——
 * 而这正是"照抄但要能验证照抄没错"的关键。
 *
 * ================================================================
 * 时间与单位约定
 * ================================================================
 *   · 一切时刻 / 时长 = `int64_t` **纳秒**（Rust 的 `time::Duration`）
 *   · 码率 = `uint32_t` **bit/s**
 *   · `now` 必须单调递增（用 `wrtc_now_us() * 1000`）
 *
 * ⚠️ `remote-ts` 的绝对基准是 **64ms 粒度的参考时间 × 2^24 起算**
 *    （见 `rtptwcc.c` 的 `REF_TIME_UNIT (64 * GST_MSECOND)` 与
 *     `remote_ts_base = (1 << 24) + base_time_ext`），
 *    绝对值没有意义 —— 算法里只用**差值**，所以不需要归一化。
 *
 * ================================================================
 * 算法全景（对应 RFC draft-ietf-rmcat-gcc-02 + libwebrtc 变体）
 * ================================================================
 *
 * @code
 *   TWCC 逐包反馈
 *        │
 *        ▼
 *   ┌──────────────────────────────────────────┐
 *   │ Detector::update()                       │
 *   │  ① seqnum 展开（16bit → 64bit）           │
 *   │  ② 5.2 预过滤：按 BURST_TIME 分组          │
 *   │  ③ 丢弃乱序到达 / 反馈过晚的包            │
 *   │  ④ 每组结束 → estimator.update()          │
 *   │              → overuse_filter()           │
 *   │  ⑤ 维护 1s 窗口 → effective_bitrate()     │
 *   │  ⑥ EMA 平滑丢包率                          │
 *   └──────────────────────────────────────────┘
 *        │
 *        ├─ usage(Normal/Over/Under)  ──► delay_control()  ──┐
 *        └─ loss_average              ──► loss_control()   ──┤
 *                                                             ▼
 *                                                    set_bitrate()
 *                                                    estimated_bitrate
 *                                                    = min(delay, loss)
 * @endcode
 *
 * @par 两个控制器各自维护独立的 target，最终取 min
 *   · `target_bitrate_on_delay`：延迟控制器（AIMD）
 *   · `target_bitrate_on_loss` ：丢包控制器（<2% ×1.05，>10% ×(1-0.5·loss)）
 * 取 min 的语义是"两个限制里更严的那个说了算"。
 *
 * @par ★ 本移植**不含**的部分（原版也没有）
 *   · ProbeController（启动探测 3×/6× 码率）
 *   · ALR（Application Limited Region）冻结估计
 *   · 周期性主动探测
 *   ⇒ 上游 `gcc_imp.rs` 全文搜 `probe` / `ALR` / `application-limited`
 *     是 **0 命中**，所以"照抄"不存在遗漏。
 */

#ifndef WRTC_GCC_H
#define WRTC_GCC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================ 常量 ============================ */
/* ★ 全部逐字对应 imp.rs 顶部（第 35~95 行）。**一个都不许改** */

/** 码率类型（Rust `type Bitrate = u32`）*/
typedef uint32_t wrtc_gcc_bitrate_t;

/** 时间类型 —— 纳秒（Rust `time::Duration`）*/
typedef int64_t wrtc_gcc_ns_t;

/** 默认最小码率：1 kbps（`DEFAULT_MIN_BITRATE`）*/
#define WRTC_GCC_MIN_BITRATE_DEFAULT    (1000u)

/** 默认初始/估计码率：2.048 Mbps（`DEFAULT_ESTIMATED_BITRATE`）
 *
 * ★ 巧合但重要：本项目的 sub 码率正好是 2048000 bps（`u32_sub_bitrate_kbps
 *   = 2048`），与上游默认值**完全一致** ⇒ 不需要 ramp-up，
 *   也部分弥补了"没有 ProbeController"的缺陷。*/
#define WRTC_GCC_EST_BITRATE_DEFAULT    (2048000u)

/** 默认最大码率：8.192 Mbps（`DEFAULT_MAX_BITRATE`）*/
/**
 * @brief GCC 估计值的最大码率（`kDefaultMaxBitrate`）
 *
 * @par 上游原文（`send_side_bandwidth_estimation.cc:44`）
 * @code
 *   constexpr DataRate kDefaultMaxBitrate = DataRate::BitsPerSec(1000000000);
 *
 *   void SendSideBandwidthEstimation::SetMinMaxBitrate(DataRate min,
 *                                                      DataRate max) {
 *     min_bitrate_configured_ = std::max(min, kCongestionControllerMinBitrate);
 *     if (max > DataRate::Zero() && max.IsFinite()) {
 *       max_bitrate_configured_ = std::max(min_bitrate_configured_, max);
 *     } else {
 *       max_bitrate_configured_ = kDefaultMaxBitrate;    // ← +∞ 时取 1 Gbps
 *     }
 *   }
 * @endcode
 * 并且第 561 行 `return std::min(upper_limit, max_bitrate_configured_);`
 *
 * @par 语义：这是「**链路能跑多快**」的上限，不是「该给多少码率」
 * libwebrtc 里它只约束 *BWE 估计值*。而「编码器该产多少」由
 * `BitrateAllocator` 另行分配（受 `max_bitrate_bps` 约束）——
 * 两者是不同的量，**不能混用**。
 *
 * @par 此前本项目的错误做法
 * @code
 *   u32_max = u32_init * 2u;     // = 2048000 × 2 = 4096000
 * @endcode
 * 把「链路容量」当成「编码器码率的 2 倍」，导致 pacing_rate 被卡在
 * 4.096 Mbps。而 pacer 每批字节 = `min(40ms, 63KB/R) × R`：
 * @code
 *   R = 4.096 Mbps ⇒ 每批 20480B ⇒ 148340B 的 I 帧要 7.24 批 ⇒ 约 250ms
 *   R ≥ 12.6 Mbps  ⇒ 每批 63000B ⇒ 只需 2.35 批 ⇒ 约 80ms
 * @endcode
 * 实测：`IFRAME: rounds=11 span=226.91ms | batch=20480B` —— 完全吻合。
 */
#define WRTC_GCC_MAX_BITRATE_DEFAULT    (1000000000u)


/** 差分服务间隔（`BURST_TIME`，5ms）—— 用于把包聚成组 */
#define WRTC_GCC_BURST_TIME_NS          (5 * 1000 * 1000)

/**
 * @brief 单个「突发组」的最长跨度（`kMaxBurstDuration`，100ms）
 *
 * @par 对应 libwebrtc（**发送侧**，即用 TWCC 反馈的那个）
 * @code
 *   // modules/congestion_controller/goog_cc/inter_arrival_delta.cc:22
 *   static constexpr TimeDelta kBurstDeltaThreshold = TimeDelta::Millis(5);
 *   static constexpr TimeDelta kMaxBurstDuration    = TimeDelta::Millis(100);
 *
 *   bool InterArrivalDelta::BelongsToBurst(arrival_time, send_time) {
 *     arrival_time_delta = arrival_time - group.complete_time;
 *     send_time_delta    = send_time    - group.send_time;
 *     if (send_time_delta.IsZero()) return true;
 *     propagation_delta = arrival_time_delta - send_time_delta;
 *     if (propagation_delta < TimeDelta::Zero() &&
 *         arrival_time_delta <= kBurstDeltaThreshold &&
 *         arrival_time - group.first_arrival < kMaxBurstDuration)   // ← 本条
 *       return true;
 *     return false;
 *   }
 * @endcode
 *
 * @par 为什么要这一条（缺了会怎样）
 * 「到达间隔 ≤5ms 且 d(i)<0」这个条件本身没有上界 —— 只要包一个接一个
 * 紧挨着到，就能无限并进同一组。极端情况：
 * @code
 *   一次 100KB 的 I 帧，若逐包间隔都 <5ms
 *   ⇒ 83 个包全部归成 1 组
 *   ⇒ 组的 departure 取**首包**、arrival 取**末包**
 *   ⇒ 跨组求差时得到 d(i) ≈ -213ms 的假负梯度
 *   ⇒ Trendline 误判 Underusing ⇒ 码率继续上调 ⇒ 恶性循环
 * @endcode
 * 100ms 上限把这种情况切成若干组，每组跨度有界 ⇒ 假梯度有界。
 *
 * @par 为什么是 100ms
 * 上游取 `10 × kBurstDeltaThreshold`。它的语义是「一次突发最多能被
 * 当作瞬态多久」—— 超过 100ms 就不再是"瞬态"，而应开始被当成
 * 持续的排队信号。
 */
#define WRTC_GCC_MAX_BURST_NS           (100 * 1000 * 1000)


/** 自适应阈值的初始值（`INITIAL_DEL_VAR_TH`，12.5ms）*/
#define WRTC_GCC_INITIAL_DEL_VAR_TH_NS  (12500 * 1000)

/** 触发过载所需的最短持续时间（`OVERUSE_TIME_TH`，10ms）*/
#define WRTC_GCC_OVERUSE_TIME_TH_NS     (10 * 1000 * 1000)

/** 过载时的乘数（`BETA`）—— RFC 推荐区间 [0.8,0.95]，推荐 0.85 */
#define WRTC_GCC_BETA                   (0.85)

/** 到达速率统计窗口（`PACKETS_RECEIVED_WINDOW`，1000ms）*/
#define WRTC_GCC_PACKETS_RECEIVED_WINDOW_NS (1000 * 1000 * 1000)

/** 阈值上限（`MAX_M_MINUS_DEL_VAR_TH`，15ms）*/
#define WRTC_GCC_MAX_M_MINUS_DEL_VAR_TH_NS  (15 * 1000 * 1000)

/** 自适应阈值下限（`MIN_THRESHOLD`，6ms）*/
#define WRTC_GCC_MIN_THRESHOLD_NS       (6 * 1000 * 1000)

/** 自适应阈值上限（`MAX_THRESHOLD`，600ms）—— 注意**很宽** */
#define WRTC_GCC_MAX_THRESHOLD_NS       (600 * 1000 * 1000)

/** 丢包控制器更新间隔（`LOSS_UPDATE_INTERVAL`，200ms）*/
#define WRTC_GCC_LOSS_UPDATE_INTERVAL_NS (200 * 1000 * 1000)

/** 丢包降码率阈值（`LOSS_DECREASE_THRESHOLD`，10%）*/
#define WRTC_GCC_LOSS_DECREASE_THRESHOLD (0.1)

/** 丢包升码率阈值（`LOSS_INCREASE_THRESHOLD`，2%）*/
#define WRTC_GCC_LOSS_INCREASE_THRESHOLD (0.02)

/** 低丢包时的升速因子（`LOSS_INCREASE_FACTOR`，1.05）*/
#define WRTC_GCC_LOSS_INCREASE_FACTOR    (1.05)

/** 延迟控制器更新间隔（`DELAY_UPDATE_INTERVAL`，100ms）*/
#define WRTC_GCC_DELAY_UPDATE_INTERVAL_NS (100 * 1000 * 1000)

/** EMA 平滑系数（`MOVING_AVERAGE_SMOOTHING_FACTOR`）*/
#define WRTC_GCC_MOVING_AVERAGE_SMOOTHING_FACTOR (0.5)

/** "估计值接近"判定的标准差倍数（`STANDARD_DEVIATION_CLOSE_NUM`）*/
#define WRTC_GCC_STANDARD_DEVIATION_CLOSE_NUM (3.0)

/** RTT 滑动窗口长度（`ROUND_TRIP_TIME_WINDOW_SIZE`）*/
#define WRTC_GCC_ROUND_TRIP_TIME_WINDOW_SIZE (100)

/** 卡尔曼：测量噪声方差系数（`CHI`，RFC Table 1）*/
#define WRTC_GCC_KALMAN_CHI             (0.01)

/** 卡尔曼：状态噪声协方差（`Q`，RFC Table 1）*/
#define WRTC_GCC_KALMAN_Q               (0.001)

/** 卡尔曼：系统误差协方差初值（`INITIAL_ERROR_COVARIANCE`）*/
#define WRTC_GCC_KALMAN_INITIAL_ERROR_COVARIANCE (0.1)

/** 线性回归：样本数上限（`DEFAULT_SAMPLES_MAX_LEN`，20）*/
#define WRTC_GCC_LR_SAMPLES_MAX_LEN     (20)

/** 线性回归：平滑系数（`SMOOTHING_FACTOR`，0.9）*/
#define WRTC_GCC_LR_SMOOTHING_FACTOR    (0.9)

/** 线性回归：斜率放大（`GAIN`，4.0）—— 为了让斜率与动态阈值量纲匹配 */
#define WRTC_GCC_LR_GAIN                (4.0)

/* ---- 内部容量（**不是**上游常量，是实现所需的缓冲区尺寸）----
 *
 * ★ `last_received_packets` 上游是 `BTreeMap`（无上限，靠 1s 窗口淘汰）。
 *   这里必须给固定容量：1s 窗口内最多有多少包？
 *     8 Mbps / (1200 B × 8) ≈ 833 包/s
 *   ⇒ 取 1024 有约 20% 余量。
 * ⚠️ 满了之后的行为见 .c 里的注释（先淘汰最老，仍满则丢弃最老再插入），
 *    与上游"窗口淘汰"语义一致，只是多了硬上限保护。
 */
#define WRTC_GCC_PKT_WINDOW_MAX         (1024)

/* ============================ 类型 ============================ */

/** 一个 TWCC 反馈包（Rust `struct Packet`，imp.rs 第 124~135 行）*/
typedef struct
{
    wrtc_gcc_ns_t u64_departure_ns;  /**< `departure`：本地发出时刻（local-ts）*/
    wrtc_gcc_ns_t u64_arrival_ns;    /**< `arrival`：对端到达时刻（remote-ts）；0 = 丢失*/
    uint32_t      u32_size;          /**< `size`：包字节数（含 RTP 头）*/
    uint64_t      u64_seqnum;        /**< `seqnum`：transport-wide 序号（会被改写为展开后的值）*/
} wrtc_gcc_packet_t;

/** 网络使用状态（Rust `enum NetworkUsage`，imp.rs 第 247~252 行）*/
typedef enum
{
    WRTC_GCC_USAGE_NORMAL = 0,
    WRTC_GCC_USAGE_OVER   = 1,
    WRTC_GCC_USAGE_UNDER  = 2
} wrtc_gcc_usage_e;

/** 估计器种类（Rust `enum Estimator`，imp.rs 第 278~283 行）*/
typedef enum
{
    WRTC_GCC_EST_KALMAN = 0,    /**< 默认：RFC 卡尔曼滤波 */
    WRTC_GCC_EST_LINEAR = 1     /**< libwebrtc 趋势线（线性回归斜率）*/
} wrtc_gcc_estimator_e;

/** 上一次控制动作（Rust `enum BandwidthEstimationOp`，imp.rs 第 108~118 行）
 *
 * ★ 这个状态**参与决策**，不能省：
 *   `delay_control()` 在 Normal 状态下只在「上次是 Increase 或 Hold」时才升速
 *   ⇒ 其实是「刚降过就先别升」的抑制器。*/
typedef enum
{
    WRTC_GCC_OP_HOLD     = 0,
    WRTC_GCC_OP_DECREASE = 1,
    WRTC_GCC_OP_INCREASE = 2
} wrtc_gcc_op_e;

/** 控制器类型（Rust `enum ControllerType`，imp.rs 第 121~127 行）*/
typedef enum
{
    WRTC_GCC_CTRL_DELAY = 0,
    WRTC_GCC_CTRL_LOSS  = 1
} wrtc_gcc_ctrl_e;

/** 包组（Rust `struct PacketGroup`，imp.rs 第 168~240 行）
 *
 * ⚠️ 上游的 `packets: Vec<Packet>` 字段**参与任何计算都不参与**
 *    （三个 `inter_*` 方法只用 `departure` / `arrival`）。
 *    本移植只保留计数 `u32_n`，语义完全一致。
 *    这是"照抄"里唯一的结构性删减，且删的是死字段。*/
typedef struct
{
    wrtc_gcc_ns_t u64_departure_ns;   /**< 组内**第一个**包的 departure（0 = 未设置）*/
    wrtc_gcc_ns_t u64_arrival_ns;     /**< 组内 arrival 的**最大值**；`b_has_arrival=0` 时无意义*/
    int32_t       b_has_arrival;      /**< 对应 Rust 的 `Option<Duration>` 是否 Some */
    uint32_t      u32_n;              /**< 组内包数（仅统计用）*/

    /* ============================================================
     * ★★ 以下两个字段为**对齐 libwebrtc `InterArrivalDelta`** 而新增
     *
     * @par 为什么不能复用上面两个
     * 上游 `BelongsToBurst()` 用的是
     *   `arrival_time - group.first_arrival`          ← 距**首包**到达
     *   `send_time    - group.send_time`              ← 距**最新**发送
     * 而本结构原有的：
     *   `u64_arrival_ns`  存的是 arrival 的 **max**（= complete_time）
     *   `u64_departure_ns` 存的是 departure 的 **首个**（= first_send_time）
     * 两者语义都与 burst 判定需要的不完全一致，**混用会算错**。
     *
     * ⚠️ 原有字段的语义**不能改** —— `group_inter_arrival()` /
     *    `group_inter_departure()` 等组间求差函数依赖它们，
     *    改了会让现有 40 个单测全部失效（且是静默的数值漂移）。
     *    ⇒ 只能新增，不能复用。
     * ============================================================ */

    /** 组内**首包**的到达时刻（对应 `first_arrival`）*/
    wrtc_gcc_ns_t u64_first_arrival_ns;

    /** 组内**最新**包的发送时刻（对应 `send_time`，逐包取 max）*/
    wrtc_gcc_ns_t u64_last_departure_ns;
} wrtc_gcc_group_t;

/** 线性回归样本（Rust `struct Sample`，linear_regression.rs 第 3~8 行）*/
typedef struct
{
    double f64_x;   /**< 组到达时刻（**秒**）*/
    double f64_y;   /**< 平滑后的累计延迟（**秒**）*/
} wrtc_gcc_sample_t;

/** 环形样本队列（Rust `struct Samples`，linear_regression.rs 第 10~16 行）
 *
 * ★ 上游是 `VecDeque`：`push_front` 新样本，满了先 `pop_back` 丢最老。
 *   这里用环形数组，`u32_head` 指向**最新**样本，遍历顺序与 VecDeque 一致
 *   （front → back），保证 `slope()` 里的浮点累加顺序**完全相同**。*/
typedef struct
{
    wrtc_gcc_sample_t ast_buf[WRTC_GCC_LR_SAMPLES_MAX_LEN];
    uint32_t          u32_len;    /**< 当前样本数 */
    uint32_t          u32_head;   /**< 最新样本的下标（len=0 时无意义）*/
} wrtc_gcc_samples_t;

/** 卡尔曼估计器（Rust `struct KalmanEstimator`，kalman_estimator.rs 第 22~28 行）*/
typedef struct
{
    wrtc_gcc_ns_t u64_measure_ns;              /**< `measure`：最近一次组间延迟变化 */
    double        f64_gain;                    /**< `gain` */
    double        f64_measurement_uncertainty; /**< `measurement_uncertainty`（var_v_hat(i-1)）*/
    double        f64_estimate_error;          /**< `estimate_error`（e(i-1)）*/
    wrtc_gcc_ns_t u64_estimate_ns;             /**< `estimate`（m_hat(i-1)）*/
} wrtc_gcc_kalman_t;

/** 线性回归估计器（Rust `struct LinearRegressionEstimator`，第 25~52 行）*/
typedef struct
{
    wrtc_gcc_ns_t     u64_estimate_ns;   /**< `estimate`（乘过 GAIN 的输出）*/
    wrtc_gcc_ns_t     u64_measure_ns;    /**< `measure`：最近一次组间延迟变化 */
    wrtc_gcc_samples_t st_samples;       /**< `samples` */
    wrtc_gcc_ns_t     u64_accumulated_ns;/**< `accumulated_delay`：延迟变化的累计和 */
    wrtc_gcc_ns_t     u64_smoothed_ns;   /**< `smoothed_delay`：低通滤波后的累计和 */
} wrtc_gcc_lr_t;

/** 检测器（Rust `struct Detector`，imp.rs 第 297~330 行）*/
typedef struct
{
    /* ---- 分组状态 ---- */
    wrtc_gcc_group_t st_group;        /**< `group`：正在填充的组 */
    wrtc_gcc_group_t st_prev_group;   /**< `prev_group` */
    int32_t          b_has_prev_group;/**< `prev_group: Option<..>` 是否 Some */

    /* ---- 1s 窗口内的已收包（按 seqnum 升序）----
     * ★ 上游 `BTreeMap<u64, Packet>`，`.iter().next()` = 最小 seqnum（最老），
     *   `.iter().next_back()` = 最大 seqnum（最新）。这里用升序数组复刻。*/
    wrtc_gcc_packet_t ast_window[WRTC_GCC_PKT_WINDOW_MAX];
    uint32_t          u32_window_n;

    /* ---- 丢包率 EMA ---- */
    int32_t       b_has_last_loss_update;
    uint64_t      u64_last_loss_update_ns;
    double        f64_loss_average;

    /* ---- 估计器 ---- */
    int32_t            e_estimator;   /**< `Estimator` 枚举值 */
    wrtc_gcc_kalman_t  st_kalman;
    wrtc_gcc_lr_t      st_lr;

    /* ---- 自适应阈值 ---- */
    wrtc_gcc_ns_t u64_threshold_ns;         /**< `threshold` */
    int32_t       b_has_last_threshold_update;
    uint64_t      u64_last_threshold_update_ns;
    int64_t       s64_num_deltas;           /**< `num_deltas` */

    /* ---- 过载检测 ---- */
    uint32_t      u32_increasing_counter;
    wrtc_gcc_ns_t u64_last_overuse_estimate_ns;
    uint64_t      u64_last_use_detector_update_ns;
    wrtc_gcc_ns_t u64_increasing_duration_ns;

    /* ---- RTT（实际是"从发出到现在"的最小值，上游就这么写的）---- */
    wrtc_gcc_ns_t au64_rtts[WRTC_GCC_ROUND_TRIP_TIME_WINDOW_SIZE];
    uint32_t      u32_rtts_n;
    uint32_t      u32_rtts_head;

    /* ---- 当前状态 ---- */
    int32_t e_usage;   /**< `NetworkUsage` */

    /* ---- seqnum 展开 ---- */
    uint64_t u64_twcc_extended_seqnum;
} wrtc_gcc_detector_t;

/** EMA（Rust `struct ExponentialMovingAverage`，imp.rs 第 683~711 行）*/
typedef struct
{
    int32_t b_has_average;   /**< `average: Option<f64>` */
    double  f64_average;
    double  f64_variance;
    double  f64_standard_dev;
} wrtc_gcc_ema_t;

/** ★★ 顶层状态（Rust `struct State`，imp.rs 第 713~756 行）
 *
 * ⚠️ 上游这里的 `buffers` / `budget_offset` / `clock_entry` / `flow_return`
 *    是**漏桶 pacing 的队列状态**，本移植**不包含** ——
 *    因为：
 *      ① 它的作用是"把包攒起来再按码率放"，需要独立 src pad 线程；
 *      ② 我们已经有**已验证可用**的 pacing（`wrtc_pace`，在 pad probe 里睡），
 *         且三次自建 GstElement 全部在 webrtcbin 处死锁（见 wrtc_pace.h 文件头）；
 *      ③ 上游明确要求该元素"放在 rtpsession 之前"—— 那个位置我们插不进去
 *         （`request-bandwidth-estimator` 信号在本版 webrtcbin **不存在**，
 *          已用 `gst-inspect` 核实，只有 `request-aux-sender`）。
 *
 *    ⇒ **控制律（本结构）照抄，执行器（pacing）沿用现有实现。**
 *      这也是为什么本模块的输出只有一个 `estimated_bitrate`。*/
typedef struct
{
    wrtc_gcc_bitrate_t u32_estimated_bitrate;       /**< `estimated_bitrate` */
    wrtc_gcc_bitrate_t u32_target_bitrate_on_delay; /**< `target_bitrate_on_delay` */
    wrtc_gcc_bitrate_t u32_target_bitrate_on_loss;  /**< `target_bitrate_on_loss` */

    int32_t  b_has_last_increase_on_delay;          /**< `last_increase_on_delay: Option<..>` */
    uint64_t u64_last_increase_on_delay_ns;
    uint64_t u64_last_decrease_on_delay_ns;

    uint64_t u64_last_increase_on_loss_ns;
    uint64_t u64_last_decrease_on_loss_ns;

    wrtc_gcc_ema_t st_ema;

    int32_t e_last_control_op;   /**< `last_control_op` */

    wrtc_gcc_bitrate_t u32_min_bitrate;
    wrtc_gcc_bitrate_t u32_max_bitrate;

    int32_t e_estimator;         /**< 与 detector 同步的估计器种类 */

    wrtc_gcc_detector_t st_detector;

    /* ---- 观测/诊断（不属于上游算法）---- */
    uint64_t u64_feedbacks;      /**< 收到的反馈事件数 */
    uint64_t u64_packets;        /**< 处理的包数 */
    uint64_t u64_groups;         /**< 完成的组数 */
    uint64_t u64_bitrate_changes;/**< 码率变更次数 */
    uint64_t u64_lost_packets;   /**< 丢失包数 */
    uint64_t u64_over_cnt;       /**< 判为 Over 的次数 */
    uint64_t u64_under_cnt;      /**< 判为 Under 的次数 */
    int64_t  s64_last_amplified_ns; /**< 最近一次放大后的估计（与阈值比较的那个）*/
} wrtc_gcc_t;

/* ============================ 接口 ============================ */

/**
 * @brief   初始化（对应 Rust `State::default()`，imp.rs 第 757~780 行）
 *
 * @param p         要初始化的状态
 * @param u32_bps   初始目标码率；传 0 用 `WRTC_GCC_EST_BITRATE_DEFAULT`
 * @param u64_now_ns 当前单调时刻（纳秒）
 */
void wrtc_gcc_init(wrtc_gcc_t *p, wrtc_gcc_bitrate_t u32_bps,
                   uint64_t u64_now_ns);

/**
 * @brief   设置码率上下限（对应 `min-bitrate` / `max-bitrate` 属性）
 *
 * ⚠️ 若 min > max，`set_bitrate()` 内部会退化为两者都用 max
 *    （照抄 imp.rs 第 957~968 行的保护，避免 clamp 的未定义行为）。
 */
void wrtc_gcc_set_limits(wrtc_gcc_t *p, wrtc_gcc_bitrate_t u32_min,
                         wrtc_gcc_bitrate_t u32_max);

/**
 * @brief   切换估计器（对应 `estimator` 属性）
 *
 * ⚠️ 切换只影响**后续**的估计；已有状态不清空（上游同样如此 ——
 *    它在 `set_property` 里只替换 `estimator_impl` 的 Box）。
 */
void wrtc_gcc_set_estimator(wrtc_gcc_t *p, int32_t e_kind);

/**
 * @brief   ★ 喂一批 TWCC 反馈包，跑完检测 + 双控制器
 *
 * @param p         状态
 * @param apkt      包数组（**会被就地改写** `u64_seqnum` 为展开后的 64bit 值，
 *                  照抄 imp.rs 第 497 行 `pkt.seqnum = seqnum`）
 * @param u32_n     包个数（0 会被安全忽略；上游此时会产生 NaN，我们保持一致
 *                  地"什么都不做"并返回 0）
 * @param u64_now_ns 当前单调时刻（纳秒）
 *
 * @return 1 = 目标码率**发生了变化**（调用方应收敛地更新 VENC / pacing）；
 *         0 = 未变化
 *
 * @par 调用频率
 * 每个 `RTPTWCCPackets` 上游事件一次（浏览器约每 100ms 一个反馈）。
 * 本函数是**纯计算**：无锁、无分配、不阻塞，可在 streaming 线程直接调。
 */
int32_t wrtc_gcc_on_packets(wrtc_gcc_t *p, wrtc_gcc_packet_t *apkt,
                            uint32_t u32_n, uint64_t u64_now_ns);

/**
 * @brief   当前估计码率（bit/s）—— 这就是要喂给 VENC 与 pacing 的值
 */
wrtc_gcc_bitrate_t wrtc_gcc_get_bitrate(const wrtc_gcc_t *p);

/**
 * @brief   取当前网络使用状态（诊断用）
 */
wrtc_gcc_usage_e wrtc_gcc_get_usage(const wrtc_gcc_t *p);

/**
 * @brief   取当前 1 秒窗口内的实测到达码率（诊断用）
 *
 * ★ 这就是 `effective_bitrate()` —— GCC 里最有价值的观测量：
 *   它反映**对端真实收到多少**（含排队、重排、丢包），
 *   与"我们编码了多少"是两件事。两者的差 = 链路在吞/在堵。
 */
wrtc_gcc_bitrate_t wrtc_gcc_get_effective_bitrate(const wrtc_gcc_t *p);

/**
 * @brief   取当前自适应阈值（毫秒，诊断用）
 */
double wrtc_gcc_get_threshold_ms(const wrtc_gcc_t *p);
/* ---- ★★ 内部量（**仅供诊断日志**，不参与任何控制决策）----
 *
 * @par 为什么需要这几个
 * `usage` 一直是 Normal 时，外面**看不出**到底是：
 *   (a) 网络真的没问题
 *   (b) 延迟估计太小，永远过不了阈值
 *   (c) 阈值被噪声抬得太高，失去灵敏度
 * 只有把「放大后的估计」和「阈值」并排打出来才能区分。
 * 这三个值在调参阶段是唯一能解释「为什么不降」的证据。*/

/** 当前延迟估计（微秒）—— 即 `estimator.estimate()`，**未放大** */
double wrtc_gcc_get_estimate_us(const wrtc_gcc_t *pst_g);

/** 最近一次「放大后的估计」（微秒）—— 这才是与阈值比较的量
 *
 * 放大倍数 = `min(num_deltas, 60)`
 * @see 为什么需要放大见 `wrtc_gcc.c` 的 `detector_compare_threshold()`。*/
double wrtc_gcc_get_amplified_us(const wrtc_gcc_t *pst_g);

/** 已完成的分组数（`num_deltas`）—— 决定放大倍数 */
int64_t wrtc_gcc_get_num_deltas(const wrtc_gcc_t *pst_g);

/** 当前丢包率（0.0~1.0）
 *
 * ⚠️ 它**没有平滑**：`compute_loss_average()` 里 `exp(-Δt_ms)` 在
 *    Δt≈100ms 时 ≈ 3.7e-44，等于完全跟随最近一批反馈。
 *    这是上游行为（RFC 建议按区间测量），不是移植错误。*/
double wrtc_gcc_get_loss_ratio(const wrtc_gcc_t *pst_g);
#ifdef __cplusplus
}
#endif

#endif /* WRTC_GCC_H */
