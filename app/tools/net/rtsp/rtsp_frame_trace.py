#!/usr/bin/env python3
"""
按"帧"汇总线上 RTP：每个不同的 RTP 时间戳打印一行，并标出该帧的首个 NAL 类型。
用来验证 ① 时间戳逐帧单调递增 ② 每个 IDR 是否都带 SPS/PPS。

用法： python3 rtsp_frame_trace.py [ip] [port] [path] [frame_count]
"""
import socket
import struct
import sys

IP = sys.argv[1] if len(sys.argv) > 1 else "192.168.0.158"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 554
PATH = sys.argv[3] if len(sys.argv) > 3 else "/cam/main"
WANT = int(sys.argv[4]) if len(sys.argv) > 4 else 35

URL = f"rtsp://{IP}:{PORT}{PATH}"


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

s.sendall(f"OPTIONS {URL} RTSP/1.0\r\nCSeq: 1\r\n\r\n".encode())
rx(s)
s.sendall(f"DESCRIBE {URL} RTSP/1.0\r\nCSeq: 2\r\n"
          f"Accept: application/sdp\r\n\r\n".encode())
_, sdp_body, buf = rx(s)
sdp = sdp_body.decode(errors="replace")

control = "track1"
for line in sdp.split("\r\n"):
    if line.startswith("a=control:") and "rtsp://" not in line:
        control = line.split(":", 1)[1].strip()

s.sendall(f"SETUP {URL}/{control} RTSP/1.0\r\nCSeq: 3\r\n"
          f"Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n".encode())
head, _, buf = rx(s)
session = "0"
for line in head.split("\r\n"):
    if line.lower().startswith("session:"):
        session = line.split(":", 1)[1].split(";")[0].strip()
        break

s.sendall(f"PLAY {URL} RTSP/1.0\r\nCSeq: 4\r\n"
          f"Session: {session}\r\n\r\n".encode())
head, _, buf = rx(s)
print("PLAY response headers:")
print(head)
print()

print(f"{'frame':>5} {'rtp_ts':>10} {'delta':>7} {'pkts':>4}  nals")
print("-" * 56)

frames = []          # (ts, [nal types])
cur_ts = None
cur_nals = []
seen = 0
total_pkts = 0

while len(frames) < WANT:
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
    payload = buf[4:4 + plen]
    buf = buf[4 + plen:]

    if ch != 0 or plen < 12:
        continue

    ts = struct.unpack(">I", payload[4:8])[0]
    marker = (payload[1] >> 7) & 1

    if cur_ts is None:
        cur_ts = ts
    elif ts != cur_ts:
        frames.append((cur_ts, cur_nals))
        cur_ts = ts
        cur_nals = []

    b0 = payload[12]
    if (b0 & 0x1F) == 28:
        cur_nals.append(payload[13] & 0x1F)
    else:
        cur_nals.append(b0 & 0x1F)

    total_pkts += 1

    if marker and len(frames) < WANT:
        # marker 表示该帧结束；下一包起是新帧，但只有 ts 变化才切分
        pass

frames.append((cur_ts, cur_nals))

first_ts = frames[0][0]
prev = None
for i, (ts, nals) in enumerate(frames):
    delta = "" if prev is None else ts - prev
    uniq = sorted(set(nals))
    tag = ""
    if 5 in uniq or 1 in uniq:
        tag = "  <-- IDR" if 5 in uniq else "  <-- I"
    has_ps = "SPS+PPS" if (7 in uniq and 8 in uniq) else ""
    print(f"{i:>5} {ts:>10} {str(delta):>7} {len(nals):>4}  "
          f"{uniq}{tag} {has_ps}")
    prev = ts

print()
deltas = [frames[i + 1][0] - frames[i][0] for i in range(len(frames) - 1)]
neg = [d for d in deltas if d < 0]
print(f"frames={len(frames)}  packets={total_pkts}")
print(f"delta 范围: min={min(deltas)} max={max(deltas)}")
print(f"倒退次数(delta<0): {len(neg)}")
print(f"首帧 rtp_ts={first_ts}  (npt 换算基准由 RTP-Info 提供)")
if len(set(deltas)) == 1:
    print(f"✅ 帧间隔恒定 {deltas[0]} (= {deltas[0] / 90.0:.2f} ms, "
          f"{90000 / deltas[0]:.1f} fps)")
else:
    print(f"⚠️  帧间隔不齐: {sorted(set(deltas))}")

s.close()
