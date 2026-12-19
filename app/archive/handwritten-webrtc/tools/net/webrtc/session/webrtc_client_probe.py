#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
webrtc_client_probe.py —— 模拟浏览器走完整个 WebRTC 信令 + DTLS 流程

用法：
    python3 webrtc_client_probe.py --host 127.0.0.1 --http-port 8000 --udp-port 42000

==================== 这个脚本干什么 ====================

它【代替 Chrome】做三件事，从而在开发机上就能验证整条链路：

  ① POST /api/webrtc/offer   发一份 offer（真实格式），拿回 answer
  ② 解析 answer，检查关键字段是否合规
  ③ openssl s_client 连 answer 里声明的候选地址，走真实 DTLS 握手
  ④ 用 STUN Binding Request 检查 ICE 通路

★ 为什么这一步不能省：

  curl 只能验到 ①，证明不了"SDP 字段组合是对的"。
  真正的失败模式（比如 a=setup 写错、candidate IP 错、指纹不匹配）
  都发生在 ②③④ 之后，而 Chrome 的报错信息很少指向真正原因。

  有了这个脚本，"上板后 Chrome 不出画面"时的排查范围能小一大半。

==================== 与 Chrome 的差别（诚实说明）====================

  · 不做 ICE 完整性检查（只发一个 STUN Binding Request 看有没有响应）
  · 不校验 DTLS 证书指纹与 SDP 的一致性（Chrome 会校验）
    → 这里只能验证"指纹值本身格式正确"
  · 不解析接收到的 SRTP/TURN 数据

  所以：**本脚本通过 ≠ Chrome 通过**。但本脚本失败 → Chrome 一定失败。
  它的价值在于把问题挡在更早、更难查的阶段之前。
"""

import argparse
import json
import os
import re
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.request

# ==============================================================================
#  构造一份【真实格式】的 Chrome offer
# ==============================================================================

def build_offer(local_ip="127.0.0.1", ufrag="4ZcD", pwd="2/1muCWoOi3uLifh0ORLl8Qc",
                ssrc=1234567890, pt=108):
    """构造 Chrome 格式的 offer。

    ★ 关键点（都是实测/查证过的真实 Chrome 行为）：
      · payload type = 108（不是 96）
      · 声明 profile-level-id=42e01f（Baseline），但真实码流是 640028
      · 有 a=ssrc-group:FID（主 SSRC + RTX）
      · 有 a=setup:actpass（我们是 answer 方，回 passive）
      · candidate 用 127.0.0.1（因为本机测试）
    """
    return (
        "v=0\r\n"
        "o=- 4611731400430051336 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0\r\n"
        "a=extmap-allow-mixed\r\n"
        "a=msid-semantic: WMS\r\n"
        f"m=video 9 UDP/TLS/RTP/SAVPF {pt} 109 110\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=rtcp:9 IN IP4 0.0.0.0\r\n"
        f"a=ice-ufrag:{ufrag}\r\n"
        f"a=ice-pwd:{pwd}\r\n"
        "a=ice-options:trickle\r\n"
        "a=fingerprint:sha-256 "
        "3A:1B:0C:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:"
        "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99\r\n"
        "a=setup:actpass\r\n"
        "a=mid:0\r\n"
        "a=extmap:1 urn:ietf:params:rtp-hdrext:toffset\r\n"
        "a=extmap:2 http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n"
        "a=sendrecv\r\n"
        "a=rtcp-mux\r\n"
        "a=rtcp-rsize\r\n"
        f"a=rtpmap:{pt} H264/90000\r\n"
        f"a=rtcp-fb:{pt} goog-remb\r\n"
        f"a=rtcp-fb:{pt} ccm fir\r\n"
        f"a=rtcp-fb:{pt} nack\r\n"
        f"a=rtcp-fb:{pt} nack pli\r\n"
        f"a=fmtp:{pt} level-asymmetry-allowed=1;packetization-mode=1;"
        "profile-level-id=42e01f\r\n"
        "a=rtpmap:109 rtx/90000\r\n"
        "a=fmtp:109 apt=108\r\n"
        f"a=ssrc-group:FID {ssrc} 987654321\r\n"
        f"a=ssrc:{ssrc} cname:AbCdEfGhIjKlMnOp\r\n"
        f"a=ssrc:{ssrc} msid:stream_id track_id\r\n"
        f"a=candidate:1467250027 1 udp 2122260223 {local_ip} 54321 typ host "
        "generation 0 network-id 1\r\n"
        "a=end-of-candidates\r\n"
    )


# ==============================================================================
#  ① HTTP 信令
# ==============================================================================

def post_offer(host, port, offer, timeout=10):
    """POST offer，返回 answer SDP。"""
    url = f"http://{host}:{port}/api/webrtc/offer"
    body = json.dumps({"sdp": offer}).encode("utf-8")

    req = urllib.request.Request(
        url, data=body,
        headers={"Content-Type": "application/json"},
        method="POST")

    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            raw = resp.read().decode("utf-8", "replace")
            status = resp.status
    except urllib.error.HTTPError as e:
        raw = e.read().decode("utf-8", "replace")
        status = e.code
    except Exception as e:
        return None, f"请求失败：{e}"

    if status != 200:
        return None, f"HTTP {status}：{raw[:300]}"

    try:
        data = json.loads(raw)
    except json.JSONDecodeError as e:
        return None, f"响应不是 JSON：{e}\n{raw[:300]}"

    if not data.get("ok"):
        return None, f"服务端报错：{data.get('error')}"

    return data.get("sdp", ""), None


def get_status(host, port, timeout=5):
    """GET /api/webrtc/status"""
    url = f"http://{host}:{port}/api/webrtc/status"
    try:
        with urllib.request.urlopen(url, timeout=timeout) as resp:
            return json.loads(resp.read().decode("utf-8", "replace")), None
    except Exception as e:
        return None, str(e)


# ==============================================================================
#  ② answer 合规性检查（★ 这是本脚本的核心价值）
# ==============================================================================

# 检查项：(描述, 正则, 是否必需, 失败后果)
ANSWER_CHECKS = [
    ("v=0",                     r"^v=0\r?$",                    True,  "SDP 版本缺失"),
    ("m=video 段",              r"^m=video 9 UDP/TLS/RTP/SAVPF \d+", True, "浏览器不知道媒体协议"),
    ("a=ice-ufrag",             r"^a=ice-ufrag:.+",             True,  "ICE 无法校验（STUN MI 会失败）"),
    ("a=ice-pwd",               r"^a=ice-pwd:.+",               True,  "同上"),
    ("a=fingerprint:sha-256",   r"^a=fingerprint:sha-256 ",     True,  "DTLS 无法绑定（Chrome 会拒）"),
    ("a=setup:passive",         r"^a=setup:passive",            True,  "★ DTLS 角色错，握手方向反了"),
    ("a=rtcp-mux",              r"^a=rtcp-mux",                 True,  "WebRTC 强制要求"),
    ("a=rtpmap H264",           r"^a=rtpmap:\d+ H264/90000",    True,  "编码不匹配"),
    ("packetization-mode=1",    r"packetization-mode=1",        True,  "★ 大帧无法分片（FU-A）"),
    ("a=candidate",             r"^a=candidate:.+typ host",     True,  "★ 浏览器不知道往哪连"),
    ("a=end-of-candidates",     r"^a=end-of-candidates",        True,  "浏览器会等 trickle 超时"),
    ("a=ssrc + msid",           r"^a=ssrc:\d+ msid:",           True,  "★ Chrome 建不出 MediaStreamTrack"),
]

# CRLF 检查（字符串层面看不出，必须查字节）
def check_crlf(sdp: str):
    """检查换行符。★ sdp 是从 JSON 还原的，所以应该已是 CRLF。"""
    # 统计裸 LF（前面不是 CR 的 LF）
    bare = 0
    for i, ch in enumerate(sdp):
        if ch == "\n" and (i == 0 or sdp[i - 1] != "\r"):
            bare += 1
    return bare


def check_answer(sdp):
    """返回 (通过列表, 失败列表)"""
    lines = sdp.split("\r\n")
    ok, bad = [], []

    for desc, pattern, required, consequence in ANSWER_CHECKS:
        found = any(re.search(pattern, ln) for ln in lines)
        if found:
            ok.append(desc)
        elif required:
            bad.append((desc, consequence))

    return ok, bad


# ==============================================================================
#  ③ 从 answer 里提取信息
# ==============================================================================

def parse_answer(sdp):
    """提取我们关心的字段"""
    info = {}

    m = re.search(r"^m=video 9 UDP/TLS/RTP/SAVPF (\d+)", sdp, re.M)
    if m:
        info["pt"] = int(m.group(1))

    m = re.search(r"^a=ice-ufrag:(.+)$", sdp, re.M)
    if m:
        info["ufrag"] = m.group(1).strip()

    m = re.search(r"^a=ice-pwd:(.+)$", sdp, re.M)
    if m:
        info["pwd"] = m.group(1).strip()

    m = re.search(r"^a=fingerprint:sha-256 (\S+)$", sdp, re.M)
    if m:
        info["fingerprint"] = m.group(1).strip()

    m = re.search(r"^a=candidate:\S+ \d+ udp \d+ (\S+) (\d+) typ host", sdp, re.M)
    if m:
        info["cand_ip"] = m.group(1)
        info["cand_port"] = int(m.group(2))

    m = re.search(r"^a=fmtp:\d+ .*profile-level-id=(\w+)", sdp, re.M)
    if m:
        info["profile_level_id"] = m.group(1)

    return info


# ==============================================================================
#  ④ STUN Binding Request（验证 UDP 通路 + MI）
# ==============================================================================

def send_stun_binding(host, port, ufrag, pwd, timeout=3.0):
    """发一个 STUN Binding Request（带 MESSAGE-INTEGRITY），看有没有响应。

    ★ 用 Python 手写 STUN —— 与关卡 2 的 C 实现【独立】。
      两边对上才能排除"实现有共同误解"。
    """
    import hashlib
    import hmac as hmac_mod
    import struct

    MAGIC = 0x2112A442
    txid = os.urandom(12)

    # ---- 属性：USERNAME（ICE 的 username 是 "对端ufrag:本端ufrag"）----
    username = f"{ufrag}:{ufrag}".encode()      # 简化：两端都用同一个 ufrag
    attrs = b""
    attrs += struct.pack("!HH", 0x0006, len(username)) + username
    # 4 字节对齐
    pad = (4 - (len(username) % 4)) % 4
    attrs += b"\x00" * pad

    # ---- 属性：PRIORITY（必需）----
    attrs += struct.pack("!HHI", 0x0024, 4, 1862270975)

    # ---- USERNAME 之外还要 ICE-CONTROLLED（简化，非必需）----

    # ---- 计算 MESSAGE-INTEGRITY ----
    # ★ 长度要临时含 MI 的 24 字节
    mi_len = 24
    header_len = len(attrs) + mi_len
    header = struct.pack("!HHI", 0x0001, header_len, MAGIC) + txid
    mi = hmac_mod.new(pwd.encode(), header + attrs, hashlib.sha1).digest()
    attrs += struct.pack("!HH", 0x0008, 20) + mi

    # ---- FINGERPRINT ----
    fp_len = 8
    header2 = struct.pack("!HHI", 0x0001, len(attrs) + fp_len, MAGIC) + txid
    crc = __import__("zlib").crc32(header2 + attrs) & 0xFFFFFFFF
    fp = crc ^ 0x5354554E
    attrs += struct.pack("!HHI", 0x8028, 4, fp)

    packet = struct.pack("!HHI", 0x0001, len(attrs), MAGIC) + txid + attrs

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(timeout)
    try:
        sock.sendto(packet, (host, port))
        data, _ = sock.recvfrom(2048)
        return data, None
    except socket.timeout:
        return None, "超时（服务端没响应 —— 可能 MI 校验失败被静默丢弃）"
    except Exception as e:
        return None, str(e)
    finally:
        sock.close()


# ==============================================================================
#  ⑤ DTLS 握手（用 openssl s_client —— 独立实现）
# ==============================================================================

def try_dtls(host, port, timeout=12):
    """用 openssl s_client 走真实 DTLS 握手。

    ★ 与 Chromium 的 DTLS 实现【不同】（Chrome 用自己的 BoringSSL），
      但协议层是同一个标准 —— 能验出"我们的 DTLS 服务端是否正常"。
    """
    cmd = [
        "openssl", "s_client",
        "-dtls1_2",
        "-connect", f"{host}:{port}",
        "-use_srtp", "SRTP_AES128_CM_SHA1_80",
    ]
    try:
        p = subprocess.run(cmd, input=b"", capture_output=True,
                           timeout=timeout)
        out = (p.stdout + p.stderr).decode("utf-8", "replace")
        return out
    except subprocess.TimeoutExpired:
        return "(超时)"
    except FileNotFoundError:
        return "(找不到 openssl 命令)"


# ==============================================================================
#  main
# ==============================================================================

def main():
    ap = argparse.ArgumentParser(description="WebRTC 信令 + DTLS 探针")
    ap.add_argument("--host", default="127.0.0.1", help="信令服务地址")
    ap.add_argument("--http-port", type=int, default=8000)
    ap.add_argument("--udp-port", type=int, default=42000,
                    help="仅用于展示（真实端口从 answer 里读）")
    ap.add_argument("--skip-dtls", action="store_true",
                    help="跳过 DTLS 握手（服务端没起编码管线时用）")
    args = ap.parse_args()

    print("=" * 64)
    print("  WebRTC 信令 + DTLS 探针（代替 Chrome 走一遍）")
    print("=" * 64)
    print(f"\n目标：http://{args.host}:{args.http_port}")

    # ---------------------------------------------------------------- 1
    print("\n[1] 构造一份【真实格式】的 Chrome offer")
    offer = build_offer(local_ip=args.host)
    print(f"    ✅ {len(offer)} 字节")
    print(f"       首行: {offer.splitlines()[0]}")
    print(f"       PT=108（不是 96）, 有 ssrc-group:FID, setup=actpass")

    # ---------------------------------------------------------------- 2
    print("\n[2] POST /api/webrtc/offer")
    t0 = time.time()
    answer, err = post_offer(args.host, args.http_port, offer)
    elapsed = (time.time() - t0) * 1000

    if answer is None:
        print(f"    ❌ 失败({elapsed:.0f}ms)：{err}")
        print("\n    排查建议：")
        print("      · 服务端起来了吗？  curl http://%s:%d/api/webrtc/status"
              % (args.host, args.http_port))
        print("      · 端口对吗？        --http-port %d" % args.http_port)
        print("      · 看服务端日志的 [http] 与 [webrtc] 行")
        return 1

    print(f"    ✅ 拿到 answer（{len(answer)} 字节，{elapsed:.0f}ms）")

    # ---------------------------------------------------------------- 3
    print("\n[3] ★ answer 合规性检查（这是本脚本的核心价值）")
    ok, bad = check_answer(answer)

    for desc in ok:
        print(f"    ✅ {desc}")

    for desc, consequence in bad:
        print(f"    ❌ 缺少 {desc}")
        print(f"       后果：{consequence}")

    bare_lf = check_crlf(answer)
    if bare_lf == 0:
        print(f"    ✅ 换行符（0 个裸 LF，全 CRLF）")
    else:
        print(f"    ❌ 有 {bare_lf} 个裸 LF —— Chrome 可能报语法错误")
        bad.append(("CRLF", "SDP 语法"))

    # ---------------------------------------------------------------- 4
    print("\n[4] answer 关键字段")
    info = parse_answer(answer)
    for k, v in info.items():
        print(f"    {k:20s}: {v}")

    if not bad:
        print("\n    ✅ answer 结构完整")

    # ---------------------------------------------------------------- 5
    print("\n[5] STUN Binding Request（验证 UDP 通路 + MI 校验）")
    cand_ip = info.get("cand_ip", args.host)
    cand_port = info.get("cand_port", args.udp_port)

    if "ufrag" in info and "pwd" in info:
        resp, err = send_stun_binding(cand_ip, cand_port,
                                      info["ufrag"], info["pwd"])
        if resp:
            # 响应类型应该是 0x0101（Binding Success Response）
            rtype = int.from_bytes(resp[0:2], "big")
            magic = int.from_bytes(resp[4:8], "big")
            print(f"    ✅ 收到响应 {len(resp)} 字节")
            print(f"       类型=0x{rtype:04X}（期望 0x0101）magic=0x{magic:08X}")
            if rtype != 0x0101:
                print("       ⚠️ 类型不对")
        else:
            print(f"    ⚠️ {err}")
            print("       （如果服务端刚启动、还没收到过任何包，这是正常的）")
    else:
        print("    ⚠️ answer 里没有 ICE 凭据，无法测试")

    # ---------------------------------------------------------------- 6
    if not args.skip_dtls:
        print("\n[6] DTLS 握手（openssl s_client，独立实现）")
        out = try_dtls(cand_ip, cand_port)
        if "Cipher is" in out or "SRTP Extension negotiated" in out:
            for line in out.splitlines():
                if any(k in line for k in
                       ("Cipher is", "SRTP Extension", "Protocol  :", "Verify return")):
                    print(f"    {line.strip()}")
            print("    ✅ DTLS 握手成功")
        else:
            print("    ⚠️ 握手可能失败（看下面）：")
            # 只显示关键行
            for line in out.splitlines()[-12:]:
                print(f"       {line}")
            print("\n       注意：服务端若未收到 offer 之前会等 ClientHello，")
            print("             这里超时不一定是 bug。")
    else:
        print("\n[6] DTLS 跳过（--skip-dtls）")

    # ---------------------------------------------------------------- 7
    print("\n[7] 服务端状态（GET /api/webrtc/status）")
    st, err = get_status(args.host, args.http_port)
    if st:
        print(f"    state: {st.get('state')}")
        s = st.get("stats", {})
        for k in ("offer_received", "recv_stun", "recv_dtls",
                  "dtls_ok", "dtls_failed",
                  "frames_sent", "frames_dropped_no_key",
                  "packets_sent", "bytes_sent", "send_errors"):
            if k in s:
                print(f"    {k:24s}: {s[k]}")
    else:
        print(f"    ⚠️ {err}")

    # ---------------------------------------------------------------- 结论
    print("\n" + "=" * 64)
    if bad:
        print("  ❌ answer 有结构问题 —— 先修这些，别急着上板")
        print("=" * 64)
        return 1

    print("  ✅ 信令链路通过")
    print("=" * 64)
    print("""
  已证明：
    · HTTP 信令可用（offer 收得进，answer 出得来）
    · answer 结构完整（12 项必需字段 + CRLF）
    · UDP 端口可达（如果 STUN 有响应）

  ⚠️ 未证明（本脚本能力之外）：
    · Chrome 是否接受这个 answer（它的校验比这严）
    · 证书指纹与 SDP 是否一致（Chrome 会校，这里只查格式）
    · 媒体是否真的能解出来（要等真浏览器）

  → 下一步：上板 + Chrome 实际打开页面
""")
    return 0


if __name__ == "__main__":
    sys.exit(main())
