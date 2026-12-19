#!/usr/bin/env python3
"""验证「时间戳按固定 fps 合成」在帧率变化时的后果。

我们的实现：
    rtp_packetizer_set_fps(30)   <- 会话创建时设一次，此后不变
    timestamp = frame_count * 90000 / 30

若摄像头实际帧率变化，时间戳与真实时间的偏差会【累积】。
"""
RTP_CLOCK = 90000
FPS_SET = 30          # 会话创建时声明的帧率（固定）


def sim(actual_fps, n_frames, label):
    """模拟 n 帧：比较「声明时间」与「真实时间」"""
    ts_declared = n_frames * RTP_CLOCK / FPS_SET   # 我们声明的时间（秒）
    ts_real = n_frames / actual_fps                # 实际经过的时间（秒）
    drift = ts_real - ts_declared
    ratio = ts_real / ts_declared if ts_declared else 0
    print(f"  {label}")
    print(f"    实际帧率        = {actual_fps:.1f} fps")
    print(f"    {n_frames} 帧真实耗时 = {ts_real:>8.2f} s")
    print(f"    {n_frames} 帧声明耗时 = {ts_declared:>8.2f} s   (按 {FPS_SET}fps 合成)")
    print(f"    ★ 时间戳超前   = {drift:>8.2f} s  ({ratio:.2f} 倍)")


print("=" * 66)
print("  固定 fps 合成时间戳：帧率变化时的偏差")
print("=" * 66)
print()
print("  场景：跑 1 分钟（真实时间 60 秒）")
print()

for fps, label in [(30.0, "① 正常场景（帧率与声明一致）"),
                   (7.3, "② 暗光降帧（ISP 延长曝光）"),
                   (21.5, "③ 你实测的平均帧率（故障时）")]:
    n = int(fps * 60)          # 这一分钟内实际发出的帧数
    sim(fps, n, label)
    print()

print("=" * 66)
print("  ★★ 关键结论")
print("=" * 66)
print()
print("  时间戳比真实时间『超前』意味着：")
print("    · 浏览器认为这一帧『早就该播放了』")
print("    · 但它才刚到 → jitter buffer 判定迟到 → 累积延迟")
print("    · 偏差【持续累积】，不会自愈（除非重置 frame_count）")
print()
print("  你实测的 21.5fps（60 秒）→ 时间戳超前 23.8 秒")
print("    → 正是 jitterBufferDelay 涨到 340ms 且卡住的机制")
print()

# 反推：故障时的累积速率
print("  累积速率（每秒超前的秒数）：")
for fps in (30.0, 21.5, 15.0, 7.3):
    rate = (1.0 / fps) - (1.0 / FPS_SET)     # 每帧的偏差
    per_sec = rate * fps                      # 每秒累积
    print(f"    实际 {fps:>4.1f} fps → 每秒超前 {per_sec:>6.3f} 秒"
          + ("   (= 无偏差)" if abs(per_sec) < 1e-9 else ""))
