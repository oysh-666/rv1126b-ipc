#!/usr/bin/env python3
# ============================================================================
# gcc_follow_probe.py —— 关卡 9 判据 5：验证 GCC 是否【真实跟随】带宽
# ============================================================================
#
# ★★ 这个判据为什么重要（也是它一直没验证的原因）：
#
#   关卡 9 做了完整的 GCC（拥塞控制）：TWCC 解析 → 延迟梯度 → Kalman →
#   AIMD 状态机 → 令牌桶 pacing。但**局域网是 8Mbps 永远畅通**，
#   所以 `gcc_bps` 一直顶在上限 8000k ——
#   **看起来"工作正常"，实际上从没验证过它会不会"往下降"**。
#
#   ⚠️ 一个只会往上顶的控制器，和一个真的能跟随带宽的控制器，
#      在畅通网络下**表现完全一样**。这是"验证盲区"。
#
# ---- 怎么测 ----
#
#   用外部限速工具（Windows 带宽限制软件 / tc / 路由器）把带宽压下来，
#   然后观察：
#     ① `gcc_bps` 是否**跟着降下来**（而不是继续顶 8M）
#     ② `gcc_recv_bps` 是否贴近限速值（说明真的被限制了）
#     ③ 链路是否保持健康（loss 不暴涨、不雪崩到下限）
#
# ---- 本脚本做什么 ----
#
#   定时轮询 /api/webrtc/status，把关键字段打成时间序列 + 汇总，
#   这样"限速前 vs 限速后"的对比一眼可见。
#
# ============================ 用法 ============================
#
#   1) 先启动采集（保持运行），再去做限速操作：
#        python3 gcc_follow_probe.py --host 192.168.0.158
#
#   2) 带标签跑（便于事后对照）：
#        python3 gcc_follow_probe.py --host 192.168.0.158 --tag "limit-3M"
#
#   3) 固定时长：
#        python3 gcc_follow_probe.py --host 192.168.0.158 --seconds 120
#
# ★ 建议流程：
#     终端 A：跑本脚本（持续输出）
#     浏览器：已连上并在播放
#     然后： 前 20 秒不加限速（基线）→ 加限速到 3Mbps → 观察 40 秒
#            → 去掉限速 → 再观察 40 秒（看能不能回升）
#
# ============================================================================

import argparse
import json
import sys
import time
import urllib.request
from datetime import datetime

# 要跟踪的字段（★ 选的都是判据相关的，不是全部）
FIELDS = [
    ("gcc_bps", "目标码率(bps)", 1e6, "M"),
    ("gcc_recv_bps", "实测接收(bps)", 1e6, "M"),
    ("gcc_loss_permille", "丢包(permille)", 1, ""),
    ("gcc_state", "状态(0=inc/1=dec/2=hold)", 1, ""),
    ("gcc_estimate_us", "延迟梯度(us)", 1, ""),
    ("gcc_thresh_us", "阈值(us)", 1, ""),
    ("gcc_over", "overuse 次数", 1, ""),
    ("gcc_under", "underuse 次数", 1, ""),
    ("gcc_bps_changes", "码率变更次数", 1, ""),
    ("nack_requested", "NACK 请求", 1, ""),
    ("pacer_dropped", "pacer 丢弃", 1, ""),
]


def fetch(host, port, timeout=5.0):
    url = f"http://{host}:{port}/api/webrtc/status"
    with urllib.request.urlopen(url, timeout=timeout) as r:
        return json.load(r)


def fmt(v, scale, unit):
    if v is None:
        return "—"
    return f"{v / scale:.2f}{unit}"


def main():
    ap = argparse.ArgumentParser(description="GCC 带宽跟随验证探针")
    ap.add_argument("--host", default="192.168.0.158")
    ap.add_argument("--port", type=int, default=8000)
    ap.add_argument("--interval", type=float, default=2.0, help="采样间隔秒")
    ap.add_argument("--seconds", type=float, default=0, help="0 = 一直跑")
    ap.add_argument("--tag", default="", help="本次运行的标签（便于对照）")
    args = ap.parse_args()

    print()
    print("=" * 88)
    print("  GCC 带宽跟随验证（关卡 9 判据 5）")
    print("=" * 88)
    print(f"  设备     : {args.host}:{args.port}")
    if args.tag:
        print(f"  标签     : {args.tag}")
    print(f"  采样间隔 : {args.interval}s" +
          (f"   时长: {args.seconds}s" if args.seconds else "   （Ctrl-C 结束）"))
    print()
    print("  ★ 操作提示：")
    print("     前 20 秒【不要限速】→ 这是基线")
    print("     然后加限速（建议 3 Mbps）→ 观察 gcc_bps 是否跟着降")
    print("     之后去掉限速 → 观察是否能回升")
    print()

    # 表头
    hdr = f"  {'时刻':>8} {'经过':>6}"
    for _, name, _, _ in FIELDS:
        hdr += f" {name:>12}"
    print(hdr)
    print("  " + "-" * 86)

    t0 = time.time()
    samples = []
    last_print = 0.0

    try:
        while True:
            now = time.time()
            elapsed = now - t0

            if args.seconds and elapsed >= args.seconds:
                break

            if elapsed - last_print >= args.interval:
                last_print = elapsed
                try:
                    d = fetch(args.host, args.port)
                    s = d.get("stats", {})
                except Exception as e:
                    print(f"  ⚠️ 取状态失败：{type(e).__name__}: {e}")
                    time.sleep(args.interval)
                    continue

                line = f"  {datetime.now().strftime('%H:%M:%S'):>8} {elapsed:>5.0f}s"
                for key, _, scale, unit in FIELDS:
                    line += f" {fmt(s.get(key), scale, unit):>12}"
                print(line)
                sys.stdout.flush()

                samples.append({
                    "t": elapsed,
                    "gcc_bps": s.get("gcc_bps", 0),
                    "recv": s.get("gcc_recv_bps", 0),
                    "loss": s.get("gcc_loss_permille", 0),
                    "nack": s.get("nack_requested", 0),
                    "state": s.get("gcc_state", 0),
                })

            time.sleep(min(args.interval, 0.5))

    except KeyboardInterrupt:
        print("\n  （用户中断）")

    # ---- 汇总 ----
    if not samples:
        print("\n  ❌ 没采到样本")
        return 1

    print()
    print("=" * 88)
    print("  汇总")
    print("=" * 88)

    bps = [s["gcc_bps"] for s in samples]
    recv = [s["recv"] for s in samples if s["recv"]]
    loss = [s["loss"] for s in samples]

    print(f"  样本数        : {len(samples)}")
    print(f"  gcc_bps       最小 {min(bps)/1e6:.2f}M  最大 {max(bps)/1e6:.2f}M  "
          f"（跨度 {(max(bps)-min(bps))/1e6:.2f}M）")
    if recv:
        print(f"  gcc_recv_bps  最小 {min(recv)/1e6:.2f}M  最大 {max(recv)/1e6:.2f}M")
    print(f"  loss 峰值      {max(loss)} permille")

    span = max(bps) - min(bps)
    print()
    if span > 1e6:
        print("  ★★ gcc_bps 有明显变化（跨度 > 1Mbps）")
        print("     ⇒ **GCC 确实在跟随带宽变化**，判据 5 通过的基础条件满足 ✅")
        print("     ⚠️ 但还要看：降下去之后**能不能回升**（去掉限速后）")
    else:
        print("  ⚠️ gcc_bps 几乎没变（跨度 < 1Mbps）")
        print("     可能原因：")
        print("       · 限速没生效（确认限速工具作用在这个连接上）")
        print("       · 限速值 > 实际需求（比如限到 7M，而本来只跑 6.05M）")
        print("       · 采样时间太短（GCC 需要几秒到几十秒才收敛）")

    print()
    return 0


if __name__ == "__main__":
    sys.exit(main())
