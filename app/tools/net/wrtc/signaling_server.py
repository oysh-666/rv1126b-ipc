#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
rv1126b 公网信令服务器 —— WebSocket 反向连接中转

================================ 它做什么 ================================

     板子 ──WS(出向)──► 本服务 ◄──WS── 手机浏览器

只有一件事：**把 SDP 从浏览器转到板子，把 answer 从板子转回浏览器**。
★★ 它**不解析、不修改 SDP** —— 原因见 docs/公网信令-WebSocket协议.md 第八节。

================================ 为什么必须存在 ================================

板子的信令服务是个 HTTP **server**（`:8000`），在 NAT 后面。
公网浏览器连不上它 ⇒ SDP 换不了 ⇒ ICE/TURN 再好也用不上。
让板子**主动连出来**（出向连接所有 NAT 都允许），信令就通了。

============================ 用法 ============================

  # 1) 装依赖
  pip3 install websockets

  # 2) 起服务（先不带 TLS，用 nginx/云负载均衡前置，或仅内网联调）
  python3 signaling_server.py --port 8443 --token 'your-shared-secret'

  # 3) 带 TLS（生产必须）
  python3 signaling_server.py --port 8443 --token '...' \\
      --cert /path/fullchain.pem --key /path/privkey.pem

============================ ★ 已知未做的安全项 ============================
  （与协议文档第十节对应，产品化前必须解决）

  · 浏览器侧**完全没有认证** —— 知道 device id 就能看画面
  · 设备用**预共享 token**（够用但不支持吊销单台）
  · 没有速率限制 —— 恶意 client 可以刷 offer 打满板子的会话槽
  · 没有消息大小上限以外的保护
"""

import argparse
import asyncio
import base64
import hashlib
import hmac
import json
import logging
import secrets
import ssl
import sys
import time
from typing import Dict, Optional

try:
    import websockets
except ImportError:
    sys.stderr.write(
        "缺少依赖 websockets，请先：pip3 install websockets\n")
    sys.exit(1)

# ★★ 类型注解用字符串前向引用，**不在运行时导入** `WebSocketServerProtocol`。
#
#   原因：websockets 14+ 已**弃用**该类（推荐用 `ServerConnection`），
#   在 16.x 上 import 会打出可见警告：
#       DeprecationWarning: WebSocketServerProtocol is deprecated
#   而本服务既要跑在开发机（13.1）又要跑在服务器（16.1），
#   写死任何一边的类名都会在另一边留下噪音。
#
#   ⇒ 完全不用它做运行时类型，只当注解字符串用（不参与求值）。
#     代码里对 ws 只用下面这几个**跨版本都稳定**的成员：
#        await ws.send(str) / await ws.recv() / async for / await ws.close()
#        以及经兼容层访问的 path / headers / remote_address
WS = "WebSocketServerProtocol"


# ============================================================================
# ★★ 跨版本兼容层（websockets 13.x vs 14+）
# ============================================================================
#
# 实测过的差异（开发机 13.1、服务器 16.1.1）：
#
#   项目               13.x                    14+
#   -----------------  -----------------------  -----------------------
#   处理器签名          handler(ws, path)        handler(ws)
#   path               参数                     ws.request.path
#   请求头             ws.request_headers       ws.request.headers
#   额外头参数         extra_headers=           additional_headers=
#
# ★ 为什么要在意：本服务既要在开发机上跑自测，又要在服务器上长期运行，
#   两边版本不同。写死一个版本会导致"本地测过、上线就崩"。

_WS_VERSION = tuple(int(x) for x in websockets.__version__.split(".")[:2])
_WS_NEW_API = _WS_VERSION >= (14, 0)


def _ws_path(ws) -> str:
    """取请求路径（含 query）。"""
    if _WS_NEW_API:
        try:
            return ws.request.path
        except Exception:                              # noqa: BLE001
            return ""
    return getattr(ws, "path", "") or ""


def _ws_header(ws, name: str) -> str:
    """取请求头（大小写不敏感）。"""
    if _WS_NEW_API:
        try:
            return ws.request.headers.get(name, "") or ""
        except Exception:                              # noqa: BLE001
            return ""
    return ws.request_headers.get(name, "") or ""


# ============================================================================
# 常量
# ============================================================================

# ★ 单条消息上限。SDP 约 8 KB，加 JSON 转义后约 10 KB；
#   留 128 KB 余量给将来的字段扩展。
#   ⚠️ 不设上限的话，恶意 client 发一个 1 GB 的帧就能打爆内存。
MAX_MSG_BYTES = 128 * 1024

# ★ 心跳周期（秒）：服务器主动发 ping，设备回 pong。
#   由服务器下发而不是固件写死，方便不改固件就调。
HEARTBEAT_SEC = 20

# ★ 设备列表：id -> device 连接
DEVICES: Dict[str, "DeviceConn"] = {}


# ============================================================================
# ★★ 观看者认证（浏览器侧）
# ============================================================================
#
# 要解决的问题：原来**任何人**知道 device id 就能看画面。
# 摄像头画面属于最不该裸奔的数据，这一条必须先补。
#
# ---- 为什么不直接把固定口令写在 URL 里 ----
#
#   http://host:8443/?device=cam-01&token=SECRET     ← 这样等于没有认证
#
#   URL 会流进：浏览器历史、书签、Referer、服务器访问日志、截图。
#   一旦泄漏就**永久有效**，且改口令要通知所有使用者。
#
# ---- 采用的方案：访问码 → 短期 session token ----
#
#   ① 用户只输一次「访问码」（可撤销、可换）
#   ② 服务端用 HMAC-SHA256 签发带过期时间的 token（默认 8 小时）
#   ③ WebSocket **连接后第一条消息**提交 token（不放 URL）
#   ④ token 过期后重新输码
#
#   好处：
#     · token 不进 URL、不进日志
#     · 有有效期 ⇒ 泄漏的影响是有界的
#     · 不需要账号体系（家庭/小型 IPC 场景撑不起用户表）
#
# ---- token 结构 ----
#
#       base64url({"sub":"viewer","iat":..,"exp":..,"jti":".."}) + "." + base64url(HMAC)
#
#   ★★ 验证顺序必须是「先验签、再解析」。
#      反过来（先 json.loads 再验签）会让未经验证的数据先进入程序，
#      一旦解析逻辑有副作用就是漏洞。这里解析本身无害，但顺序是纪律问题。

# 访问码：空 = 未启用认证（此时**拒绝所有 viewer**，安全默认）
_ACCESS_CODE = ""

# 签名密钥。留空则每次启动随机生成 ⇒ 重启后所有 token 失效
# （对家庭场景可接受；多实例/滚动重启时应通过 --auth-secret 固定）
_AUTH_SECRET: bytes = b""

# token 有效期。8 小时 ≈ 一个工作日，够用又不至于长期有效
AUTH_TTL_SEC = 8 * 3600

# viewer 连上后必须在这么多秒内提交 token，否则断开。
# ★ 不能无限等：否则攻击者可以开一堆连接不发任何东西，白占 fd 和内存。
AUTH_MSG_TIMEOUT_SEC = 5

# ---- 暴力破解限速 ----
#
# ★ 访问码如果能被无限次尝试，长度再长也没意义。
#   策略：同一来源连续失败 AUTH_FAIL_LIMIT 次 → 锁 AUTH_LOCK_SEC 秒。
AUTH_FAIL_LIMIT = 5
AUTH_LOCK_SEC = 60

# peer -> (连续失败次数, 解锁时间戳)
_AUTH_FAILS: Dict[str, list] = {}


def _now() -> int:
    return int(time.time())


def _sign(payload_b64: str) -> str:
    """对 payload 做 HMAC-SHA256，返回 base64url（去掉 padding）。"""
    mac = hmac.new(_AUTH_SECRET, payload_b64.encode("ascii"),
                   hashlib.sha256).digest()
    return base64.urlsafe_b64encode(mac).decode("ascii").rstrip("=")


def _b64e(raw: bytes) -> str:
    return base64.urlsafe_b64encode(raw).decode("ascii").rstrip("=")


def _b64d(text: str) -> bytes:
    """base64url 解码（补回 padding）。"""
    return base64.urlsafe_b64decode(text + "=" * (-len(text) % 4))


def _issue_token() -> tuple:
    """签发一个 viewer token。

    @return (token, 过期时间戳)
    """
    now = _now()
    exp = now + AUTH_TTL_SEC
    payload = json.dumps({"sub": "viewer", "iat": now, "exp": exp,
                          "jti": secrets.token_hex(8)},
                         separators=(",", ":"))
    p = _b64e(payload.encode("utf-8"))
    return p + "." + _sign(p), exp


def _verify_token(token: str) -> Optional[dict]:
    """验证 token。

    @return 通过时返回 claims dict；任何问题返回 None（调用方不区分原因，
            ★ 对外不能透露"签名错"还是"过期"——那等于帮攻击者缩小搜索空间）
    """
    if not token or not _AUTH_SECRET:
        return None

    parts = token.split(".")
    if len(parts) != 2:
        return None

    p, sig = parts

    # ★ 先验签：用 compare_digest 防时序侧信道（普通 == 会在首个不同字节短路）
    if not secrets.compare_digest(sig, _sign(p)):
        return None

    try:
        claims = json.loads(_b64d(p))
    except Exception:                                  # noqa: BLE001
        return None

    if not isinstance(claims, dict):
        return None
    if claims.get("sub") != "viewer":
        return None
    try:
        exp = int(claims.get("exp", 0))
    except (TypeError, ValueError):
        return None
    if exp <= _now():
        return None

    return claims


def _rate_locked(peer: str) -> int:
    """检查该来源是否被锁。

    @return 剩余锁定秒数；0 = 未锁
    """
    item = _AUTH_FAILS.get(peer)
    if item is None:
        return 0

    until = item[1]
    # ★★ 0 是"还没锁过"的哨兵值，**不能**当成"锁已到期"。
    #    第一版就是在这里把 `until - now <= 0` 一律当作到期 → 顺手 pop，
    #    结果每来一次失败就把计数清零，限速永远触发不了
    #    （实测 7 次错误访问码全返回 401，一次 429 都没有）。
    if until <= 0:
        return 0

    left = until - _now()
    if left > 0:
        return left

    _AUTH_FAILS.pop(peer, None)          # 锁确实过期，连带清掉失败计数
    return 0


def _rate_fail(peer: str) -> None:
    item = _AUTH_FAILS.setdefault(peer, [0, 0])
    item[0] += 1
    if item[0] >= AUTH_FAIL_LIMIT:
        item[1] = _now() + AUTH_LOCK_SEC
        item[0] = 0
        log.warning("auth: %s locked for %ds after %d failures",
                    peer, AUTH_LOCK_SEC, AUTH_FAIL_LIMIT)


def _rate_reset(peer: str) -> None:
    _AUTH_FAILS.pop(peer, None)


def _bearer(headers) -> str:
    """从 Authorization 头取 Bearer 令牌。"""
    try:
        val = headers.get("Authorization", "") or ""
    except Exception:                                  # noqa: BLE001
        return ""
    if val.lower().startswith("bearer "):
        return val[7:].strip()
    return ""


# ============================================================================
# ★★ TURN 凭据下发（受观看者认证保护）
# ============================================================================
#
# 要解决的问题：原来 TURN 的用户名/密码是**写死在页面 URL 里**的。
# 任何人拿到那个 URL 就能白用我们的中继带宽（2 Mbps/路，云主机按流量计费），
# 而且改密码要通知所有人。
#
# ---- 为什么不用 coturn 的 use-auth-secret（TURN REST API）----
#
#   那个方案更漂亮：username = "<过期时间戳>:<标识>"，
#   password = base64(HMAC-SHA1(secret, username))，凭据自带有效期。
#
#   **但它与静态 `user=` 互斥**：coturn 开启 use-auth-secret 后，
#   取密钥路径整体切到 secret 派生，不再查静态用户表。
#   实测后果：板子的固定账号立即失改，answer 里只剩 9 个 host 候选
#   （srflx/relay 全部消失）—— 而板子是嵌入式固件，
#   要做到"定期重新申请凭据 + 在会话进行中刷新 TURN allocation"
#   成本很高（GStreamer 的 turn-server 只能在建会话前设置）。
#
# ---- 实际采用的方案：按角色分两个静态用户 ----
#
#       coturn:  user=board-cam01:<板子密码>
#                user=viewer-rw:<浏览器密码>
#
#   · 浏览器那组**只通过 /api/turn 下发**，而该接口要求 viewer token
#   · 两组分离 ⇒ 哪一组泄漏就只改哪一组，不影响另一边
#   · 代价：凭据本身不过期（但只有认证用户能拿到，且可随时吊销）
#
#   ⚠️ 唯一性：板子的密码只存在 /userdata/webrtc/signal.conf（0600），
#      浏览器的密码只存在服务器的 /opt/signaling/turn_viewer_pass（0600）。

_TURN_USER = ""
_TURN_PASS = ""
_TURN_URLS: list = []       # 例：["turn:1.2.3.4:3478?transport=udp", ...]
TURN_TTL_SEC = 3600         # 建议客户端缓存多久（凭据本身不过期）


def _turn_credential(ident: str) -> dict:
    """返回下发给浏览器的 TURN 凭据。

    @param ident 申请者标识（只用于日志，便于从用量反查是谁在用）
    """
    log.debug("turn: issuing credential to %s", ident)
    return {
        "urls": _TURN_URLS,
        "username": _TURN_USER,
        "credential": _TURN_PASS,
        "ttl": TURN_TTL_SEC,
    }



# ============================================================================
# ★★ 静态页面（与 WebSocket 共用同一个端口）
# ============================================================================
#
# 为什么要把页面塞进信令端口，而不是另开一个 8080：
#   ① 每多一个端口，就多一处云安全组 / 防火墙要放行 —— 而这一步
#      恰恰是最容易漏、且报错最不直观的（浏览器只给"连接失败"）。
#   ② 同源（页面和 ws 同 host:port）时，将来上 wss 只要一份证书。
#   ③ 静态页就是个 index.html，没有理由为它单起一个服务。
#
# ★ 路径 `/ws` 留给信令，其余路径当静态文件处理。
WS_PATH = "/ws"
STATIC_DIR = "/opt/signaling/static"


def _load_static(path: str):
    """把 HTTP 路径映射到静态文件。

    @return (status, content_type, body_bytes)；不是可服务的文件时返回 None
    """
    import os

    name = path.split("?", 1)[0]
    if name in ("/", ""):
        name = "/index.html"

    # ★★ 目录穿越防护：只允许单层文件名。
    #   不加的话 `/../../etc/shadow` 就能把系统文件读出去
    #   （http.server 自己会防，但这里是我们手写的映射，得自己防）。
    rel = name.lstrip("/")
    if (not rel) or ("/" in rel) or ("\\" in rel) or (rel in (".", "..")) \
            or (".." in rel):
        return None

    full = os.path.join(STATIC_DIR, rel)
    if not os.path.isfile(full):
        return None

    # ★★ 证书必须给专门的 MIME，否则**手机端根本装不上**。
    #
    #   iOS Safari 只有拿到 `application/x-x509-ca-cert` 才会触发
    #   "此网站正尝试下载配置描述文件" → 设置里才出现「已下载描述文件」。
    #   给 `application/octet-stream` 时它只是把文件丢进「文件」App，
    #   用户在「设置 → 已下载描述文件」里**看不到**，
    #   于是 100% 认为"下载失败/装不了"（实测踩过）。
    #
    #   ⚠️ 刻意**不加** `Content-Disposition: attachment`：
    #      iOS 一旦看到 attachment 就改成"下载到文件 App"，反而不触发安装。
    #   ⚠️ Android 用同一个 MIME 也能识别（Chrome 下载后在
    #      「设置 → 安全 → 加密与凭据 → 安装证书 → CA 证书」里选它）。
    if rel.endswith((".crt", ".cer", ".pem", ".der")):
        ctype = "application/x-x509-ca-cert"
    elif rel.endswith((".html", ".htm")):
        ctype = "text/html; charset=utf-8"
    elif rel.endswith(".txt"):
        ctype = "text/plain; charset=utf-8"
    else:
        ctype = "application/octet-stream"

    try:
        with open(full, "rb") as fh:
            return 200, ctype, fh.read()
    except OSError as exc:
        log.warning("static read failed: %s (%s)", full, exc)
        return None


def _make_process_request():
    """构造 process_request 回调（两代 API 签名完全不同）。

    13.x:  async def cb(path: str, request_headers) -> Optional[(status, headers, body)]
    14+ :  async def cb(connection, request) -> Optional[Response]
    """

    if _WS_NEW_API:
        from websockets.datastructures import Headers
        from websockets.http11 import Response

        async def cb(connection, request):
            path = request.path or ""
            peer = _peer_of(connection)
            if path.split("?", 1)[0] == WS_PATH:
                return None                     # 交给 WS 升级流程

            api = _handle_api(path, request.headers, peer)
            if api is not None:
                _log_http(path, api[0], peer)
                return _mk_response(Response, Headers, api)

            item = _load_static(path)
            if item is None:
                _log_http(path, 404, peer)
                return connection.respond(404, "not found\n")
            _log_http(path, item[0], peer)
            return _mk_response(Response, Headers, item)
    else:
        async def cb(path, request_headers):
            if path.split("?", 1)[0] == WS_PATH:
                return None

            # ⚠️ 13.x 的 process_request 只给 (path, headers)，
            #    **拿不到对端地址** ⇒ 限速只能退化到 "unknown" 这一组
            #    （等价于全局锁）。实际部署的服务器是 16.1，走上面分支。
            api = _handle_api(path, request_headers, "unknown")
            if api is not None:
                _log_http(path, api[0], "unknown")
                return _mk_tuple_response(api)

            item = _load_static(path)
            if item is None:
                _log_http(path, 404, "unknown")
                return (404, [], b"not found\n")
            _log_http(path, item[0], "unknown")
            return _mk_tuple_response(item)

    return cb


_REASON = {200: "OK", 401: "Unauthorized", 404: "Not Found",
           429: "Too Many Requests", 503: "Service Unavailable"}


def _mk_response(Response, Headers, item):
    status, ctype, body = item
    hdrs = Headers()
    hdrs["Content-Type"] = ctype
    hdrs["Content-Length"] = str(len(body))
    hdrs["Cache-Control"] = "no-store"       # 固件迭代期别让浏览器吃缓存
    return Response(status, _REASON.get(status, "OK"), hdrs, body)


def _mk_tuple_response(item):
    status, ctype, body = item
    return (status,
            [("Content-Type", ctype),
             ("Content-Length", str(len(body))),
             ("Cache-Control", "no-store")],
            body)


def _log_http(path: str, status: int, peer: str) -> None:
    """记录一个非 WS 的 HTTP 请求（含路径）。

    ★★ 为什么要单独记：之前只靠 websockets 库自己打的
       `connection rejected (200 OK)`，**没有路径**。
       结果排查时只能看到"有 3 个 200"，分不清是 index.html / api-ping /
       api-turn 哪一个，更判断不出"请求停在哪一步"。
       手机网络出问题时这一条信息往往是唯一线索。

    ★ 不记 HTTP 方法：websockets 16 的 `Request` 对象**没有 method 字段**
      （第一版写了 `request.method` → AttributeError → 整个 process_request
      抛异常 → 退回 500，所有 HTTP 接口当场全挂）。这个服务只有 GET，不记也罢。
    """
    # 静态资源用 DEBUG，避免刷屏；API 请求用 INFO
    lvl = log.info if path.startswith("/api/") else log.debug
    lvl("HTTP %s -> %d (%s)", path, status, peer)


def _peer_of(connection) -> str:
    """从连接对象取对端 IP（限速分组用）。拿不到就归到 unknown。"""
    addr = getattr(connection, "remote_address", None)
    if isinstance(addr, tuple) and addr:
        return str(addr[0])
    return "unknown"


def _json_resp(obj: dict) -> tuple:
    return 200, "application/json; charset=utf-8", \
        json.dumps(obj, ensure_ascii=False).encode("utf-8")


def _err_resp(status: int, text: str) -> tuple:
    return status, "text/plain; charset=utf-8", (text + "\n").encode("utf-8")


def _handle_api(path: str, headers, peer: str):
    """处理 /api/* 请求。

    @return None = 不是 API 路径（交给静态文件）；否则 (status, ctype, body)

    ★ 为什么用 **GET + Authorization 头** 而不是 POST + body：
      `process_request` 阶段拿不到请求体 —— body 还在 socket 里没读，
      要读就得越过框架内部 API 去动 reader，一旦版本变化就崩。
      fetch 能自由设 header，所以把凭证放 header 完全可行，
      而且同样能做到"不进 URL、不进访问日志"。
    """
    name = path.split("?", 1)[0]

    # ★ 页面用它判断"我现在连的是信令服务器还是板子本身"：
    #   板子没有这个路由 → 404；信令服务 → 200。
    #   有这个探测，页面就能**不带任何 URL 参数**工作，
    #   也就不会把 TURN 密码之类的东西写进地址栏。
    #   ⚠️ 必须不参与限速计数，否则页面一探测就把自己锁了。
    if name == "/api/ping":
        return _json_resp({"ok": True, "service": "rv1126b-signaling",
                           "auth": bool(_ACCESS_CODE),
                           "turn": bool(_TURN_USER and _TURN_PASS)})

    if name == "/api/auth":
        return _api_auth(headers, peer)

    if name == "/api/turn":
        return _api_turn(headers)

    return None


def _api_auth(headers, peer: str):
    """用访问码换 session token。"""
    if not _ACCESS_CODE:
        # ★ 安全默认：没配访问码就**谁都不给看**。
        #   反过来（不配 = 放开）是我们这次要消灭的行为。
        return _err_resp(503, "viewer auth not configured on server")

    left = _rate_locked(peer)
    if left > 0:
        log.warning("auth: %s still locked (%ds)", peer, left)
        return _err_resp(429, "too many failures, retry in %ds" % left)

    code = _bearer(headers)
    if (not code) or (not secrets.compare_digest(code, _ACCESS_CODE)):
        _rate_fail(peer)
        log.warning("auth: bad access code from %s", peer)
        return _err_resp(401, "bad access code")

    _rate_reset(peer)
    token, exp = _issue_token()
    log.info("auth: issued viewer token to %s (ttl %ds)", peer, AUTH_TTL_SEC)
    return _json_resp({"token": token, "exp": exp, "ttl": AUTH_TTL_SEC})


def _api_turn(headers):
    """签发 TURN 临时凭据（见 _turn_credential 的说明）。"""
    claims = _verify_token(_bearer(headers))
    if claims is None:
        return _err_resp(401, "bad token")

    if not (_TURN_USER and _TURN_PASS):
        return _err_resp(503, "turn not configured on server")

    cred = _turn_credential(claims.get("jti", "viewer"))
    log.info("turn: issued credential %s (ttl %ds)",
             cred["username"], cred["ttl"])
    return _json_resp(cred)




# ============================================================================
# 日志
# ============================================================================

log = logging.getLogger("signaling")


def setup_log(verbose: bool) -> None:
    """配日志。

    ★ 用 stderr 而不是 stdout：systemd 会分别收集，
      而且我们**不打印 token**（见 _mask）。
    """
    logging.basicConfig(
        level=logging.DEBUG if verbose else logging.INFO,
        format="%(asctime)s %(levelname)-5s %(message)s",
        datefmt="%H:%M:%S",
        stream=sys.stderr,
    )


def _mask(value: str) -> str:
    """把敏感串打码，只留首尾。

    ★ 日志经常被整份贴出来排查（本项目的 docs/问题排查记录.md
      就是这么工作的），token 一旦进日志就等于泄漏。
    """
    if not value:
        return "<empty>"
    if len(value) <= 6:
        return "***"
    return value[:3] + "***" + value[-2:]


# ============================================================================
# 设备连接
# ============================================================================

class DeviceConn:
    """一台设备（板子）的连接状态。

    ★ 为什么要单独一个类而不是裸 dict：
      设备断开时要清理 DEVICES 里的注册、通知所有正在看的浏览器，
      这些逻辑散在各处很容易漏掉一处 ⇒ 出现"设备已下线但列表里还在"。
    """

    def __init__(self, device_id: str, ws):
        self.device_id = device_id
        self.ws = ws
        self.connected_at = time.time()

    async def send(self, obj: dict) -> bool:
        """发一条 JSON，返回是否成功。

        ★ 不抛异常：设备断开是**常态**（网络切换/重启），
          每处调用都 try/except 会让正常流程被错误处理淹没。
        """
        try:
            await self.ws.send(json.dumps(obj, ensure_ascii=False))
            return True
        except Exception as exc:                       # noqa: BLE001
            log.debug("send to %s failed: %s", self.device_id, exc)
            return False


# ============================================================================
# 会话映射
# ============================================================================

class Session:
    """一次协商（一个浏览器 ↔ 一台设备）。

    ★★ 服务器只记"这个 session 对应哪个 viewer 连接"，
      **完全不看 SDP 内容**。
      有它才能把 answer 送回发起 offer 的那个浏览器
      （可能同时有多个浏览器在看同一台设备）。
    """

    def __init__(self, session_id: str, device_id: str,
                 viewer):
        self.session_id = session_id
        self.device_id = device_id
        self.viewer = viewer
        self.created_at = time.time()


# ★ 全局：session_id -> Session
SESSIONS: Dict[str, Session] = {}


def _new_session_id() -> str:
    """生成会话 ID。

    ★ 用 `secrets` 而不是 `random`：随机数可预测会导致
      会话 ID 碰撞（串流到别人的浏览器）。
      虽然现在没认证，但这一点不难做对，就做对。
    """
    return secrets.token_hex(4)


def _purge_viewer_sessions(viewer) -> None:
    """浏览器断开时清掉它的所有会话。

    ★ 为什么必须做：不清的话 SESSIONS 会随浏览器开关无限增长
      （每次协商泄漏一条），跑几天就 OOM。这是长期运行的服务里
      最常见的泄漏形态。
    """
    dead = [sid for sid, s in SESSIONS.items() if s.viewer is viewer]
    for sid in dead:
        SESSIONS.pop(sid, None)
    if dead:
        log.info("purged %d session(s) for a closed viewer", len(dead))


# ============================================================================
# 处理器
# ============================================================================

async def handle_device(ws, query: dict,
                        token_expected: str) -> None:
    """设备端（板子）连接处理。

    ★★ 板子的连接是**长连接**：它一上来就待着等 offer，
      不像 HTTP 那样一问一答。所以本协程的寿命 = 板子在线时长。
    """
    device_id = query.get("id", "").strip()
    token = _ws_header(ws, "X-Device-Token")

    if not device_id:
        log.warning("device connection without id -> close")
        await ws.close(code=4000, reason="missing id")
        return

    if token_expected and not secrets.compare_digest(token, token_expected):
        # ★ 用 compare_digest 而不是 == ：防时序侧信道。
        #   虽然对共享 token 意义有限，但这是零成本的正确做法。
        log.warning("device %s: bad token (%s)", device_id, _mask(token))
        await ws.close(code=4001, reason="bad token")
        return

    # ---- 同一 id 重复连接：踢掉旧的 ----
    #
    # ★ 必须处理：板子重连时（比如网络闪断）旧连接可能还没被系统
    #   判死。两个连接并存会让 offer 随机发到死掉那条 ⇒
    #   表现为"有时能连、有时连不上"，极难查。
    old = DEVICES.get(device_id)
    if old is not None:
        log.info("device %s reconnected, dropping stale connection", device_id)
        try:
            await old.ws.close(code=4002, reason="superseded by new connection")
        except Exception:                              # noqa: BLE001
            pass

    conn = DeviceConn(device_id, ws)
    DEVICES[device_id] = conn
    log.info("device registered: %s (peer %s)", device_id, _peer(ws))

    await conn.send({"type": "welcome", "heartbeat": HEARTBEAT_SEC})

    # ---- 心跳协程 ----
    #
    # ★ 存活标志由收到**任何**消息刷新，不只是 pong：
    #   设备可能在忙于协商时来不及回 pong，但它在发 answer ——
    #   那也是活着。只看 pong 会造成误判断开。
    alive = {"last": time.time(), "task": None}

    async def heartbeat_loop() -> None:
        while True:
            await asyncio.sleep(HEARTBEAT_SEC)
            if time.time() - alive["last"] > HEARTBEAT_SEC * 2.5:
                log.warning("device %s: heartbeat timeout (%.0fs silent)",
                            device_id, time.time() - alive["last"])
                try:
                    await ws.close(code=4003, reason="heartbeat timeout")
                except Exception:                      # noqa: BLE001
                    pass
                return
            await conn.send({"type": "ping", "ts": int(time.time() * 1000)})

    hb_task = asyncio.create_task(heartbeat_loop())

    try:
        async for raw in ws:
            alive["last"] = time.time()

            if isinstance(raw, bytes):
                log.warning("device %s sent binary frame, ignored", device_id)
                continue

            try:
                msg = json.loads(raw)
            except ValueError:
                log.warning("device %s: bad JSON, ignored", device_id)
                continue

            mtype = msg.get("type", "")

            if mtype == "hello":
                # ★ 老固件可能在连接后立刻 hello，也可能不发（我们已经
                #   从 query 拿到 id 了）。两种都接受，hello 仅用于日志。
                log.info("device %s hello (version=%s)", device_id,
                         msg.get("version", "?"))

            elif mtype == "answer":
                sid = msg.get("session", "")
                sess = SESSIONS.get(sid)
                if sess is None:
                    # ★ 不报错：viewer 可能已经断开（超时/关页面），
                    #   这时 answer 没有收件人，是正常情况。
                    log.info("answer for unknown/expired session %s, dropped", sid)
                    continue
                fwd = {"type": "answer", "sdp": msg.get("sdp", "")}
                try:
                    await sess.viewer.send(json.dumps(fwd))
                    log.info("forwarded answer -> viewer (session %s, %d bytes)",
                             sid, len(msg.get("sdp", "")))
                except Exception as exc:               # noqa: BLE001
                    log.info("viewer gone while sending answer: %s", exc)
                finally:
                    SESSIONS.pop(sid, None)

            elif mtype == "error":
                sid = msg.get("session", "")
                sess = SESSIONS.get(sid)
                if sess is not None:
                    fwd = {"type": "error",
                           "status": msg.get("status", 500),
                           "reason": msg.get("reason", "")}
                    try:
                        await sess.viewer.send(json.dumps(fwd))
                    except Exception:                  # noqa: BLE001
                        pass
                    SESSIONS.pop(sid, None)
                log.warning("device %s error (session %s, status %s): %s",
                            device_id, sid, msg.get("status"),
                            msg.get("reason", ""))

            elif mtype == "bye":
                # 设备主动结束某会话
                SESSIONS.pop(msg.get("session", ""), None)

            elif mtype == "pong":
                pass                    # alive 已刷新

            else:
                # ★★ 未知 type 只记日志，**不断开**。
                #    协议演进时新旧版本必须能共存；一遇未知就断开，
                #    将来加个字段就会让老固件全部掉线。
                log.debug("device %s: unknown type %r, ignored",
                          device_id, mtype)

    except websockets.ConnectionClosed:
        log.info("device %s: connection closed", device_id)
    except Exception as exc:                           # noqa: BLE001
        log.exception("device %s: unexpected error: %s", device_id, exc)
    finally:
        hb_task.cancel()
        # ★ 只有"当前注册的就是我"时才删除 ——
        #   否则会把新连接（重连上来的）误删。
        if DEVICES.get(device_id) is conn:
            DEVICES.pop(device_id, None)
        log.info("device unregistered: %s", device_id)


async def _close(ws, code: int, reason: str) -> None:
    """安全关闭（对端可能已经走了，close 会抛）。"""
    try:
        await ws.close(code=code, reason=reason)
    except Exception:                                  # noqa: BLE001
        pass


async def _viewer_authenticate(ws, peer: str):
    """等第一条 auth 消息并验证。

    @return 通过返回 claims；失败已经 close 掉连接并返回 None
    """
    try:
        raw = await asyncio.wait_for(ws.recv(), timeout=AUTH_MSG_TIMEOUT_SEC)
    except asyncio.TimeoutError:
        log.warning("viewer %s: no auth within %ds -> close",
                    peer, AUTH_MSG_TIMEOUT_SEC)
        await _close(ws, 4003, "auth required")
        return None
    except websockets.ConnectionClosed:
        return None

    msg = None
    if not isinstance(raw, bytes):
        try:
            msg = json.loads(raw)
        except ValueError:
            msg = None

    if (not isinstance(msg, dict)) or (msg.get("type") != "auth"):
        # ★ 老前端会一上来就发 offer —— 必须明确拒绝，
        #   而不是"忽略继续"：那样等于没认证。
        log.warning("viewer %s: first message is not auth -> close", peer)
        _rate_fail(peer)
        await _close(ws, 4003, "auth must be the first message")
        return None

    claims = _verify_token(str(msg.get("token", "")))
    if claims is None:
        _rate_fail(peer)
        log.warning("viewer %s: invalid or expired token -> close", peer)
        await _close(ws, 4003, "invalid token")
        return None

    _rate_reset(peer)
    return claims


async def handle_viewer(ws, query: dict) -> None:
    """浏览器端连接处理。

    ★ 认证在**任何业务消息之前**完成：连接后第一条消息必须是
      `{"type":"auth","token":"..."}`，否则立刻断开。
    """
    want_device = query.get("device", "").strip()
    peer = _peer(ws)

    # ---- ① 认证 ----
    if not _ACCESS_CODE:
        # 服务端没配访问码 ⇒ 整体拒绝（安全默认，见 _api_auth 的说明）
        log.warning("viewer %s rejected: no --access-code configured", peer)
        await _close(ws, 4003, "viewer auth not configured on server")
        return

    left = _rate_locked(peer)
    if left > 0:
        log.warning("viewer %s rejected: locked for %ds", peer, left)
        await _close(ws, 4008, "too many failures, retry in %ds" % left)
        return

    claims = await _viewer_authenticate(ws, peer)
    if claims is None:
        return

    log.info("viewer %s authenticated (wants device=%r)", peer, want_device)
    await _safe_send(ws, {"type": "authed", "exp": int(claims.get("exp", 0))})

    try:
        async for raw in ws:
            if isinstance(raw, bytes):
                continue
            try:
                msg = json.loads(raw)
            except ValueError:
                continue

            mtype = msg.get("type", "")

            if mtype == "want-device":
                want_device = msg.get("device", "").strip()
                log.info("viewer wants device %r", want_device)

            elif mtype == "offer":
                dev_id = msg.get("device", want_device).strip()
                dev = DEVICES.get(dev_id)
                if dev is None:
                    log.info("offer for %r but device offline", dev_id)
                    await _safe_send(ws, {"type": "device-offline"})
                    continue

                sid = _new_session_id()
                SESSIONS[sid] = Session(sid, dev_id, ws)

                fwd = {"type": "offer", "session": sid,
                       "sdp": msg.get("sdp", ""), "type_sdp": "offer"}
                if not await dev.send(fwd):
                    SESSIONS.pop(sid, None)
                    await _safe_send(ws, {"type": "device-offline"})
                    continue
                log.info("forwarded offer -> %s (session %s, %d bytes)",
                         dev_id, sid, len(msg.get("sdp", "")))

            elif mtype == "bye":
                sid = msg.get("session", "")
                sess = SESSIONS.pop(sid, None)
                if sess is not None:
                    dev = DEVICES.get(sess.device_id)
                    if dev is not None:
                        await dev.send({"type": "bye", "session": sid})

            elif mtype == "ping":
                await _safe_send(ws, {"type": "pong",
                                      "ts": msg.get("ts", 0)})

            else:
                log.debug("viewer: unknown type %r, ignored", mtype)

    except websockets.ConnectionClosed:
        log.info("viewer disconnected (peer %s)", _peer(ws))
    except Exception as exc:                           # noqa: BLE001
        log.exception("viewer: unexpected error: %s", exc)
    finally:
        _purge_viewer_sessions(ws)


async def _safe_send(ws, obj: dict) -> None:
    try:
        await ws.send(json.dumps(obj, ensure_ascii=False))
    except Exception:                                  # noqa: BLE001
        pass


def _peer(ws) -> str:
    """取对端地址（日志用）。不同 websockets 版本字段不同，做兼容。"""
    addr = getattr(ws, "remote_address", None)
    if isinstance(addr, tuple) and addr:
        return "%s:%s" % (addr[0], addr[1])
    return str(addr)


# ============================================================================
# 入口
# ============================================================================

async def dispatch(ws) -> None:
    """统一入口：按 role 分派。

    ★ 用 query 里的 role 分流，而不是两个端口 ——
      少开一个端口就少一处防火墙/证书配置出错的地方。
    ★★ 本函数签名不接收 path：path 由 `_ws_path()` 从连接对象取，
      以兼容 websockets 13/14+ 两代 API（见文件上部兼容层）。
    """
    path = _ws_path(ws)
    query_str = path.split("?", 1)[1] if "?" in path else ""

    query = {}
    for pair in query_str.split("&"):
        if not pair:
            continue
        k, _, v = pair.partition("=")
        from urllib.parse import unquote_plus
        query[unquote_plus(k)] = unquote_plus(v)

    role = query.get("role", "viewer")
    if role == "device":
        await handle_device(ws, query, _TOKEN)
    else:
        await handle_viewer(ws, query)


_TOKEN = ""


def _read_secret_file(path: str) -> str:
    """从文件读密钥（取第一行，去首尾空白）。

    ★ 为什么需要"从文件读"：
      命令行参数会出现在 `/proc/<pid>/cmdline`（权限 0444）和 `ps aux` 里，
      **同机的任何用户都能看到**。密钥只能放文件（0600）。
    """
    try:
        with open(path, "r", encoding="utf-8") as fh:
            return fh.readline().strip()
    except OSError as exc:
        log.error("!! 读不了密钥文件 %s: %s", path, exc)
        return ""


def _secret_arg(value: str) -> str:
    """密钥类参数：以 `@` 开头则读文件，否则当直接值。

    用法：--auth-secret @/opt/signaling/auth_secret
    """
    if value.startswith("@"):
        return _read_secret_file(value[1:])
    return value


def main() -> int:
    global _TOKEN
    global STATIC_DIR
    global _ACCESS_CODE
    global _AUTH_SECRET
    global _TURN_USER
    global _TURN_PASS
    global _TURN_URLS
    global AUTH_TTL_SEC
    global AUTH_MSG_TIMEOUT_SEC
    global TURN_TTL_SEC

    ap = argparse.ArgumentParser(
        description="rv1126b 公网信令服务器（WebSocket 反向连接中转）")
    ap.add_argument("--host", default="0.0.0.0", help="监听地址")
    ap.add_argument("--port", type=int, default=8443, help="监听端口")
    ap.add_argument("--token", default="",
                    help="设备预共享密钥（★ 强烈建议设置）")

    g = ap.add_argument_group("观看者认证")
    g.add_argument("--access-code", default="",
                   help="浏览器侧访问码。★ 不设置则**拒绝所有 viewer 连接**"
                        "（安全默认）。以 @ 开头表示读文件，"
                        "例：--access-code @/opt/signaling/access_code")
    g.add_argument("--auth-secret", default="",
                   help="签发 session token 的 HMAC 密钥，支持 @文件；"
                        "留空=每次启动随机（重启后所有已发 token 失效）")
    g.add_argument("--auth-ttl", type=int, default=AUTH_TTL_SEC,
                   help="viewer token 有效期（秒），默认 %d" % AUTH_TTL_SEC)
    g.add_argument("--auth-timeout", type=int, default=AUTH_MSG_TIMEOUT_SEC,
                   help="连接后多少秒内必须提交 token，默认 %d"
                        % AUTH_MSG_TIMEOUT_SEC)

    t = ap.add_argument_group("TURN 凭据下发")
    t.add_argument("--turn-user", default="",
                   help="coturn 里给浏览器用的用户名，支持 @文件")
    t.add_argument("--turn-pass", default="",
                   help="对应的密码，支持 @文件")
    t.add_argument("--turn-url", action="append", default=[],
                   help="下发给浏览器的 TURN 地址，可重复。"
                        "例：--turn-url turn:1.2.3.4:3478?transport=udp")
    t.add_argument("--turn-ttl", type=int, default=TURN_TTL_SEC,
                   help="建议客户端缓存秒数，默认 %d" % TURN_TTL_SEC)

    ap.add_argument("--cert", default="", help="TLS 证书（PEM）")
    ap.add_argument("--key", default="", help="TLS 私钥（PEM）")
    ap.add_argument("--static-dir", default=STATIC_DIR,
                    help="index.html 所在目录（同一端口提供，留空则禁用）")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    setup_log(args.verbose)

    _TOKEN = args.token
    STATIC_DIR = args.static_dir
    if not _TOKEN:
        log.warning("!! 未设置 --token：任何程序都能冒充设备连接")
    else:
        log.info("device token: %s", _mask(_TOKEN))

    # ---- 观看者认证 ----
    _ACCESS_CODE = _secret_arg(args.access_code)
    AUTH_TTL_SEC = args.auth_ttl
    AUTH_MSG_TIMEOUT_SEC = args.auth_timeout

    secret = _secret_arg(args.auth_secret)
    if secret:
        _AUTH_SECRET = secret.encode("utf-8")
        log.info("auth: 使用固定密钥（重启后旧 token 仍有效）")
    else:
        _AUTH_SECRET = secrets.token_bytes(32)
        log.warning("auth: 未给 --auth-secret，本次启动随机生成 "
                    "⇒ 重启后所有 viewer token 失效（需重输访问码）")

    if not _ACCESS_CODE:
        log.error("!! 未设置访问码 ⇒ **所有 viewer 连接都会被拒绝**")
        log.error("   例：--access-code @/opt/signaling/access_code")
    else:
        log.info("auth: 观看者认证已启用（访问码 %s，token ttl %ds）",
                 _mask(_ACCESS_CODE), AUTH_TTL_SEC)

    # ---- TURN 凭据（受认证下发）----
    _TURN_USER = _secret_arg(args.turn_user)
    _TURN_PASS = _secret_arg(args.turn_pass)
    _TURN_URLS = list(args.turn_url)
    TURN_TTL_SEC = args.turn_ttl
    if _TURN_USER and _TURN_PASS and _TURN_URLS:
        log.info("turn: 凭据下发已启用（user=%s，%d 个地址）",
                 _TURN_USER, len(_TURN_URLS))
    elif _TURN_USER or _TURN_PASS or _TURN_URLS:
        log.warning("!! TURN 配置不完整（user/pass/url 需三者都有）"
                    "⇒ /api/turn 不可用")
    else:
        log.info("turn: 未配置（页面需自行通过 URL 参数给 TURN 地址）")

    ssl_ctx: Optional[ssl.SSLContext] = None
    if args.cert:
        if not args.key:
            log.error("!! 给了 --cert 但没给 --key")
            return 2
        ssl_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ssl_ctx.load_cert_chain(args.cert, args.key)
        log.info("TLS enabled: %s", args.cert)
    else:
        log.warning("!! 未启用 TLS：SDP、访问码、token 全部**明文**传输")
        log.warning("   仅限内网联调；公网必须配 --cert/--key")

    async def run() -> None:
        async with websockets.serve(
            dispatch, args.host, args.port,
            ssl=ssl_ctx,
            max_size=MAX_MSG_BYTES,       # ★ 防超大帧打爆内存
            ping_interval=None,           # ★ 关掉协议层 ping：
                                          #   我们自己发应用层 ping，
                                          #   两套心跳会互相干扰超时判断
            process_request=_make_process_request(),
                                          # ★ 同一端口顺带分发 index.html；
                                          #   见上方 STATIC_DIR 处的说明
        ):
            log.info("listening on %s://%s:%d (ws path %s, static %s)",
                     "wss" if ssl_ctx else "ws", args.host, args.port,
                     WS_PATH, STATIC_DIR)
            await asyncio.Future()        # 永远运行

    try:
        asyncio.run(run())
    except KeyboardInterrupt:
        log.info("interrupted, bye")
    return 0


if __name__ == "__main__":
    sys.exit(main())
