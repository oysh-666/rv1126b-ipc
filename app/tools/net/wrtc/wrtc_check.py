#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
@file    wrtc_check.py
@brief   设备端 WebRTC 信令回归验证（★ 只验证 SDP 协商层，不做真实媒体连通）

为什么不用浏览器手点：
  浏览器能告诉你"有没有画面"，但不能告诉你 answer 里
  m=video 的 payload type 是多少。而 PT 错的表现恰好是
  "协商成功、track 也收到，但一个包都不出"——
  这类问题在浏览器里只能靠猜。

  ★ 本脚本直接读 answer 文本，逐字段断言。它抓到的第一个问题就是：
    rtph264pay 被设成了 pt=121（offer 里最后一条 H264），
    而 answer 里协商的是 103（第一条）。详见 lib/net/wrtc/wrtc_sdp.h。

用法：
  ./wrtc_check.py                          # 默认 192.168.0.158:8000（自动探测 HTTPS）
  ./wrtc_check.py --host 192.168.0.159
  ./wrtc_check.py --offer docs/webrtc-sdp-抓包/offer.sdp
  ./wrtc_check.py --expect-pt 103          # 显式断言 PT
  ./wrtc_check.py --http                   # 强制明文（板子默认是 HTTPS）

⚠️ 本脚本默认先试 HTTPS —— 板子启用 TLS 后，用 http:// 请求一个 TLS 端口
  得到的是“Empty reply from server”（TCP 通、无响应），看起来像服务挂了，
  实际只是协议不匹配。实测踩过一次，所以现在自动探测。

⚠️ 非 trickle + 回放旧 offer 的限制：
  offer 里的 ICE candidate 与 DTLS fingerprint 是一次性的。回放它能
  正常生成 answer（设备侧不校验这些），但**后续 DTLS 握手必然失败**。
  所以本脚本只能验证"SDP 协商结果"，不能验证"能不能连通"。
  要验证连通性请用浏览器（见 index.html）。
"""

import argparse
import json
import os
import re
import socket
import ssl
import sys
import time
import urllib.error
import urllib.request

G_CHECKS = 0
G_FAILS = 0

# ---- 传输配置（main 里根据 --http / 自动探测设定）----
G_SCHEME = "https"        # "http" / "https"
G_SSL_CTX = None          # 自签证书：不验证

COLOR_OK = "\033[32m"
COLOR_ERR = "\033[31m"
COLOR_HDR = "\033[36m"
COLOR_END = "\033[0m"


def check(cond, msg):
    global G_CHECKS, G_FAILS
    G_CHECKS += 1
    if cond:
        print("    %s✓%s %s" % (COLOR_OK, COLOR_END, msg))
    else:
        print("    %s✗%s %s" % (COLOR_ERR, COLOR_END, msg))
        G_FAILS += 1


def section(title):
    print("\n%s%s%s" % (COLOR_HDR, title, COLOR_END))


# ---------------------------------------------------------------- SDP 解析


def sdp_mline_pt(sdp, media):
    """
    取指定 media 的 m-line 上**第一个** payload type。
    "m=video 9 UDP/TLS/RTP/SAVPF 103" -> 103
    """
    for line in sdp.split("\r\n"):
        if line.startswith("m=%s " % media):
            parts = line.split()
            # parts: ["m=video", "9", "UDP/TLS/RTP/SAVPF", "103", ...]
            if len(parts) >= 4:
                return int(parts[3])
    return None


def sdp_mline_line(sdp, media):
    for line in sdp.split("\r\n"):
        if line.startswith("m=%s " % media):
            return line
    return None


def sdp_count_candidates(sdp):
    return len(re.findall(r"^a=candidate:", sdp, re.MULTILINE))


def sdp_has(sdp, needle):
    return needle in sdp


def first_h264_pt(sdp):
    """
    offer 里**第一条** H264 的 payload type。
    ★ 按 RFC 3264，SDP 的 PT 排列顺序就是发起方的偏好顺序 ——
      第一条才是"对方最想用"的那条，也就是答案应该选的那条。
    """
    for line in sdp.split("\r\n"):
        m = re.match(r"a=rtpmap:(\d+)\s+H264/", line, re.IGNORECASE)
        if m:
            return int(m.group(1))
    return None


def count_h264(sdp):
    return len(re.findall(r"^a=rtpmap:\d+\s+H264/", sdp,
                          re.MULTILINE | re.IGNORECASE))


# ---------------------------------------------------------------- HTTP


def http_post_json(host, port, path, obj, timeout=15):
    url = "%s://%s:%d%s" % (G_SCHEME, host, port, path)
    data = json.dumps(obj).encode()
    req = urllib.request.Request(
        url, data=data,
        headers={"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=timeout,
                                    context=G_SSL_CTX) as r:
            return r.status, r.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode("utf-8", "replace")


def http_get(host, port, path, timeout=8):
    url = "%s://%s:%d%s" % (G_SCHEME, host, port, path)
    req = urllib.request.Request(url)
    try:
        with urllib.request.urlopen(req, timeout=timeout,
                                    context=G_SSL_CTX) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()

def http_get_raw(host, port, raw_path, timeout=8):
    """
    发送**原样**的路径（不让 urllib 重新编码）。
    ★ 验证 `/api/%` 这类非法转义时，urllib 会帮我们把 '%' 转成 '%25'，
      于是服务端看到的是合法路径 —— 测不到目标行为。
      所以这里直接开 socket 发 HTTP/1.1。
    """
    try:
        s = socket.create_connection((host, port), timeout=timeout)
        if G_SCHEME == "https":
            s = G_SSL_CTX.wrap_socket(s, server_hostname=host)
        s.sendall(("GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n"
                   % (raw_path, host)).encode())
        data = b""
        while True:
            chunk = s.recv(4096)
            if not chunk:
                break
            data += chunk
        s.close()
    except (OSError, ssl.SSLError) as e:
        return 0, str(e).encode()

    head = data.split(b"\r\n", 1)[0].decode("latin1", "replace")
    m = re.match(r"HTTP/1\.\d\s+(\d+)", head)
    code = int(m.group(1)) if m else 0
    return code, data


# ---------------------------------------------------------------- 测试项


def test_static(host, port):
    section("① 静态页与证书路由")

    code, body = http_get(host, port, "/")
    check(code == 200, "GET / -> 200（实际 %d）" % code)
    check(b"WebRTC" in body, "首页含 \"WebRTC\" 字样（不是空壳）")

    # /srv.crt 在未启用 HTTPS 时应 404（不是 500）
    code_cert, _ = http_get(host, port, "/srv.crt")
    check(code_cert in (200, 404),
          "GET /srv.crt -> 200 或 404（实际 %d，不能是 5xx）" % code_cert)


def test_path_decode(host, port):
    """
    ★★ 这一组验证 url_decode 的修复。
    修复前：`GET /api/%` 会触发栈越界读（ASan 已证），
            实测表现可能是 500、连接被重置、或偶发段错误。
    修复后：必须稳定返回 400。
    """
    section("② 路径解码（url_decode 回归）")

    for raw in ("/api/%", "/api/%A", "/a%00b", "/api/%zz"):
        code, _ = http_get_raw(host, port, raw)
        check(code == 400,
              "GET %-12s -> 400（实际 %d）" % (raw, code))

    # 合法转义仍要能工作
    code, body = http_get(host, port, "/%69ndex.html")   # %69 = 'i'
    check(code == 200, "GET /%%69ndex.html -> 200（合法转义仍可用，实际 %d）"
          % code)


def test_offer(host, port, offer_path, expect_pt):
    section("③ POST /api/offer：协商结果")

    if not os.path.exists(offer_path):
        check(False, "找不到 offer 夹具：%s" % offer_path)
        return None

    offer = open(offer_path, "r", encoding="utf-8", newline="").read()

    # ---- offer 侧的事实（用于交叉验证）----
    n_h264 = count_h264(offer)
    pt_first = first_h264_pt(offer)
    ml_video = None
    idx = 0
    for line in offer.split("\r\n"):
        if line.startswith("m="):
            if line.startswith("m=video "):
                ml_video = idx
            idx += 1

    print("      offer: video m-line=%s，H264 条数=%d，第一条 PT=%s"
          % (ml_video, n_h264, pt_first))

    t0 = time.time()
    code, body = http_post_json(host, port, "/api/offer",
                               {"sdp": offer, "type": "offer"})
    dt_ms = (time.time() - t0) * 1000.0

    check(code == 200, "POST /api/offer -> 200（实际 %d，耗时 %.0f ms）"
          % (code, dt_ms))
    if code != 200:
        print("      响应体前 300 字节：%r" % body[:300])
        return None

    try:
        ans = json.loads(body)
    except ValueError:
        check(False, "响应不是合法 JSON")
        print("      %r" % body[:200])
        return None

    check(ans.get("type") == "answer", "响应 type == \"answer\"")
    answer = ans.get("sdp") or ""
    check(len(answer) > 100, "answer 长度 > 100（实际 %d 字节）" % len(answer))

    section("④ answer 字段")

    # ---- m=video 与 PT ----
    mline_v = sdp_mline_line(answer, "video")
    check(mline_v is not None, "answer 含 m=video 行")
    if mline_v:
        print("      %s" % mline_v)
    check(sdp_has(answer, "UDP/TLS/RTP/SAVPF"),
          "★ 传输 profile = UDP/TLS/RTP/SAVPF（即 SRTP 在用）")

    pt_ans = sdp_mline_pt(answer, "video")
    print("      answer video PT = %s" % pt_ans)

    # ---- ★★ 核心断言：answer 的 PT 必须等于 offer 的第一条 H264 ----
    check(pt_ans == pt_first,
          "★★ answer 的 video PT(%s) == offer 第一条 H264(%s)"
          % (pt_ans, pt_first))

    if n_h264 > 1:
        last_pt = None
        for line in offer.split("\r\n"):
            m = re.match(r"a=rtpmap:(\d+)\s+H264/", line, re.IGNORECASE)
            if m:
                last_pt = int(m.group(1))
        check(pt_ans != last_pt or n_h264 == 1,
              "★★ PT 不等于 offer 里**最后一条** H264(%s)"
              " —— 修复前正是取到了它" % last_pt)

    # ---- 音频 ----
    mline_a = sdp_mline_line(answer, "audio")
    if mline_a:
        pt_a = sdp_mline_pt(answer, "audio")
        check(pt_a == 111, "audio PT = 111（opus，实际 %s）" % pt_a)
    else:
        print("      （answer 里没有 m=audio —— 可能是 offer 无 audio 段）")

    # ---- ICE / DTLS ----
    n_cand = sdp_count_candidates(answer)
    check(n_cand > 0, "answer 含 candidate（%d 条）" % n_cand)
    check(sdp_has(answer, "a=end-of-candidates"),
          "含 a=end-of-candidates（非 trickle 的完成标志）")
    check(sdp_has(answer, "a=setup:active"),
          "a=setup:active（设备主动发起 DTLS）")
    check(bool(re.search(r"a=fingerprint:sha-256\s+[0-9A-Fa-f:]{90,}",
                         answer)),
          "含完整的 sha-256 fingerprint")
    check(sdp_has(answer, "a=group:BUNDLE"),
          "含 a=group:BUNDLE（音视频共用传输）")

    # ---- H264 参数 ----
    check(sdp_has(answer, "packetization-mode=1"),
          "★ packetization-mode=1（FU-A 分片，1080p 必需）")

    # ---- 排查用：PT 到底被设成了什么（从日志侧无法直接看到）----
    print("\n      ---- answer 全文（去掉 \\r，便于阅读）----")
    for line in answer.replace("\r\n", "\n").split("\n"):
        if line.strip():
            print("      %s" % line)

    return answer


def test_rtsp_still_alive(host):
    """确认 RTSP 没被 WebRTC 的改动影响（同一份码流的两条消费者）"""
    section("⑤ RTSP 侧仍然可用")

    try:
        s = socket.create_connection((host, 554), timeout=5)
        s.sendall(b"OPTIONS rtsp://%s:554/cam/main RTSP/1.0\r\nCSeq: 1\r\n\r\n"
                  % host.encode())
        data = s.recv(2048)
        s.close()
    except OSError as e:
        check(False, "连不上 RTSP: %s" % e)
        return

    check(data.startswith(b"RTSP/1.0 200"),
          "RTSP OPTIONS -> 200（实际 %r）" % data[:24])


# ---------------------------------------------------------------- main


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.0.158")
    ap.add_argument("--port", type=int, default=8000)
    ap.add_argument("--offer",
                    default="/home/oysh/rv1126b-ipc/docs/webrtc-sdp-抓包/offer.sdp")
    ap.add_argument("--expect-pt", type=int, default=None,
                    help="显式断言 answer 的 video PT（不给则自动从 offer 推）")
    ap.add_argument("--skip-rtsp", action="store_true")
    ap.add_argument("--http", action="store_true",
                    help="强制明文 HTTP（默认自动探测，板子一般是 HTTPS）")
    opt = ap.parse_args()

    global G_SCHEME, G_SSL_CTX
    G_SSL_CTX = ssl.create_default_context()
    G_SSL_CTX.check_hostname = False
    G_SSL_CTX.verify_mode = ssl.CERT_NONE      # 自签证书

    if opt.http:
        G_SCHEME = "http"
    else:
        # ★ 自动探测：先用 HTTPS 试一次
        try:
            s = socket.create_connection((opt.host, opt.port), timeout=5)
            s = G_SSL_CTX.wrap_socket(s, server_hostname=opt.host)
            s.close()
            G_SCHEME = "https"
        except (OSError, ssl.SSLError):
            G_SCHEME = "http"

    print("\n" + "=" * 64)
    print("  WebRTC 信令回归验证  %s://%s:%d"
          % (G_SCHEME, opt.host, opt.port))
    print("=" * 64)

    test_static(opt.host, opt.port)
    test_path_decode(opt.host, opt.port)

    ans = test_offer(opt.host, opt.port, opt.offer, opt.expect_pt)
    if ans is not None and opt.expect_pt is not None:
        section("⑤ 显式 PT 断言")
        pt = sdp_mline_pt(ans, "video")
        check(pt == opt.expect_pt,
              "answer video PT == %d（实际 %s）" % (opt.expect_pt, pt))

    if not opt.skip_rtsp:
        test_rtsp_still_alive(opt.host)

    print("\n" + "-" * 64)
    if G_FAILS == 0:
        print("  %s全部通过：%d 项检查%s" % (COLOR_OK, G_CHECKS, COLOR_END))
    else:
        print("  %s失败 %d / %d 项%s" % (COLOR_ERR, G_FAILS, G_CHECKS,
                                        COLOR_END))
    print("-" * 64 + "\n")

    return 0 if G_FAILS == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
