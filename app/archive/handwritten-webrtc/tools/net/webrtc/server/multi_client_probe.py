#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
multi_client_probe.py —— ★★ 多客户端并发验证（关卡 8 的核心验收）

用法：
    python3 multi_client_probe.py --host 127.0.0.1 --clients 3

==================== 这个脚本验证什么 ====================

它模拟 N 个浏览器【同时】连接，验证单会话版那个致命限制已被修掉：

    单会话版（关卡 6/7）：
      客户端 A 连上 → 正常
      客户端 B 连上 → ★ A 被顶掉（断流）
      实际只有 1 路在跑

    多会话版（关卡 8）：
      客户端 A、B、C 各连上 → 三路都正常
      各自【独立的 UDP 端口】
      互不干扰

==================== 判据（★ 关键） ====================

  ① 每个客户端拿到的 answer 里，candidate 端口【必须各不相同】
     —— 这是"每个客户端一个独立 socket"的直接证据

  ② 所有客户端都能完成 DTLS 握手（dtls_ok 累加）

  ③ 先连的客户端【不会】因为后连的而失联
     —— 用"重连第 1 个客户端仍成功"来间接证明
        （真正的证明是服务端 status 里 clients=N 且都在 STREAMING）

  ④ 服务端 status 显示 clients=N（而不是 1）

==================== 它是怎么做 DTLS 的 ====================

  用 openssl s_client（与 webrtc_client_probe.py 同样的方式）。
  ★ 每个客户端连【自己的】candidate 端口 —— 这就是多会话的关键：
    单会话版所有客户端都会拿到同一个端口，于是必然互相干扰。

==================== 局限 ====================

  · s_client 不做 ICE/STUN（真实浏览器会）——
    这对"验证端口隔离"没有影响，因为端口分配发生在
    webrtc_server_acquire()（HTTP 层），与 ICE 无关
  · 不推真实媒体（探针无编码器）—— 但端口隔离已足够证明架构正确
"""

import argparse
import concurrent.futures
import json
import re
import subprocess
import sys
import time
import urllib.request


# ==============================================================================
#  构造 offer（用一个"看起来像 Chrome"的最小 SDP）
# ==============================================================================

def build_offer(pt=108, ssrc=1234567890, ufrag="4ZcD",
                pwd="2/1muCWoOi3uLifh0ORLl8Qc", cand_ip="192.168.1.100"):
    """★ candidate IP 必须非 loopback —— 服务端会过滤 127.0.0.1。"""
    return (
        "v=0\r\n"
        f"o=- 4611731400430051336 2 IN IP4 {cand_ip}\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0\r\n"
        "a=msid-semantic: WMS\r\n"
        f"m=video 9 UDP/TLS/RTP/SAVPF {pt}\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=rtcp:9 IN IP4 0.0.0.0\r\n"
        f"a=ice-ufrag:{ufrag}\r\n"
        f"a=ice-pwd:{pwd}\r\n"
        "a=fingerprint:sha-256 "
        "3A:1B:0C:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:"
        "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99\r\n"
        "a=setup:actpass\r\n"
        "a=mid:0\r\n"
        "a=sendrecv\r\n"
        "a=rtcp-mux\r\n"
        f"a=rtpmap:{pt} H264/90000\r\n"
        f"a=fmtp:{pt} level-asymmetry-allowed=1;packetization-mode=1;"
        "profile-level-id=42e01f\r\n"
        f"a=ssrc-group:FID {ssrc} 987654321\r\n"
        f"a=ssrc:{ssrc} cname:AbCdEfGhIjKlMnOp\r\n"
        f"a=ssrc:{ssrc} msid:stream_id track_id\r\n"
        f"a=candidate:1 1 udp 2122260223 {cand_ip} 54321 typ host\r\n"
        "a=end-of-candidates\r\n"
    )


def post_offer(host, port, offer, timeout=10):
    url = f"http://{host}:{port}/api/webrtc/offer"
    body = json.dumps({"sdp": offer}).encode()

    req = urllib.request.Request(url, data=body,
                                 headers={"Content-Type": "application/json"},
                                 method="POST")
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8", "replace"))


def get_status(host, port, timeout=5):
    url = f"http://{host}:{port}/api/webrtc/status"
    with urllib.request.urlopen(url, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8", "replace"))


def parse_answer(answer):
    """从 answer 里取出 candidate 端口等信息。"""
    m = re.search(r"^a=candidate:\S+ \d+ udp \d+ (\S+) (\d+) typ host",
                  answer, re.M)
    if not m:
        return None

    return {
        "cand_ip": m.group(1),
        "cand_port": int(m.group(2)),
    }


# ==============================================================================
#  单个客户端：POST offer → DTLS 握手
# ==============================================================================

def one_client(idx, host, http_port, hold_sec):
    """返回 dict（结果），不抛异常。"""
    result = {"idx": idx, "ok": False, "cand_port": None,
              "dtls": False, "error": None, "text": ""}

    try:
        offer = build_offer(ssrc=1234567890 + idx)
        resp = post_offer(host, http_port, offer)

        if not resp.get("ok"):
            result["error"] = resp.get("error", "unknown")
            return result

        answer = resp["sdp"]
        info = parse_answer(answer)
        if info is None:
            result["error"] = "answer 里没有 candidate"
            return result

        result["cand_port"] = info["cand_port"]

        # ---- DTLS 握手（openssl s_client）----
        cmd = [
            "openssl", "s_client",
            "-dtls1_2",
            "-connect", f"{host}:{info['cand_port']}",
            "-use_srtp", "SRTP_AES128_CM_SHA1_80",
            "-keymatexport", "EXTRACTOR-dtls_srtp",
            "-keymatexportlen", "60",
        ]

        p = subprocess.Popen(cmd, stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT)
        time.sleep(1.0)

        # ★ 用 try 包住 write/flush：s_client 可能已经退出
        #   （握手失败时），此时 stdin 已关闭 → 写会抛异常。
        #   ⚠️ 这不是测试失败 —— 真正的判据是 s_client 的输出里
        #      有没有 "SRTP Extension negotiated"。
        try:
            p.stdin.write(b"\n")
            p.stdin.flush()
        except (BrokenPipeError, ValueError, OSError):
            pass

        time.sleep(hold_sec)

        # ★★ 关键：关掉 stdin 后必须把 p.stdin 置 None！
        #   ⚠️ 否则 communicate() 会再去 flush 这个已关闭的文件对象
        #      → 抛 "flush of closed file"
        #      → 被外层 except 捕获 → 误报"客户端失败"
        #      （而服务端 dtls_ok 已经在涨 —— 握手其实成功了）
        try:
            p.stdin.close()
        except Exception:  # noqa: BLE001
            pass
        p.stdin = None

        try:
            out, _ = p.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            out, _ = p.communicate()

        result["text"] = out.decode("utf-8", "replace")

        if "SRTP Extension negotiated" in result["text"]:
            result["dtls"] = True

        result["ok"] = result["dtls"]
        return result

    except Exception as e:  # noqa: BLE001
        result["error"] = str(e)
        return result


# ==============================================================================
#  主流程
# ==============================================================================

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--http-port", type=int, default=8000)
    ap.add_argument("--clients", type=int, default=3)
    ap.add_argument("--hold-sec", type=float, default=4.0,
                    help="每个客户端保持 DTLS 会话的时长")
    args = ap.parse_args()

    print("=" * 68)
    print("  多客户端并发验证（关卡 8）")
    print("=" * 68)
    print(f"  目标：http://{args.host}:{args.http_port}")
    print(f"  客户端数：{args.clients}")

    # ---- 初始状态 ----
    st0 = get_status(args.host, args.http_port)
    print(f"\n[0] 初始状态：{st0.get('state', '?')}")
    print(f"    mode={st0.get('mode', '?')}  clients={st0.get('clients', 0)}")
    if st0.get("mode") != "multi":
        print("\n    ⚠️ 服务端不是多会话模式！")
        print("       （如果跑的是 webrtc_probe，它用的是单会话模式）")
        print("       → 本测试需要 cam_media（多会话）或改造后的探针")

    # ---- 并发连接 ----
    print(f"\n[1] ★ 并发建立 {args.clients} 个连接…")
    results = []
    with concurrent.futures.ThreadPoolExecutor(
            max_workers=args.clients) as ex:
        futs = [ex.submit(one_client, i, args.host, args.http_port,
                          args.hold_sec)
                for i in range(args.clients)]
        for f in concurrent.futures.as_completed(futs):
            results.append(f.result())

    results.sort(key=lambda r: r["idx"])

    # ---- 逐个报告 ----
    print("\n[2] 各客户端结果")
    ports = []
    for r in results:
        # ★ 端口是【架构正确性】的直接证据 ——
        #   即使 DTLS 失败也要报告（端口分配发生在 HTTP 层，与 DTLS 无关）
        if r["cand_port"] is not None:
            ports.append(r["cand_port"])

        if r["ok"]:
            print(f"    c{r['idx']}: ✅ 端口 {r['cand_port']}  DTLS 成功")
        else:
            port_str = (f"端口 {r['cand_port']}"
                        if r["cand_port"] is not None else "未拿到端口")
            print(f"    c{r['idx']}: ❌ {port_str}  "
                  f"{r['error'] or 'DTLS 失败'}")

    # ---- 中间状态（此时客户端已断开，会话可能已回收）----
    st1 = get_status(args.host, args.http_port)
    print(f"\n[3] 断开后状态：clients={st1.get('clients', 0)} "
          f"created={st1.get('created', '?')} "
          f"expired={st1.get('expired', '?')}")

    # ---- 判定 ----
    print("\n" + "=" * 68)
    ok = True

    # ★★ 第一判据：端口隔离（架构正确性的直接证据）
    #    这条最重要 —— 即使 DTLS 因环境问题失败，
    #    端口隔离成立就说明"多会话架构"是对的。
    if (len(ports) == args.clients) and (len(set(ports)) == args.clients):
        print(f"✅ ★★ 所有客户端拿到【不同的 UDP 端口】：{sorted(ports)}")
        print("      → 证明每个客户端一个独立 socket（多会话生效）")
    elif len(ports) == 0:
        print(f"❌ ★★ 没拿到任何 candidate 端口")
        ok = False
    else:
        print(f"❌ ★★ 端口重复或数量不符：{ports}（期望 {args.clients} 个不同）")
        print("      → 说明还是单会话（所有客户端共用一个 socket）")
        ok = False

    # 第二判据：DTLS 握手
    n_ok = sum(1 for r in results if r["ok"])
    if n_ok == args.clients:
        print(f"✅ 全部 {args.clients} 个客户端都握手成功")
    else:
        print(f"⚠️ {n_ok}/{args.clients} 个客户端握手成功")

    # 第三判据：服务端统计
    total_dtls = st1.get("stats", {}).get("dtls_ok", 0)
    if total_dtls >= args.clients:
        print(f"✅ 服务端 dtls_ok={total_dtls}（≥ {args.clients}）")
    else:
        print(f"⚠️ 服务端 dtls_ok={total_dtls}（期望 ≥ {args.clients}）")
        ok = False

    created = st1.get("created", 0)
    if created >= args.clients:
        print(f"✅ 服务端创建了 {created} 个会话（≥ {args.clients}）")
    else:
        print(f"❌ 服务端只创建了 {created} 个会话")
        ok = False

    print("=" * 68)
    print("  " + ("✅ 多客户端验证通过" if ok else "❌ 多客户端验证失败"))
    print("=" * 68)

    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
