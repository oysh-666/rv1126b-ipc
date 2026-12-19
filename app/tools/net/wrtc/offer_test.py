#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
在 **HTTPS** 信令接口上做一次真实的 SDP 交换测试。

为什么要这个：
    TLS 插进了原本的裸 send/recv 路径（见 wrtc_http.c 的 conn_send/conn_recv），
    光用 curl 拉首页只能证明"能读小响应"，
    **证明不了** "大 body 的 POST + 大 answer 的响应" 这条路没被 TLS 层搞坏。

    iPhone 的核心诉求是开麦 ⇒ offer 里必须有 audio m-line，
    所以要构造 audio=0 / video=1 的 offer（与前端 index.html 的顺序一致），
    看板子能不能两边都协商出 answer。

用法：
    python3 tools/net/wrtc/offer_test.py [IP] [端口]
    默认 192.168.0.158:8000
"""

import json
import socket
import ssl
import sys

# ★ 只当模板用：指纹/ice 参数是假的，DTLS 不会真的建起来。
#   我们要验证的是 "SDP 协商标 + TLS 传输" 这两件事，不是媒体面。
SDP_TEMPLATE = """v=0
o=- 4611731400430051336 2 IN IP4 127.0.0.1
s=-
t=0 0
a=group:BUNDLE 0 1
a=extmap-allow-mixed
a=msid-semantic: WMS

m=audio 9 UDP/TLS/RTP/SAVPF 111
c=IN IP4 0.0.0.0
a=rtcp:9 IN IP4 0.0.0.0
a=ice-ufrag:4ZcD
a=ice-pwd:2/1muCWoOi3uLifh0ORLl8Qc
a=ice-options:trickle
a=fingerprint:sha-256 3A:1B:0C:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99
a=setup:actpass
a=mid:0
a=extmap:1 urn:ietf:params:rtp-hdrext:ssrc-audio-level
a=sendrecv
a=rtcp-mux
a=rtpmap:111 opus/48000/2
a=rtcp-fb:111 transport-cc
a=fmtp:111 minptime=10;useinbandfec=1
a=ssrc:1234 cname:AbCdEfGhIjKlMnOp
a=ssrc:1234 msid:stream_id track_id

m=video 9 UDP/TLS/RTP/SAVPF 108
c=IN IP4 0.0.0.0
a=rtcp:9 IN IP4 0.0.0.0
a=ice-ufrag:4ZcD
a=ice-pwd:2/1muCWoOi3uLifh0ORLl8Qc
a=ice-options:trickle
a=fingerprint:sha-256 3A:1B:0C:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99
a=setup:actpass
a=mid:1
a=extmap:2 http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time
a=recvonly
a=rtcp-mux
a=rtcp-rsize
a=rtpmap:108 H264/90000
a=rtcp-fb:108 goog-remb
a=rtcp-fb:108 transport-cc
a=rtcp-fb:108 ccm fir
a=rtcp-fb:108 nack
a=rtcp-fb:108 nack pli
a=fmtp:108 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f

a=candidate:1467250027 1 udp 2122260223 192.168.1.100 54321 typ host generation 0
"""


def http_post_over_tls(host, port, path, body, timeout=25):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False            # 自签证书，只做连通性验证
    ctx.verify_mode = ssl.CERT_NONE
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2

    raw = socket.create_connection((host, port), timeout=timeout)
    sock = ctx.wrap_socket(raw, server_hostname=host)
    print("  ① TLS 握手成功")
    print("     协议   = %s" % sock.version())
    print("     套件   = %s" % sock.cipher()[0])
    cert = sock.getpeercert(binary_form=True)
    print("     证书   = %d 字节 DER" % len(cert))

    req = (
        "POST %s HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %d\r\n"
        "Connection: keep-alive\r\n"
        "\r\n" % (path, host, port, len(body))
    ).encode("utf-8") + body
    sock.sendall(req)
    print("  ② 已发出请求 %d 字节（SDP 部分 %d 字节）" % (len(req), len(body)))

    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = sock.recv(65536)
        if not chunk:
            raise RuntimeError("连接在响应头完成前关闭")
        buf += chunk
    head, _, rest = buf.partition(b"\r\n\r\n")
    lines = head.split(b"\r\n")
    print("  ③ %s" % lines[0].decode(errors="replace"))

    clen = None
    for line in lines[1:]:
        if line.lower().startswith(b"content-length:"):
            clen = int(line.split(b":", 1)[1].strip())
    while clen is not None and len(rest) < clen:
        chunk = sock.recv(65536)
        if not chunk:
            break
        rest += chunk
    print("  ④ 收到 body %d 字节（Content-Length=%s）" % (len(rest), clen))
    sock.close()
    return rest


def main():
    host = sys.argv[1] if len(sys.argv) > 1 else "192.168.0.158"
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 8000

    # 归一化成 CRLF —— SDP 必须用 CRLF，前端 JSON.stringify 出来的也是 CRLF
    sdp = SDP_TEMPLATE.replace("\n", "\r\n")
    body = json.dumps({"sdp": sdp, "type": "offer"}).encode("utf-8")

    print("== 向 https://%s:%d/api/offer 发送 audio+video offer ==" % (host, port))
    mlines_in = [l for l in sdp.split("\r\n") if l.startswith("m=")]
    print("  发送的 m-line:")
    for m in mlines_in:
        print("     " + m)
    print()

    raw = http_post_over_tls(host, port, "/api/offer", body)

    try:
        obj = json.loads(raw.decode("utf-8", errors="replace"))
    except Exception as exc:                       # noqa: BLE001
        print("  ✗ JSON 解析失败: %s" % exc)
        print("    body 前 400 字节: %r" % raw[:400])
        return 1

    answer = obj.get("sdp", "")
    print("  ⑤ type=%s，answer %d 字节" % (obj.get("type"), len(answer)))
    print()

    mlines_out = [l for l in answer.split("\r\n") if l.startswith("m=")]
    print("  answer 的 m-line:")
    for m in mlines_out:
        print("     " + m)

    mids = [l for l in answer.split("\r\n") if l.startswith("a=mid:")]
    print("  answer 的 mid: %s" % ", ".join(x[6:] for x in mids))

    print()
    has_audio = any(m.startswith("m=audio") for m in mlines_out)
    has_video = any(m.startswith("m=video") for m in mlines_out)

    if has_audio and has_video:
        print("  ✓✓ HTTPS 上 audio + video 双向都协商成功")
    elif has_video:
        print("  ⚠ 只协商出 video —— offer 里的 audio 被拒了，开麦会失败")
    else:
        print("  ✗ 没有协商出任何 m-line")

    ok = has_audio and has_video
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
