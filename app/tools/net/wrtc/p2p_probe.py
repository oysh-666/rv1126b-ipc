#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""跨公网 P2P 连通性验证（在阿里云 ECS 上跑，与板子不同 NAT）

为什么要专门做这件事
====================
之前的所有验证都是在**开发机**上做的，而开发机和板子**在同一个 NAT 后面**
（STUN 实测两者公网出口都是 117.147.107.9）。那种情况下 ICE 必然选
host 候选直连 —— 看起来"通了"，但**媒体根本没跨公网**。

强制 relay 能证明公网可通，但那**恰好关掉了 P2P**。
所以「P2P 能否跨公网打洞」这条最常用的路径，一直没被验证。

本脚本跑在 ECS 上（公网出口 139.196.177.95），与板子的 NAT 完全不同。

核心证明思路
============
**只配 STUN，不给 TURN。**

没有中继可选时，ICE 还能连上 ⇒ 只能是两端公网地址之间的直接 UDP 路径，
也就是真正的 P2P 打洞。这比"看 candidate type 是不是 relay"更有说服力，
因为根本不存在第二种可能。

对照组
======
同样的代码，把 ICE 服务器清空 ⇒ 双方只剩**对端不可达的 host 候选**
（服务器给 172.24.30.216，板子给 192.168.0.158）。
ICE 必须失败 —— 否则说明"连上了"这件事跟 ICE 配置无关，
正例也就没有意义了。

用法
====
    python3 p2p_probe.py                 # 正例：只给 STUN
    python3 p2p_probe.py --no-ice        # 对照组：不给任何 ICE 服务器
    python3 p2p_probe.py --timeout 30
"""

import argparse
import asyncio
import json
import logging
import os
import sys
import time
from urllib.parse import quote

try:
    import websockets
except ImportError:
    sys.stderr.write("缺 websockets：pip3 install websockets\n")
    sys.exit(1)

try:
    from aiortc import RTCPeerConnection, RTCSessionDescription, RTCConfiguration
    from aiortc import RTCIceServer
except ImportError:
    sys.stderr.write("缺 aiortc：pip3 install aiortc\n")
    sys.exit(1)

HOST = "127.0.0.1"
PORT = 8443
DEVICE = "cam-01"
STUN = "stun:139.196.177.95:3478"
ACCESS_CODE_FILE = "/opt/signaling/access_code"

# ★ 信令服务已上 TLS（见 docs/信令TLS-自签证书部署.md）。
#   本探针跑在服务器本机，直接信任服务端那份证书即可 ——
#   ⚠️ 不要改成“不校验”，否则测的就不是线上那条真实路径了。
CAFILE = "/opt/signaling/srv.crt"


def _ssl_ctx():
    import ssl as _ssl
    if not os.path.isfile(CAFILE):
        return None          # 没证书 ⇒ 退回明文（服务端也只是 http 的旧部署）
    ctx = _ssl.create_default_context(cafile=CAFILE)
    # ★ 探针连的是 127.0.0.1，而证书 SAN 里有 IP:127.0.0.1（make_cert.py 保证）
    return ctx

# websockets 13.x 用 extra_headers，14+ 用 additional_headers
_VER = tuple(int(x) for x in websockets.__version__.split(".")[:2])
_HDR = "additional_headers" if _VER >= (14, 0) else "extra_headers"


def read_code() -> str:
    try:
        with open(ACCESS_CODE_FILE) as fh:
            return fh.readline().strip()
    except OSError:
        return ""


async def http_get(path: str, token: str = "") -> tuple:
    """极简 HTTP(S) GET（避免引 aiohttp）。返回 (status, text)。"""
    ctx = _ssl_ctx()
    reader, writer = await asyncio.open_connection(HOST, PORT, ssl=ctx)
    try:
        req = ("GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n"
               % (path, HOST))
        if token:
            req += "Authorization: Bearer %s\r\n" % token
        req += "\r\n"
        writer.write(req.encode())
        await writer.drain()

        raw = await reader.read(-1)
    finally:
        writer.close()
        try:
            await writer.wait_closed()
        except Exception:                              # noqa: BLE001
            pass

    head, _, body = raw.partition(b"\r\n\r\n")
    first = head.split(b"\r\n", 1)[0].decode("latin-1", "replace")
    try:
        status = int(first.split()[1])
    except (IndexError, ValueError):
        status = 0
    return status, body.decode("utf-8", "replace")


def pair_desc(pair) -> dict:
    """把 aioice 的 CandidatePair 描述成可打印的 dict。"""
    def cand(c):
        return {"type": c.type, "addr": "%s:%s" % (c.host, c.port),
                "proto": c.protocol}

    return {"local": cand(pair.local), "remote": cand(pair.remote)}


async def probe(use_ice: bool, timeout: float, bind_ip: str = "") -> dict:
    """跑一次完整协商，返回结果 dict。

    @param bind_ip 限定本机只用一个网卡地址（见文件头"环境陷阱"说明）
    """

    result = {
        "use_ice": use_ice,
        "ice": "new",
        "dtls": "new",
        "dtls_trace": [],          # 状态轨迹（证明真的走到 connected）
        "nominated": None,
        "answer_candidates": {},
        "tracks": [],
        "error": "",
    }

    # ---- ① 拿 viewer token ----
    code = read_code()
    if not code:
        result["error"] = "读不到 /opt/signaling/access_code"
        return result

    st, body = await http_get("/api/auth", code)
    if st != 200:
        result["error"] = "认证失败 HTTP %s: %s" % (st, body[:120])
        return result
    token = json.loads(body)["token"]

    # ---- ② 建 PeerConnection ----
    #
    # ★★ 正例只给 STUN，**不给 TURN** —— 这是整个证明的关键。
    servers = [RTCIceServer(urls=STUN)] if use_ice else []
    pc = RTCPeerConnection(RTCConfiguration(iceServers=servers))

    got_track = asyncio.Event()

    @pc.on("track")
    def on_track(track):
        # ★★ 注意这个事件的**真实含义**：
        #   aiortc 在 setRemoteDescription 之后就会为新 track 触发它
        #   （因为 offer 声明了 recvonly，answer 对应 sendonly，
        #   于是建好了接收器）—— **不代表真的收到了 RTP**。
        #
        #   实测：对照组（ICE 停在 checking、DTLS 从未 connected）
        #   同样会打印 ['audio','video']。所以它**不能**当作连通性证据。
        #   真正的媒体证据只能靠抓包（见 capture_p2p.sh）。
        result["tracks"].append(track.kind)
        got_track.set()

    @pc.on("connectionstatechange")
    def on_conn():
        # ★★ 必须记**轨迹**，不能只记当前值：
        #    pc.close() 会再触发一次回调把状态改成 "closed"，
        #    第一版就被它覆盖了 —— 明明连上了，最后却报 "closed"（假失败）。
        st = pc.connectionState
        if not result["dtls_trace"] or result["dtls_trace"][-1] != st:
            result["dtls_trace"].append(st)
        if st == "connected" and result["dtls"] != "connected":
            result["dtls"] = "connected"        # 锁存：一旦连上就不再被覆盖

    # ★ transceiver 方向 recvonly：我们只看不收（P2P 连通性与是否解码无关）
    pc.addTransceiver("audio", direction="recvonly")
    pc.addTransceiver("video", direction="recvonly")

    offer = await pc.createOffer()
    await pc.setLocalDescription(offer)

    # ---- ③ 等 ICE gathering 完成（非 trickle）----
    deadline = time.time() + 15
    while time.time() < deadline:
        if pc.iceGatheringState == "complete":
            break
        await asyncio.sleep(0.1)

    local_sdp = pc.localDescription.sdp
    local_types = {}
    local_addrs = []
    for line in local_sdp.splitlines():
        if line.startswith("a=candidate:"):
            m = line.split(" typ ")
            if len(m) > 1:
                t = m[1].split()[0]
                local_types[t] = local_types.get(t, 0) + 1
                # ★★ 把**完整地址**也记下来。只看类型计数会漏掉一种致命情况：
                #   机器上有 docker0/多网卡时，aioice 会给每个网卡都建候选
                #   （这里实测有 docker0 的 172.17.0.1），
                #   于是 srflx 的 socket 可能绑在根本出不去的网卡上 ——
                #   表现为"有 srflx 候选但打不通，最后只能走中继"。
                #   不打印地址就查不出这件事。
                f = m[0].split()
                if len(f) >= 6:
                    local_addrs.append("%s/%s:%s" % (t, f[4], f[5]))
    result["local_candidates"] = local_types
    result["local_candidate_addrs"] = local_addrs

    # ---- ④ 连信令，认证，发 offer ----
    _ctx = _ssl_ctx()
    url = ("%s://%s:%d/ws?role=viewer&device=%s"
           % (("wss" if _ctx is not None else "ws"), HOST, PORT,
              quote(DEVICE)))
    answer_sdp = ""
    try:
        async with websockets.connect(url, ssl=_ctx, open_timeout=10,
                                      max_size=1 << 20) as ws:
            await ws.send(json.dumps({"type": "auth", "token": token}))
            first = json.loads(await asyncio.wait_for(ws.recv(), timeout=8))
            if first.get("type") != "authed":
                result["error"] = "认证被拒：%r" % (first,)
                await pc.close()
                return result

            await ws.send(json.dumps({"type": "offer", "device": DEVICE,
                                      "sdp": local_sdp}))

            dl = time.time() + 40
            while True:
                left = dl - time.time()
                if left <= 0:
                    result["error"] = "等 answer 超时"
                    break
                msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=left))
                t = msg.get("type")
                if t == "answer":
                    answer_sdp = msg["sdp"]
                    break
                if t == "error":
                    result["error"] = "设备协商失败 %s %s" % (
                        msg.get("status"), msg.get("reason"))
                    break
                if t == "device-offline":
                    result["error"] = "板子不在线"
                    break
                if t == "ping":
                    await ws.send(json.dumps({"type": "pong",
                                              "ts": msg.get("ts", 0)}))
    except Exception as exc:                           # noqa: BLE001
        result["error"] = "信令异常：%s" % exc
        await pc.close()
        return result

    if not answer_sdp:
        await pc.close()
        return result

    for line in answer_sdp.splitlines():
        if line.startswith("a=candidate:"):
            m = line.split(" typ ")
            if len(m) > 1:
                t = m[1].split()[0]
                result["answer_candidates"][t] = \
                    result["answer_candidates"].get(t, 0) + 1

    await pc.setRemoteDescription(
        RTCSessionDescription(sdp=answer_sdp, type="answer"))

    # ---- ⑤ 等 ICE / DTLS ----
    #
    # ★★ 必须在连接**达成的那一刻**就记下状态，不能等循环结束再读：
    #    后面会 pc.close()，届时 connectionState 变成 "closed"，
    #    第一版就是这么把 "DTLS connected" 记成了 "closed"（假的失败）。
    t0 = time.time()
    while time.time() - t0 < timeout:
        result["ice"] = pc.iceConnectionState
        if pc.iceConnectionState in ("connected", "completed") \
                and "ice_seconds" not in result:
            result["ice_seconds"] = round(time.time() - t0, 2)
        if result["dtls"] == "connected" or pc.connectionState == "failed":
            break
        await asyncio.sleep(0.1)

    # ---- ⑥ 用标准 getStats() 抓实际选中的 candidate pair ----
    #
    # ★ 不用 `pc._transport._connection`：aiortc 1.15 已没有 `_transport`
    #   属性（第一版就撞了 AttributeError）。getStats 是 W3C 标准接口，
    #   跨版本稳定，也不依赖私有结构。
    try:
        stats = await pc.getStats()
        # ★ aiortc 的 getStats() 只聚合 sender/receiver 的统计，
        #   **根本不含 ICE candidate-pair**（规范里有，aiortc 没实现）。
        #   所以这里能拿到的只是媒体层，候选对要靠 aioice 日志（见 main）。
        items = list(stats.values()) if hasattr(stats, "values") else list(stats)
        result["stats_types"] = sorted({s.type for s in items})
        for s in items:
            if s.type == "local-candidate":
                k = s.candidateType
                result.setdefault("local_types_stats", {})
                result["local_types_stats"][k] = \
                    result["local_types_stats"].get(k, 0) + 1
            if s.type == "remote-candidate":
                k = s.candidateType
                result.setdefault("remote_types_stats", {})
                result["remote_types_stats"][k] = \
                    result["remote_types_stats"].get(k, 0) + 1
    except Exception as exc:                           # noqa: BLE001
        result["nominated_error"] = str(exc)

    # ---- ⑦ 等一会儿看有没有真的收到媒体 ----
    media = {}
    if pc.connectionState == "connected":
        # ★★ 不要再拿 `track` 事件当媒体证据（见 on_track 注释），
        #    直接看 receiver 的字节数 —— 那是"真的收到了多少 RTP"。
        await asyncio.sleep(6)
        for rcv in pc.getReceivers():
            try:
                st = await rcv.getStats()
                for s in (st.values() if hasattr(st, "values") else st):
                    if s.type == "inbound-rtp":
                        key = "%s:%s" % (s.kind, getattr(s, "codec", ""))
                        media[key] = {
                            "packets": getattr(s, "packetsReceived", None),
                            "bytes": getattr(s, "bytesReceived", None),
                            "frames": getattr(s, "framesDecoded", None),
                        }
            except Exception:                          # noqa: BLE001
                pass
    result["media"] = media

    await pc.close()
    return result


def verdict(r: dict) -> tuple:
    """给结论。返回 (ok, 说明)。"""
    if r.get("error"):
        return False, "异常：%s" % r["error"]

    connected = r["ice"] in ("connected", "completed")

    if r["use_ice"]:
        if not connected:
            return False, "只给 STUN 却连不上 —— P2P 打洞失败"
        if r["dtls"] != "connected":
            return False, "ICE 通了但 DTLS 没连上（%s）" % r["dtls"]
        # ★ 本地候选里若出现 relay，说明给的 STUN 地址被当成了 TURN，本测试无效
        if r.get("local_candidates", {}).get("relay"):
            return False, ("本地候选里出现了 relay，但本次没配 TURN"
                           " —— 环境不干净，结论不可信")

        # ★★ 关键检查：**对端**的 answer 里有没有 relay 候选。
        #
        #   我最初以为"客户端没配 TURN，就用不了对端的 relay 候选" ——
        #   **这是错的，抓包直接证伪**：
        #     只要对端（板子）自己配了 TURN 并建了 allocation，
        #     它通过 relay 向外发 STUN binding request 时，TURN 服务器
        #     会**自动为对端地址建立 permission**，
        #     于是客户端打过来的包能穿过中继，ICE 会选中 relay↔srflx 这一对。
        #     实测：板子配 TURN、客户端不配时，0.1s 就连上，
        #     且流量全部落在 turnserver 持有的 49183 端口上。
        #
        #   ⇒ 所以"设备 answer 有 relay 候选"意味着本测试**不能**证明 P2P，
        #     必须先把板子的 TURN 关掉重测（或看抓包端口归属）。
        ans_relay = (r.get("answer_candidates") or {}).get("relay", 0)
        if ans_relay:
            return False, ("设备 answer 里有 %d 个 relay 候选 —— 本轮**不能**"
                           "证明 P2P：对端已建 TURN allocation 并会自动放行"
                           "我们的包，ICE 很可能选了 relay↔srflx。"
                           "请先把板子的 WRTC_TURN 去掉再测。" % ans_relay)

        return True, ("P2P 成立：%.2f 秒内 ICE completed，DTLS connected；"
                      "本地候选 %s（无 relay），设备候选 %s（无 relay）"
                      % (r.get("ice_seconds", 0), r.get("local_candidates"),
                         r.get("answer_candidates")))

    # 对照组
    if connected:
        return False, ("对照组居然连上了 —— 说明\"能连上\"跟 ICE 配置无关，"
                       "正例结论不可信")
    return True, "对照组按预期失败（只剩两边都不可达的 host 候选）"


async def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--no-ice", action="store_true",
                    help="对照组：不给任何 ICE 服务器")
    ap.add_argument("--timeout", type=float, default=25.0)
    ap.add_argument("--bind-ip", default="",
                    help="只把该本机地址当作候选（排除 docker0 等多余网卡）")
    args = ap.parse_args()

    # ★★ 环境陷阱：本机若有 docker0 之类的额外网卡，aioice 会给**每个**网卡
    #   都建 host/srflx 候选。绑在 docker0 上的那些能出得去（路由仍走 eth0
    #   并被 SNAT），但回包进来时目的地址是 eth0 的地址，socket 绑在 docker0
    #   ⇒ **收不到**。结果就是"看起来有 srflx 候选却打不通"，
    #   最后 ICE 退到 relay —— 会让人误以为 P2P 不行。
    #   限死一个地址就能得到干净结论。
    if args.bind_ip:
        import aioice.ice as _ai
        fixed = [args.bind_ip]

        # ★ 用 **kwargs 接参：aioice 是**按关键字**调用的
        #   （get_host_addresses(use_ipv4=..., use_ipv6=...)），
        #   第一版写了位置参数名，直接 TypeError。
        def _only(**_kwargs):
            return list(fixed)

        _ai.get_host_addresses = _only
        print("网卡限制  : 只用 %s（其余网卡候选已屏蔽）" % args.bind_ip)

    # ★★ 从 aioice 自己的日志里捞"选中的候选对"。
    #
    #   为什么不用 getStats()：aiortc 1.15 的 getStats() 只聚合
    #   sender/receiver，**没有实现 ICE 层的 candidate-pair**
    #   （规范里有，它没做）。而 `pc._transport._connection` 这条
    #   私有路径在 1.15 里也没了。
    #
    #   aioice 在 ICE 协商时会打这些行：
    #       remote candidate(s): [...]
    #       candidate pair ... succeeded
    #     这些是**库自己算出来的**，比我们猜结构可信。
    ice_log = []

    class Cap(logging.Handler):
        def emit(self, record):
            msg = record.getMessage()
            keys = ("candidate pair", "Nominated", "nominated",
                    "remote candidate", "ICE negotiation", "checking")
            if any(k in msg for k in keys):
                ice_log.append(msg)

    aio_log = logging.getLogger("aioice")
    aio_log.setLevel(logging.DEBUG)
    # ★ aioice 实际的 logger 名是 "aioice.ice"（= __name__），
    #   但为了不依赖它的内部命名，把所有 aioice.* 都放开。
    logging.getLogger("aioice.ice").setLevel(logging.DEBUG)
    logging.getLogger("aioice.stun").setLevel(logging.DEBUG)
    h = Cap()
    aio_log.addHandler(h)
    logging.getLogger("aioice.ice").addHandler(h)

    mode = "对照组（无 ICE 服务器）" if args.no_ice else "正例（只给 STUN，不给 TURN）"
    print("=" * 62)
    print("  跨公网 P2P 探测 —— %s" % mode)
    print("  STUN: %s" % (STUN if not args.no_ice else "（无）"))
    print("=" * 62)

    try:
        r = await probe(not args.no_ice, args.timeout, args.bind_ip)
    finally:
        for name in ("aioice", "aioice.ice"):
            logging.getLogger(name).removeHandler(h)

    print("\n本地候选   : %s" % r.get("local_candidates"))
    if r.get("local_candidate_addrs"):
        print("             %s" % r["local_candidate_addrs"])
    print("设备候选   : %s" % r.get("answer_candidates"))
    print("ICE 状态   : %s%s" % (r["ice"],
                                ("（%.2fs）" % r["ice_seconds"])
                                if "ice_seconds" in r else ""))
    print("DTLS/连接  : %s  轨迹=%s" % (r["dtls"], r.get("dtls_trace")))
    if r.get("tracks"):
        # ★ 只说明"接收器建好了"，不代表收到媒体 —— 见 on_track 的注释。
        print("收到 track : %s （仅表示协商建好接收器，不代表收到 RTP）"
              % r["tracks"])
    if r.get("media"):
        print("实际收到   :")
        for k, v in r["media"].items():
            print("             %s -> packets=%s bytes=%s frames=%s"
                  % (k, v["packets"], v["bytes"], v["frames"]))
    elif r["ice"] == "completed":
        print("实际收到   : ！一个 RTP 都没收到（ICE 通了却没媒体）")
    if r.get("tracks_note"):
        print("收到 track : %s" % r["tracks_note"])

    if ice_log:
        print("\n---- aioice 的候选对日志（库自己的判断）----")
        for line in ice_log[-14:]:
            print("  " + line[:150])

    ok, why = verdict(r)
    print("\n%s %s" % ("★" if ok else "✗", why))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
