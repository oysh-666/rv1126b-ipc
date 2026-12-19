#!/usr/bin/env python3
"""
gcc_monitor.py —— 关卡 9 拥塞控制上板观测器

用途：轮询板子的 /api/webrtc/status，把 GCC 相关字段画成一张
      随时间变化的表，用来判断"拥塞控制到底有没有在工作"。

用法：
    # 基本：每 500ms 打印一行
    python3 gcc_monitor.py --host 192.168.0.158

    # 每 200ms 一次，共 60 秒
    python3 gcc_monitor.py --host 192.168.0.158 --interval 0.2 --duration 60

    # 只打关键列（适合窄终端）
    python3 gcc_monitor.py --host 192.168.0.158 --brief

============================ 怎么读这张表 ============================

列的含义：

    t         相对开始的秒数
    state     GCC 状态机（0=increase 1=decrease 2=hold）
    bps       GCC 当前目标码率（kbps）★ 这是它算出来想发的量
    recv      GCC 测到的【接收码率】（kbps）★ 减码率的基准
    loss      平滑丢包率（千分之）
    twcc      TWCC 反馈包累计数（★ 0 = 浏览器根本没发反馈）
    ok/lost   TWCC 里确认收到/丢失的包数
    hist      发送记录表未命中数（★ 涨得快 = 表太小或反馈太慢）
    pdropped  pacer 因队列满丢弃的包数
    pq        pacer 队列当前长度
    chg       码率实际变更次数（应用给编码器）

============================ 判据（按重要性排序）============================

① 【最重要】twcc 必须持续增长
   twcc == 0 恒定 → 浏览器没有发 TWCC 反馈。可能原因：
     · SDP 没协商成功（查日志里的 "transport-cc 未启用" 与原因）
     · extmap 的 ID 与浏览器不一致

② recv 应该接近"实际发送码率"（约等于 bps，因为目标是压着它发）
   recv 远低于 bps（比如 bps=4000k 而 recv=300k）→
     发送记录表大量未命中（看 hist），或反馈里的包大部分查不到

③ state 应该在 0/1/2 之间变化
   ⚠️ state 恒为 0（increase）且 bps 一直涨到上限 →
      说明**收不到有效的拥塞信号**（延迟梯度全是 0 或全被跳过）

④ bps 应该随网络变化而调整
   chg 一直不涨 → 码率从未应用给编码器（查 fn_apply_bitrate 是否接上）

⑤ hist 不应该快速持续增长
   快速涨 → gcc_send_history 容量不够（浏览器反馈攒太久）

⑥ pdropped 持续增长 → pacer 速率跟不上编码器（或 max_bps 设太高）

============================ 局限说明 ============================

⚠️ 这个脚本**不产生网络压力** —— 它只读状态。
   要验证"带宽下降时码率是否跟着降"，必须让链路真的变差：
     · 板子内核加 netem（需要 tc，当前固件没有）
     · 或让浏览器侧限速（Chrome DevTools 有 Network Throttling）
     · 或在中间串一台能限速的设备

   本项目的板子固件（BusyBox）**没有 tc/iptables**，内核也没编 netem，
   所以标准做法是在**浏览器侧**限速，或换一版带 iproute2 的固件。
"""

import argparse
import json
import sys
import time
import urllib.error
import urllib.request


def fetch_status(host: str, port: int, timeout: float = 3.0):
    """取一次 /api/webrtc/status。

    Returns: dict 或 None（失败时）
    """
    url = f"http://{host}:{port}/api/webrtc/status"

    try:
        with urllib.request.urlopen(url, timeout=timeout) as resp:
            return json.loads(resp.read().decode("utf-8", "replace"))
    except (urllib.error.URLError, OSError, ValueError) as exc:
        print(f"\n[!] 取状态失败：{exc}", file=sys.stderr)
        return None


def extract(doc):
    """从 status JSON 里抽出我们要的字段。

    ⚠️ 多会话（multi）模式下，`stats` 里是**所有会话的聚合**：
       · 累加型字段是求和
       · 瞬态字段（bps/recv/loss/state/pq）是 min/max —— 见
         webrtc_server.c 里的说明（绝不能把两个码率相加）
    """
    st = doc.get("stats") or {}
    return {
        "clients": doc.get("clients", 0),
        "state": st.get("gcc_state", -1),
        "bps": st.get("gcc_bps", 0),
        "recv": st.get("gcc_recv_bps", 0),
        "loss": st.get("gcc_loss_permille", 0),
        "twcc": st.get("twcc_feedback", 0),
        "ok": st.get("twcc_pkts_ok", 0),
        "lost": st.get("twcc_pkts_lost", 0),
        "bad": st.get("twcc_bad", 0),
        "hist": st.get("send_hist_miss", 0),
        "pdropped": st.get("pacer_dropped", 0),
        "pq": st.get("pacer_queue", 0),
        "chg": st.get("gcc_bps_changes", 0),
        "over": st.get("gcc_over", 0),
        "under": st.get("gcc_under", 0),
        "frames": st.get("frames_sent", 0),
        "pkts": st.get("packets_sent", 0),
    }


STATE_NAME = {0: "inc", 1: "DEC", 2: "hold", -1: "??"}


def main():
    ap = argparse.ArgumentParser(
        description="关卡 9 拥塞控制上板观测器",
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument("--host", default="192.168.0.158", help="板子 IP")
    ap.add_argument("--port", type=int, default=8000, help="HTTP 端口")
    ap.add_argument("--interval", type=float, default=0.5, help="轮询间隔（秒）")
    ap.add_argument("--duration", type=float, default=0.0,
                    help="总时长（秒），0 = 一直跑（Ctrl-C 停）")
    ap.add_argument("--brief", action="store_true", help="只打关键列")
    args = ap.parse_args()

    # ---- 表头 ----
    if args.brief:
        hdr = f"{'t':>7} {'st':>4} {'bps':>7} {'recv':>7} {'loss':>5} " \
              f"{'twcc':>6} {'hist':>6} {'pq':>4} {'chg':>5}"
    else:
        hdr = (f"{'t':>7} {'cli':>3} {'st':>4} {'bps':>7} {'recv':>7} "
               f"{'loss':>5} {'twcc':>6} {'ok':>7} {'lost':>6} {'bad':>4} "
               f"{'hist':>6} {'pdrop':>6} {'pq':>4} {'chg':>5} {'over':>5} "
               f"{'under':>5}")

    print("=" * len(hdr))
    print("  关卡 9 拥塞控制（GCC）上板观测器")
    print(f"  目标：http://{args.host}:{args.port}/api/webrtc/status")
    print(f"  间隔：{args.interval}s   时长："
          f"{'不限' if args.duration <= 0 else f'{args.duration}s'}")
    print("=" * len(hdr))
    print("  ★ 先看 twcc 是否增长；twcc=0 说明浏览器没发反馈（SDP 协商问题）")
    print("=" * len(hdr))
    print(hdr)
    print("-" * len(hdr))

    t0 = time.monotonic()
    first = None
    last_twcc = 0
    stalls = 0

    try:
        while True:
            now = time.monotonic()
            elapsed = now - t0

            if args.duration > 0 and elapsed > args.duration:
                break

            doc = fetch_status(args.host, args.port)
            if doc is None:
                time.sleep(args.interval)
                continue

            d = extract(doc)

            if first is None:
                first = d

            # ---- 判断 twcc 是否停滞（连续 N 次不动 → 提示）----
            if d["twcc"] == last_twcc and d["twcc"] > 0:
                stalls += 1
            else:
                stalls = 0
            last_twcc = d["twcc"]

            st = STATE_NAME.get(d["state"], "??")

            if args.brief:
                print(f"{elapsed:7.1f} {st:>4} {d['bps'] // 1000:7d} "
                      f"{d['recv'] // 1000:7d} {d['loss']:5d} {d['twcc']:6d} "
                      f"{d['hist']:6d} {d['pq']:4d} {d['chg']:5d}")
            else:
                print(f"{elapsed:7.1f} {d['clients']:3d} {st:>4} "
                      f"{d['bps'] // 1000:7d} {d['recv'] // 1000:7d} "
                      f"{d['loss']:5d} {d['twcc']:6d} {d['ok']:7d} "
                      f"{d['lost']:6d} {d['bad']:4d} {d['hist']:6d} "
                      f"{d['pdropped']:6d} {d['pq']:4d} {d['chg']:5d} "
                      f"{d['over']:5d} {d['under']:5d}")

            # ---- 每 10 秒给一次诊断 ----
            if int(elapsed) > 0 and int(elapsed) % 10 == 0 and \
                    abs(elapsed - round(elapsed)) < args.interval:
                problems = []

                if 0 == d["twcc"]:
                    problems.append(
                        "twcc=0 → 浏览器没发 TWCC（查 SDP 协商："
                        "需要 rtcp-fb:transport-cc + extmap 两者都有）")
                elif stalls > 10:
                    problems.append("twcc 停滞 → 反馈中断（客户端停了？）")

                if d["twcc"] > 0 and d["recv"] == 0:
                    problems.append(
                        "recv=0 但有反馈 → 发送记录表全未命中（hist 在涨？）")

                if d["bps"] > 0 and d["recv"] > 0 and \
                        d["recv"] < d["bps"] // 5:
                    problems.append(
                        f"recv({d['recv'] // 1000}k) 远低于 bps"
                        f"({d['bps'] // 1000}k) → 查 hist 是否在快速涨")

                if d["state"] == 0 and d["bps"] >= 7900000:
                    problems.append(
                        "bps 顶到上限且一直是 increase → 收不到拥塞信号")

                if d["bad"] > 0:
                    problems.append(f"twcc_bad={d['bad']} → 反馈解析失败")

                if problems:
                    print("  " + "-" * (len(hdr) - 4))
                    for p in problems:
                        print(f"  \033[33m诊断\033[0m {p}")
                    print("  " + "-" * (len(hdr) - 4))

            time.sleep(args.interval)

    except KeyboardInterrupt:
        print("\n（被 Ctrl-C 中断）")

    # ---- 总结 ----
    print("-" * len(hdr))
    print("  统计小结（相对最后一次读数）")

    doc = fetch_status(args.host, args.port)
    if doc is not None and first is not None:
        d = extract(doc)
        print(f"    twcc 反馈包      : {first['twcc']} → {d['twcc']} "
              f"(+{d['twcc'] - first['twcc']})")
        print(f"    确认收到/丢失    : {d['ok']} / {d['lost']}")
        print(f"    码率变更次数     : {first['chg']} → {d['chg']} "
              f"(+{d['chg'] - first['chg']})")
        print(f"    过载/低载判定    : {d['over']} / {d['under']}")
        print(f"    记录表未命中     : {d['hist']}")
        print(f"    pacer 丢弃/队列  : {d['pdropped']} / {d['pq']}")
        print(f"    当前码率/接收码率: {d['bps'] // 1000} / "
              f"{d['recv'] // 1000} kbps")

        print()
        if 0 == d["twcc"]:
            print("  \033[31m结论：TWCC 反馈通路【不通】—— 拥塞控制无法工作\033[0m")
            print("       优先查：板子日志里 'transport-cc' 相关的行")
        elif d["chg"] == 0:
            print("  \033[33m结论：反馈通了但码率从未变更\033[0m")
            print("       （可能是网络太稳，GCC 一直在 increase/上限；")
            print("         或 fn_apply_bitrate 未接线）")
        else:
            print("  \033[32m结论：TWCC 反馈通路 + 码率调整【都在工作】✅\033[0m")

    return 0


if __name__ == "__main__":
    sys.exit(main())
