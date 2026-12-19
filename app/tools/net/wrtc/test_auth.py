#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""观看者认证 / TURN 临时凭据 —— 自测（18 项）

跑法：
    python3 test_auth.py            # 起临时服务（端口 18xxx）跑全部用例
    python3 test_auth.py -v         # 带服务端日志

设计原则（和 test_signaling.py 一致）：
  · **每条拒绝类用例都要有对应的"该通过"用例**，否则测试可能是
    "什么都拒绝"的假绿 —— 那种实现也能让所有拒绝类断言通过。
  · 关键用例必须能做**对照组**：注释掉一处校验后，
    必须精确地看到对应用例变红（见文件尾的说明）。
"""

import argparse
import asyncio
import json
import sys
import time

try:
    import websockets
except ImportError:
    sys.stderr.write("缺少依赖 websockets，请先：pip3 install websockets\n")
    sys.exit(1)

HOST = "127.0.0.1"
PORT = 18471
BASE = "http://%s:%d" % (HOST, PORT)
WS_URL = "ws://%s:%d/ws" % (HOST, PORT)

# ★★ 跨版本兼容（和 test_signaling.py 同一套坑）：
#    websockets 13.x 用 `extra_headers=`，14+ 改名为 `additional_headers=`。
#    服务器是 16.1.1，开发机是 13.1 —— 写死任一边都会在另一边报
#    "unexpected keyword argument"。
_WS_VER = tuple(int(x) for x in websockets.__version__.split(".")[:2])
_HDR_KW = ("additional_headers" if _WS_VER >= (14, 0) else "extra_headers")


def dev_headers(token: str) -> dict:
    return {_HDR_KW: {"X-Device-Token": token}}

DEV_TOKEN = "devtok-for-test"
ACCESS_CODE = "TESTCODE42"
AUTH_SECRET = "fixed-secret-for-test"
# ★ 故意设成 2 秒：过期用例不用等太久
TOKEN_TTL = 2
# ★ 故意设成 2 秒：超时用例不用等 5 秒
AUTH_TIMEOUT = 2

_ok = 0
_fail = 0


def ok(name: str) -> None:
    global _ok
    _ok += 1
    print("    \u2713 %s" % name)


def bad(name: str, detail: str = "") -> None:
    global _fail
    _fail += 1
    print("    \u2717 %s%s" % (name, ("  ← " + detail) if detail else ""))


def check(cond: bool, name: str, detail: str = "") -> bool:
    if cond:
        ok(name)
    else:
        bad(name, detail)
    return cond


# ---------------------------------------------------------------------------
# HTTP 辅助（用标准库，避免引依赖）
# ---------------------------------------------------------------------------

def http_get(path: str, headers: dict = None):
    """发一个 GET，返回 (status, body_text)。同步阻塞，测试里够用。"""
    import http.client
    conn = http.client.HTTPConnection(HOST, PORT, timeout=10)
    try:
        conn.request("GET", path, headers=headers or {})
        resp = conn.getresponse()
        return resp.status, resp.read().decode("utf-8", "replace")
    finally:
        conn.close()


def get_token() -> str:
    status, body = http_get("/api/auth",
                            {"Authorization": "Bearer " + ACCESS_CODE})
    if status != 200:
        return ""
    try:
        return json.loads(body).get("token", "")
    except ValueError:
        return ""


def ws_url(**query) -> str:
    from urllib.parse import urlencode
    q = urlencode(query)
    return WS_URL + ("?" + q if q else "")


async def close_code_of(ws, timeout=6.0):
    """等对端关连接，返回 close code。

    ★ 不用 `asyncio.timeout`（3.11+）—— 开发机是 3.8，服务器是 3.10，
      两边都没有。用 `wait_for` 逐次收，直到超时或断开。
    """
    end = time.time() + timeout
    while True:
        left = end - time.time()
        if left <= 0:
            return None
        try:
            await asyncio.wait_for(ws.recv(), timeout=left)
        except asyncio.TimeoutError:
            return None
        except websockets.ConnectionClosed:
            return ws.close_code
        except Exception:                              # noqa: BLE001
            return ws.close_code


# ---------------------------------------------------------------------------
# 用例
# ---------------------------------------------------------------------------

async def case_auth_api():
    print("\n=== \u2460 /api/auth：访问码换 token ===")

    status, body = http_get("/api/auth",
                            {"Authorization": "Bearer " + ACCESS_CODE})
    check(status == 200, "正确访问码 -> 200", "got %s" % status)

    data = {}
    try:
        data = json.loads(body)
    except ValueError:
        pass
    check(bool(data.get("token")), "响应里带 token")
    check(isinstance(data.get("exp"), int) and data["exp"] > time.time(),
          "exp 是未来的时间戳")
    check(data.get("ttl") == TOKEN_TTL, "ttl 与服务端一致",
          "got %r want %r" % (data.get("ttl"), TOKEN_TTL))

    tok = data.get("token", "")
    check(tok.count(".") == 1, "token 形如 payload.signature",
          "got %r" % tok[:40])

    status, _ = http_get("/api/auth", {"Authorization": "Bearer WRONGCODE"})
    check(status == 401, "错误访问码 -> 401", "got %s" % status)

    status, _ = http_get("/api/auth")
    check(status == 401, "没有 Authorization 头 -> 401", "got %s" % status)

    status, _ = http_get("/api/auth", {"Authorization": "Basic " + ACCESS_CODE})
    check(status == 401, "认证方案不是 Bearer -> 401", "got %s" % status)


async def case_ws_accept():
    print("\n=== \u2461 合法 token -> 允许观看 ===")

    tok = get_token()
    if not check(bool(tok), "先拿到 token"):
        return

    async with websockets.connect(ws_url(role="viewer", device="cam-x"),
                                  open_timeout=10) as ws:
        await ws.send(json.dumps({"type": "auth", "token": tok}))
        raw = await asyncio.wait_for(ws.recv(), timeout=8)
        msg = json.loads(raw)
        check(msg.get("type") == "authed",
              "收到 authed（认证通过）", "got %r" % raw[:80])
        check(isinstance(msg.get("exp"), int) and msg["exp"] > time.time(),
              "authed 里回带 exp")

        # ★ 认证通过后必须还能正常用（否则是"只拒绝、不给用"的假绿）
        await ws.send(json.dumps({"type": "offer", "device": "cam-x",
                                  "sdp": "v=0\r\n"}))
        raw = await asyncio.wait_for(ws.recv(), timeout=8)
        msg = json.loads(raw)
        check(msg.get("type") == "device-offline",
              "认证后能正常走业务（此处设备不在线 -> device-offline）",
              "got %r" % raw[:80])


async def case_ws_reject():
    print("\n=== \u2462 非法 token -> 拒绝 ===")

    tok = get_token()
    if not tok:
        bad("无法继续：拿不到 token")
        return

    payload, sig = tok.split(".", 1)

    # --- 签名被改 ---
    tampered = payload + "." + ("A" if sig[0] != "A" else "B") + sig[1:]
    async with websockets.connect(ws_url(role="viewer"), open_timeout=10) as ws:
        await ws.send(json.dumps({"type": "auth", "token": tampered}))
        code = await close_code_of(ws)
        check(code == 4003, "篡改签名 -> close 4003", "got %r" % code)

    # --- payload 被改（签名对不上）---
    import base64
    forged = base64.urlsafe_b64encode(
        json.dumps({"sub": "viewer", "exp": 9999999999}).encode()
    ).decode().rstrip("=")
    async with websockets.connect(ws_url(role="viewer"), open_timeout=10) as ws:
        await ws.send(json.dumps({"type": "auth", "token": forged + "." + sig}))
        code = await close_code_of(ws)
        check(code == 4003, "伪造 payload（把 exp 改成 2100 年）-> close 4003",
              "got %r" % code)

    # --- 空 token ---
    async with websockets.connect(ws_url(role="viewer"), open_timeout=10) as ws:
        await ws.send(json.dumps({"type": "auth", "token": ""}))
        code = await close_code_of(ws)
        check(code == 4003, "空 token -> close 4003", "got %r" % code)

    # --- 结构不对 ---
    async with websockets.connect(ws_url(role="viewer"), open_timeout=10) as ws:
        await ws.send(json.dumps({"type": "auth", "token": "nodot"}))
        code = await close_code_of(ws)
        check(code == 4003, "没有分隔点的 token -> close 4003", "got %r" % code)


async def case_first_msg_must_be_auth():
    print("\n=== \u2463 首条消息必须是 auth ===")

    # ★ 老前端会一上来就发 offer —— 必须拒绝，否则等于没认证
    async with websockets.connect(ws_url(role="viewer", device="cam-x"),
                                  open_timeout=10) as ws:
        await ws.send(json.dumps({"type": "offer", "device": "cam-x",
                                  "sdp": "v=0\r\n"}))
        code = await close_code_of(ws)
        check(code == 4003, "首条直接发 offer -> close 4003", "got %r" % code)

    # 什么都不发 -> 超时
    t0 = time.time()
    async with websockets.connect(ws_url(role="viewer"), open_timeout=10) as ws:
        code = await close_code_of(ws, timeout=AUTH_TIMEOUT + 6)
        spent = time.time() - t0
        check(code == 4003, "不发任何消息 -> close 4003", "got %r" % code)
        check(spent >= AUTH_TIMEOUT * 0.8,
              "确实是等满 %ds 超时才断（不是秒断）" % AUTH_TIMEOUT,
              "%.1fs" % spent)


async def case_expiry():
    print("\n=== \u2464 token 过期 ===")

    tok = get_token()
    if not check(bool(tok), "先拿到 token"):
        return

    # 先确认它是好的
    async with websockets.connect(ws_url(role="viewer"), open_timeout=10) as ws:
        await ws.send(json.dumps({"type": "auth", "token": tok}))
        msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=8))
        check(msg.get("type") == "authed", "刚签发的 token 可用")

    await asyncio.sleep(TOKEN_TTL + 1.5)

    async with websockets.connect(ws_url(role="viewer"), open_timeout=10) as ws:
        await ws.send(json.dumps({"type": "auth", "token": tok}))
        code = await close_code_of(ws)
        check(code == 4003, "%ds 后同一 token 失效 -> close 4003" % TOKEN_TTL,
              "got %r" % code)


async def case_rate_limit():
    print("\n=== \u2465 暴力破解限速 ===")

    # 先把可能的旧计数清掉：用正确访问码成功一次
    http_get("/api/auth", {"Authorization": "Bearer " + ACCESS_CODE})

    codes = []
    for _ in range(6):
        status, _ = http_get("/api/auth",
                             {"Authorization": "Bearer WRONG"})
        codes.append(status)

    check(codes[:4] == [401] * 4, "前几次错误访问码 -> 401", str(codes))
    check(429 in codes, "连续失败后出现 429（已锁定）", str(codes))

    # ★ 锁定期间**正确**访问码也应该被拒 —— 否则限速可被合法请求绕过
    status, _ = http_get("/api/auth",
                         {"Authorization": "Bearer " + ACCESS_CODE})
    check(status == 429, "锁定期内正确访问码也被拒 -> 429", "got %s" % status)


async def case_device_unaffected():
    print("\n=== \u2466 设备侧不受影响（回归） ===")

    async with websockets.connect(
            ws_url(role="device", id="cam-auth-test"),
            open_timeout=10, **dev_headers(DEV_TOKEN)) as dev:
        raw = await asyncio.wait_for(dev.recv(), timeout=8)
        msg = json.loads(raw)
        check(msg.get("type") == "welcome",
              "设备无需 viewer 认证即可注册", "got %r" % raw[:80])

        await dev.send(json.dumps({"type": "hello", "id": "cam-auth-test",
                                   "version": "1.0"}))

        # 拿一个合法 viewer，走完整转发链路
        tok = get_token()
        if not check(bool(tok), "拿到 viewer token"):
            return
        async with websockets.connect(ws_url(role="viewer"), open_timeout=10) as ws:
            await ws.send(json.dumps({"type": "auth", "token": tok}))
            m = json.loads(await asyncio.wait_for(ws.recv(), timeout=8))
            if m.get("type") != "authed":
                bad("viewer 认证失败，后续无法验证", str(m)[:80])
                return

            await ws.send(json.dumps({"type": "offer", "device": "cam-auth-test",
                                      "sdp": "v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\n"}))
            fwd = json.loads(await asyncio.wait_for(dev.recv(), timeout=8))
            check(fwd.get("type") == "offer",
                  "★ 认证后 offer 正常转发到设备", "got %r" % str(fwd)[:80])

            await dev.send(json.dumps({"type": "answer",
                                       "session": fwd.get("session"),
                                       "sdp": "v=0\r\nm=video 9 ...\r\n"}))
            ans = json.loads(await asyncio.wait_for(ws.recv(), timeout=8))
            check(ans.get("type") == "answer",
                  "★ answer 正常回给观看者", "got %r" % str(ans)[:80])


async def case_no_access_code():
    print("\n=== \u2467 未配置访问码 -> 全部拒绝（安全默认） ===")

    import subprocess
    port2 = PORT + 1
    proc = subprocess.Popen(
        [sys.executable, "signaling_server.py", "--host", HOST,
         "--port", str(port2), "--token", DEV_TOKEN,
         "--auth-secret", AUTH_SECRET],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        for _ in range(50):
            await asyncio.sleep(0.1)
            try:
                st, _b = _http_get_port(port2, "/api/auth")
                break
            except Exception:                          # noqa: BLE001
                continue
        else:
            bad("第二个服务起不来，跳过")
            return

        st, _b = _http_get_port(port2, "/api/auth",
                                {"Authorization": "Bearer anything"})
        check(st == 503, "/api/auth -> 503（服务端未配置访问码）",
              "got %s" % st)

        url = "ws://%s:%d/ws?role=viewer" % (HOST, port2)
        async with websockets.connect(url, open_timeout=10) as ws:
            code = await close_code_of(ws)
            check(code == 4003, "viewer 连接直接拒绝 -> close 4003",
                  "got %r" % code)
    finally:
        proc.terminate()
        proc.wait(timeout=10)


def _http_get_port(port: int, path: str, headers: dict = None):
    import http.client
    conn = http.client.HTTPConnection(HOST, port, timeout=5)
    try:
        conn.request("GET", path, headers=headers or {})
        resp = conn.getresponse()
        return resp.status, resp.read().decode("utf-8", "replace")
    finally:
        conn.close()


# ---------------------------------------------------------------------------
# 主流程
# ---------------------------------------------------------------------------

async def run_all(show_server_log: bool) -> int:
    import os
    import subprocess

    here = os.path.dirname(os.path.abspath(__file__))
    sout = None if show_server_log else subprocess.DEVNULL
    server = subprocess.Popen(
        [sys.executable, "signaling_server.py",
         "--host", HOST, "--port", str(PORT),
         "--token", DEV_TOKEN,
         "--access-code", ACCESS_CODE,
         "--auth-secret", AUTH_SECRET,
         "--auth-ttl", str(TOKEN_TTL),
         "--auth-timeout", str(AUTH_TIMEOUT)],
        stdout=sout, stderr=sout, cwd=here)

    try:
        for _ in range(60):
            await asyncio.sleep(0.1)
            try:
                ws = await websockets.connect(ws_url(), open_timeout=3)
                await ws.close()
                break
            except Exception:                          # noqa: BLE001
                continue
        else:
            print("!! 服务端起不来")
            return 1

        await case_auth_api()
        await case_ws_accept()
        await case_ws_reject()
        await case_first_msg_must_be_auth()
        await case_expiry()
        await case_device_unaffected()
        await case_no_access_code()
        # ★★ 限速**必须最后跑**：它会把来源 IP 锁 60 秒，
        #    之后的任何用例都拿不到 token。
        #    （第一版把它排在 ⑦ 前面，结果设备转发用例拿到空 token 直接崩）
        await case_rate_limit()
    finally:
        server.terminate()
        try:
            server.wait(timeout=10)
        except subprocess.TimeoutExpired:
            server.kill()

    print("\n" + "=" * 56)
    if _fail == 0:
        print("  \u2605 全部通过：%d 项检查" % _ok)
    else:
        print("  \u2717 失败 %d 项 / 共 %d 项" % (_fail, _ok + _fail))
    print("=" * 56)
    return 0 if _fail == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("-v", "--verbose", action="store_true",
                    help="显示服务端日志")
    args = ap.parse_args()
    return asyncio.run(run_all(args.verbose))


if __name__ == "__main__":
    sys.exit(main())
