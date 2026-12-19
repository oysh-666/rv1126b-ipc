# libwebrtc pacer 关键常量（源码核实记录）

> 用途：本项目 `wrtc_pacer` 的默认值是**按本文档定**的，不是照抄
> `rtpgccbwe`。争论「30ms 还是 1000ms」时先看这里。
>
> 核实日期：2026-11-02
> 来源：`github.com/webrtc-mirror/webrtc`（main 分支）
> 配套参考：`docs/ref/gst-rs/imp.rs`（GStreamer 版 `rtpgccbwe`）

---

## 1. 额度上限 —— `interval_budget.cc`

```cc
namespace {
constexpr int64_t kWindowMs = 500;
}  // namespace

void IntervalBudget::set_target_rate_kbps(int target_rate_kbps) {
  target_rate_kbps_ = target_rate_kbps;
  max_bytes_in_budget_ = (kWindowMs * target_rate_kbps_) / 8;
  bytes_remaining_ = std::min(std::max(-max_bytes_in_budget_, bytes_remaining_),
                              max_bytes_in_budget_);
}

void IntervalBudget::IncreaseBudget(int64_t delta_time_ms) {
  int64_t bytes = target_rate_kbps_ * delta_time_ms / 8;
  if (bytes_remaining_ < 0 || can_build_up_underuse_) {
    // We overused last interval, compensate this interval.
    bytes_remaining_ = std::min(bytes_remaining_ + bytes, max_bytes_in_budget_);
  } else {
    // If we underused last interval we can't use it this interval.
    bytes_remaining_ = std::min(bytes, max_bytes_in_budget_);
  }
}

void IntervalBudget::UseBudget(size_t bytes) {
  bytes_remaining_ = std::max(bytes_remaining_ - static_cast<int>(bytes),
                              -max_bytes_in_budget_);
}
```

**要点**

| 项 | 值 | 说明 |
|---|---|---|
| 额度上限 | **500ms × 码率** | `max_bytes_in_budget_` |
| 允许欠债 | **-500ms × 码率** | `UseBudget` 钳到 `-max_bytes_in_budget_` |
| 空闲累积 | 有上限 | `IncreaseBudget` 里 `std::min(..., max)` |

⚠️ 注意 `UseBudget` 允许 `bytes_remaining_` 变成**负值**（欠债），
最多欠 500ms。欠债期间 pacer 停止发送，直到额度还清。
**这是“摊平大帧”的机制**：I 帧入队后先把额度花成负数，然后
靠后续 tick 一点点补回来。

---

## 2. 队列上限 —— `pacing_controller.h`

```cc
class PacingController {
 public:
  // Max total size of packets expected to be sent in a burst in order to not
  // risk loosing packets due to too small send socket buffers. It upper limits
  // the send burst interval.
  // Ex: max send burst interval = 63Kb / 10Mbit/s = 50ms.
  static constexpr DataSize kMaxBurstSize = DataSize::Bytes(63 * 1000);

  // Configuration default values.
  static constexpr TimeDelta kMaxExpectedQueueLength = TimeDelta::Millis(2000);

  struct Configuration {
    // If the pacer queue grows longer than the configured max queue limit,
    // pacer sends at the minimum rate needed to keep the max queue limit and
    // ignore the current bandwidth estimate.
    bool drain_large_queues = true;

    // Expected max pacer delay. If ExpectedQueueTime() is higher than
    // this value, the packet producers should wait (eg drop frames rather than
    // encoding them). Bitrate sent may temporarily exceed target set by
    // SetPacingRates() so that this limit will be upheld if possible.
    TimeDelta queue_time_limit = kMaxExpectedQueueLength;

    // If the first packet of a keyframe is enqueued on a RTP stream, pacer
    // skips forward to that packet and drops other enqueued packets on that
    // stream, unless a keyframe is already being paced.
    bool keyframe_flushing = false;
  };
};
```

**要点**

| 项 | 值 | 说明 |
|---|---|---|
| 队列上限 | **2000ms** | `kMaxExpectedQueueLength` |
| 单次 burst 上限 | **63000 字节** | `kMaxBurstSize` |
| 队列过长时 | **加速排空** | `drain_large_queues` |
| keyframe 特殊处理 | 可选 | `keyframe_flushing`，**默认关闭** |

★ `keyframe_flushing` 默认 `false` —— 说明 **libwebrtc 默认不把 keyframe 特殊对待**，
它和普通帧一起排队。

---

## 3. 债务上限 —— `pacing_controller.cc`

```cc
namespace {
constexpr TimeDelta kCongestedPacketInterval = TimeDelta::Millis(500);
// TODO(sprang): Consider dropping this limit.
// The maximum debt level, in terms of time, capped when sending packets.
constexpr TimeDelta kMaxDebtInTime = TimeDelta::Millis(500);
constexpr TimeDelta kMaxElapsedTime = TimeDelta::Seconds(2);
}  // namespace

void PacingController::UpdateBudgetWithSentData(DataSize size) {
  media_debt_ += size;
  media_debt_ = std::min(media_debt_, adjusted_media_rate_ * kMaxDebtInTime);
  UpdatePaddingBudgetWithSentData(size);
}

void PacingController::UpdateBudgetWithElapsedTime(TimeDelta delta) {
  // 内部按 kMaxElapsedTime 截断
}
```

| 常量 | 值 | 说明 |
|---|---|---|
| `kMaxDebtInTime` | 500ms | 债务上限，与 `IntervalBudget::kWindowMs` 一致 |
| `kMaxElapsedTime` | 2s | **单次时间累积上限**（长时间空闲后的补偿天花板） |

★ `kMaxElapsedTime = 2s` 正是本项目 `WRTC_PACER_MAX_BUDGET_MS` 要解决的
同一个问题（空闲攒额度）。libwebrtc 用「2 秒」兜底，本项目用「500ms」。

---

## 4. 队列过长时的行为 —— `MaybeUpdateMediaRateDueToLongQueue()`

```cc
void PacingController::MaybeUpdateMediaRateDueToLongQueue(Timestamp now) {
  adjusted_media_rate_ = pacing_rate_;
  if (!drain_large_queues_) {
    return;
  }

  DataSize queue_size_data = QueueSizeData();
  if (queue_size_data > DataSize::Zero()) {
    // Assuming equal size packets and input/output rate, the average packet
    // has avg_time_left_ms left to get queue_size_bytes out of the queue, if
    // time constraint shall be met. Determine bitrate needed for that.
    packet_queue_.UpdateAverageQueueTime(now);
    TimeDelta avg_time_left =
        std::max(TimeDelta::Millis(1),
                 queue_time_limit_ - packet_queue_.AverageQueueTime());
    DataRate min_rate_needed = queue_size_data / avg_time_left;
    if (min_rate_needed > pacing_rate_) {
      adjusted_media_rate_ = min_rate_needed;
    }
  }
}
```

**这是关键差异**：队列变长时 libwebrtc 做的是
**「临时超过估计码率，尽快把队列排空」**，
而不是「提前喷出去」。

两者结果看起来都是“发得快了”，但语义不同：
- **加速排空**：仍然按 budget 均匀发，只是速率上限抬高 ⇒ 间隔均匀
- **泄漏（rtpgccbwe）**：一个 tick 内把超限部分全部喷出 ⇒ **间隔坍塌成 0**

后者正是本项目 `burst_peak=122755B` 的直接原因。

---

## 5. pacing 速率倍数 —— `goog_cc_network_control.cc`

```cc
// Pacing-rate relative to our target send rate.
// Multiplicative factor that is applied to the target bitrate to calculate
// the number of bytes that can be transmitted per interval.
// Increasing this factor will result in lower delays in cases of bitrate
// overshoots from the encoder.
constexpr float kDefaultPaceMultiplier = 2.5f;
// If send side bandwidth estimation is used, this pacing multiplier is used per
// default.
constexpr float kDefaultPaceMultiplierWithSendSideBwe = 1.1f;
```

| 场景 | 倍数 |
|---|---|
| 无 send-side BWE | 2.5× |
| **有 send-side BWE（GCC）** | **1.1×** |

★ 本项目用 GCC（send-side BWE），所以对照值应是 **1.1×**，
不是 2.5×。（当前 `max-bitrate = nominal × 2` 是个粗糙近似，待议。）

---

## 6. 与 `rtpgccbwe` 的差异对照

| 项 | libwebrtc | `rtpgccbwe`（Rust） | 本项目（修正后） |
|---|---|---|---|
| 额度上限 | 500ms | **无**（只有 offset 结转） | 500ms |
| 队列上限 | 2000ms | **30ms** | 1000ms |
| 队列过长 | 加速排空 | **泄漏（一次性喷出）** | 泄漏（同 rtpgccbwe） |
| 单次 burst 限制 | 63KB | 无 | 无 |
| 允许欠债 | -500ms | 有（`budget` 可为负） | 有 |
| keyframe 特殊处理 | 默认关 | 无 | 无 |

**结论**：`rtpgccbwe` 是面向**视频会议**的简化实现（I 帧由 PLI 按需触发、
约 20~40KB），它的 30ms 阈值在**周期性 IDR 的 IPC 场景**下不适用。
本项目保留「泄漏」这条兜底路径（延迟有界），但把阈值提到 1000ms
使它在正常情况下不触发。

---

## 7. 实测对照表（RV1126B，1080p30，2.2Mbps）

| 配置 | `PACER burst_peak` | `framesDropped` | 说明 |
|---|---|---|---|
| queue=30ms, budget=100ms | **122755B** | 257 / 86s | ❌ 完全没整形 |
| queue=1000ms, budget=500ms | 待测 | 待测 | 目标：burst_peak ≈ 1400B |

判据：`burst_peak` 应接近 **5ms × 码率**（2.2Mbps ⇒ ~1375B），
而不是一帧大小。
