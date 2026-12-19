#!/usr/bin/env python3
"""
检查 RTSP over TCP 时 channel 1（RTCP）发的是什么。
客户端据此推断流起始时间基准，若 SR 里 rtp_ts 与 NTP 不自洽，
ffmpeg 就会算出非单调的 DTS。
"""
import socket
import struct
import sys

IP = sys.argv[1] if len(sys.argv) > 1 else "192.168.0.158"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 554
PATH = sys.argv[3] if len(sys.argv) > 3 else "/cam/main"
URL = "rtsp://%s:%d%s" % (IP, PORT, PATH)

PT_NAME = {200: "SR", 201: "RR", 202: "SDES", 203: "BYE", 204: "APP"}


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
s.settimeout(12)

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

s.sendall(("PLAY %s RTSP/1.0\r\nCSeq: 4\r\n"
           "Session: %s\r\n\r\n" % (URL, session)).encode())
head, _, buf = rx(s)

print("channel-1 (RTCP) packets:")
n_rtp = n_rtcp = 0
while n_rtcp < 6 and n_rtp < 600:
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

    if ch == 1:
        n_rtcp += 1
        pt = pl[1] if len(pl) > 1 else -1
        name = PT_NAME.get(pt, str(pt))
        print("  #%d len=%d PT=%s hex=%s" % (n_rtcp, plen, name, pl[:44].hex()))
        if pt == 200 and plen >= 28:
            ssrc = struct.unpack(">I", pl[4:8])[0]
            ntp = struct.unpack(">Q", pl[8:16])[0]
            rtp = struct.unpack(">I", pl[16:20])[0]
            pkt = struct.unpack(">I", pl[20:24])[0]
            octet = struct.unpack(">I", pl[24:28])[0]
            ntp_sec = ntp >> 32
            ntp_frac = ntp & 0xFFFFFFFF
            # NTP 秒 → Unix 秒（NTP 起点 1900，Unix 起点 1970，差 2208988800）
            unix = ntp_sec - 2208988800
            print("      ssrc=0x%08X ntp_sec=%d (unix=%d) rtp_ts=%d "
                  "pkts=%d octets=%d" % (ssrc, ntp_sec, unix, rtp, pkt, octet))
            print("      → rtp_ts 是否像 90kHz 的绝对时间: rtp/90000 = %.3f s"
                  % (rtp / 90000.0))
    else:
        n_rtp += 1

print("  (rtp=%d rtcp=%d)" % (n_rtp, n_rtcp))
s.close()
