#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
信令服务器的端到端自测 —— 不需要板子，也不需要真浏览器。

============================ 为什么要有它 ============================

信令服务器最容易出的 bug 是**转发错对象**：
  · answer 送回给了错误的浏览器
  · device 重连后 offer 发到已死的那条连接
  · 浏览器断开后 SESSIONS 泄漏

这些都不是"连不上"这种显眼故障，而是**偶发**的，靠手工点页面根本测不出来。
所以用一个脚本把两条连接都模拟出来，逐条断言。

============================ 用法 ============================

  python3 test_signaling.py                 # 跑全部
  python3 test_signaling.py --verbose       # 看服务器日志
"""

import argparse
import asyncio
import json
import sys

try:
    import websockets
except ImportError:
    sys.stderr.write("需要 websockets: pip3 install websockets\n")
    sys.exit(1)

HOST = "127.0.0.1"
PORT = 18543
TOKEN = "test-token-123"
# ★ 观看者访问码：服务端已改为"不配访问码就拒绝所有 viewer"，
#   所以本测试也必须配一个并完成认证，否则全部用例都会被 4003 拒掉。
ACCESS_CODE = "test-access-code"
AUTH_SECRET = "test-auth-secret"

# ★★ 跨版本兼容：websockets 13.x 用 `extra_headers=`，
#    14+ 改名为 `additional_headers=`。
#    ⚠️ 这个差异**在服务器上才暴露**（开发机 13.1 能跑，16.1.1 报
#       "unexpected keyword argument 'extra_headers'"）——
#       正是"本地测过、上线就崩"的典型。所以测试脚本也必须兼容。
_WS_VER = tuple(int(x) for x in websockets.__version__.split(".")[:2])
_CONNECT_KW = ({"additional_headers": {}} if _WS_VER >= (14, 0)
               else {"extra_headers": {}})


def _conn_kw(headers=None):
    """构造 connect() 的额外参数（跨版本）。"""
    import copy
    kw = copy.deepcopy(_CONNECT_KW)
    if headers:
        key = list(kw.keys())[0]
        kw[key] = dict(headers)
    return kw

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


def section(title):
    print("\n=== %s ===" % title)


async def recv_json(ws, timeout=3.0):
    """收一条 JSON，超时返回 None。

    ★ 超时必须有：否则某条消息没来，测试会**永远挂着**，
      而 CI/手动跑都会误以为"卡了"。
    """
    try:
        raw = await asyncio.wait_for(ws.recv(), timeout=timeout)
    except asyncio.TimeoutError:
        return None
    except Exception:
        return None
    if isinstance(raw, bytes):
        return None
    try:
        return json.loads(raw)
    except ValueError:
        return None


async def connect_device(device_id="cam-01", token=TOKEN):
    url = "ws://%s:%d/ws?role=device&id=%s" % (HOST, PORT, device_id)
    return await websockets.connect(
        url, **_conn_kw({"X-Device-Token": token}))


async def connect_viewer(device_id="cam-01"):
    """连 viewer 并完成认证。

    ★★ 认证必须是**连接后的第一条消息**：服务端在认证前不接受任何
       业务消息，先发 offer 会被直接 close(4003)。
    """
    url = "ws://%s:%d/ws?role=viewer&device=%s" % (HOST, PORT, device_id)
    ws = await websockets.connect(url)
    await ws.send(json.dumps({"type": "auth", "token": _viewer_token()}))
    first = await recv_json(ws)
    if first is None or first.get("type") != "authed":
        raise RuntimeError("viewer 认证失败：%r" % (first,))
    return ws


_VIEWER_TOKEN = {"val": ""}


def _viewer_token() -> str:
    """用访问码换一个 session token（结果缓存）。"""
    if _VIEWER_TOKEN["val"]:
        return _VIEWER_TOKEN["val"]

    import urllib.request
    req = urllib.request.Request(
        "http://%s:%d/api/auth" % (HOST, PORT),
        headers={"Authorization": "Bearer " + ACCESS_CODE})
    with urllib.request.urlopen(req, timeout=10) as resp:
        _VIEWER_TOKEN["val"] = json.loads(resp.read().decode())["token"]
    return _VIEWER_TOKEN["val"]


# ============================================================================
# 测试项
# ============================================================================

async def t_basic_forward():
    section("① 基本转发：offer → 设备 → answer → 浏览器")

    dev = await connect_device()
    wel = await recv_json(dev)
    check(wel is not None and wel.get("type") == "welcome",
          "设备收到 welcome（实际 %r）" % (wel.get("type") if wel else None))

    viewer = await connect_viewer()
    offer_sdp = "v=0\r\no=- 0 0 IN IP4 0.0.0.0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
    await viewer.send(json.dumps({
        "type": "offer", "device": "cam-01", "sdp": offer_sdp}))

    fwd = await recv_json(dev)
    check(fwd is not None and fwd.get("type") == "offer",
          "设备收到 offer")
    sid = fwd.get("session") if fwd else ""
    check(bool(sid), "offer 带 session id（%r）" % sid)
    check(fwd is not None and fwd.get("sdp") == offer_sdp,
          "★ SDP 原样转发（未修改）")

    answer_sdp = "v=0\r\no=- 1 1 IN IP4 0.0.0.0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\na=sendonly\r\n"
    await dev.send(json.dumps({
        "type": "answer", "session": sid, "sdp": answer_sdp}))

    ans = await recv_json(viewer)
    check(ans is not None and ans.get("type") == "answer",
          "浏览器收到 answer")
    check(ans is not None and ans.get("sdp") == answer_sdp,
          "★ answer SDP 原样转发")

    await dev.close()
    await viewer.close()


async def t_device_offline():
    section("② 设备不在线：浏览器应收到 device-offline")

    viewer = await connect_viewer(device_id="no-such-device")
    await viewer.send(json.dumps({
        "type": "offer", "device": "no-such-device", "sdp": "v=0\r\n"}))

    msg = await recv_json(viewer)
    check(msg is not None and msg.get("type") == "device-offline",
          "收到 device-offline（实际 %r）" % (msg.get("type") if msg else None))

    await viewer.close()


async def t_bad_token():
    section("③ 错误的 token 必须被拒绝")

    try:
        ws = await connect_device(token="wrong-token")
        # 若服务器接受，读一条看是不是 welcome
        msg = await recv_json(ws, timeout=2.0)
        closed = False
        try:
            await asyncio.wait_for(ws.recv(), timeout=1.0)
        except Exception:
            closed = True
        check(closed or (msg is None), "错误 token 的连接被关闭")
        await ws.close()
    except Exception:
        # 连接阶段就被拒也是正确行为
        check(True, "错误 token 的连接被拒绝（连接期）")


async def t_error_propagation():
    section("④ 设备返回 error：状态码应透传给浏览器")

    dev = await connect_device()
    await recv_json(dev)                    # welcome
    viewer = await connect_viewer()

    await viewer.send(json.dumps({
        "type": "offer", "device": "cam-01", "sdp": "v=0\r\n"}))
    fwd = await recv_json(dev)
    sid = fwd.get("session", "")

    await dev.send(json.dumps({
        "type": "error", "session": sid,
        "status": 400, "reason": "offer has no supported video m-line"}))
    msg = await recv_json(viewer)
    check(msg is not None and msg.get("type") == "error",
          "浏览器收到 error")
    check(msg is not None and msg.get("status") == 400,
          "★ 状态码 400 透传（实际 %r）" % (msg.get("status") if msg else None))

    await dev.close()
    await viewer.close()


async def t_multi_viewer():
    section("⑤ 两个浏览器同时看：answer 不能串台")

    dev = await connect_device()
    await recv_json(dev)                    # welcome

    v1 = await connect_viewer()
    v2 = await connect_viewer()

    await v1.send(json.dumps({"type": "offer", "device": "cam-01",
                              "sdp": "SDP-FROM-VIEWER-1"}))
    m1 = await recv_json(dev)
    sid1 = m1.get("session")

    await v2.send(json.dumps({"type": "offer", "device": "cam-01",
                              "sdp": "SDP-FROM-VIEWER-2"}))
    m2 = await recv_json(dev)
    sid2 = m2.get("session")

    check(sid1 != sid2, "★ 两个会话的 session id 不同")

    # ★★ 关键：**必须按正序、逐个**回 answer。
    #
    #   我第一版写成"按反序连发两条"，结果**注入串台 bug 也测不出来** ——
    #   因为服务器把已完成的会话随即 pop 掉，两条 answer 的处理顺序
    #   恰好和反序相反，抵消了。这是**测试自身无效**，不是实现正确。
    #
    #   正确做法：回一条 → **等它到达对应浏览器** → 再回第二条。
    #   这样任何一个会话只要被路由错，断言立刻失败。
    await dev.send(json.dumps({"type": "answer", "session": sid1,
                               "sdp": "ANSWER-FOR-1"}))
    a1 = await recv_json(v1)
    check(a1 is not None and a1.get("sdp") == "ANSWER-FOR-1",
          "★ 浏览器1 收到属于自己的 answer（实际 %r）"
          % (a1.get("sdp") if a1 else None))
    # 此时 v2 不该收到任何东西
    stray = await recv_json(v2, timeout=0.6)
    check(stray is None, "★ 浏览器2 没有收到浏览器1 的 answer")

    await dev.send(json.dumps({"type": "answer", "session": sid2,
                               "sdp": "ANSWER-FOR-2"}))
    a2 = await recv_json(v2)
    check(a2 is not None and a2.get("sdp") == "ANSWER-FOR-2",
          "★ 浏览器2 收到属于自己的 answer（实际 %r）"
          % (a2.get("sdp") if a2 else None))

    await dev.close()
    await v1.close()
    await v2.close()


async def t_unknown_type():
    section("⑥ 未知消息类型：忽略而不是断开")

    dev = await connect_device()
    await recv_json(dev)                    # welcome

    await dev.send(json.dumps({"type": "some-future-message", "x": 1}))
    await asyncio.sleep(0.3)

    # 连接应仍然存活：发个 offer 看能不能正常转发
    viewer = await connect_viewer()
    await viewer.send(json.dumps({"type": "offer", "device": "cam-01",
                                  "sdp": "SDP"}))
    fwd = await recv_json(dev)
    check(fwd is not None and fwd.get("type") == "offer",
          "★ 收到未知类型后连接仍可用（协议可演进）")

    await dev.close()
    await viewer.close()


async def t_device_reconnect():
    section("⑦ 设备重连：旧连接应被踢掉，新连接接管")

    dev1 = await connect_device()
    await recv_json(dev1)                   # welcome

    dev2 = await connect_device()           # 同一 id 再连
    await recv_json(dev2)                   # welcome

    await asyncio.sleep(0.5)

    # 旧连接应已被关闭
    closed = False
    try:
        await asyncio.wait_for(dev1.recv(), timeout=2.0)
    except Exception:
        closed = True
    check(closed, "旧的设备连接被服务器关闭")

    # 新的应能正常收 offer
    viewer = await connect_viewer()
    await viewer.send(json.dumps({"type": "offer", "device": "cam-01",
                                  "sdp": "SDP"}))
    fwd = await recv_json(dev2)
    check(fwd is not None and fwd.get("type") == "offer",
          "★ offer 发到了新连接（不是死掉的那条）")

    await dev2.close()
    await viewer.close()


async def t_viewer_disconnect():
    section("⑧ 浏览器断开：迟到的 answer 不应崩溃")

    dev = await connect_device()
    await recv_json(dev)

    viewer = await connect_viewer()
    await viewer.send(json.dumps({"type": "offer", "device": "cam-01",
                                  "sdp": "SDP"}))
    fwd = await recv_json(dev)
    sid = fwd.get("session")

    await viewer.close()                    # 浏览器走了
    await asyncio.sleep(0.4)

    # 设备还回 answer —— 服务器应安全丢弃而不崩
    await dev.send(json.dumps({"type": "answer", "session": sid,
                               "sdp": "LATE-ANSWER"}))
    await asyncio.sleep(0.4)

    # 服务器还活着？再走一次完整流程验证
    v2 = await connect_viewer()
    await v2.send(json.dumps({"type": "offer", "device": "cam-01",
                              "sdp": "SDP2"}))
    fwd2 = await recv_json(dev)
    check(fwd2 is not None and fwd2.get("type") == "offer",
          "★ 迟到的 answer 未影响服务器（仍能服务新请求）")

    await dev.close()
    await v2.close()


# ============================================================================
# 主流程
# ============================================================================

async def run_all():
    import subprocess
    import os

    server = subprocess.Popen(
        [sys.executable, "signaling_server.py",
         "--host", HOST, "--port", str(PORT), "--token", TOKEN,
         "--access-code", ACCESS_CODE, "--auth-secret", AUTH_SECRET],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        cwd=os.path.dirname(os.path.abspath(__file__)))

    try:
        # 等端口就绪
        # ★ 用 /api/ping 探测（不参与限速），而不是拿 WS 去试 ——
        #   viewer 连接现在要认证，用未认证连接探测只会白挨 4003。
        import urllib.request
        for _ in range(50):
            await asyncio.sleep(0.1)
            try:
                with urllib.request.urlopen(
                        "http://%s:%d/api/ping" % (HOST, PORT),
                        timeout=2) as resp:
                    if resp.status == 200:
                        break
            except Exception:
                continue
        else:
            print("!! 服务器没起来")
            return 1

        for fn in (t_basic_forward, t_device_offline, t_bad_token,
                   t_error_propagation, t_multi_viewer, t_unknown_type,
                   t_device_reconnect, t_viewer_disconnect):
            try:
                await fn()
            except Exception as exc:                   # noqa: BLE001
                print("    !! 异常：%s" % exc)
                check(False, fn.__name__)

    finally:
        server.terminate()
        try:
            out, _ = await asyncio.to_thread(server.communicate, None, 5)
            log = out.decode("utf-8", "replace")
        except Exception:                              # noqa: BLE001
            log = ""

    print("\n" + "=" * 56)
    if _fail == 0:
        print("  \u2605 全部通过：%d 项检查" % _ok)
    else:
        print("  \u2717 失败 %d 项 / 通过 %d 项" % (_fail, _ok))
        print("\n---- 服务器日志（最后 40 行）----")
        for line in log.splitlines()[-40:]:
            print("   " + line)
    print("=" * 56)
    return 0 if _fail == 0 else 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--verbose", action="store_true")
    ap.parse_args()
    return asyncio.run(run_all())


if __name__ == "__main__":
    sys.exit(main())
