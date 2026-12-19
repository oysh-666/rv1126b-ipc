# RV1126B IPC WebRTC 子系统 —— 入门与代码讲解

> **本文档面向**：第一次接触 WebRTC 的读者（会 C，懂 socket，但没写过 WebRTC）。
>
> **本文档的写法**：先讲"这东西要解决什么问题"，再讲"我们怎么解的"，
> 最后给"代码在哪一行"。所有代码引用都带文件名与行号，
> 可以直接跳过去看。
>
> **本文档不讲的**：SDP 协议逐字段解析、DTLS 握手细节、SRTP 加密算法 ——
> 这些由 GStreamer 完成，我们只调用它。

---

## 目录

- [第 0 章 先建立直觉：WebRTC 到底在干什么](#第-0-章-先建立直觉webrtc-到底在干什么)
- [第 1 章 五个必须先懂的概念](#第-1-章-五个必须先懂的概念)
- [第 2 章 一次完整的连接过程（按时间线）](#第-2-章-一次完整的连接过程按时间线)
- [第 3 章 代码地图：6 个文件分工](#第-3-章-代码地图6-个文件分工)
- [第 4 章 上行链路：视频是怎么到浏览器的](#第-4-章-上行链路视频是怎么到浏览器的)
- [第 5 章 上行链路：音频](#第-5-章-上行链路音频)
- [第 6 章 下行链路：浏览器麦克风到板子扬声器](#第-6-章-下行链路浏览器麦克风到板子扬声器)
- [第 7 章 会话生命周期：从创建到回收](#第-7-章-会话生命周期从创建到回收)
- [第 8 章 线程模型（最容易看不懂的地方）](#第-8-章-线程模型最容易看不懂的地方)
- [第 9 章 调试与自检方法](#第-9-章-调试与自检方法)
- [第 10 章 七个最隐蔽的坑](#第-10-章-七个最隐蔽的坑)
- [附录 A 关键常量速查](#附录-a-关键常量速查)
- [附录 B 名词对照表](#附录-b-名词对照表)

---

# 第 0 章 先建立直觉：WebRTC 到底在干什么

## 0.1 一句话

> **WebRTC = 让浏览器和一个设备直接建立"点对点"的音视频通道，不需要中间的流媒体服务器。**

对比一下我们已经有的 RTSP：

| | RTSP | WebRTC |
|---|---|---|
| 谁在用 | VLC、NVR、客户端软件 | **浏览器（不用装任何东西）** |
| 传输 | 通常是 TCP | **UDP** |
| 延迟 | 几百 ms ~ 数秒 | **几十 ms** |
| 加密 | 可选 | **强制**（DTLS-SRTP） |
| 双向音频 | 一般不做 | **原生支持** |
| 播放器 | 需要解码器 | **浏览器自带解码器** |

★ 我们要 WebRTC 的**唯一理由**：用户打开一个网址就能看画面、能对讲，
不用装 App、不用装插件。这在"给客户演示"和"手机访问"两个场景上是决定性的。

## 0.2 一个容易误解的点：它不是"协议"，是一套协议的组合

初学者常以为 WebRTC 是"一个协议"。实际上它是**至少六种技术的组合**：

```
WebRTC
 ├── SDP        描述"我要发什么、我能收什么"（文本格式，像简历）
 ├── ICE        找出一条能通的网络路径（NAT 穿透）
 │    ├── STUN  问服务器"我的公网地址是什么"
 │    └── TURN  实在打不通，走中继服务器
 ├── DTLS       握手 + 交换密钥（TLS 的 UDP 版本）
 ├── SRTP       用上一步的密钥加密音视频（RTP + 加密）
 ├── RTP/RTCP   音视频的封装格式 + 反馈（丢包、延迟）
 └── SCTP/DataChannel  传任意数据（本项目没用）
```

**本项目用到了哪些**：

| 技术 | 谁实现 | 我们的代码要管吗 |
|---|---|---|
| SDP | GStreamer 生成/解析 | ✅ **要**（要解析 m-line 和 payload type）|
| ICE | libnice（GStreamer 插件）| ❌ 不管 |
| DTLS | GStreamer（openssl）| ❌ 不管 |
| SRTP | libsrtp2（GStreamer 插件内部）| ❌ 不管 |
| RTP | GStreamer 的 `rtph264pay` / `rtpopuspay` | ❌ 不管（音频我们自己打包，见 5.3）|
| 视频编码 | **我们自己的 MPP 编码器** | ✅ 要（appsrc 喂帧）|
| 音频编码 | **我们自己的 Opus 编码器** | ✅ 要（推 Opus 包）|

★★ **这就是第一个关键认知**：

> **WebRTC 这一整套里，只有"视频从哪来"是必须我们自己做的。**
> 其余五层用 GStreamer 的 `webrtcbin` 一行搞定。

## 0.3 "不接管采集"—— 本项目最重要的一条设计约束

初学者最自然的想法是：

> "既然用 GStreamer，那就 `v4l2src → 编码 → webrtcbin` 一条龙呗？"

**这是错的**，而且错得很隐蔽：

```c
/* ❌ 不要这样做 */
v4l2src → mpph264enc → rtph264pay → webrtcbin
```

★★ **原因**：`v4l2src` **不会初始化 RKAIQ**。

RKAIQ 是瑞芯微的 ISP 3A 算法库（自动曝光、自动白平衡、自动对焦）。
我们的正常流程是：

```
rkaiq 初始化 → v4l2 取流 → 我们能拿到"已经调好"的画面
```

用 `v4l2src` 就等于**跳过了 rkaiq 初始化**，ISP 的 3A 不跑 ⇒
画面会严重劣化，甚至全黑。

所以本项目的结构是：

```c
/* ✅ 正确做法 */
我们的 MPP 编码器（已有，RKAIQ 已初始化）
      ↓ 已编码的 H.264 AU
   appsrc  ← 我们只需要这一个接口
      ↓
h264parse → rtph264pay → webrtcbin
```

★ **一句话记住**：`appsrc` 是"从外部喂数据进 GStreamer"的接口，
它让我们能保留已有的采集/编码链路，只把 WebRTC 当成"传输层"用。

---

# 第 1 章 五个必须先懂的概念

## 1.1 m-line（媒体行）

**是什么**：SDP 里描述"一条媒体流"的那一行。

```
m=audio 9 UDP/TLS/RTP/SAVPF 111        ← 第 0 条（音频）
m=video 9 UDP/TLS/RTP/SAVPF 96          ← 第 1 条（视频）
```

**为什么要懂它**：★★ 因为**它的下标决定 GStreamer 的 pad 名字**。

```c
/* wrtc_bridge.c:3050 左右 */
(void)snprintf(asz_pad, sizeof(asz_pad), "sink_%u", (unsigned)u32_mline);
pst_sink_pad = gst_element_request_pad_simple(pst_webrtc, asz_pad);
```

- `m-line = 0` ⇒ 要拿 `webrtcbin` 的 `sink_0` pad
- `m-line = 1` ⇒ 要拿 `sink_1` pad

⚠️ **绝对不能硬编码**。因为浏览器里 `addTransceiver()` 的顺序决定了下标：

```javascript
/* tools/net/wrtc/static/index.html:350 */
const audioTc = pc.addTransceiver('audio', {...});   // ← 先调用 ⇒ m-line 0
pc.addTransceiver('video', { direction: 'recvonly' }); // ← 后调用 ⇒ m-line 1
```

如果哪天前端调整了顺序，后端硬编码就会把音频链到视频的 pad 上 ——
**不会报错，只是没声音**。

★ 所以我们的做法是**从 offer 里解析出下标**：

```c
/* wrtc_bridge.c:672，sdp_find_media() 的用途 */
if (0 != sdp_find_media(asz_sdp, "video", psz_enc, &u32_mline, &u32_pt))
{
    CAM_LOG("[wrtc] !! offer 里没有 %s 的 video m-line", psz_enc);
    return -1;
}
```

## 1.2 payload type（PT）

**是什么**：RTP 头里那个 7 位的数字，告诉接收端"这个包里的数据是什么编码"。

常见的固定值（由 RFC 定义）：

| PT | 编码 | 说明 |
|---|---|---|
| 0 | PCMU（G.711 μ-law）| 电话质量 |
| 8 | PCMA（G.711 A-law）| 电话质量 |
| **96~127** | **动态分配** | ★ 我们的 H.264 和 Opus 都在这个区间 |

**为什么要懂它**：因为 PT 是**浏览器在 offer 里指定的**，我们必须回填。

```c
/* wrtc_bridge.c:3023 */
g_object_set(pst_pay, "pt", (guint)u32_pt, NULL);   /* ★ 从 offer 解析，不硬编码 */
```

⚠️ 如果 PT 填错：接收端会用错的解码器去解，结果是花屏或噪音。
**但连接本身是成功的** —— 所以这类 bug 的表现是"连上了但画面不对"。

## 1.3 ICE / candidate

**是什么**："我能通过这个 IP:端口 联系到我"。

一个 candidate 长这样：

```
candidate:1 1 UDP 2130706431 192.168.0.159 54321 typ host
                                ^^^^^^^^^^^^^^^^  ^^^^^  ^^^^
                                IP                  端口   类型
```

**四种类型**：

| 类型 | 含义 | 本项目有吗 |
|---|---|---|
| **host** | 本机网卡地址 | ✅ 有（局域网够用）|
| srflx | 经过 NAT 后的公网地址（要 STUN）| ❌ 不需要 |
| relay | 中继服务器（要 TURN）| ❌ 不需要 |
| prflx | 对方观察到的我们的地址 | — |

★★ **本项目的关键决策：不用 STUN/TURN**。

```javascript
/* index.html:231 */
pc = new RTCPeerConnection({
  /* ★ 局域网直连不需要 STUN/TURN。
   *   若将来要跨网段，这里要加 STUN 服务器。*/
  iceServers: [],
  bundlePolicy: 'max-bundle'
});
```

理由：IPC 和浏览器在同一个局域网里，`host` candidate 就足够。
加了 STUN 反而会让 ICE 收集变慢（要等超时才回退）。

⚠️ **代价**：跨网段（浏览器在 4G / 别的公司网络）就**连不上**。
这是已知限制，不是 bug。

## 1.4 trickle ICE vs 非 trickle

**这是一个必须做选择的关键点。**

### trickle ICE（边收集边发）

```
浏览器                         板子
  │ createOffer                  │
  │ setLocalDescription          │
  ├─ candidate 1 ───────────────►│  ← 每收集到一个就发一条
  ├─ candidate 2 ───────────────►│
  ├─ offer（不含 candidate）─────►│
```

**优点**：连接快（不用等收集完）
**缺点**：★★ **需要额外的通道传 candidate**（WebSocket 或轮询端点）

### 非 trickle（等收集完再一起发）

```
浏览器                         板子
  │ createOffer                  │
  │ setLocalDescription          │
  │ 【等 ICE gathering = complete】│
  ├─ offer（已含全部 candidate）─►│
  │                              │  createAnswer
  │                              │  【等自己的 gathering 完成】
  │◄──── answer（含全部 candidate）│
```

**优点**：✅ **只需要一个 HTTP 请求**，不需要 WebSocket
**缺点**：要等收集完（局域网只收 host，几十毫秒）

★★ **本项目选的是非 trickle**，理由很实际：

> 一个 WebSocket 服务器 = 几百行代码 + 一套连接管理 + 一套重连逻辑。
> 而局域网里 ICE 收集只要几十毫秒 —— **不值得为此加一条通道**。

### 代码里的三个对应点

**① 浏览器侧必须等**（`index.html:373`）：

```javascript
await pc.setLocalDescription(offer);
log(`offer 已生成（${offer.sdp.length} 字节）`);

/* ★ 等 ICE 收集完成（非 trickle 的前提）*/
await waitIceComplete(pc, 3500);
```

**② 板子侧必须等**（`wrtc_bridge.c:3225` 附近）：

```c
/* ---- ⑨ 等 ICE 收集完成（非 trickle 的关键）---- */
(void)clock_gettime(CLOCK_REALTIME, &st_deadline);
st_deadline.tv_sec += WRTC_GATHER_TIMEOUT_MS / 1000;

while (0 == pst_sess->s32_gather_done)
{
    if (0 != pthread_cond_timedwait(&pst_sess->st_cond,
                                    &pst_sess->st_lock, &st_deadline))
    {
        break;      /* 超时：仍然继续（见头文件说明）*/
    }
}
```

**③ 超时不放弃**（`wrtc_bridge.h:104`）：

```c
/** ICE 收集等待上限（毫秒）。
 *  ★ 超时后**仍然返回**（把当前 SDP 给浏览器）——
 *    有 host candidate 通常就够局域网连通；比"卡住不返回"好得多。*/
#define WRTC_GATHER_TIMEOUT_MS  (3000)
```

★★ **这个设计很重要**：宁可返回一份"candidate 不全"的 answer，
也不要让 HTTP 请求一直挂着 —— 浏览器端会超时、用户会以为设备坏了。

## 1.5 GStreamer 的 pad / bin / pipeline

**只要记住三件事**：

| 概念 | 类比 | 说明 |
|---|---|---|
| **pipeline** | 一条流水线 | 负责生命周期、时钟、状态机 |
| **element** | 流水线上的一个工位 | 如 `appsrc`、`h264parse` |
| **pad** | 工位的入口/出口 | `src`（出）、`sink`（入）|

**连接方式**：

```c
gst_element_link(a, b);          /* 静态 pad：a 的 src → b 的 sink */
gst_pad_link(src_pad, sink_pad); /* 动态 pad：要自己拿 pad 再连 */
```

★★ **什么时候必须用 `gst_pad_link`**：

- `webrtcbin` 的 sink pad 是**请求式**（request pad），名字叫 `sink_0`、`sink_1`
- `webrtcbin` 的 src pad 是**运行时才出现**的（remote 有轨道时）

这两处就是本项目里所有 `gst_pad_link` 的来源。

---

# 第 2 章 一次完整的连接过程（按时间线）

这是**整篇文档最重要的一章**。看懂这条时间线，后面全部好理解。

## 2.1 全景时序图

```
浏览器 (index.html)                板子 (cam_media)
────────────────────────────────────────────────────────────────
① 用户点"开始"
② getUserMedia({audio:true})       ┐
   ★ 需要 https！否则 undefined    │ 见 6.1
③ new RTCPeerConnection({iceServers:[]})
④ addTransceiver('audio', sendrecv)  → m-line 0
⑤ addTransceiver('video', recvonly)  → m-line 1
⑥ createOffer()
⑦ setLocalDescription(offer)
⑧ 【等 ICE gathering = complete】
                                   
⑨ POST /api/offer ─────────────────►  handle_offer()  [HTTP 线程]
   {sdp, type:"offer"}                    │
                                          ├─ ② 解析 video 的 m-line + PT
                                          │
                                          ├─ ③ 回收僵尸会话（腾扬声器）
                                          │
                                          ├─ ④ session_new()
                                          │     ├─ appsrc + h264parse + rtph264pay
                                          │     ├─ webrtcbin
                                          │     ├─ appsrc_a + rtpopuspay
                                          │     └─ session_build_speaker()
                                          │           └─ rtpopusdepay→opusdec
                                          │              →audioconvert→[16k/mono]
                                          │              →appsink
                                          │
                                          ├─ ⑤ set-remote-description(offer)
                                          │
                                          ├─ ⑥ pay → webrtc(sink_N) 链接
                                          │     （★ 此时才知道 N）
                                          │
                                          ├─ ⑥b rtpopuspay → webrtc(sink_M)
                                          │      ★ 必须早于 create-answer！
                                          │
                                          ├─ ⑦ create-answer
                                          ├─ ⑧ set-local-description
                                          ├─ ⑨ 【等 ICE gathering complete】
                                          │
                                          ├─ ⑩ 读 local-description
                                          │     （此时含全部 candidate）
                                          │
                                          ├─ ⑪ 起 feed_thread
                                          │
                                          └─ 返回 JSON {sdp:"...", type:"answer"}
                                          │
◄────────────────────────────────────────┘
⑩ setRemoteDescription(answer)
⑪ 状态变成 connected

     ★ 此时板子仍在等浏览器发 DTLS ClientHello
     ★ webrtcbin 自动完成 DTLS 握手 → 派生 SRTP 密钥
     
⑫ 浏览器发 PLI（要关键帧）
     ─────────────────────────────►  webrtcbin → rtph264pay 内部处理
     
⑬ 视频 RTP 包（SRTP 加密）◄────────  feed_thread 持续推帧
⑭ 音频 RTP 包（SRTP 加密）◄────────  push_audio 持续推包
⑮ 浏览器麦克风 RTP ───────────────►  webrtcbin → pad-added
                                          → rtpopusdepay → opusdec
                                          → appsink → audio_speaker_push
                                          → 板子扬声器出声
```

## 2.2 五个"顺序不能错"的地方

这条时间线里有五处顺序是**硬要求**，改动任何一处都会产生
"能连上但功能缺失"的诡异现象。

### ① 扬声器下行链必须建在 `create-answer` 之前

**代码位置**：`session_new()` 末尾（`wrtc_bridge.c:2530` 附近）

```c
/* ---- 扬声器下行：建解码链 ---- */
(void)session_build_speaker(pst_bridge, pst_sess);

/* ⚠️ pay → webrtcbin 的链接【推迟】到 set-remote-description 之后 */
```

**为什么**：

`webrtcbin` 生成 answer 时，判断"这条 m-line 是发还是收"的依据是
**本地有没有元素接在这个 m-line 上**。

如果下行链建得晚 ⇒ answer 里写成 `a=sendonly` ⇒
**浏览器据此根本不会发麦克风**。

⚠️ 表现：板子本地采集正常，但板子一个包都收不到。
日志里 answer 看起来"生成成功"。

### ② 音频 payloader 必须链在 `create-answer` 之前

**代码位置**：`wrtc_bridge.c:3050` 附近

```c
/* ---- ⑥b 音频：解析 m-line/PT 并链上 rtpopuspay ----
 * ⚠️ 必须插在 create-answer【之前】：webrtcbin 生成 answer 时
 *    要依据"哪个 m-line 已经接了发送元素"来决定 direction，
 *    晚链会得到 direction=inactive 的 answer。*/
```

同理：晚了就是 `inactive` ⇒ 浏览器不接收音频 ⇒ 没声音。

### ③ `pad-added` 是异步的 —— 所以 audio transceiver 要显式设 SENDRECV

**代码位置**：`wrtc_bridge.c:3140` 附近

```c
/* ★★ 把 audio transceiver 显式改成 SENDRECV ——
 *    ★ 为什么必须显式设而不能指望 webrtcbin 自动推断：
 *      我们的接收侧（rtpopusdepay）要等 `pad-added` 回调才能
 *      链接到 webrtcbin 的 src pad，而那个回调**跑在
 *      GMainLoop 线程里、相对 HTTP 线程是异步的** ——
 *      很可能在我们 create-answer 时还没执行。
 *      结果：answer 被写成 `a=sendonly`，
 *      浏览器据此**根本不会发送麦克风** */
if (0 != pst_sess->b_speaker_owned)
{
    GstWebRTCTransceiver *pst_tc = NULL;

    g_signal_emit_by_name(pst_webrtc, "get-transceiver",
                          (guint)u32_ml_a, &pst_tc);
    if (NULL != pst_tc)
    {
        g_object_set(pst_tc, "direction",
                     GST_WEBRTC_RTP_TRANSCEIVER_DIRECTION_SENDRECV, NULL);
    }
}
```

★★ 这是**最隐蔽的一个坑**：`pad-added` 是异步事件，
而 answer 必须同步生成。两者的时间差导致 direction 谈错。

### ④ 回收僵尸会话必须在 `session_new` 之前

**代码位置**：`handle_offer()` 步骤 ③（`wrtc_bridge.c:2906`）

```c
/* ---- ③ 先回收僵尸会话（腾出扬声器！）----
 * ★★ 这一步的位置是**硬要求**，不能挪到 session_new 之后：
 *    旧会话没被回收的话，**扬声器归属**（u32_speaker_owner）
 *    还在它手里 ⇒ 新会话 `session_build_speaker` 直接
 *    `return -2`（"该会话仍在线 —— 本会话只发不收"）。
 *    用户的感受就是"刷新一次页面，就再也听不到声音了"。*/
```

### ⑤ 喂帧线程必须最后起

**代码位置**：`handle_offer()` 步骤 ⑪

```c
/* ---- ⑪ 起喂帧线程 ---- */
pst_sess->s32_feed_run = 1;
pthread_create(&pst_sess->st_feed_thr, NULL, feed_thread, pst_sess);
```

**为什么最后**：如果先起线程，此时 answer 还没生成、
管道还没进入 PLAYING ⇒ `gst_app_src_push_buffer` 会返回
`GST_FLOW_FLUSHING` ⇒ 线程直接退出 ⇒ **会话看起来建好了但永远没画面**。

## 2.3 板子侧不知道的两件事

初学者容易以为"我们把 answer 返回去就完事了"。实际上有两件事
我们**完全看不到**，但必须理解它们的存在：

### ① DTLS 握手

answer 返回后的**几百毫秒**里，浏览器和板子在用 DTLS 交换证书、
协商 SRTP 密钥。这一段**全部由 GStreamer 完成**。

我们能观察到的唯一痕迹是：

```c
/* wrtc_bridge.c:896，on_conn_state_notify() */
g_signal_connect(pst_webrtc, "notify::connection-state",
                 G_CALLBACK(on_conn_state_notify), pst_sess);
```

状态会依次变成 `CONNECTING → CONNECTED`。
★★ **在 `CONNECTED` 之前，板子推的任何包都会被丢弃** ——
这就是为什么 `feed_thread` 一开始推的几帧是"白推"。

### ② 浏览器的 PLI（要关键帧）

浏览器发现解码失败时会发 PLI（Picture Loss Indication）。
`webrtcbin` 内部处理它，自动让 `rtph264pay` 重新发 SPS/PPS + IDR。

⚠️ 我们**不需要**自己处理 PLI —— 这是用 `webrtcbin` 白拿的好事。
（对比 `archive/handwritten-webrtc/` 里的自研栈：那里必须自己解析 RTCP 并转发 PLI。）

---

# 第 3 章 代码地图：6 个文件分工

## 3.1 总览

```
app/lib/net/wrtc/                       6600 行
├── wrtc_bridge.h      415 行   ◄── 先读这个：所有设计决策都在注释里
├── wrtc_bridge.c     3912 行   ◄── 核心：会话管理 + GStreamer 管道
├── wrtc_http.h        196 行       信令 HTTP 服务（极简，自己写的）
├── wrtc_http.c       1086 行
├── wrtc_tls.h         165 行       HTTPS（为了浏览器能开麦）
└── wrtc_tls.c         826 行

app/tools/net/wrtc/static/
└── index.html         667 行   ◄── 浏览器侧全部逻辑（原生 JS，无框架）
```

## 3.2 `wrtc_bridge.h` —— 先读它，不要先读 .c

★★ **这是本项目的习惯**：把"为什么这么做"全部写在头文件注释里，
`.c` 里只留"怎么做的"。

头文件的结构（`wrtc_bridge.h`）：

| 段落 | 内容 |
|---|---|
| 文件头 | 职责、关键设计（不接管采集 / 非 trickle / 用 GObject 信号）、线程模型 |
| 常量 | `WRTC_MAX_SESSIONS`、各种超时值 |
| `wrtc_peer_slot_t` | 对端活性检测的数据结构（见 7.4）|
| `wrtc_bridge_cfg_t` | 配置项（每个字段都有长注释说明为什么存在）|
| 接口函数 | 6 个公开函数 |

**6 个公开函数**：

```c
wrtc_bridge_t *wrtc_bridge_create(const wrtc_bridge_cfg_t *pst_cfg);
int32_t        wrtc_bridge_start(wrtc_bridge_t *pst_bridge);
int32_t        wrtc_bridge_stop(wrtc_bridge_t *pst_bridge);
void           wrtc_bridge_destroy(wrtc_bridge_t *pst_bridge);
int32_t        wrtc_bridge_push_audio(...);     /* 音频采集线程调用 */
void           wrtc_bridge_set_ref_sink(...);   /* AEC 参考信号注册 */
```

★ 注意 `push_audio` 是**唯一一个被高频调用的接口**（每秒 50 次），
其余都是生命周期管理。

## 3.3 `wrtc_bridge.c` 的五个区块

```c
wrtc_bridge.c
│
├── 【区块 1】工具函数                行 411-770
│     now_ms / now_us / wait_* / json_* / sdp_find_media
│     ★ sdp_find_media() 是最重要的 —— 从 SDP 里抠 m-line 和 PT
│
├── 【区块 2】GObject 信号回调         行 768-1010
│     on_promise_done / on_answer_created
│     on_ice_gathering_notify / on_ice_candidate
│     on_conn_state_notify
│     ★ 这些全部跑在 GMainLoop 线程里
│
├── 【区块 3】对端活性检测（问题 #25）  行 1055-1400
│     scan_stats_structure / on_peer_stats_reply
│     poll_peer_stats / session_peer_is_alive
│     ★ 见第 7.4 节
│
├── 【区块 4】会话（建/用/销毁）       行 1404-2770
│     feed_thread           ← 喂视频帧
│     session_new           ← 建管道
│     session_build_speaker ← 建下行链
│     on_pad_added          ← 下行入口
│     on_speaker_sample     ← 下行出口
│     on_ref_buffer         ← AEC 参考信号探针
│     session_free / session_is_zombie / bridge_reap_zombies
│
├── 【区块 5】对外接口                 行 2772-3912
│     handle_offer / handle_cert
│     watchdog_thread / loop_thread
│     wrtc_bridge_create / start / stop / destroy
│     wrtc_bridge_push_audio
```

## 3.4 `wrtc_http.c` —— 为什么自己写而不复用

**关键判断**（`wrtc_http.h` 文件头）：

> 归档的那份是 1923 行的**单体式**实现 —— `webrtc_http_handle_request`
> 一个函数里内联了路由、静态文件、JSON 统计、WebRTC 会话调用。
> 要把"通用 HTTP"从里面剥离出来，等于在 1900 行的函数里做手术。

**本项目真正需要的 HTTP 能力很小**：

| 能力 | 用到吗 |
|---|---|
| 解析请求行 + 头 + body（按 `Content-Length`）| ✅ |
| 路由到回调（`POST /api/offer`）| ✅ |
| 静态文件（`index.html`）| ✅ |
| keep-alive | ❌ **一律 `Connection: close`** |
| chunked 编码 | ❌ |
| 压缩 | ❌ |
| 多路复用 | ❌ |

**只注册了两个路由**（`wrtc_bridge.c:3552`、`3578`）：

```c
wrtc_http_add_route(pst_http, "POST", "/api/offer", handle_offer, pst_bridge);
wrtc_http_add_route(pst_http, "GET",  "/srv.crt",   handle_cert,  psz_cert);
```

★ 静态文件由 `wrtc_http.c` 内部处理，不走路由。

## 3.5 `wrtc_tls.c` —— 一个容易被忽略的"必需项"

★★ **没有 HTTPS 就没有对讲**。

原因（`wrtc_tls.h` 文件头）：

> 浏览器把 `getUserMedia()`（麦克风/摄像头）**只在"安全上下文"里提供**：
>
> ```
> https://192.168.0.158:8000   ✅ navigator.mediaDevices 存在
> http://192.168.0.158:8000    ❌ navigator.mediaDevices 是 undefined
> http://localhost:8000        ✅ 特例（流量不出本机）
> ```

⚠️ **这跟"媒体是否加密"是两回事**：

| | 加密了什么 |
|---|---|
| DTLS-SRTP | 只加密**媒体流** |
| HTTPS | 加密**页面本身**（JS、HTML）|

明文 HTTP 下攻击者可以改掉返回的 JS，塞一段偷偷把麦克风推走的代码，
而用户看到的界面完全正常。所以浏览器要的是
**机密性 + 完整性 + 真实性**，缺一不可。

★ 由此推出一个实用结论：**自签名证书也能开麦** ——
"安全上下文"只要求 scheme 是 `https`，不要求 CA 验证通过。

## 3.6 `index.html` —— 浏览器侧全部逻辑

667 行，**原生 JS，无任何框架/构建步骤**。

这个选择有实际理由：

| 无框架 | 好处 |
|---|---|
| 不用 npm / webpack | 板子上 `wrtc_static_dir` 直接放一个文件 |
| 不用构建 | 改一行 `adb push` 就生效 |
| 看得懂 | 排障时不用翻框架源码 |

**结构**：

```
index.html
├── <style>            内联样式（深色主题，适合监控场景）
├── <body>             状态表格 + 日志区 + <video>
└── <script>
    ├── log() / setText()         工具
    ├── waitIceComplete()         ★ 非 trickle 的关键（等 gather 完成）
    ├── checkSecureContext()      ★ 检查 https（否则麦克风不可用）
    ├── start()                   主流程
    └── window.__pc = pc          ★ 排障入口（DevTools 里可直接调）
```

★★ `window.__pc = pc` 这一行很有用（`index.html:259`）：

```javascript
/* ★ 暴露到 window：排障时可在 DevTools 里直接
 *   await __pc.getStats() 看全部字段，不必改代码重推。*/
window.__pc = pc;
```

排障时在浏览器控制台敲 `await __pc.getStats()` 就能看到
丢包、抖动、码率等全部指标 —— 不用改一行代码。

---

# 第 4 章 上行链路：视频是怎么到浏览器的

## 4.1 数据流全景

```
MPP 编码器（已有，RKAIQ 已初始化）
      │ H.264 AU（Access Unit = 一帧完整的 NAL 序列）
      ▼
stream_queue（**广播语义**：每个消费者各自有进度）
      │
      ▼  stream_queue_get(queue, sess->u64_seq, 200)
feed_thread（每会话一个）
      │ gst_buffer_new_allocate + gst_buffer_fill
      ▼  gst_app_src_push_buffer
appsrc
      ▼
h264parse
      ▼
rtph264pay
      ▼
webrtcbin（内部：ICE + DTLS + SRTP）
      ▼
UDP → 浏览器
```

## 4.2 `feed_thread` —— 最重要的 80 行

**代码位置**：`wrtc_bridge.c:1404`

### ① 首帧对齐：修掉"延迟 1 秒"的那段

```c
/* wrtc_bridge.c:1470 附近 */
if (0 == pst_sess->b_pts_base_set)
{
    stream_queue_stats_t st_qs;

    if (0 == stream_queue_get_stats(pst_bridge->st_cfg.pst_stream_queue, &st_qs))
    {
        if ((st_qs.next_sequence > 0u) &&
            (pst_sess->u64_seq < (st_qs.next_sequence - 1u)))
        {
            CAM_LOG("[wrtc] 会话 %u ★首帧对齐：%llu → %llu", ...);

            pst_sess->u64_seq = st_qs.next_sequence - 1u;   /* ★ 直接跳到最新 */
        }
    }
}
```

**这段在修什么问题？**

| 现象 | 实测数据 |
|---|---|
| 首帧的"帧陈旧"| **1103 ms** |
| 后续稳定值 | 46 ms |
| 队列深度 | 32 槽 |
| 32 ÷ 30fps | **1067 ms** ← 完全对上 |

**根因链条**：

```
新会话的 u64_seq 是 calloc 出来的 0
      ↓
但队列从开机就在跑，oldest_sequence 已经是几千
      ↓
0 < oldest ⇒ stream_queue 把我们"对齐"到 oldest
      ↓
即 32 帧之前（1 秒前）的那一帧
      ↓
下面又用【这一帧的 pts_us】当 PTS 基准
      ↓
整条 PTS 时间轴被平移了 1 秒
      ↓
webrtcbin 生成的 RTCP Sender Report 里
"NTP 时刻 ↔ RTP 时间戳"的对应关系偏了 1 秒
      ↓
浏览器按 SR 算出"这帧该在 1 秒后播"
      ↓
★ 稳定 1 秒延迟
```

★★ **关键洞察**：这不是"起点晚"，而是"时间轴平移"。
所以**追赶救不了它** —— 后面追得再快，基准已经错了。

修法：**首帧直接跳到队列最新位置**，让 PTS 基准 = "现在"。

⚠️ 为什么不对齐关键帧：WebRTC 侧浏览器会发 PLI 要 IDR，
比我们猜"哪帧是关键帧"可靠得多。

### ② 主循环

```c
/* wrtc_bridge.c:1497 附近 */
while (0 != pst_sess->s32_feed_run)
{
    /* ★★ 对端活性轮询 —— 放在循环开头：
     *   即使视频队列空着也要继续跑，否则"对端走了"期间反而停止检测。*/
    poll_peer_stats(pst_sess);

    /* ★ 200ms 超时：让循环能周期性检查 s32_feed_run（可退出）*/
    pst_frame = stream_queue_get(pst_bridge->st_cfg.pst_stream_queue,
                                 pst_sess->u64_seq, 200);
    if (NULL == pst_frame)
    {
        continue;       /* 超时：没有新帧，回到循环开头 */
    }

    /* ... 算帧陈旧、建 buffer、push ... */

    pst_sess->u64_seq = pst_frame->sequence + 1u;
    stream_queue_release(pst_bridge->st_cfg.pst_stream_queue, pst_frame);
}
```

★★ **两个容易看漏的设计**：

**① `poll_peer_stats()` 放在 `get()` 之前**

因为 `get()` 可能返回 NULL（没新帧）。如果轮询放在后面，
"没画面"期间就不会检测对端活性 —— 而那正是最需要检测的时候。

**② 200ms 超时不是随便定的**

它要同时满足两个需求：

| 需求 | 要求 |
|---|---|
| 及时拿到新帧 | 超时越短越好（30fps 是 33ms 一帧）|
| 能及时退出线程 | 超时越短越好 |

但**不能设 0**（忙等烧 CPU），也不能设太长（退出要等很久）。
200ms = 6 个帧周期，是"不误事"和"不烧 CPU"的折中。

### ③ 三个诊断量：延迟到底卡在哪

```c
/* wrtc_bridge.c:1660 附近，每 10 秒打一行 */
CAM_LOG("[wrtc] 会话 %u 延迟诊断: 帧陈旧=%ums（峰值 %ums）|"
        " push=%lluus | appsrc积压=%lluKB（峰值 %lluKB）|"
        " ★RTP滞后=%lldms(最小 %lld) | 已推 %llu 帧", ...);
```

★★ **这三个数必须一起看才能定位**：

| age（帧陈旧）| push（耗时）| level（积压）| 结论 |
|---|---|---|---|
| **大** | 快 | 小 | 延迟在**我们的流队列**里 |
| 小 | **慢** | **大** | 延迟在 **appsrc 队列**里 |
| 小 | 快 | 小 | 延迟在**下游**（网络/浏览器）|
| — | — | — | `lag` 恒为正大数 ⇒ 在按时钟 pace，积压=延迟 |
| — | — | — | `lag` 为**负数** ⇒ 不 pace，延迟在更下游 |

★ `lag` 为负数看似奇怪，但它恰恰是"无 pace"的证据 —— **不要把它当成错误**。

## 4.3 为什么 `feed_thread` 是每会话一个

因为 **每个会话的 `stream_queue` 进度是独立的**：

```c
/* wrtc_bridge.c:1503 */
pst_frame = stream_queue_get(pst_bridge->st_cfg.pst_stream_queue,
                             pst_sess->u64_seq, 200);
                             /*  ^^^^^^^^^^^^^ 每会话自己的序列号 */
```

`stream_queue` 是**广播语义**：一份数据，N 个消费者各自有进度。
（对比"队列语义"：取走就没了，第二个消费者拿不到。）

⇒ 每个消费者需要一个自己的线程来推进进度。

★ **这与 RTSP 消费者天然共存**：RTSP 有自己的 `u64_seq`，
互不干扰。所以一个板子可以同时：RTSP 推流 + WebRTC 推流 + 录像。

## 4.4 appsrc 的 caps 为什么必须是 `byte-stream, au`

```c
/* wrtc_bridge.c:2430 附近 */
pst_caps = gst_caps_new_simple("video/x-h264",
                               "stream-format", G_TYPE_STRING, "byte-stream",
                               "alignment",     G_TYPE_STRING, "au",
                               NULL);
```

| 字段 | 值 | 含义 |
|---|---|---|
| `stream-format` | `byte-stream` | 裸 H.264 字节流（**不是** AVCC 长度前缀格式）|
| `alignment` | `au` | 每次 push 是**一个完整 Access Unit** |

★★ **为什么这么设**：

- 我们的 `video_encoder.c` 已经按 **AU 边界**切帧了（一帧 = 一个完整单元）
- 写成 `nal` 会让 `h264parse` 以为每次 push 只是一个 NAL ⇒ **解不出画面**
- 写成 `avc`（AVCC）会在每个 NAL 前加 4 字节长度前缀 ⇒ 画面错乱

⚠️ **这类错误的表现统一是"连上了、没画面"**，
不会在日志里留下任何错误 —— 因为这个失败发生在 GStreamer 内部协商阶段。

## 4.5 延迟优化成果

| 阶段 | 端到端延迟 | 怎么做的 |
|---|---|---|
| 初版 | **1103 ms** | — |
| 首帧对齐后 | **44 ms** | 修掉 PTS 基准平移（见 4.2 ①）|

★ 25 倍提升，全部来自"理解时间轴语义"这一件事，
**没有改任何编码参数、没有换算法**。

---

# 第 5 章 上行链路：音频

## 5.1 与视频的关键差异

| | 视频 | 音频 |
|---|---|---|
| 编码在哪 | **我们自己的 MPP 编码器** | **我们自己的 Opus 编码器** |
| 谁打包 RTP | **GStreamer `rtph264pay`** | **我们自己的 `rtp_opus.c`** |
| 怎么进 GStreamer | `appsrc` 喂 AU | `appsrc` 喂**已打包的 Opus 包** |
| 为什么不一样 | 视频有分片逻辑（FU-A）| 音频一帧一包，简单到不值得用 GStreamer |

★★ **注意一个容易混淆的点**：

```c
appsrc_a 的 caps 是 "audio/x-opus"，但...
```

等一下，`rtpopuspay` 是**打包器**，那为什么我们的 `rtp_opus.c` 也在打包？

**答案**：`rtp_opus.c` 是给 **RTSP 路径**用的（虽然 RTSP 目前只有视频）。
WebRTC 路径走的是：

```
audio_opus_encode() → Opus 包（裸）
      ↓
wrtc_bridge_push_audio()
      ↓
appsrc(application/x-opus) → rtpopuspay → webrtcbin
```

★ 所以 WebRTC 路径的 RTP 打包是 **GStreamer 做的**，
不是 `rtp_opus.c` 做的。（这个区别在面试时容易被追问。）

## 5.2 `wrtc_bridge_push_audio` —— 编码一次，扇出 N 份

**代码位置**：`wrtc_bridge.c:3785`

```c
int32_t wrtc_bridge_push_audio(wrtc_bridge_t *pst_bridge,
                               const uint8_t *pu8_packet,
                               uint32_t       u32_len,
                               uint64_t       u64_pts_us)
{
    pthread_mutex_lock(&pst_bridge->st_lock);

    for (u32_slot = 0u; u32_slot < WRTC_MAX_SESSIONS; u32_slot++)
    {
        wrtc_session_t *pst_sess = pst_bridge->apst_sessions[u32_slot];

        if (NULL == pst_sess) { continue; }

        /* ★ 三重条件缺一不可 */
        if ((NULL == pst_sess->pst_appsrc_a) ||      /* ① 建了音频分支 */
            (0 == pst_sess->b_has_audio) ||          /* ② offer 里有 audio */
            (NULL == pst_sess->pst_pipeline))        /* ③ 管道还在跑 */
        {
            continue;
        }

        /* ... 建 buffer、填数据、push ... */
    }

    pthread_mutex_unlock(&pst_bridge->st_lock);
    return s32_ok;      /* 命中几个会话 */
}
```

★★ **核心设计：编码一次，扇出 N 份**

```
只有一个麦克风
      ↓
Opus 编码一次（在 media_audio_talk.c 里）
      ↓
push_audio
      ├─ 会话 1 的 appsrc → rtpopuspay（PT=111, SSRC=A）
      ├─ 会话 2 的 appsrc → rtpopuspay（PT=111, SSRC=B）
      └─ 会话 3 的 appsrc → rtpopuspay（PT=111, SSRC=C）
```

**为什么每个会话要有自己的 `rtpopuspay`**：
因为 **RTP 序号和 SSRC 必须每会话独立**。共用一个会导致
序号错乱、SSRC 冲突 ⇒ 浏览器解不出来。

★ 这和视频侧的"一采多编"是同一套思想：**能共享的共享，不能共享的就复制**。
编码算力最贵（共享），RTP 打包很便宜（复制）。

## 5.3 `block = FALSE` —— 绝不能反压采集线程

```c
/* wrtc_bridge.c:2470 附近 */
g_object_set(pst_sess->pst_appsrc_a,
             "caps",         pst_caps,
             "is-live",      TRUE,
             "format",       GST_FORMAT_TIME,
             "do-timestamp", FALSE,
             "max-bytes",    (guint64)WRTC_APPSRC_AUDIO_MAX_BYTES,
             /* ★★ 绝不阻塞推流线程（= 音频采集线程）*/
             "block",        FALSE,
             NULL);
```

★★ **这一行是整个音频子系统的安全底线**。

如果设成 `TRUE`（默认值）：

```
某个浏览器网络卡住
      ↓
它的 appsrc 队列满
      ↓
gst_app_src_push_buffer() 阻塞
      ↓
★ push_audio 阻塞（因为持有 bridge->st_lock）
      ↓
★ 音频采集线程阻塞
      ↓
★ ALSA 缓冲溢出（overrun）
      ↓
★ 录音出现爆音/断音
```

设成 `FALSE` 之后：

```
某个浏览器网络卡住
      ↓
它的 appsrc 丢自己的包（返回非 OK）
      ↓
我们只给这个会话记账，其他会话照常
      ↓
★ 采集线程完全不受影响
```

⚠️ 注意失败时**不能 `break`**：

```c
e_ret = gst_app_src_push_buffer(...);
if (GST_FLOW_OK == e_ret) { ... }
else
{
    /* push_buffer 在失败时已接管 buffer 所有权（会自行释放），
     * 不要在这里 unref（否则 double free）。*/
    pst_bridge->u64_audio_dropped++;
    /* ★ 不能 break —— 其他会话可能还正常 */
}
```

## 5.4 `channel-mapping-family` —— 最隐蔽的一个 caps 坑

```c
/* wrtc_bridge.c:2455 附近 */
pst_caps = gst_caps_new_simple("audio/x-opus",
                               "rate",     G_TYPE_INT, ...,
                               "channels", G_TYPE_INT, ...,
                               "channel-mapping-family", G_TYPE_INT, 0,   /* ★ */
                               NULL);
```

**为什么必须加这个字段**（源码注释原文）：

> `rtpopuspay` 的 sink template 里它是**具体值**（0 或 1），不是一个范围。
> appsrc 的 caps 若省略这个字段，
> `gst_pad_query_accept_caps_default()` 会判为不兼容：
>
> ```
> WARN gstpad.c <rtpopuspay0:sink> caps:
>   audio/x-opus, rate=16000, channels=1
>   were not compatible with:
>   audio/x-opus, channel-mapping-family=0, rate=16000, channels=1
> ```

**后果**（★★ 极其隐蔽）：

| # | 现象 |
|---|---|
| ① | 协商失败 → basesrc 报 `streaming stopped, reason not-negotiated (-4)` |
| ② | 但 `gst_app_src_push_buffer()` **仍然返回 `GST_FLOW_OK`** |
| ③ | 结果：所有"推送成功率"统计**全部正常** |
| ④ | 最终表现：协商成功、轨道也收到了、视频正常，**但一个音频包都收不到** |

★ 只有开 `GST_DEBUG=2` 才能看到那两个 WARN。

## 5.5 PTS 基准：晚加入的会话为什么要单独算

```c
/* wrtc_bridge.c:3825 附近 */
/* ★ 首包建立本会话的 PTS 基准（不减基准会让晚加入的会话"等十几秒才出声"）*/
if (0 == pst_sess->b_audio_base_set)
{
    pst_sess->u64_audio_base_us = u64_pts_us;
    pst_sess->b_audio_base_set  = 1;
}

u64_pts_ns = (u64_pts_us - pst_sess->u64_audio_base_us) * 1000u;
GST_BUFFER_PTS(pst_buf) = (GstClockTime)u64_pts_ns;
```

**如果不减基准会怎样**：

板子开机已经跑了 1 小时 ⇒ `u64_pts_us` 是一个很大的数
（3,600,000,000 微秒）。新会话收到第一个包时 PTS = 3600 秒。

`webrtcbin` 按 PTS 排期 ⇒ 会认为"这个包应该在 1 小时后播放" ⇒
**浏览器一直等，不出声**。

★ 减掉首包基准后，第一个包的 PTS = 0 ⇒ 立刻播放。

⚠️ 与视频侧的 `u64_pts_base_us` 是**两套独立的基准**（`b_audio_base_set` vs `b_pts_base_set`）。
因为音视频是两条独立链路，各自建会话的时间点可能不同。

---

# 第 6 章 下行链路：浏览器麦克风到板子扬声器

## 6.1 前提：必须有 HTTPS

```javascript
/* index.html:305 */
if (navigator.mediaDevices && navigator.mediaDevices.getUserMedia) {
    const micStream = await navigator.mediaDevices.getUserMedia({ audio: true });
}
```

**`navigator.mediaDevices` 在 http 下是 `undefined`** ⇒ 直接进 else 分支 ⇒ 只监听不对讲。

三种进入安全上下文的方式：

| 方式 | 适用 |
|---|---|
| `https://<IP>:8000` | ✅ 手机（iPhone 只能这样）|
| `http://localhost:8000` | ✅ 桌面调试（特例：流量不出本机）|
| `adb reverse tcp:8000 tcp:8000` + `http://localhost:8000` | ✅ Android |

★ 这就是 `wrtc_tls.c` 存在的全部理由。

## 6.2 完整链路

```
浏览器麦克风
      │ Opus 编码（浏览器做）
      │ RTP / SRTP
      ▼
板子 UDP（socket 归 libnice，我们看不到）
      ▼
webrtcbin（解密、解包）
      │ 【pad-added 信号】← ★ 唯一的动态点
      ▼
rtpopusdepay
      ▼
opusdec
      ▼
audioconvert
      ▼
capsfilter [16k / mono / S16LE]   ← ★ 格式钉死在这里
      │
      ├──【pad probe】──► fn_ref_cb → AEC 参考信号
      ▼
appsink
      │ 【new-sample 信号】
      ▼
on_speaker_sample()
      ▼
audio_speaker_push()
      ▼
环形缓冲（无锁 SPSC）
      ▼
speaker 播放线程（永远在写）
      ▼
ALSA → ES8390 → 扬声器
```

## 6.3 `on_pad_added` —— 下行链唯一的动态入口

**代码位置**：`wrtc_bridge.c:1787`

```c
static void on_pad_added(GstElement *pst_webrtc, GstPad *pst_pad,
                         gpointer p_user)
{
    /* ★ 兜底：拿"可能的 caps"（模板）来判断类型 */
    pst_caps = gst_pad_get_current_caps(pst_pad);
    if (NULL == pst_caps)
    {
        pst_own  = gst_pad_query_caps(pst_pad, NULL);
        pst_caps = pst_own;
    }

    /* webrtcbin 的 src pad caps 形如
     *   application/x-rtp, media=(string)audio, clock-rate=48000, encoding-name=OPUS
     * ⇒ 用 media 字段判断类型，而不是猜 pad 名字。*/
    pst_struct = gst_caps_get_structure(pst_caps, 0);
    if (NULL != pst_struct)
    {
        psz_media = gst_structure_get_string(pst_struct, "media");
    }

    if ((NULL != psz_media) && (0 == strcmp(psz_media, "audio")))
    {
        b_is_audio = 1;
    }

    if (0 != b_is_audio)
    {
        pst_sink = gst_element_get_static_pad(pst_sess->pst_depay_a, "sink");
        gst_pad_link(pst_pad, pst_sink);
    }
}
```

★★ **两个必须注意的点**：

**① `current_caps` 可能为 NULL**

某些 GStreamer 版本在 `pad-added` 触发时还没协商好 caps。
只用 `gst_pad_get_current_caps()` 会在部分环境下**漏判**。

**② 用 `media` 字段判断，不要猜 pad 名字**

pad 名字是 `src_0`、`src_1` 这种，**它和 m-line 下标不一定是同一个东西**
（取决于 webrtcbin 内部实现）。用 caps 里的 `media` 字段最可靠。

## 6.4 `capsfilter` —— 为什么必须钉死格式

```c
/* wrtc_bridge.c:2245 附近 */
pst_ref_caps = gst_caps_new_simple("audio/x-raw",
                                   "format",   G_TYPE_STRING, "S16LE",
                                   "rate",     G_TYPE_INT, 16000,
                                   "channels", G_TYPE_INT, 1,
                                   NULL);
g_object_set(pst_filter, "caps", pst_ref_caps, NULL);
```

**两个作用，缺一不可**：

| # | 作用 | 不钉死的后果 |
|---|---|---|
| ① | 给播放模块定格式（它**只接受单声道**）| 收到立体声会被当单声道处理 ⇒ **一半样本错位重排** ⇒ 声音乱掉，不报错 |
| ② | 给 AEC 定参考信号格式（必须与麦克风**严格同格式**）| 格式漂了 AEC 只会"效果变差"，**不报错** |

★★ **为什么不靠协商**：

`audioconvert` 的 src 格式取决于下游愿意接什么。
不同 GStreamer 版本 / 协商顺序得到的结果可能不同。
**格式漂了没有任何报错**，极难定位。

⚠️ 这个 16k/mono 必须与**四处**保持一致：

1. `audio_aec.h` 的 `AUDIO_AEC_SAMPLE_RATE`
2. `speaker.h` 的 `AUDIO_SPEAKER_RATE`
3. 音频编码器的 `AUDIO_OPUS_SAMPLE_RATE`
4. 这里的 capsfilter

**四处任一不一致都会出问题**，而且都是"效果不对但不报错"型。

## 6.5 `appsink` 的三个属性

```c
/* wrtc_bridge.c:2290 附近 */
g_object_set(pst_sess->pst_sink_a,
             "emit-signals", TRUE,      /* ★ 最容易漏的一个 */
             "sync",         FALSE,     /* ★ 必须关 */
             "max-buffers",  (guint)100u,
             "drop",         TRUE,
             NULL);
```

### `emit-signals = TRUE`

⚠️ **不设的话 `new-sample` 信号根本不发** ⇒ 回调永不触发 ⇒
PCM 全解出来但没人取 ⇒ **现象是"没声音"，而日志里连一行下行 PCM 都没有**。

### `sync = FALSE`

★★ **必须关**。设 `TRUE` 的话 appsink 会按管道时钟
**等到"该播放的时刻"**才交付，而我们的播放模块**自己就是时间轴**。

两者叠起来 = **双重节流** ⇒ 声音断断续续，或延迟越积越大。

### `drop = TRUE` + `max-buffers`

appsink 内部还有一层队列。设 `drop=TRUE` 让它在满时丢**新**数据而不是阻塞。

⚠️ **streaming 线程一旦被阻塞，整条下行链（包括 RTCP 反馈）都会卡住**。

★ 真正的丢帧判据在播放模块的环里，这里只是兜底。

## 6.6 为什么末端是 `appsink` 而不是 `alsasink`

**这是本项目最重要的一条硬件约束。**

### 现象

用 `alsasink` 播放下行音频，**只要一开，麦克风采集就彻底停摆**：

```
cam_audio 卡在 snd_pcm_readi（硬件指针不动）
内核报：rockchip-sai ... soc_component_trigger ... -12
```

### 机制

RV1126B 的 SAI 接口有以下行为：

| 阶段 | SAI 配置 |
|---|---|
| 纯采集时 | 被配成 **RX-only** |
| 之后想加播放 | 要重配成 TX+RX ⇒ **失败** |

⇒ 播放设备必须在**启动阶段**就打开并保持 RUNNING。

### 为什么 `alsink` 做不到

`alsasink` 会**自己打开设备**（每会话一个）。
而我们需要的是：

```
启动阶段：
  ① audio_speaker_create()   ← 打开设备 + 灌满静音 + start
  ② media_audio_talk_create() ← 此时才开采集
```

⇒ 设备必须由**外部模块全局独占**，不能交给 GStreamer。

### 结论

```
❌ webrtcbin → ... → alsasink
✅ webrtcbin → ... → appsink →【我们的播放模块】→ ALSA
```

★ 播放在 `speaker.c` 里，它的核心行为是**"永远在写"**：
环里没数据就写静音 —— 这是保住 SAI 上 TX 通路的唯一办法。

⚠️ 若改成"没数据就休眠"，SAI 会在几十毫秒后 underrun 停掉 TX，
再想开就回到"播放后开 ⇒ 采集死"。

## 6.7 参考信号探针

**代码位置**：`wrtc_bridge.c:1987`（`on_ref_buffer`）

```c
/* 挂在 capsfilter 的 src pad 上 */
GstPad *pst_ref_pad = gst_element_get_static_pad(pst_filter, "src");
gst_pad_add_probe(pst_ref_pad, GST_PAD_PROBE_TYPE_BUFFER,
                  on_ref_buffer, pst_sess, NULL);
```

**取在这个位置的理由**：

| 取点 | 问题 |
|---|---|
| ALSA 入口 | 格式由驱动/播放元素决定（可能是 48kHz 立体声）⇒ 要降采样+混单；而我们自己的"简单抽取"与 `audioresample` 的多相滤波**结果不同**，反而引入误差 |
| **`capsfilter` 之后** | ✅ 与麦克风信号**同采样率同声道**，且就是送进播放模块的**同一份数据** |

★ 额外好处：SpeexDSP 的自适应滤波器会自己吸收常数增益差异。

**探针里的原子读**：

```c
/* ★ 原子读（与 wrtc_bridge_set_ref_sink 的写入配对）*/
fn_cb     = __atomic_load_n(&pst_bridge->fn_ref_cb,  __ATOMIC_ACQUIRE);
p_cb_user = __atomic_load_n(&pst_bridge->p_ref_user, __ATOMIC_ACQUIRE);

if (NULL == fn_cb) { return GST_PAD_PROBE_OK; }   /* 没接收方 → 零开销 */
```

★ 用原子读而不是锁：这里是 **GStreamer streaming 线程**，
不能在实时路径上抢锁。

---

# 第 7 章 会话生命周期：从创建到回收

## 7.1 会话的四个状态

```
创建（session_new）
  │  b_active = 1        ← ★ 从这一刻起看门狗知道"在用"
  ▼
活跃（handle_offer 执行中）
  │  b_active = 0        ← handle_offer 返回前
  ▼
等待连接（看门狗开始按 START_GRACE 计时）
  │  connection-state == CONNECTED
  ▼
已连接（看门狗改按 LOST_GRACE 计时）
  │
  ├─ connection-state != CONNECTED 超过 10s ──► 回收
  ├─ 对端 15s 无任何活动 ────────────────────► 回收  ← 问题 #25
  └─ 存活超过 2 小时 ────────────────────────► 回收（绝对上限兜底）
```

## 7.2 三个超时值的含义

```c
/* wrtc_bridge.h:131 */
#define WRTC_SESS_START_GRACE_MS    (45000u)   /* 从未连上：45 秒 */

/* wrtc_bridge.h:136 */
#define WRTC_SESS_LOST_GRACE_MS     (10000u)   /* 连上过又掉：10 秒 */

/* wrtc_bridge.h:159 */
#define WRTC_WATCHDOG_PERIOD_MS     (2000u)    /* 扫描周期：2 秒 */

/* wrtc_bridge.h:推算式 */
#define WRTC_SESS_HANDOFF_GRACE_MS  (8000u)    /* 抢占式判死：8 秒 */
```

★★ **为什么"从未连上"要等 45 秒**：

> 必须**明显大于** `handle_offer` 的处理耗时（含 ICE 收集 3s 超时），
> 否则可能在看门狗里把一个正在协商中的会话回收掉（use-after-free）。
>
> ⚠️ 也要留够"用户在读页面/授权麦克风"的时间 ——
> iOS 的 `getUserMedia` 授权弹窗可能挂很久。

★★ **为什么"连上过又掉"只要 10 秒**：

> 已经连上过说明对方是活的，断开就是真的走了。
> 但别设 0 —— 移动网络抖动会瞬断瞬连。

## 7.3 僵尸回收：为什么需要"抢"这个动作

**代码位置**：`wrtc_bridge.c:1679`（`speaker_owner_is_stale`）

```c
/* ★★ 为什么需要"抢"这个动作（不是等看门狗回收就行）：
 *    看门狗最快也要 10s 才动一次，而**用户刷新页面后立刻重新点"开始"**
 *    是最常见的操作 —— 等 10s 用户早就以为坏了。
 *    ⇒ 新会话来的时候顺手检查一下占有者，死的就直接接管。*/
```

★ 这是一种**乐观并发**设计：不等待后台清理，而是在需要时**立即检查并接管**。

## 7.4 问题 #25：为什么"对端走了"检测不到了

这是本项目最值得深挖的一段。**建议完整读一遍。**

### 现象

浏览器关闭页面后，板子还在以 30fps 推送视频，**持续 24 分钟**。
两个会话都活着，内存 2346 MB。

### 四个机制为什么全部失效

| # | 机制 | 为什么失效 |
|---|---|---|
| ① | **ICMP Port Unreachable** | 板子 UDP socket 是 **unconnected**（`/proc/net/udp` 里 rem_address 全 0）⇒ 内核忽略 ICMP |
| ② | **DTLS `close_notify`** | 一次性包、**无重传**，关页时未必发出 |
| ③ | **libnice consent freshness**（RFC 7675）| libnice **实现了**，但 `libgstwebrtcnice` 里 **0 个 consent 符号** ⇒ 从未启用 |
| ④ | **应用层检测** | **根本不存在**（grep = 0）|

★★ 注意 ③：这不是"libnice 没实现"，而是"GStreamer 没启用"。
我一开始的假设是前者，**被源码证伪了**。

### 还有一条：状态机看不出来

```c
/* 日志里 connection-state 只有两行 */
CONNECTING → CONNECTED
/* 然后 24 分钟没变过 */
```

⇒ **`conn_state >= DISCONNECTED` 这个判据永远不成立**。

### 解法：读 GStreamer 统计

```c
/* wrtc_bridge.c:1250，poll_peer_stats() */
GstPromise *pst_promise = gst_promise_new_with_change_func(
                              on_peer_stats_reply, pst_ctx, g_free);
g_signal_emit_by_name(pst_sess->pst_webrtc, "get-stats", NULL, pst_promise);
```

**核心字段选择**：

```c
/* wrtc_bridge.c:1071，scan_stats_structure() */
gst_structure_get_uint(pst_src, "rb-exthighestseq", &u32_seq)
/*                    ^^^^^^^^^^^^^^^^
 *                    浏览器 RTCP RR 里带回的"对端已收到的最高 RTP 序号" */
```

**为什么选它**（四条硬要求全满足）：

| 要求 | `rb-exthighestseq` |
|---|---|
| 单调递增 | ✅ 它是**序号**不是"数值" |
| 只由对端驱动 | ✅ 我们不回 RR |
| 与画面/丢包无关 | ✅ 只要还在收我们的视频就一直在涨 |
| 静音也涨 | ✅ 与麦克风无关 |

**对比其他候选**：

| 候选 | 为什么不行 |
|---|---|
| `rb-packetslost` / `rb-jitter` | 是**值**：丢包为 0 时纹丝不动 |
| `have-rb` | 是 bool：只变一次 |
| `recv-pli-count` / `recv-nack-count` | 只在丢包时才涨 |
| `num-pushed` | 静音时不涨（关麦就停）—— 只作辅助 |

### 关键实现细节：回调不碰会话指针

```c
/* wrtc_bridge.c:308-320（结构体注释）*/
/* ★★ 为什么这些字段【不放在会话结构里】，而在桥上一个固定数组：
 *
 *   `get-stats` 是**异步**的 —— promise 的回调在 **webrtcbin 自己的
 *   内部线程**上执行。
 *
 *   若把 user_data 传成会话指针，而会话在回调到达前被回收
 *   ⇒ **野指针**。
 *
 *   放在桥上就完全没有这个问题：
 *     · 桥的生命周期 = 管道的生命周期，远长于任何会话；
 *     · 会话销毁时 set_state(NULL) 会**同步停掉** webrtcbin 的内部线程
 *       ⇒ **此后不可能再有回调**，写这个数组绝对安全。
 *     · 槽位下标 = 会话在 apst_sessions[] 里的下标，天然一一对应。*/
```

★★ **这是整个 bug 修复里最精妙的一点**：
把"跨线程生命周期"问题，转化成了"固定数组的下标"问题。

### 三条保护：宁可漏回收，不能误杀

```c
/* wrtc_bridge.c:1344，session_peer_is_alive() */
/* ⚠️⚠️ 三条保护，防止把"看不见"当成"对端走了"
 *       （**宁可漏回收，不能误杀**）：
 *   ① 连接后宽限期：CONNECTED 后 12 秒内不判死（等第一个 RR）；
 *   ② stats 一直读不到有效字段 ⇒ **放弃判死**（返回 1），
 *      把回收交给别的机制（绝对上限）——
 *      否则若这版 GStreamer 的字段名不匹配，会**立刻误杀所有会话**；
 *   ③ 绝对上限兜底（2 小时）。*/
```

### 实测验证

```
【观测阶段】
21:58:55  在       | seq=32102 | 静默=1726ms    ← 页面开着
21:59:05  在       | seq=32814 | 静默=7696ms    ← 刚关页
21:59:15  ★疑似走了 | seq=32814（冻结）| 静默=17696ms
【判死阶段】
22:02:05  在 | seq=30301 | 静默=9864ms
22:02:11  判死 —— 对端 15 秒无任何活动（conn-state 仍是 CONNECTED）
22:02:11  回收僵尸会话 1（存活 46.2s）
22:02:23  日志只剩采集/编码，再无"会话 1 延迟诊断"  ← 推帧停止
内存 2346m → 2298m
```

**两个交叉验证**：

1. `seq` 每 10 秒涨 2096 ≈ 210 包/秒；
   `2048 kbps ÷ 1200 字节 ≈ 213 包/秒` → 吻合 1.5%
   ⇒ 证明这确实是 RTP 包序号（不是帧号）
2. `req=20 rsp=20` — 请求与回调零丢失

---

# 第 8 章 线程模型（最容易看不懂的地方）

## 8.1 运行时到底有几个线程

```
进程 cam_media
├── main                    主线程（命令行解析、模块初始化）
├── cam_audio               ALSA 采集线程（audio/capture.c）
├── speaker 播放线程         （audio/speaker.c）
├── GStreamer 采集/编码线程   （media 侧）
├── RTSP 服务线程            （stream 侧）
│
└── WebRTC 子系统
    ├── HTTP accept          1 个          wrtc_http.c:961
    ├── HTTP 连接线程        0~N（detached）wrtc_http.c:821
    ├── GMainLoop            1 个          wrtc_bridge.c:3630
    ├── watchdog             1 个          wrtc_bridge.c:3650
    ├── feed_thread          1 个/会话      wrtc_bridge.c:3277
    │
    └── GStreamer 内部（不归我们管）
        ├── webrtcbin 内部线程  1 个/会话
        └── pipeline streaming  若干/会话
```

★★ **关键认知**：即使把我们自己的 7 个线程全合并，
GStreamer 每会话仍占 3~5 个线程。**"单线程模型"在这个架构下做不到。**

## 8.2 每个回调跑在哪个线程

**这是最容易搞错的地方。** 混淆线程会导致"看似随机的崩溃"。

| 回调 | 跑在哪个线程 | 能做什么 | 不能做什么 |
|---|---|---|---|
| `handle_offer` | **HTTP 连接线程** | 建会话、等 promise | 阻塞太久（用户等不了）|
| `on_conn_state_notify` | **GMainLoop 线程** | 无锁标量写 | 抢 `bridge->st_lock`（死锁风险）|
| `on_ice_gathering_notify` | **GMainLoop 线程** | 置标志 + 唤醒条件变量 | 同上 |
| `on_ice_candidate` | **GMainLoop 线程** | 计数 | 同上 |
| `on_answer_created` | **GMainLoop 线程** | 存指针 + 唤醒 | 同上 |
| **`on_peer_stats_reply`** | ★★ **webrtcbin 内部线程** | 只写 `bridge->ast_peer[]` | **绝不能碰会话指针** |
| `on_pad_added` | **GMainLoop 线程** | 链接 pad | 大量工作 |
| `on_speaker_sample` | **GStreamer streaming 线程** | 一次 push | 分配内存 / 打日志 / 阻塞 |
| `on_ref_buffer` | **GStreamer streaming 线程** | 一次回调 | 同上 |
| `feed_thread` | **自己的线程** | 长循环 | 长时间持锁 |
| `push_audio` | ★ **ALSA 采集线程** | 短暂持锁遍历 | 阻塞（会毁掉录音）|

## 8.3 两种同步方式：为什么不全用锁

### 用锁的地方

```c
pthread_mutex_t st_lock;    /* bridge 级：保护 apst_sessions[] */
```

**纪律**：★ **锁内不做 GStreamer 调用**。

```c
/* ★ 不要在持 st_lock 时调用 —— 保持"锁内不做 GStreamer 调用"的纪律 */
static void poll_peer_stats(wrtc_session_t *pst_sess)
```

理由：GStreamer 调用可能触发回调，回调可能想拿同一把锁 ⇒ 死锁。

### 不用锁的地方

```c
/* wrtc_bridge.c:255-270 */
/* ★ 这三个字段由**多个线程**读写：
 *     u64_create_ms  : session_new（HTTP 线程）写，看门狗读
 *     s32_conn_state : notify::connection-state（GMainLoop 线程）写，
 *                      看门狗 / build_speaker 读
 *   ⇒ 全部用 **volatile** + 单字读写（不打锁）。
 *     理由：GMainLoop 线程里回调栈很深，再去抢 bridge->st_lock
 *     有死锁风险（锁序：bridge→sess，而这里只有 sess→无）。
 *     而这些字段都是 4/8 字节标量，aarch64 上天然原子。*/
```

★★ **判断标准**：

| 情况 | 做法 |
|---|---|
| 单个 4/8 字节标量 | **不加锁**（aarch64 天然原子）+ `volatile` |
| 多个字段要一致 | **加锁** |
| 指针 + 生命周期 | **加锁** 或**延迟释放** |
| 实时线程读 | **原子读**（`__atomic_load_n`）|

### 无锁 SPSC 环（音频侧）

```c
/* audio/aec.c:84-175 */
u32_wr = __atomic_load_n(&pst_ring->u32_wr, __ATOMIC_RELAXED);
u32_rd = __atomic_load_n(&pst_ring->u32_rd, __ATOMIC_ACQUIRE);   /* ★ */
...
__atomic_store_n(&pst_ring->u32_wr, u32_wr + u32_n, __ATOMIC_RELEASE);  /* ★ */
```

★ `ACQUIRE` / `RELEASE` 的配对是唯一的内存序要求：
它保证"先写完数据，再更新索引"对另一个核可见。

⚠️ 写反了在 x86 上没问题（强内存序），在 **AArch64 上会读到半截数据**
—— 这类 bug 只在板子上偶发，宿主机测试永远测不出来。

## 8.4 为什么 `feed_thread` 不建议合并进事件循环

| 原因 | 说明 |
|---|---|
| ① **实时路径** | 30fps → 33.3ms 一帧。GLib 主循环的 timeout 精度受事件负载影响，**没有实时保证** |
| ② **已经是事件驱动** | `stream_queue_get(..., 200)` 就是"阻塞等待 + 超时"，合并后不会更快 |
| ③ ★★ **故障隔离** | 见下 |

**故障隔离对比**（这一条是决定性的）：

```
【现在：独立线程】
appsrc 阻塞（下游网络差）
   ↓
只卡住 feed_thread
   ↓
watchdog 照常跑 ⇒ 仍能回收僵尸会话
HTTP 照常响应   ⇒ 用户仍能刷新页面自愈

【合并后：同一循环】
appsrc 阻塞
   ↓
卡住整个事件循环
   ↓
watchdog 停摆 ⇒ 僵尸会话永远不回收（★ 问题 #25 复发）
HTTP 无响应   ⇒ 页面卡死，用户只能硬断电
```

---

# 第 9 章 调试与自检方法

## 9.1 三层可观测性

```
第一层：板子日志（CAM_LOG）
   ↓ 看不到
第二层：浏览器 DevTools（window.__pc.getStats()）
   ↓ 看不到
第三层：GST_DEBUG=2（GStreamer 内部 WARN）
```

★★ **为什么需要三层**：很多故障在某一层是"完全正常"的。

典型案例：`channel-mapping-family` 缺失（见 5.4）
- 第一层：`push_buffer` 返回 OK，统计全正常
- 第二层：轨道收到了、视频正常
- **第三层：才看到 `not-negotiated` 的 WARN**

## 9.2 板子侧：关键日志行

### 连接建立

```
[wrtc] 收到 offer（body 7560 字节 → SDP 7432 字节）
[wrtc] offer: video m-line=1，H264 payload type=96
[wrtc] 会话 1: pay → webrtc(sink_1) 已链接
[wrtc] 会话 1: rtpopuspay → webrtc(sink_0) 已链接（pt=111, 1ch@16000Hz）
[wrtc] 会话 1: answer 已生成
[wrtc] 会话 1: ICE 收集完成（candidate 2 条）
[wrtc] 会话 1 就绪（等浏览器 setRemoteDescription）
[wrtc] 连接状态: CONNECTING
[wrtc] 连接状态: CONNECTED          ← ★ 此时才能真正传媒体
```

### 延迟诊断（每 10 秒）

```
[wrtc] 会话 1 延迟诊断: 帧陈旧=46ms（峰值 1103ms）| push=85us |
       appsrc积压=0KB（峰值 12KB）| ★RTP滞后=-3ms(最小 -8) | 已推 3120 帧
```

**判读方法**（重贴一次，这是最实用的排障表格）：

| age | push | level | lag | 结论 |
|---|---|---|---|---|
| **大** | 快 | 小 | — | 延迟在**我们的流队列** |
| 小 | **慢** | **大** | — | 延迟在 **appsrc 队列** |
| 小 | 快 | 小 | ≈0 | **正常** |
| 小 | 快 | 小 | **恒为正大数** | 在按时钟 pace，积压=延迟 |
| 小 | 快 | 小 | **负数** | 不 pace，延迟在更下游（网络/浏览器）|

### 对端活性（每 10 秒）

```
[wrtc] 会话 1 对端活性: 在 | seq=32814 pushed=16400 have_rb=1 valid=1 |
       静默=1726ms | req=20 rsp=20 bad=0
```

**判读要点**：

| 观察 | 含义 |
|---|---|
| `seq` 每秒涨 ~30 | 正常（30fps 序号）|
| `seq` / `pushed` **双双冻结** | **对端已走**（僵尸）|
| `have_rb=0` 且 `valid=0` | 字段名不匹配或未填充 ⇒ **绝不能判死** |
| `req=20 rsp=20` | 请求与回调零丢失 |
| `req >> rsp` | `get-stats` 有丢失（webrtcbin 内部线程忙）|

## 9.3 浏览器侧：DevTools 三个入口

### ① 直接看 RTCPeerConnection

```javascript
// index.html 已经把 pc 暴露到 window
await __pc.getStats()
```

**重点看两组**：

```javascript
// 出向（板子 → 浏览器）
{
  type: "outbound-rtp",
  kind: "video",
  packetsSent: 3120,
  bytesSent: 2457600,
  framesEncoded: 3120,
  qualityLimitationReason: "none"    // ← ★ 若为 "bandwidth" 说明带宽不够
}

// 入向（浏览器 → 板子）
{
  type: "inbound-rtp",
  kind: "audio",
  packetsReceived: 16400,
  jitter: 0.008,
  packetsLost: 0
}
```

### ② 看 ICE 状态

```javascript
__pc.iceConnectionState      // "connected" / "checking" / "failed"
__pc.iceGatheringState       // "complete" / "gathering"
__pc.connectionState         // "connected" / "disconnected"
```

### ③ 看 SDP

```javascript
__pc.localDescription.sdp
__pc.remoteDescription.sdp
```

★ 重点看两行：

```
m=audio 9 UDP/TLS/RTP/SAVPF 111        ← m-line 顺序 + PT
a=sendrecv                              ← 方向对吗？
```

⚠️ 如果是 `a=sendonly` 而我们期望 `sendrecv` ⇒ 见 2.2 ③（transceiver 没显式设）。

## 9.4 `GST_DEBUG` 的正确用法

```bash
# 只看 WARN 和 ERROR（★ 最常用）
export GST_DEBUG=2
./cam_media --sub-encode --webrtc ...

# 只看 webrtcbin 相关
export GST_DEBUG=webrtcbin:5

# 只看 RTP 打包
export GST_DEBUG=rtph264pay:5,rtpopuspay:5

# 看 caps 协商（★ 排查 not-negotiated 必用）
export GST_DEBUG=GST_CAPS:5
```

⚠️ **不要用 `GST_DEBUG=5`（全部）** —— 会输出几万行/秒，
日志文件瞬间几十 MB，反而看不到关键行。

## 9.5 五个"必查"动作

按这个顺序查，能覆盖 90% 的问题：

| # | 查什么 | 命令 |
|---|---|---|
| 1 | 板子日志有 offer 吗 | `adb logcat \| grep wrtc` 或看 `/userdata/log/cam.log` |
| 2 | answer 返回了吗 | 浏览器 Network 面板看 `/api/offer` 状态码 |
| 3 | ICE 连上了吗 | 浏览器 `__pc.iceConnectionState` |
| 4 | 有 RTP 包吗 | 板子日志"已推 N 帧"在涨吗 |
| 5 | 解码了吗 | 浏览器 `<video>` 的 `videoWidth` 是否 > 0 |

★ 第 5 条是最硬的判据：

```javascript
document.querySelector('video').videoWidth   // 0 = 没解码成功
```

---

# 第 10 章 七个最隐蔽的坑

每一条都真实踩过、有日志证据。**面试时讲这些比讲功能有说服力。**

## 坑 1：`channel-mapping-family` 缺失 → 音频包一个都发不出去

| 项 | 内容 |
|---|---|
| **症状** | 协商成功、轨道收到、视频正常，**但一个音频 RTP 包都没有** |
| **误导性** | `gst_app_src_push_buffer()` 返回 `GST_FLOW_OK`，所有统计正常 |
| **根因** | `rtpopuspay` 的 sink template 里该字段是具体值，appsrc caps 省略 ⇒ `gst_pad_query_accept_caps_default()` 判不兼容 |
| **发现方式** | `GST_DEBUG=2` 才看到 `not-negotiated (-4)` |
| **教训** | ★★ **`push_buffer` 返回 OK 不等于数据发出去了** |

## 坑 2：`audioconvert` 之后格式不确定 → AEC 悄悄失效

| 项 | 内容 |
|---|---|
| **症状** | 回声消不干净，但**没有任何报错**，ERLE 数字看着还行 |
| **根因** | `audioconvert` 的 src 格式取决于下游愿意接什么，不同版本/协商顺序结果不同 |
| **修法** | 显式 `capsfilter` 钉死 16k/mono/S16LE |
| **教训** | ★ 参考信号的格式**必须钉死**，不能靠协商 |

## 坑 3：`appsink` 忘记 `emit-signals` → 没声音但链路全建好

| 项 | 内容 |
|---|---|
| **症状** | 日志显示"扬声器下行已建"、"pad-added 已接通"，但没声音 |
| **根因** | `emit-signals` 默认 FALSE ⇒ `new-sample` 信号不发 ⇒ 回调永不触发 |
| **判据** | ★ 日志里**连一行"下行 PCM #N"都没有** |
| **教训** | 属性默认值是"安静的不工作"，不是"大声的报错" |

## 坑 4：`appsink` 的 `sync=TRUE` → 双重节流

| 项 | 内容 |
|---|---|
| **症状** | 声音断断续续，或延迟越积越大 |
| **根因** | appsink 按管道时钟等到"该播放的时刻"才交付，而播放模块自己也是时间轴 |
| **修法** | `sync=FALSE` |
| **教训** | ★ 音频链路上**只能有一个时间轴** |

## 坑 5：`m=audio` 顺序变了 → pad 链错

| 项 | 内容 |
|---|---|
| **症状** | 连上了但没声音（或画面卡住）|
| **根因** | 前端调换 `addTransceiver` 顺序 ⇒ m-line 下标变 ⇒ 硬编码的 `sink_0`/`sink_1` 错位 |
| **修法** | 从 offer 解析下标（`sdp_find_media`）|
| **教训** | ★ 任何来自对端的编号**都必须解析，不能硬编码** |

## 坑 6：`appsrc` 默认 `block=TRUE` → 堵住采集线程

| 项 | 内容 |
|---|---|
| **症状** | 某个浏览器网络差时，板子录音出现爆音/断音 |
| **根因** | appsrc 队列满 ⇒ `push_buffer` 阻塞 ⇒ 持锁 ⇒ 采集线程阻塞 ⇒ ALSA overrun |
| **修法** | 音频 appsrc 设 `block=FALSE` |
| **教训** | ★★ 任何"由实时线程调用"的函数，都必须验证**不会阻塞** |

## 坑 7：首帧序号从 0 开始 → 稳定延迟 1 秒

| 项 | 内容 |
|---|---|
| **症状** | 端到端延迟稳定在 1103ms，怎么调编码参数都没用 |
| **根因** | `u64_seq = 0` 被 `stream_queue` 对齐到 `oldest`（32 帧前）⇒ PTS 基准错了 1 秒 |
| **修法** | 首帧直接跳到 `next_sequence - 1` |
| **教训** | ★★★ **时间轴错了，追赶救不了** |

---

## 坑的元规律：五条"不报错"的失败

上面 7 个坑里，有 **5 个的表现都是"不报错"**：

| 坑 | 表现 |
|---|---|
| 1 | `push_buffer` 返回 OK |
| 2 | AEC 只是效果差 |
| 3 | 回调只是不触发 |
| 5 | 只是没声音 |
| 7 | 只是延迟大 |

⇒ **本项目反复强调的一条纪律**：

> **「默认不生效」比「报错」危险得多。**
> 所以：每个 `set_*` 之后要**回读校验**，
> 每个「能打开/能 push」之后要**真的读/发一次**，
> 每个「应该是这个格式」的地方要**显式钉死**。

---

# 附录 A 关键常量速查

## A.1 会话与超时

| 常量 | 值 | 位置 | 含义 |
|---|---|---|---|
| `WRTC_MAX_SESSIONS` | **4** | `.h:101` | 并发浏览器数 |
| `WRTC_GATHER_TIMEOUT_MS` | 3000 | `.h:104` | 等 ICE 收集上限 |
| `WRTC_SESS_START_GRACE_MS` | 45000 | `.h:131` | 从未连上的容忍 |
| `WRTC_SESS_LOST_GRACE_MS` | 10000 | `.h:136` | 连上后掉线的容忍 |
| `WRTC_SESS_HANDOFF_GRACE_MS` | 8000 | `.h:150` | 抢占式判死容忍 |
| `WRTC_WATCHDOG_PERIOD_MS` | 2000 | `.h:159` | 看门狗扫描周期 |
| `WRTC_PROMISE_TIMEOUT_MS` | 3000 | `.h:162` | promise 等待上限 |
| `WRTC_SDP_MAX` | 16384 | `.h:165` | SDP 缓冲上限 |

## A.2 对端活性（问题 #25）

| 常量 | 值 | 含义 |
|---|---|---|
| `WRTC_PEER_POLL_MS` | 2000 | `get-stats` 轮询周期 |
| `WRTC_PEER_PENDING_MAX_MS` | 6000 | 请求在飞的上限（超时放弃）|
| `WRTC_PEER_IDLE_TIMEOUT_MS` | 15000 | 对端静默多久判死 |
| `WRTC_PEER_FIRST_RR_GRACE_MS` | 12000 | CONNECTED 后等首个 RR 的宽限 |
| `WRTC_SESS_ABS_MAX_MS` | 7200000 | 会话绝对上限（2 小时兜底）|

## A.3 音视频参数

| 项 | 值 | 说明 |
|---|---|---|
| 视频编码 | H.264（可选 H.265）| 我们的 MPP 编码器 |
| 视频 RTP 时钟 | **90000 Hz** | 标准 |
| 音频编码 | **Opus** | 浏览器强制要求 |
| 音频采样率 | **16000 Hz** | |
| 音频声道 | **1（mono）** | IPC 只有一个麦克风 |
| 音频码率 | 32 kbps | |
| **音频 RTP 时钟** | **48000 Hz** | ★ RFC 7587 规定，与采样率无关 |
| **音频时间戳增量** | **960** | 48000 × 0.02 s |
| Opus 帧长 | 20 ms = **320 样本**@16k | |
| 实测 Opus 包大小 | **80 字节** | 32000 ÷ 50 ÷ 8 = 80 ✓ |

⚠️ **最容易混的两个数**：

```
320  ← 编码用的样本数（16000 × 0.02）
960  ← RTP 时间戳增量（48000 × 0.02）   ← ★ 不是 320！
```

写成 320 的后果不是"略有偏差"，而是**音频时间轴慢 3 倍**
⇒ 浏览器抖动缓冲无限增长 ⇒ 声音越来越延迟 ⇒ 最终被丢弃。

## A.4 下行音频

| 项 | 值 |
|---|---|
| 播放采样率 | 16000 Hz |
| 播放声道 | **2**（硬件双声道，mono 复制两路）|
| 播放周期 | 320 帧 = 20 ms |
| 环形缓冲 | 16384 样本 ≈ 1 秒 |
| 目标积压 | 1600 样本 = 0.1 秒 |
| 上限 | 8000 样本 = 0.5 秒 |
| 默认音量 | 40% |

## A.5 appsrc 配置对照

| 项 | 视频 | 音频 |
|---|---|---|
| caps | `video/x-h264, stream-format=byte-stream, alignment=au` | `audio/x-opus, rate=16000, channels=1, channel-mapping-family=0` |
| `is-live` | TRUE | TRUE |
| `do-timestamp` | **FALSE** | **FALSE** |
| `block` | 默认（TRUE）| ★★ **FALSE** |
| `max-bytes` | `WRTC_APPSRC_MAX_BYTES` | 128 KB |

★ 视频 `block=TRUE` 是**故意**的：它提供背压，让 `feed_thread` 自然不会推太快。
音频 `block=FALSE` 也是**故意**的：它绝不能让背压传到采集线程。

---

# 附录 B 名词对照表

| 缩写 | 全称 | 中文 | 本项目用在哪 |
|---|---|---|---|
| SDP | Session Description Protocol | 会话描述协议 | 信令交换 |
| ICE | Interactive Connectivity Establishment | 交互式连接建立 | 找网络路径 |
| STUN | Session Traversal Utilities for NAT | NAT 会话穿透 | ❌ 不用 |
| TURN | Traversal Using Relays around NAT | NAT 中继穿透 | ❌ 不用 |
| DTLS | Datagram TLS | 数据报 TLS | 密钥交换 |
| SRTP | Secure RTP | 加密 RTP | 媒体加密 |
| RTP | Real-time Transport Protocol | 实时传输协议 | 媒体封装 |
| RTCP | RTP Control Protocol | RTP 控制协议 | 反馈（RR/PLI/NACK）|
| RR | Receiver Report | 接收端报告 | ★ 问题 #25 的数据源 |
| PLI | Picture Loss Indication | 图像丢失指示 | 请求关键帧 |
| NACK | Negative Acknowledgement | 否定确认 | 请求重传 |
| TWCC | Transport-Wide Congestion Control | 全传输层拥塞控制 | 拥塞控制（GStreamer 侧）|
| PT | Payload Type | 载荷类型 | 编解码标识 |
| SSRC | Synchronization Source | 同步源 | 流标识 |
| m-line | Media Line | 媒体行 | ★ 决定 pad 名字 |
| AU | Access Unit | 访问单元 | 一帧完整的编码数据 |
| FU-A | Fragmentation Unit A | 分片单元 A | H.264 分片（大帧切包）|
| AAC | Advanced Audio Coding | 高级音频编码 | ❌ 专利，不用 |
| Opus | — | — | ✅ 音频编码 |
| AEC | Acoustic Echo Cancellation | 声学回声消除 | 对讲必需 |
| NS | Noise Suppression | 降噪 | |
| AGC | Automatic Gain Control | 自动增益控制 | ❌ 默认关 |
| ERLE | Echo Return Loss Enhancement | 回声抑制量 | AEC 效果指标 |
| MPP | Media Process Platform | 瑞芯微媒体处理平台 | 视频编解码 |
| RKAIQ | Rockchip Image Quality | 瑞芯微图像质量库 | ISP 3A |
| ISP | Image Signal Processor | 图像信号处理器 | |
| SAI | Serial Audio Interface | 串行音频接口 | ★ 全双工限制 |
| DAPM | Dynamic Audio Power Management | 动态音频电源管理 | codec 路由 |

---

## 附：读代码的建议顺序

给第一次读这个模块的人：

| 顺序 | 读什么 | 目标 | 预计时间 |
|---|---|---|---|
| 1 | `wrtc_bridge.h` 文件头 | 理解三条关键设计 | 15 min |
| 2 | 本文第 2 章 | 建立时间线直觉 | 20 min |
| 3 | `index.html` 的 `start()` | 看对端做了什么 | 10 min |
| 4 | `handle_offer()` 全流程 | 看我们做了什么 | 40 min |
| 5 | `feed_thread()` | 理解上行 | 20 min |
| 6 | `session_build_speaker()` | 理解下行 | 20 min |
| 7 | `on_pad_added` + `on_speaker_sample` | 理解动态链接 | 15 min |
| 8 | 第 7.4 节（问题 #25）| 理解最精妙的部分 | 30 min |

⚠️ **不要按文件顺序读 `.c`** —— 它是按"工具 → 信号回调 → 会话 → 对外接口"组织的，
跟数据流方向不一致，会越读越乱。

★ 建议**按数据流方向读**：`handle_offer` → `feed_thread` → `push_audio` → `on_pad_added`。

---

**文档完**

> **维护提示**：本文档所有代码行号基于 2026-10-25 的版本。
> 若代码有变动，行号会漂移，但函数名和设计理由不变 ——
> 优先按函数名搜索。
