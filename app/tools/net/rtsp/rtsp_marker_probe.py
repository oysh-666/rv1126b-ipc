#!/usr/bin/env python3
"""
检查首个访问单元（Access Unit）里每个 RTP 包的 marker 位。

RFC 6184 §5.1：marker 位必须【只】标在一个访问单元的最后一个包上。
若 SPS/PPS/SEI 这些非 VCL NAL 各自被标了 marker，
客户端会把它们当成独立"帧"，导致时间戳计数错乱
（ffmpeg 会把同时间戳的多个"帧"各 +1 tick 强行拉开）。

用法： python3 rtsp_marker_probe.py [ip] [port] [path] [max_packets]
"""
import socket
import struct
import sys

IP = sys.argv[1] if len(sys.argv) > 1 else "192.168.0.158"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 554
PATH = sys.argv[3] if len(sys.argv) > 3 else "/cam/main"
MAXP = int(sys.argv[4]) if len(sys.argv) > 4 else 130

URL = "rtsp://%s:%d%s" % (IP, PORT, PATH)
NAL_NAME = {1: "non-IDR slice", 5: "IDR slice", 6: "SEI", 7: "SPS", 8: "PPS",
            9: "AUD", 28: "FU-A", 24: "STAP-A"}


def rx(sock):
    b = b""
    while b"\r\n\r\n" not in b:
        b += sock.recv(4096)
    head, rest = b.split(b"\r\n\r\n", 1)
    hs = head.decode(errors="replace")
    clen = 0
    for line in hs.split("\r\n"):
        if line.lower().startswith("content-length:"):
            clen = int(line.split(":", 1)[1].strip())
    while len(rest) < clen:
        rest += sock.recv(clen - len(rest))
    return hs, rest[:clen], rest[clen:]


s = socket.create_connection((IP, PORT), timeout=10)
s.settimeout(15)
s.sendall(("OPTIONS %s RTSP/1.0\r\nCSeq: 1\r\n\r\n" % URL).encode())
rx(s)
s.sendall(("DESCRIBE %s RTSP/1.0\r\nCSeq: 2\r\n"
           "Accept: application/sdp\r\n\r\n" % URL).encode())
_, sdp_body, buf = rx(s)
control = "track1"
for line in sdp_body.decode(errors="replace").split("\r\n"):
    if line.startswith("a=control:") and "rtsp://" not in line:
        control = line.split(":", 1)[1].strip()
s.sendall(("SETUP %s/%s RTSP/1.0\r\nCSeq: 3\r\n"
           "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n"
           % (URL, control)).encode())
head, _, buf = rx(s)
session = "0"
for line in head.split("\r\n"):
    if line.lower().startswith("session:"):
        session = line.split(":", 1)[1].split(";")[0].strip()
        break
s.sendall(("PLAY %s RTSP/1.0\r\nCSeq: 4\r\nSession: %s\r\n\r\n"
           % (URL, session)).encode())
_, _, buf = rx(s)

print("%5s %6s %10s %3s %5s  %-14s %s" % ("#", "seq", "rtp_ts", "mk",
                                          "len", "nal", ""))
print("-" * 70)

n = 0
frame_no = -1
prev_ts = None
markers = []       # (ts, marker, nal_desc)

while n < MAXP:
    while len(buf) < 4:
        buf += s.recv(65536)
    if buf[0] != 0x24:
        nl = buf.find(b"\r\n")
        if nl < 0:
            buf += s.recv(65536)
            continue
        buf = buf[nl + 2:]
        continue
    ch = buf[1]
    plen = struct.unpack(">H", buf[2:4])[0]
    while len(buf) < 4 + plen:
        buf += s.recv(65536)
    pl = buf[4:4 + plen]
    buf = buf[4 + plen:]
    if ch != 0 or plen < 13:
        continue

    seq = struct.unpack(">H", pl[2:4])[0]
    ts = struct.unpack(">I", pl[4:8])[0]
    mk = (pl[1] >> 7) & 1

    if ts != prev_ts:
        frame_no += 1
        prev_ts = ts

    b0 = pl[12]
    t = b0 & 0x1F
    if t == 28:                     # FU-A：内层 NAL 类型
        inner = pl[13] & 0x1F
        desc = "FU-A(%s)" % NAL_NAME.get(inner, str(inner))
    elif t == 24:
        desc = "STAP-A"
    else:
        desc = NAL_NAME.get(t, "type%d" % t)

    flag = ""
    if mk:
        flag = "<<< MARKER (该访问单元最后一包)"
        markers.append((ts, desc))

    if n < 60 or mk:
        print("%5d %6d %10d %3d %5d  %-14s %s" % (n, seq, ts, mk, plen,
                                                  desc, flag))

    markers.append((ts, desc)) if False else None
    if mk:
        pass
    prev_marker = (ts, mk, desc)
    n += 1

    if mk and frame_no >= 3:        # 看前几个访问单元就够
        break

print()
# 统计：每个访问单元应当【只有】一个 marker
by_ts = {}
for ts, desc in markers:
    by_ts.setdefault(ts, []).append(desc)
print("marker 统计（按访问单元的时间戳分组）:")
for ts, descs in by_ts.items():
    print("  ts=%d -> marker 落在: %s" % (ts, descs))
print()
print("RFC 6184 要求每个访问单元恰好 1 个 marker。")
print("若某个访问单元的 marker 数 > 1，或落在 SPS/PPS/SEI 上，即为违规。")

s.close()
