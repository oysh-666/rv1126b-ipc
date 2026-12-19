#!/usr/bin/env python3
"""
用**真实 Chrome offer**（fixture 文件）向板子建会话，然后 dump 板子的 stats。

目的：Chrome 的 offer 里带 `a=rtcp-fb:xxx transport-cc`，webrtcbin 会 echo 它
      并解析反馈，把结果放在 `gst-twcc-stats` 里。要看那个结构有哪些字段，
      才能判断"能不能在应用层自己做带宽估计"。

⚠️ 本工具**不**产生真实的 transport-cc 反馈（aiortc 不发 transport-cc，
   它用 goog-remb）。所以这次只能拿到**字段结构**，拿不到真实数值。
   要看真实数值必须用真正的 Chrome 连。

用法（在信令服务器上）：
    python3 offer_replay.py /path/to/offer.sdp
"""
import argparse
import asyncio
import json
import sys
import time
from urllib.parse import quote

try:
    import websockets
    from aiortc import RTCPeerConnection, RTCSessionDescription
except ImportError:
    sys.stderr.write("缺依赖\n")
    sys.exit(1)

import p2p_probe as P


async def run(sdp_path: str, hold: float) -> int:
    with open(sdp_path, encoding="utf-8", errors="replace") as fh:
        offer_sdp = fh.read()

    # ★ 统计 offer 里的关键能力，确认它确实是 Chrome 发的
    n_twcc = sum(1 for l in offer_sdp.split("\n") if "transport-cc" in l)
    n_extmap = sum(1 for l in offer_sdp.split("\n") if l.startswith("a=extmap"))
    print("offer: %d 字节, transport-cc=%d 行, extmap=%d 行"
          % (len(offer_sdp), n_twcc, n_extmap))

    code = P.read_code()
    if not code:
        sys.stderr.write("读不到访问码\n")
        return 2
    st, body = await P.http_get("/api/auth", code)
    if st != 200:
        sys.stderr.write("认证失败 %s\n" % st)
        return 2
    token = json.loads(body)["token"]

    # ★ 注意：这里用 pc 只是为了**接收** answer（aiortc 需要 setRemoteDescription
    #   才能后续接收媒体）。offer 本身直接用 fixture，不经 aiortc 生成。
    pc = RTCPeerConnection()
    await pc.setRemoteDescription(
        RTCSessionDescription(sdp=offer_sdp, type="offer"))

    answer_sdp = ""
    _ctx = P._ssl_ctx()
    url = ("%s://%s:%d/ws?role=viewer&device=%s"
           % (("wss" if _ctx is not None else "ws"), P.HOST, P.PORT,
              quote(P.DEVICE)))
    async with websockets.connect(url, ssl=_ctx, open_timeout=10,
                                 max_size=1 << 20) as ws:
        await ws.send(json.dumps({"type": "auth", "token": token}))
        await ws.recv()
        await ws.send(json.dumps({"type": "offer", "device": P.DEVICE,
                                  "sdp": offer_sdp}))
        while True:
            msg = json.loads(await asyncio.wait_for(ws.recv(), 20))
            if msg.get("type") == "answer":
                answer_sdp = msg["sdp"]
                break

    # ★ 检查板子的 answer 有没有 echo transport-cc
    a_twcc = [l for l in answer_sdp.split("\r\n") if "transport-cc" in l]
    a_ext = [l for l in answer_sdp.split("\r\n") if l.startswith("a=extmap")]
    print("answer: %d 字节" % len(answer_sdp))
    print("  answer 里 transport-cc: %r" % (a_twcc,))
    print("  answer 里 extmap: %r" % (a_ext,))

    # ★ 让板子跑一会儿（这样 stats 回调才会执行、才会 dump）
    print("保持会话 %.1fs 以便板子 dump stats ..." % hold)
    await asyncio.sleep(hold)
    await pc.close()
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("sdp", help="offer.sdp 路径")
    ap.add_argument("--hold", type=float, default=12.0)
    args = ap.parse_args()
    return asyncio.run(run(args.sdp, args.hold))


if __name__ == "__main__":
    sys.exit(main())
