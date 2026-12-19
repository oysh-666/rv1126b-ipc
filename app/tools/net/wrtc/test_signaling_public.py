#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
跨公网信令链路的端到端测试（不依赖板子）

  本机(模拟浏览器) ──公网──► 服务器 ──公网──► 本机(模拟设备)

============================ 它验证什么 ============================

前面的 `test_signaling.py` 是在**本机回环**上测服务器逻辑。
但真正上线时，两端都跨公网，会多出这些变量：

  · 公网链路延迟/抖动
  · 服务器 bind 在 0.0.0.0 而不是 127.0.0.1
  · 安全组放行（TCP 8443）
  · **真实 token 鉴权**（本地测试用的是固定假 token）

本脚本用**服务器上真实的 token** 跑一遍，确认这些都对。

============================ 用法 ============================

  python3 test_signaling_public.py --host 139.196.177.95 --port 8443 \\
      --token <从服务器 /opt/signaling/env 取>
"""

import argparse
import asyncio
import json
import sys

try:
    import websockets
except ImportError:
    sys.stderr.write("需要 websockets\n")
    sys.exit(1)

_WS_VER = tuple(int(x) for x in websockets.__version__.split(".")[:2])
_HDR_KEY = "additional_headers" if _WS_VER >= (14, 0) else "extra_headers"

_ok = 0
_fail = 0


def check(cond, what):
    global _ok, _fail
    if cond:
        _ok += 1
        print("    \u2713 %s" % what)
    else:
        _fail += 1
        print("    \u2717 %s" % what)


def section(t):
    print("\n=== %s ===" % t)


async def recv_json(ws, timeout=8.0):
    """★ 公网超时给 8 秒（本地用 3 秒）：跨境一来一回可能几百毫秒，
    再留出服务器处理余量。"""
    try:
        raw = await asyncio.wait_for(ws.recv(), timeout=timeout)
    except Exception:
        return None
    if isinstance(raw, bytes):
        return None
    try:
        return json.loads(raw)
    except ValueError:
        return None


async def main(host, port, token, device_id):
    base = "ws://%s:%d/ws" % (host, port)

    section("\u2460 设备连接与鉴权")
    dev_url = base + "?role=device&id=" + device_id
    dev = await websockets.connect(
        dev_url, open_timeout=12, **{_HDR_KEY: {"X-Device-Token": token}})
    wel = await recv_json(dev)
    check(wel is not None and wel.get("type") == "welcome",
          "设备连接成功并收到 welcome")
    hb = wel.get("heartbeat") if wel else None
    check(isinstance(hb, int) and hb > 0,
          "服务器下发心跳周期（%r 秒）" % hb)

    section("\u2461 错误 token 必须被拒")
    try:
        bad = await websockets.connect(
            base + "?role=device&id=bad-dev", open_timeout=12,
            **{_HDR_KEY: {"X-Device-Token": "definitely-wrong"}})
        # 若连上，应立刻被关闭
        closed = False
        try:
            await asyncio.wait_for(bad.recv(), timeout=4.0)
        except Exception:
            closed = True
        check(closed, "错误 token 的连接被服务器关闭")
        try:
            await bad.close()
        except Exception:
            pass
    except Exception:
        check(True, "错误 token 在连接阶段被拒")

    section("\u2462 公网 offer/answer 转发")
    viewer = await websockets.connect(
        base + "?role=viewer&device=" + device_id, open_timeout=12)

    offer_sdp = ("v=0\r\no=- 1 1 IN IP4 0.0.0.0\r\ns=-\r\n"
                 "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n")
    t0 = asyncio.get_event_loop().time()
    await viewer.send(json.dumps({"type": "offer", "device": device_id,
                                  "sdp": offer_sdp}))
    fwd = await recv_json(dev)
    dt_offer = (asyncio.get_event_loop().time() - t0) * 1000

    check(fwd is not None and fwd.get("type") == "offer",
          "设备收到 offer（公网往返 %.0f ms）" % dt_offer)
    check(fwd is not None and fwd.get("sdp") == offer_sdp,
          "SDP 原样转发（未被服务器改动）")
    sid = fwd.get("session", "") if fwd else ""
    check(bool(sid), "带 session id（%r）" % sid)

    answer_sdp = ("v=0\r\no=- 2 2 IN IP4 0.0.0.0\r\ns=-\r\n"
                  "m=video 9 UDP/TLS/RTP/SAVPF 96\r\na=sendonly\r\n")
    t0 = asyncio.get_event_loop().time()
    await dev.send(json.dumps({"type": "answer", "session": sid,
                               "sdp": answer_sdp}))
    ans = await recv_json(viewer)
    dt_ans = (asyncio.get_event_loop().time() - t0) * 1000

    check(ans is not None and ans.get("type") == "answer",
          "浏览器收到 answer（公网往返 %.0f ms）" % dt_ans)
    check(ans is not None and ans.get("sdp") == answer_sdp,
          "answer SDP 原样转发")

    section("\u2463 大 SDP（接近真实尺寸 8 KB）")
    big = "v=0\r\n" + ("a=x-filler:0123456789abcdef\r\n" * 260)
    check(len(big) > 7000, "构造的 SDP 约 %.1f KB" % (len(big) / 1024.0))
    await viewer.send(json.dumps({"type": "offer", "device": device_id,
                                  "sdp": big}))
    fwd2 = await recv_json(dev)
    check(fwd2 is not None and fwd2.get("sdp") == big,
          "★ 大 SDP 完整送达（%d 字节）" % (len(big) if fwd2 else 0))
    if fwd2:
        await dev.send(json.dumps({"type": "answer",
                                   "session": fwd2.get("session", ""),
                                   "sdp": "ok"}))
        await recv_json(viewer)

    section("\u2464 断线后重连（模拟板子重启）")
    await dev.close()
    await asyncio.sleep(0.8)

    dev2 = await websockets.connect(
        dev_url, open_timeout=12, **{_HDR_KEY: {"X-Device-Token": token}})
    wel2 = await recv_json(dev2)
    check(wel2 is not None and wel2.get("type") == "welcome",
          "设备重连成功")

    await viewer.send(json.dumps({"type": "offer", "device": device_id,
                                  "sdp": "AFTER-RECONNECT"}))
    fwd3 = await recv_json(dev2)
    check(fwd3 is not None and fwd3.get("sdp") == "AFTER-RECONNECT",
          "★ 重连后 offer 送到新连接")

    await dev2.close()
    await viewer.close()

    print("\n" + "=" * 56)
    if _fail == 0:
        print("  \u2605 跨公网全部通过：%d 项检查" % _ok)
    else:
        print("  \u2717 失败 %d 项 / 通过 %d 项" % (_fail, _ok))
    print("=" * 56)
    return 0 if _fail == 0 else 1


def cli():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", required=True)
    ap.add_argument("--port", type=int, default=8443)
    ap.add_argument("--token", required=True)
    ap.add_argument("--device-id", default="cam-pubtest")
    a = ap.parse_args()
    return asyncio.run(main(a.host, a.port, a.token, a.device_id))


if __name__ == "__main__":
    sys.exit(cli())
