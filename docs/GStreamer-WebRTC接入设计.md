# GStreamer webrtcbin 接入设计（双向音频视频监控）

- **日期**：2026-10-09
- **状态**：📝 设计方案（**尚未实施**）
- **前置**：手写 WebRTC 自研栈已归档，见 `app/archive/handwritten-webrtc/`

> **标注约定**
> - ✅ **已核实** —— 本次用命令实测过（板子 / 本地源码 / 网络）
> - ⚠️ **待验证** —— 设计假设，**动手前必须先验证**，不要当成结论
> - ★ 设计理由（换实现也应成立的部分）

---

## 0. 背景与目标

### 目标（用户原话）

> 「先实现一个相对可靠的支持**双向音频通话**的视频监控」

关键词是 **相对可靠** —— 不追求极致性能，要求**能稳定工作**。

### 为什么不用 libwebrtc（✅ 已核实）

| 途径 | 结果 |
|---|---|
| `webrtc-sdk/webrtc` / `shiguredo/webrtc-build` | ❌ 无预编译 release |
| `aisouard/libwebrtc` | ⚠️ 2017 年，仅 x64，无 aarch64 |
| `DEPS` 里 47 个依赖 | ❌ 全在 `chromium.googlesource.com`，**实测不可达** |
| gitee 镜像 | ⚠️ 缺 `libyuv`（视频必备）、`libvpx`、`depot_tools` |
| 构建工具 | ❌ 无 `gn` / `gclient` / `autoninja` |

⇒ **不是"难"，是物理上拿不到代码。**

### 为什么 GStreamer 可行（✅ 全部实测）

| 项 | 状态 | 证据 |
|---|---|---|
| GStreamer recipes | ✅ | `sources/poky/meta/recipes-multimedia/gstreamer/`（含 plugins-bad） |
| 源码下载 | ✅ | `gstreamer.freedesktop.org` 返回 **200** |
| `libnice`（ICE 依赖） | ✅ | `meta-oe/recipes-support/libnice/libnice_0.1.22.bb`，meta-oe **已在 bblayers** |
| libsrtp / libopus / openssl | ✅ | 项目已有 |
| 板子有 playback PCM | ✅ | `pcmC0D0p`（**双向音频硬件通路存在**） |
| 板子上有 GStreamer | ❌ | **完全没有**（需 Yocto 重建镜像） |

### ⚠️ 一个必须纠正的误判（我犯过）

我曾据 `rootfs_analyze/` 断言「板子已预装 GStreamer WebRTC」—— **错的**。

| | `rootfs_analyze/` | 板子实际 |
|---|---|---|
| 身份 | ALIENTEK **出厂** rootfs | **Yocto 自建** rootfs |
| 发行版 | buildroot | **Poky 5.0.14** |
| GStreamer | ✅ 全套 | ❌ 无 |

★ **教训：判断板子能力必须问板子本身**（`adb shell which gst-inspect-1.0`），
  不能看某个 rootfs 副本就下结论。**它们是完全不同的两套东西。**

---

## 1. 总体架构

### 1.1 核心原则：**加一条并行分支，不动现有链路**

```
                                    ┌──────────────────────────────────┐
   V4L2 采集                        │  现有链路（保持不动）              │
      │                             │                                  │
      ↓                             │                                  │
  frame_fanout ──┬──→ 主编码通道 ──→ stream_queue ──┬──→ RTSP server   │
                 │    (固定码率)                     └──→ 常录 / 事件录 │
                 │                                                  │
                 └──→ 子编码通道 ──→ stream_queue ──→ ★ 新增：WebRTC  │
                      (受控码率)         │                            │
                                        └─ ★ 新增：GStreamer 桥接      │
                                    └──────────────────────────────────┘

   ALSA 采集 ─→ [AEC 参考抵消] ─→ SpeexDSP NS ─→ Opus 编码
                    ↑                              │
                    │                              ↓
                    │                    ★ 新增：GStreamer 音频发送
                    │
   ★ 新增：ALSA 播放 ←── [参考信号 tee] ←── ★ 新增：Opus 解码 ←── webrtcbin
```

**为什么不动现有链路：**
- RTSP + 录像 + 事件录像 + 侦测**当前工作正常** —— 这是产品的核心职责
- WebRTC 是**额外能力**，失败不能让核心功能受损
- ★ 归档时的剥离经验：WebRTC 接线集中在 `pipeline_setup_*` / `start` / `stop` / `destroy`
  四处，**新增时应严格限定在这四处**，不要动编码/分发/录像逻辑

### 1.2 ★ 复用子编码通道（关键设计，理由不变）

子编码通道（`st_chan_sub` / `--sub-encode`）**必须**给 WebRTC 用，不能共用主通道：

| 通道 | 码率 | 消费者 |
|---|---|---|
| 主通道 | **固定** | RTSP + 录像 + 事件录像 |
| 子通道 | **受拥塞控制调整** | WebRTC |

★ 理由：拥塞控制会**主动降码率**。若它与录像共用编码器，
一拥塞录像画质就崩 —— 这是`「网络拥塞不影响录像画质」`的实现点。

★ 这个设计**与 WebRTC 实现无关**，换 GStreamer 依然成立
（所以归档时我刻意保留了它）。

### 1.3 ★ 不让 GStreamer 接管采集/编码

```
✅ 正确：我们的 MPP 编码器 → appsrc → GStreamer（只做 RTP/SRTP/DTLS/ICE）
❌ 错误：v4l2src → GStreamer 编码 → ...
```

⚠️ **理由**：`v4l2src` 不会初始化 RKAIQ ⇒ **ISP 3A 不跑** ⇒ 画面劣化甚至全黑。
（这是归档前已确认的结论。）

★ 同理，`appsrc` 的 caps 必须给 **`stream-format=byte-stream, alignment=au`** ——
我们的 `video_encoder.c` 已按 **AU 边界**切帧，正好对上；
写成 `nal` 会解不出画面。（此结论来自归档前的实践，仍适用。）

---

## 2. GStreamer 管道设计

### 2.1 视频发送（设备 → 浏览器）

```
appsrc name=vsrc is-live=true format=time do-timestamp=true
       caps=video/x-h264,stream-format=byte-stream,alignment=au,profile=high
  ! h264parse config-interval=-1
  ! rtph264pay pt=96 aggregate-mode=zero-latency config-interval=-1
  ! application/x-rtp,media=video,encoding-name=H264,payload=96
  ! webrtcbin.
```

| 元素/属性 | 为什么 |
|---|---|
| `is-live=true` | 实时流；不设会让 pipeline 试图"尽快跑完" |
| `do-timestamp=true` | 由 appsrc 按到达时刻打时间戳 |
| `h264parse config-interval=-1` | **每个 IDR 前重发 SPS/PPS** —— 新客户端接入才能立刻解码 |
| `rtph264pay aggregate-mode=zero-latency` | 不攒包，降低延迟（默认 aggregate 会等完整 AU） |
| `pt=96` | H.264 动态 payload type（与 SDP 一致） |

⚠️ **待验证**：`config-interval=-1` 与 `aggregate-mode=zero-latency` 的交互 ——
后者可能影响 SPS/PPS 的重发时机。**应先跑通再调**。

### 2.2 音频发送（设备 → 浏览器）

```
appsrc name=asrc is-live=true format=time do-timestamp=true
       caps=audio/x-opus,rate=48000,channels=1
  ! rtpopuspay pt=111
  ! application/x-rtp,media=audio,encoding-name=OPUS,payload=111
  ! webrtcbin.
```

★ **复用现有的 Opus 编码器**（`lib/codec/audio/opus_encoder.c`）——
不需要让 GStreamer 做 opusenc，避免"两处编码参数不一致"。

⚠️ **待验证**：`rtpopuspay` 是 packetizer，输入应为 **Opus 帧**（不带头）。
我们现有 `rtp_opus.c` 是自己封装的 —— **需要改为喂裸 Opus 帧给 appsrc**，
或评估「继续用我们的 `rtp_opus.c`，把结果交给 `appsrc caps=application/x-rtp`」。
⇒ **这是一个需要实验确定的点**（两者都可，后者能复用已验证代码）。

### 2.3 音频接收（浏览器 → 设备）★ 双向的关键

```
webrtcbin. → (pad-added, audio src pad)
  ! rtpopusdepay
  ! opusdec
  ! audioconvert
  ! audioresample
  ! appsink name=aplay sync=false emit-signals=true
```

**为什么用 `appsink` 而不是直接 `alsasink`：**

★ **因为要做回声消除（AEC）。** AEC 需要"送去喇叭的信号"作**参考**，
   若直接接 `alsasink`，参考信号就落在 GStreamer 内部，我们拿不到。

⇒ 取到 PCM 后交给我们自己的模块：
```
appsink → [audio_playback 模块]
              ├→ AEC 参考信号（供采集侧抵消）
              └→ ALSA playback (hw:0,0)
```

⚠️ **待验证**：`sync=false` vs `sync=true`。默认 `sync=true` 会按时间戳对齐时钟，
   而"我们的采集时钟"与"浏览器时钟"**必然漂移** ⇒ 需要策略处理。
   见 §5.3「时钟漂移」。

### 2.4 完整的会话建立流程

```
浏览器                          设备 (cam_media)
  │                                │
  ├─ GET /  ──────────────────────→│  返回 index.html
  │                                │
  ├─ POST /api/offer {sdp} ───────→│  ★ 1. webrtcbin set-remote-description(offer)
  │                                │    2. 建/设 transceiver 方向
  │                                │    3. create-answer
  │  ←────────── {sdp: answer} ────┤
  │                                │
  │  ←──── ICE (STUN binding) ────→│  4. 双向连通性检查
  │                                │
  │  ←──── DTLS 握手 ──────────────→│  5. 证书交换（指纹已在 SDP）
  │                                │
  │  ←════ SRTP 加密媒体 ═══════════│  6. 音视频开始流动
  │                                │
  ├─ POST /api/candidate ─────────→│  7. trickle ICE（可选）
```

⚠️ **待验证的关键点 —— 谁发起 offer**

| 方案 | 优点 | 缺点 |
|---|---|---|
| **浏览器发起**（上图） | HTTP POST 一问一答，**与现有页面兼容** | 设备侧要按 offer 的 m-line **动态接线** |
| 设备发起 | pipeline 结构在编译期就确定，接线简单 | 浏览器需轮询/WebSocket 才能拿到 offer |

⇒ **推荐浏览器发起**（复用现有前端与"POST offer → 返回 answer"模型）。

⚠️ 但要注意 **m-line 顺序**：归档前的 SDP 记录显示浏览器**先加 audio 再加 video**
⇒ `m=audio` 是第 0 个、`m=video` 是第 1 个。
**设备侧不能假设这个顺序** —— 应从 transceiver 的 caps/codec 判断，而不是按下标硬编码。

### 2.5 传输层元素（webrtcbin 内部自动处理）

`webrtcbin` 内部会自动接上：
```
ICE (libnice) → DTLS (openssl) → SRTP (libsrtp) → RTP
```
⇒ 我们**不需要**自己写 STUN/DTLS/SRTP/SDP —— 这正是选它的价值。

⚠️ **待验证**：`webrtcbin` 的属性需要在代码里设置：
| 属性 | 值 | 说明 |
|---|---|---|
| `stun-server` | 局域网可不设 | 若做公网需要 STUN/TURN |
| `bundle-policy` | `max-bundle` | 音视频共用一个传输通道（**与浏览器协商一致**） |
| `latency` | 0（默认） | jitterbuffer 延迟 |

---

## 3. 双向音频与回声消除（★ 本设计最难的部分）

### 3.1 回声路径在设备本地 —— 浏览器帮不上

```
设备喇叭 ──→ 设备麦克风 ──→ (上行) ──→ 浏览器
    ↑                                        │
    └──────────── 物理回声 ──────────────────┘
```

⚠️ **浏览器的 AEC 抵消不了它** —— 因为浏览器**从没播放过**这段声音
（那段回授信号从没经过浏览器）。**参考信号在设备这边。**

★ 这点与 WebRTC 实现无关，**换 GStreamer 也一样**。

### 3.2 信号链（顺序不能错）

```
【采集侧】
  ALSA capture → 去直流/预加重 → ★ AEC（用参考信号抵消）
              → SpeexDSP NS（降噪）→ Opus 编码 → 上行

【播放侧】
  下行 Opus 解码 → ★ 复制一份作参考 → ALSA playback
                    └────────────────→ AEC 的参考输入
```

⚠️ **AEC 必须在 NS 之前**：先抵消回声再降噪。
   反过来 NS 会把回声"加工成更接近语音的特征"，AEC 更难消。

⚠️ **参考信号要取"送去喇叭之前"的那一路**，并考虑播放缓冲引入的延迟。
   SpeexDSP 的 AEC 会自适应估计延迟，但**延迟过大就超出收敛范围**。

### 3.3 用已有的 SpeexDSP（✅ 已核实无需新依赖）

项目**已静态链接 speexdsp**（当前只用了 `speex_preprocess` 做 NS）。
同一个库里就有回声消除：

```c
SpeexEchoState *st = speex_echo_state_init(frame_size, filter_length);
speex_echo_cancellation(st, rec, play_ref, out);
```

★ **不需要新增任何依赖** —— 这是选 SpeexDSP AEC 而非
`webrtc-audio-processing` 的理由（后者是 C++ + abseil，且要加 meta-multimedia 层）。

⚠️ **待验证**：SpeexDSP AEC 的**实际消回声效果**。
   它对"喇叭音量较大 + 麦克风较近"的场景可能不够（这是它相对
   WebRTC AEC3 的已知差距）。⇒ **应先做实验评估**，若不可接受，
   再考虑 `webrtc-audio-processing`（但那会显著增加构建复杂度）。

### 3.4 阶段化策略（★ 不要一步到位）

| 阶段 | 内容 | 为什么这样切 |
|---|---|---|
| **① 半双工** | 收音频 → 解码 → 播放（**采集侧暂时静音/丢帧**） | 先验证"下行链路"通，**不引入 AEC 这个变量** |
| **② 全双工（无 AEC）** | 两侧都开 | 会听到明显回声 —— 但能验证"上下行同时工作" |
| **③ 全双工 + AEC** | 加回声消除 | **单独调**，此时链路已稳定 |

★ 这比"一次做到全双工 AEC"好得多：全双工 AEC 是**调参 + 实测**的活，
   若同时还有协议/接线问题，**根本分不清是谁的错**。

---

## 4. 需要新增的模块

### 4.1 模块清单

| 模块 | 职责 | 参考 |
|---|---|---|
| `lib/net/wrtc/wrtc_bridge.{h,c}` | GStreamer 管道生命周期 + webrtcbin 管理 | 新写 |
| `lib/net/wrtc/wrtc_http.{h,c}` | HTTP 信令（offer/answer + 静态页） | ⚠️ 可借鉴归档的 `webrtc_http.c` |
| `lib/net/wrtc/wrtc_feed.{h,c}` | 从 `stream_queue` 取帧 → `appsrc` | 新写（可参考 `rtsp_sender.c` 的取帧方式） |
| `lib/media/audio_playback.{h,c}` | **ALSA 播放**（当前项目只有采集） | 新写（ALSA API 与 `audio_capture.c` 对称） |
| `lib/media/audio_aec.{h,c}` | SpeexDSP 回声消除 | 新写（阶段③ 才需要） |

### 4.2 ★ 关于 HTTP 信令模块 —— 建议复用归档代码

归档的 `webrtc_http.c`（2174 行）里，**HTTP 服务本身是通用的**：
- HTTP 请求解析 / 响应组装
- 静态文件服务（含 Range、MIME、目录遍历防护）
- 多连接管理

**只有"WebRTC 相关 handler"需要换掉。**

⇒ **建议**：从归档里**抽取 HTTP 骨架**成独立模块
（如 `lib/net/http/http_server.{h,c}`），只保留通用部分。
理由：
- 那些 HTTP 细节（如"输出缓冲与静态文件上限脱钩"的坑，见问题记录 #17）
  **是踩出来的**，重写会再踩一遍
- ★ 与"归档是为了不再维护"不矛盾 —— 我们**取回的是通用部分，不是 WebRTC 协议栈**

⚠️ 若不抽取、直接新写，请务必回顾这两个已知坑：
- **问题 #15**：POST 大 offer 时 `ERR_CONNECTION_RESET`（未初始化栈缓冲当字符串用）
- **问题 #17**：静态文件上限与输出缓冲脱钩 → 404 / `ERR_CONTENT_LENGTH_MISMATCH`

### 4.3 与现有 pipeline 的接线点（★ 严格限定在 4 处）

按归档时剥离的位置对称加回：

| 位置 | 原（手写栈） | 新（GStreamer） |
|---|---|---|
| `media_pipeline_create` 的 ⑨ | `pipeline_setup_webrtc()` | `pipeline_setup_wrtc()` |
| `media_pipeline_start` 的 ⑤ | `webrtc_http_start()` | `wrtc_start()` |
| `media_pipeline_stop` 的 ⑥ | `webrtc_http_stop()` | `wrtc_stop()` |
| `media_pipeline_destroy` | `webrtc_http_destroy()` | `wrtc_destroy()` |

⚠️ **顺序约束（从归档保留下来，理由不变）：**
- **创建**：必须在**子通道建立之后**（它取 `st_chan_sub.pst_queue`）
- **启动**：放在**最后**（客户端一连上就要拉流，此时编码线程须已就绪）
- **停止**：必须在**各编码线程之后**（否则会话还在拉帧）
- **销毁**：在 `pst_rtsp_server` 之前、各编码通道之后

★ **容错策略（不变）**：WebRTC 启动失败**只告警，不致命** ——
   推流与录像是核心职责，不能因为 WebRTC 挂了就整体起不来。

### 4.4 ★ 复用 `media_pipeline_set_sub_bps()`，不要绕开它

这个接口的语义是：

> **非阻塞置标志位并立即返回**，真正的 `video_encoder_set_bps()`
> 由子通道编码线程在**两帧之间**执行。

★ **为什么这个语义是必须的**：若在 TWCC/RTCP 反馈线程里直接调
   `video_encoder_set_bps()`（重操作），会阻塞反馈通路，形成
   **"反馈慢 → BWE 反应慢 → 拥塞加剧"** 的恶性循环。

⇒ GStreamer 侧拿到码率建议后（`webrtcbin` 的 `get-stats` +
   或自己算），**必须走这个接口**，不要直接碰编码器。

---

## 5. 已知风险与待验证清单

### 5.1 ⚠️ 必须在写代码前验证（Yocto 阶段）

> ✅ **2026-10-09 更新：以下 1~5 项已全部验证通过**（见 §6.1），
>    且**不需要 Yocto 构建** —— 直接拷贝出厂 rootfs 的运行时即可。
>    下表的"若失败的后果"保留作记录（说明当时为何要逐项查）。

| # | 待验证项 | 结果 |
|---|---|---|
| 1 | `webrtcbin` 元素真的存在 | ✅ **可用**（1.24.13） |
| 2 | `libgstnice`/`libgstsrtp`/`libgstdtls`/`libgstsctp` | ✅ 全部可用 |
| 3 | `PACKAGECONFIG` 是否生效 | ✅ 无需（走拷贝路线） |
| 4 | `opusdec`/`rtpopuspay`/`alsasink`/`h264parse` | ✅ 全部可用 |
| 5 | 板子内存是否够 | ✅ `free` 显示 **896MB 空闲**（充裕） |

**额外发现**：
- `alsasink` 实际播放**已实测出声**（`audiotestsrc` 440Hz）⇒ 双向音频硬件通路确认可用
- 真实设计管道 `h264parse → rtph264pay → webrtcbin` **进入 PLAYING、0 错误**

★ **建议（仍然有效）**：写 C 之前，**先用 `gst-launch-1.0` 在命令行
跑通"与浏览器的真实连接"**（需要信令，所以实际是阶段 C 的一部分）。
管道分段验证已完成，剩下的未知集中在**信令与 transceiver 接线**。


### 5.2 ⚠️ 设计假设（需在实现中验证）

| # | 假设 | 风险 |
|---|---|---|
| 6 | 浏览器发起 offer、设备 create-answer 可行 | 若不可行需改为设备发起（信令要加轮询/WS） |
| 7 | 能从 transceiver 的 caps 判断 音/视频，而非依赖 m-line 下标 | 依赖下标会很脆 |
| 8 | `appsrc` 喂裸 Opus 帧给 `rtpopuspay` 可行 | 或需保留我们的 `rtp_opus.c` |
| 9 | `appsink` 拿到 PCM 后再送 ALSA 的延迟可接受 | 多一跳缓冲 |
| 10 | SpeexDSP AEC 效果够用 | 可能需换 `webrtc-audio-processing` |

### 5.3 ★ 时钟漂移（双向音频的固有问题，容易被忽略）

**问题**：采集与播放是**两个 ALSA 设备、两个时钟**。
长时间运行必然漂移（典型几十 ppm）⇒ 播放缓冲逐渐 over/under-run。

**表现**：
- `underrun` → 声音断续（咔哒）
- `overrun` → 延迟逐渐增大（回声越来越大、AEC 失配）

**对策**（按复杂度递进）：
1. **简单的**：监控缓冲水位，超阈值时**丢/补整帧**（质量略降但简单可靠）
2. **标准的**：样本级插值补偿（按水位微调重采样比）
3. **GStreamer 内建的**：`alsasink` 的 `slave-method` / `skew` 机制
   ⚠️ 但我们走 `appsink` 自己写 ALSA，**用不上** ⇒ 需自己实现

★ **建议**：阶段① 先不管漂移（短时间测试看不出来），
   但**从设计上预留**（播放缓冲的水位统计要暴露出来），
   否则长时间跑才发现时，会误以为是 AEC 的问题。

### 5.4 与其他功能的相互影响

| 风险 | 说明 | 对策 |
|---|---|---|
| CPU 占用 | 4×Cortex-A7 @1.6GHz，GStreamer 会起多个线程 | 先在阶段① 量 RSS/CPU |
| 内存 | GStreamer 运行时 + 缓冲 | 板子 `free -m` 实测 |
| 二进制/库体积 | GStreamer 全家桶较大 | 只装必需的插件包 |
| 与 MPP 编码器争抢 | 两路编码 + WebRTC | 子通道码率要设合理 |
| `/userdata` 空间 | 若走 push .so 方式 | 优先走**重建镜像**（根文件系统） |

---

## 6. 实施阶段划分

> ⚠️ 每阶段**独立可验证**，不要合并。
>
> ★★ **重大更新（2026-10-09）**：原计划"必须先重建 Yocto 镜像"**已不再是前提** ——
>    实测发现可以**直接拷贝出厂 rootfs 的 GStreamer 运行时**到 `/userdata`。
>    ⇒ **阶段 A 从"1~3 小时构建 + 烧写"变成"10 分钟拷贝"**，且零风险。
>    详见 §6.1。

| 阶段 | 内容 | 验证判据 | 状态 |
|---|---|---|---|
| **A. 部署运行时** | 拷贝 GStreamer 到 `/userdata/gst` + `LD_LIBRARY_PATH` | `gst-inspect-1.0 webrtcbin` 有输出 | ✅ **已完成并验证** |
| **B. 命令行验证** | `gst-launch-1.0` 跑通各段管道 | 各链 `EXIT=0` | ✅ **已完成并验证** |
| **C. C 集成（视频）** | HTTP 信令 + `appsrc` 喂我们的 H.264 | 浏览器看到**摄像头真实画面** | ⬜ 下一步 |
| **D. 音频发送** | 复用现有 Opus 编码 → `appsrc` | 浏览器能听到设备声音 | ⬜ |
| **E. 音频接收（半双工）** | webrtcbin → `opusdec` → appsink → **新 ALSA 播放模块** | 板子喇叭能听到浏览器声音 | ⬜ |
| **F. 全双工 + AEC** | 加 SpeexDSP AEC + 参考信号 | 无明显回声 | ⬜ |
| **G. 弱网/稳定性** | 长时间跑、限速测试、时钟漂移处理 | 不崩、不漂 | ⬜ |

### 6.1 ★★ 阶段 A 实测结果（2026-10-09）

**核心洞察**：既然出厂 rootfs 有完整的 GStreamer，而板子只是**缺少**它，
那就不必重建镜像 —— **直接拷过来**。

工具：`app/tools/deploy_gst_runtime.sh`（自动计算依赖闭包 + 推送 + 自检）

#### 可行性证据（逐项实测）

| 检查项 | 结果 |
|---|---|
| libc 类型一致 | 两边都是 **glibc + aarch64**（出厂**不是** musl） |
| **glibc 版本兼容** | 扫出厂 **713 个 .so**：只有 **3 个**要求 >GLIBC_2.39，全是 **glibc 本体**（需 2.41，**不拷**）；其余 **710 个 ≤ GLIBC_2.38**，板子 2.39 满足 |
| 是否覆盖板子已有库 | 板子上**完全没有** glib/gobject/gio/gstreamer/libnice ⇒ **纯新增** |
| 精确闭包 | **21 个插件 + 27 个系统库 ≈ 15MB**（脚本自动算） |

#### 两个必须遵守的约束

1. **绝不拷 glibc 本体**（`libc.so.6` / `libm.so.6` / `libmvec.so.1`）——
   出厂的是 2.41，板子是 2.39。★ 这类"同名库版本更高"的覆盖最隐蔽：
   加载器会报出**与真实原因无关**的符号错误。
2. **不用出厂的旧库覆盖板子更新的库** —— 实测冲突项：

   | 库 | 出厂 | 板子 | 决定 |
   |---|---|---|---|
   | `libidn2` | 0.3.8 | **0.4.0** | 用板子的 |
   | `libunistring` | 5.0.0 | **5.1.0** | 用板子的 |

   ⚠️ 反过来（旧覆盖新）会让 `cam_media` 的 `libcurl` 依赖链坏掉 ——
   而症状出现在**与 GStreamer 无关**的地方，极难排查。

#### ✅ 验证结果（全部通过）

**元素可用性（20/20）**：
```
✅ webrtcbin  ✅ nicesrc  ✅ nicesink  ✅ dtlssrtpenc  ✅ dtlssrtpdec
✅ srtpenc  ✅ srtpdec  ✅ rtph264pay  ✅ rtpopuspay  ✅ rtpopusdepay
✅ opusdec  ✅ opusenc  ✅ appsrc  ✅ appsink  ✅ audioconvert
✅ audioresample  ✅ alsasink  ✅ h264parse  ✅ queue  ✅ fakesink
```

**管道实测（各段 `EXIT=0`）**：

| 测试 | 管道 | 结果 |
|---|---|---|
| 音频发送链 | `audiotestsrc → audioconvert → audioresample → opusenc → rtpopuspay → fakesink` | ✅ |
| 音频收发环 | `... → rtpopuspay → rtpopusdepay → opusdec → audioconvert → audioresample → fakesink` | ✅ |
| **`alsasink` 实际播放** | `audiotestsrc → audioconvert → audioresample → alsasink` | ✅ **喇叭出声** |
| 视频发送链 | `filesrc(h264) → h264parse → rtph264pay → fakesink` | ✅ |
| **★ 真实设计管道** | `fdsrc → h264parse config-interval=-1 → rtph264pay pt=96 aggregate-mode=zero-latency → webrtcbin` | ✅ **进入 PLAYING，0 错误** |
| `webrtcbin` 独立运行 | `gst-launch-1.0 webrtcbin` 跑 6 秒 | ✅ 无崩溃、0 错误行 |

**内存**：`Mem total 1001MB / used 43MB / free 896MB` —— **充裕**（原担心的 4×A7 内存问题不成立）。

#### ⚠️ 两个踩到的坑（已修）

1. **`h264parse` 不在 good/base 里，在 `libgstvideoparsersbad.so`**
   ⇒ 我第一版漏了它。
   ★ 教训：GStreamer 插件按**元素名**找**不在同一处**，
     必须用 `strings <插件>.so | grep <元素名>` **反查**，不能按插件名猜。

2. **缺 `gst-plugin-scanner` 会报警告**
   `External plugin loader failed... set the GST_PLUGIN_SCANNER`
   ⇒ 缺它时会退回"进程内加载"：多数情况仍能工作，但
     （a）启动慢（b）**插件段错误会直接杀掉主进程** ——
     这对"相对可靠"的目标不利。已一并部署并设置 `GST_PLUGIN_SCANNER`。

#### ⚠️ 这是【验证用】手段，不是最终形态

项目已有"装进 rootfs"的正规做法（见 `cam-app.bb` 头部说明：
依赖解析、固件自包含、烧完即用）。确认可行后应改为 Yocto 打包 ——
**可复用 cam-app 的"预编译文件"模式**（`SRC_URI = ""` + `do_install` 拷文件）。

### 6.2 Yocto 打包（备选，已非必需）

若将来要"烧完即用"，改动如下（⚠️ 待执行）：

```conf
# build/conf/local.conf

# ① 启用 webrtc 与 srtp 插件（★ 默认【没有】这两个，只有 dtls）
PACKAGECONFIG:append:pn-gstreamer1.0-plugins-bad = " webrtc srtp"

# ② 让 gst-plugins-base 带上 alsa 与 opus（双向音频需要）
PACKAGECONFIG:append:pn-gstreamer1.0-plugins-base = " alsa opus"

# ③ 装进镜像
CORE_IMAGE_EXTRA_INSTALL += "gstreamer1.0"
CORE_IMAGE_EXTRA_INSTALL += "gstreamer1.0-plugins-base"
CORE_IMAGE_EXTRA_INSTALL += "gstreamer1.0-plugins-good"
CORE_IMAGE_EXTRA_INSTALL += "gstreamer1.0-plugins-bad"
CORE_IMAGE_EXTRA_INSTALL += "libnice"
```

⚠️ 注意 `gst-plugins-bad` 的默认 `PACKAGECONFIG` **不含 `webrtc`/`srtp`**
（已核实：默认只有 `bz2 closedcaption curl dash dtls hls openssl sbc ...`）。
**不加这一行，`webrtcbin` 根本不会被编译出来。**

⚠️ 编译我们自己的 C 代码需要 GStreamer **dev** 包（头文件 + .so 符号）。
项目已有 `sources/<pkg>/oe-workdir/packages-split/<pkg>-dev/usr/include` 的模式
⇒ **可照搬**。


---

## 7. ★ 从归档经验中带来的设计约束（务必遵守）

这些是**换实现也依然成立**的教训（详见 `docs/问题排查记录.md` 问题 #23）：

| # | 约束 | 为什么 |
|---|---|---|
| 1 | **先修"已知有效"的，再动"怀疑未验证"的** | 归档前在 BWE 算法上打了 8 个补丁，而真正的两处修复（pacer 系数、SRTP replay window）都是**配置级**问题 |
| 2 | **验证必须含"恢复"阶段** | 只测 A→B 会漏掉 B→A。协议栈的建立**和**拆除都要测 |
| 3 | **判断机制是否被验证，要问"它的反面场景触发过吗"** | "只在上限运行"的限流器、"只在畅通网络测"的重传都是伪验证 |
| 4 | **别用单点快照推断稳态行为** | 我曾据单次快照得出"超发 17%"，连续采样后实为 0.96~1.03 |
| 5 | **优化器不能逐块打补丁** | 若要调 BWE，要么整体实现，要么不动 |
| 6 | **改动前先建 git 基线** | 本次归档前建了 `5da82d8`，才有了可回退点 |
| 7 | **文档记录"被证伪的假设"** | 比记录"成功"更有价值 |
| 8 | **用户的感知是最终判据** | 指标"恢复"≠体验"恢复" |

---

## 8. 与面试武器的关系

| 武器 | 自研栈（已归档） | GStreamer 方案 |
|---|---|---|
| ① 徒手 RTSP | ✅ RTSP 仍在用（未归档） | 不变 |
| ② 弱网 GCC/NACK | ⚠️ 有实现但弱网效果不佳 | GStreamer 内建（**但可讲清"为什么自研的没做好"**） |
| ③ GB28181 | — | — |

★ **值得注意**：自研栈的**过程**（关卡 1~10 全通、19 套单测、
DTLS 三条铁律、SRTP replay window 的发现）本身就是很好的面试素材 ——
**它证明了"能深入协议栈"**，而这正是"相对可靠"的 GStreamer 方案**证明不了**的。

⇒ **归档不等于丢弃**：`archive/handwritten-webrtc/README.md` 里
保留了完整的经验教训清单，面试前值得复习。

---

## 附：本文档的核实状态

| 结论 | 状态 |
|---|---|
| 板子是 Poky 无 GStreamer | ✅ 实测（`gst-inspect-1.0: command not found`） |
| 板子有 playback PCM | ✅ 实测（`pcmC0D0p` 存在） |
| GStreamer 源码可达 | ✅ 实测（HTTP 200） |
| libnice recipe 存在且层已启用 | ✅ 实测 |
| `gst-plugins-bad` 默认不含 webrtc/srtp | ✅ 实测（recipe 内容） |
| libwebrtc 不可得 | ✅ 实测（多路径） |
| **管道元素/属性配置** | ⚠️ **待验证**（依据经验，未在板子上跑过） |
| **transceiver 接线方式** | ⚠️ **待验证** |
| **SpeexDSP AEC 效果** | ⚠️ **待验证** |
| **m-line 顺序能否可靠判断** | ⚠️ **待验证** |
