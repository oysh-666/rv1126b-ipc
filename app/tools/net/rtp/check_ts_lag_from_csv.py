#!/usr/bin/env python3
"""从 watch_stats.csv 反推「RTP 时间戳累积偏差」。

原理：
  我们的时间戳 = frame_count * 90000 / 30  （fps 固定为 30）
  但 frame_count 按【实际帧率】增长。

  若某段时间实际帧率 = f，则：
    真实经过 1 秒 -> frame_count +f -> 时间戳只走 f/30 秒
    -> 每秒落后 (1 - f/30) 秒

  把这些落后量累加，就是当前的【时间戳总滞后】。
"""
import sys


def main(path):
    rows = []
    with open(path) as fh:
        hdr = fh.readline().strip().split(',')
        idx_frames = hdr.index('frames_sent')
        for line in fh:
            p = line.strip().split(',')
            if len(p) <= idx_frames:
                continue
            try:
                rows.append((int(p[0]), int(p[idx_frames])))
            except ValueError:
                continue

    if len(rows) < 3:
        print("样本不足")
        return

    FPS_DECLARED = 30.0
    lag = 0.0
    min_fps, max_fps = 9e9, 0.0
    low_periods = []

    print(f"{'时刻':>10} {'帧率':>7} {'本窗口滞后':>11} {'累计滞后':>10}")
    print("-" * 46)
    for i in range(1, len(rows)):
        dt = (rows[i][0] - rows[i - 1][0]) / 1000.0
        if dt <= 0:
            continue
        fps = (rows[i][1] - rows[i - 1][1]) / dt
        per = (1.0 - fps / FPS_DECLARED) * dt        # 本窗口累积的滞后秒数
        lag += per
        min_fps = min(min_fps, fps)
        max_fps = max(max_fps, fps)

        if fps < 25.0:
            low_periods.append((rows[i][0], fps, per))
            print(f"{rows[i][0] % 1000000 / 1000:>9.0f}s {fps:>7.1f} "
                  f"{per:>+11.3f} {lag:>+10.2f}")

    print()
    print("=" * 46)
    print(f"  样本数        = {len(rows)}")
    print(f"  帧率范围      = {min_fps:.1f} ~ {max_fps:.1f} fps")
    print(f"  ★ 时间戳总滞后 = {lag:+.1f} 秒")
    print()
    if lag < -0.5:
        print("  ★★ 滞后为负 = 声明时间【落后】于真实时间")
        print("     -> 浏览器认为这些帧『早该播放了』-> 判定迟到 -> 丢帧")
        print(f"     -> 当前滞后 {abs(lag):.0f} 秒，且【不会自愈】")
    elif lag > 0.5:
        print(f"  ★ 时间戳超前 {lag:.1f} 秒（帧『早到』，一般无害）")
    else:
        print("  时间戳基本无偏差（帧率稳定在 30fps）")


if __name__ == '__main__':
    main(sys.argv[1] if len(sys.argv) > 1 else '/tmp/stats.csv')
