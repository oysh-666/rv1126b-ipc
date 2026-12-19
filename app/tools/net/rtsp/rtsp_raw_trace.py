#!/usr/bin/env python3
"""
裸 RTSP 客户端：不做任何时间戳归一化，直接打印线上 RTP 的
seq / timestamp / marker / NAL 类型，用来判定时间戳是否真的倒退。

用法： python3 rtsp_raw_trace.py [ip] [port] [path] [packet_count]
"""
import socket
import struct
import sys

IP = sys.argv[1] if len(sys.argv) > 1 else "192.168.0.158"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 554
PATH = sys.argv[3] if len(sys.argv) > 3 else "/cam/main"
WANT = int(sys.argv[4]) if len(sys.argv) > 4 else 40

URL = f"rtsp://{IP}:{PORT}{PATH}"


def recv_until(sock, buf, token):
    """读直到 buf 里出现 token，返回 (buf, 该 token 起始位置)"""
    while token not in buf:
        chunk = sock.recv(4096)
        if not chunk:
            raise EOFError("connection closed")
        buf += chunk
    return buf


def rx(sock):
    """接收一个完整响应（到 \\r\\n\\r\\n 为止）"""
    buf = b""
    buf = recv_until(sock, buf, b"\r\n\r\n")
    head, rest = buf.split(b"\r\n\r\n", 1)
    head_s = head.decode(errors="replace")
    clen = 0
    for line in head_s.split("\r\n"):
        if line.lower().startswith("content-length:"):
            clen = int(line.split(":", 1)[1].strip())
    while len(rest) < clen:
        rest += sock.recv(clen - len(rest))
    return head_s, rest[:clen], rest[clen:]


def cseq_of(head):
    for line in head.split("\r\n"):
        if line.lower().startswith("cseq:"):
            return line.split(":", 1)[1].strip()
    return "1"


sock = socket.create_connection((IP, PORT), timeout=10)
sock.settimeout(10)

# ---- OPTIONS ----
sock.sendall(f"OPTIONS {URL} RTSP/1.0\r\nCSeq: 1\r\n\r\n".encode())
head, body, remaining = rx(sock)
print("OPTIONS ->", head.split("\r\n")[0])

# ---- DESCRIBE ----
sock.sendall(f'DESCRIBE {URL} RTSP/1.0\r\nCSeq: 2\r\n'
             f'Accept: application/sdp\r\n\r\n'.encode())
head, body, remaining = rx(sock)
print("DESCRIBE ->", head.split("\r\n")[0])
sdp = body.decode(errors="replace")
print("--- SDP ---")
print(sdp.strip())
print("-----------")

control = None
for line in sdp.split("\r\n"):
    if line.startswith("a=control:") and "rtsp://" not in line:
        control = line.split(":", 1)[1].strip()
if control is None:
    control = "trackID=0"
if control.startswith("rtsp://"):
    setup_url = control
else:
    setup_url = f"{URL}/{control}"

# ---- SETUP (TCP interleaved) ----
sock.sendall(f"SETUP {setup_url} RTSP/1.0\r\nCSeq: 3\r\n"
             f"Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n".encode())
head, body, buf = rx(sock)
print(f"SETUP {setup_url} ->", head.split("\r\n")[0])
session = "0"
for line in head.split("\r\n"):
    if line.lower().startswith("session:"):
        session = line.split(":", 1)[1].split(";")[0].strip()
        break

# ---- PLAY ----
sock.sendall(f"PLAY {URL} RTSP/1.0\r\nCSeq: 4\r\n"
             f"Session: {session}\r\n\r\n".encode())
head, body, buf = rx(sock)
print("PLAY ->", head.split("\r\n")[0])
print()

# ---- 解析交织包 ----
print(f"{'#':>3} {'seq':>6} {'rtp_ts':>10} {'delta':>8} {'mk':>2} {'ch':>2} "
      f"{'len':>5}  nal")
print("-" * 62)

count = 0
last_ts = None
first_ts = None

while count < WANT:
    # 需要至少 4 字节交织头
    while len(buf) < 4:
        buf += sock.recv(65536)

    if buf[0] != 0x24:          # '$'
        # 不是交织包：可能是 RTSP 文本（如 SET_PARAMETER），跳过一行
        nl = buf.find(b"\r\n")
        if nl < 0:
            buf += sock.recv(65536)
            continue
        buf = buf[nl + 2:]
        continue

    channel = buf[1]
    plen = struct.unpack(">H", buf[2:4])[0]
    while len(buf) < 4 + plen:
        buf += sock.recv(65536)

    payload = buf[4:4 + plen]
    buf = buf[4 + plen:]

    if channel != 0:            # 只要 RTP，忽略 RTCP
        continue

    if plen < 12:
        continue

    seq, ts, ssrc = struct.unpack(">HII", payload[2:12])
    marker = (payload[1] >> 7) & 1

    # NAL 类型
    b0 = payload[12]
    if (b0 & 0x1F) == 28:       # FU-A
        nal = f"FU-A {payload[13] & 0x1F}"
    else:
        nal = f"NAL {b0 & 0x1F}"

    if first_ts is None:
        first_ts = ts
    delta = "" if last_ts is None else ts - last_ts

    print(f"{count:>3} {seq:>6} {ts:>10} {str(delta):>8} {marker:>2} "
          f"{channel:>2} {plen:>5}  {nal}")

    last_ts = ts
    count += 1

print()
print(f"first rtp_ts = {first_ts}")
print("判定：delta 列若出现负数，即服务器真实发出了倒退的时间戳。")

sock.close()
