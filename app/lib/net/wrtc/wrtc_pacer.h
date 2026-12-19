/**
 * @file    wrtc_pacer.h
 * @brief   发送速率整形（pacing）—— **逐行移植 libwebrtc `PacingController`**
 * @author  oysh
 * @date    2026-11-02
 *
 * ================================================================
 * 移植来源（唯一依据）
 * ================================================================
 *
 * @code
 *   源码：/home/oysh/webrtc-src/modules/pacing/
 *   版本：67c45788  m150_release
 *
 *   pacing_controller.h / pacing_controller.cc   ← 主算法（本文档的对应物）
 *   interval_budget.h / interval_budget.cc       ← 预算模型（**本项目未采用**）
 *   prioritized_packet_queue.h/.cc               ← 队列（本项目简化为 FIFO）
 *   bitrate_prober.h/.cc                         ← 探测（本项目不启用）
 * @endcode
 *
 * ================================================================
 * ★★★ 重要：这里**不是** `rtpgccbwe` 的漏桶
 * ================================================================
 *
 * @par 之前两版都错了，错在不同的地方
 * 第一版：pad probe 里睡眠 —— 结构上不可能正确（没有队列，无法只放一部分）。
 * 第二版：照抄 `rtpgccbwe`（那个 Rust GStreamer 插件）的漏桶 ——
 *         **它是简化实现，不是 libwebrtc**。核心差异：
 * @code
 *   rtpgccbwe:  budget 是「信用」，超出 30ms 的部分**一次性喷出**（leak）
 *   libwebrtc:  debt  是「欠债」，队列再长也**按速率均匀放行**，
 *               只是通过 MaybeUpdateMediaRateDueToLongQueue() **临时提速**
 * @endcode
 * 「喷出」这条路在 libwebrtc 里**根本不存在**。实测后果就是我们看到的
 * `burst_peak = 122755B`（一个 tick 喷出一整帧）。
 *
 * ================================================================
 * libwebrtc 的模型：债务（debt），不是信用（budget）
 * ================================================================
 *
 * @par 五个核心量
 * @code
 *   media_debt_          欠债（字节）∈ [0, rate × 500ms]，**永不为负**
 *   pacing_rate_         目标速率
 *   adjusted_media_rate_ 实际使用的速率（队列长时会被临时抬高）
 *   last_process_time_   上次处理时刻
 *   last_send_time_      上次发送时刻
 * @endcode
 *
 * @par 三条基本运算（照抄 `UpdateBudget*`）
 * @code
 *   UpdateBudgetWithElapsedTime(delta):
 *       media_debt_ -= min(media_debt_, adjusted_media_rate_ * delta)   // 还债
 *
 *   UpdateBudgetWithSentData(size):
 *       media_debt_ += size                                            // 借债
 *       media_debt_  = min(media_debt_, adjusted_media_rate_ * 500ms)  // 封顶
 * @endcode
 * ★ 注意 `-=` 用的是 `min` ⇒ **债务不会变成负数**。这与 `IntervalBudget`
 * 的 `bytes_remaining_`（可到 -window）完全不同。本项目用债务模型。
 *
 * @par 何时能发下一包（`NextSendTime`）
 * @code
 *   drain_time = media_debt_ / adjusted_media_rate_
 *   send_burst_interval = min(40ms, 63000B / adjusted_media_rate_)
 *   next = last_process_time_ + ((send_burst_interval > drain_time)
 *                                ? 0 : drain_time)
 * @endcode
 * ⇒ 欠债小于「40ms 的数据量」时，`next = now` ⇒ **可以连续发**。
 * 这就是 libwebrtc 允许的突发上限：**40ms 的码率量**，不是一整帧。
 * @code
 *   40ms × 2.2Mbps = 11 KB   ← 这才是应有的 burst 上限
 *   实测本项目旧实现：122 KB  ← 大 11 倍
 * @endcode
 *
 * @par 队列过长 ≠ 喷出（`MaybeUpdateMediaRateDueToLongQueue`）
 * @code
 *   avg_time_left = max(1ms, queue_time_limit - 队列平均停留时间)
 *   min_rate_needed = 队列字节 / avg_time_left
 *   if (min_rate_needed > pacing_rate_)
 *       adjusted_media_rate_ = min_rate_needed     // ★ 临时提速，仍然均匀发
 * @endcode
 * 目标：让队列在 `queue_time_limit`（默认 2000ms）内排空。
 * **不会**因为队列长就把数据块整个推出去。
 *
 * ================================================================
 * 本移植的取舍（每一处都在 .c 里标注 `[偏离]`）
 * ================================================================
 *
 * | 项 | libwebrtc | 本实现 | 理由 |
 * |---|---|---|---|
 * | 队列 | `PrioritizedPacketQueue` | FIFO `GQueue` | 单视频流同优先级 ⇒ 等价 |
 * | 周期 | 按 `NextSendTime` 精确睡 | 同样按 `NextSendTime` 睡 | **已对齐** |
 * | padding | `GeneratePadding` 回调 | 无 sender ⇒ 返回 0 | 无 FEC/RTX |
 * | probing | `BitrateProber` | 不启用 | GCC 走 TWCC，不用 probe |
 * | 音频 | 不 paced、单独优先级 | 不涉及 | 音视频分两个 webrtcbin sink |
 * | 时钟 | `Clock` 抽象 | `gst_util_get_timestamp` | 单调时钟，够用 |
 */

#ifndef WRTC_PACER_H_
#define WRTC_PACER_H_

#include <gst/gst.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 元素工厂名（`gst_element_factory_make("wrtcpacer")`）*/
#define WRTC_PACER_FACTORY_NAME "wrtcpacer"

/* ================================================================
 * 常量 —— 全部来自 libwebrtc 源码，**数值一个都不改**
 * ================================================================ */

/** task 最短睡眠（`PacingController::kMinSleepTime`）
 *
 * @code
 *   const TimeDelta PacingController::kMinSleepTime = TimeDelta::Millis(1);
 * @endcode
 */
#define WRTC_PACER_MIN_SLEEP_NS     (1000000LL)          /* 1ms */

/** 无数据时的处理间隔（`kPausedProcessInterval` = `kCongestedPacketInterval`）
 *
 * @code
 *   constexpr TimeDelta kCongestedPacketInterval = TimeDelta::Millis(500);
 *   const TimeDelta PacingController::kPausedProcessInterval =
 *       kCongestedPacketInterval;
 * @endcode
 */
#define WRTC_PACER_PAUSED_NS        (500000000LL)        /* 500ms */

/** 债务封顶（`kMaxDebtInTime`）
 *
 * @code
 *   constexpr TimeDelta kMaxDebtInTime = TimeDelta::Millis(500);
 *   media_debt_ = std::min(media_debt_, adjusted_media_rate_ * kMaxDebtInTime);
 * @endcode
 */
#define WRTC_PACER_MAX_DEBT_NS      (500000000LL)        /* 500ms */

/** 单次时间累积上限（`kMaxElapsedTime`）
 *
 * @code
 *   constexpr TimeDelta kMaxElapsedTime = TimeDelta::Seconds(2);
 *   if (elapsed_time > kMaxElapsedTime) elapsed_time = kMaxElapsedTime;
 * @endcode
 *
 * ★ 这一条正是修掉「空闲攒额度」的那处：空闲 2 秒最多按 2 秒计算，
 *   不会无限累积。
 */
#define WRTC_PACER_MAX_ELAPSED_NS   (2000000000LL)       /* 2s */

/** 单次突发上限（`kMaxBurstSize`）
 *
 * @code
 *   static constexpr DataSize kMaxBurstSize = DataSize::Bytes(63 * 1000);
 *   TimeDelta send_burst_interval =
 *       std::min(send_burst_interval_, kMaxBurstSize / adjusted_media_rate_);
 * @endcode
 *
 * @par ★★★ 为什么本项目不能用 63KB（实测 2026-11-03）
 * 上游 63KB 的初衷见 `pacing_controller.h:87` 的注释：
 * @code
 *   Max total size of packets expected to be sent in a burst in order to
 *   not risk loosing packets due to too small send socket buffers.
 * @endcode
 * **它是为了迁就小 socket buffer（移动网络 ~64KB），不是为了平滑。**
 *
 * 本项目的实际 I 帧大小（实测）：
 * @code
 *   OWD: frame_max=126488B (96 pkts)   all-time 128271B
 * @endcode
 * 126KB 的 I 帧被 63KB 上限切成 **2 批**：
 * @code
 *   第一批 63KB 立即发（线速 0.5ms）
 *   然后 debt = 63KB，排水时间 = 63KB×8/32Mbps = 15.75ms
 *   第二批 63KB
 *   ⇒ T_I ≈ 16ms
 * @endcode
 * 而 P 帧只有 8.3KB（2ms）。**I 帧比 P 帧晚 14ms，每秒一次**，
 * 形成周期性大延迟尖峰，把 Chrome 的抖动分布拉宽：
 * @code
 *   jitterBufferTargetDelay: 54.5ms → 131.4ms   （单调增长）
 *   droppedVideoFrames:      0% → 3.3% → 9.2% → 20.8%   （单调恶化）
 *   freezeCount: 10 次 / 2638ms
 * @endcode
 *
 * @par 为什么可以放大到 192KB
 * `send_burst_interval`(40ms) 仍然生效，所以实际约束是：
 * @code
 *   实际突发上限 = min(40ms × rate, MAX_BURST_BYTES)
 *   千兆内网 GCC 升到 32Mbps ⇒ min(160KB, 192KB) = 160KB
 *   160KB > 126KB ⇒ I 帧一次发完 ⇒ T_I ≈ 1ms（纯线速）
 * @endcode
 *
 * @par 风险与回退
 * 160KB 的微突发需要接收端 socket buffer ≥ 160KB（Chrome 默认 256KB+，
 * 千兆口可承受）。若在弱网/小 buffer 环境出现**真正丢包**
 * （`packetsLost > 0` 而非 `droppedVideoFrames`），
 * 用环境变量 `WRTC_PACER_BURST=<bytes>` 调回到 63000 即可。
 */
#define WRTC_PACER_MAX_BURST_BYTES  (63000ULL)

/** 发送突发窗口（`PacerConfig::kDefaultTimeInterval`）
 *
 * @code
 *   // api/transport/network_types.h:238
 *   static constexpr TimeDelta kDefaultTimeInterval = TimeDelta::Millis(40);
 * @endcode
 *
 * ★ 这就是「允许连续发多少 ms 的数据」。
 */
#define WRTC_PACER_BURST_INTERVAL_NS (40000000LL)        /* 40ms */

/**
 * @brief 大帧（I 帧）判定阈值（字节）—— **仅用于诊断统计**
 *
 * @par 实测依据（2026-11-03）
 * @code
 *   P 帧: 1473B ~ 7584B
 *   I 帧: 121253B ~ 148340B
 * @endcode
 * 50KB 能把两者干净分开，且对码率变化有足够余量。
 *
 * @par 为什么诊断必须区分大小帧
 * 30fps 下每秒 1 个 I 帧 + 29 个 P 帧。日志每秒打印一次，
 * 「最近一帧」有 97% 概率是 P 帧，而问题只出在 I 帧上。
 * 不区分的话，看到 `rounds=1 span=0.44ms` 会误以为一切正常。
 */
#define WRTC_PACER_BIG_FRAME_BYTES  (50000u)

/** 队列时长上限（`kMaxExpectedQueueLength`）
 *
 * @code
 *   static constexpr TimeDelta kMaxExpectedQueueLength = TimeDelta::Millis(2000);
 *   TimeDelta queue_time_limit = kMaxExpectedQueueLength;
 * @endcode
 *
 * 作用：`MaybeUpdateMediaRateDueToLongQueue()` 里让队列在这个时长内排空。
 */
#define WRTC_PACER_QUEUE_TIME_LIMIT_NS (2000000000LL)    /* 2000ms */

/** 默认目标码率（bps）
 *
 * ★ `[偏离]` libwebrtc 由 `SetPacerConfig()` 外部注入；
 *   这里给个默认值，等 `wrtc_bridge.c` 用 GCC 估计值覆盖。
 */
#define WRTC_PACER_BPS_DEFAULT      (2048000u)
/** 码率下限：低于此值视为"未启用"，直通不整形 */
#define WRTC_PACER_BPS_MIN          (50000u)

/* ================================================================
 * ★★ pacing_rate 相对 BWE 目标的放大倍数
 *
 * @par 上游原文（`modules/congestion_controller/goog_cc/goog_cc_network_control.cc:660`）
 * @code
 *   constexpr float kDefaultPaceMultiplier = 2.5f;
 *   constexpr float kDefaultPaceMultiplierWithSendSideBwe = 1.1f;
 *
 *   PacerConfig GoogCcNetworkController::GetPacingRates(Timestamp at_time) const {
 *     // Pacing rate is based on target rate before congestion window pushback,
 *     // because we don't want to build queues in the pacer when pushback occurs.
 *     DataRate pacing_rate =
 *         std::max(min_total_allocated_bitrate_, last_loss_based_target_rate_) *
 *         pacing_factor_.value_or(first_transport_feedback_received_
 *                                     ? kDefaultPaceMultiplierWithSendSideBwe
 *                                     : kDefaultPaceMultiplier);
 * @endcode
 *
 * @par 关键：`pacing_rate` **不是** BWE 估计值本身
 * 它是估计值乘一个系数：
 * @code
 *   无 send-side BWE（只有 RR 丢包反馈）  × 2.5
 *   有 send-side BWE（TWCC 逐包反馈）     × 1.1
 * @endcode
 * 本项目用 TWCC ⇒ 走 **1.1**。
 *
 * @par 为什么这个系数对 I 帧至关重要
 * pacer 每批能发的字节数 = `min(40ms, 63KB/rate) × rate`：
 * @code
 *   pacing_rate = BWE            ⇒ 每批 = 40ms × BWE
 *   pacing_rate = BWE × 1.1      ⇒ 每批 = 40ms × BWE × 1.1   （+10%）
 * @endcode
 * 每批字节直接决定 148KB 的 I 帧要分几批、耗时多久。
 *
 * @par 用整数表示（避免浮点）
 * `1.1 = 11 / 10`，`2.5 = 5 / 2`。
 */
#define WRTC_PACE_MUL_NUM_SEND_SIDE (11u)   /**< 有 TWCC：1.1 */
#define WRTC_PACE_MUL_DEN_SEND_SIDE (10u)
#define WRTC_PACE_MUL_NUM_DEFAULT   (5u)    /**< 无 TWCC：2.5 */
#define WRTC_PACE_MUL_DEN_DEFAULT   (2u)

/**
 * @brief   注册元素类型（进程内只需调一次，幂等）
 *
 * @return  TRUE = 可用的 `wrtcpacer` 元素（已注册或本来就在）
 *
 * @par 为什么用注册而不是直接 `g_object_new`
 * 注册之后可以用独立测试程序验证元素本身，
 * 从而把「元素有 bug」和「与 webrtcbin 不合」两件事分开。
 */
gboolean wrtc_pacer_register(void);

#ifdef __cplusplus
}
#endif

#endif /* WRTC_PACER_H_ */
