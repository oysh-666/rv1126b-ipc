#!/usr/bin/env python3
"""验证「pacer 队列截断」假设 —— 检查帧的包数是否超过队列容量 256。"""
Q = 256            # pacer 队列容量（包），GCC_PACER_MAX_QUEUE
MULT = 1.5         # pacer 速率倍数
BPS = 8_000_000    # 目标码率
PKT = 1450         # 包字节数（1400 载荷 + RTP/SRTP/UDP/IP 开销）

print("=== 队列能缓冲多少字节？ ===")
print(f"  256 包 x {PKT}B = {Q * PKT / 1024:.0f} KB")
print()

rate = BPS * MULT
print("=== pacer 速率 = 8M x 1.5 = %.1f Mbps ===" % (rate / 1e6))
print()
print("  帧类型            大小      包数    发送耗时     判定")
for name, size in [("普通 P 帧", 33_000),
                   ("IDR(暗场景)", 368_000),
                   ("IDR(亮/复杂)", 800_000)]:
    pkts = size / PKT
    t_ms = size * 8 / rate * 1000
    verdict = "★ 超过队列容量!" if pkts > Q else "OK"
    print(f"  {name:<16} {size / 1024:>6.0f}KB {pkts:>7.0f} {t_ms:>9.1f}ms   {verdict}")

print()
print("=== 关键判据 ===")
print("  帧的包数 > 256  ->  尾部必定被丢  ->  该帧永远不完整  ->  不自愈")
print()
print(f"  33KB  P  帧 = {33000 / PKT:>4.0f} 包   < 256  安全")
print(f"  368KB IDR   = {368000 / PKT:>4.0f} 包   > 256  ✗ 会截断")
print(f"  800KB IDR   = {800000 / PKT:>4.0f} 包   > 256  ✗ 会截断")
print()
print("=== 另外注意发送耗时 ===")
print("  pacer 发一帧的时间 vs 帧间隔 33ms：")
for name, size in [("33KB P 帧", 33_000), ("368KB IDR", 368_000)]:
    t_ms = size * 8 / rate * 1000
    print(f"    {name:<12} {t_ms:>7.1f}ms  "
          + ("(可在帧间隔内发完)" if t_ms < 33 else "(★ 跨了多帧时间!)"))
