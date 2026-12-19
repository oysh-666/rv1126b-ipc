#!/usr/bin/env python3
"""
主动向板子发 RTCP PLI，验证「对端要关键帧 → 板子插 IDR」的链路。

为什么需要这个工具：
    板子原来**收到 PLI 毫无反应**（webrtcbin 不发 GstForceKeyUnit，
    `video_encoder_request_idr()` 全项目零调用），只能等自然 GOP 边界
    ⇒ 画面冻结最多 1 秒。修好之后要能证明它真的生效。

    ⚠️ 不能靠"制造丢包"来触发 PLI —— 不可控。这里直接调 aiortc 的
       `RTCRtpReceiver._send_rtcp_pli()`，那是浏览器发包用的同一条路径。

用法（跑在信令服务器上）：
    python3 pli_probe.py                 # 连上后发 3 次 PLI，间隔 1.5s
    python3 pli_probe.py --count 5 --gap 1.0

验证方法：
    1. 先清空板子日志：adb shell "rm -f /userdata/log/debug.log"（或记下行号）
    2. 跑本脚本
    3. 板子日志应该出现：
         [wrtc] session N: peer asked for a keyframe -> IDR requested (total 1)
         enc_sub: IDR inserted on request (total 1)
    4. ★ 控制组：用 `--no-pli` 跑同样的流程，上面两条**都不该出现**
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
    sys.stderr.write("缺依赖：pip3 install aiortc websockets\n")
    sys.exit(1)

import p2p_probe as P


async def run(count: int, gap: float, send_pli: bool, timeout: float) -> int:
    """建会话 → (可选)发 PLI → 返回退出码。"""

    code = P.read_code()
    if not code:
        sys.stderr.write("读不到 %s\n" % P.ACCESS_CODE_FILE)
        return 2

    st, body = await P.http_get("/api/auth", code)
    if st != 200:
        sys.stderr.write("认证失败 HTTP %s: %s\n" % (st, body[:120]))
        return 2
    token = json.loads(body)["token"]

    pc = RTCPeerConnection()
    pc.addTransceiver("video", direction="recvonly")
    pc.addTransceiver("audio", direction="recvonly")

    # ---- 建 offer（非 trickle：等收集完再发）----
    offer = await pc.createOffer()
    await pc.setLocalDescription(offer)

    dl = time.time() + 10
    while time.time() < dl:
        if pc.iceGatheringState == "complete":
            break
        await asyncio.sleep(0.1)
    local_sdp = pc.localDescription.sdp

    # ---- 经信令换 answer ----
    _ctx = P._ssl_ctx()
    url = ("%s://%s:%d/ws?role=viewer&device=%s"
           % (("wss" if _ctx is not None else "ws"), P.HOST, P.PORT,
              quote(P.DEVICE)))
    answer_sdp = ""
    try:
        async with websockets.connect(url, ssl=_ctx, open_timeout=10,
                                     max_size=1 << 20) as ws:
            await ws.send(json.dumps({"type": "auth", "token": token}))
            first = json.loads(await asyncio.wait_for(ws.recv(), timeout=8))
            if first.get("type") != "authed":
                sys.stderr.write("认证被拒：%r\n" % (first,))
                await pc.close()
                return 2

            await ws.send(json.dumps({"type": "offer", "device": P.DEVICE,
                                      "sdp": local_sdp}))
            dl = time.time() + 20
            while time.time() < dl:
                msg = json.loads(await asyncio.wait_for(ws.recv(),
                                                        timeout=max(0.1, dl - time.time())))
                if msg.get("type") == "answer":
                    answer_sdp = msg["sdp"]
                    break
    except Exception as exc:                           # noqa: BLE001
        sys.stderr.write("信令失败：%s\n" % exc)
        await pc.close()
        return 2

    if not answer_sdp:
        sys.stderr.write("没收到 answer\n")
        await pc.close()
        return 2

    await pc.setRemoteDescription(
        RTCSessionDescription(sdp=answer_sdp, type="answer"))

    # ---- 等连接成立 ----
    t0 = time.time()
    while time.time() - t0 < timeout:
        if pc.connectionState == "connected":
            break
        if pc.connectionState in ("failed", "closed"):
            sys.stderr.write("连接失败：%s\n" % pc.connectionState)
            await pc.close()
            return 3
        await asyncio.sleep(0.1)

    if pc.connectionState != "connected":
        sys.stderr.write("等连接超时（%s）\n" % pc.connectionState)
        await pc.close()
        return 3

    print("已连接（%.2fs）" % (time.time() - t0))

    # ---- ★ 找到 video receiver ----
    #
    # ⚠️ 必须挑 video 那个：PLI 只对视频有意义（音频没有关键帧概念，
    #    对音频发 PLI 板子也不会有什么反应 —— 那样测了等于没测）。
    video_rcv = None
    for rcv in pc.getReceivers():
        if rcv.track and rcv.track.kind == "video":
            video_rcv = rcv
            break

    if video_rcv is None:
        sys.stderr.write("没找到 video receiver\n")
        await pc.close()
        return 3

    # ---- 先收一会儿媒体，确认链路是通的 ----
    await asyncio.sleep(2)

    if not send_pli:
        print("--no-pli（控制组）：不发 PLI，只保持会话 %.1fs" % (count * gap + 3))
        await asyncio.sleep(count * gap + 3)
        await pc.close()
        return 0

    # ---- ★ 取对端视频流的 SSRC ----
    #
    # `_send_rtcp_pli(media_ssrc)` 的 `media_ssrc` 是**对端**（板子）
    # 那条视频流的 SSRC —— 必须从 inbound-rtp 统计里拿，不能猜。
    media_ssrc = 0
    try:
        st = await video_rcv.getStats()
        for s in (st.values() if hasattr(st, "values") else st):
            if s.type == "inbound-rtp" and getattr(s, "kind", "") == "video":
                media_ssrc = int(getattr(s, "ssrc", 0) or 0)
                break
    except Exception as exc:                           # noqa: BLE001
        sys.stderr.write("取 SSRC 失败：%s\n" % exc)

    if media_ssrc == 0:
        sys.stderr.write("拿不到对端视频 SSRC（媒体可能还没到）\n")
        await pc.close()
        return 3

    print("对端视频 SSRC = %d" % media_ssrc)

    # ---- ★★ 主动发 PLI ----
    for i in range(count):
        try:
            await video_rcv._send_rtcp_pli(media_ssrc)  # noqa: SLF001
            print("  发 PLI #%d @ %.1fs" % (i + 1, time.time() - t0))
        except Exception as exc:                       # noqa: BLE001
            sys.stderr.write("  PLI #%d 失败：%s\n" % (i + 1, exc))
            await pc.close()
            return 4
        await asyncio.sleep(gap)

    # ---- 再等一会儿，让板子有机会处理 ----
    await asyncio.sleep(2)
    await pc.close()
    print("完成，共发 %d 次 PLI" % count)
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--count", type=int, default=3, help="发几次 PLI")
    ap.add_argument("--gap", type=float, default=1.5, help="间隔秒数")
    ap.add_argument("--timeout", type=float, default=15.0)
    ap.add_argument("--no-pli", action="store_true",
                    help="控制组：不发 PLI")
    args = ap.parse_args()

    print("=" * 62)
    print("  PLI → IDR 链路验证")
    print("  %s" % ("控制组：不发 PLI" if args.no_pli else
                    "发 %d 次 PLI（间隔 %.1fs）" % (args.count, args.gap)))
    print("=" * 62)
    return asyncio.run(run(args.count, args.gap, not args.no_pli,
                           args.timeout))


if __name__ == "__main__":
    sys.exit(main())
