# GStreamer webrtcbin 源码导读

> **版本**：gst-plugins-bad **1.24.13**
> **源码位置**：`/home/oysh/sdk-src-gst/gst-plugins-bad-1.24.13/ext/webrtc/`
> **总规模**：约 15500 行（`gstwebrtcbin.c` 一个文件就占 9261 行）
>
> **本文档的用法**：
> 每个模块分三节 ——
> ① **作用**：它解决什么问题（不涉及代码）
> ② **工作流程**：它怎么运转的（不涉及代码，只讲原理）
> ③ **该看哪段代码**：精确到行号，以及**按什么顺序看**
>
> ⚠️ 如果你时间有限，先看 [第 0 章](#第-0-章-整体架构) 和 [附录 B 推荐阅读顺序](#附录-b-推荐阅读顺序)。

---

## 目录

**整体**
- [第 0 章 整体架构](#第-0-章-整体架构)

**第一组：核心骨架**
- [模块 1 webrtcbin 是什么](#模块-1-webrtcbin-是什么)
- [模块 2 任务队列与内部线程](#模块-2-任务队列与内部线程)
- [模块 3 Pad 系统](#模块-3-pad-系统)

**第二组：会话协商（控制面）**
- [模块 4 Transceiver](#模块-4-transceiver)
- [模块 5 SDP 校验](#模块-5-sdp-校验)
- [模块 6 生成 offer / answer](#模块-6-生成-offer--answer)
- [模块 7 设置本地 / 远端描述](#模块-7-设置本地--远端描述)

**第三组：媒体传输（数据面）**
- [模块 8 TransportStream](#模块-8-transportstream)
- [模块 9 TransportSendBin](#模块-9-transportsendbin)
- [模块 10 TransportReceiveBin](#模块-10-transportreceivebin)
- [模块 11 rtpbin 集成](#模块-11-rtpbin-集成)
- [模块 12 管道搭建](#模块-12-管道搭建)

**第四组：状态与统计**
- [模块 13 状态聚合](#模块-13-状态聚合)
- [模块 14 协商触发](#模块-14-协商触发)
- [模块 15 统计](#模块-15-统计)

**第五组：可选能力**
- [模块 16 DataChannel 与 SCTP](#模块-16-datachannel-与-sctp)
- [模块 17 载荷类型与 FEC/RTX 协商](#模块-17-载荷类型与-fecrtx-协商)
- [模块 18 ICE Candidate 管理](#模块-18-ice-candidate-管理)
- [模块 19 TOS / QoS](#模块-19-tos--qos)

**辅助**
- [模块 20 utils](#模块-20-utils)
- [模块 21 插件注册](#模块-21-插件注册)
- [模块 22 元素状态机与插件检查](#模块-22-元素状态机与插件检查)

**附录**
- [附录 A 依赖的外部模块](#附录-a-依赖的外部模块)
- [附录 B 推荐阅读顺序](#附录-b-推荐阅读顺序)
- [附录 C 关键概念对照表](#附录-c-关键概念对照表)
- [附录 D 全局数据结构地图](#附录-d-全局数据结构地图)

---

# 第 0 章 整体架构

## 0.1 一句话定位

> **webrtcbin 是一个 GstBin（容器元素）**：
> 对外表现为「一个元素、两种 pad」，对内则是**一整套动态搭建的子管道** ——
> 包含 rtpbin、rtpjitterbuffer、rtprtxsend、rtpredenc、dtlssrtpenc、
> nicesrc/nicesink 等十几个元素。
>
> ★ 它自己**不实现任何协议**，只做「编排 + 参数搬运 + 状态聚合」。

## 0.2 三个平面

理解这个模块的关键，是分清它内部有三个几乎独立的平面：

```
┌──────────────────────────────────────────────────────────────┐
│  ① 控制面（SDP 协商）                                          │
│                                                              │
│   应用 ──create-offer/create-answer──► 生成 SDP 文本           │
│   应用 ──set-remote-description─────► 按对端 SDP 调整内部       │
│                                                              │
│   ★ 主要发生在任务队列线程里（见模块 2）                        │
├──────────────────────────────────────────────────────────────┤
│  ② 数据面（媒体流）                                            │
│                                                              │
│   sink_%u ──► clocksync ──► FEC 编码 ──► rtpbin ──┐           │
│                                                    ├► funnel │
│   src_%u  ◄── rtpbin ◄── dtlssrtpdec ◄── nicesrc ─┘           │
│                                                              │
│   ★ 主要发生在 GStreamer streaming 线程里                      │
├──────────────────────────────────────────────────────────────┤
│  ③ 状态面（观测上报）                                          │
│                                                              │
│   ICE 状态 ┐                                                 │
│   DTLS 状态 ├─► 聚合 ──► connection-state 等 4 个属性          │
│   SCTP 状态 ┘                └─► 发 notify 信号给应用          │
│                                                              │
│   ★ 主要发生在 GMainLoop 线程里（见模块 2）                      │
└──────────────────────────────────────────────────────────────┘
```

★★ **三个平面的线程不一样，这是读懂本模块最大的门槛。**
看任何一段代码之前，先问自己：**这段跑在哪个线程上？**

## 0.3 文件地图

| 文件 | 行数 | 属于哪个平面 | 一句话作用 |
|---|---|---|---|
| **`gstwebrtcbin.c`** | **9261** | 全部 | ★ 核心，包含所有编排逻辑 |
| `gstwebrtcbin.h` | 185 | — | ★ **先读**：核心结构体定义 |
| `gstwebrtcstats.c` | 1029 | 观测 | W3C 格式统计收集 |
| `webrtcdatachannel.c` | 1236 | 数据（旁路）| DataChannel 对象 |
| `webrtcsdp.c` | 960 | 控制 | SDP 合法性校验 + 方向/DTLS 协商 |
| `transportsendbin.c` | 537 | 数据 | 发送侧子管道（加密 + 发送）|
| `transportreceivebin.c` | 420 | 数据 | 接收侧子管道（接收 + 解密）|
| `transportstream.c` | 385 | 数据 | **一条 m-line 的传输上下文** |
| `utils.c` | 275 | 辅助 | 小工具集合 |
| `webrtcsctptransport.c` | 251 | 数据（旁路）| SCTP 传输壳体 |
| `webrtctransceiver.c` | 226 | 控制 | GstWebRTCRTPTransceiver 子类 |
| `fwd.h` | 50 | — | 前向声明 |
| `gstwebrtc.c` | 39 | — | 插件注册（就 1 个元素）|

## 0.4 核心对象关系

这是最重要的图 —— **不理解这五个对象的关系，9261 行会看得毫无头绪**：

```
GstWebRTCBin（1 个）
│
├─ priv->transceivers[]  ──── WebRTCTransceiver（N 个，每个 m-line 一个）
│                              │
│                              └─► stream ──► TransportStream
│                                              │
├─ priv->transports[]  ─────────────────────────┤
│                                               │
│                              ┌────────────────┴────────────────┐
│                              │     TransportStream（N 个）      │
│                              │                                 │
│                              │  · session_id                   │
│                              │  · ptmap[]    （PT → 编码器）     │
│                              │  · ssrcmap[]  （SSRC → 会话/PT） │
│                              │  · send_bin   （发送子管道）      │
│                              │  · receive_bin（接收子管道）      │
│                              │  · rtxsend / rtxreceive / reddec │
│                              └─────────────────────────────────┘
│
├─ rtpbin（1 个，所有 session 共用）
├─ rtpfunnel（1 个，BUNDLE 时把多个 session 汇到一条传输）
│
└─ priv->ice / priv->ice_stream_map[]  ──► GstWebRTCICE（ICE 代理）
```

★★ **关键理解**：
- **Transceiver = 一个 m-line 的逻辑概念**（我发什么、收什么）
- **TransportStream = 一条 m-line 的传输资源**（用哪个 PT、哪个 SSRC、哪条管道）
- 两者**一对一**，但**拆开是因为职责不同**：
  - Transceiver 是「对外可见的对象」（应用能 get-transceiver 拿到它）
  - TransportStream 是「内部资源容器」（应用看不到）

---

# 模块 1 webrtcbin 是什么

## 1.1 作用

webrtcbin 把 WebRTC 那一整套（ICE / DTLS / SRTP / RTP / RTCP）
**包装成 GStreamer 的一个元素**，让应用可以用「搭管道」的方式使用 WebRTC，
而不必自己实现协议。

它承诺给应用的就三件事：

| 承诺 | 手段 |
|---|---|
| **你给我媒体数据，我负责送到对端** | `sink_%u` 请求式 pad |
| **对端发来的媒体，我从这里给你** | `src_%u` 动态 pad |
| **SDP 我给你生成，你给我 SDP 我照着配** | 信号 + 属性 |

★ **它不承诺**：
- 不负责把 SDP 传出去（那是应用的信令层，见 `WebRTC子系统-入门与代码讲解.md`）
- 不负责拥塞控制决策（只提供 TWCC 测量数据）
- 不负责采集/编码（那是你自己的元素）

## 1.2 工作流程

**创建时**：

```
gst_element_factory_make("webrtcbin")
    │
    ├─ 检查运行环境（libnice / dtls / sctp 插件是否都在）
    │
    ├─ 建 rtpbin（一个空的 rtpbin，session 之后按需建）
    │
    ├─ 建 ICE 代理对象（GstWebRTCICE，此时不收集 candidate）
    │
    └─ 建内部线程（GMainLoop，用于处理 promise 和异步任务）
```

★ 注意：**创建时不建任何传输管道**。管道是「随着协商进展一条条建出来的」。

**运行时的生命周期**：

```
① 应用请求 sink pad（我要发一路）
      │
      ▼
② 应用请求生成 offer
      │
      ▼
③ 应用把对端 answer 塞进来（set-remote-description）
      │
      ▼   ★ 从这里开始内部才开始真正搭管道
④ 建 TransportStream（发 + 收两条子管道）
      │
      ▼
⑤ ICE 开始收集 candidate → 应用取走 → 发给对端
      │
      ▼
⑥ ICE 连通 → DTLS 握手 → 密钥就绪
      │
      ▼
⑦ 媒体开始流动（此时 sink 进来的数据才真正加密发出去）
```

★★ **重点**：③ 之前所有数据都是**丢弃**的。
这就是为什么我们的 `feed_thread` 一开始推的几帧是"白推"。

## 1.3 该看哪段代码
| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `gstwebrtcbin.h:88-140` | ★ `struct _GstWebRTCBin`：四个状态 + 四份 SDP |
| **2** | `gstwebrtcbin.h:63-103` | ★ `struct _GstWebRTCBinPad`：pad 与 transceiver 的绑定 |
| **3** | `gstwebrtcbin.h:103-167` | ★★ `struct _GstWebRTCBinPrivate`：**最核心的数据结构** |
| **4** | `webrtctransceiver.h:37-65` | `struct _WebRTCTransceiver` |
| **5** | `transportstream.h` 全文 | `struct _TransportStream` |
| **6** | `gstwebrtcbin.c:9213-9261` | `gst_webrtc_bin_init`：创建时做了什么 |
| **7** | `gstwebrtcbin.c:8646-9186` | `class_init`：**所有属性和信号的清单**（1300 行，可当字典查）|
| **9** | `gstwebrtcbin.c:130-135` | pad template：`sink_%u` / `src_%u` |

★ 状态机相关（`change_state`）见 [模块 22](#模块-22-元素状态机与插件检查)。

★ **建议**：第 7 条不要通读，只用来**查**（"这个信号叫什么名字"）。

---

# 模块 2 任务队列与内部线程

## 2.1 作用

**解决三个问题**：

| 问题 | 后果（如果没有这套机制）|
|---|---|
| GObject/GStreamer 不是线程安全的 | 多线程同时改 transceiver 会崩 |
| 应用在任意线程调用 API | 无法保证串行 |
| 有些操作必须等异步结果（ICE 收集、DTLS 握手）| 无法同步返回 |

⇒ 所以内部做了**「单线程任务队列」**：

> 所有会改内部状态的操作，都被**投递到同一个线程**上串行执行。

## 2.2 工作流程

```
应用线程（任意）
    │
    │ ① 调用 gst_webrtc_bin_enqueue_task(op, data, promise)
    ▼
┌────────────────────────────────────────┐
│  任务队列（GMainContext）               │
│  ┌────┬────┬────┬────┐                 │
│  │ op │ op │ op │ op │  ← 串行排队       │
│  └────┴────┴────┴────┘                 │
└───────────────┬────────────────────────┘
                │ ② 内部线程（pc 线程）取出
                ▼
        ┌───────────────┐
        │ 执行 op()     │  ← 所有状态修改发生在这里，天然串行
        └───────┬───────┘
                │ ③ 完成
                ▼
        ┌───────────────┐
        │ resolve promise│  ← promise 的 change_func 被【同步】调用
        └───────┬───────┘
                │
                ▼
        应用的回调被触发（在 pc 线程上！）
```

★★ **三条必须记住的推论**：

**① 应用的回调跑在 pc 线程上，不是调用 API 的线程**

这就是为什么我们的 `on_peer_stats_reply`（get-stats 回调）
**不能碰会话指针** —— 它在另一个线程上。

**② `promise` 提供了一个「同步等待」的桥**

应用线程投递任务后，可以阻塞等 promise 完成。
但如果 promise 用的是**默认 GMainContext**，而 pc 线程用的是**自建 context**，
那么 promise 的回调会在**应用自己的主循环**里执行（不是 pc 线程）。

★ 本项目的情况：promise 用默认 context ⇒ 回调在我们起的 GMainLoop 线程里。
**但 `op()` 本身在 pc 线程里执行。**

**③ 停止线程是一个「全同步点」**

```
set_state(NULL)
    │
    ├─ GST_STATE_CHANGE_READY_TO_NULL
    │       │
    │       ▼
    │   _stop_thread()
    │       ├─ g_main_loop_quit()
    │       └─ while (loop) 条件变量等待   ← ★ 阻塞到线程真的退出
    │
    └─ 返回（此时保证：不会再有任务在执行，也不会再有回调）
```

★★ **这是问题 #25 修复方案的**全部依据**：
`set_state(NULL)` 返回后，写桥上的槽位绝对安全。

## 2.3 该看哪段代码

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `gstwebrtcbin.c:1103-1130` | ★★ `_gst_pc_thread`：自建 main context + loop |
| **2** | `gstwebrtcbin.c:1132-1148` | `_start_thread`：如何等 context 就绪 |
| **3** | `gstwebrtcbin.c:1149-1164` | ★★★ `_stop_thread`：**全同步点**，逐行看 |
| **4** | `gstwebrtcbin.c:1165-1218` | `_execute_op` / `_free_op`：任务的执行与释放 |
| **5** | `gstwebrtcbin.c:1219-1258` | ★★ `gst_webrtc_bin_enqueue_task`：**所有 API 的入口** |
| **6** | `gstwebrtcbin.c:8065-8075` | `READY_TO_NULL` → `_stop_thread` 的调用点 |

★ **配套阅读**（不在本目录，但必须看）：
`/home/oysh/sdk-src-gst/gstreamer-1.24.13/gst/gstpromise.c`
只看 `gst_promise_reply()` —— 确认它是**同步**调用 change_func。

★ **线程的启动与停止时机**见 [模块 22](#模块-22-元素状态机与插件检查) ——
`_start_thread` 在 `NULL_TO_READY` 里调，`_stop_thread` 在 `READY_TO_NULL` 里调。

---

# 模块 3 Pad 系统

## 3.1 作用

Pad 是 GStreamer 的数据出入口。webrtcbin 对外只有两种：

| Pad | 方向 | 什么时候出现 | 用途 |
|---|---|---|---|
| **`sink_%u`** | 入 | 应用主动请求（`request_new_pad`）| 我要**发**一路媒体 |
| **`src_%u`** | 出 | **运行时自动**（对端有媒体来时）| 对端发来的媒体从我这儿出 |

★ `%u` 是**序号**，不是 m-line 下标 —— 这是两个不同的计数器：

```
sink_%u → priv->max_sink_pad_serial（单调递增，请求一次 +1）
src_%u  → priv->src_pad_counter（单调递增，有对端流就 +1）
```

⚠️ **初学者最容易踩的坑**：以为 `sink_0` 对应 m-line 0。
**不对。** `sink_0` 只是「第一个被请求的 sink pad」，
它对应哪条 m-line 要看它**绑定到哪个 transceiver**。

★★ 而 `webrtcbin` 的 **`sink_N` pad 名字（N 来自 m-line 下标）** 是
另一回事 —— 那是**应用侧**用的命名约定，见我们 `handle_offer` 里的
`snprintf(asz_pad, "sink_%u", u32_mline)`。

> ⚠️ 这两者在 `webrtcbin` 内部是**通过 transceiver 关联**的，
> 不是用同一个数字。理解这点需要看 `_find_pad_for_mline()`。

## 3.2 工作流程

**Pad 的三种状态**：

```
① pending（待定）
      │  应用请求了 pad，但还不知道它是哪条 m-line
      │  存在 priv->pending_pads 或 priv->pending_sink_transceivers 里
      ▼
② associated（已关联）
      │  协商后确定：这个 pad ↔ 哪个 transceiver ↔ 哪个 m-line
      │  存在 pad->trans 字段里
      ▼
③ active（活跃）
      │  管道已 link、状态已同步
      ▼
   数据流动
```

**为什么需要"待定"状态**：

```
应用："我要发一路视频"（请求 sink pad）
   ↓
此刻：还不知道对端支持什么编码、用哪个 PT、哪条 m-line
   ↓
⇒ 只能先给一个「空壳 pad」，等协商结果出来再补上关联
   ↓
协商完成（set-remote-description）→ 关联到具体 transceiver
```

★ 这就是为什么 `request_new_pad` 里会往
`pending_sink_transceivers` 塞东西 —— **先占位，后补关联**。

**Pad 与 Transceiver 的双向绑定**：

```
pad->trans        ──► 这个 pad 服务于哪个 transceiver
trans->???        ──► 反查要靠 _find_pad_for_transceiver()
```

⚠️ **只有单向指针**（pad → trans），反查靠遍历。
这是个设计取舍：反查频率低，不值得维护双向。

## 3.3 该看哪段代码

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `gstwebrtcbin.c:460-503` | `gst_webrtc_bin_pad_new`：pad 怎么造出来的 |
| **2** | `gstwebrtcbin.c:455-460` | `pad_init` |
| **3** | `gstwebrtcbin.c:317-380` | `sink_event`：**上游事件怎么传到 transceiver** |
| **4** | `gstwebrtcbin.c:381-455` | `sink_query`：caps 查询（决定这条流是什么编码）|
| **5** | `gstwebrtcbin.c:8170-8356` | ★★ `request_new_pad`（186 行）：**sink pad 的诞生** |
| **6** | `gstwebrtcbin.c:8357-8385` | `release_pad` |
| **7** | `gstwebrtcbin.c:855-930` | ★ `_find_pad` / `_add_pad` / `_remove_pad` |
| **8** | `gstwebrtcbin.c:980-1017` | ★ `_find_pad_for_mline` / `_find_pad_for_transceiver` |
| **9** | `gstwebrtcbin.c:304-317` | `_get_pending_sink_transceiver` |
| **10** | `gstwebrtcbin.c:7359-7452` | `on_rtpbin_pad_added`：★ **src pad 的诞生** |

★ 第 10 条很重要：**src pad 是在 rtpbin 收到数据时才创建的**
（对端发了媒体过来），这就是"动态 pad"的含义。

---

# 模块 4 Transceiver

## 4.1 作用

**Transceiver = 一条 m-line 的「意图 + 状态」**。

它回答四个问题：

| 问题 | 字段/属性 |
|---|---|
| 这条 m-line 是音频还是视频？| `kind`（从 caps 推导）|
| 我要发吗？我要收吗？| `direction`（sendrecv / sendonly / recvonly / inactive）|
| 我的 mid 是什么？| `mid` / `pending_mid` |
| 我发的是哪个编码、哪个 PT？| `last_retrieved_caps` / `last_send_configured_caps` |

★★ **它是 W3C `RTCRtpTransceiver` 的 GStreamer 对应物**，
所以行为要符合 W3C 语义 —— 这是理解它的关键。

## 4.2 工作流程

**Transceiver 的三种产生方式**：

```
① 应用主动创建
     gst_webrtc_bin_add_transceiver(...)
     ⇒ 立刻有 transceiver，但没 mid / 没 stream
     
② 应用请求 sink pad 时隐式创建
     request_new_pad("sink_%u")
     ⇒ 建 transceiver（方向 sendrecv），进 pending_sink_transceivers
     
③ 解析对端 offer 时创建
     offer 里有 m-line 但本地没有对应 transceiver
     ⇒ 建一个 recvonly 的（只能收）
```

**方向协商（最关键的一环）**：

```
本地 direction  对端 direction     结果
──────────────────────────────────────────
sendrecv    +   sendrecv      →   sendrecv
sendrecv    +   recvonly      →   sendonly
sendrecv    +   sendonly      →   recvonly
sendonly    +   recvonly      →   sendonly
sendonly    +   sendonly      →   inactive   ← ★ 双方都想发，没人收
recvonly    +   sendonly      →   recvonly
```

★★ **这是 RFC 3264 的「方向交集」规则**，
实现在 `webrtcsdp.c:_get_final_direction()`（模块 5）。

**为什么会有 `mline_locked`**：

```
对端 offer 已经确定了某条 m-line 的 mid/direction
   ↓
本地如果再改这条 transceiver 的 mid，就会与 SDP 冲突
   ↓
⇒ 用 mline_locked 冻结它
```

★ 这是 W3C「已协商过的 transceiver 的 mid 不可改」那条规则的实现。

## 4.3 该看哪段代码

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `webrtctransceiver.c` 全文（226 行）| ★ 就 226 行，**建议通读** |
| **2** | `webrtctransceiver.c:37-65`（在 `.h` 里）| ★ 结构体：**三个属性 + 三个 FEC 元素** |
| **3** | `webrtctransceiver.c:38` | `DEFAULT_FEC_TYPE = NONE`（★ 默认关 FEC）|
| **4** | `webrtctransceiver.c:39` | `DEFAULT_DO_NACK = FALSE`（★ 默认关 NACK）|
| **5** | `webrtctransceiver.c:100-180` | `set_property`：重点看 `direction` 和 `fec-type` 的处理 |
| **6** | `gstwebrtcbin.c:2441-2489` | ★ `_create_webrtc_transceiver`：怎么造一个 |
| **7** | `gstwebrtcbin.c:2441-2445` | `on_transceiver_notify_direction`：方向变化触发重新协商 |
| **8** | `gstwebrtcbin.c:5699-5946` | ★★ `_update_transceiver_from_sdp_media`（248 行）：**offer 里的 m-line 怎么变成一个 transceiver** |
| **9** | `gstwebrtcbin.c:6085-6102` | ★ `_find_compatible_unassociated_transceiver`：**为对端新 m-line 找本地已存在的 transceiver** |
| **10** | `gstwebrtcbin.c:4342-4369` | `_update_transceiver_kind_from_caps` / `_get_rtx_target_pt_and_ssrc_from_caps`：从 caps 反推 kind 与 RTX 目标 |
| **11** | `gstwebrtcbin.c:5070-5114` | `try_match_transceiver_with_fec_decoder`：★ **为收侧配对 FEC 解码器** |
| **12** | `gstwebrtcbin.c:6289-6300` | `transceivers_media_num_cmp`：按 m-line 序号排序（保证 BUNDLE mid 顺序）|

★ 第 8 条是**整个协商流程的核心**，值得单独读两遍。
★ 第 9、11 条解释了「为什么对端加一路流，本地不用重新建 transceiver」——
因为有**复用与配对**逻辑，不是无脑新建。

---

# 模块 5 SDP 校验

## 5.1 作用

**webrtcsdp.c 只做两件事**：

| 事 | 为什么必须做 |
|---|---|
| **校验 SDP 合法性** | 收到非法 SDP 时**早失败**，而不是搭出一半管道再崩 |
| **算出协商结果** | 方向交集、DTLS setup 交集 —— 这些是 RFC 规定的计算 |

★★ **注意它不生成 SDP**。
生成 SDP 的逻辑在 `gstwebrtcbin.c`（模块 6）。
`sdp_media_from_transceiver()` 也在 `gstwebrtcbin.c` 里，不在这个文件。

> 这是个容易误解的点：`webrtcsdp.c` 是「**判定器**」，不是「**生成器**」。

## 5.2 工作流程

**校验流程（`validate_sdp`）**：

```
拿到一份 SDP
    │
    ├─ ① 检查 signaling state
    │      "我现在能接受这个方向的 SDP 吗？"
    │      （有 pending offer 时不能再接一个 offer）
    │
    ├─ ② 检查是否含 crypto 属性（SDP 里的 a=crypto）
    │      ★ WebRTC 不允许 —— 加密由 DTLS 做，不能预先配静态密钥
    │
    ├─ ③ 逐 m-line 检查必需属性
    │      ├─ a=mid       （bundle 必需）
    │      ├─ a=ice-ufrag / a=ice-pwd
    │      ├─ a=setup     （DTLS 角色）
    │      └─ a=fingerprint
    │
    ├─ ④ 检查 trickle ICE
    │      "SDP 里有没有 a=ice-options:trickle？"
    │      ★ 有的话对端会后续追加 candidate，我们的处理方式不同
    │
    └─ ⑤ 检查 bundle
           解析 a=group:BUNDLE，确定哪些 m-line 复用一条传输
```

**方向交集（`_get_final_direction`）**：

```
输入：本地 transceiver 的 direction、对端 m-line 的 direction
输出：最终这条 m-line 的 direction

过程：
    local = 本地想做什么（sendrecv / sendonly / recvonly / inactive）
    remote = 对端要求我们做什么

    交集规则（RFC 3264 §6.1）：
      能发 = local 能发 AND remote 允许我发
      能收 = local 能收 AND remote 会发
```

**DTLS setup 交集（`_get_final_setup`）**：

```
setup 有四种：actpass / active / passive / holdconn

规则：
    提供方必须是 actpass（"我都可以"）
    应答方选 active 或 passive

交集：
    local=actpass  + remote=active   → 我们被动（passive）
    local=actpass  + remote=passive  → 我们主动（active）
    local=active   + remote=actpass  → 我们主动（active）
    ...
```

★★ **这一步决定了「谁是 DTLS 客户端」**，
进而决定 SRTP 密钥的方向（client_write vs server_write）。

## 5.3 该看哪段代码

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `webrtcsdp.c:278-362` | ★★ `validate_sdp`：**总入口**，先把结构看懂 |
| **2** | `webrtcsdp.c:47-100` | `_check_valid_state_for_sdp_change`：状态机约束 |
| **3** | `webrtcsdp.c:101-140` | `_check_sdp_crypto`：为什么拒绝 a=crypto |
| **4** | `webrtcsdp.c:196-277` | 各 m-line 属性检查（mid / setup / dtls-id）|
| **5** | `webrtcsdp.c:363-403` | ★ `_get_direction_from_media`：解析 SDP 的方向 |
| **6** | `webrtcsdp.c:460-518` | ★★ `_get_final_direction`：**方向交集** |
| **7** | `webrtcsdp.c:604-663` | ★★ `_get_final_setup`：**DTLS 角色协商** |
| **8** | `webrtcsdp.c:897-960` | ★ `_parse_bundle` / `_get_bundle_index` |
| **9** | `webrtcsdp.c:735-830` | SCTP / DataChannel 相关解析 |
| **10** | `webrtcsdp.c:717-734` | `_generate_ice_credentials`：ufrag/pwd 怎么生成 |

★ 第 6、7 条是**最有价值的两段** —— 它们是纯算法，可以脱离 GStreamer 单测。

---

# 模块 6 生成 offer / answer

## 6.1 作用

把**当前的内部状态**（有哪些 transceiver、每个用什么编码、什么 SSRC）
翻译成**一段 SDP 文本**。

★ 这是控制面里最复杂的一块，`_create_answer_task` 一个函数就有 **482 行**。

## 6.2 工作流程

**生成 offer 的流程**：

```
① 遍历所有 transceiver
       │  对每个 transceiver：
       │
       ├─ a) 查它的 caps（能支持什么编码）
       │      → 从 pad 的 caps 或 transceiver 的 last_retrieved_caps
       │
       ├─ b) 从 caps 里提取编码列表
       │      → H264 / VP8 / OPUS ...
       │
       ├─ c) 分配 payload type
       │      → 每个编码一个 PT（动态分配，避开已用的）
       │      → FEC / RTX 也要各占一个 PT
       │
       ├─ d) 分配 SSRC
       │      → 每个发送方向一个 SSRC（随机起点）
       │
       ├─ e) 生成 m-line
       │      m=<kind> <port> <proto> <pt列表>
       │      a=mid:<mid>
       │      a=rtpmap:<pt> <编码>/<时钟率>
       │      a=fmtp:<pt> ...
       │      a=rtcp-fb:<pt> nack pli
       │      a=ssrc:<ssrc> cname:...
       │
       └─ f) 加传输属性（第一条 m-line 上）
              a=ice-ufrag / a=ice-pwd
              a=fingerprint:sha-256 ...
              a=setup:actpass
              a=group:BUNDLE ...
```

**生成 answer 的流程（更复杂）**：

```
① 先解析对端 offer（已经在 set-remote-description 里做完）
       │
       ▼
② 建立"offer 的 m-line ↔ 本地 transceiver"的映射
       │  对每个 m-line：
       │
       ├─ 有对应 transceiver？
       │     ├─ 有 → 检查方向/编码是否兼容
       │     └─ 没有 → 建一个 recvonly 的（只能收）
       │
       ▼
③ 逐条 m-line 决策
       │
       ├─ 这个编码我能支持吗？
       │     ├─ 支持 → 用对端给的 PT（★ 必须用对端的，不能自己选）
       │     └─ 不支持 → 这个 PT 从 answer 里去掉
       │
       ├─ 方向求交集（模块 5 的 _get_final_direction）
       │
       └─ DTLS setup 求交集（_get_final_setup）
       │
       ▼
④ 生成 answer 的 m-line
       │  ★ 关键：PT 用**对端**的，PT 的顺序也按对端给的顺序（reject 的要移走）
       │  ★ 关键：方向是**交集结果**，不是本地的原始方向
       │
       ▼
⑤ 加传输属性
       a=ice-ufrag（本地新生成的）
       a=fingerprint（本地证书的）
       a=setup（交集结果）
       a=group:BUNDLE（与 offer 一致）
```

★★ **三个最容易出错的点**：

**① PT 必须用对端 offer 里的，不能自己分配**

```
offer:  m=video ... 96 97 98
        a=rtpmap:96 H264/90000
        a=rtpmap:97 VP8/90000
        a=rtpmap:98 H265/90000

answer: 我能支持 H264 和 H265，不支持 VP8
        ⇒ m=video ... 96 98      ← ★ 用对端的编号
        ⇒ 不是 m=video ... 100 101（自己重新编）
```

**② answer 的 m-line 数量必须与 offer 相同**

```
offer 有 3 条 m-line
⇒ answer 必须有 3 条
   不支持的写成 m=video 0 ...（端口 0 = 拒绝）
   ★ 不能直接删掉
```

**③ mid 的顺序必须与 m-line 顺序一致**

```
a=group:BUNDLE <mid_of_mline0> <mid_of_mline1> ...
```

## 6.3 该看哪段代码

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `gstwebrtcbin.c:3404-3717` | ★★ `sdp_media_from_transceiver`（313 行）：**核心生成函数** |
| **2** | `gstwebrtcbin.c:3718-3770` | `gather_pad_pt` / `gather_media_mapping` |
| **3** | `gstwebrtcbin.c:3867-4241` | ★★★ `_create_offer_task`（374 行）：offer 生成全流程 |
| **4** | `gstwebrtcbin.c:4370-4851` | ★★★ `_create_answer_task`（482 行）：**answer 生成，最复杂** |
| **5** | `gstwebrtcbin.c:4852-4893` | `_create_sdp_task`：两者的公共外壳 |
| **6** | `gstwebrtcbin.c:4902-4949` | ★ `gst_webrtc_bin_create_offer/answer`：**公开 API 入口** |
| **7** | `gstwebrtcbin.c:2868-2941` | ★ `find_or_create_payload_map_for_media_pt` / `_pick_available_pt`：**PT 分配** |
| **8** | `gstwebrtcbin.c:2942-2989` | `_pick_fec_payload_types` |
| **9** | `gstwebrtcbin.c:3017-3057` | `_pick_rtx_payload_types` |
| **10** | `gstwebrtcbin.c:3121-3178` | `_media_add_ssrcs`：SSRC 怎么写进 SDP |
| **11** | `gstwebrtcbin.c:3179-3198` | `_add_fingerprint_to_media` |
| **12** | `gstwebrtcbin.c:4242-4341` | `_media_add_fec` / `_media_add_rtx` |

★ **建议顺序调整**：先看第 7 条（PT 分配，最简单），
再看第 1 条（单条 m-line 生成），最后看第 3/4 条（整体流程）。

---

# 模块 7 设置本地 / 远端描述

## 7.1 作用

`set-remote-description` 和 `set-local-description` 是这个模块**真正的"大脑"** ——
它们负责把 SDP 的**每一条内容**落实到内部结构上：

| 要落实什么 | 落到哪 |
|---|---|
| 有哪些 m-line | 建/更新 transceiver |
| 每条 m-line 用什么 PT | 更新 `TransportStream->ptmap[]` |
| 每条 m-line 用哪个 SSRC | 更新 `TransportStream->ssrcmap[]` |
| 用什么 ICE 凭据 | 配给 ICE 代理 |
| 用哪个 DTLS 角色 | 配给 DTLS 传输 |
| 有哪些 candidate | 加进 ICE |
| bundle 关系 | 决定是否用 rtpfunnel |
| DataChannel 参数 | 配给 SCTP |

★★ **如果只能读一个函数，就读 `_set_description_task`**（396 行）。

## 7.2 工作流程

**为什么有两个阶段（pending / current）**：

```
① set-remote-description(offer) 被调用
       │
       ▼
② 只做**校验 + 暂存**
       │  priv->pending_remote_description = offer
       │  ★ 此时内部结构【一点没动】
       ▼
③ create-answer 被调用
       │
       ├─ 基于 pending_remote_description 算 answer
       │
       ▼
④ set-local-description(answer) 被调用
       │
       ▼
⑤ ★★★ 此刻才真正「提交」
       │
       ├─ pending → current
       ├─ 按 offer + answer 一起更新内部结构
       ├─ 建 TransportStream
       ├─ 建管道
       └─ 配 ICE/DTLS
```

★★ **这是 W3C 的「原子性提交」语义**：
在本地 answer 创建出来之前，offer **不能生效**，
否则内部会处于「按 offer 配好了但还没 answer」的半成品状态。

**`_set_description_task` 内部的执行顺序**（这个顺序很重要）：

```
① 校验 SDP（调 webrtcsdp.c 的 validate_sdp）
       │
② 建立/更新 transceiver  ← _update_transceivers_from_sdp
       │
③ 更新 PT 映射表         ← _update_transport_ptmap_from_media
       │
④ 更新 DataChannel       ← _update_data_channel_from_sdp_media
       │
⑤ 配 ICE 凭据 + candidate
       │
⑥ 配 DTLS（setup 角色 + fingerprint）
       │
⑦ 建 TransportStream 管道 ← _connect_input_stream / _connect_output_stream
       │
⑧ 处理 BUNDLE（决定是否接 rtpfunnel）
       │
⑨ 更新 signaling_state
       │
⑩ 检查是否需要再协商
```

★ **②③ 必须在 ⑦ 之前** —— 因为建管道需要知道 PT 和 SSRC。
★ **⑨ 放最后** —— 状态是「结果」，不能提前改。

**两端对称性**：

```
本地 set-local-description(answer)
   ↓
内部状态按 answer 配置
   ↓
对端 set-remote-description(answer)   ← 在对端机器上
   ↓
对端内部状态按 answer 配置
   ↓
★ 两边配置完必须"镜像对称"，否则连不上
```

## 7.3 该看哪段代码

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `gstwebrtcbin.c:6824-6899` | ★ `set_remote_description` / `set_local_description`：**薄壳，先看这个** |
| **2** | `gstwebrtcbin.c:6420-6815` | ★★★ `_set_description_task`（396 行）：**核心，分三次读** |
| **3** | `gstwebrtcbin.c:6144-6288` | ★★ `_update_transceivers_from_sdp`（145 行）|
| **4** | `gstwebrtcbin.c:5629-5698` | ★★ `_update_transport_ptmap_from_media`：PT 映射 |
| **5** | `gstwebrtcbin.c:6301-6365` | `check_locked_mlines` |
| **6** | `gstwebrtcbin.c:6366-6419` | `get_previous_description` / `get_last_generated_description` |
| **7** | `gstwebrtcbin.c:5947-5988` | `_generate_data_channel_id` |
| **8** | `gstwebrtcbin.c:5989-6084` | `_update_data_channel_from_sdp_media` |
| **9** | `gstwebrtcbin.c:6103-6143` | `_connect_rtpfunnel`：★ BUNDLE 的实现 |

**关于第 2 条的读法**（396 行一次读不完）：

| 轮次 | 看什么 |
|---|---|
| 第 1 轮 | 只看注释和函数调用，画出执行顺序 |
| 第 2 轮 | 只看 transceiver 更新部分 |
| 第 3 轮 | 只看 ICE/DTLS 配置部分 |

---

# 模块 8 TransportStream

## 8.1 作用

**TransportStream = 一条 m-line 的「传输资源包」**。

它把一条 m-line 需要的所有东西**捆在一起**：

```
TransportStream
├─ 身份      session_id、（它对端在 SDP 里是第几条 m-line）
├─ 映射表    ptmap[]     PT → 编码名 + caps
│           ssrcmap[]   SSRC → 方向 + PT
├─ 发送管道  send_bin     （加密 + 发送）
├─ 接收管道  receive_bin  （接收 + 解密）
├─ ICE      stream        （GstWebRTCICEStream）
├─ DTLS     transport     （GstWebRTCDTLSTransport）
└─ 附属元素  rtxsend / rtxreceive / reddec / fecdecs
```

## 8.2 工作流程

**生命周期**：

```
① 协商确定有这条 m-line（set-description 时）
       │
       ▼
② 建 TransportStream（只有身份，没有管道）
       │
       ▼
③ 决定 session_id
       │  ├─ BUNDLE 模式：所有 m-line 用同一个 session_id
       │  └─ 非 BUNDLE：每条 m-line 一个 session_id
       │
       ▼
④ 建 send_bin / receive_bin（管道）
       │
       ▼
⑤ 加 PT 映射（从 SDP 的 a=rtpmap 来）
       │
       ▼
⑥ 加 SSRC 映射（从 SDP 的 a=ssrc 来）
       │
       ▼
⑦ 挂附属元素
       │  ├─ 有 a=rtcp-fb nack → 挂 rtxsend / rtxreceive
       │  ├─ 有 ulpfec/red PT → 挂 reddec / fecdecs
       │  └─ 都没有 → 什么都不挂
       │
       ▼
⑧ 运行时：对端发新 SSRC 时，动态加映射
```

★★ **`session_id` 是理解 BUNDLE 的关键**：

```
非 BUNDLE（每条 m-line 一条传输）：
    m=audio  → session 0 → 传输 0（独立端口）
    m=video  → session 1 → 传输 1（独立端口）

BUNDLE（共用一条传输）：
    m=audio  ┐
    m=video  ├─► session 0 → 传输 0（一个端口）
    m=data   ┘
```

★ 我们的项目用 `bundle-policy = max-bundle(3)` ⇒ **全部 BUNDLE** ⇒
只有一个 session_id ⇒ 只有一条 UDP 传输。

**ptmap 与 ssrcmap 的区别（容易混）**：

| 表 | 键 | 值 | 用途 |
|---|---|---|---|
| **ptmap** | payload type | 编码名 + caps | 「PT=96 是 H264」|
| **ssrcmap** | SSRC | 方向 + PT | 「SSRC=12345 是视频、走 PT 96」|

★ 两个都要有：
- ptmap 回答**「这个数字代表什么编码」**
- ssrcmap 回答**「这个流是谁的、用什么编码」**

## 8.3 该看哪段代码

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `transportstream.h` 全文（115 行）| ★ 结构体，**建议通读** |
| **2** | `transportstream.c:377-385` | `transport_stream_new` |
| **3** | `transportstream.c:48-117` | ★★ `get_caps_for_pt` / `get_pt` / `get_all_pt`：**PT 三兄弟** |
| **4** | `transportstream.c:285-364` | ★ `ssrcmap_item_new` / `find/filter/add_ssrc_map_item` |
| **5** | `transportstream.c:278-284` | `clear_ptmap_item` |
| **6** | `gstwebrtcbin.c:2849-2867` | `_get_or_create_transport_stream` |

★ 这个模块**只有 385 行，是整个源码里最容易读的一个** —— 建议第一个通读它。

---

# 模块 9 TransportSendBin

## 9.1 作用

**一条 m-line 的「发送出口」**：把已经打好包的 RTP/RTCP
**加密后从网卡发出去**。

它把三件事封装成一个 bin：

```
data_sink（SCTP 数据）┐
rtp_sink （媒体）      ├─► dtlssrtpenc ─► nicesink ─► 网络
rtcp_sink（反馈）      ┘
```

★★ **它自己不做加密**，加密是里面的 `dtlssrtpenc` 元素做的。
它只是**接线 + 状态管理**。

## 9.2 工作流程

**内部拓扑**：

```
    ┌────────────── transport_send_%u ──────────────┐
    │                                                │
    │  ┌───────────── dtlssrtpenc ──────────────┐    │
    │  │                                        │    │
data_sink ─► data_sink                    ┌─────┐    │
rtp_sink  ─► rtp_sink_0    src ──────────►│sink │    │
rtcp_sink ─► rtcp_sink_0                  │nicesink   │
    │  └────────────────────────────────┘  └─────┘    │
    │                                       （复用）   │
    └────────────────────────────────────────────────┘
```

★★ **三条 sink pad 的用途**：

| pad | 数据 | 谁用 |
|---|---|---|
| `rtp_sink` | 媒体 RTP | 正常音视频 |
| `rtcp_sink` | RTCP（SR/RR/NACK/PLI）| rtpbin 生成 |
| `data_sink` | SCTP 数据 | DataChannel |

★ **三路都走同一个 `dtlssrtpenc`** —— 因为 DTLS 是**按传输**的，
不是按流的。这就是 BUNDLE 的物理含义。

**状态机要点**：

```
创建 → 不接收数据（等 DTLS 握手）
         │
         ▼  DTLS 就绪（密钥可用）
      开始加密并发送
         │
         ▼  DTLS 断开
      停发（或丢弃）
```

⚠️ **关键约束**：DTLS 没握手完成前，`nicesink` 不能发数据 ——
否则会发出明文 RTP，对端当成垃圾包丢掉（而且泄露了媒体内容）。

**★★ 加密启动的「三重条件」（这是本章最该看的部分）**

```
maybe_start_enc() 被调用时，必须三个条件同时成立：

  ① has_clientness = TRUE
        「DTLS 角色已知」—— 不知道自己该当 client 还是 server，
         就无法决定 SRTP 密钥的方向（client_write / server_write）
         
  ② ICE state == CONNECTED 或 COMPLETED
        「网络路径通了」—— 没通的话 DTLS 包发出去也没人收
         
  ③ DTLS 密钥已设置（dtlssrtpenc 的 "key-set" 属性为 TRUE）
        「密钥就绪」—— 这才是真正可以加密的时刻

三个都满足 → set_locked_state(FALSE) + sync_state_with_parent()
            ⇒ 加密链【从锁定状态释放】，开始工作
```

★★ **「锁定状态」这个机制很关键**：

```
创建时的状态：
    dtlssrtpenc 被 set_locked_state(TRUE)
    ⇒ 它的状态【不跟随父元素变化】⇒ 永远停在 READY
    ⇒ 它不处理任何数据（不加密、不发）

条件满足后：
    set_locked_state(FALSE) → sync_state_with_parent()
    ⇒ 状态抬到 PAUSED/PLAYING ⇒ 开始加密并发出
```

★ 这就是为什么「管道都建好了、set_state 也 PLAYING 了，还是一包没发出去」——
因为加密链还锁着，等 DTLS 密钥。

★ 三个条件中任一个的 notify 变化都会重新调 `maybe_start_enc`，
所以不用关心「先到哪个后到哪个」。

## 9.3 该看哪段代码

⚠️ **注意函数命名**：本文件（以及 `transportreceivebin.c`）的函数**没有 `gst_` 前缀**，
只有 `transport_send_bin_*`。不像 `gstwebrtcbin.c` 里是 `gst_webrtc_bin_*`。
搜错前缀会搜不到。

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `transportsendbin.c:27-42` | ★ 文件头的**拓扑图**（ASCII 画的）|
| **2** | `transportsendbin.c:51-70` | pad template 定义（3 个 sink）|
| **3** | `transportsendbin.c:320-378` | ★★ `transport_send_bin_constructed`：**元素创建与接线** |
| **4** | `transportsendbin.c:262-281` | ★★★ `maybe_start_enc`：**三重条件，加密启动的唯一开关** |
| **5** | `transportsendbin.c:283-310` | `_on_notify_dtls_client_status`：条件① 的变化输入 |
| **6** | `transportsendbin.c:311-318` | `_on_notify_ice_connection_state`：条件② 的变化输入 |
| **7** | `transportsendbin.c:236-261` | ★★ `_on_dtls_enc_key_set`：条件③ 的变化输入（**密钥就绪的真正时刻**）|
| **8** | `transportsendbin.c:159-198` | ★★ `transport_send_bin_change_state`：**状态机 + pad block 的建立** |
| **9** | `transportsendbin.c:119-158` | ★★ `pad_block` / `block_peer_pad`：**为什么 block 的是 peer pad** |
| **10** | `transportsendbin.c:379-392` | `cleanup_blocks`：解除 block |
| **11** | `transportsendbin.c:420-497` | `element_query` / `element_event`：★ **延迟（latency）的特殊处理** |
| **12** | `transportsendbin.c:393-419` | `dispose` / `finalize`：断开信号 + 清理 block |

★★ **第 9 条是个容易看漏但很关键的设计**：

```
为什么 block 的是【peer pad】而不是自己的 pad？

因为 dtlssrtpenc 的状态是【手动管理】的（set_locked_state）
    ↓
如果 block 自己的 pad，卸载时状态变化会打架
    ↓
⇒ block 上游的 pad（peer），让数据在【进入】dtlssrtpenc 之前就停住
```

★★ **第 11 条也值得看** —— 它揭示了一个非直觉的设计：

```
transport_send_bin 会【忽略】父管道下发的 LATENCY 事件
    ↓
改用自己的 latency（从 latency query 里 piggyback 得到）
    ↓
原因：发送侧不应该被管道其他部分的延迟配置影响
```

★ 这与「延迟 1 秒」那类问题有直接关系 ——
发送链的 latency 是**独立决定**的，不是继承管道的。

★ 这个文件 537 行，但**一半是 GObject 样板代码**。
真正有价值的只有 constructed / change_state / block 三处。

---

# 模块 10 TransportReceiveBin

## 10.1 作用

**一条 m-line 的「接收入口」**：从网卡收数据，**解密后**分成三路给 rtpbin。

与 SendBin 完全对称：

```
网络 ─► nicesrc ─► capsfilter ─► queue ─► dtlssrtpdec ─┬─► rtp_src
                                                       ├─► rtcp_src
                                                       └─► data_src
```

★★ **注意 `capsfilter` 和 `queue` 的位置** —— 它们不是随手加的：

| 元素 | 为什么必须在这 |
|---|---|
| **capsfilter** | 显式声明只接受 `application/x-dtls`，避免 nicesrc 把非 DTLS 数据送进来 |
| **queue** | ★ 让 nicesrc（网络线程）与 dtlssrtpdec（解密线程）**解耦** —— 防止解密慢导致收包阻塞 |

## 10.2 工作流程

**内部拓扑**：

```
┌─────────────────── transport_receive_%u ──────────────────┐
│                                                           │
│  ┌─nicesrc─┐ ┌─capsfilter─┐ ┌─queue─┐ ┌─dtlssrtpdec─┐    │
│  │    src o┐│ │  sink  src │ │sink src│ │ sink   rtp_src o──► rtp_src
│  └─────────┘│ └────────────┘ └────────┘ │      rtcp_src o──► rtcp_src
│             └─────────────────────────► │      data_src o──► data_src
│                                          └──────────────┘    │
└───────────────────────────────────────────────────────────┘
```

**解密后的分路**：

```
dtlssrtpdec 根据解密后包的内容分流：
    ├─ RTP  → rtp_src   （送 rtpbin 的 recv_rtp_sink）
    ├─ RTCP → rtcp_src  （送 rtpbin 的 recv_rtcp_sink）
    └─ SCTP → data_src  （送 SCTP 元素）
```

★★ **在 `dtlssrtpdec` 之前，这三类数据是混在一起的** ——
它们都包在 DTLS 记录里。所以**必须先解密，才知道是什么**。

> 这正是问题 #25 里"我们在应用层看不到 RTCP"的原因：
> 收到的包是密文，只有 `dtlssrtpdec` 知道怎么分。

**★★ 接收侧的「状态机」（本章的第二个重点）**

接收侧不像发送侧那样只需启动一次，它会被**反复开关**：

```
STOPPED —— ICE 未通 / DTLS 未就绪
    │
    │  ICE CONNECTED + DTLS 就绪
    ▼
RECEIVING —— 正常收数据
    │
    │  出现以下情况时回退：
    │    · ICE 断开 / DTLS 重置
    │    · 队列溢出（下面讲）
    ▼
STOPPED —— 丢弃进入的数据
```

**为什么需要「队列溢出保护」**：

```
解密线程比网络线程慢
    ↓
queue 里堆积 buffer
    ↓
内存持续上涨 → 可能 OOM
    ↓
⇒ 需要一个「溢出上限」：
     超过就丢弃旧数据（丢包而不是丢内存）
     同时对上层报「过载」信号
```

★ 这与问题 #25 的 `appsrc` 溢出不丢帧、反而阻塞不同 ——
**接收侧选择丢包**（保持实时性），**发送侧选择背压**（不丢内容）。
两者取舍相反的，但都合理。

## 10.3 该看哪段代码

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `transportreceivebin.c:27-42` | ★ 文件头拓扑图 |
| **2** | `transportreceivebin.c:310-384` | ★★ `transport_receive_bin_constructed`：元素创建与接线 |
| **3** | `transportreceivebin.c:112-176` | ★★★ `transport_receive_bin_set_receive_state`：**接收状态机核心**（65 行）|
| **4** | `transportreceivebin.c:292-297` | ★★ `rtp_queue_overrun`：**队列溢出保护**（丢包而不是丢内存）|
| **5** | `transportreceivebin.c:80-92` | `_receive_state_to_string`：状态枚举（热身）|
| **6** | `transportreceivebin.c:177-183` | `_on_notify_ice_connection_state`：触发状态切换的输入 |
| **7** | `transportreceivebin.c:298-309` | `drop_serialized_queries`：未就绪时丢弃上游查询 |
| **8** | `transportreceivebin.c:231-291` | `transport_receive_bin_change_state`：GStreamer 状态机适配 |
| **9** | `transportreceivebin.c:93-111` | `pad_block`：与发送侧同名的 pad 阻断（但语义不同）|

★ 与 SendBin 一起看效果最好 —— 它们是一对镜像。

⚠️ **命名差异提醒**：
- `transportsendbin.c` → 函数 `transport_send_bin_*`（无 `gst_` 前缀）
- `transportreceivebin.c` → 函数 `transport_receive_bin_*`（无 `gst_` 前缀）
- `gstwebrtcbin.c` → 函数 `gst_webrtc_bin_*`（**有** `gst_` 前缀）

★ 搜不到时先确认前缀。

---

# 模块 11 rtpbin 集成

## 11.1 作用

`rtpbin` 是 GStreamer 的**RTP 会话管理器**，它负责：

| 功能 | 具体元素 |
|---|---|
| 每个 SSRC 一个抖动缓冲 | `rtpjitterbuffer` |
| SR / RR 生成 | `rtpsession` |
| NACK 生成（收侧）| `rtpjitterbuffer` 的 `do-retransmission` |
| NACK 响应 / RTX（发侧）| `rtprtxsend` / `rtprtxreceive` |
| FEC 解码 | `rtpulpfecdec` / `rtpreddec` |
| 重传包缓存 | `rtpstorage` |
| 统计 | `rtpsession` 的 stats 属性 |

★★ **webrtcbin 自己不实现这些，全靠 rtpbin**。
webrtcbin 只做两件事：**创建它** + **响应它的回调**。

## 11.2 工作流程

**webrtcbin 与 rtpbin 的交互模型：回调驱动**

```
rtpbin 需要东西时，会【发一个 action signal】问 webrtcbin：
    │
    ├─ "我收到一个不懂的 PT，给我 caps 映射"  → request-pt-map
    ├─ "我要建一个新 session，要不要辅助元素？" → request-aux-sender / -receiver
    ├─ "我要建一个 FEC 解码器"              → request-fec-decoder-full
    ├─ "有个新 SSRC 出现了"                 → new-ssrc
    ├─ "有条流超时了"                       → timeout
    └─ "我要建一个抖动缓冲了"               → new-jitterbuffer
    │
    ▼
webrtcbin 在回调里回答（或返回元素）
```

★★ **为什么用 action signal 而不是直接配置**：
因为 rtpbin **不知道 WebRTC 的语义**（什么叫 transceiver、什么叫 BUNDLE）。
它只知道自己需要一个"辅助元素"，具体给什么由 webrtcbin 决定。

**最关键的四个回调**：

**① `request-pt-map`**

```
rtpbin："收到 PT=96 的包，这代表什么编码？"
    ↓
webrtcbin 查 TransportStream 的 ptmap
    ↓
返回 caps：application/x-rtp, media=video, encoding-name=H264, ...
```

★ 这一步决定了**收侧的解码器能不能配对**。

**② `request-aux-sender`**

```
rtpbin："我要发 RTP 了，需要辅助元素吗？"
    ↓
webrtcbin："这个 transceiver 开了 do-nack，给你一个 rtprtxsend"
    ↓
把 rtprtxsend 插进发路径
```

**③ `request-aux-receiver`**

```
rtpbin："我要收 RTP 了，需要辅助元素吗？"
    ↓
webrtcbin："给你 rtprtxreceive（解 RTX）+ rtpreddec（解 RED）"
```

**④ `new-jitterbuffer`**

```
rtpbin 刚建了一个抖动缓冲
    ↓
webrtcbin 立刻上去设参数：
    ├─ do-retransmission = transceiver 的 do-nack
    └─ 其他 WebRTC 特有配置
```

★★ **注意这里的时序**：`new-jitterbuffer` 是在**抖动缓冲已经建好之后**触发的，
所以 webrtcbin 能改它的属性 —— 这是唯一的配置机会。

**jitterbuffer 的默认参数**：

```c
gstwebrtcbin.c:67   #define DEFAULT_JB_LATENCY 200    /* ★ 200ms */
```

⚠️ **200ms 对双向对讲偏大**（第二章讲过）——
监控观看合理，对讲应该有 40~80ms。

## 11.3 该看哪段代码

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `gstwebrtcbin.c:7971-8023` | ★★ `_create_rtpbin`：**先看这个**，rtpbin 怎么建、属性怎么设 |
| **2** | `gstwebrtcbin.c:7453-7484` | ★ `on_rtpbin_request_pt_map`：PT 映射回答 |
| **3** | `gstwebrtcbin.c:7485-7587` | ★★ `on_rtpbin_request_aux_sender`：**rtxsend 的诞生** |
| **4** | `gstwebrtcbin.c:7588-7657` | ★★ `on_rtpbin_request_aux_receiver` |
| **5** | `gstwebrtcbin.c:7658-7701` | `on_rtpbin_request_fec_decoder_full` |
| **6** | `gstwebrtcbin.c:7891-7957` | ★★ `jitter_buffer_set_retransmission` / `on_rtpbin_new_jitterbuffer` |
| **7** | `gstwebrtcbin.c:7958-7970` | `on_rtpbin_new_storage`：重传缓存容量 |
| **8** | `gstwebrtcbin.c:7359-7452` | ★ `on_rtpbin_pad_added`：**src pad 诞生** |
| **9** | `gstwebrtcbin.c:7736-7900` | 各种 SSRC 事件回调（new-ssrc / timeout / bye）|
| **10** | `gstwebrtcbin.c:7813-7890` | `on_rtpbin_new_sender_ssrc`：★ **发侧 SSRC 管理** |

★ **配套必看**（在 gst-plugins-good）：
```
gst-plugins-good-1.24.13/gst/rtpmanager/
├── gstrtpbin.c            ← rtpbin 本体，看它的 action signal 清单
├── gstrtpsession.c        ← SR/RR 生成（:3834 SR / :3870 RR）
├── gstrtpjitterbuffer.c   ← NACK 生成（do-retransmission）
├── gstrtprtxsend.c        ← RTX 重传实现
├── rtpsession.c           ← session 核心
├── rtptwcc.c              ← TWCC 收发（1147 行）
└── rtpstats.c             ← 统计
```

---

# 模块 12 管道搭建

## 12.1 作用

**把「逻辑上的 transceiver/stream」变成「物理上的 GStreamer 管道」**。

这是整个模块里**最"图形化"的部分** —— 两个函数里写着完整的 ASCII 拓扑图。

★★ 两个方向，两种拓扑：

| 函数 | 方向 | 本质 |
|---|---|---|
| `_connect_input_stream` | 应用 → 网络（发送）| sink pad → rtpbin |
| `_connect_output_stream` | 网络 → 应用（接收）| rtpbin → src pad |

## 12.2 工作流程

**发送路径（`_connect_input_stream`）**：

```
非 BUNDLE 模式：

  sink_%u ─► clocksync ─► FEC编码器 ─► rtpbin.send_rtp_sink_%u
                                          │
                                          └─► transport_send_%u
                                                ├─ dtlssrtpenc
                                                └─ nicesink
```

```
BUNDLE 模式（★ 我们的场景）：

  sink_%u ─┐
           ├─► clocksync ─► FEC编码器 ─► funnel ─┐
  sink_%u ─┘                                       │
                                                   ▼
                                          rtpbin.send_rtp_sink_%u
                                                   │
                                                   ▼
                                          transport_send_%u
```

★★ **`funnel` 是 BUNDLE 的关键**：
它把多条 m-line 的 RTP **汇到一条 rtpbin session** 上。

**为什么要 `clocksync`**：

```
应用喂进来的 buffer 时间戳（比如采集时刻）
    ↓
   但不是 RTP 时基
    ↓
clocksync 把 PTS 调整成与管道时钟一致
    ↓
rtpbin 才能正确算出 RTCP SR 里的 NTP ↔ RTP 对应
```

⚠️ **这一步与"首帧 PTS 基准错了 1 秒"直接相关** ——
如果喂进来的 PTS 基准错，clocksync 之后 SR 里的对应关系也跟着错。

**接收路径（`_connect_output_stream`）**：

```
transport_receive_%u ─► rtpbin.recv_rtp_sink_%u
                            │
                            ├─► rtpjitterbuffer（每 SSRC 一个）
                            │
                            └─► recv_rtp_src_%u_%u_%u ─► src_%u（动态创建）
```

★★ **注意 `src_%u` 不是在 set-description 时创建的**，
而是**第一次收到该 SSRC 的数据时**在 `on_rtpbin_pad_added` 里创建的。

⇒ 这就是为什么"对端还没发数据时，你看不到 src pad"。

**三条连接链的建立时机**：

| 链 | 何时建 | 谁触发 |
|---|---|---|
| `sink_%u → rtpbin` | set-description（协商完）| `_connect_input_stream` |
| `rtpbin → src_%u` | **收到第一个包时** | `on_rtpbin_pad_added` |
| `transport_send → nicesink` | 建 TransportStream 时 | `transportsendbin` 内部 |

## 12.3 该看哪段代码

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `gstwebrtcbin.c:5250-5275` | ★★★ **`_connect_input_stream` 里的 ASCII 拓扑图**（两种模式都画了）|
| **2** | `gstwebrtcbin.c:5230-5344` | `_connect_input_stream` 全部（115 行）|
| **3** | `gstwebrtcbin.c:5350-5360` | ★★ **`_connect_output_stream` 里的拓扑图** |
| **4** | `gstwebrtcbin.c:5345-5392` | `_connect_output_stream` 全部（48 行，很简短）|
| **5** | `gstwebrtcbin.c:6103-6143` | `_connect_rtpfunnel`：★ **BUNDLE 时 funnel 怎么建** |
| **6** | `gstwebrtcbin.c:5000-5057` | `_build_fec_encoder`：FEC 编码器怎么插进链 |
| **7** | `gstwebrtcbin.c:5115-5229` | `_set_internal_rtpbin_element_props_from_stream`：★ **rtpbin 属性配置** |

★ **强烈建议**：先只看第 1、3 条的 ASCII 图，把它们抄到纸上，
再看代码 —— 否则会在 `gst_element_link_pads` 的调用里迷失。

---

# 模块 13 状态聚合

## 13.1 作用

WebRTC 有**四个独立的状态机**，但它们之间有依赖关系：

```
ICE 收集状态    ──┐
ICE 连接状态    ──┤
DTLS 连接状态   ──┼──► 聚合 ──► 对外 4 个属性
SCTP 连接状态   ──┘
```

★★ **聚合不是"取一个"，而是"按规则归并"**：

| 对外属性 | 怎么算出来的 |
|---|---|
| `ice-gathering-state` | 所有 ICE transport 的收集状态归并 |
| `ice-connection-state` | 所有 ICE transport 的连接状态归并 |
| `connection-state` | ★ **ICE + DTLS 一起看** |
| `signaling-state` | SDP 协商的进展（这个不聚合）|

## 13.2 工作流程

**为什么需要聚合**：

```
一条 m-line 可能有多个 ICE transport（非 BUNDLE）
   ↓
每个 transport 有自己的状态
   ↓
但对外只能报**一个** ice-connection-state
   ↓
⇒ 需要归并规则
```

**归并规则（这是最容易搞错的地方）**：

```
ice-connection-state 的归并（优先级从高到低）：

    FAILED      有任何一条失败？→ 但如果还有别的在连，不报 FAILED
    DISCONNECTED 曾连上过、现在断了
    CONNECTED    至少有一条连通
    CHECKING     至少有一条在检查
    NEW          都还没开始
```

**`connection-state` 的算法（最重要）**：

```
① 先算 ice-connection-state
       │
       ▼
② 再看 DTLS 状态
       │
       ├─ ICE 都 FAILED               → connection-state = FAILED
       ├─ ICE 有 CONNECTED 但 DTLS 没好 → connection-state = CONNECTING
       ├─ ICE CONNECTED + DTLS CONNECTED → connection-state = CONNECTED
       ├─ 曾经 CONNECTED，现在 ICE 断了 → connection-state = DISCONNECTED
       └─ 都没开始                    → connection-state = NEW
```

★★ **这就解释了问题 #25 的核心观察**：

```
日志里 connection-state 只有两行：
    CONNECTING → CONNECTED
    ████ 24 分钟没变过 ████

原因：
    它不是"实时探测对端是否还在"，而是"ICE/DTLS 状态机的输出"
    而 ICE/DTLS 状态机在 UDP 上**不会自动发现对端走了**
    ⇒ 它永远停在 CONNECTED
```

**聚合的触发器**：

```
任一底层状态变化
    ↓
notify 回调（跑在 GMainLoop 线程）
    ↓
投递一个任务到 pc 线程（★ 因为要改内部状态）
    ↓
pc 线程里重新计算聚合结果
    ↓
若变了 → 发 notify 信号给应用
```

★ 注意这里有个**跨线程跳转**：notify 在 GMainLoop 线程，
但计算在 pc 线程。这是为了串行化。

## 13.3 该看哪段代码

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `gstwebrtcbin.c:1444-1605` | ★★★ `_collate_peer_connection_states`（162 行）：**connection-state 的算法** |
| **2** | `gstwebrtcbin.c:1274-1360` | ★★ `_collate_ice_connection_states` |
| **3** | `gstwebrtcbin.c:1361-1443` | ★★ `_collate_ice_gathering_states` |
| **4** | `gstwebrtcbin.c:1606-1645` | `_update_ice_gathering_state_task` |
| **5** | `gstwebrtcbin.c:1646-1673` | `_update_ice_connection_state_task` |
| **6** | `gstwebrtcbin.c:1681-1708` | `_update_peer_connection_state_task` |
| **7** | `gstwebrtcbin.c:2146-2176` | ★ ICE 状态变化的 notify 入口 |
| **8** | `gstwebrtcbin.c:2177-2183` | ★ DTLS 状态变化的 notify 入口 |

★ 第 7、8 条是"输入"，第 1~6 条是"处理"，配合看能理解全链路。

---

# 模块 14 协商触发

## 14.1 作用

自动判断**"现在需要重新协商吗"**，并在需要时通知应用
（发 `on-negotiation-needed` 信号）。

★★ **这是 WebRTC 的「礼貌性提示」，不是强制**：
应用收到信号后可以选择**马上协商**，也可以**攒一批再协商**。

## 14.2 工作流程

**什么情况会触发重新协商**：

```
① 应用请求新的 sink pad（要新增一路发送）
② transceiver 的 direction 变了
③ sink pad 的 caps 变了（编码换了）
④ 某个 sink pad 第一次有了 caps（从"未知"变成"知道"）
```

**判断流程**：

```
某事件发生
    ↓
_check_if_negotiation_is_needed()
    │
    ├─ 遍历所有 sink pad
    │      "每个 sink pad 都有 caps 了吗？"
    │      ├─ 有 → 这个 pad 已就绪
    │      └─ 没有 → ★ 还不能协商（不知道要发什么编码）
    │
    ├─ 检查 transceiver 的 direction
    │      "有 transceiver 的方向与上次协商的不同吗？"
    │
    ├─ 检查是否有未分配的 m-line
    │      "有 transceiver 还没有 mid 吗？"
    │
    ▼
需要协商？
    ├─ 是 → 置 priv->need_negotiation = 1，发 on-negotiation-needed
    └─ 否 → 什么都不做
```

★★ **关键规则**：**所有 sink pad 都必须有 caps 才能协商**。

```
场景：
    应用请求了 2 个 sink pad（音频 + 视频）
    但只把视频的 caps 设好了
    ↓
    ★ 不会触发协商
    ↓
    因为音频还不知道用什么编码，协商出来会缺一条 m-line
```

⚠️ **这是初学者最容易卡住的地方**：
"我明明请求了 pad，为什么没有 on-negotiation-needed？"
⇒ 因为 caps 还没设。

**去重机制**：

```
priv->need_negotiation  ← 一个 bool

已经置 1 了，再次检查到"需要协商"时：
    ★ 不重复发信号
    ↓
直到某次协商完成（set-local-description）才清 0
```

★ 这是为了防止"短时间发几十个 on-negotiation-needed"。

## 14.3 该看哪段代码

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `gstwebrtcbin.c:1756-1881` | ★★★ `_check_if_negotiation_is_needed`（126 行）：**核心判断** |
| **2** | `gstwebrtcbin.c:1716-1755` | ★ `_all_sinks_have_caps`：先看这个（简单）|
| **3** | `gstwebrtcbin.c:1925-1977` | `_query_pad_caps` |
| **4** | `gstwebrtcbin.c:1882-1896` | `_check_need_negotiation_task` |
| **5** | `gstwebrtcbin.c:1897-1924` | `_update_need_negotiation`：★ **发信号 + 去重** |
| **6** | `gstwebrtcbin.c:2441-2449` | `on_transceiver_notify_direction`：一个触发源 |
| **7** | `gstwebrtcbin.c:317-380` | `sink_event` 里 caps 变化的处理 |

★ 第 2 条很短（40 行），先看它能快速理解"caps 齐全"是什么意思。

---

# 模块 15 统计

## 15.1 作用

按 **W3C WebRTC Stats** 规范收集统计，供应用读取。

★★ **为什么这个模块很重要（对我们项目尤其）**：

```
问题 #25（僵尸会话）的唯一解决方案
    ↓
    靠 get-stats 读 rb-exthighestseq
    ↓
    而这个字段就是本模块填进去的
```

## 15.2 工作流程

**统计的层次结构**：

```
PeerConnectionStats（顶层）
├─ DataChannelStats × N
├─ ICE candidate pair stats × N
├─ ICE transport stats × N
├─ DTLS transport stats × N
└─ RTP stream stats × N
    ├─ outbound-rtp（我发的）
    └─ inbound-rtp （我收的）
        │
        └─ remote-inbound-rtp  ← ★★ 这个最重要
               （对端的 RR 告诉我们的信息）
```

★★ **`remote-inbound-rtp` 是问题 #25 的数据来源**：

```
浏览器（接收方）
    │  定期发 RTCP RR
    ▼
我们的 rtpsession 解析 RR
    │
    ├─ fractionlost
    ├─ packetslost
    └─ exthighestseq    ← ★★★ 对端收到的最高序号
    │
    ▼
填进 GstStructure（名字 gst-rtpsource-stats）
    │
    ▼
get-stats 时被递归扫出来
    │
    ▼
我们的 on_peer_stats_reply 读到 seq
```

**收集流程**：

```
应用发 get-stats 信号（带一个 promise）
    ↓
投递任务到 pc 线程
    ↓
_get_stats_task:
    │
    ├─ ① 收集 PeerConnection 级（data channel 计数）
    ├─ ② 遍历所有 ICE candidate
    ├─ ③ 遍历所有 ICE transport
    ├─ ④ 遍历所有 DTLS transport
    ├─ ⑤ 遍历所有 pad / SSRC
    │      ├─ 从 rtpbin 的 session 读 RTP 统计
    │      │     （★ 结构体原样嵌入，包含 rb-exthighestseq）
    │      └─ 从 pads 读编码器信息
    │
    └─ 返回一个大 GstStructure
```

★★ **为什么 `rb-exthighestseq` 能读到（这是个"意外之喜"）**：

```
GStreamer 把 rtpbin 的【原始内部结构体】
原样嵌进 stats 的 GstStructure
   ↓
而不是只挑 W3C 定义过的字段
   ↓
⇒ W3C 没规范的字段（如 rb-exthighestseq）也能读到
```

★ 这个设计不是为 WebRTC 做的，是 GStreamer 一贯的「结构体透传」风格。
但正好救了我们。

## 15.3 该看哪段代码

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `gstwebrtcstats.c` 全文概览 | 先看函数清单，了解分几块 |
| **2** | `gstwebrtcstats.c:997-1029` | ★ `gst_webrtc_bin_create_stats`：**总入口** |
| **3** | `gstwebrtcstats.c:109-209` | ★★★ `_get_stats_from_remote_rtp_source_stats`（100 行）：**rb-exthighestseq 从这里来** |
| **4** | `gstwebrtcstats.c:210-571` | ★★ `_get_stats_from_rtp_source_stats`（361 行）：本地 RTP 统计 |
| **5** | `gstwebrtcstats.c:72-108` | `_get_peer_connection_stats` / `_set_base_stats` |
| **6** | `gstwebrtcstats.c:572-725` | ICE candidate / transport 统计 |
| **7** | `gstwebrtcstats.c:726-777` | DTLS transport 统计 |
| **8** | `gstwebrtcstats.c:778-996` | `_get_codec_stats_from_pad` / `_get_stats_from_pad` |
| **9** | `gstwebrtcbin.c:7073-7111` | `_get_stats_task` + `gst_webrtc_bin_get_stats` |

★ **第 3 条是我们项目最该读的** ——
它解释了 `rb-exthighestseq` 到底从哪个结构体来。

---

# 模块 16 DataChannel 与 SCTP

## 16.1 作用

DataChannel 是 WebRTC 的**「传任意数据」**通道（对比音视频是"传媒体"）。

实现上它是 **SCTP over DTLS**：

```
应用数据
    ↓
DataChannel 层（可靠性/有序性语义）
    ↓
SCTP（流控、多路复用、可靠传输）
    ↓
DTLS（加密）
    ↓
UDP
```

★★ **本项目完全没用到**（我们只传音视频）——
但读源码时会遇到，所以需要知道它是什么。

## 16.2 工作流程

**两条独立的协议栈**：

```
① 媒体栈（我们有用的）
   RTP ─► SRTP ─► DTLS ─► UDP

② 数据栈（我们没用的）
   DataChannel ─► SCTP ─► DTLS ─► UDP
                    │
                    └─ 复用同一个 DTLS 传输（BUNDLE）
```

★ **两条栈共享 DTLS 传输**，但媒体走 SRTP 记录，
数据走 SCTP 记录 —— 靠 DTLS 的 content type 区分。

**DataChannel 的生命周期**：

```
① 应用调 create-data-channel（或对端 offer 里有 m=application）
       ↓
② 分配 stream id
       ↓
③ SCTP 建流（SCTP 是"多流"协议，一条连接多条流）
       ↓
④ 数据通过 SCTP 发送
       ↓
⑤ DTLS 加密 → UDP
```

**与媒体最大的区别**：

| | 媒体 | DataChannel |
|---|---|---|
| 可靠性 | 尽力而为（可丢包）| 可选（可靠 / 部分可靠）|
| 顺序 | 时间戳排序 | 可选（有序 / 无序）|
| 协议 | RTP/SRTP | SCTP |
| GStreamer 元素 | rtpbin 全家桶 | `sctpenc` / `sctpdec` |

## 16.3 该看哪段代码

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `webrtcdatachannel.c` 文件头 | 类定义概览 |
| **2** | `gstwebrtcbin.c:7212-7358` | ★ `gst_webrtc_bin_create_data_channel` |
| **3** | `gstwebrtcbin.c:2550-2749` | ★ SCTP 传输的建立与状态 |
| **4** | `gstwebrtcbin.c:2771-2848` | `_get_or_create_data_channel_transports` |
| **5** | `gstwebrtcbin.c:3771-3866` | `_add_data_channel_offer`：★ SDP 里的 m=application |
| **6** | `gstwebrtcbin.c:5947-6084` | DataChannel id 分配与 SDP 解析 |
| **7** | `webrtcsctptransport.c` 全文（251 行）| SCTP 壳体（很薄）|

★ **本项目可以整块跳过** —— 除非你要做"通过 DataChannel 传控制指令"。

---

# 模块 17 载荷类型与 FEC/RTX 协商

## 17.1 作用

**Payload Type（PT）是 RTP 头的 7 位数字**，告诉接收端"这是什么编码"。

这个模块负责：

| 事 | 说明 |
|---|---|
| **分配 PT** | 每个编码一个（H264=96、VP8=97...）|
| **为 FEC 分配 PT** | ULPFEC / RED 各占一个 |
| **为 RTX 分配 PT** | 重传包单独一个 PT |
| **维护映射表** | PT ↔ 编码名 ↔ caps |
| **协商 extmap** | RTP 头扩展（如 transport-cc）的 ID |

★★ **PT 是双向绑定的，这是最容易出错的地方**：

```
发侧：我给这个编码分配 PT=96
      ↓
      写进 SDP：a=rtpmap:96 H264/90000
      ↓
收侧：看到 PT=96 → 查表 → 知道是 H264
      ↓
      ★ 用同一个 PT 才能对上
```

⚠️ **answer 的 PT 必须用 offer 给的编号** —— 这是模块 6 讲过的坑。

## 17.2 工作流程

**PT 分配的完整流程**：

```
① 从 caps 里提取编码信息
       │  比如 caps = application/x-rtp, encoding-name=H264,
       │              payload=96, clock-rate=90000
       ▼
② 查这个编码是否已有 PT
       │  ├─ 有（对端 offer 给了）→ 用对端的
       │  └─ 没有 → 分配一个新的（从 96 往上找空的）
       ▼
③ 建立 ptmap 项
       │  { pt: 96, encoding_name: "H264", caps: ... }
       ▼
④ 如果开了 FEC
       │  ├─ 分配 ULPFEC 的 PT
       │  ├─ 分配 RED 的 PT
       │  └─ 写 a=rtpmap + a=fmtp（RED 的 fmtp 描述如何组合）
       ▼
⑤ 如果开了 NACK
       │  ├─ 分配 RTX 的 PT
       │  ├─ 写 a=rtpmap:<rtx_pt> rtx/90000
       │  ├─ 写 a=fmtp:<rtx_pt> apt=<原始pt>
       │  └─ 写 a=ssrc-group:FID <原始ssrc> <rtx_ssrc>
       ▼
⑥ 分配 extmap id
       │  从 1 开始找未被占用的
       ▼
⑦ 写 a=extmap:<id> <uri>
```

★★ **RTX 的 SDP 长这样（这是理解 RTX 的关键）**：

```
m=video 9 UDP/TLS/RTP/SAVPF 96 97
a=rtpmap:96 H264/90000              ← 原始媒体
a=rtpmap:97 rtx/90000               ← RTX 通道
a=fmtp:97 apt=96                    ← ★ "我是 PT 96 的重传"
a=ssrc:1111 cname:xxx               ← 原始流
a=ssrc:2222 cname:xxx               ← 重传流
a=ssrc-group:FID 1111 2222          ← ★ "这两个是一个流"
```

★ **`FID`（Flow Identification）组** 就是告诉对端"1111 和 2222 是一对"。

**extmap 的注意事项**：

```
a=extmap:<id> <uri>

id 的范围：
    1~14    ← 单字节扩展（一字节 header）
    15      ← 保留
    16~255  ← 两字节扩展

★ 同一传输（BUNDLE 组）内 id 不能重复
```

## 17.3 该看哪段代码

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `gstwebrtcbin.c:2868-2941` | ★★ PT 映射：`find_or_create_payload_map_for_media_pt` / `_pick_available_pt` |
| **2** | `gstwebrtcbin.c:2942-2989` | `_pick_fec_payload_types` |
| **3** | `gstwebrtcbin.c:2990-3057` | ★★ `add_rtx_to_media` / `_pick_rtx_payload_types` |
| **4** | `gstwebrtcbin.c:3058-3120` | ★ `_media_add_rtx_ssrc_group` / `_media_add_rtx_ssrc`：**FID 组怎么写** |
| **5** | `gstwebrtcbin.c:3121-3178` | `_media_add_ssrcs` |
| **6** | `gstwebrtcbin.c:3199-3306` | ★★ `_parse_extmap` / `_dedup_extmap_field` |
| **7** | `gstwebrtcbin.c:3307-3403` | `_gather_extmap` / `caps_contain_rtp_header_extension` |
| **8** | `gstwebrtcbin.c:5526-5628` | `transport_stream_ptmap_get_rtp_header_extension_id` / `ensure_rtx_hdr_ext` |
| **9** | `gstwebrtcbin.c:5629-5698` | `_update_transport_ptmap_from_media`：★ **收侧怎么建 ptmap** |
| **10** | `gstwebrtcbin.c:4242-4341` | `_media_add_fec` / `_media_add_rtx`（在 answer 生成里）|

★ 第 3、4 条是理解 RTX 的关键 —— 先看 SDP 长什么样，再看代码怎么写的。

---

## 17.4 ★★ 发侧 SSRC 是怎么确定的（一个容易被漏掉的功能）

**问题**：应用只给了 caps（H264），**SSRC 是谁分配的？**

```
① 有 a=ssrc 的 caps？
      ├─ 有 → 直接用 caps 里的 SSRC
      └─ 没有 → 往下走
      
② 等第一个 RTP buffer 通过 sink pad
      ↓
   在 pad probe 里【从包里反解】出 SSRC
      ↓
   存进 ssrcmap，并顺手生成一个
   「RTX 用的备用 SSRC」（随机值）
      ↓
   然后重新配置 rtpbin 的属性
```

★★ **为什么必须从包里反解，而不能提前生成**：

```
应用侧可能是 rtph264pay 之类的元素
    ↓
它【自己】生成 SSRC
    ↓
webrtcbin 事先不知道它会用什么值
    ↓
⇒ 只能在第一个包到达时「偷看」一下
```

★ 这也解释了为什么 `webrtcbin` 的 sink pad 上有一个
**buffer peek probe** —— 它是「SSRC 动态发现」的实现。

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `gstwebrtcbin.c:8084-8129` | ★★ `peek_sink_buffer`：**从包里反解 SSRC** + 生成 RTX SSRC |
| **2** | `gstwebrtcbin.c:8130-8169` | `sink_pad_buffer_peek`：pad probe，只在 media_idx 未定时工作 |
| **3** | `gstwebrtcbin.c:1057-1076` | `find_or_add_ssrc_map_item`：★ **找或建 SSRC 映射** |
| **4** | `gstwebrtcbin.c:8076-8083` | `sink_pad_block`：需要临时阻断时的 probe |
| **5** | `gstwebrtcbin.c:7758-7764` | `on_rtpbin_ssrc_collision`：★ **SSRC 冲突**怎么办 |

★ 第 5 条值得一看 —— 它说明了「两端偶然选到同一个 SSRC」时的处理。

---

# 模块 18 ICE Candidate 管理

## 18.1 它只负责搬运

candidate 是「一条候选网络路径」的文字描述。一台设备可能同时有 WiFi、
有线网、虚拟网卡，还能通过 STUN 拿到 NAT 映射地址、通过 TURN 拿到中继
地址 —— 每一个都是一个候选。

一行 candidate 长这样：

```
candidate:1 1 UDP 2130706431 192.168.0.159 54321 typ host
    │     │ │  │       │           │         │     │
    │     │ │  │       │           │         │     └─ 类型 host / srflx / relay
    │     │ │  │       │           │         └─────── 端口
    │     │ │  │       │           └───────────────── IP
    │     │ │  │       └───────────────────────────── 优先级（越大越优先）
    │     │ │  └───────────────────────────────────── 传输协议 UDP / TCP
    │     │ └──────────────────────────────────────── component（1 = RTP，2 = RTCP）
    │     └────────────────────────────────────────── foundation（同一张网卡共用一个）
    └──────────────────────────────────────────────── 编号
```

★★ **这串字符是 libnice 生成的，不是 webrtcbin 生成的。**
webrtcbin 在本章的全部工作就是搬运：

```
        本端                                         对端
         │                                            │
   ① libnice 收集到一个 candidate
         │
         ▼
   ② emit "on-ice-candidate"  ──── 出方向，本模块前半 ───┐
         │                                              │
         └──── 应用用信令（HTTP / WebSocket）送过去 ─────▶│
                                                        │
                                                        ▼
                                             ③ "add-ice-candidate"
                                                入方向，本模块后半
                                                        │
                                                        ▼
                                             ④ gst_webrtc_ice_add_candidate()
                                                （真正塞进 libnice）
```

> 记住这条边界：**webrtcbin 不做连通性检查、不算优先级、不选路径。**
> 那些全在 libnice 里。webrtcbin 只保证字符串在「libnice ↔ 应用」之间
> 不丢、不乱序、不重复处理。

### 本章会遇到的陌生符号

| 符号 | 是什么 | 在哪个库 |
| :--- | :--- | :--- |
| `GstWebRTCICE` | ICE 代理的抽象接口 | `gst-plugins-bad/ext/webrtc/` |
| `GstWebRTCICEStream` | 一条 m-line 对应一个 ICE stream | 同上 |
| `gst_webrtc_nice_new()` | 用 libnice 实现上述接口 | `bad/webrtc/nice/` |
| `gst_webrtc_ice_add_candidate()` | **接口方法**，最终调到 libnice | 同上 |
| `nicesrc` / `nicesink` | libnice 的两个 GStreamer 元素 | `libnice` |
| `ice_stream_map` | `session_id → ICEStream` 的数组 | `gstwebrtcbin.c` 内部 |

★ 注意 `GstWebRTCICE` 是个**接口（interface）**，不是具体实现。
这样设计是为了将来能换掉 libnice（比如换成自家 ICE 栈）。

## 18.2 Trickle 与非 Trickle

这是理解整章的钥匙。两种模式只差一件事：**什么时候把 candidate 交给对端**。

### ① Trickle ICE —— 边收集边发

```
libnice 每收集到一个 candidate
      │
      ▼
立刻 emit on-ice-candidate
      │
      ▼
应用马上通过信令发给对端
      │
      ▼
对端立刻 add-ice-candidate 塞进自己的 libnice
      │
      ▼
★ 连接建立快 —— 第一个可用的 candidate 一到就能开始打通
```

### ② 非 Trickle —— 等收集完，一次性写在 SDP 里

```
libnice 开始收集
      │
      ▼
等待 ice-gathering-state == COMPLETE
      │
      ▼
应用读 local-description
      │  此时 SDP 里已经带有 a=candidate:... 行（见 18.3 第 4 条）
      ▼
一次性发给对端
      │
      ▼
对端 set-remote-description 时自动解析这些行
      │
      ▼
★ 对端根本不需要调 add-ice-candidate
```

★★ **本项目用的是 ②。** 这就是 `wrtc_bridge.c` 的 `handle_offer` 里
要死等 `s32_gather_done` 的原因 —— 不等的话，生成的 offer 里没有
`a=candidate` 行，对端永远连不上。

> **代价与收益**
>
> | | Trickle | 非 Trickle |
> | :--- | :--- | :--- |
> | 建连时间 | 快（首个候选即可用） | 慢（等全收集完）|
> | 信令次数 | 多次（每候选一条） | 1 次 |
> | 服务端复杂度 | 要处理异步候选 | 纯 request/response |
> | 本项目 | ❌ 未用 | ✅ **就是这套** |

## 18.3 关键设计：candidate 既写进 SDP，也发信号

这一段是本章最值得看的地方。翻开 `_on_local_ice_candidate_task`
（`gstwebrtcbin.c:6956`）会看到它对每个 candidate 做了**两件事**：

```
遍历本批 candidate
    │
    ├─① 若 current_local_description 存在
    │       └─ 写进它对应的 m-line（a=candidate:...）
    │
    ├─② 若 pending_local_description 存在
    │       └─ 也写进去
    │
    └─③ PC_UNLOCK，emit "on-ice-candidate"，PC_LOCK

最后 g_array_free 整批
```

> ★★ **这就是「非 trickle 也能工作」的根本原因。**
> 即使应用完全忽略 `on-ice-candidate` 信号，candidate 也已经躺在
> `local-description` 里了。信号只是给想走 trickle 的应用用的
> —— webrtcbin 不区分你走哪条路，两条路都铺好。

### 空字符串 = end-of-candidates

`_on_ice_transport_notify_gathering_state`（`gstwebrtcbin.c:2158`）
在收集完成时做了这么一件事：

```c
/* gstwebrtcbin.c:2163-2170 */
g_object_get (transport, "gathering-state", &ice_state, NULL);
if (ice_state == GST_WEBRTC_ICE_GATHERING_STATE_COMPLETE) {
  TransportStream *stream =
      _find_transport_for_ice_transport (webrtc, transport);
  /* signal end-of-candidates */
  _on_local_ice_candidate_cb (webrtc->priv->ice, stream->session_id,
      (char *) "", webrtc);
}
```

注意传的是 **`""` 空串**，不是 NULL。这个空串一路流到
`_on_local_ice_candidate_task` 的这段：

```c
/* gstwebrtcbin.c:6999-7010 */
if (cand && cand[0] != '\0') {
  _add_ice_candidate_to_sdp (webrtc, ..., item->mlineindex, cand);
} else {
  _add_end_of_candidate_to_sdp (webrtc, ..., item->mlineindex);
}
```

于是 SDP 里会多出一行 `a=end-of-candidates`。

> **为什么需要这个标记**：SDP 里「没有更多 candidate 了」和「candidate
> 还没收集完」在语法上无法区分。加一个显式结束标记，对端才知道不用再等
> 了 —— 否则某些实现会一直挂在 gathering 状态。

### 一个容易忽略的优化：批量合并

`_on_local_ice_candidate_cb`（`gstwebrtcbin.c:7029`）最后几行：

```c
/* gstwebrtcbin.c:7039-7045 */
ICE_LOCK (webrtc);
g_array_append_val (webrtc->priv->pending_local_ice_candidates, item);

/* Let the first pending candidate queue a task each time, which will
 * handle any that arrive between now and when the task runs */
if (webrtc->priv->pending_local_ice_candidates->len == 1)
  queue_task = TRUE;
ICE_UNLOCK (webrtc);
```

★ **只有「第一个」候选才投递任务**。后面陆续到达的候选会被那个已排队的
任务**一并处理**。

本项目的一块板子可能一次收集到 3~8 个候选（多网卡 + STUN），
这样只需要一次线程切换，而不是 8 次。

> 这是「生产者快、消费者慢」场景下的标准合并技巧。同样的模式在
> `_on_local_ice_candidate_task` 里也能看到：
>
> ```c
> items = webrtc->priv->pending_local_ice_candidates;
> webrtc->priv->pending_local_ice_candidates =
>     g_array_new (FALSE, TRUE, sizeof (IceCandidateItem));
> ```
>
> 直接把整个数组「偷走」换一个新的，比在锁里逐个删更快。

## 18.4 入方向：为什么 candidate 要缓存

对端过来的 candidate 不一定能立刻塞进 libnice，原因有两个：

```
原因 A：描述还没设好
    set-local-description 和 set-remote-description 都要有
    ↓
    否则不知道 candidate 属于哪条 m-line
    ↓
    塞进去也没意义

原因 B：m-line 还没建出来
    有描述，但对应的 ICEStream 还没创建
    ↓
    gst_webrtc_ice_add_candidate 需要 stream 句柄
```

于是代码里做了**两级缓存判断**：

| 层级 | 函数 | 判断 | 落到哪 |
| :--- | :--- | :--- | :--- |
| 第一级 | `_add_ice_candidate_task`（`6900`）| `current_local && current_remote` 都有吗 | 无 → `pending_remote_ice_candidates` |
| 第二级 | `_add_ice_candidate`（`5401`）| 该 m-line 找到 `ICEStream` 了吗 | 无 → 也进 `pending_remote_ice_candidates` |

等两边描述都设好后，`_set_description_task`（`6756` 附近）会把这些缓存
一次性冲出去：

```c
/* gstwebrtcbin.c:6748-6768 节选 */
/* Add any remote ICE candidates from the remote description to
 * support non-trickle peers first */
for (i = 0; i < gst_sdp_message_medias_len (remote_sdp->sdp); i++) {
  const GstSDPMedia *media = gst_sdp_message_get_media (remote_sdp->sdp, i);
  _add_ice_candidates_from_sdp (webrtc, i, media);   /* ← 非 trickle 对端 */
}

ICE_LOCK (webrtc);
for (i = 0; i < webrtc->priv->pending_remote_ice_candidates->len; i++) {
  ...
  _add_ice_candidate (webrtc, item, TRUE);            /* ← trickle 缓存 */
}
g_array_set_size (webrtc->priv->pending_remote_ice_candidates, 0);
ICE_UNLOCK (webrtc);
```

★ 注意这**两条来源一起处理**：SDP 里内嵌的（非 trickle 对端）+ 之前
缓存的散装候选（trickle 对端）。所以 webrtcbin 对两种对端都兼容。

> ⚠️ **一个坑**：`_add_ice_candidate_task` 里把候选改存到缓存数组时，
> 结构体里的 `promise` 字段被显式置成 `NULL`：
>
> ```c
> IceCandidateItem new;
> new.mlineindex = item->mlineindex;
> new.candidate = g_steal_pointer (&item->candidate);
> new.promise = NULL;
> ```
>
> 也就是说**缓存期间 promise 不会回**。调用方如果用
> `add-ice-candidate-full` 并等 promise，在描述没设好的情况下会永远等不到。
> 这是个已知的实现瑕疵，不是你的 bug。

## 18.5 该看哪段代码

| 顺序 | 位置 | 看什么 |
| :--- | :--- | :--- |
| **1** | `gstwebrtcbin.c:5393-5399` | `_clear_ice_candidate_item`（热身，6 行）|
| **2** | `gstwebrtcbin.c:5401-5441` | ★★ `_add_ice_candidate`：**注入核心**，两级判断都在这 |
| **3** | `gstwebrtcbin.c:5443-5470` | `_add_ice_candidates_from_sdp`：从 SDP 里批量提取 |
| **4** | `gstwebrtcbin.c:5472-5497` | ★ `_add_ice_candidate_to_sdp`：**出侧怎么写进 SDP** |
| **5** | `gstwebrtcbin.c:5498-5513` | `_add_end_of_candidate_to_sdp`：写 `a=end-of-candidates` |
| **6** | `gstwebrtcbin.c:6900-6924` | `_add_ice_candidate_task`：第一级缓存判断 |
| **7** | `gstwebrtcbin.c:6926-6954` | ★ 公开 API `gst_webrtc_bin_add_ice_candidate`：字符串规范化 |
| **8** | `gstwebrtcbin.c:6956-7027` | ★★ `_on_local_ice_candidate_task`：**双写（SDP + 信号）** |
| **9** | `gstwebrtcbin.c:7029-7052` | `_on_local_ice_candidate_cb`：libnice 回调入口 + 批量合并 |
| **10** | `gstwebrtcbin.c:2158-2174` | `_on_ice_transport_notify_gathering_state`：end-of-candidates 从哪来 |

★ **最该看的是第 8 条**（双写设计）和第 9 条末尾的
`len == 1` 判断（批量合并）—— 两个都是「一看就懂但自己未必想得到」的技巧。

★ 第 7 条里有个细节值得注意：

```c
/* gstwebrtcbin.c:6934-6939 */
if (!g_ascii_strncasecmp (attr, "a=candidate:", 12))
  item->candidate = g_strdup (attr);
else if (!g_ascii_strncasecmp (attr, "candidate:", 10))
  item->candidate = g_strdup_printf ("a=%s", attr);
/* attr 为空/NULL 时 candidate 保持 NULL → 表示 end-of-candidates */
```

应用传 `""` 或 `NULL` 就是「没有更多候选了」，跟出方向那个空串是**同一
套约定**。

---

# 模块 19 TOS / QoS

## 19.1 TOS 到底是什么

TOS（Type of Service）是 IPv4 包头里**一个字节**的字段。现代网络把它重新
定义为 DS 字段（Differentiated Services），内部再切两段：

```
IP 头第 2 个字节（8 bit）
┌───────────────┬──────┐
│  DSCP (6 bit) │ ECN  │
└───────────────┴──────┘
     优先级          拥塞标记
```

★ **这就是代码里到处 `dscp << 2` 的原因** —— DSCP 只占高 6 位，
要左移 2 位才能填进 TOS 字节。

网络设备（交换机、路由器、AP）看到 DSCP 值，可以：

- 把音视频包放进高优先级队列（WiFi 的 WMM、交换机的 QoS 队列）
- 拥塞时优先丢「低优先级」的包（比如 DataChannel 的包）

★★ **这是「锦上添花」，不是 WebRTC 必需。** 局域网里基本没用（没有
拥塞）；弱网、公网、多设备共享上行带宽时才有意义。

> 如果对端和中间设备都不认 DSCP，设了也白设。所以本项目没开 —— 见
> 19.4。

## 19.2 一次 TOS 设置经过哪几个环节

TOS 值不是直接写在某个 GObject 属性上，而是绕了一大圈。原因是
**nicesink 是动态创建的**，创建时机在应用层拿到 caps 之后很久。

```
① 应用在 sink_%u pad 上 push CAPS 事件
      │
      ▼
② gst_webrtcbin_sink_event 发现 caps 变了
      │  (gstwebrtcbin.c:317 起)
      ▼
③ gst_webrtc_bin_pad_update_tos_event 生成事件
      │  (gstwebrtcbin.c:285)
      │  事件类型：CUSTOM_DOWNSTREAM_STICKY
      │  结构名：  "GstWebRtcBinUpdateTos"
      │  内容：    mid = 该 transceiver 的 mid
      ▼
④ 事件沿管道往下流，流到 nicesink 的 sink pad
      │
      ▼
⑤ _nicesink_pad_probe 拦下它
      │  (gstwebrtcbin.c:2267)
      │  用 mid 反查 transceiver
      │  从 transceiver 拿 priority + kind
      ▼
⑥ 查表得到 DSCP → gst_webrtc_ice_set_tos(ice, stream, dscp << 2)
      │
      ▼
⑦ libnice 内部 setsockopt(IP_TOS)
```

### 为什么必须要 probe

```
nicesink 什么时候建好？
    │
    └─ 在 _create_transport_channel 里才 make
       （set-remote-description 之后，SDP 解析到有 m-line 时）
    │
    ▼
应用设 TOS 时，nicesink 可能还不存在
    │
    ▼
⇒ 只能「挂个钩子等它出现」
```

★ 于是用了 `GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM` 探针：
**只要事件流过一次，就说明元素已经接好了，socket 一定存在。**

### 为什么还要走 RTCP SR 再来一遍

只有 probe 是不够的。看 `_on_sending_rtcp`（`gstwebrtcbin.c:2184`）：

```c
/* gstwebrtcbin.c:2218-2227 节选 */
pad_name = g_strdup_printf ("send_rtcp_src_%u",
    rtp_trans->sender->transport->session_id);
pad = gst_element_get_static_pad (webrtc->rtpbin, pad_name);
if (pad) {
  gst_pad_push_event (pad, gst_event_ref (trans->tos_event));
  gst_object_unref (pad);
}
```

**每次发 RTCP SR 都把 TOS 事件再推一遍。**

```
ICE 重连 / 候选切换 / TURN 分配刷新
    │
    ▼
nicesink 的 socket 可能被换掉
    │
    ▼
原来 setsockopt 的 TOS 丢了
    │
    ▼
⇒ 靠周期性重发事件把 TOS 补回去
```

> RTCP SR 默认每 5 秒发一次，等于「每 5 秒自动修复一次 TOS」。
> 这是个**用现成的周期心跳做配置重下发**的巧妙用法 —— 不额外起定时器。

## 19.3 优先级到 DSCP 的映射表

`_nicesink_pad_probe` 里那张 `switch` 是本模块的核心内容
（`gstwebrtcbin.c:2296-2331`）：

| `GstWebRTCPriorityType` | 媒体类型 | DSCP | 名称 | 含义 |
| :--- | :--- | :--- | :--- | :--- |
| `VERY_LOW` | 任意 | 8 | CS1 | 最低，拥塞时第一个丢 |
| `LOW` | 任意 | 0 | DF（默认）| 不做标记 |
| `MEDIUM` | audio | 46 | EF | 加速转发，语音专用 |
| `MEDIUM` | video | 38 | AF43 | 视频，第 4 类第 3 级 |
| `HIGH` | audio | 46 | EF | 同 MEDIUM（语音已经最高）|
| `HIGH` | video | 36 | AF42 | 比 MEDIUM 高一级 |
| 未知 | 任意 | 0 | DF | 保守 |

★ 注意 **audio 无论 MEDIUM 还是 HIGH 都是 46（EF）** —— 因为 EF 已经是
IP 电话体系的最高等级，再往上是网络控制流量（CS6/CS7），不该给媒体用。

★ video 则是 MEDIUM 38 → HIGH 36，**数字更小但优先级更高**
（AF4x 里 x 越大优先级越高）。

### DataChannel 走另一套

SCTP 的优先级映射在 `gst_webrtc_bin_update_sctp_priority`
（`gstwebrtcbin.c:2369`）里，数值完全不同：

| 优先级 | DSCP | 名称 |
| :--- | :--- | :--- |
| `VERY_LOW` | 8 | CS1 |
| `LOW` | 0 | DF |
| `MEDIUM` | 10 | AF11 |
| `HIGH` | 18 | AF21 |

★ 媒体用 AF4x / EF，数据通道用 AF1x / AF2x —— **刻意分层**，
让网络设备在拥塞时先丢 DataChannel，保住音视频。

## 19.4 本项目的选择：直接跳过

我们的 `wrtc_bridge.c` 从来没 push 过 `GstWebRtcBinUpdateTos` 事件，
所以 `trans->tos_event` 一直是 NULL，整条链路都不会触发。

**要不要开？** 判断标准：

| 场景 | 建议 |
| :--- | :--- |
| 局域网直连（本项目当前）| ❌ 不用。没有拥塞，设了也无效果 |
| 公网 / 4G 回传 | ✅ 值得。视频设 MEDIUM，语音设 HIGH |
| 同一上行带宽跑多路视频 | ✅ 强烈建议。否则互相抢占 |
| 中间设备不认 DSCP | ❌ 白设，但也没坏处 |

> 如果将来要开，最省事的做法是在 `appsrc` 后面接一条 caps 事件即可
> —— 但要注意：**必须在 caps 变化时重发**，否则 `gst_webrtcbin_sink_event`
> 里的 `check_negotiation` 判断不会成立。

## 19.5 该看哪段代码

| 顺序 | 位置 | 看什么 |
| :--- | :--- | :--- |
| **1** | `gstwebrtcbin.c:285-302` | `gst_webrtc_bin_pad_update_tos_event`：事件长什么样 |
| **2** | `gstwebrtcbin.c:2267-2364` | ★★ `_nicesink_pad_probe`（98 行）：**DSCP 查表 + 真正设置** |
| **3** | `gstwebrtcbin.c:2243-2258` | `gst_webrtc_bin_attach_tos_to_session`：挂 SR 信号 |
| **4** | `gstwebrtcbin.c:2184-2241` | `_on_sending_rtcp`：**靠 SR 周期性重发** |
| **5** | `gstwebrtcbin.c:2420-2440` | `gst_webrtc_bin_attach_tos`：三条路径的汇合点 |
| **6** | `gstwebrtcbin.c:2403-2418` | `gst_webrtc_bin_attach_probe_to_ice_sink`：探针挂在哪 |
| **7** | `gstwebrtcbin.c:2369-2401` | `gst_webrtc_bin_update_sctp_priority`：DataChannel 那套 |
| **8** | `gstwebrtcbin.c:2260-2266` | `weak_free`：为什么用 `GWeakRef` |

★ 第 2 条是主体，但**第 8 条那个 6 行的小函数反而最容易被忽略**：

```c
/* gstwebrtcbin.c:2261-2266 */
static void
weak_free (GWeakRef * weak)
{
  g_weak_ref_clear (weak);
  g_free (weak);
}
```

配合同一文件里 probe 回调的开头：

```c
/* gstwebrtcbin.c:2269-2272 */
GstWebRTCBin *webrtc = g_weak_ref_get ((GWeakRef *) user_data);
if (!webrtc)
  return GST_PAD_PROBE_REMOVE;
```

> **为什么用弱引用**：probe 挂在 nicesink 上，而 nicesink 可能比
> webrtcbin 活得久（pad probe 一直存在直到被移除）。如果用强引用，
> probe 会阻止 webrtcbin 被回收 —— 直接内存泄漏。
>
> 用 `GWeakRef` 之后，webrtcbin 死了 `g_weak_ref_get` 返回 NULL，
> probe 自己摘掉自己。这是 **GStreamer 插件里处理「probe 生命周期
> 长于宿主对象」的标准写法**。

★ **本项目可以整章跳过** —— 没设 TOS。但要记住第 8 条那个技巧，
自己写 GStreamer 插件时迟早用得上。

---

# 模块 20 utils

## 20.1 这是个什么文件

`utils.c` 是 `gstwebrtcbin.c` 的**随身工具箱**，275 行，12 个函数，
没有自己的状态，全部是纯函数或纯操作。

它被放在独立文件里，唯一原因是 `gstwebrtcbin.c` 已经 9261 行了。

| 类别 | 函数 | 用途 |
| :--- | :--- | :--- |
| pad 模板 | `_find_pad_template`（`30`）| 按方向和名字找 request pad 模板 |
| SDP 查询 | `_get_latest_offer`（`52`）| 找出「当前生效的 offer」 |
| SDP 查询 | `_get_latest_answer`（`67`）| 找出「当前生效的 answer」 |
| SDP 查询 | `_get_latest_sdp`（`82`）| 「有 answer 用 answer，否则用 offer」|
| SDP 查询 | `_get_latest_self_generated_sdp`（`95`）| 找**我方最后生成**的那份（用于重协商）|
| pad 操作 | `_create_pad_block`（`106`）| 记录一个已挂上的 probe（**不做实际阻塞**）|
| pad 操作 | `_free_pad_block`（`121`）| 摘 probe + 释放 |
| 枚举/校验 | `_enum_value_to_string`（`136`）| 枚举值 → 可读字符串（日志用）|
| 枚举/校验 | `_g_checksum_to_webrtc_string`（`154`）| `G_CHECKSUM_*` → `"sha-256"` 等 |
| caps 处理 | `_remove_optional_offer_fields`（`174`）| 去掉 OPUS 的两个 sender-only 字段 |
| caps 处理 | `_rtp_caps_from_media`（`199`）| SDP media → `application/x-rtp` caps |
| caps 处理 | `webrtc_kind_from_caps`（`229`）| caps → audio / video / unknown |
| SDP 解析 | `_get_msid_from_media`（`253`）| 从 m-line 属性里抠出 msid |

## 20.2 四份描述与「该用哪份」

这是本模块唯一需要动脑的地方。webrtcbin 内部同时维护**六份**描述：

```
                    本地                         远端
         ┌──────────────────────┬──────────────────────────┐
 生效中   │ current_local_       │ current_remote_          │
         │   description        │   description            │
         ├──────────────────────┼──────────────────────────┤
 待生效   │ pending_local_       │ pending_remote_          │
         │   description        │   description            │
         └──────────────────────┴──────────────────────────┘

 另外两份（不在这套状态机里）：
         priv->last_generated_offer
         priv->last_generated_answer
```

### `_get_latest_sdp` 的真实优先级

⚠️ **这里必须纠正一个流传甚广的错误说法。**

实际代码（`utils.c:82-93`）是：

```c
GstSDPMessage *
_get_latest_sdp (GstWebRTCBin * webrtc)
{
  GstSDPMessage *ret = NULL;

  if ((ret = _get_latest_answer (webrtc)))   /* ① 先找 answer */
    return ret;
  if ((ret = _get_latest_offer (webrtc)))    /* ② 再找 offer */
    return ret;

  return NULL;
}
```

展开成完整顺序：

| 优先级 | 来源 | 条件 |
| :--- | :--- | :--- |
| ① | `current_local_description` | 且 `type == ANSWER` |
| ② | `current_remote_description` | 且 `type == ANSWER` |
| ③ | `current_local_description` | 且 `type == OFFER` |
| ④ | `current_remote_description` | 且 `type == OFFER` |
| — | 返回 NULL | 以上都不满足 |

★★ **`pending_*` 这两份完全不参与。** 原因是这个函数只被
`_update_transceiver_kind_from_caps` 之类的逻辑使用，
它们关心的是「已经协商定稿的东西」，而不是「还在谈的东西」。

> 想清楚这个区别：`current` = 已握手完成，`pending` = 还在飞。
> 拿 pending 的 SDP 去算 codec 类型是没意义的。

### 什么时候用 `_get_latest_self_generated_sdp`

`utils.c:95-104`：

```c
if (webrtc->priv->last_generated_answer)
  return webrtc->priv->last_generated_answer->sdp;
if (webrtc->priv->last_generated_offer)
  return webrtc->priv->last_generated_offer->sdp;
return NULL;
```

★ 这份是**「我方上一条发出去的 SDP」**，与 `current_local` 不同 ——
`current_local` 要等 set-local-description 才生效，
而 `last_generated` 在 create-offer/answer 时就填好了。

**用途**：重协商（renegotiation）时要沿用上次的 `ice-ufrag` / `ice-pwd`
和 m-line 结构，所以必须能拿到「上次我方发出的那份」。

## 20.3 `_create_pad_block` 并不阻塞任何东西

⚠️ **这也是个容易误解的点。** 看代码（`utils.c:106-119`）：

```c
struct pad_block *
_create_pad_block (GstElement * element, GstPad * pad, gulong block_id,
    gpointer user_data, GDestroyNotify notify)
{
  struct pad_block *ret = g_new0 (struct pad_block, 1);

  ret->element = gst_object_ref (element);
  ret->pad = gst_object_ref (pad);
  ret->block_id = block_id;
  ret->user_data = user_data;
  ret->notify = notify;

  return ret;
}
```

它**只是分配一个结构体记录五样东西**，没有调用 `gst_pad_add_probe`。

真正的阻塞动作是**调用方先自己挂 probe**，拿到 `block_id`，再把这个
`block_id` 交给 `_create_pad_block` 一起保管：

```c
/* 典型用法，见 transportreceivebin.c:161-168 */
peer_pad = gst_pad_get_peer (pad);
receive->rtp_block =
    _create_pad_block (GST_ELEMENT (receive), peer_pad, 0, NULL, NULL);
receive->rtp_block->block_id =
    gst_pad_add_probe (peer_pad, GST_PAD_PROBE_TYPE_BLOCK |
        GST_PAD_PROBE_TYPE_DATA_DOWNSTREAM,
        (GstPadProbeCallback) pad_block, receive, NULL);
```

于是：

```
_create_pad_block   = 记账
_free_pad_block     = 销账（顺手摘 probe）
```

`_free_pad_block`（`utils.c:121-134`）做的三件事：

```c
if (block->block_id)
  gst_pad_remove_probe (block->pad, block->block_id);
gst_object_unref (block->element);
gst_object_unref (block->pad);
if (block->notify)
  block->notify (block->user_data);
```

> **为什么要这么绕**：`gst_pad_add_probe` 返回的是 `gulong` id，本身
> 不持有 pad 引用。如果 pad 被销毁而 id 还留着，`remove_probe` 就是
> use-after-free。用一个结构体同时持有 element、pad 引用和 id，
> 就保证了「能安全地销账」。

## 20.4 剩下几个函数的一句话说明

| 函数 | 一句话 |
| :--- | :--- |
| `_find_pad_template` | 遍历 `GstElementClass` 的模板列表，按「方向 + 存在性 + 名字」三重匹配 |
| `_enum_value_to_string` | `g_enum_get_value()` + 取 `value_nick`，纯粹为了日志好看 |
| `_g_checksum_to_webrtc_string` | 把 GLib 的 `G_CHECKSUM_SHA256` 转成 SDP 里写的 `"sha-256"` —— 两边名字不一样 |
| `_remove_optional_offer_fields` | 只干一件事：删掉 OPUS 的 `sprop-stereo`、`sprop-maxcapturerate` |
| `_rtp_caps_from_media` | 遍历 m-line 的所有 format，生成 caps，并把名字从 `application/x-unknown` 改成 `application/x-rtp` |
| `webrtc_kind_from_caps` | 只看 caps 里第一个 structure 的 `media` 字段 |
| `_get_msid_from_media` | 遍历属性找含 `"msid:"` 的，截到第一个空格为止 |

★ `_rtp_caps_from_media` 那个「改名」是必须的：
`gst_sdp_media_get_caps_from_media()` 产出的是 `application/x-unknown`，
和 `application/x-rtp` 求交集永远是空。源码注释里写得很清楚
（`utils.c:213-216`）。

## 20.5 该看哪段代码

| 顺序 | 位置 | 看什么 |
| :--- | :--- | :--- |
| **1** | `utils.c:229-251` | ★ `webrtc_kind_from_caps`（最简单，5 分钟）|
| **2** | `utils.c:52-104` | ★★ 四个 SDP 查询函数：**搞清楚 current / pending / last_generated 的区别** |
| **3** | `utils.c:106-134` | `_create_pad_block` / `_free_pad_block`：记账式 pad 管理 |
| **4** | `utils.c:199-227` | `_rtp_caps_from_media`：那个必须做的改名 |
| **5** | `utils.c:174-197` | `_remove_optional_offer_fields`：OPUS 特例 |
| **6** | `utils.c:253-274` | `_get_msid_from_media`：字符串处理 |
| **7** | `utils.c:136-172` | 两个转字符串的（扫一眼即可）|
| **8** | `utils.c:30-50` | `_find_pad_template`：GStreamer 模板遍历的标准写法 |

★ 全部 275 行，**建议通读**（半小时）。每个函数都短，没有隐藏逻辑。

---

# 模块 21 插件注册

## 21.1 这个文件有多小

`gstwebrtc.c` **全文 39 行**，扣掉版权头和 `#include`，实际代码 13 行：

```c
/* gstwebrtc.c:26-34 */
static gboolean
plugin_init (GstPlugin * plugin)
{
  if (!gst_element_register (plugin, "webrtcbin", GST_RANK_PRIMARY,
          GST_TYPE_WEBRTC_BIN))
    return FALSE;
  return TRUE;
}

/* gstwebrtc.c:35-39 */
GST_PLUGIN_DEFINE (GST_VERSION_MAJOR,
    GST_VERSION_MINOR,
    webrtc,
    "WebRTC plugins",
    plugin_init, VERSION, "LGPL", GST_PACKAGE_NAME, GST_PACKAGE_ORIGIN)
```

就这么点。本章的真正价值不是代码，而是**理解 GStreamer 插件机制**。

## 21.2 从 .so 到 `gst_element_factory_make` 的完整链路

```
① 程序调用 gst_init()
      │
      ▼
② 扫描插件目录
      │  板子上：/usr/lib/gstreamer-1.0/
      │  找到：  libgstwebrtc.so
      ▼
③ dlopen 这个 .so，读取它导出的
      │  gst_plugin_webrtc_get_desc()
      │     ↑ 这个函数由 GST_PLUGIN_DEFINE 宏自动生成
      ▼
④ 拿到插件元信息（名称、版本、许可、init 函数指针）
      │
      ▼
⑤ 判断是否需要激活（版本匹配、缓存命中）
      │
      ▼
⑥ 调 plugin_init(plugin)
      │  这里注册 "webrtcbin" 元素
      ▼
⑦ 元素工厂表里多了一条：webrtcbin → GstWebRTCBin
      │
      ▼
⑧ 应用调 gst_element_factory_make("webrtcbin", NULL)
      │
      ▼
⑨ g_object_new(GST_TYPE_WEBRTC_BIN, ...)
      │
      ▼
⑩ 进入 gst_webrtc_bin_init() （gstwebrtcbin.c:9213）
```

### `GST_RANK_PRIMARY` 是什么

Rank 是**同名元素竞争时的优先级**。三种常见值：

| 常量 | 数值 | 用途 |
| :--- | :--- | :--- |
| `GST_RANK_NONE` | 0 | 不自动选用（必须显式指定名字）|
| `GST_RANK_MARGINAL` | 64 | 能干活但不太行（软件实现的兜底）|
| `GST_RANK_SECONDARY` | 128 | 一般 |
| **`GST_RANK_PRIMARY`** | **256** | ★ 优先选用（硬件加速、官方实现）|

★ `webrtcbin` 设成 PRIMARY 是因为它是**官方唯一实现**。如果将来有人写
了个 `webrtcbin` 竞争实现，只要 rank 设得更高就能自动顶替 —— 但
GStreamer 生态里没人这么干。

> 对比一下：Rockchip 的 `mppvideodec` 用更高 rank 顶替软件的
> `avdec_h264`，这就是 rank 机制的真实用途。

### 三个宏分别干什么

| 宏 | 作用 |
| :--- | :--- |
| `GST_ELEMENT_REGISTER_DEFINE(dtlsenc, ...)` | 声明一个**可被其他插件复用**的注册入口（`dtls` 插件用它）|
| `gst_element_register()` | 直接注册（`webrtc` 插件用它，更老更直接）|
| `GST_PLUGIN_DEFINE(...)` | 生成 `gst_plugin_<name>_get_desc()` 等导出符号 |

★ `gst-plugins-bad` 里两种写法都有 —— `dtls` 用新式
`GST_ELEMENT_REGISTER`，`webrtc` 用老式 `gst_element_register`。
**功能等价**，只是新式能共享给 `gst_element_factory_make` 之外的场景
（比如 GStreamer 的静态注册构建）。

## 21.3 一条排错经验

如果板上 `gst_element_factory_make("webrtcbin")` 返回 NULL，按这个顺序查：

```bash
# ① 插件在不在
ls /usr/lib/gstreamer-1.0/libgstwebrtc.so

# ② GStreamer 认不认
gst-inspect-1.0 webrtc
gst-inspect-1.0 webrtcbin

# ③ 依赖满足吗（最常见：缺 libnice / libgstwebrtc 依赖的库）
ldd /usr/lib/gstreamer-1.0/libgstwebrtc.so | grep "not found"

# ④ 插件扫描有没有报错（缺库会在这里打印）
GST_DEBUG=GST_PLUGIN_LOADING:4 gst-inspect-1.0 2>&1 | grep -i webrtc
```

★ **第 ③ 步命中率最高**。`libgstwebrtc.so` 依赖 `libnice`、
`libgstdtls`、`libgstsrtp`、`libgstwebrtc-1.0` —— 少一个，
`gst-inspect` 直接看不到 `webrtcbin`，但 `ls` 文件是在的。

### 顺带：`webrtcbin` 缺依赖时的表现

```
情况 A：整个插件没加载
    → gst_element_factory_make 返回 NULL
    → 应用侧只会看到「创建失败」

情况 B：插件加载了，但运行时启动缺元素
    → 走 _have_nice_elements / _have_dtls_elements（gstwebrtcbin.c:146/198）
    → PAUSED 时报 MISSING_PLUGIN 错误
    → 这正是模块 22 讲的内容
```

★ 所以**"找不到 webrtcbin" 和 "webrtcbin 起来了但缺 nicesrc" 是两个
不同层面的问题**，排错方向完全不同。

## 21.4 该看哪段代码

| 顺序 | 位置 | 看什么 |
| :--- | :--- | :--- |
| **1** | `gstwebrtc.c:26-34` | `plugin_init`，13 行 |
| **2** | `gstwebrtc.c:35-39` | `GST_PLUGIN_DEFINE` 的六个参数分别是什么 |
| **3** | `gstwebrtc.c:1-10` | 顺带看一眼 `HAVE_CONFIG_H` 的作用 |

★ **30 秒看完**。

★ 如果想对比新式写法，打开
`gst-plugins-bad-1.24.13/ext/dtls/plugin.c`（48 行）看
`GST_ELEMENT_REGISTER` 的用法 —— 里面一次注册了 5 个元素。

---

# 模块 22 元素状态机与插件检查

## 22.1 作用

GStreamer 元素都要实现状态机（`NULL → READY → PAUSED → PLAYING`）。
webrtcbin 在这里做**四件关键的事**：

| 状态转换 | 做什么 |
|---|---|
| `NULL → READY` | ★ 检查依赖插件 + **启动 pc 线程** + 检查协商 |
| `READY → PAUSED` | 置 `running = TRUE`，返回 **NO_PREROLL** |
| `PAUSED → READY` | 置 `running = FALSE` |
| `READY → NULL` | ★ **停止 pc 线程**（全同步点）|

## 22.2 工作流程

**完整状态机**：

```
NULL
  │  ← set_state(READY)
  │    ① 检查 nicesrc / nicesink 存在？
  │       缺 → 直接返回 FAILURE（★ 创建时不会发现，这里才发现）
  │    ② 检查 dtlssrtpenc 存在？
  │       缺 → FAILURE
  │    ③ _start_thread()   ← ★ pc 线程在这里启动
  │    ④ _update_need_negotiation()
  ▼
READY
  │  ← set_state(PAUSED)
  │    running = TRUE
  │    ★ 返回 NO_PREROLL（不是 SUCCESS）
  ▼
PAUSED
  │  ← set_state(PLAYING)
  ▼
PLAYING
  │  ← set_state(READY)
  │    running = FALSE
  ▼
READY
  │  ← set_state(NULL)
  │    _stop_thread()   ← ★ 阻塞到 pc 线程真的退出
  ▼
NULL
```

★★ **两个必须理解的点**：

**① 为什么 `READY → PAUSED` 要返回 `NO_PREROLL`**

```
正常元素：
    PAUSED 状态下会「预滚」—— 先填满缓冲，准备随时 PLAYING
    ↓
但 webrtcbin 不行：
    它的数据来自网络（nicesrc）
    ↓
nicesrc 需要 PAUSED/PLAYING 才能收发
    ↓
如果 webrtcbin 一直停在 PAUSED 等预滚 → nicesrc 拿不到数据 → 死锁
    ↓
⇒ 必须声明「我不预滚」(NO_PREROLL)，直接进 PLAYING
```

★ 这就是为什么 webrtcbin 的管道**不适合用 `gst_element_get_state()` 等预滚完成** ——
它会立刻返回 NO_PREROLL。

**② 为什么插件检查在 `NULL → READY` 而不是 `constructed`**

```c
/* gstwebrtcbin.c:8038-8042 */
case GST_STATE_CHANGE_NULL_TO_READY:{
    if (!_have_nice_elements (webrtc) || !_have_dtls_elements (webrtc))
      return GST_STATE_CHANGE_FAILURE;
```

原因：

| 时机 | 问题 |
|---|---|
| `constructed` 时检查 | 应用还没注册插件路径（可能后面才 `gst_registry_scan_path`）|
| `NULL → READY` 时检查 | ✅ 此时插件注册表已最终确定，检查才准确 |

⚠️ **排障意义**：
「`gst_element_factory_make("webrtcbin")` 成功了，但 `set_state(READY)` 失败」
⇒ 就是这里返回 FAILURE ⇒ 缺 `libgstnice.so` 或 `libgstdtls.so`。

★ 而 `_have_sctp_elements` **不在这个检查里** ——
因为它不是必需的（不做 DataChannel 就不需要）。

**插件检查的实现方式**：

```c
/* gstwebrtcbin.c:146-171 */
feature = gst_registry_lookup_feature (gst_registry_get (), "nicesrc");
if (feature) {
    gst_object_unref (feature);
} else {
    GST_ELEMENT_ERROR (webrtc, CORE, MISSING_PLUGIN, NULL,
        ("%s", "libnice elements are not available"));
    return FALSE;
}
```

★ 注意它查的是**元素名**（`nicesrc`）而不是**库名**（`libgstnice.so`）——
因为插件可能被静态编译进来，查元素更可靠。

⚠️ 每个 `lookup_feature` 都要 `unref` —— 忘了会泄漏（这是 GStreamer 的引用计数惯例）。

**与线程模型的对应关系**（连着模块 2 一起看）：

```
NULL → READY   : _start_thread()   ← pc 线程诞生
READY → NULL   : _stop_thread()    ← pc 线程死亡（阻塞等）
```

⇒ **pc 线程的生命周期 = 元素处于 READY 或以上**。

★★ 这解释了一个重要事实：

```
只要元素在 READY 以上状态，pc 线程就在跑
⇒ 即使没有会话、没有浏览器，它也在空转（但几乎不占 CPU，因为 loop 在等事件）
```

## 22.3 该看哪段代码

| 顺序 | 位置 | 看什么 |
|---|---|---|
| **1** | `gstwebrtcbin.c:8024-8075` | ★★★ `gst_webrtc_bin_change_state`（52 行）：**整个状态机，一次看完** |
| **2** | `gstwebrtcbin.c:146-171` | ★★ `_have_nice_elements`：查插件的方式（其余两个同构）|
| **3** | `gstwebrtcbin.c:172-197` | `_have_sctp_elements` |
| **4** | `gstwebrtcbin.c:198-223` | `_have_dtls_elements` |
| **5** | `gstwebrtcbin.c:8537-8553` | `constructed`：对比「这里做了什么、没做什么」|
| **6** | `gstwebrtcbin.c:8560-8645` | `dispose` / `finalize`：资源释放顺序（★ 与创建相反）|

★ 第 1 条只有 52 行，是**整个文档里性价比最高的一段** ——
它一次性讲清了线程何时起停、插件何时检查、预滚为什么特殊。

★ 第 6 条值得看的原因：`dispose` 里释放东西的顺序错了会 use-after-free，
而这段代码示范了「先断引用，再释放」。

---

# 附录 A 依赖的外部模块

webrtcbin 是"编排者"，真正的协议实现在**别的插件**里：

## A.1 关键依赖清单

| 依赖 | 插件库 | 源码位置 | 干什么 |
|---|---|---|---|
| **libnice** | `libgstnice.so` | `libnice-0.1.21/gst/` | ICE 实现、UDP socket |
| **dtls** | `libgstdtls.so` | `gst-plugins-bad/ext/dtls/` | DTLS 握手 + `dtlssrtpenc/dec` |
| **srtp** | `libgstsrtp.so` | `gst-plugins-bad/ext/srtp/` | SRTP 加解密（→ libsrtp2）|
| **rtpbin** | `libgstrtpmanager.so` | `gst-plugins-good/gst/rtpmanager/` | RTP 会话管理 |
| **sctp** | `libgstsctp.so` | `gst-plugins-bad/ext/sctp/` | DataChannel 底层 |

## A.2 rtpmanager 里的关键文件

**位置**：`/home/oysh/sdk-src-gst/gst-plugins-good-1.24.13/gst/rtpmanager/`

| 文件 | 行数 | 作用 |
|---|---|---|
| **`gstrtpbin.c`** | ~2900 | ★ rtpbin 本体（webrtcbin 的"下属"）|
| `gstrtpsession.c` | ~4500 | RTP 会话核心、SR/RR 生成 |
| `rtpsession.c` | ~4400 | 会话实现（`session_start_rtcp` 在 3828 行）|
| **`gstrtpjitterbuffer.c`** | ~4600 | ★ 抖动缓冲 + NACK 生成 |
| **`gstrtprtxsend.c`** | ~1200 | ★ RTX 重传发送 |
| `gstrtprtxreceive.c` | ~800 | RTX 接收（还原原始流）|
| `gstrtprtxqueue.c` | ~500 | 重传请求队列 |
| **`rtptwcc.c`** | 1147 | ★ TWCC 收发（**没有 GCC**）|
| `rtpstats.c` | ~800 | 统计计算 |
| `gstrtphdrext-twcc.c` | 230 | TWCC 头扩展读写 |
| `gstrtphdrext-repairedstreamid.c` | ~200 | RTX 流 ID 扩展 |
| `gstrtpst2022-1-fecenc/dec.c` | — | ST2022-1 FEC |
| `gstrtpfunnel.c` | ~400 | ★ BUNDLE 的 funnel |

## A.3 FEC/RTX 元素在哪

| 元素 | 源码 | 角色 |
|---|---|---|
| `rtpulpfecenc/dec` | `gst-plugins-good/gst/rtp/gstrtpulpfec*.c` | ULP FEC |
| `rtpredenc/dec` | `gst-plugins-good/gst/rtp/gstrtpredenc.c` | RED 封装 |
| `rtprtxsend/receive` | `gst-plugins-good/gst/rtpmanager/` | RTX |

## A.4 一句话总结依赖关系

```
webrtcbin（编排者，9261 行）
    │
    ├─► libnice        ← ICE / UDP socket（我们看不到 RTCP 就是因为它）
    ├─► gstdtls        ← DTLS + dtlssrtpenc/dec
    │      └─► libsrtp2
    ├─► rtpmanager     ← rtpbin / jitterbuffer / rtpsession / rtprtx*
    └─► gstsctp        ← DataChannel
```

★ **想真正搞懂 WebRTC 在这个栈上怎么跑，光看 `ext/webrtc/` 不够** ——
至少要能把 `gstrtpbin.c` 和 `gstrtpsession.c` 看懂主流程。

---

# 附录 B 推荐阅读顺序

## B.1 三条路线，按你的目的选

### 路线 1：**只想搞懂"我的数据怎么发出去的"**（1 天）

```
① gstwebrtcbin.h 全文                      ← 30 min，先建立对象概念
② transportstream.h 全文                    ← 20 min，理解"一条 m-line 的资源"
③ gstwebrtcbin.c:5250-5275（拓扑图）        ← 10 min，看 ASCII 图
④ gstwebrtcbin.c:5230-5344（input stream）  ← 40 min
⑤ gstwebrtcbin.c:5345-5392（output stream） ← 20 min
⑥ transportsendbin.c 文件头 + constructed   ← 30 min
⑦ transportreceivebin.c 文件头 + constructed← 30 min
───
产出：能画出完整的媒体数据流图
```

### 路线 2：**要改协商逻辑 / 排查连不上**（2~3 天）

```
① 路线 1 全部
② webrtcsdp.c:278-362（validate_sdp）       ← 1 h
③ webrtcsdp.c:460-663（方向/setup 交集）     ← 1 h，纯算法，很值得
④ gstwebrtcbin.c:3404-3717（单条 m-line 生成）← 2 h
⑤ gstwebrtcbin.c:4370-4851（create_answer） ← 4 h，最难，分三次读
⑥ gstwebrtcbin.c:6420-6815（set_description）← 4 h，最核心
⑦ gstwebrtcbin.c:5699-5946（transceiver from sdp）← 2 h
───
产出：能自己写一个 SDP 生成器（脱离 GStreamer）
```

### 路线 3：**要做运维/排障/统计**（半天）

```
① gstwebrtcbin.c:1103-1164（线程模型）      ← 30 min，★★★★ 最重要
② gstwebrtcbin.c:1444-1605（connection-state 聚合）← 1 h
③ gstwebrtcstats.c:109-209（rb-exthighestseq）← 1 h
④ gstwebrtcbin.c:7073-7111（get_stats）      ← 30 min
⑤ gstwebrtcbin.c:7971-8023（_create_rtpbin） ← 30 min
⑥ gstrtpjitterbuffer.c 文件头（rtx 参数说明）  ← 30 min
───
产出：能解释"为什么状态是 CONNECTED 但人已走"
```

## B.2 全局推荐顺序（如果没明确目的）

| 阶段 | 读什么 | 目标 | 时间 |
|---|---|---|---|
| **1** | `gstwebrtcbin.h` 全文 | 五个核心对象 | 30 min |
| **2** | `transportstream.h` 全文 | 一条 m-line 的资源 | 20 min |
| **3** | `utils.c` 全文 | 小工具（顺便熟悉代码风格）| 40 min |
| **4** | 模块 2（线程模型）| ★★★ **最关键的一章** | 40 min |
| **5** | 模块 12（管道搭建）| 数据流拓扑 | 2 h |
| **6** | 模块 9 / 10（两个 bin）| 加密链 | 1 h |
| **7** | 模块 11（rtpbin 集成）| 谁在做什么 | 2 h |
| **8** | 模块 6（生成 SDP）| 输出侧 | 4 h |
| **9** | 模块 7（设置描述）| 输入侧 / 核心 | 4 h |
| **10** | 模块 13（状态聚合）| 为什么状态看不出来 | 1.5 h |
| **11** | 模块 15（统计）| 排障数据从哪来 | 1.5 h |
| **12** | 其余模块 | 按需 | — |

★ **总计约 20 小时**可以通读完有价值的部分。

## B.3 不要做的事情

| ❌ 不要 | 原因 |
|---|---|
| 从 `gstwebrtcbin.c` 第 1 行顺序读 | 前 600 行全是 GObject 样板，会劝退 |
| 通读 `class_init`（1300 行）| 当作字典查，不要读 |
| 一开始就读 `_create_answer_task`（482 行）| 没有前置概念会完全迷失 |
| 读 DataChannel 相关（如果你不做它）| 与本项目无关，1200+ 行 |
| 读 TOS 相关（如果你不设 TOS）| 200 行，与本项目无关 |

## B.4 读代码的四个自问

每读一段之前，问自己：

```
① 这段跑在哪个线程上？
     应用线程 / pc 线程 / GMainLoop 线程 / streaming 线程
     
② 这段操作的是控制面还是数据面？
     控制面改状态；数据面搬 buffer
     
③ 这段是"事件驱动"还是"主动调用"？
     回调入口 vs 应用 API
     
④ 这段改了哪几个核心对象？
     transceiver / TransportStream / rtpbin session
```

★ **第 ① 条最重要** —— 本项目所有跨线程问题（含问题 #25）
都源于没分清这一点。

---

# 附录 C 关键概念对照表

## C.1 W3C / GStreamer / 本项目 三方术语

| W3C 概念 | GStreamer 实现 | 本项目对应 |
|---|---|---|
| `RTCPeerConnection` | `webrtcbin` 元素 | 一个 `wrtc_session_t` |
| `RTCRtpTransceiver` | `WebRTCTransceiver` | 一个 m-line |
| `RTCRtpSender` | `GstWebRTCRTPSender` | 我们的 `rtph264pay` / `rtpopuspay` |
| `RTCRtpReceiver` | `GstWebRTCRTPReceiver` | 我们的 `rtph264depay` / `rtpopusdepay` |
| `RTCIceTransport` | `GstWebRTCICETransport` | libnice 内部 |
| `RTCDtlsTransport` | `GstWebRTCDTLSTransport` | `dtlssrtpenc/dec` 内部 |
| `RTCSctpTransport` | `WebRTCSCTPTransport` | 未使用 |
| `RTCIceCandidate` | candidate 字符串 | SDP 里的 `a=candidate` |
| `RTCPeerConnection.connectionState` | `connection-state` 属性 | ★ 看门狗用的判据 |
| `RTCPeerConnection.signalingState` | `signaling-state` 属性 | — |
| `RTCRtpTransceiver.direction` | `direction` 属性 | SDP 的 `a=sendrecv` |

## C.2 SDP 关键字对照

| SDP 属性 | 什么意思 | 在本模块哪里处理 |
|---|---|---|
| `m=<kind> <port> <proto> <pt...>` | 一条媒体行 | `sdp_media_from_transceiver` |
| `a=mid:<id>` | m-line 标识（bundle 用）| `_update_transceivers_from_sdp` |
| `a=rtpmap:<pt> <enc>/<rate>` | PT → 编码 | `_update_transport_ptmap_from_media` |
| `a=fmtp:<pt> ...` | 编码参数 | 同上 |
| `a=rtcp-fb:<pt> nack pli` | 支持的反馈类型 | `_pick_rtx_payload_types` |
| `a=ssrc:<ssrc> cname:...` | SSRC 声明 | `_media_add_ssrcs` |
| `a=ssrc-group:FID <a> <b>` | RTX 组 | `_media_add_rtx_ssrc_group` |
| `a=ice-ufrag` / `a=ice-pwd` | ICE 凭据 | `_add_ice_candidate_to_sdp` |
| `a=fingerprint:sha-256 ...` | 证书指纹 | `_add_fingerprint_to_media` |
| `a=setup:actpass` | DTLS 角色 | `_get_final_setup` |
| `a=group:BUNDLE <mids...>` | BUNDLE 组 | `_parse_bundle` |
| `a=candidate:...` | ICE 候选 | `_add_ice_candidate_to_sdp` |
| `a=extmap:<id> <uri>` | RTP 头扩展 | `_parse_extmap` |
| `a=rid:` / `a=simulcast:` | 多档流 | ⚠️ 只解析，不做转发 |

## C.3 信号 vs 属性（容易混）

| 类型 | 名字 | 方向 | 类比 |
|---|---|---|---|
| **信号** | `create-offer` | 应用 → webrtcbin | 调函数 |
| **信号** | `on-negotiation-needed` | webrtcbin → 应用 | 回调 |
| **信号** | `on-ice-candidate` | webrtcbin → 应用 | 回调 |
| **信号** | `pad-added` | webrtcbin → 应用 | 回调 |
| **属性** | `local-description` | 双向 | 变量 |
| **属性** | `connection-state` | 只读 | 状态栏 |
| **属性** | `latency` | 双向 | 配置项 |

★ **规律**：**动词开头的是信号**（create / set / add / get），
**名词的是属性**（local-description / latency）。

## C.4 四个状态机

| 状态机 | 取值 | 谁驱动 |
|---|---|---|
| `signaling-state` | stable / have-local-offer / have-remote-offer | 应用的 set-description 调用 |
| `ice-gathering-state` | new / gathering / complete | libnice |
| `ice-connection-state` | new / checking / connected / completed / failed / disconnected / closed | libnice |
| `connection-state` | new / connecting / connected / disconnected / failed / closed | ★ **聚合 ICE + DTLS** |

★★ **注意 `ice-connection-state` 和 `connection-state` 是两个不同的东西** ——
前者只看 ICE，后者是 ICE + DTLS 的综合。

---

# 附录 D 全局数据结构地图

## D.1 三层对象树

```
GstWebRTCBin
│
├─ 状态（4 个枚举）
│   ├─ signaling_state
│   ├─ ice_gathering_state
│   ├─ ice_connection_state
│   └─ peer_connection_state          ← ★ 对外叫 connection-state
│
├─ 描述（4 份 SDP）
│   ├─ current_local_description
│   ├─ pending_local_description
│   ├─ current_remote_description
│   └─ pending_remote_description
│
├─ 元素
│   ├─ rtpbin                         ← 所有 session 共用
│   └─ rtpfunnel                      ← BUNDLE 时用
│
└─ priv（GstWebRTCBinPrivate）
    │
    ├─ transceivers: GPtrArray         → WebRTCTransceiver × N
    │                                     ├─ parent (GstWebRTCRTPTransceiver)
    │                                     │    ├─ mid / direction / kind
    │                                     │    ├─ sender / receiver
    │                                     │    └─ codec-preferences
    │                                     ├─ stream → TransportStream
    │                                     ├─ do_nack / fec_type
    │                                     ├─ last_retrieved_caps
    │                                     ├─ ulpfecenc / ulpfecdec / redenc
    │                                     └─ tos_event
    │
    ├─ transports: GPtrArray           → TransportStream × N
    │                                     ├─ session_id
    │                                     ├─ ptmap[]   (PtMapItem)
    │                                     ├─ ssrcmap[] (SsrcMapItem)
    │                                     ├─ send_bin → TransportSendBin
    │                                     ├─ receive_bin → TransportReceiveBin
    │                                     ├─ stream → GstWebRTCICEStream
    │                                     ├─ transport → GstWebRTCDTLSTransport
    │                                     └─ rtxsend / rtxreceive / reddec / fecdecs
    │
    ├─ ice: GstWebRTCICE               ← ICE 代理（libnice 的封装）
    ├─ ice_stream_map: GArray          → IceStreamItem（session_id ↔ stream）
    │
    ├─ data_channels: GPtrArray        → WebRTCDataChannel × N
    ├─ pending_data_channels: GPtrArray
    ├─ sctp_transport: WebRTCSCTPTransport
    │
    ├─ 线程相关
    │   ├─ main_context: GMainContext  ← ★ 自建
    │   ├─ loop: GMainLoop             ← ★ 自建
    │   ├─ thread: GThread             ← ★ pc 线程
    │   ├─ pc_lock: GMutex
    │   └─ pc_cond: GCond
    │
    ├─ pending_pads: GList             ← 还没关联到 m-line 的 pad
    ├─ pending_sink_transceivers: GList
    ├─ pending_remote_ice_candidates: GArray
    ├─ pending_local_ice_candidates: GArray
    │
    └─ 配置
        ├─ bundle: gboolean
        ├─ bundle_policy
        ├─ ice_transport_policy
        ├─ jb_latency: guint           ← ★ 默认 200ms
        ├─ media_counter / offer_count
        └─ max_sink_pad_serial / src_pad_counter
```

## D.2 Pad 与对象的关联

```
GstWebRTCBinPad
├─ parent: GstGhostPad
├─ trans: GstWebRTCRTPTransceiver    ← ★ 单向指针（pad → trans）
├─ received_caps: GstCaps            ← 这个 pad 收/发的编码
├─ msid: char*                       ← 媒体流标识
└─ block_id: gulong                  ← pad block 的 id

反查（trans → pad）：
    _find_pad_for_mline()       ← 靠 m-line 下标
    _find_pad_for_transceiver() ← 靠 transceiver 指针
    两者都是遍历，因为只有单向指针
```

## D.3 数据流经的所有元素（发送方向）

```
应用 appsrc
    ↓
webrtcbin.sink_%u
    ↓
clocksync                  ← 时间戳对齐
    ↓
[FEC 编码器（可选）]        ← ulpfecenc + redenc
    ↓
[rtpfunnel（BUNDLE 时）]   ← 多条 m-line 汇流
    ↓
rtpbin.send_rtp_sink_%u
    ↓
rtpsession                 ← 加 RTP 头、算 SR
    ↓
[rtprtxsend（可选）]        ← 重传缓存
    ↓
transport_send_%u
    ↓
dtlssrtpenc                ← ★ SRTP 加密
    ↓
nicesink                   ← ★ UDP socket（libnice）
    ↓
网络
```

## D.4 数据流经的所有元素（接收方向）

```
网络
    ↓
nicesrc                    ← ★ UDP socket（libnice）
    ↓
capsfilter                ← 只接受 application/x-dtls
    ↓
queue                     ← ★ 解耦网络线程与解密线程
    ↓
dtlssrtpdec               ← ★ DTLS 解密 + 分流
    ├─ rtp_src ──► rtpbin.recv_rtp_sink_%u
    │                  ↓
    │              [rtprtxreceive]   ← 解 RTX
    │                  ↓
    │              [rtpreddec]       ← 解 RED
    │                  ↓
    │              rtpjitterbuffer   ← ★ 抖动缓冲 + NACK 生成
    │                  ↓
    │              recv_rtp_src_%u_%u_%u
    │                  ↓
    │              webrtcbin.src_%u（动态创建）
    │                  ↓
    │              应用（rtph264depay → 解码）
    │
    ├─ rtcp_src ─► rtpbin.recv_rtcp_sink_%u
    │                  ↓
    │              rtpsession            ← 解析 RR / PLI / NACK
    │                  ↓
    │              （webrtcbin 的内部处理）
    │
    └─ data_src ─► sctpdec → DataChannel
```

★★ **注意 `dtlssrtpdec` 的位置** —— 它是**唯一的解密点**。
在它之前，收进来的包全是加密的。

> 这就是为什么我们的应用层**看不到 RTCP 明文**，
> 也是问题 #25 只能用 `get-stats` 而没法自己解包的根本原因。

---

**文档完**

> **维护提示**：所有行号基于 gst-plugins-bad **1.24.13**。
> SDK 升级后行号会漂移，请按**函数名**搜索。
>
> **建议**：边读边在 `gstwebrtcbin.c` 里加书签
> （VS Code 用 `Ctrl+Shift+P` → `Bookmarks: Toggle`），
> 或者直接用 `Ctrl+F` 搜本文档给的函数名。
