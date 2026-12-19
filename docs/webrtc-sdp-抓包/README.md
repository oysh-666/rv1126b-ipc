# WebRTC 协商 SDP 实抓样本

**抓取时间**：2026-10-31 14:24
**板子 IP**：`192.168.0.158`（`:8000` 信令服务）
**浏览器**：真实 Chromium（VS Code 集成浏览器），transceiver 顺序与
`app/tools/net/wrtc/static/index.html` 完全一致（先 `audio` 后 `video`）
**结果**：HTTP **200**

| 文件 | 字节 | 内容 |
|---|---|---|
| `offer.sdp` | 7558 | 浏览器 `createOffer()` + 等 ICE 收集完成后的 `localDescription` |
| `answer.sdp` | 1880 | 设备 `POST /api/offer` 的响应里的 `sdp` 字段 |
| `http-exchange.json` | 10142 | 完整 HTTP 请求体 + 响应体（可直接当回归测试夹具）|

三个文件都是 **CRLF** 换行（SDP 规范要求）。查看时若嫌乱可用
`tr -d '\r' < answer.sdp`。

---

## 抓取方法（可复现）

板子正常出流时，在任意能访问 `:8000` 的机器上：

### 方式 A：浏览器控制台（最快）

```js
// 打开 http://192.168.0.158:8000/ ，F12 → Console，整段粘贴
(async () => {
  const pc = new RTCPeerConnection({ iceServers: [] });
  pc.addTransceiver('audio', { direction: 'recvonly' });   // ← m-line 0
  pc.addTransceiver('video', { direction: 'recvonly' });   // ← m-line 1
  await pc.setLocalDescription(await pc.createOffer());
  await new Promise(r => {
    if (pc.iceGatheringState === 'complete') return r();
    const t = setTimeout(r, 3500);
    pc.addEventListener('icegatheringstatechange', () =>
      pc.iceGatheringState === 'complete' && (clearTimeout(t), r()));
  });
  const sdp = pc.localDescription.sdp;
  console.log('========== OFFER ==========\n' + sdp);
  const resp = await fetch('/api/offer', {
    method: 'POST', headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ sdp, type: pc.localDescription.type })
  });
  const ans = await resp.json();
  console.log('========== ANSWER ==========\n' + ans.sdp);
  pc.close();
})();
```

### 方式 B：curl 回放（offer 存成文件后）

```bash
# offer.sdp 必须先在浏览器里生成并存盘（curl 造不出 ICE candidate）
python3 -c "
import json,sys
print(json.dumps({'sdp': open('offer.sdp').read(), 'type':'offer'}))" > req.json
curl -s -X POST -H 'Content-Type: application/json' \
     --data-binary @req.json http://192.168.0.158:8000/api/offer \
  | python3 -c "import json,sys; print(json.load(sys.stdin)['sdp'])"
```

⚠️ `offer.sdp` 里的 ICE ufrag/pwd 和 DTLS fingerprint 是一次性的。
拿旧 offer 回放，设备侧能正常生成 answer（因为建会话不校验这些），
但**后续 DTLS 握手必然失败**——所以这条路只适合抓 SDP 文本，不能当
连通性测试。

---

## 本次抓到的关键事实

### offer（浏览器 → 设备）

```
a=group:BUNDLE 0 1                              ← 音视频共用一条传输
                                                 （设备侧 bundle-policy=3 max-bundle 的依据）
m=audio 9 UDP/TLS/RTP/SAVPF 111 63 9 0 8 13 110 126     ← m-line 0
  a=recvonly                                     ← 本机非安全上下文，拿不到麦克风
  a=rtpmap:111 opus/48000/2
m=video 9 UDP/TLS/RTP/SAVPF 96 97 ... 53        ← m-line 1，39 个 payload
  a=recvonly
  a=rtpmap:103 H264/90000
  a=fmtp:103 packetization-mode=1;profile-level-id=42001f
```

- 共 **239 行 / 7558 字节**，video 的 payload 列表占了绝大部分
- audio candidate 是 **mDNS 形式**（`9f9d7b59-...local`）→ 板子缺 mDNS 解析，
  这正是记忆里记过的那个坑；设备实际靠**自己的 host candidate** 建连，
  所以能工作，但纯 mDNS 环境会失败

### answer（设备 → 浏览器）

见 `answer.sdp`，要点：

| 字段 | 值 | 含义 |
|---|---|---|
| `m=audio ... 111` | 只留 opus | 从 offer 的 8 个里挑了 111 |
| `m=video ... 103` | 只留 1 个 H264 | 对应 offer 的 103（`packetization-mode=1`、`42001f`）|
| `a=sendonly`（两路）| 设备只发 | **因为 offer 是 recvonly**，取对偶 |
| `a=setup:active` | 设备主动发起 DTLS | offer 是 `actpass` |
| `a=group:BUNDLE 0 1` | 保持 bundle | 与 offer 一致 |
| `a=ssrc:3198525588 msid:...` | 有 ssrc | 设备是发送方，必须带 |
| `a=candidate` ×9 | 3 类地址 × 3 种协议 | 见下 |
| `a=end-of-candidates` | 收集结束 | 非 trickle 的标志 |

**9 条 candidate 的构成**（只打前 2 条日志会误判"只有 IPv6"）：

```
2409:8a28:ec5:5972:c4b2:c1ff:febb:9113   ← 运营商分配的 IPv6（UDP+TCP×2）
192.168.0.158                            ← 局域网 IPv4（这才是实际建连用的）
fe80::c4b2:c1ff:febb:9113                ← link-local IPv6
```

每条地址各有 `UDP` / `TCP active` / `TCP passive`，故 3×3 = 9。
全部是 `typ host`（没有 srflx/relay）→ **当前没配 STUN/TURN，只支持局域网直连**。

### 双向音频时 answer 会变

本次 offer 里 audio 是 `recvonly`（页面走 HTTP，浏览器禁用麦克风），
所以 answer 是 `a=sendonly`。**开麦后**（HTTPS 或 localhost）offer 变
`sendrecv`，设备侧 `session_build_speaker` 那条链路才会被协商进
answer，answer 会变成 `a=sendrecv`——这是判断"对讲链路是否真的谈成"
最直接的一行。
