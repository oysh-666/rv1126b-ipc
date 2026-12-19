#!/usr/bin/env python3
"""板子侧实时丢帧判定 —— 用相互独立的信号交叉验证。

判据设计（★ 为什么要多个信号）：
  单个指标容易被误读（前几轮我就在这上面连错几次）。这里同时看：
    · PLI/s       —— 浏览器主动说「我解不出帧」，是丢帧的【直接证据】
    · IDRreq/s    —— 我们响应 PLI 插 IDR 的速率
    · NACK/s      —— 网络层丢包的证据（与丢帧是两回事）
    · 重传/s      —— 重传是否真的发出去了
    · pacer队列   —— 我们内部是否在堆积（延迟的源头）
    · 队列满丢/s  —— pacer 是否溢出丢包

  ★ 关键区分：
     PLI 高 + NACK 低 → 包到了但太晚/解不出（jitter 问题）
     PLI 高 + NACK 高 → 真丢包
     两者都低          → 媒体链路健康
"""
import json
import time
import urllib.request

URL = 'http://192.168.0.158:8000/api/webrtc/status'
KEYS = ['rtcp_pli', 'idr_requested', 'nack_requested', 'nack_retransmitted',
        'pacer_dropped']


def snap():
    d = json.load(urllib.request.urlopen(URL, timeout=4))
    return time.time(), d


def main():
    p = snap()
    print("=== 板子侧：当前是否在持续丢帧？ ===")
    hdr = (f"{'t':>5} {'PLI/s':>8} {'IDRreq/s':>9} {'NACK/s':>8} "
           f"{'重传/s':>8} {'pacer队列':>10} {'队列满丢/s':>11}")
    print(hdr)
    tot_pli = 0.0
    tot_nack = 0.0
    for i in range(10):
        time.sleep(3)
        c = snap()
        dt = c[0] - p[0]
        a, b = c[1]['stats'], p[1]['stats']

        def g(k):
            return (a.get(k, 0) - b.get(k, 0)) / dt

        pli = g('rtcp_pli')
        tot_pli += pli * dt
        tot_nack += g('nack_requested') * dt
        print(f"{i * 3 + 3:>5} {pli:>8.2f} {g('idr_requested'):>9.2f} "
              f"{g('nack_requested'):>8.2f} {g('nack_retransmitted'):>8.2f} "
              f"{a['pacer_queue']:>10} {g('pacer_dropped'):>11.2f}")
        p = c

    print()
    print(f"30 秒内 PLI 总数  = {tot_pli:.0f}")
    print(f"30 秒内 NACK 总数 = {tot_nack:.0f}")
    print()
    print("判据：")
    print("  PLI 持续 > 0  → 确实在持续丢帧（浏览器在要 IDR）")
    print("  PLI 高/NACK 低 → 包到了但太晚（jitter 问题，非网络丢包）")
    print("  PLI 高/NACK 高 → 真丢包")


if __name__ == '__main__':
    main()
