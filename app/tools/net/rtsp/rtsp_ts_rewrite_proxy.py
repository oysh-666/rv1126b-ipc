#!/usr/bin/env python3
"""
RTP 时间戳改写代理 —— 用来逐个隔离"新版与旧版 rtsp_mini 的差异"。

三个可独立开关的实验变量（对齐旧版做法）：
  --fixed       每帧时间戳改写为 first_ts + n*3000（固定步长，消除 PTS 抖动）
  --base0       把所有帧时间戳整体平移，使首帧 = 0
  --rtpinfo     在 PLAY 响应里注入 RTP-Info（url/seq/rtptime）

不改动任何载荷字节，只动 RTP 头的 timestamp 字段。

用法：
  python3 rtsp_ts_rewrite_proxy.py --fixed [--base0] [--rtpinfo] \
      [listen_port] [board_ip] [board_port]
  ffmpeg -rtsp_transport tcp -i rtsp://127.0.0.1:8557/cam/main -t 3 -c copy o.mp4
"""
import re
import socket
import struct
import sys
import threading

# ---- 解析开关 ----
mode_fixed = "--fixed" in sys.argv
mode_base0 = "--base0" in sys.argv
mode_rtpinfo = "--rtpinfo" in sys.argv

positional = [a for a in sys.argv[1:] if not a.startswith("--")]
LP = int(positional[0]) if len(positional) > 0 else 8557
BIP = positional[1] if len(positional) > 1 else "192.168.0.158"
BP = int(positional[2]) if len(positional) > 2 else 554

NOMINAL_STEP = 3000          # 30fps @ 90kHz

setup_url = [None]


def log(*a):
    print("[rw]", *a, flush=True)


# ---- 帧序号跟踪（每 TCP 连接独立）----
class FrameTracker:
    def __init__(self):
        self.first_ts = None
        self.prev_ts = None
        self.frame_index = -1

    def next_index(self, ts):
        """返回该包所属的访问单元序号；同一个 ts 视为同一帧。"""
        if self.prev_ts is None or ts != self.prev_ts:
            self.frame_index += 1
            self.prev_ts = ts
            if self.first_ts is None:
                self.first_ts = ts
        return self.frame_index


def rewrite(ts, tracker):
    """按开关改写时间戳"""
    idx = tracker.next_index(ts)

    if mode_fixed:
        # 旧版做法：固定步长推进，不用采集 PTS
        new_ts = tracker.first_ts + idx * NOMINAL_STEP
    else:
        new_ts = ts

    if mode_base0:
        new_ts = (new_ts - tracker.first_ts) & 0xFFFFFFFF

    return new_ts


def c2b(cs, bs):
    buf = b""
    try:
        while True:
            d = cs.recv(65536)
            if not d:
                break
            buf += d
            m = re.search(rb"SETUP (\S+) RTSP", buf)
            if m and setup_url[0] is None:
                setup_url[0] = m.group(1).decode()
            bs.sendall(d)
    except OSError:
        pass
    finally:
        try:
            bs.shutdown(socket.SHUT_WR)
        except OSError:
            pass


def b2c(bs, cs):
    buf = b""
    tracker = FrameTracker()
    hold_play = False
    play_resp = None
    n_rtp = 0
    n_rewritten = 0
    logged = 0

    try:
        while True:
            d = bs.recv(65536)
            if not d:
                break
            buf += d

            while buf:
                # ---- 交织包 ----
                if buf[0] == 0x24:
                    if len(buf) < 4:
                        break
                    plen = struct.unpack(">H", buf[2:4])[0]
                    if len(buf) < 4 + plen:
                        break
                    pkt = bytearray(buf[:4 + plen])
                    buf = buf[4 + plen:]

                    if pkt[1] == 0 and plen >= 12:
                        orig = struct.unpack(">I", pkt[8:12])[0]
                        new = rewrite(orig, tracker)
                        if new != orig:
                            struct.pack_into(">I", pkt, 8, new)
                            n_rewritten += 1

                        if hold_play and mode_rtpinfo:
                            seq = struct.unpack(">H", pkt[6:8])[0]
                            info = ("RTP-Info: url=%s;seq=%d;rtptime=%d\r\n"
                                    % (setup_url[0] or "track1", seq, new))
                            body = play_resp[:-2]
                            cs.sendall((body + info + "\r\n").encode())
                            log("injected:", info.strip())
                            hold_play = False

                        if logged < 24:
                            idx = tracker.frame_index
                            mk = (pkt[5] >> 7) & 1
                            log("RTP#%-3d frame=%-3d ts %d -> %d%s"
                                % (n_rtp, idx, orig, new,
                                   "  (M)" if mk else ""))
                            logged += 1
                        n_rtp += 1

                    cs.sendall(bytes(pkt))
                    continue

                # ---- RTSP 文本 ----
                i = buf.find(b"\r\n\r\n")
                if i < 0:
                    break
                he = i + 4
                head = buf[:he].decode(errors="replace")
                clen = 0
                for line in head.split("\r\n"):
                    if line.lower().startswith("content-length:"):
                        clen = int(line.split(":", 1)[1].strip())
                if len(buf) < he + clen:
                    break
                msg = buf[:he + clen]
                buf = buf[he + clen:]

                if (mode_rtpinfo and head.startswith("RTSP/1.0 200")
                        and re.search(r"CSeq:\s*4\b", head)
                        and "Range: npt=" in head
                        and "RTP-Info" not in head):
                    log("holding PLAY response for RTP-Info injection")
                    hold_play = True
                    play_resp = msg.decode(errors="replace")
                    continue

                cs.sendall(msg)
    except OSError:
        pass
    finally:
        log("done: rtp=%d rewritten=%d" % (n_rtp, n_rewritten))
        try:
            cs.shutdown(socket.SHUT_WR)
        except OSError:
            pass


def handle(cs, a):
    log("client", a)
    try:
        bs = socket.create_connection((BIP, BP), timeout=10)
    except OSError as e:
        log("board unreachable:", e)
        cs.close()
        return
    t = threading.Thread(target=c2b, args=(cs, bs), daemon=True)
    t.start()
    b2c(bs, cs)
    t.join(timeout=2)
    bs.close()
    cs.close()


srv = socket.socket()
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("0.0.0.0", LP))
srv.listen(4)
print("ts-rewrite proxy on %d -> %s:%d | fixed=%s base0=%s rtpinfo=%s"
      % (LP, BIP, BP, mode_fixed, mode_base0, mode_rtpinfo), flush=True)
while True:
    c, a = srv.accept()
    threading.Thread(target=handle, args=(c, a), daemon=True).start()
