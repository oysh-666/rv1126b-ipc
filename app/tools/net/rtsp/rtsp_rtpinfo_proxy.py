#!/usr/bin/env python3
"""
对照实验代理：在 PLAY 响应里注入 RTP-Info 头，其它字节原样转发。

目的：验证 "ffmpeg 报 Non-monotonous DTS" 是否由缺失 RTP-Info 造成。
做法：拦住 PLAY 响应 → 等首个 RTP 包到达 → 取出它的 seq/rtptime
      写进 RTP-Info → 先发响应再发该包（保持 RTP-before-response 不发生）。

用法：
  python3 rtsp_rtpinfo_proxy.py [listen_port] [board_ip] [board_port]
  # 另开终端：
  ffmpeg -rtsp_transport tcp -i rtsp://127.0.0.1:8555/cam/main -t 3 -c copy out.mp4
"""
import re
import socket
import struct
import sys
import threading

LISTEN_PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8555
BOARD_IP = sys.argv[2] if len(sys.argv) > 2 else "192.168.0.158"
BOARD_PORT = int(sys.argv[3]) if len(sys.argv) > 3 else 554

# SETUP 请求里的 track URL，用于 RTP-Info 的 url 字段
setup_url = [None]

VERBOSE = True


def log(*a):
    if VERBOSE:
        print("[proxy]", *a, flush=True)


def pump_client_to_board(cs, bs):
    """方向 1：客户端 → 板子。纯 RTSP 文本，只需顺带记下 SETUP 的 URL。"""
    buf = b""
    try:
        while True:
            data = cs.recv(65536)
            if not data:
                break
            buf += data
            m = re.search(rb"SETUP (\S+) RTSP", buf)
            if m and setup_url[0] is None:
                setup_url[0] = m.group(1).decode()
                log("captured SETUP url:", setup_url[0])
            bs.sendall(data)
    except OSError:
        pass
    finally:
        try:
            bs.shutdown(socket.SHUT_WR)
        except OSError:
            pass


def pump_board_to_client(bs, cs):
    """
    方向 2：板子 → 客户端。需要状态机处理：
      NORMAL : 原样转发
      HOLD   : 已扣下 PLAY 响应，等首个 RTP 包
    """
    buf = b""
    hold_mode = False
    play_response = None

    try:
        while True:
            data = bs.recv(65536)
            if not data:
                break
            buf += data

            while True:
                if len(buf) == 0:
                    break

                # ---- 交织包（RTP/RTCP）----
                if buf[0] == 0x24:
                    if len(buf) < 4:
                        break
                    plen = struct.unpack(">H", buf[2:4])[0]
                    if len(buf) < 4 + plen:
                        break
                    pkt = buf[:4 + plen]
                    buf = buf[4 + plen:]

                    if hold_mode and pkt[1] == 0 and plen >= 12:
                        # 首个 RTP 包：提取 seq / rtptime
                        rtp = pkt[4:]
                        seq = struct.unpack(">H", rtp[2:4])[0]
                        ts = struct.unpack(">I", rtp[4:8])[0]
                        info = ("RTP-Info: url=%s;seq=%d;rtptime=%d\r\n"
                                % (setup_url[0] or "track1", seq, ts))
                        # 插在最后一行之前（\r\n\r\n 之前）
                        body = play_response[:-2]        # 去掉尾部 \r\n
                        new_resp = body + info + "\r\n"
                        log("injected:", info.strip())
                        cs.sendall(new_resp.encode())
                        cs.sendall(pkt)
                        hold_mode = False
                        play_response = None
                        continue

                    cs.sendall(pkt)
                    continue

                # ---- RTSP 文本消息 ----
                idx = buf.find(b"\r\n\r\n")
                if idx < 0:
                    if len(buf) > 65536:
                        buf = b""      # 防御：异常数据
                    break
                head_end = idx + 4
                head = buf[:head_end].decode(errors="replace")
                clen = 0
                for line in head.split("\r\n"):
                    if line.lower().startswith("content-length:"):
                        clen = int(line.split(":", 1)[1].strip())
                if len(buf) < head_end + clen:
                    break
                msg = buf[:head_end + clen]
                buf = buf[head_end + clen:]

                if head.startswith("RTSP/") and re.search(r"CSeq:\s*4\b", head) \
                        and "200 OK" in head and "Range: npt=" in head:
                    log("holding PLAY response, waiting first RTP packet...")
                    hold_mode = True
                    play_response = msg.decode(errors="replace")
                    continue

                cs.sendall(msg)
    except OSError:
        pass
    finally:
        try:
            cs.shutdown(socket.SHUT_WR)
        except OSError:
            pass


def handle(cs, addr):
    log("client", addr)
    try:
        bs = socket.create_connection((BOARD_IP, BOARD_PORT), timeout=10)
    except OSError as e:
        log("cannot reach board:", e)
        cs.close()
        return

    t1 = threading.Thread(target=pump_client_to_board, args=(cs, bs), daemon=True)
    t1.start()
    pump_board_to_client(bs, cs)
    t1.join(timeout=2)
    bs.close()
    cs.close()
    log("client", addr, "done")


srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("0.0.0.0", LISTEN_PORT))
srv.listen(4)
print("proxy listening on %d -> %s:%d" % (LISTEN_PORT, BOARD_IP, BOARD_PORT),
      flush=True)
print("now run: ffmpeg -rtsp_transport tcp -i rtsp://127.0.0.1:%d/cam/main ..."
      % LISTEN_PORT, flush=True)

while True:
    conn, a = srv.accept()
    threading.Thread(target=handle, args=(conn, a), daemon=True).start()
