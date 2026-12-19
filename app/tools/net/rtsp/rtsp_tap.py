#!/usr/bin/env python3
"""
透明 tap 代理：原样转发所有字节，只记录"板子 → 客户端"方向的
前 N 个 RTP 包的 seq / ts / marker。

用途：判定 ffmpeg 收到的时间戳倒退是
      ① 板子真的发了倒退的包，还是 ② ffmpeg 自己算出来的。

用法：
  python3 rtsp_tap.py [listen_port] [board_ip] [board_port] [log_count]
  ffmpeg -rtsp_transport tcp -i rtsp://127.0.0.1:8556/cam/main ...
"""
import socket
import struct
import sys
import threading

LP = int(sys.argv[1]) if len(sys.argv) > 1 else 8556
BIP = sys.argv[2] if len(sys.argv) > 2 else "192.168.0.158"
BP = int(sys.argv[3]) if len(sys.argv) > 3 else 554
LOGN = int(sys.argv[4]) if len(sys.argv) > 4 else 25

lock = threading.Lock()


def log(*a):
    with lock:
        print("[tap]", *a, flush=True)


def c2b(cs, bs):
    try:
        while True:
            d = cs.recv(65536)
            if not d:
                break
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
    n_rtp = 0
    n_text = 0
    prev_ts = None
    try:
        while True:
            d = bs.recv(65536)
            if not d:
                break
            # ★ 先记录，再转发 —— 记录的就是客户端将收到的字节
            buf += d

            while buf:
                if buf[0] == 0x24:
                    if len(buf) < 4:
                        break
                    plen = struct.unpack(">H", buf[2:4])[0]
                    if len(buf) < 4 + plen:
                        break
                    pkt = buf[:4 + plen]
                    buf = buf[4 + plen:]
                    if pkt[1] == 0 and plen >= 12:
                        seq = struct.unpack(">H", pkt[6:8])[0]
                        ts = struct.unpack(">I", pkt[8:12])[0]
                        mk = (pkt[5] >> 7) & 1
                        if n_rtp < LOGN:
                            delta = ""
                            if prev_ts is not None:
                                d2 = ts - prev_ts
                                delta = "delta=%d" % d2
                                if d2 < 0:
                                    delta += "  <<< 倒退!"
                            log("RTP #%-3d seq=%-6d ts=%-12d mk=%d %s"
                                % (n_rtp, seq, ts, mk, delta))
                        if prev_ts is None or ts != prev_ts:
                            prev_ts = ts
                        n_rtp += 1
                    cs.sendall(pkt)
                    continue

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
                n_text += 1
                log("RTSP ← board: %s | lines=%s"
                    % (head.split("\r\n")[0],
                       " ; ".join(x for x in head.split("\r\n")[1:]
                                  if x.strip())))
                cs.sendall(msg)
    except OSError:
        pass
    finally:
        log("done: rtp=%d rtsp_msgs=%d" % (n_rtp, n_text))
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
print("tap on %d -> %s:%d (logging first %d RTP packets)"
      % (LP, BIP, BP, LOGN), flush=True)
while True:
    c, a = srv.accept()
    threading.Thread(target=handle, args=(c, a), daemon=True).start()
