#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
@file    rtsp_check.py
@brief   精确验证 RTSP 服务端：握手 / 响应与 RTP 不交错 / PAUSE 真的停发 / 恢复后序列号连续

为什么不用 ffprobe：
  ffprobe 只看"能不能播"，出错时只给一句笼统的话，不会告诉你哪一步错了。
  本脚本按 RFC 2326 手工走一遍，逐步断言，失败时能精确定位。

★ 本客户端刻意实现"按首字节分流"（真实客户端也必须这么做）：
    '$'        → TCP 交织帧（RTP/RTCP），按 length 字段整帧跳过
    'RTSP/...' → 文本响应
  推流期间服务端会把 RTP 帧夹在两条响应之间（这是正常的），
  所以客户端不能天真地把 socket 上收到的所有数据都当响应。

用法：
  ./rtsp_check.py                       # 默认 192.168.0.158:554 /cam/main
  ./rtsp_check.py --host X.X.X.X
  ./rtsp_check.py --skip-pause
"""

import argparse
import re
import socket
import struct
import sys
import time

G_CHECKS = 0
G_FAILS = 0

MAGIC_INTERLEAVED = 0x24        # '$'


def check(cond, msg):
    global G_CHECKS, G_FAILS
    G_CHECKS += 1
    if cond:
        print("    \033[32m✓\033[0m %s" % msg)
    else:
        print("    \033[31m✗\033[0m %s" % msg)
        G_FAILS += 1


class RtspClient:
    """最小 RTSP 客户端（TCP 交织），能正确分流响应与交织帧"""

    def __init__(self, host, port, path):
        self.host = host
        self.port = port
        self.path = path
        self.url = "rtsp://%s:%d%s" % (host, port, path)
        self.sock = None
        self.buf = b""
        self.cseq = 0
        self.session = None
        self.rtp_channel = None
        self.frames = []            # [(seq, marker, size, pt, channel)]
        self.skipped_frames = 0     # 等响应时被跳过的交织帧数

    # ------------------------------------------------------------ 连接

    def connect(self):
        self.sock = socket.create_connection((self.host, self.port), timeout=6)
        self.sock.settimeout(6)
        return self

    def close(self):
        if self.sock:
            try:
                self.sock.close()
            except OSError:
                pass
            self.sock = None

    def _fill(self, deadline):
        self.sock.settimeout(max(0.2, deadline - time.time()))
        chunk = self.sock.recv(16384)
        if not chunk:
            raise RuntimeError("连接被服务端关闭")
        self.buf += chunk

    # ------------------------------------------------------------ 交织帧

    def _pop_interleaved(self):
        """
        若缓冲头部是一个完整的交织帧，消费它并返回 (channel, payload)；
        数据不足则返回 None。

        ★★ 这是验证"响应与 RTP 不交错"的关键点：
           若服务端写响应时被 RTP 包插入，这里会解析出错误长度或
           读到非法 channel —— 那些都会在下面的断言里被抓住。
        """
        if len(self.buf) < 4:
            return None
        if self.buf[0] != MAGIC_INTERLEAVED:
            return None

        channel = self.buf[1]
        length = (self.buf[2] << 8) | self.buf[3]
        if len(self.buf) < 4 + length:
            return None

        payload = self.buf[4:4 + length]
        self.buf = self.buf[4 + length:]
        return channel, payload

    def _record_frame(self, channel, payload):
        if len(payload) < 12:
            raise AssertionError(
                "交织帧载荷仅 %d 字节，不足一个 RTP 头（12）—— "
                "字节流错位的典型症状" % len(payload))
        seq = struct.unpack(">H", payload[2:4])[0]
        marker = (payload[1] >> 7) & 1
        pt = payload[1] & 0x7F
        self.frames.append((seq, marker, len(payload), pt, channel))
        if self.rtp_channel is None:
            self.rtp_channel = channel

    # ------------------------------------------------------------ 响应

    def request(self, method, extra=None, url=None, deadline_s=6.0):
        """
        发一条请求并读回响应（自动跳过夹在中间的交织帧）。
        返回 (code, headers, head_text, body, text_bytes)
        """
        self.cseq += 1
        target = url if url else self.url
        lines = ["%s %s RTSP/1.0" % (method, target), "CSeq: %d" % self.cseq]
        if self.session:
            lines.append("Session: %s" % self.session)
        if extra:
            lines.extend(extra)
        self.sock.sendall(("\r\n".join(lines) + "\r\n\r\n").encode())

        return self._read_response(deadline_s)

    def _read_response(self, deadline_s):
        deadline = time.time() + deadline_s

        while True:
            # ---- 头部是交织帧？（响应到达前夹带的 RTP）----
            got = self._pop_interleaved()
            if got is not None:
                self._record_frame(*got)
                self.skipped_frames += 1
                continue

            # ---- 文本响应 ----
            sep = self.buf.find(b"\r\n\r\n")
            if sep >= 0:
                head = self.buf[:sep]
                rest = self.buf[sep + 4:]

                if not head.startswith(b"RTSP/"):
                    raise AssertionError(
                        "期望以 'RTSP/' 开头的文本响应，实到 %r\n"
                        "    → 响应与 RTP 字节流交错" % self.buf[:60])

                text = head.decode("utf-8", "replace")
                lines = text.split("\r\n")
                parts = lines[0].split()
                if len(parts) < 3 or not parts[1].isdigit():
                    raise AssertionError("非法状态行: %r" % lines[0])
                code = int(parts[1])

                headers = {}
                for ln in lines[1:]:
                    if ":" in ln:
                        k, v = ln.split(":", 1)
                        headers[k.strip().lower()] = v.strip()

                body = b""
                n = int(headers.get("content-length", 0))
                if n > 0:
                    while len(rest) < n:
                        self.buf = rest
                        self._fill(deadline)
                        rest = self.buf
                    body = rest[:n]
                    rest = rest[n:]

                self.buf = rest

                if headers.get("session"):
                    self.session = headers["session"].split(";")[0]

                return code, headers, text, body.decode("utf-8", "replace"), head

            if time.time() > deadline:
                raise TimeoutError("等待响应超时（缓冲里已收 %d 字节）"
                                   % len(self.buf))

            self._fill(deadline)

    # ------------------------------------------------------------ 拉包

    def read_frames(self, want, timeout=8.0):
        """读指定数量的交织 RTP 帧（超出时限则返回已读到的）"""
        deadline = time.time() + timeout
        start = len(self.frames)
        while len(self.frames) - start < want and time.time() < deadline:
            got = self._pop_interleaved()
            if got is None:
                try:
                    self._fill(deadline)
                except (socket.timeout, TimeoutError):
                    break
                continue
            self._record_frame(*got)
        return self.frames[start:]

    def drain_frames(self, seconds):
        """在给定时间窗内尽力收包，返回新收到的帧列表"""
        deadline = time.time() + seconds
        start = len(self.frames)
        while time.time() < deadline:
            got = self._pop_interleaved()
            if got is None:
                try:
                    self._fill(deadline)
                except (socket.timeout, TimeoutError):
                    break
                continue
            self._record_frame(*got)
        return self.frames[start:]


# ---------------------------------------------------------------- 测试项


def test_handshake(cli):
    print("\n\033[36m① 握手：OPTIONS → DESCRIBE → SETUP\033[0m")

    code, hdr, head, body, raw = cli.request("OPTIONS")
    check(code == 200, "OPTIONS → 200")
    check("cseq" in raw.decode("latin1").lower(), "★ OPTIONS 响应含 CSeq")
    check("public" in hdr, "OPTIONS 带 Public 头")
    check("session" not in hdr,
          "★ SETUP 前不输出 Session 头（空值头会让 VLC 反复重试）")

    code, hdr, head, body, raw = cli.request("DESCRIBE",
                                             ["Accept: application/sdp"])
    check(code == 200, "DESCRIBE → 200")
    check(hdr.get("content-type", "").startswith("application/sdp"),
          "Content-Type = application/sdp")
    check(int(hdr.get("content-length", -1)) == len(body),
          "★ Content-Length 与正文长度一致（不一致客户端会等到超时）")
    check("sprop-parameter-sets" in body, "★ SDP 正文含 SPS/PPS")
    check("m=video" in body, "SDP 正文含 m=video")
    check("a=control:track1" in body, "★ SDP 含 a=control:track1（VLC 需要）")

    code, hdr, head, body, raw = cli.request(
        "SETUP", ["Transport: RTP/AVP/TCP;unicast;interleaved=0-1"])
    check(code == 200, "SETUP → 200")
    check(bool(hdr.get("session")), "SETUP 返回 Session")
    check("interleaved=0-1" in raw.decode("latin1"),
          "★ Transport 回显 interleaved=0-1")


def test_play_interleave(cli, n=40):
    print("\n\033[36m② PLAY + 读 RTP：验证响应与 RTP 不交错\033[0m")

    code, hdr, head, body, raw = cli.request("PLAY", ["Range: npt=0.000-"])
    check(code == 200, "PLAY → 200")
    check("rtp-info" in hdr, "★ PLAY 响应含 RTP-Info（缺了客户端会猜错时基）")
    print("      RTP-Info: %s" % hdr.get("rtp-info", ""))

    frames = cli.read_frames(n)
    check(len(frames) >= n, "读到 %d 个 RTP 包（请求 %d）" % (len(frames), n))
    check(all(f[4] == 0 for f in frames), "★ 全部在 channel 0，无解析错位")

    seqs = [f[0] for f in frames]
    jumps = [(seqs[i], seqs[i + 1]) for i in range(len(seqs) - 1)
             if (seqs[i + 1] - seqs[i]) % 65536 != 1]
    check(not jumps, "★ RTP 序列号连续（发现 %d 处跳变）" % len(jumps))
    check(len(set(f[3] for f in frames)) == 1,
          "payload type 一致: %s" % sorted(set(f[3] for f in frames)))

    return frames


def test_pause_stops(cli, before):
    print("\n\033[36m③ PAUSE：验证真的停止推流\033[0m")

    code, hdr, head, body, raw = cli.request("PAUSE")
    check(code == 200, "PAUSE → 200")

    # ★ 分两个时间窗：第一个窗可能还有在途包，第二个窗必须为 0
    win1 = cli.drain_frames(0.5)
    win2 = cli.drain_frames(0.8)
    print("      窗1 收到 %d 包（在途残留），窗2 收到 %d 包"
          % (len(win1), len(win2)))
    check(len(win2) == 0,
          "★ PAUSE 后推流已停止（第二窗 0 包；原缺陷：线程照旧推流）")

    all_seen = before + win1
    return all_seen[-1][0] if all_seen else 0


def test_resume_seq(cli, last_before):
    """
    ★★ 核心：恢复 PLAY 后 seq 必须【继续】而不是跳回 0。
    原缺陷：handle_play 见 is_playing==0 就走"首次 PLAY"路径，
            把 packetizer 的 seq 拨回 0 → 客户端判定严重丢包。
    """
    print("\n\033[36m④ 恢复 PLAY：验证 RTP 序列号连续性\033[0m")

    cli.skipped_frames = 0
    code, hdr, head, body, raw = cli.request("PLAY", ["Range: npt=0.000-"])
    check(code == 200, "重新 PLAY → 200")

    rtp_info = hdr.get("rtp-info", "")
    print("      RTP-Info: %s" % rtp_info)
    m = re.search(r"seq=(\d+)", rtp_info)
    declared = int(m.group(1)) if m else -1

    frames = cli.read_frames(20)
    check(len(frames) >= 20, "恢复后读到 %d 个包" % len(frames))
    if not frames:
        return

    first = frames[0][0]
    adv = (first - last_before) % 65536
    print("      暂停前最后 seq = %d | 响应声明 seq = %d | 恢复后首个 seq = %d"
          % (last_before, declared, first))

    check(0 < adv < 1000,
          "★★ 序列号【继续前移】(%d)，没有跳回 0" % adv)
    check(declared != 0 or last_before <= 40,
          "★★ RTP-Info 未把 seq 声明为 0（原缺陷：每次 PLAY 都复位）")

    seqs = [f[0] for f in frames]
    jumps = [(seqs[i], seqs[i + 1]) for i in range(len(seqs) - 1)
             if (seqs[i + 1] - seqs[i]) % 65536 != 1]
    check(not jumps, "恢复后序列号仍连续（%d 处跳变）" % len(jumps))


def test_keepalive(cli):
    print("\n\033[36m⑤ 保活与结束\033[0m")

    code, hdr, head, body, raw = cli.request("GET_PARAMETER")
    check(code == 200, "GET_PARAMETER → 200（VLC 用它保活）")
    check(bool(hdr.get("session")), "保活响应带 Session")

    code, hdr, head, body, raw = cli.request("SET_PARAMETER",
                                             ["Content-Length: 0"])
    check(code == 200, "SET_PARAMETER → 200")

    frames = cli.drain_frames(0.6)
    check(len(frames) > 0,
          "★ 保活后仍在推流（%d 包）—— 说明没有误清 is_playing"
          % len(frames))

    code, hdr, head, body, raw = cli.request("TEARDOWN")
    check(code == 200, "TEARDOWN → 200")


# ---------------------------------------------------------------- 回放


def test_playback(cli):
    """
    回放路径（/cam/playback）—— 与实时共用同一套发送线程与打包器，
    但帧源不同、且时间戳语义不同，所以要单独验。

    重点验证重构中改动过的三处：
      · 带正文的 DESCRIBE（SDP）—— 已由 test_handshake 覆盖同一机制
      · Range 回显：带结束时刻时应回 "npt=A-B"（原为死表达式，恒回 "A-"）
      · 回放暂停后 Range 上报当前 NPT 位置（VLC 用它显示进度条）
    """
    print("\n\033[36m⑥ 回放路径（/cam/playback）\033[0m")

    code, hdr, head, body, raw = cli.request("DESCRIBE",
                                             ["Accept: application/sdp"])
    check(code == 200, "DESCRIBE /cam/playback → 200（未配置时应为 404）")
    check("sprop-parameter-sets" in body or "m=video" in body,
          "SDP 正文含媒体描述")

    code, hdr, head, body, raw = cli.request(
        "SETUP", ["Transport: RTP/AVP/TCP;unicast;interleaved=0-1"])
    check(code == 200, "SETUP → 200")

    # ★ 带结束时刻的 Range：应回显 "npt=A-B"
    code, hdr, head, body, raw = cli.request("PLAY",
                                             ["Range: npt=0.000-10.000"])
    check(code == 200, "PLAY Range: npt=0-10 → 200")
    rng = hdr.get("range", "")
    print("      Range 回显: %r" % rng)
    check("-" in rng, "响应含 Range 头")
    check(re.search(r"npt=[\d.]+-[\d.]+", rng) is not None,
          "★★ 带结束时刻的 Range 被正确回显为 npt=A-B"
          "（原实现是死表达式 `? \"\" : \"\"`，恒回 A-）")

    frames = cli.read_frames(30)
    check(len(frames) >= 30, "回放读到 %d 个包" % len(frames))
    if frames:
        seqs = [f[0] for f in frames]
        jumps = [(seqs[i], seqs[i + 1]) for i in range(len(seqs) - 1)
                 if (seqs[i + 1] - seqs[i]) % 65536 != 1]
        check(not jumps, "回放 RTP 序列号连续（%d 处跳变）" % len(jumps))

    # ★ 继续读到时间轴真正前进为止 —— 回放首帧是关键帧，
    #   它的相对时间戳就是 0（1 个关键帧可能就有 30+ 个 RTP 分片），
    #   所以只读 30 个包时 NPT 必然是 0，测不出"进度是否被记录"。
    #   回放限速到实时（33ms/帧），故这里要等约 1 秒。
    more = cli.drain_frames(1.5)
    print("      续读 %d 包（累计 %d）" % (len(more), len(frames) + len(more)))

    # ★ 回放暂停：应上报当前 NPT 位置
    code, hdr, head, body, raw = cli.request("PAUSE")
    check(code == 200, "回放 PAUSE → 200")
    rng = hdr.get("range", "")
    print("      PAUSE Range 回显: %r" % rng)
    check(re.search(r"npt=[\d.]+-", rng) is not None,
          "★★ PAUSE 上报了当前 NPT 位置"
          "（RFC 2326 §12.6；不报的话 VLC 进度条停在 0）")
    if rng:
        m = re.search(r"npt=([\d.]+)-", rng)
        if m:
            check(float(m.group(1)) > 0.0,
                  "★ 上报的 NPT 位置 > 0（%.3f），说明真的记录了进度"
                  % float(m.group(1)))

    frames = cli.drain_frames(0.8)
    check(not frames, "回放 PAUSE 后停止推流（%d 包）" % len(frames))

    code, hdr, head, body, raw = cli.request("PLAY", ["Range: npt=0.000-"])
    check(code == 200, "回放恢复 PLAY → 200")

    code, hdr, head, body, raw = cli.request("TEARDOWN")
    check(code == 200, "TEARDOWN → 200")


# ---------------------------------------------------------------- main


def main():
    global G_FAILS          # ★ 必须声明：下面的 except 分支会写它，
                            #   否则它在本函数里变成局部变量 → UnboundLocalError

    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.0.158")
    ap.add_argument("--port", type=int, default=554)
    ap.add_argument("--path", default="/cam/main")
    ap.add_argument("--skip-pause", action="store_true")
    ap.add_argument("--playback", action="store_true",
                    help="只测回放路径（/cam/playback）")
    opt = ap.parse_args()

    print("\n" + "=" * 64)
    print("  RTSP 服务端验证  rtsp://%s:%d%s" % (opt.host, opt.port, opt.path))
    print("=" * 64)

    cli = RtspClient(opt.host, opt.port, opt.path)
    try:
        cli.connect()
        print("\n  已连接")

        if opt.playback:
            # 回放：DESCRIBE 必须打 /cam/playback
            cli.url = "rtsp://%s:%d/cam/playback" % (opt.host, opt.port)
            test_playback(cli)
        else:
            test_handshake(cli)
            frames = test_play_interleave(cli)

            if not opt.skip_pause:
                last = test_pause_stops(cli, frames)
                test_resume_seq(cli, last)

            test_keepalive(cli)

    except AssertionError as exc:
        print("\n  \033[31m断言失败：\033[0m%s" % exc)
        G_FAILS += 1
    except Exception as exc:            # noqa: BLE001 - 测试脚本要报全
        print("\n  \033[31m异常：\033[0m%s: %s" % (type(exc).__name__, exc))
        G_FAILS += 1
    finally:
        cli.close()

    print("\n" + "-" * 64)
    if G_FAILS == 0:
        print("  \033[32m全部通过：%d 项检查\033[0m" % G_CHECKS)
    else:
        print("  \033[31m失败 %d / %d 项\033[0m" % (G_FAILS, G_CHECKS))
    print("-" * 64 + "\n")

    return 0 if G_FAILS == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
