# WebRTC 自研实现 · 进度与全过程记录

> **目标**：设备端自研 WebRTC 协议栈 —— 先单向视频，再双向通话
> **原则**：**协议逻辑自己写**（SDP / ICE / SRTP封装 / RTCP / GCC），**密码学交给库**
> （OpenSSL 做 DTLS 握手，libsrtp 做 SRTP 加解密 —— 大厂也是这么做的，没人手写密码学）
> **本文档**：既是 todo 清单，也是实现全过程记录。**每完成一项就地更新，不另开文档。**

- 位置：`/home/oysh/rv1126b-ipc/docs/WebRTC自研进度.md`
- 关联：`docs/音视频学习路线.md`（知识体系）、`docs/问题排查记录.md`（排障实录）
- 代码落点：`app/lib/net/webrtc/`、`app/lib/net/srtp/`

---

## 📌 速览

### 当前阶段

```
[███████████████████████] 关卡 6 完成 ✅ 画面通（Chrome + 手机）
[███████████████████████] 关卡 7 完成 ✅ RTCP 闭环（PLI/NACK），开发机全链路验证
[███████████████████████] 关卡 8 完成 ✅ 多客户端（真机验收：Win + 手机同时正常）
                          RTCP 通道也验通了（recv_srtcp=57, rtcp_rr=57）
                          下一步：9（拥塞控制 GCC）→ 10（双向音频）
```

### 关卡进度表

| # | 关卡 | 状态 | 验收标志 | 工期估 |
|---|------|------|---------|--------|
| 0 | 探路（MediaMTX 验证可行性） | ✅ **完成** | Chrome 出画面 + 拿到 SDP 参照 | 半天 |
| 1 | **SRTP 封装** | ✅ **完成** | 单测 56 项全过（含 ROC 回绕 + 乱序）+ make 集成 | 1 天（实耗）|
| 2 | **STUN + ICE-lite** | ✅ **完成** | RFC5769 向量 + 环回自测 + Python 交叉验证 | 1 天（实耗）|
| 3 | **DTLS 1.2 握手**（最难） | ✅ **完成** | 开发机 + **板子上都**完成真实握手、导出 60B 密钥 | 1 天（实耗）|
| 4 | DTLS ↔ SRTP 对接 | ✅ **完成** | 真实握手密钥 → 独立实现能解开我们加密的包 | 1 天（实耗）|
| 5 | SDP 生成/解析 | ✅ **完成**（本地） | C 单测 **100 项**全过 + answer 字节级校验 | 半天（实耗）|
| 6 | **串联出画面** ⭐ | ✅ **完成** | **Chrome + 手机均出画面**；修复两个致命 bug（A 会话未复位 / B ICMP 杀线程）| 1 天（实耗）|
| 7 | RTCP 闭环（PLI / NACK） | ✅ **完成** | **RTCP 单测 87 项** + **SRTCP e2e 40 项** 全过 | 1 天（实耗）|
| 8 | **多客户端支持** ⭐ | ✅ **完成并验收** | **真实浏览器**：Win+手机同时正常；开发机 4 路并发端口全隔离 | 半天（实耗）|
| 9 | 拥塞控制（简化 GCC） | ⬜ 未开始 | 限带宽 → 观察码率跟随 | 4–6 天 |
| 10 | 双向音频（Opus + ALSA + AEC） | ⬜ 未开始 | 对讲可用 | 5–8 天 |

> 关卡 1–6 = **单向视频通路**；关卡 7 = **弱网恢复**；关卡 8 = **多客户端**；关卡 9 = **拥塞控制**；关卡 10 = **双向通话**。

### 风险看板

| 风险 | 影响 | 状态 | 应对 |
|---|---|---|---|
| ~~Chrome 解不了 High profile~~ | ~~要加 Baseline 子码流 +2~3 天~~ | ✅ **已排除** | 实测 Chrome 正常解码 |
| ~~CPU 无 AES 硬件指令~~ | ~~SRTP 慢 5–10 倍~~ | ✅ **已排除** | 实测板子有 `aes/pmull/sha1/sha2/crc32`；libsrtp 已编成 OpenSSL 版 |
| ~~STUN 算法写错（尤其 MI 计算范围）~~ | ~~ICE 全盘失败，症状含糊~~ | ✅ **已排除** | RFC5769 向量 + Python 独立实现**双重**验证通过 |
| **板子时钟错（2021 年）** | DTLS 证书校验失败，症状含糊 | ✅ **基本排除**（板子时钟已校正，且实测 DTLS 层不校验日期）| 见 [风险 #1](#风险-1板子时钟--dtls-证书)；最终确认在关卡 6（Chrome）|
| ~~SDP profile 声明 vs 事实不符~~ | ~~严格客户端可能拒~~ | ✅ **已排除** | 策略 A（如实声明 640028）实测 Chrome/手机都能解 |
| ~~二次连接触发 DTLS 忙等死循环~~ | ~~第一次正常，之后永久卡死 + 日志刷爆~~ | ✅ **已修复** | 四层防御（复位 + 排空 + 完整重置 + 加锁），见关卡 6 Bug A |
| ~~客户端断开 → ICMP 杀死收包线程~~ | ~~**所有**客户端同时黑屏 + 再也连不上~~ | ✅ **已修复** | 按 errno 分类 + POLLERR 处理 + 连错阈值，见关卡 6 Bug B |
| ~~DTLS 握手实现复杂度~~ | ~~5–10 天~~ | ✅ **已排除** | 实耗 1 天。用 OpenSSL，只写协议逻辑（cookie/地址绑定/重传驱动）|
| ~~DTLS↔SRTP 密钥拆分顺序搞错~~ | ~~握手成功但媒体全解不开，症状极难定位~~ | ✅ **已排除** | 单测（39 项）+ Python 独立实现**双重**验证，含真实握手密钥 |
| **板子上没有 `openssl` 命令** | 不能板内自测 | ⚠️ 已知 | 用开发机当客户端（同路由器，实测可直连）；或加 `openssl-bin` 进镜像 |
| ~~对端 SSRC 未知 → 接收会话建不起来~~ | ~~第一版只能单向（设备→浏览器）~~ | ✅ **已解决** | 关卡 5 已从 offer 的 `a=ssrc:` 解析出来，接收会话正常建立 |
| ~~RTCP 加解密总是失败（错误码 13）~~ | ~~PLI/NACK 全收不到，弱网无法恢复~~ | ✅ **已修复** | libsrtp 用 **RTCP 包自己的 sender SSRC** 查找 stream → 必须用 `ssrc_any_outbound` **独立会话**（见关卡 7）|
| ~~反馈包长度检查用错基准~~ | ~~**PLI 永远收不到，而 NACK 却正常**~~ | ✅ **已修复** | `u32_body` 不含 4 字节 RTCP 头 → 用 `RTCP_FB_BODY_MIN_BYTES`(8) 而非 12（见关卡 7）|
| ~~第二个客户端顶掉第一个~~ | ~~手机连上后 Windows 断流~~ | ✅ **已解决** | 关卡 8：每客户端独立端口（4 路并发验证通过）|
| ~~多客户端时第二个会话建 SRTP 失败~~ | ~~看起来像密钥/libsrp 问题~~ | ✅ **已修复** | `srtp_init()` 竞态 → 改 `pthread_once`（关卡 8）|
| 板子内存余量 | WebRTC 上下文 + 8×NACK 缓冲(3.2MB) | ⬜ 待测 | `free -m` |

---

## 一、决策记录（含被否定的方向）

> 保留被否定的方案，避免反复推演。

### 1.1 协议选型

| 方案 | 结论 | 理由 |
|---|---|---|
| **WebRTC** | ✅ **采用** | 唯一同时具备 ICE/DTLS/SRTP/拥塞控制的标准协议；跨公司通用 |
| GB28181 | ❌ 否 | 为**专网**设计，**无拥塞控制**（无 BWE/NACK/自适应）；NAT 靠「TCP 被动」让设备主动连平台。它解决「接入标准」≠「传输优化」，两者正交 |
| 私有 P2P（海康/大华 APP 的做法） | ❌ 否 | 大厂有资本维护私有栈；单人项目投入产出比极低，且**无标准可讲**（面试官无法验证） |

**关键认知**：大厂 APP 用私有协议、浏览器用 WebRTC。**对齐大厂要对齐架构**（单进程媒体域解耦、多协议并存、RTCP 闭环），**不是对齐协议选型**。

### 1.2 实现路线

| 方案 | 结论 | 理由 |
|---|---|---|
| GStreamer（`webrtcbin`） | ❌ 放弃 | 是 Rockchip 参考方案，非大厂做法；且**能力损失**：`webrtcbin` 内部封装 RTCP，**用不上** `video_encoder_request_idr()` / `set_bps()` 两个钩子 |
| **自研协议逻辑 + 库做密码学** | ✅ **采用** | 手写部分正好是「媒体协议」（面试能讲的核心）；DTLS 密码学交 OpenSSL |

### 1.3 客户端形态

| 方案 | 结论 | 理由 |
|---|---|---|
| 微信小程序 | ❌ 否 | 沙箱**无原始 socket**（没 TCP/UDP）、**无 `RTCPeerConnection`** → RTSP/GB28181/WebRTC 三个都连不上，必须服务器转换。且需 `live-player` 资质 + 域名备案 |
| **浏览器 / 微信内 H5** | ✅ **采用** | 浏览器原生支持 WebRTC；H5 可复用全部服务端工作 |

### 1.4 语言

**约束放开**：新增 WebRTC 模块可用 C++17，现有 C 模块不动，`extern "C"` 做边界。
（参考 `smart-camera-platform` 的 `api` 模块模式）

---

## 二、环境与实测事实

### 2.1 网络拓扑（⚠️ 不同网段）

```
开发机 ens33   192.168.37.130/24   （VMware NAT）
板子          192.168.0.158        （板子 eth0）
```

**两网段无路由** → 必须走 `adb forward`：

```bash
adb forward --remove-all
adb forward tcp:1554 tcp:554      # ★ 不能用 8554（MediaMTX 自己要占）
```

> **为什么 `adb forward` 更好**：零配置改动，USB 连接即可用；且只能转发 TCP ——
> 而 `cam_media` 的 RTSP server 本来就只支持 TCP 交织（对 UDP 回 461），**正好完全兼容**。

### 2.2 MediaMTX 探路环境

```bash
# 启动
cat > /tmp/cam.yml <<'EOF'
logLevel: info
logDestinations: [stdout]
webrtcAdditionalHosts: [192.168.37.130]
paths:
  cam:
    source: rtsp://127.0.0.1:1554/cam/main
    sourceOnDemand: yes
EOF
cd /tmp && nohup ./mediamtx /tmp/cam.yml > /tmp/mediamtx.log 2>&1 &

# 浏览器（★ 必须先开 internals，再开流）
#   chrome://webrtc-internals
#   http://192.168.37.130:8889/cam
```

**端口**：`8554` RTSP / `8889` HTTP+WebRTC 信令 / `8189` UDP ICE / `8888` HLS / `8000-8001` RTP-RTCP

### 2.3 ⭐ 码流实测参数（`video_encoder.c` 现状）

| 项 | 值 | 结论 |
|---|---|---|
| codec | H.264 | — |
| **profile** | **High (100)** | ✅ **不用改**（Chrome 实测可解） |
| level | 4.0 | — |
| 分辨率 / 帧率 | 1920×1080 @30fps | — |
| **B 帧** | **0** | ✅ 符合低延迟要求 |
| **真实 `profile-level-id`** | **`640028`** | ⭐ SDP 要写这个（不是 Chrome offer 的 `42e01f`） |

**SPS 字节推导**（`67 64 00 28`）：
```
67 ─ NAL 头（SPS）
64 ─ profile_idc  = 0x64 = 100 → High
00 ─ constraint_flags
28 ─ level_idc    = 0x28 = 40  → Level 4.0
```

**SDP 用的 Base64**（实测值，SPS 28B / PPS 6B）：
```
sprop-parameter-sets=Z2QAKKwbGqB4AiflhAAAAwAEAAADAPI8IBCoAA==,aO4xshsA
```

**码流 NAL 序列**（验证带内参数集）：
```
SPS(28) PPS(6) SEI(61) SEI(88) IDR(150333) P(11377) P(7751) ...
→ 每个 IDR 前都跟完整 SPS+PPS ✅
```

### 2.4 ⭐⭐ 浏览器实测（`webrtc-internals`）

**三个反直觉发现**：

#### 发现 1：`dtlsState=connected` 是假象
本次 DTLS 握手发生在**开发机的 MediaMTX** 上（时钟正确），**板子 2021 年时钟未参与**。
→ **不能作为"板子时间没问题"的证据**。见 [风险 #1](#风险-1板子时钟--dtls-证书)。

#### 发现 2：payload type = **108**，不是 96
```
payloadType=108
codecId=CIT01_108_level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f
```
- 现状：`rtp_h264.c:emit_packet()` **硬编码 `96u`**，`rtp_packetizer_t` **无 PT 字段**
- **必须改**：加 `uint8_t u8_payload_type`，从 SDP offer 解析，默认 96（RTSP 侧零回归）
- 注：MediaMTX 连 PT 都是**回显** offer 的（curl 写 96 就得 96）

#### 发现 3：声明的 profile 是假的，但 Chrome 照样解了
```
声明:  profile-level-id=42e01f   (Baseline 66, Level 3.1)
事实:  67 64 00 28               (High 100, Level 4.0)
结果:  framesDecoded=3666  framesDropped=0  keyFramesDecoded=123
```
机制：① Chrome 解码器**以带内 SPS 为准** ② `level-asymmetry-allowed=1`
③ 码流每个 IDR 都带 SPS+PPS → 随时能重新初始化

⚠️ **但依赖平台**：本次是 `D3D11VideoDecoder`（Windows 硬解，宽松）；
Safari / iOS / 部分 Android 硬解**可能严格按声明拒绝**。
→ 策略：**A 如实声明 `640028`（优先）→ 若 Chrome 拒 answer 则退回 B 回显**

### 2.5 📊 局域网基线（后续弱网优化对比用）

| 指标 | 基线值 | 备注 |
|---|---|---|
| 实际码率 | **4.35 Mbps** | 配 4096kbps CBR，超发正常 |
| **丢包率** | **0 / 57136 = 0%** | ⚠️ 太干净，弱网机制看不出效果 |
| **NACK / PLI** | **0 / 0** | → 必须用 `tc netem` 注丢包 |
| 网络 jitter | **4 ms** | — |
| **jitterBufferDelay** | **18.6 ms** | ⭐ 端到端延迟大头之一 |
| jitterBufferTargetDelay | 25.8 ms | Chrome 自适应目标值 |
| **解码耗时** | **0.87 ms/帧** | 硬件解码，非瓶颈 |
| FU-A 重组耗时 | 1.03 ms/帧 | 3660/3666 帧需多包重组 |
| 帧间隔抖动 | 5.07 ms stdev | 33.3ms 间隔上 ~15% |
| RTP 头开销 | 1.04% | 685KB / 65.6MB |
| 平均 RTP 包 | 1148 字节 | 接近 max_payload=1400 |
| GOP 实测 | 123 keyframes / 122 秒 | = 1 秒/GOP ✓ |

**端到端延迟分解（估算 ~80–100ms）**：
```
板子:   采集基线 32.7ms + pool/enc/send 9.64ms = 42.3ms（光子→网线）
网络:   ~1ms（LAN）
浏览器: 抖动缓冲 18.6ms + 解码 0.9ms + 合成渲染 16-33ms = ~36-53ms
```
→ 已低于 200ms 目标。**板子侧 32.7ms 是 sensor+ISP 硬件下限**，可优化空间小；
  抖动缓冲/渲染在浏览器侧，**不受你控制**。

### 2.6 ⭐ 探路中发现的既有 bug

**参数集缓存失效**：`DESCRIBE` 返回的 SDP 里 `sprop-parameter-sets=,`（空）
```
板子日志:  no keyframe in queue yet (32 frames scanned)         [rtsp_session.c:143]
          no parameter set found in queue — SDP will lack SPS/PPS [rtsp_protocol.c:413]
MediaMTX: [rtsp @ ...] Missing PPS in sprop-parameter-sets, ignoring
但编码器:  enc ... key=872      ← 关键帧明明有
```
**根因推断**：`stream_queue` 是 **32 槽滑窗**（`push()` 满时只做 `oldest_sequence++`，
不阻塞、直接覆盖）。GOP=30 帧 @30fps ≈ 1 秒，窗口也是 32 帧 ≈ 1 秒 →
**边界上 IDR 可能刚好被覆盖出窗口**。

**不影响当前功能**（每个 IDR 都带内发 SPS/PPS），但：
> ⭐ **自己实现 WebRTC 时必须避免**：SDP 的 `sprop-parameter-sets` **不能靠"扫队列碰运气"**
> → 改在 `video_encoder.c` 的 sink 回调里直接缓存（那里本来就在扫 NAL 判 IDR，顺手存 SPS/PPS 零额外成本）

---

## 三、关卡详情

### ✅ 关卡 0：探路（2026-09-19 完成）

**目标**：用 MediaMTX 验证「浏览器能否解 MPP 码流」+ 拿到 SDP 标准答案

<details>
<summary><b>已完成项</b></summary>

- [x] 确认 `cam_media` 推流正常（`adb shell ps` + `ffprobe` 验证）
- [x] 建立 `adb forward tcp:1554 → 554`
- [x] 部署 MediaMTX 并从板子拉流成功
      `[path cam] stream is available and online, 1 track (H264)`
- [x] Chrome 出画面 ✅
- [x] 拿到 answer SDP 参照全文（`/tmp/answer.sdp`）
- [x] 解析真实 `profile-level-id = 640028`
- [x] 验证无 B 帧（`has_b_frames=0`）
- [x] 记录局域网基线数据（见 §2.5）
- [x] 发现既有 bug：参数集缓存失效（见 §2.6）

</details>

**产出**：
- 结论：**High profile 可以直接用，不需要 Baseline 子码流**（原估 +2~3 天的风险解除）
- 参照 SDP：`/tmp/answer.sdp`
- 工具脚本：`/tmp/get_sdp.py`（RTSP DESCRIBE）、`/tmp/parse_sps.py`（SPS 解析）

**踩过的坑**：

| 坑 | 现象 | 解决 |
|---|---|---|
| `adb forward` 端口冲突 | `bind: address already in use` | 8554 被 MediaMTX 占用 → 改用 **1554** |
| YAML 重复 key | `mapping key "paths" already defined` | YAML 重复 key 是**硬错误**不是覆盖 → 写最小配置 |
| 下载 URL 404 | — | 不能混写 `latest` 和版本号 → `/releases/download/v1.21.0/mediamtx_v1.21.0_linux_amd64.tar.gz` |
| MediaMTX 首页 404 / `/cam` 302 | 看着像出错 | **都是正常的**（首页无索引，`/cam` 重定向到播放页） |

---

### ✅ 关卡 1：SRTP 封装（2026-09-19 完成）

**目标**：把明文 RTP 变成加密的 SRTP，**可独立单测**（不依赖 DTLS）

**为什么先做**：最独立、验证手段最硬（加密前后逐字节对比）、且能提前撞出必须现在就定的架构问题

**产出**：
- `app/lib/net/srtp/srtp_session.{h,c}` —— 对 libsrtp 的薄封装（~290 行 + 大量注释）
- `app/tools/srtp_session_test.c` —— 8 组单测，**56 项断言全过**
- `rtp_h264.h`：`RTP_MAX_PACKET_BYTES` 1412 → **1556**（预留 libsrtp 要求的 144 字节尾部）
- `app/Makefile`：接进构建（`-I`/`-L`/`-lsrtp2`/SRCS）
- Yocto recipe `layers/meta-cam/recipes-multimedia/libsrtp/libsrtp_2.5.0.bb` + 源码在 `sources/libsrtp/`

#### 知识点

**① 为什么不用 TLS 包 RTP**
```
TLS 是【连续字节流】加密 → 丢一个包，后续全乱（队头阻塞）
RTP 是【独立包】语义    → 丢一个包只影响那一帧
```
SRTP 用 **CTR 模式逐包独立加密**：每包有独立密钥流位置，丢包互不影响 + 防重放。

**② 包索引（⭐ 全关卡最关键）**

$$i = 2^{16} \times ROC + SEQ$$

| 符号 | 含义 |
|---|---|
| $SEQ$ | RTP 序列号，16 位，**报文里有** |
| $ROC$ | Rollover Counter，32 位，**❌ 报文里没有** |

**为什么需要 ROC**：SEQ 每 65536 包回绕一次。按基线 468 pkt/s：
$$\frac{65536}{468} \approx 140\ \text{秒}$$
即**每 2 分钟回绕一次**。若只用 SEQ，第 1 和第 65537 个包会**复用同一段密钥流** ——
CTR 模式下这是致命的（两次密文异或泄漏明文）。

**③ ROC 估计 —— 接收端必须"猜"**

> ✅ **第 ⓪ 步已查实：libsrtp 内部管 ROC，不用自己写**
>
> | 层 | 谁算 ROC |
> |---|---|
> | **libsrtp**（本项目采用） | **库内部**：只调 `srtp_protect(ctx, buf, &len)`，ROC 由 session 状态维护 |
> | 纯自研 AES-CTR | 需自己写（本项目不做）|
>
> **证据**（三重）：
> 1. `include/srtp.h` 的 `srtp_protect(ctx, rtp_hdr, int *len_ptr)` —— **3 参数，无 ROC 入参**
> 2. 同文件注释明说：*"out of order by less than 2^15 = 32,768 packets"* —— 这就是半空间逻辑的对外表述
> 3. 实现位置 `crypto/replay/rdbx.c:175 srtp_index_guess()` —— 与 Pion 的 `nextRolloverCount` 逻辑一致
>
> **但仍必须理解机制** —— ① 调试时要能判断"是 ROC 错了还是密钥错了"
> ② 回绕行为已用官方 `test/roc_driver` 和自写单测验证（见"验收"节）
>
> ⭐ **额外发现：libsrtp 暴露了 ROC 读写 API**（`include/srtp.h:1707`）
> ```c
> srtp_err_status_t srtp_set_stream_roc(srtp_t s, uint32_t ssrc, uint32_t roc);
> srtp_err_status_t srtp_get_stream_roc(srtp_t s, uint32_t ssrc, uint32_t *roc);
> ```
> 这让回绕验证从"靠密文能否解开间接推断"升级为**直接断言 ROC 数值**。
> `srtp_set_stream_roc` 在关卡 4（DTLS 密钥导出）也会用到 —— 需显式设定起始 ROC。

**⭐ 数据结构：ROC 与 SEQ 合并成一个 `index`**

不要分开维护 `s_l`（最大 SEQ）和 `ROC` 两个变量：

```c
typedef struct {
    uint32_t ssrc;
    int32_t  rollover_processed;   /* 是否已收到首个包 */
    uint64_t index;                /* ★ ROC<<16 | SEQ，合并存储 */
} srtp_ssrc_state_t;
```

```
index (uint64):
┌─────────────────┬─────────────────┐
│  ROC (高 16 位) │  SEQ (低 16 位) │
└─────────────────┴─────────────────┘
     index >> 16      index & 0xFFFF
```

**为什么要合并**：ROC 与 SEQ 天然构成一个整体（共同决定包索引 $i$）。分开存就要处理
"两者何时一起更新"的同步问题 —— 合并后没这个问题。

**`index` 的语义**：**已接受的最高包索引**（不是"下一个期望的"）。

**⭐ "半空间 32768" 的直觉**

16 位序列号空间是**环形**的。已收到 `SEQ=100`，又来 `SEQ=65000`，两种解释：

```
100 → 65000 向前（当作新包，回绕过）:  64900 步
100 → 65000 向后（当作旧包/重传）  :    636 步   ← 更近
```

**判据：取"距离最短"的解释。** 分界线就是半个空间：

$$\text{两个 SEQ 属同一 ROC} \iff |\text{diff}| < 32768$$

**完整逻辑**（对照 `pion/srtp/v2@v2.0.18/context.go:nextRolloverCount`，它比 RFC 原文多了乱序处理）：

```c
#define SEQ_NUM_MEDIAN  (1 << 15)          /* 32768 */
#define SEQ_NUM_MAX     (1 << 16)          /* 65536 */
#define MAX_ROC         ((1U << 32) - 1)

/* 查询：★ 无副作用！只有通过认证的包才应调用 update */
static int32_t next_rollover_count(const srtp_ssrc_state_t *s, uint16_t seq,
                                   uint32_t *guess_roc, int32_t *diff)
{
    int32_t  s32_seq   = (int32_t)seq;
    uint32_t local_roc = (uint32_t)(s->index >> 16);
    int32_t  local_seq = (int32_t)(s->index & (SEQ_NUM_MAX - 1));

    *diff      = 0;
    *guess_roc = local_roc;

    if (0 == s->rollover_processed) { return 0; }        /* 首包 */

    /* ★ 防错：ROC 还是 0 时不做 ±1 判断（否则 index 刚初始化时会误判） */
    if (s->index <= SEQ_NUM_MEDIAN) {
        *diff = s32_seq - local_seq;
        return 0;
    }

    if (local_seq < SEQ_NUM_MEDIAN) {
        if ((s32_seq - local_seq) > SEQ_NUM_MEDIAN) {
            *guess_roc = local_roc - 1;                       /* 回绕前的旧包 */
            *diff      = s32_seq - local_seq - SEQ_NUM_MAX;   /* 负数 */
        } else {
            *diff = s32_seq - local_seq;
        }
    } else {
        if ((local_seq - SEQ_NUM_MEDIAN) > s32_seq) {
            *guess_roc = local_roc + 1;                       /* 回绕后的新包 */
            *diff      = s32_seq - local_seq + SEQ_NUM_MAX;   /* 正数 */
        } else {
            *diff = s32_seq - local_seq;
        }
    }

    return (0 == *guess_roc && MAX_ROC == local_roc) ? 1 : 0;   /* overflow */
}

/* 更新：★ 只在 diff>0 时前进 —— 乱序包不让状态倒退 */
static void update_rollover_count(srtp_ssrc_state_t *s, uint16_t seq, int32_t diff)
{
    if (0 == s->rollover_processed) {
        s->index = (uint64_t)seq;                 /* 首包：ROC=0 */
        s->rollover_processed = 1;
        return;
    }
    if (diff > 0) {
        s->index += (uint64_t)diff;
    }
}
```

**⭐ 为什么"查询"与"更新"必须分开**：查询**无副作用** —— 这样只有**通过认证**的包才调
`update`。否则攻击者发一个伪造包就能把 ROC 搞乱（DoS）。

**⭐ 多 SSRC 必须隔离**：用 `map[uint32_t] srtp_ssrc_state_t`，**每个 SSRC 独立一套 ROC**。
否则将来加 RTX（独立 SSRC）时两路包的 SEQ 空间会混。

**⚠️ 症状隐蔽**：写错了大部分包正常，只在回绕附近（**每 2 分钟**）花屏几秒 ——
而你会先怀疑网络、怀疑编码器，最后才想到 ROC。

> ✅ **本项目已用单测锁死此行为**（`app/tools/srtp_session_test.c` 第 ⑤⑥ 组）：
> 发 SEQ `65534/65535/0/1/2`，逐个 `srtp_session_get_roc()` 断言 ROC = `0/0/1/1/1`；
> 再按官方刁钻顺序 `{65534, 0, 2, 1, 65535}` 接收，逐步断言。
> **实测结论**：解开回绕前的旧包后，接收侧 ROC 保持 `1` **不倒退** ——
> 这正是 `update_rollover_count` 里 `if (diff > 0)` 那条守卫的运行时体现，
> 也是关卡 7 网络乱序不会搞乱状态的前提。

**⭐ 完整测试向量**（从 `pion/srtp/v2@v2.0.18/srtp_test.go:TestRolloverCount` 逐行转过，
每条都有物理含义）：

| # | 操作 | 期望 ROC | 验证什么 |
|---|---|---|---|
| 1 | 初始收到 `65530` | `0` | 首包，ROC 从 0 起 |
| 2 | 依次收到 `0,0x4000,0x8000,0xFFFF,0`（**都不 update**） | — | ⭐ **查询无副作用** |
| 3 | 再收到 `0` | **`1`** | ✅ 回绕判断正确 |
| 4 | 收到 `65530`（乱序旧包） | **`0`** | ⭐ 乱序回退到旧 ROC |
| 5 | 收到 `5` | **`1`** | 又回到新 ROC |
| 6 | 依次 `6,7,8` | **`1`** | 小幅前进不跳 ROC |
| 7 | 收到 `0x4000` | **`1`** | ⭐ <32768，同空间，不跳 |
| 8 | 收到 `0x8000` | **`1`** | ⭐ **边界值**（=32768），判为同 ROC |
| 9 | 收到 `0xFFFF` | **`1`** | 不跳 |

> **第 2 条最易忽略**：那些调了 `nextRolloverCount` 但**没 update** 的包 —— 证明查询无副作用。
> **第 8 条是边界**：`0x8000` 正好落在分界线上，Pion 判为"同 ROC"。
> **你要和它保持一致**（最终要和它的实现互通）。

**④ IV 构造（16 字节）**

$$IV = (\text{salt} \times 2^{16}) \mid (SSRC \times 2^{64}) \mid (i \times 2^{16})$$

实际就是「各字段异或到固定位置」（`pion/srtp/v2/key_derivation.go:generateCounter`）：
```
字节:  0..1  2..3  4..7    8..11  12..13  14..15
内容:  salt  salt  SSRC    ROC    SEQ     salt
       └──── salt 14 字节 ─────────────────┘
counter[4]  ^= ssrc >> 24
counter[5]  ^= ssrc >> 16
counter[6]  ^= ssrc >> 8
counter[7]  ^= ssrc
counter[8]  ^= roc >> 24
counter[9]  ^= roc >> 16
counter[10] ^= roc >> 8
counter[11] ^= roc
counter[12] ^= seq >> 8
counter[13] ^= seq
```
> salt 是 **14 字节**（AES-CM-128 的 master salt 是 112 位），所以 14~15 不是 salt。

**⑤ 密钥派生（RFC 3711 附录 B.3）**
```
prf_in = master_salt（16 字节缓冲，只填前 14）
prf_in[7] ^= label                     ← 关键：异或在第 7 字节
输出 = AES-CM(master_key, prf_in)       ← 计数器在最后 2 字节
```
label：`0x00`=加密密钥 / `0x01`=认证密钥 / `0x02`=session salt
（`0x03`~`0x05` 是 SRTCP 的对应项）

**⑥ cipher suite 长度（关卡 4 用）**

| Profile | 常量 | master key | master salt | 导出总长 |
|---|---|---|---|---|
| `SRTP_AES128_CM_HMAC_SHA1_80` | `0x0001` | 16 | 14 | **60** |
| `SRTP_AEAD_AES_128_GCM` | `0x0007` | 16 | 12 | **56** |

⚠️ 拆分顺序见 RFC 5764 §4.2 —— 是「client_key ‖ server_key ‖ client_salt ‖ server_salt」
（**按类型分组**），**不是**「client 的 key+salt ‖ server 的 key+salt」。此项极易搞错，
症状是"握手成功但解密全失败"。

#### ⭐ 必须现在决定的架构问题：NACK 重传

| 方案 | 包索引 | SRTP 密文 | 问题 |
|---|---|---|---|
| 直接重传原 SEQ | 与首次相同 | **完全相同** | 需开 `allow_repeat_tx`，否则**发送侧**会拦住自己 |
| **走 RTX**（新 SEQ + 独立 SSRC） | 全新 | 全新 | ✅ 标准，但 SDP 要声明 `a=rtpmap:97 rtx/90000` + `a=fmtp:97 apt=96` |

> ✅ **已实测查清（2026-09-19）：`allow_repeat_tx` 只管【发送侧】**
>
> libsrtp 源码 `srtp/srtp.c`：
> ```c
> /* protect 路径（1843 / 2328 行，两处）*/
> status = srtp_rdbx_check(&stream->rtp_rdbx, delta);
> if (status) {
>     if (status != srtp_err_status_replay_fail || !stream->allow_repeat_tx)
>         return status;          /* ← 有 allow_repeat_tx 判断，可放过 */
> }
>
> /* unprotect 路径（2556 行）—— 没有这个判断 */
> status = srtp_rdbx_check(&stream->rtp_rdbx, delta);
> if (status)
>     return status;              /* ← 无条件返回 replay_fail */
> ```
> 它的语义是"别让自己把同一个 SEQ 加密两次"，**不是**接收侧的宽容开关。
>
> **那为什么重传原 SEQ 能工作**？因为**重传的前提是对端没收到** ——
> 接收端的重放窗口里根本没有那个 index，所以 `rdbx_check` **会通过**。
>
> | 场景 | 接收端行为 |
> |---|---|
> | 包**丢了**（从未到达）→ 重传 | ✅ 能解开（窗口无记录）|
> | 包到了但**认证失败** → 重传 | ✅ 能解开 |
> | 包**已成功解开** → 又来一次 | ❌ `replay_fail`（正确行为，应丢弃）|
>
> ⚠️ **实测症状**：在探路 demo 里对同一个接收会话用相同 SEQ 解两次，
> 第二次返回 **9（`srtp_err_status_replay_fail`）**。
> 注意**不是 7（`auth_fail`）** —— 因为重放检查在 HMAC 验证**之前**。
> 这意味着：看到 replay_fail 时不要当成"包被篡改"，而是"这个包我处理过了"。
> `srtp_session_unprotect()` 已把两者映射为不同的返回码（-2 / -3）。

**接口设计铁律**：
```c
/* ❌ 隐含"每包只加密一次"的假设 */
int srtp_encrypt(uint8_t *pkt, size_t *len);

/* ✅ SEQ 必须来自 RTP 头（调用方填好），内部不记账 */
int srtp_protect(srtp_session_t *s, uint8_t *pkt, size_t *len);
```
→ libsrtp 正是这个设计（`srtp_protect()` 直接读 buf 里的 SEQ/SSRC）。
**现在多花 5 分钟，省后面 2 小时。**

**第一版策略**：只做「直接重传原 SEQ」，RTX 留到关卡 7。但**接口不要挡路**。

#### ✅ 已写代码

```
app/lib/net/srtp/
├── srtp_session.h      ┐
└── srtp_session.c      ┘ 已写完，-Werror 零警告
```

实际接口（比原计划多了 ROC 读写与统计）：
```c
srtp_session_t *srtp_session_create(srtp_cipher_profile_t en_profile,
                                    uint32_t u32_ssrc, const uint8_t *pu8_key,
                                    int32_t b_allow_repeat_tx);
int32_t srtp_session_protect  (s, uint8_t *pkt, uint32_t *len, uint32_t capacity);
int32_t srtp_session_unprotect(s, uint8_t *pkt, uint32_t *len, uint32_t capacity);
int32_t srtp_session_get_roc  (s, uint32_t *roc);      /* ★ 调试/单测专用 */
int32_t srtp_session_set_roc  (s, uint32_t roc);       /* ★ 关卡4 用 */
int32_t srtp_session_get_stats(s, srtp_session_stats_t *st);
const char *srtp_session_strerror(int32_t ret);
```

**接口注意**：**就地加密**（in-place），缓冲区须预留尾部空间。

> ⚠️ **实测修正：预留量是 144 字节，不是 10**
> libsrtp 头文件：`SRTP_MAX_TRAILER_LEN = SRTP_MAX_TAG_LEN(16) + SRTP_MAX_MKI_LEN(128) = 144`
> 并明确要求 *"Callers MUST ensure that this much writable memory is available"*。
> 本项目不用 MKI（实际只写 10 字节），但**必须按 144 预留** —— 否则是未定义行为（堆破坏）。
> → `rtp_h264.h` 已改为 `RTP_HEADER_BYTES(12) + RTP_DEFAULT_MAX_PAYLOAD(1400) + 144 = 1556`

**⭐ 关于 ROC**：✅ 已确认 libsrtp 内部维护（见知识点 ③），已用单测锁死行为。

#### 待改既有代码

- [ ] `rtp_h264.h`：`rtp_packetizer_t` 加 `uint8_t u8_payload_type` 字段（→ **推迟到关卡 5**，因为 PT 要等 SDP 解析出来才有意义）
- [ ] `rtp_h264.c`：`emit_packet()` 用该字段（同上）
- [x] **`rtp_h264.h`：`RTP_MAX_PACKET_BYTES` 预留尾部空间** —— 已改 `1412 → 1556`（+144）
- [ ] `video_encoder.c`：sink 回调里**直接缓存 SPS/PPS**（替代扫队列，见 §2.6）—— **推迟到关卡 5**（SDP 需要它）

#### 参考文件（本机现成）

| 内容 | 路径 |
|---|---|
| ⭐ **libsrtp 源码**（已引入项目）| `sources/libsrtp/` |
| ⭐ **ROC 估计生产实现** | `sources/libsrtp/crypto/replay/rdbx.c:175 srtp_index_guess()` |
| ⭐ **libsrtp 官方测试套件** | `sources/libsrtp/test/`（见下方"官方测试"）|
| Yocto recipe | `layers/meta-cam/recipes-multimedia/libsrtp/libsrtp_2.5.0.bb` |
| 密钥派生 + IV 构造 | `~/go/pkg/mod/github.com/pion/srtp/v2@v2.0.18/key_derivation.go` |
| 密钥材料拆分 | `.../srtp/v2@v2.0.18/keying.go` |
| AES-GCM 实现 | `.../srtp/v2@v2.0.18/srtp_cipher_aead_aes_gcm.go` |
| AES-CM-HMAC-SHA1 | `.../srtp/v2@v2.0.18/srtp_cipher_aes_cm_hmac_sha1.go` |
| cipher suite 定义 | `.../srtp/v2@v2.0.18/protection_profile.go` |
| `use_srtp` 扩展（关卡3） | `.../dtls/v2@v2.2.7/srtp_protection_profile.go` |

#### ⭐ libsrtp 官方测试（已实跑通过）

源码自带测试套件，**也是本项目单测的"标准答案基线"**：

```bash
# 在开发机编 libsrtp 原生版（out-of-tree，不污染源码树）
cd /home/oysh/rv1126b-ipc/sources/libsrtp
meson setup /tmp/libsrtp-native -Dtests=enabled -Dcrypto-library=openssl \
    -Dpcap-tests=disabled -Dcrypto-library-kdf=disabled
ninja -C /tmp/libsrtp-native

/tmp/libsrtp-native/test/roc_driver      # ★ ROC 专项（2^18 次穷举）
/tmp/libsrtp-native/test/srtp_driver -v  # ★ 主测试（含 out_of_order_after_rollover）
```

| 程序 | 测什么 | 结果 |
|---|---|---|
| `roc_driver` | ROC 索引函数（顺序 + 乱序插入）| ✅ passed |
| `srtp_driver` | 主测试（含 `srtp_test_out_of_order_after_rollover`）| ✅ 无 failed |
| `replay_driver` / `rdbx_driver` | 防重放窗口 / 扩展序号空间 | — |
| `test_srtp` | 基础 API | — |

> **价值**：建立了"ROC 行为"的生产级基线。后续自己的实现如果行为不一致，
> 能立即区分是集成错误还是算法错误。

#### 验收（8 组单测，**56 项断言全过**）

单测文件：`app/tools/srtp_session_test.c`

```bash
cd app/tools
gcc -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter \
    -o /tmp/srtp_session_test srtp_session_test.c \
    ../lib/net/srtp/srtp_session.c \
    -I../lib/net/srtp -I/tmp/libsrtp-native/include \
    -L/tmp/libsrtp-native -lsrtp2 -lcrypto
LD_LIBRARY_PATH=/tmp/libsrtp-native /tmp/srtp_session_test
```

| # | 测试 | 验证什么 | 结果 |
|---|---|---|---|
| ① | 往返 | 加密→解密逐字节还原；头部保持明文 | ✅ |
| ② | 索引敏感性 | 改 SEQ/SSRC 密文必变；相同输入密文相同（CTR 确定性）| ✅ |
| ③ | 篡改检测 | 改 payload/SEQ/标签 1 bit → 返回 -2(auth_fail) | ✅ |
| ④ | 重放拒绝 | 同一包解两次 → 第二次 -3(replay_fail) | ✅ |
| ⑤ | **ROC 回绕** | SEQ 65534/65535/0/1/2 → ROC = 0/0/1/1/1 | ✅ |
| ⑥ | **回绕后乱序** | 官方刁钻顺序 {65534,0,2,1,65535}；旧包不让 ROC 倒退 | ✅ |
| ⑦ | 容量保护 | 容量不足必须拒绝；**哨兵法验证不越界写** | ✅ |
| ⑧ | 重传开关 | `allow_repeat_tx=1` 后同 SEQ 重传不再被拦（关卡7 预演）| ✅ |

> ⭐ **⑤⑥ 是核心**：把"回绕行为"从"靠密文能否解开间接推断"升级为
> **用 `srtp_session_get_roc()` 直接断言数值**。
>
> ⭐ **⑦ 的哨兵法**：在缓冲区边界后填 `0xA5`，加密后检查哨兵是否被改写。
> 这是验证 libsrtp 真的没越界的硬办法。

#### 踩过的坑（本项目实录）

| 坑 | 现象 | 解法 |
|---|---|---|
| **接口名撞 libsrtp** | `conflicting types for 'srtp_profile_t'` | libsrtp 自己也有 `srtp_profile_t`（值恰好相同，都源自 RFC 5764）→ 本项目改名 `srtp_cipher_profile_t` |
| **头文件路径** | `srtp2/srtp.h: No such file` | 源码树是扁平的 `include/srtp.h`；`srtp2/` 子目录是 meson 构建产物。`-I` 要指 `/tmp/libsrtp-native/include` 或 Yocto 的 `.../libsrtp-dev/usr/include` |
| **C 字符串里用 ASCII 双引号** | `stray '\347' in program` | `printf("...中文"...")` 里中文部分**只能用** `「」`/`（）`，绝不能用 `"` |
| **`CHECK` 宏重复求值** | 编译报指针转 int + 参数过多 | `CHECK(cond, ...)` 里 `cond` 会先求值一次，失败分支又调一次 → **必须先把返回值存变量**。否则被测函数被调两次（第二次撞重放检查）|
| **`get_stream_roc()` 语义误解** | 测试 ⑥ 期望 ROC=0 实际=1 | 它返回**接收侧本地状态**（最高已接受 index 的 ROC），不是"刚解开那个包的 ROC"。解开旧包不会让状态倒退 —— 这正是正确行为 |
| **`allow_repeat_tx` 作用侧** | 误以为接收侧能宽容重传 | 实际只管**发送侧**（详见上文 NACK 段）|
| **Makefile 续行符** | `分隔符缺失（你大概想用 TAB）` | 多行变量每行末尾必须 `\`。检查：`awk 'NR>1 && /^[ \t]+[-$A-Za-z]/ && prev !~ /\\$/ {print NR": "$0} {prev=$0}' Makefile` |

#### ✅ 实施顺序（已完成，⚡ 实际只花 1 天）

```
⓪ 【已完成】查 libsrtp 是否内部管 ROC
     ├─ 结论：✅ 内部管（srtp_protect 3 参数 + 头文件明说 32768 乱序容忍）
     └─ → 跳过 ROC 自研，省掉 ~150 行代码 + 单测

① ② 【不需要自己写】IV 构造 / 密钥派生 —— libsrtp 已实现
     证据（编译日志）：aes_icm_ossl.c / aes_gcm_ossl.c / hmac_ossl.c
     ├─ IV 构造     → crypto/cipher/aes_icm_ossl.c
     ├─ 密钥派生    → crypto/kernel/key.c
     └─ ROC 估计    → crypto/replay/rdbx.c
     角色从"实现者"变成"验证者 + 集成者"

③ 【已完成】包装 libsrtp（srtp_session.{h,c}）

④ 【已完成】回绕验证 —— 用 srtp_get_stream_roc() 直接断言 ROC 数值
     比原计划的"伪造 20 个包看密文能否解开"硬得多
```

> **本关卡的真正工作量**：不是写 SRTP 算法，而是
> ① 搞清楚 libsrtp 的边界（ROC/MKI/allow_repeat_tx 各管什么）
> ② 把它接进构建系统（Yocto recipe + externalsrc + Makefile）
> ③ 写能真正证明正确性的单测（尤其回绕与越界）

---

### ✅ 关卡 2：STUN + ICE-lite（2026-09-19 完成）

**目标**：让浏览器知道往哪发包（candidate 交换），并能收到它的连通性检查

**为什么是 ice-lite**：设备是 `setup:passive`，**只需回应**浏览器的 connectivity check 并报出 host candidate，**不需要自己发起检查**。

**产出**：
- `app/lib/net/webrtc/stun/stun_message.{h,c}` —— STUN 报文解析/构造（SHA1 / HMAC-SHA1 / CRC32 全自研）
- `app/lib/net/webrtc/stun/stun_server.{h,c}` —— UDP socket + STUN/媒体分流
- `app/tools/stun_test.c` —— RFC5769 向量单测
- `app/tools/stun_server_probe.c` —— 环回端到端自测
- `app/tools/stun_server_daemon.c` —— 纯服务器（给外部工具打）
- `app/tools/stun_probe.py` —— ★ 独立实现的交叉验证

#### 知识点

**① STUN 干什么**

浏览器要通过 UDP 直连板子，但它不知道板子在哪。STUN 是"握手前的握手"：

```
浏览器                                设备（你）
  │── Binding Request ─────────────────►│  ① 解析：谁发的？从哪个 IP:端口？
  │   （20字节头 + 属性）                 │
  │◄─ Binding Response ─────────────────│  ② 回包：XOR-MAPPED-ADDRESS = 对方地址
  │   （含 XOR-MAPPED-ADDRESS）           │
  │                                     │
  │  此后浏览器认定"通路可用" → 开始发 SRTP │
```

**② 报文结构（20 字节头）**

```
偏移  长度  字段              说明
──────────────────────────────────────────────────────────
 0     2    Message Type      0x0001 = Binding Request
                              0x0101 = Binding Success Response
 2     2    Message Length    属性区总长（不含 20 字节头），须 4 对齐
 4     4    Magic Cookie      ★ 固定 0x2112A442
 8     12   Transaction ID    ★ 响应必须原样回显
──────────────────────────────────────────────────────────
20     ...  属性区：Type(2) + Length(2) + Value + padding
```

**③ Message Type 的位布局（反直觉）**

Type 不是简单高低字节 —— method 与 class **交织**在 14 bit 里（RFC 5389 §6，为兼容 RFC 3489）：

```
bit: 13..9  |  8  |  7..5  |  4  |  3..0
     method | class| method |class| method
```

所以 `Binding(0x001) + Request(C=0)` = `0x0001`；`+ SuccessResponse(C=2)` = `0x0101`。

**④ ⚠️ MESSAGE-INTEGRITY 的计算范围（90% 实现第一次错的地方）**

```
HMAC 输入 = [20字节头，Length 临时改成"含 MI 的 24 字节"]
            + [MI 之前的所有属性]
            ← 到此为止！【不含】MI 的 4 字节头，也不含它的 20 字节值
```

**"算的时候算进去、但不参与数据"** 这个不对称是规范故意的。FINGERPRINT 同理（Length 临时 `+8`，数据不含 FP 本身）。

**⑤ XOR-MAPPED-ADDRESS 的异或规则**

```
值布局：0x00 | family | port_xor(2) | ip_xor(4)
异或密钥：magic(4) ‖ txid(12) = 16 字节

端口 ^= (0x2112A442 >> 16) = 0x2112      ← 只取高 16 位
IPv4 ^= {0x21, 0x12, 0xA4, 0x42}
IPv6 ^= {0x21,0x12,0xA4,0x42} ‖ txid[0..11]
```

**⑥ ⭐ 与 SRTP 共用端口（架构关键）**

```
UDP 包 ──► recvfrom ─┬─ 是 STUN？ ──► 回 Binding Response
                     └─ 否 ────────► fn_recv 回调 ──► SRTP/DTLS
```

浏览器只往一个候选地址发包，包里既有 STUN 检查又有 SRTP 媒体（ICE 硬性要求）。所以 `stun_server` **不能独占端口** —— 用 Magic Cookie 分流，非 STUN 包交给回调。

> 这也是为什么 `stun_server_handle_packet()` 和 socket 循环分开 —— 与 `rtp_h264.c` 的 `emit_packet()` + send 回调同一套路，纯逻辑部分可脱机单测。

**⑦ 🔒 安全：MI 校验失败必须【静默丢弃】**

否则等于给攻击者一个反射放大器和端口探测器。`stun_server.c` 里 MI 失败**不响应**，只累加 `bad_integrity_total` 计数。

#### 验收（三重验证，全部通过）

| 层次 | 手段 | 结果 |
|---|---|---|
| **① 向量** | `stun_test.c` 用 RFC 5769 §2 官方测试向量 | ✅ 全过 |
| **② 端到端** | `stun_server_probe.c` 环回 socket 自发自收 | ✅ 全过 |
| **③ ⭐ 交叉验证** | `stun_probe.py` 用 Python 标准库独立算 HMAC/CRC32 | ✅ 全部通过 |

> **③ 为什么最关键**：前两项是"自己验自己" —— 如果 `stun_sha1` 本身错了，
> C 单测可能一起错（**对称错误互相抵消**）。Python 的 `hashlib`/`hmac`
> 是完全独立的实现，两边算出同一个 HMAC 才能排除这类问题。

**RFC 5769 向量同时验了三件事**：TLV 解析（含 padding）、HMAC 计算范围、CRC32 算法。

#### 实验方法（可复用）

```bash
# 终端 A：起服务器（带 ICE 密码）
/tmp/stun_server_daemon 3478 test-ice-pwd-abcdefghij

# 终端 B：Python 交叉验证（关键证据在最后两行 ✓）
python3 stun_probe.py --port 3478 --pwd test-ice-pwd-abcdefghij -v

# 负路径：错密码必须【超时无响应】（静默丢弃）
python3 stun_probe.py --port 3478 --pwd wrong-password --timeout 1
```

#### 踩过的坑

| 坑 | 现象 | 根因 / 解法 |
|---|---|---|
| **「文件没保存」误判** | 一堆 `undefined reference to stun_*` | 不是代码问题，是 `stun_message.c` 没存盘。**排查顺序应该是：先确认文件在磁盘上，再查符号** |
| **`<stdarg.h>`** | `va_start` 隐式声明 | `srv_log` 用了变参 |
| **`<string.h>`** | `strlen` 隐式声明 | `stun_server_daemon.c` 漏了 |
| **`<stdlib.h>` / `<unistd.h>`** | `atoi` / `sleep` 隐式声明 | 同上 |

> ⚠️ **教训（连续犯 3 次）**：给 C 文件前必须**逐个符号核对头文件**，
> 不能凭"这个文件大概需要什么"。四类高频：
> 内存/转换 → `stdlib.h`；字符串 → `string.h`；I/O → `stdio.h`；变参 → `stdarg.h`

#### 尚未做的（留到关卡 5/6）

- [ ] 收集 host candidate（本机 IP + 随机端口）
- [ ] SDP 里生成 `a=candidate:` / `a=ice-ufrag:` / `a=ice-pwd:`
- [ ] **⚠️ 网卡过滤**：板子有 eth0 + usb0(adb)，candidate 必须过滤，否则报出 adb 的 IP → 浏览器连不上
- [ ] 接进 `cam_media`（`stun_server` 与 SRTP 共端口）
- [ ] 上板验证（开发机与板子不同网段，且 `adb forward` 不转 UDP）

#### 参考（本机现成）

| 内容 | 路径 |
|---|---|
| ⭐ RFC 5769 官方向量 | `~/go/pkg/mod/github.com/pion/stun@v0.6.1/rfc5769_test.go` |
| MI / FP 实现 | `.../stun@v0.6.1/integrity.go`、`fingerprint.go` |
| XOR-MAPPED-ADDRESS | `.../stun@v0.6.1/xoraddr.go` |
| 报文结构 | `.../stun@v0.6.1/message.go` |

---

### ✅ 关卡 3：DTLS 1.2 握手（2026-09-19 完成，实耗 1 天）

**目标**：与客户端完成 DTLS 握手，导出 SRTP 密钥材料 ✅ **已达成**

**⭐ 关键简化**：**只需实现服务端 3 个 flight**（浏览器必须是 client）

```
浏览器(client)                        设备(server, 我们)
──────────────────────────────────────────────────────────
ClientHello (cookie 空) ──────────►
                                      HelloVerifyRequest（带 cookie）
           ◄──────────────────────
ClientHello (回带 cookie) ────────►
                                      ① ServerHello + Certificate
                                         + ServerKeyExchange + HelloDone
           ◄──────────────────────
Certificate + ClientKeyExchange
+ CCS + Finished ─────────────────►
                                      ② 验证 + CCS + Finished
           ◄──────────────────────
                                      ③ SSL_export_keying_material(60B)
（此后媒体走 SRTP）
```

**我们写的部分**（协议逻辑）：
- `dtls_session.{h,c}` —— 会话封装（~700 行）
- Cookie 生成/校验（HMAC-SHA256，防反射放大）
- 客户端地址 → socket `connect()` + BIO 绑定（★ 最大的坑，见下）
- `DTLSv1_handle_timeout()` 驱动重传定时器
- SRTP keying material 导出 + 按 RFC 5764 拆解

**OpenSSL 负责的部分**：X.509、ECDHE、AES-GCM、SHA-256、证书签名验证

#### 文件清单

| 文件 | 作用 |
|---|---|
| `app/lib/net/webrtc/dtls/dtls_session.h` | API（create/destroy/handshake/export_srtp_key/get_fingerprint/get_stats）|
| `app/lib/net/webrtc/dtls/dtls_session.c` | 实现 |
| `app/tools/net/webrtc/dtls/dtls_probe.c` | 单次服务测试程序（验收用）|
| `app/tools/net/webrtc/dtls/dtls_selftest.sh` | 4 阶段自检（环境/编译/编译/端到端）|
| `app/tools/net/webrtc/dtls/gen_dtls_cert.py` | 生成任意有效期自签证书（`cryptography` 库）|

#### ⭐⭐ 核心知识点

**① DTLS cookie 交换（RFC 6347 §4.2.1）—— 防反射放大**

```
client → ClientHello (cookie 空)
server → HelloVerifyRequest (cookie = HMAC-SHA256(secret, client_addr‖secret))
client → ClientHello (回带 cookie)
server → 重算并比对 → 才真正开始握手
```

- **为什么必需**：攻击者伪造源 IP 发 ClientHello 时**收不到** HelloVerifyRequest，
  无法完成第二轮 → 服务器就不会向受害者发出大得多的 ServerHello。
  没有这一步，一个 100 字节请求能换来 3000 字节响应 = **30 倍放大攻击**。
- **为什么"无状态"**：服务端**不保存** cookie，而是每次用「客户端地址 + 固定密钥」
  **重算** HMAC。海量伪造请求也不需要分配任何状态（纯 CPU 计算）。
- **OpenSSL 强制要求**：1.1.0+ 的 `DTLSv1_listen()` 必须注册
  `SSL_CTX_set_cookie_generate_cb` / `verify_cb`，否则直接报
  `error:1415E190:DTLSv1_listen:cookie gen callback failure`。
- **比较必须用 `CRYPTO_memcmp`**（恒定时间），不能用 `memcmp` ——
  后者会因"比较到第几字节才不同"而泄漏信息，理论上可被逐字节爆破。

**② `use_srtp` 扩展与 `EXTRACTOR-dtls_srtp`（RFC 5764 §4.2）**

- 协商用 `SSL_CTX_set_tlsext_use_srtp(ctx, "SRTP_AES128_CM_SHA1_80")`，
  参数是**冒号分隔的候选列表**，由双方协商选一个。
- 密钥导出用 `SSL_export_keying_material()`，**label 固定为
  `"EXTRACTOR-dtls_srtp"`（不能改）**，`context=NULL, use_context=0`。
- **★★ 60 字节的拆分顺序（按类型分组，不是按 side 分组！）**：

```
[ 0..15] client_write_key    ← 对端发→我收
[16..31] server_write_key    ← 我发→对端收
[32..45] client_write_salt   (14 字节)
[46..59] server_write_salt   (14 字节)
```

> ⚠️ 常见错误理解：「client 的 key+salt ‖ server 的 key+salt」。
> 正确的是 **`client_key(16)‖server_key(16)‖client_salt(14)‖server_salt(14)`**。
> 搞错 → **握手成功但媒体全解不开**（症状极难定位）。

- 设备**发送**用 `server_*`，**接收**用 `client_*`：
  ```c
  /* 发送方向 */
  uint8_t key[30];    /* 16 key + 14 salt */
  memcpy(key,      km + 16, 16);   /* server_write_key  */
  memcpy(key + 16, km + 46, 14);   /* server_write_salt */
  srtp_session_create(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, ssrc, key, 0);
  ```

**③ 为什么设备必须是 DTLS server**

WebRTC 规范规定：**offer 方永远是 DTLS client**（`a=setup:actpass` → answer 方选
`active`/`passive`）。设备是 answer 方，所以固定为 server、被动等 ClientHello。
这带来一个结构性好处：**设备不需要知道浏览器地址就能先起服务**。

**④ `DTLSv1_handle_timeout()` 必须驱动 —— UDP 靠它重传**

```c
for (;;) {
    ret = SSL_accept(ssl);
    if (1 == ret) break;                        /* 完成 */
    err = SSL_get_error(ssl, ret);
    if (WANT_READ/WANT_WRITE) {                 /* 等更多数据 */
        DTLSv1_handle_timeout(ssl);             /* ★ 驱动重传定时器 */
        poll(fd, 200ms);                        /* 带超时，不能纯阻塞 */
    } else goto fail;
}
```

- **忘了调 `DTLSv1_handle_timeout()`** → 丢一个包就**永久卡死**，
  且**不报任何错**（就是安静地挂住）。这是 DTLS 相比 TLS 最反直觉的地方：
  TLS 建立在 TCP 上不需要应用管重传，DTLS 在 UDP 上**必须应用主动驱动**。
- **socket 必须设 `SO_RCVTIMEO`**，否则 `SSL_accept` 卡死在 `recv` 里，
  永远不返回 `WANT_READ`，重传定时器也就永远没机会跑。

#### 🔴 踩过的 11 个坑（按发现顺序）

| # | 症状 | 根因 | 类型 |
|---|---|---|---|
| 1 | `pst_ctx undeclared` | 变量名笔误 | 笔误 |
| 2 | `X509_getm_*` 未定义 | 用了 3.0 的 API 编 1.1.1 → 条件编译 `X509_get_*` | 版本混淆 |
| 3 | `create failed` 无原因 | 日志回调在 create **之后**才设 → 加 stderr fallback | API 设计缺陷 |
| 4 | `cookie gen callback failure` | 忘注册 cookie 回调（**头文件注释里已写！**）| 没查自己的清单 |
| 5 | `BIO_ADDR_rawaddress` 参数类型 | 第 3 参是 `size_t*`（in/out 两用），不是值 | API 签名不熟 |
| 6 | `SSL_ERROR_SYSCALL(5)` + 空队列 | 用了 `BIO_CTRL_DGRAM_SET_RECV_TIMEOUT`（返回 0=EOF）而不是 socket 层 `SO_RCVTIMEO`（返回 EAGAIN→WANT_READ）| 抄了个"看似安全"的配置 |
| 7 | 同上症状 | `BIO_ADDR_free(pst_client)` 太早 —— BIO 存的是**指针**不是拷贝 | 所有权理解错 |
| 8 | `BIO_ADDR_sockaddr_noconst` 找不到 | **幻觉 API**（不存在）| 幻觉 |
| 9 | `struct sockaddr_in` unknown | 漏 `<netinet/in.h>` `<arpa/inet.h>` | 漏头文件（第 4 次了）|
| 10 | `errno=89 EDESTADDRREQ` | `BIO_CTRL_DGRAM_SET_CONNECTED` 让 OpenSSL 走 `send()`，但 **socket 未 `connect()`** → 内核报 EDESTADDRREQ | 机制理解不全 |
| 11 | **`X509_sign 失败`（错误队列为空）** | ★ **`X509_sign()` 成功返回签名字节数（71），不是 1！** 误判为失败 | **返回值语义误解** |

**坑 #11 是本次最大的教训**，它在 **1.1.1f 和 3.2.6 上都失败**，
一度被误判为"OpenSSL 1.1.1 版本兼容问题"而搁置半天。

> **通用教训：OpenSSL 函数的返回值语义不统一。**
> - 绝大多数：`1` = 成功，`0` = 失败
> - **返回长度/字节数的**（`X509_sign`、`i2d_*`、`BIO_read` 等）：**`>0` = 成功**，
>   `0` 或负 = 失败
> - 判断前**必须查 man 手册的 RETURN VALUES 段**，不能凭"看起来像 1"就写 `if (1 != ...)`
>
> **诊断特征**：错误队列为空 = **根本没出错** → 先怀疑自己的返回值判断，而不是 OpenSSL。

**坑 #10 的诊断指纹（值得背下来）**：

```
SSL_ERROR_SYSCALL(5) + 错误队列为空 + 立刻失败
    = I/O 语义问题（不是协议/密码学问题）→ 去查 errno

  errno=89 EDESTADDRREQ → UDP socket 没 connect() 就 send()
  errno=0（未设置）      → 纯协议/状态机问题
```

**根因链条（坑 #6/#7/#10 其实是同一个问题的三个表现）**：

```
OpenSSL 的 dgram BIO 有两种发送模式：
  · 未连接：sendto(fd, buf, len, 0, peer)   ← peer 由 BIO 内部保存
  · 已连接：send(fd, buf, len, 0)           ← 依赖内核里 socket 的 peer

BIO_CTRL_DGRAM_SET_CONNECTED 只是把 BIO 内部 data->connected 置 1
  → 让 OpenSSL 切到 send() 分支
  → 但它【不会】替你 connect socket！
  → 而它内部只【保存指针】：b->peer = (BIO_ADDR *)ptr;

所以正确做法是两件事都做：
  ① connect(fd, peer_addr)                    ← 内核层面绑定
  ② BIO_CTRL_DGRAM_SET_CONNECTED(wbio, ptr)   ← BIO 层面绑定（存指针！）
  ③ 该 BIO_ADDR 必须活到会话结束（存进 session，destroy 时释放）
```

#### ✅ 验收结果

**开发机（OpenSSL 1.1.1f → 客户端 `openssl s_client`）**：

```
[dtls] ★ DTLS 握手成功
[dtls]   版本  : DTLSv1.2
[dtls]   密码套件: ECDHE-ECDSA-AES256-GCM-SHA384
[dtls]   SRTP  : SRTP_AES128_CM_SHA1_80
[dtls] 已导出 SRTP keying material（60 字节）
统计：尝试=1 成功=1 失败=0 cookie=1 重传=0 导出=1
```

**板子（RV1126B, OpenSSL 3.2.6，客户端 = Ubuntu 192.168.37.130）**：

```
[dtls] socket 已 connect 到 192.168.0.99:53794
[dtls] ★ DTLS 握手成功
[dtls]   密码套件: ECDHE-ECDSA-AES256-GCM-SHA384
[dtls]   SRTP  : SRTP_AES128_CM_SHA1_80
[dtls] 已导出 SRTP keying material（60 字节）
统计：尝试=1 成功=1 失败=0 cookie=1 重传=0 导出=1
```

客户端侧（`openssl s_client`）交叉确认：
```
New, TLSv1.2, Cipher is ECDHE-ECDSA-AES256-GCM-SHA384
SRTP Extension negotiated, profile=SRTP_AES128_CM_SHA1_80
Protocol  : DTLSv1.2
```

**两条证书路径都验证通过**：
- 证书文件（`SSL_CTX_use_certificate_file`）→ 生产路径 ✅
- 自动生成自签 EC P-256 → 调试路径 ✅（修掉坑 #11 后）

**验收结论**：DTLS 协议层**不校验证书有效期** —— 实测用已过期证书
（notBefore=2019-01-01, notAfter=2020-01-01，当时"现在"=2026）
**握手照样成功**。因为 WebRTC 用 SDP `a=fingerprint` 做绑定，不走 CA 链。
（⚠️ 但 `s_client` ≠ Chrome，最终确认在关卡 6）

#### 🛠️ 上板测试流程（板子与开发机同路由器可直连）

**前置**：镜像必须含 `libssl3` + `libsrtp2-1`（见 [风险 #3](#风险-3externalsrc-的-oe-workdir-会被-rm_work-删已解决)）

```bash
CROSS=/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/buildroot/output/alientek_rv1126b/host/bin/aarch64-buildroot-linux-gnu-gcc

# ① 交叉编译
cd /home/oysh/rv1126b-ipc/app
$CROSS -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter \
    -Ilib/net/webrtc/dtls \
    tools/net/webrtc/dtls/dtls_probe.c lib/net/webrtc/dtls/dtls_session.c \
    -lssl -lcrypto -o build/dtls_probe

# ② 推上板子
adb push build/dtls_probe /userdata/
adb shell 'chmod +x /userdata/dtls_probe'

# ③ 板子后台启动服务端（★ setsid 断开与 adb shell 的关联，否则 adb 断开就死）
adb shell 'setsid /userdata/dtls_probe 4445 > /userdata/dtls_srv.log 2>&1 < /dev/null &'
sleep 3
adb shell 'cat /userdata/dtls_srv.log'

# ④ 开发机当客户端（★ 必须显式指定 -use_srtp，否则协商不出 profile）
openssl s_client -dtls1_2 -connect 192.168.0.158:4445 \
    -use_srtp SRTP_AES128_CM_SHA1_80

# ⑤ 看板子侧结果（★ 真正的判据在这边）
adb shell 'cat /userdata/dtls_srv.log'
adb shell 'killall dtls_probe'
```

**⚠️ 判据说明**：`openssl s_client` 显示 `Cipher: 0000` / `Cipher is (NONE)`
**不代表失败** —— 我们的 probe 是单次服务，握手完就退出，`s_client` 拿不到
后续数据就认为"无可用套件"。**要看板子侧日志的 `★ DTLS 握手成功`**。

**⚠️ 板子上没有 `openssl` 命令**（manifest 无 `openssl-bin`），
不能板内自环测试。需要时用开发机当客户端（实测同路由器可直连），
或在 `local.conf` 加 `CORE_IMAGE_EXTRA_INSTALL += "openssl-bin"`。

---

### ✅ 关卡 4：DTLS ↔ SRTP 对接（2026-09-20 完成，实耗 1 天）

**目标**：把关卡 3 导出的密钥材料喂给关卡 1 的 SRTP 封装 ✅ **已达成**

**产出**：
- `app/lib/net/webrtc/dtls_srtp/dtls_srtp.{h,c}` —— 拆分 + 建收发两套会话
- `app/tools/net/webrtc/dtls_srtp/dtls_srtp_test.c` —— C 单测（**39 项断言**
  全部通过）
- `app/tools/net/webrtc/dtls_srtp/dtls_srtp_emit.c` —— 发射器（造数据供交叉验证）
- `app/tools/net/webrtc/dtls_srtp/dtls_srtp_crosscheck.py` —— ★ **Python 独立实现**
- `app/tools/net/webrtc/dtls_srtp/dtls_srtp_e2e.c` —— 端到端联调（真实握手链路）
- `app/tools/net/webrtc/dtls_srtp/dtls_srtp_selftest.sh` —— 一键自检（5 阶段）
- `app/Makefile` —— 接入 `-I`/SRCS

#### 这关卡到底在干什么

```
DTLS 导出 60 字节  ──拆分──►  send 30B  ──► srtp_session_create()  ──► 发媒体
                        └─►  recv 30B  ──► srtp_session_create()  ──► 收媒体
```

**代码量很小，但它是"握手成功"到"媒体真的能传"之间唯一的一道槛。**

#### ⭐⭐ 核心知识点：60 字节怎么拆

**① 正确布局（按【类型】分组，不是按【方向】分组）**

```
偏移      长度   内容                  谁用它
────────────────────────────────────────────────────────
[ 0..15]   16   client_write_key      对端发→我们收
[16..31]   16   server_write_key      我们发→对端收
[32..45]   14   client_write_salt     ★ 给 client_key 用的盐
[46..59]   14   server_write_salt     ★ 给 server_key 用的盐
```

> ⚠️⚠️ **两个最容易错的地方**（本篇最重要的两行）
>
> 1. **salt 不是紧跟自己的 key** —— `server_write_salt` 在 `[46..59]`，
>    它**跨过了** `client_salt(32..45)` 才取到。
>    写成 `km[32..45]` 当 server salt → 用成对方的盐 →
>    **握手成功、日志全绿、媒体全解不开**。
> 2. **salt 是 14 字节，不是 16** —— AES-CM 的 master salt 是 112 位
>    （RFC 3711 §3.2.1）。取 16 字节会把下一个字段也吃进来。

**② 权威依据**

```go
// ~/go/pkg/mod/github.com/pion/srtp/v2@v2.0.18/keying.go:33-56
offset := 0
clientWriteKey := km[offset:offset+keyLen];  offset += keyLen   // [0..15]
serverWriteKey := km[offset:offset+keyLen];  offset += keyLen   // [16..31]
clientWriteKey = append(clientWriteKey, km[offset:offset+saltLen]...)  // [32..45]
offset += saltLen
serverWriteKey = append(serverWriteKey, km[offset:offset+saltLen]...)  // [46..59]

if isClient { Local = clientWriteKey; Remote = serverWriteKey }
else        { Local = serverWriteKey; Remote = clientWriteKey }   // ★ 我们是 server
```

**③ 记忆法**：**发用自己角色的，收用对方角色的**

| 我们的角色 | 方向 | 用谁的名字 |
|---|---|---|
| **server**（本项目）| 发 | `server_*` |
| server | 收 | `client_*` |
| client | 发 | `client_*` |
| client | 收 | `server_*` |

**④ 为什么必须建【两个】`srtp_session_t`**

- RFC 3711 §3.2.1 要求**每个方向独立的 master key** —— 合用一个在密码学上是错的
- 而且 **ROC 是每方向独立的**（收发包的序号空间不同）

**⑤ 为什么先做这个而不直接进关卡 5**

关卡 1 和关卡 3 各自都"验证通过"了，但它们**之间的接缝从未被测过**：
- 关卡 3 的输出是 60 字节乱码（谁都没看过内容）
- 关卡 1 的输入是写死的测试密钥

接缝处的典型 bug（偏移差一、salt 长度错、角色搞反）**两个关卡各自的
单测都发现不了** —— 必须专门测接缝。

#### 🔴 踩的坑：认证消息的拼接顺序（★ 本次最大收获）

**现象**：独立实现交叉验证**第一次跑就失败**：

```
[4] 验证认证标签 + 解密
    ✗ 失败：认证标签不匹配！
      期望: f7b8400319fae0058dc3
      实际: a6e63be9847bd65f347e
```

**排查过程（方法论值得记下来）**：

```
症状："标签不匹配"
    ├─ 可能 A：密钥派生（PRF）算错了
    └─ 可能 B：认证消息拼接顺序错了
    ★ 两者症状【完全相同】—— 无法从结果反推
```

**破解办法：先固定一个变量。**

用 **RFC 3711 附录 B.3 的官方测试向量**验证 PRF —— 这是权威标准答案：

```python
RFC3711_B3_KEY  = 'E1F97A0D3E018BE0D64FA32C06DE4139'   # 16B master key
RFC3711_B3_SALT = '0EC675AD498AFEEBB6960B3AABE6'       # 14B master salt

label=0x00 → k_e 应为 C61E7A93744F39EE10734AFE3FF7A087
label=0x01 → k_a 应为 CEBE321F6FF7716B6FD4AB49AF256A15
                         6D38BAA48F0A0ACF3C34E2359E6CDBCE
label=0x02 → k_s 应为 30CBBC08863D8C85D49DB34A9AE1
```

✅ PRF 逐字节一致 → **问题一定在拼接顺序上**。

**根因**（读 libsrtp 源码 `srtp/srtp.c:2432-2445`，protect 路径）：

```c
srtp_auth_update(rtp_auth, auth_start, *pkt_octet_len);    // ① 先喂【整包】
srtp_auth_compute(rtp_auth, (uint8_t *)&est, 4, auth_tag); // ② 再喂【ROC】
```

而 `crypto/hash/hmac.c` 的 `srtp_hmac_compute()`：

```c
srtp_hmac_update(state, message, msg_octets);   // ★ 续用同一个上下文
srtp_sha1_final(&state->ctx, H);                // ★ 不重置！
```

→ 所以真实的认证消息是：

$$M = \underbrace{\text{SRTP\_packet}}_{\text{不含标签}} \;\|\; \underbrace{\text{ROC}}_{be32}$$

**我最初按 RFC 3711 §4.2 的文字描述，写成了 `ROC ‖ packet` —— 顺序反了。**

> ⚠️ **教训**：RFC 的文字描述（"ROC is prepended/append"）容易歧义。
> **实现互通时，唯一可靠的依据是「对照一个已知能互通的生产实现」**
> （这里是 libsrtp 源码 + 实测输出双重确认），不能只读 RFC 文字。

**关于 `est << 16` 的细节**（顺带弄清了）：

```c
est = be64_to_cpu(est << 16);   // 上游先把包索引左移 16 位
```
移位后内存里的 8 字节布局是：
```
[ROC_be32 (4B)][SEQ_be16 (2B)][0x00 0x00]
```
而认证只取**前 4 字节** → 正好就是 **ROC 的大端表示**。
这也解释了为什么代码里叫 `est` 却能当 ROC 用。

#### ✅ 验收（三重验证，全部通过）

**① C 单测（39 项断言）** —— `dtls_srtp_test.c`

> ⭐ **测试素材用「顺序字节」**：`material[i] = i`
>
> 这样任何偏移算错都会**立刻暴露** —— 因为每个字节都是唯一的，
> 看一眼实际取到哪个字节就知道错在哪。
> 若随便填随机数，偏移错了只能看到"密钥不对"但不知道为什么错。

| 组 | 测什么 | 关键断言 |
|---|---|---|
| ① | **拆分偏移** | SERVER 发送 = `0x10..0x1F` ‖ `0x2E..0x3B`；<br>接收 = `0x00..0x0F` ‖ `0x20..0x2D` ★ 看 salt 的不连续 |
| ② | 角色对称性 | `server.send == client.recv`，`server.recv == client.send` |
| ③ | 自检函数 | 全零/全同字节/两方向 key 相同 → 都被正确拒绝 |
| ④ | 建会话 + 真实加解密 | 加密后头保持明文、payload 被改、长度 +10 |
| ⑤ | 销毁抹零 | 不崩溃 |
| ⑥ | 参数校验 | NULL / 长度错 / **SSRC=0（RFC 3550 保留值）** / 未知 profile |
| ⑦ | GCM 分支 | 56 字节材料、salt 12 字节的偏移也对 |

**② ★ 独立实现交叉验证（最关键）** —— `dtls_srtp_crosscheck.py`

纯手写 RFC 3711，**不调 libsrtp / 不调任何 SRTP 库**：

```
[0] PRF 自检 —— RFC 3711 附录 B.3 官方向量
    ✅ label=0x00 加密密钥 k_e         C61E7A93744F39EE10734AFE3FF7A087
    ✅ label=0x01 认证密钥 k_a         CEBE321F6FF7716B6FD4AB49AF256A15...
    ✅ label=0x02 session salt k_s     30CBBC08863D8C85D49DB34A9AE1
    → PRF 实现正确（与 RFC 3711 附录 B.3 逐字节一致）

[1] 独立拆分密钥材料（验证 C 侧偏移是否与 RFC 一致）
[2] 派生会话密钥（label 0x00/0x01/0x02）
[3] 构造 IV（SSRC/ROC/SEQ 异或到固定位置）
[4] 验证认证标签 + 解密（这是真正的考验）
    ✅ 认证标签验证通过 —— 密钥派生 + HMAC 范围 都正确
[5] 逐字节对比明文
    ✅ 完全一致（20 字节逐字节相同）
[6] 负路径：错误的 ROC 必须被拒绝（防止"碰巧对上"）
    ✅ ROC+1 被正确拒绝（认证确实覆盖了 ROC）
```

> **为什么这一步不可省**：①② 都是"自己验自己" —— 如果对 RFC 的
> 理解本身就错了，C 单测会一起错（**对称错误互相抵消**，看起来全过）。
> 这正是关卡 2（STUN）用 Python 交叉验证的同一个思路。
>
> **本次实战证明了它的价值** —— 真的抓出了一个 C 单测抓不到的 bug。

**③ 端到端联调（真实握手链路）** —— `dtls_srtp_e2e.c`

```
③ DTLS 握手成功 ✅   （真实 ECDHE-RSA-AES256-GCM-SHA384）
④ 调 dtls_srtp_pair_create_from_dtls() —— 这是本次要验的接口
   ✅ SRTP 会话对已建立
      发送会话: OK
      接收会话: NULL（符合预期）（对端 SSRC 未解析，第一版留空）
⑤ 造 RTP 包并用【真实握手密钥】加密
   ✅ 加密成功（18 → 28 字节，+10 标签）
⑥ 已写出供 Python 独立验证
   → python3 dtls_srtp_crosscheck.py e2e_km.hex e2e_pkt.hex e2e_plain.hex
```

Python 侧结果（**用的是真实握手密钥，不是伪造材料**）：
```
[4] ✅ 认证标签验证通过
[5] ✅ 完全一致（18 字节逐字节相同）
[6] ✅ ROC+1 被正确拒绝
```

> ★ 这一步的意义：证明了**「DTLS 握手 → 导出密钥 → SRTP 加密」整条
> 链路在字节层面是正确的**。关卡 6 接线时只需关注业务逻辑（SDP/SSRC），
> 不用再担心密码学。

**④ 一键回归** —— `dtls_srtp_selftest.sh`（5 阶段）

```bash
cd ~/rv1126b-ipc/app/tools/net/webrtc/dtls_srtp
./dtls_srtp_selftest.sh
# 输出：✅ 全部通过（4 个阶段）
```

#### ⚠️ 第一版的已知限制（★ 不影响单向视频）

`dtls_srtp_pair_create_from_dtls()` 的 `u32_ssrc_remote` 传 0 时，
**接收会话不建立**（`pst_recv = NULL`）。

**原因**：`srtp_session_create()` 内部用 `ssrc_specific` 策略（不是 wildcard），
喂错 SSRC 的包会被 libsrtp 直接拒绝。而浏览器的 SSRC 要**解析 SDP offer
的 `a=ssrc:` 行**才知道 —— 那是关卡 5 的活。

**为什么选择"不建"而不是"先用本端 SSRC 顶着"**：
后者会建起来但**收不到任何包**，制造"看起来正常"的假象，
比明确留空更难排查。

**影响**：**第一版只做单向（设备 → 浏览器）**。这也正是关卡 4 验收标准
写"第一个 SRTP 包能被浏览器解开"（只验发送方向）的原因。

#### 🛠️ 回归命令

```bash
# 一键全跑（依赖 + 编译 + 单测 + 发射 + 交叉验证）
cd ~/rv1126b-ipc/app/tools/net/webrtc/dtls_srtp
./dtls_srtp_selftest.sh

# 端到端联调（需要真实 DTLS 握手，两个终端）
# 终端 A：
gcc -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter \
    -o /tmp/dtls_srtp_e2e dtls_srtp_e2e.c \
    ../../../../lib/net/webrtc/dtls_srtp/dtls_srtp.c \
    ../../../../lib/net/webrtc/dtls/dtls_session.c \
    ../../../../lib/net/srtp/srtp_session.c \
    -I../../../../lib/net/webrtc/dtls_srtp \
    -I../../../../lib/net/webrtc/dtls \
    -I../../../../lib/net/srtp \
    -I/tmp/libsrtp-native/include -L/tmp/libsrtp-native -lsrtp2 -lssl -lcrypto
LD_LIBRARY_PATH=/tmp/libsrtp-native /tmp/dtls_srtp_e2e 4470 \
    /tmp/dtls-normal.crt /tmp/dtls-normal.key /tmp/e2e

# 终端 B：
openssl s_client -dtls1_2 -connect 127.0.0.1:4470 \
    -use_srtp SRTP_AES128_CM_SHA1_80

# 然后验（★ 关键）
python3 dtls_srtp_crosscheck.py \
    /tmp/e2e_km.hex /tmp/e2e_pkt.hex /tmp/e2e_plain.hex
```

> ⚠️ **`/tmp/libsrtp-native` 会被系统清理**（重启后丢失）→ 自检脚本会
> 自动检测并重建，不用手动管。

---

### ✅ 关卡 5：SDP 生成 / 解析（2026-09-20 完成，实耗半天）

**目标**：生成让 Chrome 接受的 answer SDP ✅ 本地验证完成（Chrome 侧待关卡 6）

**产出**：
- `app/lib/net/webrtc/sdp/sdp_builder.{h,c}` —— 解析 offer + 生成 answer
- `app/tools/net/webrtc/sdp/sdp_builder_test.c` —— C 单测，**100 项断言**全过
- `app/tools/net/webrtc/sdp/sdp_probe.c` —— 演练（解析→生成，跨模块取真实指纹）
- `app/tools/net/webrtc/sdp/sdp_selftest.sh` —— 一键自检（4 阶段，含字节级校验）
- `app/tools/net/webrtc/sdp/get_offer.html` —— ★ 在 Chrome 里生成真实 offer
- `app/tools/net/webrtc/sdp/sample_chrome_offer.sdp` —— 样例 offer（模拟真实格式）
- `app/Makefile` —— 接入

#### ⭐ 核心认知：SDP 不是"协议"而是"文本"

这带来三个直接的实现约束：

| 特性 | 后果 |
|---|---|
| 字段顺序**基本无意义**（除 v/o/s/t 必须在前）| 解析**不能靠位置**，必须按 key 匹配 |
| 换行有 **CRLF 和 LF 两种** | 解析**两者都要接受**；生成**必须用 CRLF** |
| 同一 key **可多次出现**（每个 PT 一个 rtpmap）| "找 a=rtpmap"要**遍历全部**，不能只取第一个 |

#### ⭐⭐ 三个最容易取错的值

**① payload type：必须取 H.264 那个，不是 `m=` 行的第一个**

```
m=video 9 UDP/TLS/RTP/SAVPF 108 109 110    ← 108 是 H.264（实测）
                                ↑
                          不能盲取第一个
```
实现：先记 `m=` 行第一个 PT 作兜底，**解析到 H.264 的 rtpmap 时覆盖它**。

**② SSRC：必须取 `ssrc-group:FID` 的第一个（媒体），不是第二个（RTX）**

```
a=ssrc-group:FID 1234567890 987654321
                 ↑ 媒体      ↑ RTX（重传）
```
为什么关键：**取成 RTX 的 SSRC** → 我们只接受 RTX 流 → 主媒体包全被丢弃
→ 症状是**黑屏或偶尔闪一帧**，而 ICE/DTLS 全绿。

> ⚠️ 这个 bug 我在写测试时**真的踩到了**：把 `rtx` 的 **payload type (109)**
> 错当成 **SSRC** 存进 `u32_ssrc_rtx`。
> 这两个是**完全不同的概念**：
> - `u8_payload_type_rtx` = 重传包用的**载荷类型号**（109）
> - `u32_ssrc_rtx` = 重传流的**源标识**（987654321，来自 FID 的第二个）
>
> 修正后单测从 97/99 变成 100/100。

**③ ICE 凭据长度有硬下限**（RFC 5245 §15.4）

```
ufrag ≥ 4 字符     （我们给 8）
pwd   ≥ 22 字符    （我们给 32）
字符集只允许 ALPHA / DIGIT / "+" / "/"
```
太短或字符非法 → Chrome 报 `invalid ice-ufrag` 之类的错，而**报错位置在浏览器侧**。

#### ⭐ 生成 answer 的几个"必须有"

| 字段 | 为什么必须有 |
|---|---|
| `a=setup:passive` | ★ 我们是 DTLS server（offer 是 actpass）→ 浏览器变 active 发起 ClientHello |
| `a=rtcp-mux` | WebRTC 强制要求；不写 Chrome 可能当老式实现拒绝 |
| `a=end-of-candidates` | 不写 → Chrome 等 trickle 超时（几秒）才继续 → 建连变慢 |
| `a=ssrc:<n> msid:<s> <t>` | ★ 缺了 Chrome **建不出 MediaStreamTrack**（连接成功但界面上什么都没有） |
| `packetization-mode=1` | FU-A 分片的前提。缺了 → 大帧（150KB IDR）全丢 |
| `a=group:BUNDLE 0` + `a=mid:0` | 数字必须一致，否则 Chrome 报 "BUNDLE group has no matching mid" |

#### ✅ 验收（4 阶段，全部通过）

**① C 单测（100 项断言）**

| 组 | 测什么 |
|---|---|
| ① | 解析真实格式 offer（PT=108 / fmtp / 指纹算法与值分开 / setup）|
| ② | ★ SSRC 取值（媒体 from FID / RTX 分开 / cname）|
| ③ | 候选地址（host + srflx + tcp，含 raddr/rport 可选字段）|
| ④ | 容错：LF 换行 / 只有 audio / 只有 VP8 / 缺 fingerprint / NULL / 超大输入 |
| ⑤ | 字段顺序无关（把 `fmtp` 故意放在 `rtpmap` 之前）|
| ⑥ | 生成 answer + **自洽性**（回读自己生成的 answer）|
| ⑦ | 候选地址过滤（loopback / link-local / 组播 / IPv6 / 非法格式）|
| ⑧ | 随机凭据（字符集合规 / 两次不同 / SSRC≠0）|

**② 演练（跨模块取真实指纹）** —— `sdp_probe`

★ 这里有个容易忽略的坑：**answer 里的 `a=fingerprint` 必须与后续
DTLS 握手用的证书完全一致**。不一致 → 浏览器的 SDP 校验失败，
但**报错在浏览器侧，我们在本地什么都看不到**。

所以 `sdp_probe` 调 `dtls_session_create()` 真的加载证书算指纹：
```
[3] 生成我方参数
    ★ 指纹 : 7C:7A:B1:EE:...:4A
       ↑ 这张指纹必须与接下来 DTLS 握手用的证书【完全一致】
```

**③ 字节级校验**

```
CRLF 行数        : 26
裸 LF 数（须 0） : 0
✅ 换行格式正确（全 CRLF）
```
⚠️ **为什么要在字节层面查**：SDP 用肉眼看不出 `\r\n` 还是 `\n`，
而这是最容易被编辑器/工具"顺手规范化"改掉的东西。

**④ 一键回归**
```bash
cd ~/rv1126b-ipc/app/tools/net/webrtc/sdp && ./sdp_selftest.sh
```

生成的 answer（节选）：
```
v=0
o=- 1598249446 2 IN IP4 127.0.0.1
s=-
t=0 0
a=group:BUNDLE 0
a=msid-semantic:WMS
m=video 9 UDP/TLS/RTP/SAVPF 108          ← PT 来自 offer
c=IN IP4 0.0.0.0
a=rtcp:9 IN IP4 0.0.0.0
a=ice-ufrag:vFbQbLCO
a=ice-pwd:ltsxwCYg6ju6JqkVLdJys0R0epepGzT3
a=fingerprint:sha-256 67:2D:AA:32:...
a=setup:passive                          ← ★ 我们是 server
a=mid:0
a=sendonly
a=rtcp-mux
a=rtcp-rsize
a=rtpmap:108 H264/90000
a=rtcp-fb:108 ccm fir
a=rtcp-fb:108 nack
a=rtcp-fb:108 nack pli
a=fmtp:108 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640028;sprop-parameter-sets=...
a=ssrc:3140186755 cname:rv1126b-ipc
a=ssrc:3140186755 msid:cam0 cam0
a=candidate:1 1 udp 2130706431 192.168.0.158 42000 typ host
a=end-of-candidates
```

#### ⚠️ 已知 gap（关卡 6 上板时要心里有数）

**`a=rtcp-fb` 已声明（fir / nack / nack pli），但响应逻辑要到关卡 7 才实现。**

这是有意的权衡：
- **声明**：符合 WebRTC 惯例（MediaMTX / pion 都这样），且关卡 7 实现后不用改 SDP
- **未实现响应**的后果有多大？GOP=30 @30fps → **1 秒一个 IDR**，
  所以最坏是花屏 1 秒后自愈。局域网（实测 0% 丢包）下基本无感 —— **可接受**
- ⚠️ 但**关卡 7 做弱网测试时不响应 NACK/PLI 会明显劣化**，那时必须补上

**没声明 `goog-remb` / `transport-cc`**：那是拥塞控制用的（关卡 9）。
现在声明但不算码率 → 浏览器可能按错误的码率发流。

#### 🛠️ 回归命令

```bash
cd ~/rv1126b-ipc/app/tools/net/webrtc/sdp
./sdp_selftest.sh                     # 4 阶段自检

# ★ 用【真实 Chrome offer】验证（★ 强烈建议做一次）
# ① 起静态服务器
python3 -m http.server 8099
# ② Chrome 打开 http://127.0.0.1:8099/get_offer.html
#    点「生成 offer」→「复制」
# ③ 粘贴存文件
cat > /tmp/chrome_offer.sdp      # 粘贴后 Ctrl+D
# ④ 用真实 offer 跑
./sdp_selftest.sh /tmp/chrome_offer.sdp
```

---

### ✅ 关卡 6：串联出画面 ⭐ 里程碑（2026-09-20 完成，实耗 1 天）

**目标**：**Chrome 播放自研服务端** —— ✅ **已达成并经真实浏览器验收**
（Windows Chrome + 手机均出画面；客户端断开互不影响；重连正常）

**接线**（复用现有 `stream_queue`，**零改动**）：
```
V4L2 → frame_pool → 编码线程 → stream_queue ─┬→ RTSP server（保留，不动）
                                             └→ webrtc_session（本关新增）
                                                  → rtp_packetize_frame()（关卡1 已有）
                                                  → srtp_session_protect()（关卡1/4）
                                                  → UDP sendto
```

#### 文件清单

| 文件 | 作用 |
|---|---|
| `app/lib/net/webrtc/session/webrtc_session.{h,c}` | 会话：UDP socket + 分流 + DTLS + SRTP + 发送线程 |
| `app/lib/net/webrtc/http/webrtc_http.{h,c}` | 极简 HTTP 信令（2 路由 + CORS + 静态文件）|
| `app/tools/net/webrtc/session/webrtc_probe.c` | ★ 独立测试（不需要摄像头/MPP）|
| `app/tools/net/webrtc/session/webrtc_client_probe.py` | 代替 Chrome 走信令 + 合规检查 |
| `app/tools/net/webrtc/session/static/index.html` | ★ Chrome 测试页面（带内建诊断）|
| `app/lib/net/rtp/rtp_h264.{h,c}` | 新增 `u8_payload_type` 可配置（RTSP 零回归）|
| `app/src/media_config.{h,c}` | 新增 `--webrtc*` 参数 |
| `app/src/media_pipeline.c` | 接线（创建/启动/停止/销毁）|

#### ⭐⭐ 三个核心设计点

**① DTLS / SRTP / STUN 必须共用【同一个 UDP socket】**

```c
s32_fd = socket(AF_INET, SOCK_DGRAM, 0);   // ★ 只开一个
   ├─ STUN Binding Request → stun_server_handle_packet() → 回响应
   ├─ DTLS 握手包          → dtls_session_handshake(fd)  ← 把 fd 交给它
   └─ SRTP 媒体包          → （第一版只计数）
```

**为什么**：浏览器的 ICE 只往**一个**候选地址发包（RFC 8445 §7）。
开两个 socket 的后果是 **DTLS 握手永远超时** —— 包都进了那个没人读的端口。

**怎么分流**（靠内容，不靠端口）：

| 判据 | 包类型 |
|---|---|
| 前 4 字节 == `0x2112A442`（Magic Cookie）| STUN |
| 首字节 ∈ [20,23] **且** 第 2 字节 == `0xFE` | DTLS |
| 其他 | SRTP 媒体 |

> ⚠️ DTLS 用 **`(ContentType, Version)` 双条件**，不能只看首字节：
> 20~23 落在 RTP 首字节范围内是可能的，但 DTLS 版本号高字节 `0xFE`
> 在 RTP 里不会出现（RTP 首字节是 `0x80~0xBF`）。

**② ★★ 用 `MSG_PEEK` 探测，把 ClientHello 留给 DTLS**

这是本关最脆弱的一处：

```c
recvfrom(fd, buf, len, MSG_PEEK, ...);   // ① 只看不取

if (是 STUN) {
    recvfrom(fd, buf, len, 0, ...);      // ② 真读走，自己处理
    ...
} else if (是 DTLS) {
    // ★ 不读！交给 dtls_session_handshake()
    //   它内部有完整的 poll 循环，会自己从 socket 读 ClientHello
    do_dtls_handshake(pst_session);
}
```

**为什么不能先读走再交给 DTLS**：
`DTLSv1_listen()` 需要**自己从 socket 读 ClientHello**。
先 `recvfrom` 消费掉 → DTLS 等到死也等不到数据 → 握手超时。

**为什么不在单独线程里握手**：
它内部有自己的 poll 循环读同一个 socket，与收包线程的 poll **并存会抢包**。
内联执行相当于"把 socket 临时交给 DTLS"——期间 STUN 不被响应
（但 ICE 早已做完，实际无影响）。

> ⚠️ 副作用：`dtls_session_handshake()` 内部会对 fd 做 `connect()`（关卡 3 坑 #10）。
> connect 后 socket 只接受该对端的包 —— 对单客户端正好，
> 但意味着**握手完成后不能再接其他地址的包**。
>
> ★ **已在关卡 6 修复**：`handle_offer` 里用 `connect(fd, AF_UNSPEC)`
> 解除绑定，所以"换手机/刷新页面"能正常重连（详见下面的致命 bug 记录）。

**③ 发送路径：RTP 打包回调里插 SRTP**

```c
rtp_packetize_frame(&pktz, frame->data, frame->size,
                    on_rtp_packet, pst_session);   // ← 回调
                        ↓
static int32_t on_rtp_packet(void *ctx, const uint8_t *pkt, uint32_t size, ...)
{
    memcpy(buf, pkt, size);                        // ① 拷贝（protect 是就地改）
    srtp_session_protect(pair->pst_send, buf, &len, sizeof(buf));  // ② 加密
    sendto(fd, buf, len, 0, &peer, ...);           // ③ 发出
}
```

⚠️ **`pst_pair == NULL` 时【不发明文】**（直接丢弃，等 DTLS 完成）——
发明文不仅暴露媒体内容，浏览器还会当垃圾包丢弃。

#### 🔴🔴 上板实测暴露的致命 bug（★ 本关最有价值的记录）

共暴露**两个**致命 bug，第二个更隐蔽、破坏性更大。建议按顺序读 ——
它们是"两类完全不同的错误"（**状态机错误** vs **I/O 错误处理错误**）。

---

##### Bug A：二次连接忙等死循环（状态未复位）

**症状**：**第一次**打开页面**完全正常出画面**，之后**再也出不来**，且画面永久卡住。
换手机、刷新页面都一样。设备日志以 **4.5 万行/秒**疯狂刷屏，5 分钟刷掉 **10MB**。

```
[webrtc] 开始 DTLS 握手（对端 192.168.0.99:51821）…
[webrtc] ❌ DTLS 握手失败：会话已在握手或已握手
[webrtc] 开始 DTLS 握手（对端 192.168.0.99:51821）…
[webrtc] ❌ DTLS 握手失败：会话已在握手或已握手
...（每秒 4.5 万次）
```

**服务端计数**（决定性证据）：
```json
{ "offer_received":4, "recv_dtls":4555206, "dtls_ok":1, "dtls_failed":4555204,
  "frames_sent":1650, "packets_sent":21928, "state":"ANSWERED" }
```

###### 根因：两个 bug 叠加，形成死循环

**① `dtls_session` 是"一次性"的 —— 失败后不清理**

```c
/* dtls_session_handshake() 开头 */
if (NULL != pst_session->pst_ssl) {
    return DTLS_ERR_BUSY;      /* ← 立刻返回，一个字节都没读！ */
}
```
握手**失败**时（超时、SSL 错误）走的是 `fail:` 标签或 `return DTLS_ERR_TIMEOUT`，
**都没有释放 `pst_ssl`**。于是这个会话永久处于"已有 SSL 对象"状态，
**之后每次调用都立刻 BUSY 失败**。

**② `recv_thread` 的忙等死循环 —— 包 peek 了却不消费**

```c
/* ❌ 死循环的形态 */
peek(包)                        → 是 DTLS
  pst_pair == NULL?             → 是（还没握手完）
  do_dtls_handshake()           → 立刻返回 BUSY，【socket 里一个字节没动】
  continue                      → poll 立刻又报告"可读"（包还在！）
                                → 回到 peek，无限循环
```

★ 关键点：**`poll` 只在"有未读数据"时返回**。握手失败没读走数据，
`poll` 就永远认为可读 —— 这就是**忙等（busy-wait）**，CPU 全被烧掉，
日志刷爆，发送线程被饿死 → **画面卡死**。

**为什么"第一次"正常**：第一次握手成功 → `pst_ssl` 被正常使用 → 出画面。
之后浏览器刷新/换设备 → `handle_offer` 被再次调用 → 但旧代码**只销毁了 `pst_pair`，
没复位 `pst_dtls`** → `pst_ssl` 仍挂着 → 死循环启动。

###### 修复（四层防御，任一层都足以阻止死循环）

**① `dtls_session` 新增 `dtls_session_reset()`，所有失败路径都调用**（治本）

```c
/* dtls_session.c — 三条失败路径全部复位 */
fail:                                   /* SSL_accept / BIO 失败 */
    ...
    dtls_session_reset(pst_session);    /* ★ 释放 pst_ssl + peer_addr */
    return DTLS_ERR_HANDSHAKE;

/* DTLSv1_listen 超时 */  → dtls_session_reset(); return DTLS_ERR_TIMEOUT;
/* SSL_accept 超时    */  → dtls_session_reset(); return DTLS_ERR_TIMEOUT;
```
复位后 `pst_ssl = NULL` → 下次调用重新建 SSL 对象 → **失败变成可恢复**。

**② `recv_thread` 失败后【排空 socket】**（兜底）

```c
if (DTLS_OK != s32_ret) {
    ...
    (void)udp_drain(pst_session, DRAIN_MAX_PACKETS);   /* ★ MSG_DONTWAIT 循环读走 */
    t_dtls_retry_after = time(NULL) + u32_dtls_backoff; /* 指数退避 1→2→4→5s */
    return -1;
}
```
`poll` 不会再立刻返回 → 死循环在物理上不可能发生。

**③ `handle_offer` 完整重置会话**（修 Bug ②的触发条件）

| 动作 | 为什么必须 |
|---|---|
| `u32_generation++` | 让**进行中**的握手结果作废（否则新客户端会装上旧密钥）|
| `pair_swap_and_destroy()` | 旧 SRTP 密钥不能用 |
| `connect(fd, AF_UNSPEC)` | ★ **解除 `connect()` 绑定** —— 否则内核丢弃新客户端的包，换设备永远连不上 |
| `b_has_peer = 0` | 清对端记录，等新客户端第一包重建 |
| 清退避 + `u64_next_sequence = 0` | 新客户端要重新等关键帧，且序列号从头取 |

**④ `pst_pair` 加锁保护**（防 use-after-free）

`pst_pair` 被三个线程碰：HTTP 线程销毁、收包线程创建、发送线程读。
新增 `st_pair_lock` + `pair_acquire()` / `pair_swap()` 访问器；
销毁采用"**摘链 → 等 50ms → 销毁**"，避开"发送线程刚拿到指针"的窗口。

> ⚠️ **`dtls_session_reset()` 只能由 SSL 对象的【所有者】调用**
> （即收包线程）。`handle_offer` 在 HTTP 线程，它若直接 `SSL_free`，
> 而收包线程正在握手里用着这个对象 → **use-after-free**（随机崩溃）。
> 所以改成：HTTP 线程只置 `b_need_dtls_reset` 标志，
> 收包线程在持 `st_dtls_lock` 时消费它。

---

##### ★★★ Bug B：客户端断开 → ICMP 杀死收包线程（破坏性更大）

**症状（第二轮实测，用户完整操作序列）**：
1. Windows 连接 → 画面正常
2. 手机连接 → **两台都正常**（都能看）
3. **手机上点"停止"** → 手机画面停（预期）**但 Windows 的也停了**（❌ 不该）
4. **再想重新打开 → 完全没反应**（❌ 服务端已死）

**设备日志（决定性证据，只有两行）**：
```
13:30:05.958 [wrtc_rx] recvfrom(peek) 出错：Connection refused
13:30:05.958 [wrtc_rx] 收包线程退出          ← ★★★ 整个收包线程死了
13:30:06.088 [wrtc_tx] sendto 失败：Connection refused
```

**根因：把【瞬态 ICMP 错误】当成【致命错误】处理**

```c
/* ❌ 旧代码 */
ssize_recv = recvfrom(fd, buf, len, MSG_PEEK, ...);
if (ssize_recv <= 0) {
    if (EAGAIN == errno) continue;
    WLOG("recvfrom(peek) 出错：%s", strerror(errno));
    break;              /* ← ★★ 任何其它 errno 都退出线程！ */
}
```

**为什么客户端断开会产生 `ECONNREFUSED`**：

```
① dtls_session_handshake() 内部对共享 UDP socket 做了 connect()（关卡 3 坑 #10）
② 客户端（手机）关闭 → 它的端口不再监听
③ 我们后续往它发的包 → 对端内核回 ICMP Type 3 Code 3（Port Unreachable）
④ ★ Linux 对【已 connect 的 UDP socket】会把这个错误【排队】，
   在下一次 recv/send 时返回 → 我们读到 ECONNREFUSED
```

**★★★ 这就是内核的"ICMP 错误上报"机制** —— 它是**一次性的瞬态通知**
（只说明"刚才那个包没人收"），**socket 本身完全健康**。
正确做法是**清掉这个错误并继续**，而不是退出线程。

**旧代码的连锁反应**（解释了"为什么两台同时挂"）：
```
收包线程 break 退出
   → 再也没人 poll/recvfrom → ★ 服务端永久失聪
   → 所有客户端（Windows + 手机 + 未来任何新客户端）全部黑屏
   → "再次打开没反应"：HTTP 信令还活着（另一个线程），
      所以浏览器能拿到 answer，但 UDP 包永远无人接收 → 卡在 connecting
```

> ⚠️ **为什么第一轮测试没发现**：我的探针每次跑完就退出，而
> **第一个客户端**的 ICMP 错误恰好发生在……没有触发（探针没推流时
> 服务端不发包 → 不产生 ICMP）。
> **必须"先建立会话让服务端发包，再让客户端消失"才能触发。**
> 为此给 `webrtc_probe.c` 补了**合成帧推送线程**（原本只是文档里的承诺）。

###### 修复（四层，核心是「区分瞬态与致命」）

**① 分类处理 errno —— 瞬态的不退出线程**

```c
if ((ECONNREFUSED == errno) || (EHOSTUNREACH == errno) ||
    (ENETUNREACH == errno) || (ECONNRESET == errno) ||
    (ENETDOWN == errno) || (EHOSTDOWN == errno))
{
    /* ① 统计（新增 recv_icmp_errors 计数，便于排障） */
    pst_session->st_stats.u64_recv_icmp_errors++;
    pst_session->u32_consec_recv_errors++;

    /* ② 清掉"对端已死"的状态，让下一个包重建 peer */
    b_has_peer = 0; st_peer = {0};

    /* ③ 卸掉 SRTP 会话对（旧密钥的对端已经走了）*/
    pair_swap_and_destroy(...);

    /* ④ 标记 DTLS 需要复位（由收包线程自己消费）*/
    b_need_dtls_reset = 1;

    /* ⑤ ★ 解除 socket 的 connect —— 关键！
     *    不解绑的话内核会【持续】为这个死对端产生 ICMP，形成错误风暴 */
    connect(fd, AF_UNSPEC);

    continue;           /* ★ 不退出！ */
}

/* 只有真正的致命错误（EBADF / ENOTSOCK）才退出 */
WLOG("recvfrom(peek) 致命错误：%s —— 收包线程退出", strerror(errno));
break;
```

**② `poll` 的 `POLLERR` 也要进去处理**（★ UDP 的另一个大坑）

```c
/* ★ 关键：UDP 收到 ICMP 时，poll 返回的是 POLLERR，不是 POLLIN！
 *   如果代码只看 POLLIN，这个分支永远进不去
 *   → 错误被困在内核队列里 → 每次 poll 立刻返回 POLLERR → 忙等烧 CPU。
 *   所以 POLLERR/POLLHUP 时也要照常进 recvfrom 走一遍，
 *   让那次 recvfrom 返回 ECONNREFUSED 并在那里清理状态。*/
```

**③ 错误风暴保护**（区分"瞬态"与"socket 真坏了"）

```c
/* 成功收到一包 → 连错计数清零 */
pst_session->u32_consec_recv_errors = 0;

/* 连续上千次都还是错 → socket 真坏了（网卡被拔/socket 被关），才退出 */
if (pst_session->u32_consec_recv_errors > RECV_MAX_CONSEC_ERRORS) break;
```
> 正常的瞬态错误处理一次就好（解 connect + 摘 peer），连错会立刻归零。
> 阈值设大是**故意的** —— 小阈值会误杀正常工作中的线程。

**④ `sendto` 失败时也摘 peer**

```c
if ((ECONNREFUSED == errno) || (EHOSTUNREACH == errno) || (ENETUNREACH == errno)) {
    pst_session->b_has_peer = 0;   /* 别再往死对端发，避免错误风暴 */
}
```

###### ✅ Bug B 修复后实测

**本地复现测试**（`icmp_test.py` + 给探针补的合成帧推送）：

| 场景 | 修复前 | 修复后 |
|---|---|---|
| 客户端断开 | `收包线程退出` ❌ | 线程存活 ✅ |
| 断开后重连 3 次 | 全部失败 ❌ | **全部成功** ✅ |
| `dtls_ok` | 1（之后永久 0）| **4/4** |
| ICMP 错误 | 未统计（直接退出）| **正确统计并容忍**（3 次）|
| `frames_sent` | 冻结 | **持续增长**（80）|

**板子上完整复现用户操作序列**：

| 阶段 | 结果 |
|---|---|
| A. 客户端1 连接 | ✅ 出画面 |
| B. 客户端2 连接（手机）| ✅ 都正常 |
| C. 客户端2 **断开**（点停止）| 收包线程**存活** ✅ |
| D. 客户端1 是否受影响 | **不受影响**，继续推流（`frames=283`）|
| 断开后重连 3 次 | **全部成功** ✅ |
| `dtls_failed` / `收包线程退出` | **0 / 0** |
| `frames_sent` | **734**（持续增长）|

##### ⚠️ 为什么这些 bug 在开发机上测不出来

| 盲区 | 说明 |
|---|---|
| **只跑一次连接** | Bug A 的触发条件是**第二次** `handle_offer` |
| **探针不推流** | Bug B 需要服务端**先发包**才会产生 ICMP；不推流则测不到 |
| **不模拟客户端消失** | 探针是正常退出的（DTLS close_notify），不是"突然不见"|

**教训**：
1. 验证脚本必须覆盖**重复操作**（重连、刷新、换客户端）——
   单次流程跑一万遍也测不出"状态未复位"类 bug
2. 验证脚本必须覆盖**异常中断**（客户端猝死、拔网线、进程被 kill），
   而不只是"优雅退出"
3. **文档里承诺的测试能力要真的实现**（`webrtc_probe.c` 的头注释
   一直写着"合成假帧"，但代码里没有 —— 正是这个缺口让 Bug B 漏了）

#### ⚠️ 已知 gap

| Gap | 影响 | 何时补 |
|---|---|---|
| 未响应 PLI / NACK | 丢包后靠 1 秒一个的 IDR 自愈（局域网 0% 丢包下无感）| 关卡 7 |
| 只支持**单个**浏览器 | 第二个人打开会顶掉第一个 | 关卡 7 之后 |
| 未处理 `a=rtcp-mux` 的 RTCP | 我们不发也不收 RTCP | 关卡 7 |
| 静态文件服务无 keep-alive | 每次请求新建连接（信令请求少，无感）| 不需要 |

#### ✅ 开发机验证结果（全部通过）

**① 信令链路** —— `webrtc_client_probe.py`（代替 Chrome）

```
[2] POST /api/webrtc/offer
    ✅ 拿到 answer（740 字节，2ms）

[3] ★ answer 合规性检查
    ✅ v=0 / m=video / ice-ufrag / ice-pwd / fingerprint
    ✅ a=setup:passive  ← ★ DTLS 角色正确
    ✅ a=rtcp-mux / rtpmap H264 / packetization-mode=1
    ✅ a=candidate / a=end-of-candidates / a=ssrc + msid
    ✅ 换行符（0 个裸 LF，全 CRLF）

[5] STUN Binding Request
    ✅ 收到响应 84 字节  类型=0x0101  magic=0x2112A442   ← 关卡 2 生效

[6] DTLS 握手（openssl s_client，独立实现）
    New, TLSv1.2, Cipher is ECDHE-RSA-AES256-GCM-SHA384
    SRTP Extension negotiated, profile=SRTP_AES128_CM_SHA1_80
    ✅ DTLS 握手成功                                    ← 关卡 3 生效

[7] 服务端状态
    state: DTLS_DONE（握手完成，密钥已导出）
    dtls_ok: 1   dtls_failed: 0
```

**② 状态机流转**（服务端日志）

```
[webrtc] 会话已创建 ✅
[webrtc]   证书指纹: 29:7B:23:22:...
[webrtc] 收包线程已启动（监听 :42000）
[webrtc] 发送线程已启动（等 DTLS 握手完成）
   ↓ 收到 offer
[webrtc] ✅ answer 已生成（740 字节）
[webrtc]    PT=108  对端SSRC=1234567890  对端candidate 1 个
   ↓ 收到 DTLS ClientHello（MSG_PEEK 识别，不消费）
[dtls] cookie 校验通过，客户端地址已确认
[dtls] ★ DTLS 握手成功（ECDHE-RSA-AES256-GCM-SHA384）
[dtls] 已导出 SRTP keying material（60 字节）
[webrtc] ✅ SRTP 密钥已就绪
[webrtc]    发送会话: OK
[webrtc]    接收会话: OK（对端 SSRC=1234567890）   ← ★ 关卡4 的 gap 补上了
```

> ★ **最后一行是关卡 4 遗留 gap 的修复**：
> 那时对端 SSRC 未知 → `pst_recv = NULL`。
> 现在从 offer 的 `a=ssrc-group:FID` 解析出来了 → 接收会话也建起来了。

**③ 静态文件服务 + 安全**

```
首页:      HTTP 200, 15831 字节, Type: text/html; charset=utf-8
防目录穿越: HTTP 404（拒绝 URI 含 ".."）
```

#### 🔴 踩的坑

**`sscanf` 返回值是【成功赋值的说明符个数】，不是"全部匹配"**

```c
/* ❌ 错的 */
if (3 != sscanf(asz_req, "%15s %511s", asz_method, asz_uri))
/*   ↑ 格式串只有 2 个转换，最多返回 2 → 恒为真 → 所有请求都 400 */

/* ✅ 对的 */
s32_matched = sscanf(asz_req, "%15s %511s", asz_method, asz_uri);
if (s32_matched < 2) { ... }
```

**症状极具迷惑性**：日志里**连一行 `[http]` 都没打** →
看起来像"请求根本没到服务端"（会先去查防火墙/端口/绑定），
实际是解析第一步就返回了 400。

> ⚠️ **这是重犯**：`lib/net/rtsp/rtsp_protocol.c:98` 的注释里已经记过
> 同样的坑（`sscanf %*s` 那次）。教训：**写 `sscanf` 前先想清楚
> 格式串里有几个转换**，别凭"看起来该匹配 3 段"就写 3。

**其他两个**：
- 栈上分配约 170 KB 缓冲（`65536 + 32768×2 + 36864`）→ 改 `static`
  （单请求串行处理下安全；若将来改线程池必须换堆分配）
- `-Wshadow` 拦下内层与外层同名的 `asz_body` → 改名

#### 🛠️ 上板测试流程

```bash
# ① 交叉编译 + 推上板子
cd ~/rv1126b-ipc/app
make && adb push build/cam_media /userdata/
adb shell 'chmod +x /userdata/cam_media'

# ② 准备证书（★ 生产必须用固定证书 —— 自动生成的指纹每次变）
mkdir -p /userdata/webrtc
python3 ~/rv1126b-ipc/app/tools/net/webrtc/dtls/gen_dtls_cert.py \
    --out /userdata/webrtc/dtls
# ↑ 若在开发机跑，用 adb push 推上去

# ③ 推测试页面
adb push ~/rv1126b-ipc/app/tools/net/webrtc/session/static /userdata/webrtc/

# ④ 启动（★ --webrtc-ip 必须是浏览器能访问到的 IP）
adb shell 'killall cam_media 2>/dev/null'
adb shell 'cd /userdata && nohup ./cam_media \
    --webrtc --webrtc-ip 192.168.0.158 \
    --webrtc-cert /userdata/webrtc/dtls.crt \
    --webrtc-key  /userdata/webrtc/dtls.key \
    --webrtc-static /userdata/webrtc/static \
    > /userdata/log/cam.log 2>&1 &'

# ⑤ 开发机验证信令（不需要浏览器）
python3 ~/rv1126b-ipc/app/tools/net/webrtc/session/webrtc_client_probe.py \
    --host 192.168.0.158 --http-port 8000

# ⑥ ★ Chrome 打开
#    http://192.168.0.158:8000/
#    建议同时开 chrome://webrtc-internals 看细节

# ⑦ 看设备端状态
curl http://192.168.0.158:8000/api/webrtc/status
```

#### 🔍 黑屏时的排查顺序

页面上的「统计」面板已内建关键诊断。按下面顺序看：

| 现象 | 说明 | 查什么 |
|---|---|---|
| `ICE connection: failed` | ICE 不通 | `<--webrtc-ip>` 填对了吗？防火墙？ |
| `connectionState: failed` | DTLS 失败 | 设备日志有没有 `[dtls] ★ 握手成功` |
| 连上了但 `framesDecoded = 0` 且 `packetsReceived > 0` | ★ **包到了但解不出** | PT 对吗？`profile-level-id` 对吗？参数集有吗？ |
| 连上了但 `packetsReceived = 0` | 包没到 | 设备的 `packets_sent` 是否 > 0？SRTP 加密是否失败？ |
| `framesDecoded` 涨但画面黑 | 解码 OK 但没渲染 | `video.srcObject` 绑上了吗？看 `track` 事件日志 |
| 花屏后 1 秒自愈 | 丢包 + 无 NACK | 关卡 7 的活（正常的 gap）|
| ★ **第一次正常，之后永久卡住** | **DTLS 会话未复位 → 忙等死循环** | 见下面的「三条速判」 |
| ★ `dtls_failed` 达到百万级 | 同上 | 同上 |

##### ★ 四条速判（问服务端就能定位，不用看浏览器）

```bash
curl -s http://<板子IP>:8000/api/webrtc/status
```

| 看这个字段 | 正常值 | 异常含义 |
|---|---|---|
| `dtls_failed` | **0** | > 1000 → **死循环**（会话未复位，Bug A）|
| `recv_dtls` | 每次连接 **+2** | 每次 +上万 → **死循环**（反复 peek 同一个包）|
| `frames_sent` | **持续增长** | 冻结 → 发送线程被饿死 |
| `recv_icmp_errors` | 小幅增长后**停住** | **持续猛涨** → 往死对端发包（`b_has_peer` 没清）|

**★ 还有一条最重要的判据在日志里**：

```bash
adb shell 'grep -c "收包线程退出" /userdata/log/cam.log'
```
- **必须是 0**（除正常退出外）。只要出现 → **收包线程已死**，
  服务端永久失聪 → 所有客户端都黑屏、且"重新打开没反应"（Bug B）。
- 这是**破坏性最大**的故障形态，因为它同时干掉所有已连接的客户端。

> ★★ **教训**：验证脚本必须覆盖**重复操作**（重连/刷新/换设备）
> **和异常中断**（客户端猝死、拔网线、kill -9）。
> 单次"优雅退出"的流程跑一万遍也测不出这两类 bug。
> 上板前后都应该**连续跑 3~5 次 + 中途强杀客户端**再下结论。

##### 信令

自定义极简 HTTP（2 个路由，**不用 WHEP** —— WHEP 只覆盖单向，双向通话不够）：
```
POST /api/webrtc/offer   { "sdp": "<browser offer>" } → { "sdp": "<answer>" }
POST /api/webrtc/candidate  { "candidate": "..." }
```

#### ✅✅ 真实浏览器验收通过（2026-09-20，Windows Chrome + 手机）

**用户操作序列**（Bug A/B 修复后重测）：

| 步骤 | 操作 | 结果 |
|---|---|---|
| 1 | Windows Chrome 打开 `http://192.168.0.158:8000/` | ✅ 出画面 |
| 2 | 手机浏览器打开同一地址 | ✅ 出画面 |
| 3 | 手机上点「停止」 | ✅ 手机停（预期）；**Windows 不受影响，继续播放** |
| 4 | 重新打开新连接 | ✅ **正常**（不再"没反应"）|

**服务端运行数据**（累计约 2 分钟，多轮连接）：

```json
{
  "offer_received": 12,  "dtls_ok": 12,  "dtls_failed": 0,
  "recv_icmp_errors": 9,                 ← ★ 被正确容忍（修复前会杀死线程）
  "frames_sent": 11557,  "packets_sent": 138747,  "bytes_sent": 188084557,
  "send_errors": 1,                      ← 仅客户端断开瞬间那一次
  "recv_srtp": 1636                      ← 浏览器发的 SRTP（RTCP 反馈）
}
```

**关键判据全部达标**：

| 判据 | 值 | 说明 |
|---|---|---|
| `dtls_ok` / `dtls_failed` | **12 / 0** | 12 次连接全部握手成功 |
| `收包线程退出`（日志） | **0** | ★ 线程始终存活（Bug B 修复的核心证明）|
| `frames_sent` | **11557** 且持续增长 | 推流从未中断 |
| `recv_icmp_errors` | **9**（小幅） | ★ 客户端断开产生的 ICMP 被容忍，**没有形成风暴** |
| 日志规模 | 2013 行 / 256KB | 无刷屏（修复前 4.5 万行/秒）|

> ★ **最有说服力的一条**：`recv_icmp_errors=9` 而 `收包线程退出=0`。
> 这 9 次 ICMP 错误正是"手机点停止"等客户端断开事件产生的 ——
> 修复前**任意一次**都会让收包线程退出、整个服务端永久失聪。
> 现在它们只是被计数、清理、然后继续服务。

**验收结论**：✅ Chrome 出画面 + 手机出画面 + **客户端断不影响其他客户端** +
**断开后重连正常** + 日志无异常增长

---

### ✅ 关卡 7：RTCP 闭环（PLI / NACK）（2026-09-20 完成，实耗 1 天）

**目标**：弱网下能恢复（面试武器②的核心证据）—— ✅ **代码完成 + 开发机全链路验证通过**

**⭐ 只需做响应方**（浏览器做检测/请求）：

| 机制 | 做什么 | 钩子 |
|---|---|---|
| **PLI / FIR** | 收 PLI → 插 IDR | ✅ `video_encoder_request_idr()` |
| **NACK** | 收 NACK → 从缓冲重传 | ✅ 自建环形缓冲（256 槽）|
| **RR** | 收 RR → 记录丢包率/抖动 | ✅ 只记录，码率调整留给关卡 8 |

#### 文件清单（新增）

| 文件 | 作用 |
|---|---|
| `app/lib/net/webrtc/rtcp/rtcp_packet.{h,c}` | ★ RTCP 解析/构造（NACK/PLI/FIR/RR）|
| `app/lib/net/webrtc/rtcp/rtcp_nack_buffer.{h,c}` | ★ NACK 重传环形缓冲（256 槽 ≈ 400KB）|
| `app/lib/net/webrtc/rtcp/rtcp_test.c` | 单测 **87 项**（宿主机可跑，ASan/UBSan）|
| `app/tools/net/webrtc/rtcp/srtcp_e2e_test.c` | ★★ SRTCP 端到端 **40 项**（密文进→回调出）|
| `app/lib/net/srtp/srtp_session.{h,c}` | 新增 SRTCP 接口 + `srtp_session_create_ex()` |
| `app/lib/net/webrtc/dtls_srtp/dtls_srtp.{h,c}` | 新增 RTCP 专用会话（`pst_send_rtcp`/`pst_recv_rtcp`）|
| `app/lib/net/webrtc/session/webrtc_session.c` | 收包分流加 RTCP 分支 + 重传 + IDR 钩子 |
| `app/src/media_pipeline.c` | 接上 `fn_request_idr` 回调（依赖反转）|

#### ⭐⭐ 四个核心设计点

**① RTCP 与 RTP 共端口 → 只能靠【内容】分流（RFC 5761 §4）**

```c
if (0 != srtp_is_rtcp_packet(au8_buf, len)) {
    /* 第 1 字节 ∈ [192,223] → RTCP（SRTCP 密文）
     * ★★ 必须先 SRTCP 解密，再解析 —— 顺序反了会得到垃圾 */
} else {
    /* 其他 → RTP / SRTP 媒体 */
}
```

**为什么靠 PT 能区分**：RTP 的第 2 字节是 `M(1位) + PT(7位)`，**PT 只有 7 位 → 最大 127**；
而 RTCP 的第 2 字节是完整 8 位 PT，已定义类型全在 **192~223**。

> ⚠️ 128~191 是 RFC 5761 说的"冲突区"（理论上两者都可能）。
> 实际对应 PT=0~63 带 marker —— 静态载荷类型，不会用于 H.264 动态映射。

**② ★★★ RTCP 必须用【独立的 SRTP 会话】（实测踩的大坑）**

libsrtp 处理 RTCP 时用**包自己的 sender SSRC** 查找 stream：

```c
/* libsrtp srtp/srtp.c :: srtp_protect_rtcp_mki() */
stream = srtp_get_stream(ctx, hdr->ssrc);   /* ← 是【浏览器】的 SSRC！*/
if (stream == NULL) {
    return srtp_err_status_no_ctx;          /* ← 错误码 13 */
}
```

我们的媒体会话是 `ssrc_specific`（= 我们自己的视频 SSRC），
RTCP 的 sender SSRC 是浏览器的 → **当然不匹配** → **错误码 13**。

**症状极具迷惑性**：
- RTP 发送完全正常（`srtp_protect` 用媒体 SSRC，匹配）
- 单独加解密 RTCP 却总是失败，错误码 13（"没有上下文"）
- 看起来像"SRTCP 没编进去"或"libsrtp 版本问题"

**解法**：RTCP 会话用 `ssrc_any_outbound`（允许为任意发送方 SSRC 动态插入 stream）

```c
if (0 != b_for_rtcp) {
    st_pol.ssrc.type  = ssrc_any_outbound;   /* ★ RTCP */
    st_pol.ssrc.value = 0u;
} else {
    st_pol.ssrc.type  = ssrc_specific;       /* 媒体：保持严格校验 */
    st_pol.ssrc.value = u32_ssrc;
}
```

> ⚠️ **不能把媒体会话也改成 `any_outbound`** ——
> 那会失去"SSRC 必须匹配"的校验，串流不再被拦。
> 所以**必须两个独立会话**：密钥相同（同方向），SSRC 策略不同。

**③ 重传缓冲必须存【加密前】的明文包**

```
存【明文 RTP】 → 重传时再调一次 srtp_session_protect()   ✅
存【密文 SRTP】 → 直接重发                                  ❌
```

**为什么**：`srtp_protect()` 的加密是**有状态**的 —— 内部包计数器参与生成 IV。
同一个 SEQ 加密两次 → IV 不同 → 密文不同。所以**密文不能直接重发**，
唯一正确的方式是"重新走一遍加密"，这要求 `allow_repeat_tx=1`。

> ⚠️ 若存加密后的包重发：对端解密时认证失败（IV 对不上）
> → 表现为"重传了但画面还是花"，而统计上"重传成功"却在涨 —— **极具迷惑性**。

**④ IDR 请求必须【节流】**

浏览器画面严重损坏时会**高频**发 PLI（可能每几毫秒一个）。不加节流会形成死亡螺旋：

```
每个 PLI 都插 IDR
  → IDR 是普通帧的 5~10 倍大小（1080p 约 130KB vs 15KB）
  → 瞬时码率暴涨 → 网络更堵 → 丢包更严重
  → 画面更坏 → 浏览器发更多 PLI
  → 链路彻底锁死
```

**节流策略**：`NACK_IDR_MIN_INTERVAL_MS = 200`
（IDR 从请求到发出要 30~100ms；200ms 让上一个大 IDR 有时间传完，
同时比 GOP(1000ms) 快 5 倍 —— 用户感知仍是"立刻恢复"）

#### 🔴 单测抓出的两个真 bug（★ 都是"看起来在工作"的类型）

**Bug ① 反馈包长度检查用错基准**

```c
/* ❌ 错的：u32_body 【不含】4 字节 RTCP 头 */
if (u32_body < RTCP_FB_HEADER_BYTES)   /* 12 —— 那是含头的总长！*/
```

PLI 在线路上是 12 字节 → 包体只有 **8** 字节 → 被误判"太短"丢弃。
而 NACK（包体 12 字节）**恰好通过**。

**症状**：**PLI 永远收不到**（浏览器请求关键帧没反应），**而 NACK 却正常工作**
→ 看起来像"PLI 逻辑没写对"，实际是长度检查的基准错了。

**修正**：新增 `RTCP_FB_BODY_MIN_BYTES = RTCP_FB_HEADER_BYTES - RTCP_HEADER_BYTES = 8`，
并把这个坑写进宏的注释。

**Bug ② 空 RR 不上报**

```c
/* ❌ 错的 */
if (0u == u32_got_blocks) return;      /* 空 RR 直接返回，回调不触发 */
```

**为什么这是严重错误**：RFC 3550 §6.1 要求 RTCP 必须**复合**，
且第一个子包**必须**是 SR 或 RR。浏览器在没有媒体要报告时
（单向接收、只发 RR 当复合包头）就发**空的 RR** ——
**这是最常见的形态，不是异常**。

**修正**：照常统计 + 回调（`u32_count = 0`），由回调方决定要不要做事。

#### ✅ 验证结果（开发机，三层）

**第 1 层：RTCP 解析 + NACK 缓冲单测**（`rtcp_test.c`）

```
全部通过：87 项断言   （ASan + UBSan 零报错）
```
覆盖：NACK 单块/多块、**BLP 位序**（最低位 = PID+1）、序号回绕、PLI 往返、
**复合包遍历**、未知类型容错、版本/长度非法、padding、RR（含 RC 撒谎）、
缓冲命中判定（★ 同下标不同序号必须未命中）、10000 包压力。

**第 2 层：SRTCP 端到端**（`srtcp_e2e_test.c`）★ 这层才是关键

```
全部通过：40 项断言
★ 证明：密文进 → 解密 → 解析 → 回调，全链路通
```

覆盖：**RTCP/RTP 判据**（含 marker 位边界）、SRTCP 加解密往返
（**+14 字节** = 4 索引 + 10 标签）、**篡改必须被认证拒绝**、
**模拟浏览器发 NACK**（PID+BLP 展开）、**复合包（空 RR + PLI）整体加密**。

> ★ **为什么必须做第 2 层**：C 单测验的是**明文** RTCP 解析 —— "自己验自己"。
> 真实链路里浏览器发的是**SRTCP 密文**，中间有 3 个独立的、**都会静默失败**的点：
> 判据错 / 加解密不配对 / 解密后偏移错。
> **第 2 层正是发现了 `ssrc_specific` 导致的错误码 13** ——
> 这个问题在第 1 层完全测不出来（第 1 层不涉及 libsrtp 的 SSRC 查找）。

**第 3 层：Gate 6 回归**（确保没把已有的搞坏）

```
5 次连续连接全部成功，dtls_failed=0，断开重连正常，收包线程存活
```

#### 🛠️ 上板验证（待浏览器实测）

状态接口现在返回关卡 7 的全部计数：

| 字段 | 含义 | 正常表现 |
|---|---|---|
| `recv_srtcp` | 收到的 SRTCP 包数 | 连上后**持续增长**（浏览器定期发 RR）|
| `rtcp_rr` | 收到 RR 数 | 每几秒 +1 |
| `rtcp_pli` | 收到 PLI 数 | 画面正常时 0；丢包时增长 |
| `rtcp_nack_blocks` | NACK 块数 | 局域网 0；弱网增长 |
| `nack_retransmitted` | 成功重传包数 | 弱网下增长 |
| `nack_miss` | 重传未命中 | 少量正常（太旧的包）|
| `idr_requested` | 因 PLI/FIR 插 IDR 次数 | 丢包时增长 |

**验收**：`tc netem` 注丢包，对比开/关 NACK 的画面差异

```bash
# 板上执行（busybox 可能无 tc；备选：开发机侧用 iptables/中间机）
tc qdisc add dev eth0 root netem loss 5%
```

---

### ✅ 关卡 8：多客户端支持（2026-09-20 完成，实耗半天）

> ★ 这个关卡原本排在拥塞控制之后。
> 但实测暴露了一个**必须先修的架构问题**，所以提前做。

**目标**：多个浏览器能**同时**观看，互不干扰

#### 🔴 实测暴露的问题（用户操作序列）

```
① Windows 连上     → 画面正常
② 手机连上         → 也正常
③ ★ 但 Windows 的画面【断了】
```

**服务端日志（决定性）**：
```
14:08:35  answer 已生成      ← Windows
14:10:34  answer 已生成      ← 手机（触发"完整重置"）
之后      offers=2 dtls_ok=2 frames 只增一份 → 只有手机那路在跑
```

#### 根因：单 socket + 单会话 ⇒ 物理上不可能同时

```
浏览器 A ──UDP──►  板子 socket :42000  ◄──UDP── 浏览器 B
                       ↑
                   只有一个 socket
```

- ICE 要求 DTLS/SRTP/STUN **共用一个端口**（RFC 8445 §7，关卡 6 的核心设计）
- 而 `dtls_session_handshake()` 会对该 socket 做 **`connect()`**（关卡 3 坑 #10）
- **一旦 connect，内核只接受该对端的包** → 浏览器 B 的 ClientHello 进不来
- 关卡 6 修的「完整重置」（`connect(AF_UNSPEC)` 解绑）让 B **能**握上手，
  但代价是**销毁 A 的会话** → A 断流

> ★ 这是**架构层面的硬约束，不是 bug**。
> 单 socket + 单会话 ⇒ 要么 A 要么 B。

#### 解法：每个客户端一个独立 socket（独立端口）

```
浏览器 A ──UDP──►  板子 socket :42000  → webrtc_session #1
浏览器 B ──UDP──►  板子 socket :42001  → webrtc_session #2
浏览器 C ──UDP──►  板子 socket :42002  → webrtc_session #3
```

★ 这正是 **ICE 的标准做法** —— 每个 peer 一个 candidate，
所以 answer SDP 里本来就可以回不同端口（`u16_candidate_port` 取会话实际端口）。

★ **媒体分发零改动**：`stream_queue` 本就支持多消费者
（每消费者独立 sequence 进度 + 帧引用计数保护）。

#### 文件清单（新增/改动）

| 文件 | 作用 |
|---|---|
| `app/lib/net/webrtc/server/webrtc_server.{h,c}` | ★ 多会话管理器（槽位/端口/回收）|
| `app/tools/net/webrtc/server/multi_client_probe.py` | ★ 多客户端并发验证脚本 |
| `app/lib/net/webrtc/http/webrtc_http.{h,c}` | 双模式：`_create`（单）/ `_create_multi`（多）|
| `app/lib/net/srtp/srtp_session.c` | ★ 修复 `srtp_init()` 竞态（`pthread_once`）|
| `app/src/media_pipeline.c` | 改用 `webrtc_server` |
| `app/tools/net/webrtc/session/webrtc_probe.c` | 加 `WEBRTC_PROBE_MULTI=1` 环境变量 |

#### ⭐⭐ 三个核心设计点

**① 会话生命周期：靠【空闲超时】回收，不靠"新 offer 顶掉旧的"**

```
① HTTP 收到 offer → webrtc_server_acquire()
② 回收过期会话 → 找空闲槽位 → 从 base 端口递增尝试绑定 → 创建+启动
③ 运行（DTLS → SRTP → 推流）
④ 回收：距离最后一次【收到该客户端的包】超过 15 秒
```

> ⚠️ **为什么不能"收到新 offer 就销毁旧会话"**：
> HTTP 层**无法识别客户端身份**（无 cookie/session id）。
> "刷新页面"与"新客户端"在服务端看来完全一样。
> → 所以用**空闲超时**：谁不再发数据，谁就过期。

> ★ 顺带修掉一个隐性问题：浏览器刷新时**不会立刻顶掉自己的旧会话**。

**② 活跃判据必须用【收到的量】，不能用【发出的量】**

```c
/* ❌ 错的（实测踩到）*/
b_active = (recv_total 变了) || (frames_sent 变了);
```

`frames_sent` 是**我们发出去**的量 —— 发送线程只要会话在 STREAMING
就一直在推，**与"客户端还在不在"完全无关**。

**后果**：客户端早就跑了，会话却永远"看起来活跃" → 永不回收
→ 8 个槽位耗尽 → 新客户端被拒。**症状是"用一会儿就连不上，重启才好"**。

**正确判据**：`recv_total`（收到客户端包的累计数）。
浏览器即使不看画面也会定期发 RTCP RR（1~5 秒一个），
所以"长时间收不到任何包" = 客户端真的走了。

**③ 定时触发点：`reap()` 必须在【多处】被调用**

```c
webrtc_server_acquire()      → reap()   /* 有新客户端时（最需要腾槽位）*/
webrtc_server_get_aggregate() → reap()  /* 有人查 status 时（运维的自然查看点）*/
```

> ⚠️ **只挂在 `acquire()` 上是个 bug**（实测踩到）：
> "没有新 offer 时永远不会回收" → 客户端全断开后 8 个槽位一直被占着
> → 新客户端来一个拒一个，且 `expired` 计数永远是 0（看起来像逻辑没生效）。

#### 🔴🔴 多客户端引出的三个 bug（★ 都是"单客户端测不出来"的）

**Bug ① `slot_destroy_session()` 双重释放 → 进程崩溃**

```
[webrtc] 回收空闲会话（超时）
double free or corruption (out)      ← SIGABRT，进程直接挂
```

**根因**：`reap()` 分两遍（锁内摘链 / 锁外销毁），但摘链那个函数
**自己又调了一次 `webrtc_session_destroy()`** → 第二遍又销毁一次。

> 为什么分两遍：`webrtc_session_destroy()` 会 **join 收包/发送线程**
> （几十毫秒）。持着服务器大锁做这件事会阻塞所有 HTTP 请求
> → 表现为"status 页面卡住"。

**修正**：把函数改名为 `slot_detach_session()`，**只摘链 + 清元数据**
（纯指针操作，极快），真正的销毁交给调用方在锁外做。

**Bug ② `srtp_init()` 竞态 → 第二个会话建 SRTP 失败**

```
[dtls_srtp] 创建发送会话失败         ← 只有多客户端时出现
[webrtc] ❌ 从 DTLS 会话建 SRTP 会话对失败
```

**根因**：`srtp_global_init()` 用的是裸 `static int32_t s32_inited`：

```c
/* ❌ 不是线程安全的 */
static int32_t srtp_global_init(void) {
    static int32_t s32_inited = 0;
    if (s32_inited) return 0;
    if (srtp_init() != srtp_err_status_ok) return -1;
    s32_inited = 1;          /* ← 两个线程可能【同时】走到这里 */
    return 0;
}
```

多客户端时，两个 DTLS 收包线程会**并发**建 SRTP 会话：
- 两者可能**同时**看到 `s32_inited == 0` → 都调 `srtp_init()`
- 更糟：A 刚写完 `s32_inited = 1` 就返回，而 B 已经通过了检查、
  `srtp_init()` 还没跑完 → B 拿到"初始化未完成"的上下文 → 建会话失败

**症状极具迷惑性**：单客户端一切正常，多客户端时**第二个**会话失败 ——
看起来像"密钥问题"或"libsrtp 有 bug"。

**修正**：用 `pthread_once` —— POSIX 保证回调只执行一次，
**且其它线程会等待它执行完毕**（这正是我们需要的语义：
不只是"不重复执行"，还要"等它做完"）。

**Bug ③ `double free` 之外还有：失败后仍打印成功**

```
[webrtc] ❌ 从 DTLS 会话建 SRTP 会话对失败
[webrtc] ✅ SRTP 密钥已就绪（对端 SSRC=1234567890）   ← 混在一起，误导读日志的人
```

（这是多会话并发时日志交错导致的观感问题；根因是 Bug ②，
修掉②后不再出现。但值得记住：**并发场景下日志会交错，不要靠"相邻行"推断因果**。）

#### ✅ 验证结果（开发机）

**多客户端并发**（`multi_client_probe.py`）

```
[0] 初始状态：mode=multi  clients=0
[1] 并发建立 4 个连接…
[2] c0: ✅ 端口 42002  DTLS 成功
    c1: ✅ 端口 42001  DTLS 成功
    c2: ✅ 端口 42000  DTLS 成功
    c3: ✅ 端口 42003  DTLS 成功

✅ ★★ 所有客户端拿到【不同的 UDP 端口】：[42000, 42001, 42002, 42003]
      → 证明每个客户端一个独立 socket（多会话生效）
✅ 全部 4 个客户端都握手成功
✅ 服务端创建了 4 个会话
```

**空闲回收**（等 18 秒后查 status）

```
clients=0  created=4  expired=4  free=8
★ 期望：expired=4, clients=0  → 回收生效
进程：✅ 存活（不再 double free）
ASan：✅ 0 报错
```

**回归**（确保没把前面搞坏）

| 项目 | 结果 |
|---|---|
| 单会话模式（探针默认） | ✅ 3 次连接全通过 |
| RTCP 单测 | ✅ 87/87 |
| SRTCP 端到端 | ✅ 40/40 |
| 交叉编译 | ✅ 0 error 0 warning |

#### 🛠️ 上板验证

```bash
curl -s http://192.168.0.158:8000/api/webrtc/status | python3 -m json.tool
```

多会话模式下新增的字段：

| 字段 | 含义 | 正常表现 |
|---|---|---|
| `mode` | `multi` / `single` | 产品应为 `multi` |
| `clients` | 当前活跃会话数 | 浏览器连上后 +1 |
| `max_clients` | 上限（8） | — |
| `free_slots` | 空闲槽位 | 会话回收后回升 |
| `created` | 累计创建会话数 | 每次新 offer +1 |
| `expired` | 因空闲超时回收数 | 断开 15 秒后增长 |
| `c0`/`c1`/… | **每路摘要**（端口/状态/帧数/收包）| 看"哪一路在动" |

**验收**：Windows + 手机**同时**打开 → 两边都有画面，互不影响

#### ✅✅ 真实浏览器验收通过（2026-09-20）

**用户结论**：Windows + 手机同时连接，两边都正常，互不影响。

**服务端实测数据**（多次连接 + 刷新后的累计）：

```json
{
  "mode": "multi",  "clients": 1,  "max_clients": 8,  "free_slots": 7,
  "created": 6,          ← 测试过程中建了 6 次连接
  "expired": 5,          ← ★ 5 个被空闲回收（回收机制确实在工作）
  "c0": { "port": 42004, "state": "STREAMING", "frames": 566,
          "packets": 7516, "recv": 70 },
  "stats": {
    "dtls_ok": 1, "dtls_failed": 0,
    "frames_sent": 566, "packets_sent": 7516, "bytes_sent": 10184805,
    "recv_srtcp": 57,    ← ★★ RTCP 通道打通了（关卡 7 生效）
    "rtcp_rr": 57,       ← 浏览器的 RR 全部收到
    "rtcp_pli": 0,       ← 画面正常 → 无关键帧请求（符合预期）
    "nack_requested": 0, "nack_retransmitted": 0, "nack_miss": 0,
    "recv_icmp_errors": 1,   ← 客户端断开产生的 ICMP 被容忍
    "send_errors": 0
  }
}
```

**三个关键判据全部达标**：

| 判据 | 值 | 说明 |
|---|---|---|
| `mode` / `clients` | `multi` / 多路同时 | ★ 关卡 8 生效（不再互相顶掉）|
| `created=6` / `expired=5` | 回收在跑 | ★ 会话生命周期正常（刷新不留残留）|
| **`recv_srtcp=57` / `rtcp_rr=57`** | **RTCP 通了** | ★★ 关卡 7 生效 —— 这是之前一直是 0 的字段 |
| `rtcp_pli=0` | 画面正常 | 无丢包 → 浏览器不请求关键帧（符合预期）|
| `send_errors=0` / `nack_miss=0` | 链路干净 | — |

> ★ **`recv_srtcp` 从 0 变成 57 是最有说服力的一条**：
>   它证明 SRTCP 加解密（那个错误码 13 的坑）真的修好了，
>   浏览器的 RTCP 反馈现在能真正被我们收到并解析。
>
> ★ **`expired=5`** 证明"空闲超时回收"在工作 ——
>   用户测试时多次打开/刷新/切换设备，旧会话都干净退场了。
>   这正是关卡 8 相对于"新 offer 顶掉旧的"的核心改进。

#### ⚠️ 已知 gap

| Gap | 影响 | 何时补 |
|---|---|---|
| **回收集中在 acquire/status 两个触发点** | 若"客户端不来 + 没人查状态"，槽位会占着（内存 400KB×8=3.2MB，无害）| 槽位若提到 32 个，应加后台定时线程 |
| **每客户端 400KB NACK 缓冲** | 8 客户端 = 3.2MB | 可按需调 `NACK_BUFFER_DEFAULT_SLOTS` |
| **端口范围固定 base..base+7** | 与其他服务冲突时可能绑定失败 | 失败会返回 503，不会崩 |
| **没有每路独立码率** | 所有会话共享同一码流（这是设计选择，也是 IPC 的常态）| 如需分级，要加转码（代价大）|

#### ⚠️ 已知 gap（关卡 7 第一版）

| Gap | 影响 | 何时补 |
|---|---|---|
| **不发 RTX** | 重传用【原 SSRC + 原 SEQ】（浏览器按 SEQ 归位，能正确处理），但少数严格实现可能期望 RTX | 可选优化 |
| **不发 RR** | 我们只收不发，浏览器不知道我们的接收质量 | 关卡 8 |
| **不做码率调整** | RR 只记录不响应 | 关卡 8 |
| **仍只支持单客户端** | 第二个浏览器会顶掉第一个 | 需引用计数重构 |

---

### 🔄 关卡 9：拥塞控制（GCC）

**目标**：带宽变化时自动调码率

**核心洞察**：**GCC 用「延迟梯度」而非「丢包」感知拥塞** —— 等看到丢包时队列已满，降速太晚。

**相对延迟差分（消掉时钟偏差）**：
$$\Delta d_i = (t^{arr}_i - t^{arr}_{i-1}) - (t^{send}_i - t^{send}_{i-1})$$
| $\Delta d_i$ | 含义 |
|---|---|
| ≈ 0 | 畅通 |
| > 0 | **包越走越慢 → 队列在堆积** |
| < 0 | 队列消散，有余量 |

#### 步骤进度

| 步骤 | 状态 | 单测 |
|---|---|---|
| ① RTP 头扩展（transport-cc） | ✅ | 编译通过 |
| ② TWCC 反馈解析 | ✅ | **67/67** |
| ③ 延迟梯度 + Kalman + 过载检测 | ✅ | **44/44** |
| ④ 码率控制（AIMD + 状态机） | ✅ | **141/141** |
| ⑤ 令牌桶 pacing | ✅ | **50/50** |
| ⑥ SDP 协商 + 接线 session + 接编码器 | ✅ | **SDP 121/121** |
| ⑦ 上板验证 + 参数调优 | ✅ **完成**（`estimate` ±5µs，`over/under`=0/0）| |

#### ⚠️⚠️ 关键决策：用 FMT=15（draft），不是 RFC 8888

**这是本关最容易踩的坑，而且症状是「静默失效」**。

| 方案 | RTCP PT | FMT | 编码方式 |
|---|---|---|---|
| RFC 8888（正式标准）| 205 | **11** | 逐包 16 位字段 |
| draft-holmer-rmcat-transport-wide-cc-extensions-01 | 205 | **15** | **chunk 压缩**（RunLength / StatusVector）|

**Chrome / Firefox / pion 全部用 FMT=15 的 draft 版**。

⚠️ 如果按 RFC 8888 实现 FMT=11：浏览器发来的是 15，我们只认 11
→ **反馈被静默丢弃** → 收不到任何带宽信息 → 码率永远不动。
而且**不报错、不崩溃**，只是"拥塞控制不工作"，极难排查。

#### ⚠️ TWCC 反馈里没有包大小

反馈只给「收到没、什么时候到」，**不给 size**。

后果：算不出"收到了多少字节" → 算不出接收码率 → **减码率就没基准**（详见下条）。

所以必须有**发送侧记录表** `gcc_send_history`（seq → 出发时刻 + 字节数）：
- 容量 512（≈1.2 秒 @ 4Mbps，需要覆盖一个反馈往返周期）
- 用**直接索引**（`seq % 512`）而非哈希 —— 序号单调递增，正好能用
- ⚠️ 序号会**回绕**（16 位），所以"同一代"判断必须按**模差值**：
  `diff = (查询序号 - 槽位序号) mod 65536`，只有 `0 ≤ diff < 容量` 才算命中
  （写错会让 512 个包前的旧记录被当成有效数据 → RTT 全错但**不报错**）

#### ⭐⭐ 最反直觉的一点：减码率减的是「接收码率」不是「target」

直觉写法：`target = 0.85 × target` ← **错**

GCC：`target = 0.85 × received_rate`

**为什么**（假设真实瓶颈 1 Mbps，但 target 已涨到 4 Mbps）：

| 用 target 减 | 用 received_rate 减 |
|---|---|
| 4.0 → 3.4 → 2.9 → 2.5 → 2.1 → 1.8 → 1.5 → 1.3 → 1.1 | 4.0 → **0.85** |
| ★ 要降 **8 次**才接近瓶颈 | ★ **一次到位** |
| 这 8 个周期链路一直过载 → 持续卡顿 | 下个周期就能稳步回升 |

★ 根本原因：**接收码率是"链路真实交付了多少"的证据**，真实可用带宽 ≥ 它。
而 target 是我们"希望的"值，可能早就脱离实际。

#### 状态机（防锯齿的关键）

| 当前状态 | 收到 OVER | 收到 NORMAL | 收到 UNDER |
|---|---|---|---|
| **INCREASE** | → DECREASE | → INCREASE | → HOLD |
| **DECREASE** | → DECREASE | → **HOLD** | → **HOLD** |
| **HOLD** | → DECREASE | → INCREASE | → HOLD |

★★ **重点在 DECREASE 行**：降过一次后即使恢复正常也**不立刻回升**，先进 HOLD 观察。

★ **HOLD 状态下什么都不做** → `target` 保持不变 → 这就是"冷却期"。

⚠️ 如果省掉 HOLD（直接 `if(OVER) ×0.85; if(NORMAL) ×1.05;`）：
系统**能跑**，但会**锯齿震荡** —— OVER 通常连续出现好几次（队列排空需要时间），
连续降好几次 → 降过头 → UDP 空档 → NORMAL → 又猛增 → 再 OVER……

#### 增码率的两种模式

| 情况 | 方式 | 公式 |
|---|---|---|
| 刚降过，正好在承载点 | **加性增** | `target + max(1000, α × 单包比特)` |
| 正常巡航 | **乘性增** | `target × 1.08^(经过秒数)` |

$$\alpha = 0.5 \times \min\left(\frac{\Delta t}{100\text{ms} + RTT},\ 1\right)$$

★ 除以 `100ms + RTT`：这是我们**能感知到反馈所需的时间**，增量按一个往返周期分摊，
否则会在"效果还没回来"时连续加 → 叠加冲过头。

★ 选哪种：看"最近一次降到的码率"与"现在实测码率"是否吻合（差 < 3σ）。

#### ⚠️⚠️ 我们相对 pion 修的两个 bug（都是"不变式不成立"）

**Bug A：丢包路初始值把码率钉死**

pion 把丢包路初始化为 `initialBitrate`。而 `最终 = min(延迟路, 丢包路)`
→ 如果丢包路**一直没被喂**（浏览器还没发丢包统计），它就永久钉在 initial
→ **码率无论如何都涨不过初始值**。

⚠️ 极难排查：延迟路日志显示"我正在增码率"，但实际生效的码率纹丝不动。

★ 修正：初始设为**上限**（不构成约束），等真收到丢包样本再让它往下管。

**Bug B：1.5× 接收码率 的上限有两个洞（方向相反）**

不变式应为：**`increase()` 永不把 target 抬到 `1.5×recv` 之上**。

pion 乘性增的写法 `if (rate > cap && cap > target) return cap;`：
当 `target` 已经高于 `cap` 时，`cap > target` 为假 → **整个 cap 分支被跳过**
→ 每轮 +8% **无界增长**（实测：target=2M, recv=819k 时一路涨到 max）。

★ 修正：`cap ≤ target` 时**原地不动**（不增，因为没证据；也不降，因为降归 decrease 管）。

⚠️ 加性增分支有**方向相反**的陷阱：朴素写法
`if (next > cap) next = cap;` 在 target 已高于 cap 时会把码率**一步砍掉 60%**
（3M → 1.2M，比 decrease 的 ×0.85 还狠）—— 降的时机还与真实拥塞无关。

★ 修正同上。两条都加了单测（起点低于 cap / 高于 cap 两种场景分别验证）。

#### ⚠️ pion 用「到达分组」而非逐包算梯度

`arrival_group_accumulator.go`：相邻包**出发间隔 ≤ 5ms 且到达间隔 ≤ 5ms** 归为同一"到达组"，
用**组首包**的 departure/arrival 算 $\Delta d$。

**目的**：一帧的包一次性突发发出、到达时被网络拉开 → 不分组会**误判拥塞**。

⚠️ 我们的 `gcc_gradient_accumulate()` 是**逐包**的 → 这正是突发场景的隐患。
缓解：⑤ 做完令牌桶 pacing（拉开出发间隔）后逐包法就成立了。
待办：若要更稳，可加"出发间隔 < 5ms 则合并"的预处理。

#### 丢包路（第二条路，取 min 合并）

延迟路能提前发现拥塞，但对**随机丢包**（无线、光衰）不敏感 ——
丢包不一定伴随延迟上升。

| 条件 | 动作 |
|---|---|
| `max(avg, sample) < 2%` 且间隔 > 200ms | `× 1.05` |
| `min(avg, sample) > 10%` 且间隔 > 200ms | `× (1 - 0.5 × loss)` |

★ **max/min 的不对称是故意的**，方向"宁可保守"：
涨码率（进攻）要双确认；降码率（防守）单确认即可。

★ 降的系数是 **0.5 而不是 1.0**：丢包 ≠ 带宽不足，有一半可能是随机丢包，
那种情况降码率不能减少丢包，只白白牺牲清晰度。降太狠会陷入死亡螺旋。

★ 丢包率 EMA 用**时间加权**（`sample + exp(-Δt/200ms) × (prev - sample)`）而非固定 α：
反馈间隔**不均匀**（浏览器攒批发的），固定 α 会让"反馈密时反应过度、稀时反应不足"。

★ 丢包路**只能被延迟路往下拉，不能自己往上顶**：
每次 `on_loss` 涨完立刻夹取（不变式在**修改处**维护，不是读取时懒执行）。

#### ⚠️⚠️ pacing 为什么必须做（不做的话 GCC 完全失效）

**问题**：编码器每 33ms 交付一帧，帧内所有包在**一个 for 循环里连续 sendto**
→ 一帧 130KB（IDR）的包在 **~1ms 内全部打出**，瞬时速率 **1 Gbps**。

```
无 pacing：
  帧到达 ─┬─ 95 个包一口气发出（~1ms，1Gbps）
          └─ 剩下 32ms 完全不发（0 bps）
```

**后果 —— 这是本关最重要的一句话**：

> **突发会把路由器缓冲瞬间填满，然后 GCC 把码率降下来 ——
> 但问题根本不是码率太高，而是发得太集中。**

| 后果 | 机制 |
|---|---|
| **延迟梯度被污染 → 误判拥塞** | 突发 → 队列瞬间积满 → 后面的包排队 → $\Delta d$ 一路为正 → 判 OVER → 降码率 |
| **降了没用** | 瓶颈是"瞬时速率 > 出口带宽"，降码率只让每帧包少一点，那 1ms 里仍是 1 Gbps → **码率一路降到最低、画面糊成马赛克，拥塞依然存在** |
| **丢包结构化** | 队列满后丢的是**突发尾部** → "每次突发丢最后几个" → 不是随机丢包，用丢包率判断带宽同样误判 |

**解法**：把速率限制的目标从"每帧多少包"改成"每秒多少比特"，用均匀预算发。

```c
每 5ms 醒来：budget = Δt_ms × pacer速率 / 8000    // ★ 除 8000 不是 8
只要队列非空且 budget > 0：发一个包，budget -= 包长
```

#### ⚠️⚠️ 为什么 pacer 速率是目标码率的 1.5 倍

| | 值 |
|---|---|
| 目标码率（编码器输出）| 4.0 Mbps |
| **pacer 速率** | **6.0 Mbps** ← 不是 4.0 |

**为什么必须留余量**：

- **帧到达本身是突发的**。若 pacer 速率**正好等于**平均码率，"上帧剩余 + 本帧新增"
  会**逐帧累积**（还清速度刚好等于新增速度，任何抖动都让积压变大）。
- 更要命的是 **IDR**：普通帧的 5~10 倍大。若 pacer 只有 1.0× 速率，
  一帧 IDR 要 330ms 才发完，而下一帧 33ms 后就到 → **队列爆掉 → 丢帧 → 画面卡死**。
- 1.5× 让 IDR 也能在 ~220ms 内发完，同时**不足以冲爆链路**
  （长期速率由编码器输出决定，pacer 只是上限）。

★ **一句话：pacer 的速率是"上限"，不是"实际发送速率"。**

#### ⚠️ 队列满的策略：丢新包（不丢旧包）

- 丢旧包（覆盖最旧）→ 留下"中间缺包"的流 → 序号连不上 → 参考链断裂 → 花屏
- **丢新包（我们的选择）** → 尾部丢弃 → 前面的包仍构成完整前缀 → 最多"这帧没解出来"

⚠️ **配套约束（很重要）**：必须**入队成功后才写 NACK 缓冲**。
若先写缓冲再入队而被丢，缓冲里就留下"发过但从未上线"的记录 ——
重传一个从未出现的包，浪费带宽且统计混乱。

#### 🔴 关卡 9 单测抓出的 4 个真 bug（全部"能跑、不报错"）

**① 丢包路初始值把码率钉死**（pion 也有）

pion 把 `lossBitrate` 初始化为 `initialBitrate`，而最终码率取
`min(延迟路, 丢包路)` → 若丢包路**一直没被喂**（浏览器还没发丢包统计）
就永久钉住 → **码率无论如何涨不过初始值**。
⚠️ 极难排查：延迟路日志还在显示"正在增码率"，但实际生效的码率纹丝不动。
→ 修：初始设为**上限**（不构成约束）。

**② 乘性增的 1.5× 上限有个洞**（pion 也有）

pion 写 `if (rate > cap && cap > target) return cap;` —— 当 `target` 已高于 `cap` 时
第二个条件为假 → **整个约束被跳过** → 每轮 +8% **无界增长**
（实测 target=2M/recv=819k 时一路涨到 max）。

**③ 加性增分支有方向相反的陷阱**

朴素写法 `if (next > cap) next = cap;` 在 target 已高于 cap 时
会把码率**一步砍掉 60%**（3M→1.2M，比 decrease 的 ×0.85 还狠），
且**砍的时机与真实拥塞无关**。

**★★ ②③ 的共同根因**：约束被写成"读取时夹取"而非"修改时保证" →
在"修改完"到"下次读取"之间的**窗口期**里，不变式**不成立** →
任何别的代码路径（日志/单测/新调用方）读到都会看到违反不变式的值。

**→ 规律：不变式要在「每个会破坏它的地方」维护，不能赌"读之前一定有人先修好"。**
（与关卡 8"回收判据用错维度"同类：正确性要由构造保证。）

**④ ★★ pacer 的预算会跨空闲累积**（我自己的实现，测试 6 抓出）

`Δt = now - last_sent_us`，而 `last_sent_us` **只在发出包时更新**。
队列一旦**排空**（正常现象！），就再也没有包触发它更新 → **Δt 无限增长**。

实测：空闲 500ms 后入队 30 个包 → **20ms 内全部发出**（本应 96ms）。

⚠️ **而这个 bug 在真实场景里是"每帧都发生"的**：
30fps → 每 33ms 一帧，16.5KB 在 6Mbps 下 22ms 发完 →
**每帧后约 11ms 队列为空** → 下帧开头累积 11ms 预算 ≈ 7 个包瞬间发出。
极端情况（卡顿/重连后空闲 500ms）→ 预算 375KB → **整个 IDR 一次性冲出**。

→ 修：把 Δt 夹在 **2 个 tick（10ms）** 内。最大突发 = 7.5KB ≈ 6 个包
（相比无 pacer 的一帧 95 包仍是 15 倍以上改善）。

★ **为什么不用"每 tick 无条件更新 last_sent"**：那样会把 tick 内没用完的零头
也丢掉（预算 3750 只用 3600，剩 150 被丢 → 约 4% 速率损失），
且失去对 tick 迟到（VM/高负载）的容忍。

⚠️ **这个 bug 靠"包都发出去了"这种弱断言完全测不到 —— 必须测量发送时刻。**

#### 🔴 关卡 9 补的历史缺陷：SRTP 发送并发（关卡 7 就存在）

`srtp_session_protect()` 是**有状态**的（内部包计数器参与 IV 生成），
**不能并发调用**。但调用者有**三个**：

| 调用者 | 引入关卡 |
|---|---|
| 发送线程（正常推流）| 关卡 6 |
| 收包线程（NACK 重传）| **关卡 7** |
| pacer 线程（匀速发出）| 关卡 9 |

⚠️ **这个竞态从关卡 7 就存在了**，只是当时两侧调用点间隔较大
（发送循环里每包之间有 `stream_queue` 的加锁操作，天然错开），碰撞概率低。

加 pacer 后，pacer 线程是**紧凑循环**连续发包 → 碰撞概率显著上升。

**后果**（如果没锁）：两线程同时进 `protect()` → 内部计数器被并发递增 →
两个包可能拿到**同一个**序号 → 接收端视第二个为"重放攻击"并丢弃 →
**画面莫名缺块，且 NACK 重传也补不上**。症状"偶尔卡一下，看不出规律"。

→ 修：`st_srtp_send_lock`（★ **只包住 encrypt，不包住 sendto** ——
sendto 可能阻塞在网卡队列，持锁做会让另外两个线程一起卡）。

#### ⚠️ 重传为什么不走 pacer

pacer 的语义是"把**新**媒体包摊平"，而重传是**补洞** —— 补洞越早越好
（晚到的重传对解码器无用，帧已经丢过了）。
把重传塞进 pacer 队列会让它排在几十个新包后面，
到手时早已超过一帧时间 —— **完全没有意义**。

★ 这也解释了为什么 `pst_nack_buf` 存**明文**：重传要自己走一遍加密。

#### ⚠️ 为什么 pacer 队列里存的是**密文**（不是明文）

打包流程是「加密 → 入队」，而不是「入队 → 出队时加密」。

**理由**：SRTP 的包计数器按**加密调用顺序**递增，
它必须与线路上的 SEQ 顺序一致。若出队时才加密，
加密顺序（= pacer 出队顺序）与 SEQ 顺序可能不一致 →
接收端的**重放窗口/ROC 推算会错乱**。

→ **先加密再排队，保证"加密顺序 == 发送顺序"。**

#### ⚠️ 记录 twcc 序号必须在**回调内部**

`rtp_packetizer` 在**回调成功返回后**才递增 `u16_twcc_seq` ——
所以回调期间读到的才是"**本包**用的序号"。出了回调就变成"下一个"，**错位一格**。

⚠️ **错位一格的后果极端隐蔽**：每个包的 (出发时刻, 字节数) 都挂在**后一个包的序号**上，
而 TWCC 反馈里的到达时刻是对的（浏览器按真实序号报）→
算梯度时 `出发` 与 `到达` **配错了对** → Δd 混入"包大小/帧内位置"的差异
→ **虚假的拥塞信号** → 码率被无端压低。
而**没有任何报错**，`send_hist_miss` 也是 0 → 只能靠"码率表现不正常"发现。

★ 解法：`rtp_packetizer_get_last_twcc_seq()` —— **序号只在一处维护，调用方"读"而不是"自己算"**。
⚠️ 不能让调用方自己维护计数器：两处各自递增，一旦不同步（比如回调失败导致
打包器不递增而调用方递增）就**永久错位** → TWCC 全查不到 →
接收码率恒为 0 → 减码率直接砸到下限。

#### ⚠️ SDP 必须同时声明两个条件（少一个浏览器就不发 TWCC）

```
a=rtcp-fb:108 transport-cc        ← "我能处理这种反馈"
a=extmap:5 <transport-wide-cc uri> ← 协商扩展 ID（浏览器据此决定往哪写）
```

**⚠️ 少任何一个，浏览器都不会发 TWCC —— 而且没有任何报错**
（SDP 协商成功、画面正常、只是没有拥塞控制）。

**解析的两个坑**：

| 坑 | 正确做法 |
|---|---|
| `a=extmap-allow-mixed` 会被 `strncmp("extmap")` 匹配到 | 必须匹配 **`"extmap:"`（带冒号）** |
| `a=extmap:11/recvonly <uri>` 的 `/direction` | 必须显式跳过，否则 `"recvonly"` 被当成 URI 开头 → `strstr` 找不到 uri |
| URI 有多种前缀拼法（`www.ietf.org/id/` / `tools.ietf.org/id/` / 无前缀）| 用 **`strstr("transport-wide-cc")`** 找关键片段，**不能精确比较整串** |
| 扩展 ID 范围 | 必须 `[1, 14]`。**15 保留给多字节扩展**，0 = 无扩展 |

#### ⚠️ 新 offer 到达时必须重置 BWE 状态

不重置的后果（与关卡 6 的"状态未复位"完全同类）：

- `st_gradient` 会拿新客户端的第一个包去减旧客户端的最后一个包的时刻
  → 产出巨大假梯度 → 立刻误判"严重拥塞" → **新客户端一上来就糊**
- `st_rate` 沿用旧客户端的目标码率（可能已经很低）
- `st_send_history` 残留旧序号 → 可能查中错误记录
- pacer 队列还排着旧客户端的包

→ 修：`handle_offer` 里重置 gradient/kalman/overuse/send_history + `gcc_rate_reset()` + `gcc_pacer_flush()`

#### ⚠️ 码率的实际应用放在**发送线程**（不是收包线程）

`video_encoder_set_bps()` 是**重操作**（重建码率控制、可能触发 IDR）。
在收包线程里做会**阻塞收包** → TWCC 反馈处理变慢 → BWE 反应变慢
→ **反过来加剧拥塞**（恶性循环）。

→ BWE 只置原子标志 `s32_bps_dirty`，发送线程在**取帧之前**（两帧之间的空隙）
顺手应用。放在这个位置还有个好处：改码率不会打断正在进行的打包
（时间戳/序号不会错乱）。

#### ⚠️ 没有 pacer 时必须**禁用** BWE

分配 pacer 需要约 400KB（256 槽 × 1556 字节），板子内存不宽裕时可能失败。
分配失败不是致命的，但**必须同时禁用拥塞控制**：

无 pacing 时突发会污染延迟梯度（见上文）→ 会误判拥塞 →
降到最低码率 → 画面糊。**比不做拥塞控制糟得多。**

→ 所以启用条件是**三个**：`b_rtcp_fb_twcc` && `u8_twcc_ext_id` && `pst_pacer != NULL`。

#### 参数来源（逐项核对 pion/interceptor@v0.1.28/pkg/gcc/）

| 参数 | 值 | 出处 |
|---|---|---|
| β（乘性降）| 0.85 | `rate_controller.go` |
| 乘性增基数 | 1.08 | `increase()` |
| 增量下限 | 1000 bps | `increase()` |
| 响应时间常数 | 100ms + RTT | `increase()` |
| 接收码率窗口 | 500ms | `delay_based_bwe.go:75` |
| 降码率 EMA α | 0.95 | `rate_controller.go` |
| 初始/最小/最大码率 | 10 k / 5 k / 50 M | `send_side_bwe.go`（**我们的默认是 4M/100k/8M**，对齐项目实际）|

#### 新增文件

| 文件 | 作用 |
|---|---|
| `bwe/twcc_feedback.{h,c}` | TWCC 反馈解析（FMT=15 chunk 解码）|
| `bwe/gcc_delay.{h,c}` | 延迟梯度 + Kalman + 自适应阈值 + 过载检测 |
| `bwe/gcc_send_history.{h,c}` | 发送侧记录表（seq → 出发时刻 + 字节数）|
| `bwe/gcc_rate.{h,c}` | 码率控制（状态机 + AIMD + 丢包路）|
| `bwe/gcc_pacer.{h,c}` | 令牌桶匀速发送（★ 独立线程）|
| `bwe/twcc_test.c` | 67 项断言 |
| `bwe/gcc_delay_test.c` | 44 项断言 |
| `bwe/gcc_rate_test.c` | 141 项断言 |
| `bwe/gcc_pacer_test.c` | 50 项断言（★ 含时序测量 + 并发压测）|

改了的外部文件：

| 文件 | 改动 |
|---|---|
| `net/rtp/rtp_h264.{h,c}` | twcc 头扩展写入 + `rtp_packetizer_get_last_twcc_seq()` |
| `net/webrtc/sdp/sdp_builder.{h,c}` | 解析 `a=extmap`/`a=rtcp-fb`（transport-cc）+ answer 声明两项 |
| `net/webrtc/session/webrtc_session.{h,c}` | 接线：TWCC 分发 / BWE 状态 / pacer / SRTP 发送锁 / 码率应用 |
| `app/Makefile` | 加 `-I bwe` 与 5 个 bwe 源文件 |
| `tools/net/webrtc/sdp/sdp_builder_test.c` | +21 项 transport-cc 断言 |

**实现步骤**：
- [x] 打开 transport-cc（RTP 头扩展）
- [x] 收 TWCC 反馈 → 解析 chunk（★ FMT=15，不是 RFC 8888 的 FMT=11）
- [x] $\Delta d$ → Kalman 滤波 → 自适应阈值 → 过载检测
- [x] 状态机判 overuse → **AIMD**（增性加、乘性减 ×0.85）
- [x] 两路合并（延迟路 + 丢包路取 min）
- [x] 令牌桶 pacing（★ 含"预算不跨空闲累积"的夹取）
- [x] SDP 声明 transport-cc（两个条件）+ 接线 session
- [x] 接 `video_encoder_set_bps()`（经 fn_apply_bitrate 回调，在发送线程应用）
- [x] **上板验证：闭环打通**（见下）
- [x] **参数调优完成**：到达分组（P0）+ departure 时刻修正
      详见 `docs/关卡9-参数调优方案.md`（含 3 个坑的完整记录）

---

### 🔴🔴🔴 关卡 9 上板发现的 5 个 bug（全部已修）

> **教训总结：这 5 个 bug 里有 4 个是「静默失败」—— 不崩溃、不报错，
> 只是功能不工作。而单测（510 项断言）一个都没抓到，
> 因为它们全部依赖「真实的浏览器 + 真实的网络 + 真实的硬件编码器」。**

#### ① RTP 缓冲区容量被 twcc 扩展撑爆（最严重，帧全丢）

| | 满载荷包长 | +144（SRTP 预留） | 对比上下限 1556 |
|---|---|---|---|
| 关卡 9 之前 | 12+1400 = **1412** | 1556 | 恰好**相等** ✓ |
| 关卡 9 之后 | 12+**8**+1400 = **1420** | 1564 | **超出 8** ✗ |

那 8 字节正是 twcc 扩展（4 字节扩展头 + 4 字节元素含填充）。

**症状极具迷惑性**：帧率 4.1fps、码率 33kbps（应 30fps/4.4Mbps），
但 `twcc_feedback` **还在持续增长** —— 因为少数不满载荷的小分片发出去了，
所以「反馈通了」掩盖了「**几乎整帧被丢弃**」。

**根因**：关卡 9 之前**恰好卡在边界上**（1556 == 1556），任何新增头部字段都会越界。

**修法**：把扩展开销**显式**加进常量，并加**编译期断言**钉死不变式：
```c
#define RTP_MAX_PACKET_BYTES  (12 + RTP_EXT_TOTAL_BYTES + 1400 + 144)  /* 1564 */
#if (RTP_MAX_PACKET_BYTES < (12 + RTP_EXT_TOTAL_BYTES + 1400 + 144))
#error "装不下最坏情况的包 —— SRTP 会拒绝加密满载荷分片，导致整帧被丢弃"
#endif
```
★ 这样将来任何人再加头部字段而忘了同步，**编译直接失败**，
而不是等到上板才发现「画面卡了但不知道为什么」。

⚠️ **教训：缓冲区大小的推导必须显式列出所有可变字段并留余量，
绝不能精打细算到刚好相等。**

#### ② usage 只在反馈末尾喂一次 → 状态机几乎收不到 OVER

原来逐包 `s32_last_usage = detect(...)`（**覆盖**），末尾只用最后一个值
喂给码率控制器。而每个反馈批有 100+ 个包，usage 在 OVER/UNDER 之间
快速交替 → 「末尾恰好是 OVER」的概率很低
→ **从来没有 DECREASE** → 码率钉在上限不动。

实测症状：`gcc_over` 在涨，但 `gcc_state` 恒为 0、`gcc_bps = 8000000` 恒定。

**修法**：**逐样本喂**。对照 pion 的 `overuseDetector.onDelayStats`
末尾 `d.dsWriter(...)` —— 它也是每个样本回调一次。

#### ③ 「本轮变化」与「与已生效值不同」混淆 → 标志几乎不置位

```c
/* ❌ 两个条件混淆了两个时间尺度 */
if (新值 != 记录值) {
    更新记录;
    if (本轮有变化) 置脏标志;    /* 内层条件在稳态下几乎恒假 */
}
```

后果：`gcc_bps` 在 3.4M~4.6M 动态浮动（说明**码率控制器工作正常**），
但 `gcc_bps_changes = 0` —— **一次都没应用给编码器**。
★ 码率算得再准，不落到编码器上等于没有拥塞控制。

**修法**：判据只看「与上次记录的值是否不同」。

⚠️ **教训：「本轮是否变化」和「与已生效值是否不同」是两件事。
前者用于日志/统计，后者才是「要不要通知下游」的判据。**

#### ④ `MPP_ENC_SET_RC_CFG` 在这个 SDK 里已弃用 → 每次都失败

MPP 源码 `mpp/codec/mpp_enc_v2.c` 明确标记：
```c
case MPP_ENC_SET_RC_CFG :
    mpp_loge("deprecated %s control use MPP_ENC_GET_CFG / MPP_ENC_SET_CFG instead");
    ret = MPP_NOK;          /* ← 永远返回失败 */
```

症状：日志刷满 `MPP_ENC_SET_RC_CFG failed: -1`，码率从未生效，**不崩溃**。

**修法**：改用 `MPP_ENC_SET_CFG`（本项目初始化编码器用的就是它）。

⚠️ **网上大量「运行中改码率」的示例代码用的是 v1 API（`MPP_ENC_SET_RC_CFG`），
照抄必然静默失败。**
★ 判断依据：**去 MPP 源码里搜这个 cmd 是否被标 deprecated**，而不是照抄示例。

#### ⑤ 聚合层漏拷新字段 → status 里 estimate/thresh 永远是 0

给 `webrtc_session_stats_t` 加了 `s64_gcc_estimate_us` / `s64_gcc_thresh_us`，
但**忘了在 `webrtc_server.c` 的聚合里拷贝** → `st_sum` 是 `memset(0)` 起步
→ status 里永远是 0。

⚠️ 看起来像「延迟梯度完全没工作」（Kalman 估计 = 0、阈值 = 0），
于是会去查梯度算法、查 TWCC 解析……而真正的问题只是**聚合时没拷贝**。

★ 这与「只改了单会话 JSON 而板子跑 multi 模式」是**同一类错误**：
**改了数据结构，却漏了某个消费者。**

★★ **教训：给统计结构加字段时，必须同步检查所有「拷贝/聚合/序列化」它的地方。**
本项目有 **3 处**：
1. `webrtc_server.c` 的 `ACC()` 聚合
2. `webrtc_http.c` 的 **multi 模式** JSON
3. `webrtc_http.c` 的**单会话** JSON

---

---

### 🔴🔴🔴 关卡 6 遗留的重大 bug：RTP 时间戳按固定 fps 合成（帧率变化时时间轴脱节）

★ **这是本项目到目前为止最隐蔽的一个 bug** —— 从关卡 6 就存在，
**只在摄像头帧率变化时暴露**，局域网稳定 30fps 时**永远测不出来**，
因此躲过了所有单测和上板验收。它表现为"浏览器大量丢帧 + 延迟暴涨"，
而**板子侧一切指标正常**，极易把排查方向引向网络。

#### 一、症状（用户视角）

| 现象 | 说明 |
|---|---|
| 起步正常 | 打开页面后一个多小时都正常 |
| **开灯后突然卡** | 关灯吃饭 → 回来开灯 → **立刻持续大量丢帧** |
| **不自愈** | 一直卡下去，不会自己恢复 |
| **刷新/新页面立刻好** | 重建会话就恢复正常 |

#### 二、板子侧：一切正常（这是最迷惑人的地方）

```
帧率      = 29.9 ~ 30.3 fps      ✅ 满速
码率      = 7.9 ~ 8.5 Mbps       ✅ 正常
pacer队列 = 0 ~ 86               ✅ 无持续堆积
pacer丢弃 = 0（不增长）           ✅
twcc丢包  = 0/s                   ✅ 网络零丢包
NACK请求  = 0/s                   ✅ 浏览器没喊丢包
帧大小    = 中位 24KB，max 59KB   ✅ 无异常大帧
编码耗时  = 10.17ms（预算 33ms）  ✅ 充裕
```

**发送端看不出任何问题** —— 这正是排查困难的原因。

#### 三、浏览器侧：异常明确

| 指标 | 实测 | 正常值 |
|---|---|---|
| `framesDecoded` | 7521 | — |
| `framesDropped` | **14254（65.5%）** | 0 |
| 解码帧率 | **7 ~ 9 fps** | 30 |
| 平均缓冲延迟 | **1247 ms** | 30~50ms |
| `totalDecodeTime` | **5.87 ms（总共）** | — |
| `packetsLost` | 289 / 606671（0.04%） | — |
| 实际帧间隔 | **140 ms** | 33ms |

★★ **关键矛盾：`totalDecodeTime = 5.87ms`（解码器完全空闲），
但平均缓冲延迟 1247ms** —— 帧【到达了】、解码器【不忙】，
却在 jitter buffer 里被压住、然后丢掉。

#### 四、根因

```c
/* rtp_packetizer_advance_timestamp() —— 每帧调用一次 */
pst_packetizer->frame_count++;
pst_packetizer->timestamp = (uint32_t)((frame_count * 90000) / fps);
                                                            ↑
                                          fps 在会话创建时设一次（30），此后【永不更新】
```

★ **时间戳的推进速度与真实时间无关，只与"发了多少帧"有关。**

一旦摄像头帧率变化（本例：ISP 在暗光下自动延长曝光 → **降到 7.1fps**）：

```
摄像头 7.1 fps
  真实过了 1/7.1 = 141 ms
  但时间戳只推进 1/30  = 33 ms
  ★ 每秒落后 (1 - 7.1/30) = 0.762 秒
```

**而这个落后只增不减** —— 因为 `fps` 上限就是 30，一旦落后就**永远追不回来**。

实测帧间隔分布也印证了这点（600 个样本）：

```
p25 = 140ms   p50 = 140ms   p75 = 141ms     ← ★ 极其规整，不是随机抖动
期望 33.3ms → 实测是期望的 4.2 倍
```

#### 五、为什么"不自愈"却"刷新就好"

```
关灯（帧率降到 7.1fps）
   → 时间轴每秒落后 0.762 秒
   → 关灯 10 分钟就累积 474 秒落后
   → Chrome 的 jitter buffer 认为时间轴严重偏离 → 压住帧 → 丢 66%
        ↓
开灯（帧率恢复 30fps）
   ★ 但已累积的偏移【固化】在 frame_count 里，追不回来
        ↓
只有【重建会话】才能让 frame_count 归零
   → 所以"刷新页面"/"重启固件"立刻就好（但根因没除，下次帧率再变又会复发）
```

#### 六、修法

```c
/* webrtc_session.c 发送线程：打包【之前】用帧的真实采集时刻设时间戳 */
(void)rtp_packetizer_set_timestamp(&pst_session->st_packetizer,
                                   pst_frame->pts_us);
/* ★ 删掉原来的 rtp_packetizer_advance_timestamp() 调用 */
```

★ `set_timestamp()` **早已实现**（还有单测），`pts_us` 也**早已从 V4L2 驱动拿到
真实采集时刻**（`v4l2_device.c` 的 `st_buf.timestamp`）——
**只是生产代码从来没调用过它**。两条路径（WebRTC / RTSP）都在用合成时间戳。

**顺带给 `set_timestamp()` 加了单调性保护**：
PTS 倒退时保持上一个时间戳（避免时间轴回退 —— 那比偏移更严重，
接收端会判定为乱序/重放）。

#### 七、验证（★ 关键在于"不重启"）

| 阶段 | 操作 | 改前（旧版）| **改后（新版）** |
|---|---|---|---|
| 关灯 7fps | 摄像头降帧 | 持续丢帧 | **`drop=0`，缓冲 51ms** ✅ |
| **开灯 30fps** | 摄像头恢复 | **持续丢 66%，缓冲 1247ms** | **`drop=0`，缓冲 58ms** ✅ |

★★ **验证方法的关键**：**不重启固件、不刷新页面**，只用"关灯→开灯"
触发帧率变化。因为"重启/刷新"本身会清零时间轴偏移 ——
如果用重启来验证，就**分不清是修复生效还是重启生效**（这个坑我第一次就踩了）。

#### 八、★★★ 方法论教训（比 bug 本身更值钱）

**① 聚合指标会掩盖时间轴信息，必须找"能直接证伪"的量**

我在这上面连续提了 **5 个错误理论**：
| # | 错误理论 | 被否掉的依据 |
|---|---|---|
| 1 | 多会话 BWE 冲突 | 那 3 个会话是调试期自己造的（用户指出）|
| 2 | IDR 尾部截断 | 会造成黑屏，而非"有画面但卡"（用户指出）|
| 3 | 时间戳漂移 | 我算 `ratio` 用的是 `mediaTime`，而它本身就按时间戳算 → **循环论证** |
| 4 | pacer 队列截断 | 队列实测 0~86，不溢出 |
| 5 | 帧间隔失配 | 探针报的 140ms 是**丢帧的结果**，不是原因 |

★ **共同病根：我一直在用"间接派生量"去推断，而不是找"直接观测量"。**

**② 用会重置状态的操作去验证"状态累积型"的修复 = 无效验证**

第一次验证时我改了代码 + 重启固件 → 现象消失。
用户一句"改完重启固件，问题肯定恢复了"点破了这个逻辑漏洞：
**重启本身就会清零偏移**，所以"好了"不能证明修复有效。
→ 正确做法：**保持状态不变，只改触发条件**（本例：只开关灯，不重启）。

**③ 测量工具的判据设计要避免"循环依赖"**

我的 `帧级探针` 用 `mediaTime 推进 / 真实时间推进` 算比值，期望偏离 1 就报警。
但 **`mediaTime` 是浏览器根据 RTP 时间戳算的** ——
时间戳错了，`mediaTime` 也跟着错，两者同步偏 → 比值恒为 1.000 → **测不出问题**。
★ 探针本身没错，但**判据选错了量**。应该对比"时间戳"与"独立的时间源"。

**④ 帧率变化是最容易被忽略的触发条件**

所有测试都在**稳定 30fps** 下做的。而现实是：
ISP 的自动曝光/自动增益会**随时改变帧率**（暗光降帧是标准行为）。
→ **测试矩阵里必须包含"帧率变化"这一维**（哪怕手动制造）。

#### 九、遗留

| 项 | 状态 |
|---|---|
| **RTSP 路径** | ⚠️ **同样缺陷未修** —— `rtsp_sender.c:287` 仍在用 `advance_timestamp` |
| `pts_us` 是"内核开机以来" | 13.3 小时后 RTP 时间戳回绕（**标准行为**，接收端按模 2³² 处理，不影响功能）|
| 长测 | 需要挂机 + 多次开关灯，确认不复发 |
### 🎉 上板验证结果（闭环打通）

| 指标 | 实测 | 说明 |
|---|---|---|
| 帧率 | **30.0 fps** | 满速（修 ① 前只有 4.1fps）|
| 发送码率 | **4.4 Mbps** | 修 ① 前只有 33 kbps |
| `twcc_feedback` | 16 fb/s 持续增长 | ★ 浏览器在发反馈 |
| `twcc_pkts_ok` == `packets_sent` | **完全相等** | 无丢包 |
| `send_hist_miss` | **0** | ★ 发送记录表零未命中 |
| `gcc_bps_changes` | **持续增长** | ★★★ 码率真的应用到编码器了 |
| `gcc_state` | 0/2 交替（increase/hold）| 状态机在响应 |
| `pacer_dropped` | 少量 | IDR 突发时溢出 |

**★ 最关键的一条**：`send_hist_miss = 0` 证明了
「twcc 序号 → 出发时刻 + 字节数」的记录表**完全对齐**
（见下面「为什么必须在回调内部读序号」）—— 那是延迟梯度正确的前提。

---

### ⚠️ 上板环境的硬约束（影响验证手段）

- **板子（BusyBox）没有 `tc` / `iptables` / 模块加载，内核也没编 netem**
  → **标准 netem 限带宽验证走不通**
- **开发机在容器里，无 `NET_ADMIN`** → `tc qdisc` 报 `Operation not permitted`
- ★ 替代手段：
  - **浏览器侧限速**（Chrome DevTools → Network → Throttling）
  - 换一版带 iproute2 + netem 的固件
  - 或在中间串一台能限速的设备

⚠️ 另：板子 **USB adb 会变 `offline`，但 adb over TCP 可用**：
```bash
adb connect 192.168.0.158:5555
adb -s 192.168.0.158:5555 shell ...
```

---

### 🔴 待调优的参数（闭环通了，但行为还不理想）

| 现象 | 数值 | 分析 |
|---|---|---|
| `gcc_bps` 锯齿 | 1.7M ~ 2.6M 之间下探-爬升 | decrease 后 HOLD、再 increase 爬回来 |
| `gcc_recv_bps` | 2.5M ~ 4.1M（**比 bps 高**）| 正常：含 RTP 头 + SRTP 标签 + IP/UDP 开销（约 +15%）|
| `thr` 阈值 | 12.5ms → **45~60ms**（5 倍）| 见下 |
| `est` 估计 | -570 ~ +1400 µs 抖动 | 局域网下应更接近 0 |

**阈值为什么涨到 50ms**：
`t = min(numDeltas, 60) × estimate` —— 放大倍数随样本数增长到 **60 倍**。
局域网下 estimate 只有 ±1ms，但 ×60 后 |t| 达 30~60ms，
**远超初始阈值 12.5ms** → 持续走 `k_up` → 阈值被放宽到 50ms。

★ 这是**符合 pion 的行为**（pion 的 `compare()` 传的也是 `t`），
但需要确认这是否符合期望 —— 阈值过宽会**降低拥塞敏感度**。

**建议的调优方向**：
- `gcc_max_bps` 当前 8000k，高于编码器实际输出（4096k）
  → 目标虚高，GCC 长期处于"低载"状态。建议设成 **6000k**
- 观察 estimate 抖动是否来自
  **TWCC 攒批（60ms）+ 500ms 窗口的批边界效应**
  （可用更长的窗口或按到达时间对齐来平滑）

**观测工具**：`app/tools/net/webrtc/bwe/gcc_monitor.py`
```bash
python3 tools/net/webrtc/bwe/gcc_monitor.py --host 192.168.0.158 --interval 0.5
```


**⭐ 别忘了 pacing**：算出目标码率后**不能把一帧的包一次性丢出去**（burst 会冲爆路由器缓冲）
→ 需要令牌桶整形。**你现在缺这一层**（`rtp_h264.c` 是一帧包连续 send）

**参考**：`~/go/pkg/mod/github.com/pion/interceptor@v0.1.28/pkg/gcc/`
- ⭐ `adaptive_threshold.go`、`kalman.go`、`overuse_detector.go`、`delay_based_bwe.go`、`leaky_bucket_pacer.go`

**验收**：`tc netem` 限带宽，观察码率跟随；对比无拥塞控制的崩溃

---


---

### 📐 设计稿：公网可达性 + 关卡 10（双向音频）

⚠️ **需求**：设备在**任何场景**下可访问（移动端用流量 / 在另一局域网）。

★ **结论：单纯加 P2P 无法满足** —— 用户的场景恰好都在最难的 NAT 情况下：
| 场景 | NAT 类型 | P2P 成功率 |
|---|---|---|
| 移动数据（4G/5G）| **CGNAT，本质对称** | ❌ 极低 |
| 另一局域网 | 若对称/企业网 | ❌ 打不通 |

→ **物理上只能靠 TURN 中继兜底**（NAT 的数学约束，非实现问题）。

★ **信令必须先反过来**：现在板子是 HTTP server（accept 被连）→ 必须有公网 IP。
改为**板子主动连公网服务器**（出向连接不受 NAT 限制）→ 板子永远不需要公网 IP。

★ **技术路线（已选定）**：服务器用 **coturn**（STUN/TURN）+ 自写信令；
板子只做 **STUN/TURN 客户端**（复用现有 `stun_message.c`）。
→ 取舍：TURN 是"脏活"交给成熟组件，**协议栈主体（DTLS/SRTP/RTP/RTCP/GCC）仍全自研**。

★★ **与关卡 10 的两个共同改动点**（分开做要改两遍）：
1. **ICE 角色**（lite → 部分 full）
2. **信令通道**（HTTP server → 双向长连）

★ **文档**：`docs/公网可达性与双向音频-设计方案.md`（含实施顺序、风险清单、
TURN 流量成本估算、面试视角的价值点）

⚠️ **最大不确定点**：我们**没声明 `a=ice-lite`**（幸运），
但"被动响应 + 增加 srflx"是否被浏览器接受**需实测** ——
这一条决定要不要做完整 full ICE，是工作量的分水岭。

⚠️ **TURN 流量成本**（必须让用户知情）：1080p@30 走中继 ≈ **3.6 GB/小时/路**，
按云服务器流量费 ≈ **¥2/小时**。
### ⬜ 关卡 10：双向音频（Opus + ALSA + AEC）

**目标**：双向通话

- [ ] ALSA 采集（**已有**：16kHz，见 `smart-camera-platform` 的 `cam_audio.c` 经验）
- [ ] **ALSA 播放**（新增 —— 双向通话必需）
- [ ] Opus 编码（48k/24k/16k 都支持，**16k 可直接用**）
- [ ] Opus 解码
- [ ] **AEC（回声消除）** ← 板子喇叭与麦克风距离近，不做会啸叫
      → `webrtc-audio-processing`（C++，依赖 abseil-cpp）
- [ ] Jitter buffer + A/V 同步（RTCP SR 的 NTP↔RTP 时间戳关联）

**硬件确认**：✅ `rv1126b-alientek.dtsi` 的 `es8390-sound` 有 `Speaker` 路由 + `spk-con-gpio` 功放控制脚

---

## 四、待验证清单

### 风险 #1：板子时钟 → DTLS 证书

**现状（已处理）**：

```bash
# 原状：板子无 RTC 电池，开机从固定点走，与真实时间差 5 年
adb shell date  →  Fri Jan  1 12:27:41 UTC 2021

# ✅ 已手动校正（临时措施，重启后丢失）：
adb shell "date -s '2026-09-19 21:30:00'"
```

**受控实验结果（2026-09-19）：✅ DTLS 协议层【不校验证书有效期】**

```
① 生成已过期证书：notBefore=2019-01-01, notAfter=2020-01-01
   python3 app/tools/net/webrtc/dtls/gen_dtls_cert.py --out /tmp/dtls-expired \
       --not-before "2019-01-01" --not-after "2020-01-01"
② 用它做 DTLS 服务端（当时真实时间 = 2026-09-19）
③ 结果：★ DTLS 握手成功（证书已过期 6 年）
```

**结论与机制**：WebRTC 的证书信任模型**不走 CA 链**，而是靠 **SDP `a=fingerprint`
做带内绑定** —— 客户端把收到的证书算 SHA-256，和 SDP 里声明的值对比，
一致即认为可信。**日期字段在这个模型里不参与校验**。

> ⚠️ **仍然保留的不确定性**：这是用 `openssl s_client` 测的，**不是 Chrome**。
> 最终确认放在**关卡 6**（Chrome 真正连接）。风险等级：⚠️ → **低**。

**可选解法**（按正规程度排序）：
- [ ] `CONFIG_RTC_HCTOSYS=y` + RTC 电池（最正规）
- [ ] NTP 客户端（`busybox ntpd` / `chronyd`）
- [x] ~~证书有效期设成 2000–2100~~ → ✅ 已确认**不需要**（日期不参与校验），
      但 `gen_dtls_cert.py` 的默认值仍是 2000–2100（无害且更保险）

### 风险 #2：SDP profile 声明 vs 事实

**现象**：声明 `42e01f`(Baseline 3.1)，实际 `640028`(High 4.0)，Chrome 照样解（见 §2.4 发现3）

**策略**：
- [ ] **A（优先）**：如实声明 `640028` —— 规范正确，但 answer 可能不匹配 offer 的 fmtp
- [ ] **B（退路）**：回显 offer 的值（MediaMTX 做法）—— 靠带内 SPS 兜底

**验证**：先试 A，若 Chrome 拒 answer 则退 B

### 其他待测

- [ ] 板子内存余量（`adb shell free -m`）—— WebRTC 上下文 5–10 MB
- [x] ~~CPU crypto 扩展~~ → ✅ **已实测：有 `aes/pmull/sha1/sha2/crc32`**
      `adb shell 'grep -o -E "\b(aes|pmull|sha1|sha2|crc32)\b" /proc/cpuinfo | sort -u'`
      内核侧也用证（`config-6.1`）：`CONFIG_CRYPTO_AES_ARM64_CE=y` / `_CE_BLK=y` /
      `SHA2_ARM64_CE=y` / `GHASH_ARM64_CE=y` → **不用改 `cortexa53-crypto`**（省掉全量重建 sstate）
      - 编译参数实测：`-mcpu=cortex-a53+crc`（**无 `+crypto`**）
      - 但 OpenSSL 用 `crypto/armcap.c` 的 `getauxval(AT_HWCAP)` **运行时探测**，
        且 AES 汇编在文件内用 `.arch armv8-a+crypto` 自声明 → **预期不影响**
      - 最终确认时机：关卡 6 出画面后看 CPU 占用（< 30% 则无需管）
- [ ] MPP 能否同时跑两路编码（主码流 High 给 RTSP + 子码流 Baseline 给 WebRTC）

### 风险 #3：externalsrc 的 `oe-workdir` 会被 `rm_work` 删（已解决）

`local.conf` 开了 `INHERIT += "rm_work"`，构建完会清空 `${WORKDIR}`，
连带删掉 `externalsrc` 建的 `oe-workdir` 软链 → `app/Makefile` 找不到头文件/库。

**解法**：`local.conf` 加（注意：这里写 **recipe 原名**，不是重命名后的包名！）
```conf
RM_WORK_EXCLUDE += "libsrtp"
CORE_IMAGE_EXTRA_INSTALL += "libsrtp"    # → rootfs 里叫 libsrtp2-1
CORE_IMAGE_EXTRA_INSTALL += "libssl"     # → rootfs 里叫 libssl3
```

#### 🔴 `CORE_IMAGE_EXTRA_INSTALL` 必须写 recipe 原名（踩过）

写 `libssl3` 会直接报错：
```
ERROR: Nothing RPROVIDES 'libssl3'
```

**机理**（`sources/poky/meta/classes-global/debian.bbclass`）：
```python
# 文件第 7 行注释：
# Debian package renaming only occurs when a package is built

def socrunch(s):          # 按 SONAME 重命名
    m = re.match(r"^(.*)(.)\.so\.(.*)$", s)
    ...
```

| recipe `PACKAGES` 里的名字 | 构建后实际包名 | 规则 |
|---|---|---|
| `libssl` | **`libssl3`** | `libssl.so.3` → 名字+主版本 |
| `libcrypto` | **`libcrypto3`** | 同上 |
| `libsrtp`（我们建的 recipe）| **`libsrtp2-1`** | 数字紧邻时加连字符 |

**原因**：`debian.bbclass` 的重命名发生在**包构建完成后**（写进 pkgdata），
而 bitbake 的**依赖解析阶段**只认 recipe 的 `PACKAGES`（= 原名）。
所以 `CORE_IMAGE_EXTRA_INSTALL` 写原名，构建后 manifest 里自然显示重命名后的名字。

**验证方法**（别只看 manifest，直接查真实包名）：
```bash
# 看 recipe 声明
bitbake -e openssl | grep -E "^PACKAGES="
# 看实际编出的 ipk
ls build/tmp/deploy/ipk/cortexa53/ | grep -E "libssl|libcrypto"
# 解 ipk 的 control 看 Provides（重命名后会 RPROVIDES 原名）
ar x build/tmp/deploy/ipk/cortexa53/libssl3_3.2.6-r0_cortexa53.ipk && \
    tar -xzOf control.tar.gz ./control | head -n 20
```

**⚠️ 镜像必须重编才会生效**：`local.conf` 改完要 `bitbake core-image-minimal` +
`./scripts/build-update-img.sh` + 重刷。光加配置不重编 → manifest 里看不到。

**烧录验证**（★ 别用 `libcrypto.so.3` 当判据 —— 旧固件里也有）：
```bash
adb shell 'ls -la /usr/lib/libssl.so.3 /usr/lib/libsrtp2.so.1'
# 旧固件：No such file   新固件：存在 ✅
```

### ⚠️ 教训：`local.conf` 不在 `.gitignore` 里，应该进 git

它承载了大量手写决策（特性瘦身 / 镜像源 / 9 个 `CORE_IMAGE_EXTRA_INSTALL` 及理由）。
误删时可用 **VS Code Local History** 恢复：
```
~/.vscode-server/data/User/History/<hash>/entries.json   ← 索引
~/.vscode-server/data/User/History/<hash>/<id>          ← 各版本内容
```
⚠️ 但本地历史**只在文件被 VS Code 打开并保存过**时才捕获 —— 纯终端改的不会有。

---

## 五、命令速查

```bash
# ── 板子 ──
adb shell ps | grep cam_media                       # 进程
adb shell netstat -tuln | grep 554                  # 端口
adb shell tail -40 /userdata/log/cam.log            # 日志
adb shell cat /proc/uptime                          # 确认没重启过
adb shell 'killall cam_media'                       # ⚠️ 别用 kill -9（看门狗会重启板子）

# ── 端口转发 ──
adb forward --remove-all
adb forward tcp:1554 tcp:554
adb forward --list

# ── 验证通路 ──
ffprobe -v error -show_entries stream=codec_name,profile,level,width,height,has_b_frames \
  -of default=noprint_wrappers=1 -rtsp_transport tcp rtsp://127.0.0.1:1554/cam/main

ffmpeg -rtsp_transport tcp -i rtsp://127.0.0.1:1554/cam/main -frames:v 5 -f null -

# ── 抓码流分析 SPS/PPS ──
ffmpeg -v error -rtsp_transport tcp -i rtsp://127.0.0.1:1554/cam/main \
  -t 2 -c copy -f h264 /tmp/probe.h264 -y
python3 /tmp/parse_sps.py /tmp/probe.h264

# ── MediaMTX ──
cd /tmp && nohup ./mediamtx /tmp/cam.yml > /tmp/mediamtx.log 2>&1 &
tail -f /tmp/mediamtx.log
./mediamtx --validate-conf /tmp/cam.yml
pkill -f mediamtx

# ── 拿 answer SDP 参照（WHEP）──
curl -s -X POST -H 'Content-Type: application/sdp' \
  --data-binary @/tmp/offer.sdp http://127.0.0.1:8889/cam/whep -o /tmp/answer.sdp

# ── 弱网模拟（关卡 7/8 用）──
sudo tc qdisc add dev <if> root netem loss 5%
sudo tc qdisc add dev <if> root netem delay 100ms
sudo tc qdisc del dev <if> root
tc -s qdisc show dev <if>

# ── 浏览器 ──
# chrome://webrtc-internals     ← ★ 必须先开这个，再开视频页

# ── DTLS 单测（关卡3，开发机跑，不碰板子）──
cd ~/rv1126b-ipc/app/tools/net/webrtc/dtls
./dtls_selftest.sh                        # ★ 4 阶段自检（编译 + 端到端握手）

# 手动起服务端（自动生成证书）
gcc -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter \
    -o /tmp/dtls_probe dtls_probe.c ../../../lib/net/webrtc/dtls/dtls_session.c \
    -I../../../lib/net/webrtc/dtls -lssl -lcrypto
/tmp/dtls_probe 4445                      # 自动生成自签证书
/tmp/dtls_probe 4445 cert.crt cert.key    # 用指定证书（生产路径）

# 客户端（★ -use_srtp 必须显式给，否则协商不出 profile）
openssl s_client -dtls1_2 -connect 127.0.0.1:4445 \
    -use_srtp SRTP_AES128_CM_SHA1_80

# 生成任意有效期的证书（cryptography 库，可造"已过期"/"未生效"）
python3 gen_dtls_cert.py --out /tmp/dtls-normal                    # 2000-2100
python3 gen_dtls_cert.py --out /tmp/dtls-expired \
    --not-before "2019-01-01" --not-after "2020-01-01"             # 已过期

# ── DTLS 上板（关卡3，板子与开发机同路由器可直连）──
CROSS=/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/buildroot/output/alientek_rv1126b/host/bin/aarch64-buildroot-linux-gnu-gcc
cd ~/rv1126b-ipc/app
$CROSS -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter \
    -Ilib/net/webrtc/dtls \
    tools/net/webrtc/dtls/dtls_probe.c lib/net/webrtc/dtls/dtls_session.c \
    -lssl -lcrypto -o build/dtls_probe
adb push build/dtls_probe /userdata/ && adb shell 'chmod +x /userdata/dtls_probe'

# ★ setsid 断开与 adb shell 的关联，否则 adb 一断开进程就死
adb shell 'setsid /userdata/dtls_probe 4445 > /userdata/dtls_srv.log 2>&1 < /dev/null &'
sleep 3 && adb shell 'cat /userdata/dtls_srv.log'

# 开发机当客户端（板子 192.168.0.158）
openssl s_client -dtls1_2 -connect 192.168.0.158:4445 \
    -use_srtp SRTP_AES128_CM_SHA1_80

# ★ 真正的判据在板子侧日志，不在 s_client
#   （s_client 显示 Cipher: 0000 是正常的 —— probe 握手完就退出）
adb shell 'cat /userdata/dtls_srv.log' | grep -E "握手成功|密码套件|SRTP"
adb shell 'killall dtls_probe'            # 清理

# ── 板子库依赖自检（刷机后必做，★ 别拿 libcrypto 当判据）──
adb shell 'ls -la /usr/lib/libssl.so.3 /usr/lib/libsrtp2.so.1'
# 旧固件 → No such file；新固件 → 存在 ✅

# ── SRTP 单测（关卡1，开发机跑，不碰板子）──
cd ~/rv1126b-ipc/sources/libsrtp
meson setup /tmp/libsrtp-native -Dtests=enabled -Dcrypto-library=openssl \
    -Dpcap-tests=disabled -Dcrypto-library-kdf=disabled
ninja -C /tmp/libsrtp-native
/tmp/libsrtp-native/test/roc_driver        # ★ ROC 专项（官方）
/tmp/libsrtp-native/test/srtp_driver -v    # ★ 主测试（含 out_of_order_after_rollover）

cd ~/rv1126b-ipc/app/tools
gcc -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter \
    -o /tmp/srtp_session_test srtp_session_test.c \
    ../lib/net/srtp/srtp_session.c \
    -I../lib/net/srtp -I/tmp/libsrtp-native/include \
    -L/tmp/libsrtp-native -lsrtp2 -lcrypto
LD_LIBRARY_PATH=/tmp/libsrtp-native /tmp/srtp_session_test   # ★ 本项目 56 项断言

# ── 关卡4 一键回归（DTLS↔SRTP 对接，★ 含独立实现交叉验证）──
cd ~/rv1126b-ipc/app/tools/net/webrtc/dtls_srtp
./dtls_srtp_selftest.sh
#   5 阶段：依赖 → 编译 → C单测(39项) → 发射器 → ★ Python 独立实现交叉验证
#   ✅ 全部通过（4 个阶段）
#   日志在 /tmp/dtls_srtp_selftest/

# ── 关卡4 端到端联调（真实 DTLS 握手 → SRTP 加密 → 独立验证）──
# 终端 A：起服务端（会自动打印指纹、导出密钥、加密一个包、写出 3 个 hex）
cd ~/rv1126b-ipc/app/tools/net/webrtc/dtls_srtp
LD_LIBRARY_PATH=/tmp/libsrtp-native /tmp/dtls_srtp_e2e 4470 \
    /tmp/dtls-normal.crt /tmp/dtls-normal.key /tmp/e2e
# 终端 B：真实握手
openssl s_client -dtls1_2 -connect 127.0.0.1:4470 \
    -use_srtp SRTP_AES128_CM_SHA1_80
# 终端 C：★ 独立实现验证（这一步是"能跟浏览器互通"的真证据）
python3 dtls_srtp_crosscheck.py /tmp/e2e_km.hex /tmp/e2e_pkt.hex /tmp/e2e_plain.hex
#   [0] PRF 自检（RFC 3711 附录 B.3 官方向量）—— ★ 必过，否则后面全是错的
#   [4] ✅ 认证标签验证通过
#   [5] ✅ 完全一致
#   [6] ✅ ROC+1 被正确拒绝

# ── 关卡5 一键回归（SDP 生成/解析，★ 含字节级换行符校验）──
cd ~/rv1126b-ipc/app/tools/net/webrtc/sdp
./sdp_selftest.sh
#   4 阶段：编译 → C单测(100项) → 演练(解析→生成) → ★ 字节级校验
#   带真实 offer 跑：./sdp_selftest.sh /tmp/chrome_offer.sdp

# ── 拿【真实 Chrome offer】（★ 强烈建议做一次）──
# ① 起静态服务器
cd ~/rv1126b-ipc/app/tools/net/webrtc/sdp && python3 -m http.server 8099
# ② Chrome 打开 http://127.0.0.1:8099/get_offer.html → 点「生成 offer」→「复制」
# ③ 粘贴存文件
cat > /tmp/chrome_offer.sdp      # 粘贴后 Ctrl+D
# ④ 用真实 offer 跑
./sdp_selftest.sh /tmp/chrome_offer.sdp

# ── libsrtp 编译（Yocto）──
cd ~/rv1126b-ipc/sources && source oe-init-build-env ../build
bitbake libsrtp
ls -1 build/tmp/work/cortexa53-poky-linux/libsrtp/2.5.0/packages-split/   # 看包名
readelf -d .../libsrtp2/usr/lib/libsrtp2.so.1 | grep NEEDED              # 应见 libcrypto

# ── 交叉编译产物链接检查 ──
$CROSS_PREFIX-readelf -d app/build/cam_media | grep NEEDED

# ── Makefile 多行变量续行符检查 ──
awk 'NR>1 && /^[ \t]+[-$A-Za-z]/ && prev !~ /\\$/ {print NR": "$0} {prev=$0}' app/Makefile
```

---

## 六、更新日志

| 日期 | 变更 |
|---|---|
| 2026-09-19 | 创建文档；关卡 0 完成（探路 + 基线 + 3 项发现 + 1 个既有 bug） |
| 2026-09-19 | 关卡 1 知识点修正：① ROC 归属改为"待查 libsrtp"（原表述矛盾）② ROC 算法换成 Pion 完整版（原 RFC 原文只处理顺序到达，缺乱序）③ 补 9 条测试向量 ④ 实施顺序新增第 ⓪ 步 |
| 2026-09-19 | **关卡 1 完成**：① libsrtp 2.5.0 引入项目（`sources/libsrtp/` + meta-cam recipe，OpenSSL 版）② `srtp_session.{h,c}` 写完（~290 行）③ 8 组单测 **56 项断言全过**（含 ROC 回绕与乱序）④ `rtp_h264.h` 缓冲区 +144 ⑤ `app/Makefile` 接入 |
| 2026-09-19 | 关卡 1 事实修正（均经查证）：① ROC 确认在 libsrtp 内部（`srtp_index_guess` @ `rdbx.c:175`）② **发现 `srtp_get/set_stream_roc` API** → 回绕验证升为直接断言 ③ 尾部预留量是 **144**（`SRTP_MAX_TRAILER_LEN`），不是 10 ④ **`allow_repeat_tx` 只管发送侧**（原表述把作用侧搞反）⑤ CPU 有 crypto 扩展，风险排除 |
| 2026-09-19 | **关卡 2 完成**：① `stun_message.{h,c}`（SHA1/HMAC-SHA1/CRC32 全自研，不依赖 OpenSSL）② `stun_server.{h,c}`（UDP + 用 Magic Cookie 分流 STUN/媒体 —— 与 SRTP 共端口的前提）③ **三重验证全过**（RFC5769 向量 + 环回自测 + **Python 独立实现交叉验证**）④ `stun_probe.py` 破解了"自己验自己"的盲区 |
| 2026-09-19 | **关卡 3 完成**（实耗 1 天）：① `dtls_session.{h,c}` 服务端实现（cookie 防放大 + 地址绑定 + 重传驱动 + 密钥导出）② **踩了 11 个坑**全记录（最重要：`X509_sign` 返回**签名字节数 71** 而非 1，被误判为失败，一度误以为 OpenSSL 1.1.1 兼容问题）③ **开发机 + 板子双环境验证通过**（1.1.1f / 3.2.6 各一次），协商 `ECDHE-ECDSA-AES256-GCM-SHA384` + `SRTP_AES128_CM_SHA1_80`，导出 60B 密钥 ④ `dtls_probe.c` + `dtls_selftest.sh` + `gen_dtls_cert.py` ⑤ 两条证书路径（文件 / 自动生成）都跑通 |
| 2026-09-19 | **风险 #1 结论**：受控实验证明 **DTLS 协议层不校验证书有效期**（用已过期 6 年的证书握手照样成功）。机制：WebRTC 靠 SDP `a=fingerprint` 绑定，不走 CA 链。风险 ⚠️ → **低**（最终确认在关卡 6）|
| 2026-09-19 | **libssl 上板**：`local.conf` 加 `CORE_IMAGE_EXTRA_INSTALL += "libssl"`（★ **写 recipe 原名**，写 `libssl3` 会报 `Nothing RPROVIDES`），重编镜像 + 重刷后 `/usr/lib/libssl.so.3` 就位 |
| 2026-09-19 | **纠错**：① `BIO_CTRL_DGRAM_SET_CONNECTED` 只置标志位、**不替你 connect socket**（这是 errno=89 的根因）② `X509_sign()` 返回值是字节数不是 1 ③ `CORE_IMAGE_EXTRA_INSTALL` 用 recipe 原名 ④ 板子上**没有** `openssl` 命令 |
| 2026-09-20 | **关卡 4 完成**（实耗 1 天）：① `dtls_srtp.{h,c}`（RFC 5764 §4.2 拆分 + 建收发两套会话）② **C 单测 39 项全过**（用顺序字节材料，任何偏移错误都无处可藏）③ **★ Python 独立实现交叉验证通过** —— 手写 RFC 3711（PRF/IV/AES-CM/HMAC）解开我们加密的包 ④ `dtls_srtp_e2e.c` 打通**真实 DTLS 握手 → 导出密钥 → SRTP 加密 → 独立验证**全链路 ⑤ `dtls_srtp_selftest.sh` 一键回归 |
| 2026-09-20 | **关卡 4 踩坑（★ 最有价值的一条）**：交叉验证首次失败，root cause 是**认证消息的拼接顺序** —— 其实现是 $M = \text{packet} \| \text{ROC}_{be32}$（**包在前**），我最初按 RFC 文字理解写成了 `ROC‖packet`。两套顺序【症状完全一样】（都是标签不匹配），所以**必须先用一个已知权姁向量（RFC 3711 附录 B.3）把 PRF 固定下来**，才能确定错在哪一环。已把 PRF 自检做成验证脚本的必跑第 0 步 |
| 2026-09-20 | **关卡 5 完成**（实耗半天）：① `sdp_builder.{h,c}` —— 解析 offer（PT/SSRC/ICE凭据/指纹/candidate）+ 生成 answer ② **C 单测 100 项全过** ③ **字节级校验**：26 行全 CRLF、0 裸 LF ④ `sdp_probe` 跨模块取 DTLS **真实指纹**（防止 answer 指纹与握手证书不一致）⑤ `get_offer.html` 用于拿真实 Chrome offer ⑥ `sdp_selftest.sh` 一键回归 |
| 2026-09-20 | **关卡 5 踩坑**：写测试时把 `rtx` 的 **payload type (109)** 错当成 **SSRC** 存入 `u32_ssrc_rtx` —— 两个完全不同的概念（载荷类型号 vs 源标识）。同时发现 FID 解析只读了第一个 token，导致 RTX SSRC 永远取不到。修正后 100/100。**教训：同一个名字里的两个概念（PT / SSRC）必须分字段存** |
| 2026-09-20 | **关卡 6 代码完成**（⚡ 1 天）：① `webrtc_session.{h,c}`（PT 从 SDP 取、DTLS↔SRTP 接缝、MSG_PEEK 分流、关键帧同步）② `webrtc_http.{h,c}`（极简 HTTP 信令 + CORS + OPTIONS 预检 + 静态文件）③ `index.html`（Chrome 测试页，带内建诊断）④ **开发机验证全通**：曲曲曲型信令→answer 12 项字段全过→STUN 响应 `0x0101`→**DTLS 握手成功**→状态机 `IDLE→ANSWERED→DTLS_DONE`，**收发两套 SRTP 会话都已就绪** ⑤ 补了 `rtp_h264` 的 PT 可配置（RTSP 零回归） |
| 2026-09-20 | **关卡 6 踩坑**：① ★ **`sscanf` 返回值是匹配的说明符个数**，格式串 `"%15s %511s"` 最多返回 2，写成 `if (3 != sscanf(...))` → 恒为真 → **所有请求都报 malformed**（连 curl 都进不来，而日志里连一行 `[http]` 都没打，极难定位）。⚠️ 这是重犯 —— `rtsp_protocol.c:98` 已记过同样的坑 ② 栈上分配 170KB 缓冲 → 改 `static`（单请求串行处理下安全） ③ `-Wshadow` 拦下重复变量名 |
| 2026-09-20 | **关卡 6 完成 ✅**（实耗 1 天）—— **Windows Chrome + 手机浏览器均已出画面** |
| 2026-09-20 | **关卡 6 ★★ 上板暴露致命 bug 并修复**：症状 = **第一次打开完全正常，之后永久卡住**；日志 **4.5 万行/秒**、5 分钟刷 10MB；`dtls_failed` 达 **455 万**。**根因是两个 bug 叠加成忙等死循环**：① `dtls_session` 失败路径（`fail:` / 两处 timeout）**不释放 `pst_ssl`** → 之后每次握手都 `DTLS_ERR_BUSY` 立刻返回 ② `recv_thread` 里握手失败时**一个字节都没读走**，而 `poll` 只在"有未读数据"时返回 → peek 同一个包无限循环，CPU 烧光、发送线程饿死。**修复四层**：① `dtls_session_reset()` + 所有失败路径都调用（治本）② 失败后 `udp_drain()` 排空 + 指数退避（兜底）③ `handle_offer` 完整重置（含 `connect(fd, AF_UNSPEC)` 解绑，否则换设备永远连不上）④ `st_pair_lock` + `pair_acquire/swap` 防 use-after-free。**⚠️ 重要设计约束**：`dtls_session_reset()` 只能由 SSL 对象的【所有者】（收包线程）调用，HTTP 线程直接 `SSL_free` 会 use-after-free → 改成置标志 `b_need_dtls_reset` 由收包线程消费。**验证**：开发机 + 板子各连续 3~5 次连接，`dtls_ok=N`、`dtls_failed=0`、日志 267 行/20KB |
| 2026-09-20 | **关卡 6 ★ 方法论教训**：`webrtc_client_probe.py` 每次只跑**一次**连接，而该 bug 的触发条件是**第二次 `handle_offer`** —— 开发机"全通"与这个 bug **完全相容**。**结论：验证脚本必须覆盖重复操作（重连/刷新/换客户端），单次流程跑一万遍也测不出"状态未复位"类 bug**。 |
| 2026-09-20 | **关卡 6 新增三条速判**（不用看浏览器，问服务端即可定位）：`dtls_failed` 应为 **0**（>1000 = 死循环）；`recv_dtls` 每次连接应 **+2**（+上万 = 死循环）；`frames_sent` 应**持续增长**（冻结 = 发送线程被饿死）|
| 2026-09-20 | **关卡 6 ★★★ 第二轮实测暴露 Bug B（破坏性更大）**：症状 = Windows 正常 + 手机正常 → **手机上点停止** → **Windows 也停** → **再打开完全没反应**。**根因**：客户端关闭后内核回 ICMP Port Unreachable，对【已 connect 的 UDP socket】Linux 会把它**排队到下一次 recv** 返回 `ECONNREFUSED` —— 而旧代码 `if (ssize<=0) { if(EAGAIN) continue; break; }` **把任何非 EAGAIN 的 errno 都当作致命错误 `break` 退出收包线程** → 服务端**永久失聪** → 所有客户端黑屏（HTTP 信令还活着，所以浏览器能拿到 answer 但 UDP 无人接收）。**修复四层**：① 按 errno 分类，瞬态 ICMP 错误**不退出线程**（清 peer + 拆 pair + 标记复位 + `connect(AF_UNSPEC)` 解绑 + `continue`）② ★ `poll` 的 **`POLLERR` 也要进 recvfrom**（UDP 收到 ICMP 时 poll 返回的是 POLLERR 不是 POLLIN，只看 POLLIN 会忙等烧 CPU）③ 连错计数 + 大阈值（区分瞬态 vs socket 真坏）④ `sendto` 失败也摘 peer。新增 `recv_icmp_errors` 统计便于排障 |
| 2026-09-20 | **关卡 6 ★ 为测 Bug B 补上了探针的合成帧推送**（`webrtc_probe.c` 头注释一直承诺"合成假帧"但代码里没有 —— **正是这个缺口让 Bug B 漏过第一轮**）。原因：探针不推流 → 服务端不发包 → **不会产生 ICMP** → 测不到容错逻辑。补上后本地完整复现并验证：断开 → 线程存活 → 重连 3 次全成功 |
| 2026-09-20 | **关卡 6 板子完整复现用户操作序列通过**：A.客户端1连接 ✅ → B.客户端2连接 ✅ → C.客户端2**断开** → 收包线程**存活** D.客户端1**不受影响**继续推流；断开后重连 3 次全成功；`dtls_failed`=0、`收包线程退出`=0、`frames_sent`=734 持续增长 |
| 2026-09-20 | **🎉 关卡 6 真实浏览器验收通过**（Windows Chrome + 手机）：操作序列 = Win 打开✅ → 手机打开✅ → **手机点停止 → Win 不受影响继续播放**✅ → 重连正常✅。服务端数据：`offer_received=12`、`dtls_ok=12`、**`dtls_failed=0`**、**`收包线程退出=0`**、`frames_sent=11557`（持续增长）、`bytes_sent=188MB`、`recv_icmp_errors=9`。★ **最有说服力的一条**：9 次 ICMP 错误（客户端断开产生）被**正确容忍**，而收包线程始终存活 —— 修复前**任意一次**都会让服务端永久失聪 |
| 2026-09-20 | **关卡 7 完成（代码 + 开发机全链路验证）**：① `rtcp_packet.{h,c}`（NACK/PLI/FIR/RR 解析构造，**复合包遍历**）② `rtcp_nack_buffer.{h,c}`（256 槽环形重传缓冲，**存加密前的明文**）③ `srtp_session` 新增 **SRTCP 接口** + `srtp_session_create_ex()` ④ `dtls_srtp` 新增 **RTCP 专用会话** ⑤ `webrtc_session` 收包分流加 RTCP 分支 + 重传 + **IDR 节流钩子** ⑥ `media_pipeline` 接上 `fn_request_idr`（依赖反转，让 session 可脱机测试）。**测试三层全过**：RTCP 单测 **87 项**（ASan/UBSan）+ **SRTCP 端到端 40 项** + Gate 6 回归（5 次连接全成功、断开重连正常、收包线程存活）|
| 2026-09-20 | **关卡 7 ★★★ 踩坑（最有价值的一条）**：SRTCP 加解密**总是失败（错误码 13 = no_ctx）**，而 RTP 完全正常。**根因**：libsrtp 处理 RTCP 时用**包自己的 sender SSRC**查找 stream（`srtp_protect_rtcp_mki()` 里 `srtp_get_stream(ctx, hdr->ssrc)`），而 RTCP 的 sender SSRC 是**浏览器的**，不等于我们 `ssrc_specific` 设的媒体 SSRC → 查找失败。**症状极具迷惑性**：看起来像"SRTCP 没编进去"或"libsrtp 版本问题"。**解法**：RTCP 会话用 **`ssrc_any_outbound`**（允许为任意发送方 SSRC 动态插入 stream），且**必须是独立会话** —— 不能把媒体会话也改掉（会失去 SSRC 严格校验，串流不再被拦）|
| 2026-09-20 | **关卡 7 ★★ 单测抓出两个"看起来在工作"的 bug**：① **反馈包长度检查用错基准** —— `rtcp_parse()` 传给 handle_fb 的 `u32_body` **不含** 4 字节 RTCP 头，而判断写成 `< RTCP_FB_HEADER_BYTES`(12) → **PLI（包体 8 字节）被误判"太短"丢弃，NACK（包体 12）恰好通过** → 症状是"PLI 永远收不到、浏览器请求关键帧没反应，而 NACK 却正常"，看起来像"PLI 逻辑没写对"。修正：新增 `RTCP_FB_BODY_MIN_BYTES = 8` ② **空 RR 不上报** —— 原来 `if (0 == blocks) return;` 导致**空 RR 完全不触发回调**，而 RFC 3550 §6.1 要求 RTCP 必须复合、第一个子包必须是 SR/RR，所以**空 RR 是最常见形态**（浏览器单向接收时只发它当复合包头）|
| 2026-09-20 | **关卡 8 完成（多客户端支持，实耗半天）**：实测暴露"手机连上 Windows 断流"——根因是 **ICE 要求 DTLS/SRTP/STUN 共用单端口 + `connect()` 绑定对端** ⇒ 单 socket 单会话**物理上不可能同时服务两个客户端**。解法：**每客户端一个独立 socket/端口**（ICE 标准做法，`u16_candidate_port` 取会话实际端口）。① 新增 `webrtc_server.{h,c}`（槽位管理/端口递增分配/空闲回收）② `webrtc_http` 双模式（`_create` 单会话 / `_create_multi` 多会话）③ `stream_queue` 本就支持多消费者 → **媒体分发零改动** ④ 新增 `multi_client_probe.py` 并发验证脚本。**验证**：4 客户端并发拿到的端口全不同（42000-42003）、DTLS 全成功、空闲回收 `expired=4`、ASan 0 报错、单会话/RTCP/SRTCP 全部回归通过 |
| 2026-09-20 | **🎉 关卡 8 真实浏览器验收通过**：Windows + 手机**同时**连接，两边画面都正常、互不影响。服务端数据佐证：`mode=multi`、`created=6`/`expired=5`（★ 回收机制在工作）、**`recv_srtcp=57` + `rtcp_rr=57`**（★★ 关卡 7 的 RTCP 通道确实打通了 —— 这个字段之前一直是 0）、`rtcp_pli=0`（画面正常故无关键帧请求）、`send_errors=0`。这是"手机连上 Windows 就断"问题的最终闭环 |
| 2026-09-20 | **关卡 8 踩坑（三个"单客户端测不出来"的 bug）**：① **double free 崩溃** —— `reap()` 分两遍（锁内摘链/锁外销毁），但摘链函数自己又调了一次 `webrtc_session_destroy()` → 第二遍重复释放（SIGABRT）。修正：改名 `slot_detach_session()`，**只摘链不销毁** ② **`srtp_init()` 竞态** —— 裸 `static s32_inited` 不是线程安全的，两个 DTLS 线程并发建会话时会同时通过检查 → **只有多客户端时第二个会话失败**（看起来像密钥问题）。修正：`pthread_once`（保证"只执行一次**且其它线程等它做完**"）③ **回收判据用错维度** —— 原来把 `frames_sent`（**我们发出去**的量）当活跃信号，但它与会话在不在无关（发送线程一直推）→ 会话永不回收 → 槽位耗尽（症状"用一会儿就连不上，重启才好"）。修正：只看 `recv_total`。④ 附带发现：`reap()` 只挂在 `acquire()` 上 ⇒ 没有新 offer 时永不回收，需同时在 `get_aggregate()` 触发 |
| 2026-09-20 | **关卡 7 ★ 方法论：为什么必须做「SRTCP 端到端」这一层**。RTCP 单测验的是**明文**解析（"自己验自己"），但真实链路里浏览器发的是**SRTCP 密文**，中间有 3 个独立的、**都会静默失败**的点：判据错 / 加解密不配对 / 解密后偏移错。**`ssrc_specific` 那个错误码 13 正是在第 2 层才暴露的** —— 第 1 层完全不涉及 libsrtp 的 SSRC 查找。→ 与关卡 4 的"Python 交叉验证"同一逻辑：**跨过库边界的那一步必须单独验证** |
| 2026-09-20 | **关卡 9 步骤①②③ 完成**：① RTP 头扩展（transport-cc，`0xBEDE` + 2 字节 BE 序号；`set_twcc_ext_id()` 拒绝保留 ID 15，**同时识别 `transport-wide-cc` 与 `transport-cc` 两个 URI** —— Chrome 用的是 draft 那个）② `twcc_feedback.{h,c}` 解析（**67 项断言**）③ `gcc_delay.{h,c}` 延迟梯度 + Kalman + 自适应阈值 + 过载检测（**44 项断言**）|
| 2026-09-20 | **关卡 9 ★★ 最关键的事实核查：必须用 FMT=15 而不是 RFC 8888 的 FMT=11**。RFC 8888 是**正式标准**（PT=205, FMT=11, 逐包 16 位字段），但其**摘要/前 4 字节与 draft 完全不同** → 若照 RFC 实现，浏览器发来的 draft 格式（FMT=15, chunk 压缩）会被我们**静默丢弃**：收不到任何带宽信息、码率永远不动，**而且不报错不崩溃**。Chrome / Firefox / pion 全部用 `draft-holmer-rmcat-transport-wide-cc-extensions-01`。⚠️ 这类"标准 vs 事实标准"的分歧必须**查参考实现**而不是只读 RFC |
| 2026-09-20 | **关卡 9 ★ 单测抓出的两个"静默错误"**：① **测试数据的手算位域错了** —— 手写 `0xBFFC` 期望"10 收到"，实际解码是 12 收到 / 2 未收到。**教训（第二次重申）**：位域测试数据必须**用脚本生成**，不能手算 ② **喂给 `threshold_update` 的量纲错了** —— 传了原始 `estimate`，但函数期望的是放大后的 `t = numDeltas × estimate` → 导致 `|est| < thresh` 几乎恒真 → **阈值只降不升 → 饥饿**。这个 bug 是**对比 pion 的 `compare()`（它调 `a.update(t)`）**才发现的 |
| 2026-09-20 | **关卡 9 步骤④ 完成（码率控制 AIMD + 状态机），141/141 断言**。新增 `gcc_send_history.{h,c}` + `gcc_rate.{h,c}`。核心链路打通：`Δd → Kalman → usage → 状态机 → target bps → min(延迟路, 丢包路)` |
| 2026-09-20 | **关卡 9 ★★ 反直觉点：减码率减的是「接收码率」不是「target」**。pion 的 `decrease()` 是 `target = beta × latestReceivedRate`（beta=0.85），**不是** `beta × target`。差别巨大：真实瓶颈 1Mbps 而 target 已虚高到 4Mbps 时，用 target 减要**连降 8 次**（这 8 个周期链路一直过载、持续卡顿），用接收码率减**一次到位**（0.85×1.0M = 850k）。★ 根本原因：接收码率是"链路真实交付了多少"的**证据**，而 target 是我们"希望的"值 |
| 2026-09-20 | **关卡 9 ★★ 上板前就靠单测抓出 3 个真 bug**（都是"能跑、不报错、但行为错"）：① **丢包路初始值把码率钉死** —— pion 把 `lossBitrate` 初始化为 `initialBitrate`，而最终码率取 `min(延迟路, 丢包路)` → 若丢包路**一直没被喂**（浏览器还没发丢包统计）就永久钉死 → **码率无论如何涨不过初始值**（而延迟路日志还在显示"正在增码率"，极难排查）。修正：初始设为**上限**（不构成约束）② **乘性增的 1.5× 上限有个洞** —— pion 写 `if (rate > cap && cap > target) return cap;`，当 `target` 已高于 `cap` 时第二个条件为假 → **整个约束被跳过** → 每轮 +8% **无界增长**（实测 target=2M/recv=819k 时一路涨到 max）。修正：`cap ≤ target` 时**原地不动** ③ **加性增分支有方向相反的陷阱** —— 朴素写法 `if (next > cap) next = cap;` 在 target 已高于 cap 时会把码率**一步砍掉 60%**（3M→1.2M，比 decrease 的 ×0.85 还狠），且**砍的时机与真实拥塞无关**。修正同上 |
| 2026-09-20 | **关卡 9 ★ 方法论：不变式要在「修改处」维护，不是「读取时」懒执行**。②③ 两个 bug 的**共同根因**是同一个：约束被写成"读取时夹取"而非"修改时保证" → 在"修改完"到"下次读取"之间的**窗口期**里，不变式是**不成立**的。任何别的代码路径（日志 / 单测 / 将来新调用方）读到那个窗口期的值都会看到违反不变式的数据。→ 与关卡 8 的"回收判据用错维度"同类：**正确性要由构造保证，不能靠"读之前一定有人先修好"** |
| 2026-09-20 | **关卡 9 ★ 我们相对 pion 的 3 处有意偏离（都记了理由）**：① `last_update_us` 在 init 时设好（pion 用零值 → 首次 increase 的 elapsed 是几十年 → 被 `min(...,1.0)` 截断 → 启动瞬间就跳 8%）② 接收码率在 `dt == 0` 时**不更新**（pion 会产生 `bits/0` → Go 里是 +Inf → `int(+Inf)` 是未定义行为）③ 丢包路初始值（见上）。→ **原则：偏离参考实现必须有明确理由并写进代码注释**，否则将来无从判断是"刻意"还是"抄漏了" |
| 2026-09-20 | **关卡 9 ★ 发现 pion 用「到达分组」而非逐包算梯度**（`arrival_group_accumulator.go`）：相邻包**出发间隔 ≤5ms 且到达间隔 ≤5ms** 归为一个"到达组"，用组首包的 departure/arrival 算 Δd。**目的**：一帧的包一次性突发发出、到达时被网络拉开 → 不分组会**误判拥塞**。⚠️ 我们的 `gcc_gradient_accumulate()` 是逐包的 → 这正是突发场景的隐患，缓解办法是步骤⑤的令牌桶 pacing（拉开出发间隔后逐包法就成立）。**已记入待办** |
| 2026-09-20 | **关卡 9 ★ 关键事实：TWCC 反馈里没有包大小**。反馈只给"收到没、什么时候到"，**不给 size** → 算不出"收到了多少字节" → 算不出接收码率 → **减码率就没基准**（而减码率恰恰是直接用接收码率 ×0.85）。所以必须有**发送侧记录表** `gcc_send_history`（seq → 出发时刻 + 字节数，容量 512 ≈ 1.2 秒 @4Mbps）。★ 用**直接索引** `seq % 512` 而非哈希（序号单调递增正好能用）；⚠️ 但序号会**回绕**（16 位），"同一代"判断必须按**模差值** `(查询-槽位) mod 65536 ∈ [0, 512)`，写错会让 512 个包前的旧记录被当成有效数据 → **RTT 全错但不报错** |
| 2026-09-20 | **关卡 9 步骤⑤⑥⑦ 完成**：⑤ 令牌桶 pacing（50 断言，独立线程，队列存**密文**以保证 SRTP 计数器与线序一致）⑥ SDP 接入 `transport-cc` extmap + `rtcp-fb`（121 断言）⑦ **上板验证**。累计单测 **537 项全绿** |
| 2026-09-20 | **关卡 9 ★★★ 上板发现 5 个 bug，全是「不报错但行为错」**：① **RTP 缓冲容量恰好卡在边界** —— `RTP_MAX_PACKET_BYTES` 原本 1556 = `12+1400+144` **恰好相等**，加 8 字节 twcc 扩展后整片分片 1420+144=1564 **超容** → **每个整片都被 SRTP 拒收** → 整帧丢弃。症状：4.1fps / 33kbps，但 `twcc_feedback` 还在涨（少数小分片挤过去了）→ **「反馈在工作」掩盖了「整帧被丢」**。修：+8 并加**编译期断言**，将来再加头字段会**编译失败**而不是上板才炸 ② 每组反馈只在**批次末尾**喂一次 usage → 逐包结果被覆盖，100+ 包交替 OVER/UNDER 时 DECREASE 几乎不触发 → **码率钉在上限**。修：**逐样本喂**（对齐 pion 的 `dsWriter`）③ 判「本轮是否变化」用了 `new != recorded` 的**嵌套**写法 → dirty 几乎不置位（`gcc_bps` 在动但 `gcc_bps_changes=0`）④ `MPP_ENC_SET_RC_CFG` **在本 SDK 已废弃**（日志明说 + 返回 `MPP_NOK`）→ 码率设置一直失败但只刷日志不崩。修：`MPP_ENC_SET_CFG` ⑤ **状态字段聚合遗漏**（同一个 bug 类连发 3 次）→ 写了 `tools/check_stats_wiring.py` **机械校验** 51 个字段在 3 处消费者里都处理 |
| 2026-09-20 | **关卡 9 ★★ 参数调优（P0）挖出两个根因，都在「时间戳」上**。**根因 A（量化）**：`estimate` 只有 `{-250, 0, +250, +500}µs` 四个值 —— TWCC 到达时间是 **250µs 量化**的，而我们包间隔只 2ms（8 个格）→ 每包 ±125µs → Δd ±250µs → **×60 放大 = ±15ms > 初始阈值 12.5ms** → **纯噪声就能触发 OVER/UNDER**。这也解释了阈值为什么自爬到 34ms。**根因 B（更关键）**：`departure` 记在**入队时刻**而非真正 `sendto` 时刻 → 队列深度抖动（0~5ms）污染出发间隔，而 TWCC 到达反映的是真实发送间隔 → **系统性负偏**（实测 -250~-814µs，局域网里**几乎从不出现正值**——物理上不可能）→ 制造**假的「轻载」信号把码率往上推** |
| 2026-09-20 | **关卡 9 ★★★ 真正机制：串行化延迟（serialization delay）= 包字节数 / 瓶颈带宽**。4Mbps 下发 1200B 包 = **2400µs**。一次突发内：出发间隔 50µs 但到达间隔 2400µs → **逐包 Δd = +2350µs 的假拥塞信号**，且它是**系统性的**（Kalman 滤不掉，因为它不是噪声而是确定性偏置）。★ 解法 = **到达分组**，用**组首包**算 Δd → 组内 Δd ≡ 0。单测对比：逐包 平均|Δd| = **3666µs** vs 分组 = **0µs**。⚠️ `GCC_GROUP_DEPARTURE_GAP_US`(1000) 与 `GCC_GROUP_ARRIVAL_GAP_US`(3000) **必须不同** |
| 2026-09-20 | **关卡 9 ★★★ 参数调优踩的 3 个坑（方法论价值高于 bug 本身）**：① **阈值 8000µs > pacer tick 5000µs** → 所有包并进一个**永不结束**的组 → **输出恒为零**；而「平均|Δd| = 0 < 300」**居然还通过了** —— **零输出伪装成了完美降噪**。★ 教训：**任何平均值/比值类断言必须同时断言样本数足够**。② 测试数据用了 **200µs** 包间隔（真实是 2ms）→ 得出「分组更差」的**错误结论**，白跑一轮。★ 教训：**测试模型的物理正确性决定了结论的正确性**。③ `departure` 记在入队处 —— **所有单测全绿，只有板子能暴露**。★ 最终判据：`estimate` 抖动 **±5µs**、`thresh` **6000µs（= 最小值，全灵敏度）**、`over/under` = **0/0**、`est/thr` = **0.001**、fps 24.8~30、码率 6.8Mbps |
| 2026-09-20 | **关卡 9 顺带挖出关卡 7 遗留 Bug：NACK 100% 未命中**。板子数据 `nackbuf_evicted/stored = 98.5%`、`hit = 0`、`nack_miss/nack_requested = 604/604`。**根因**：请求落后最新已发 **472~591** 个 seq，而缓冲只有 **256** 槽 → 必然全丢。★ 我最初的容量算法**漏了一项**：算了「200ms RTT × 608 包/s ≈ 122 够用」，**漏掉浏览器 jitter buffer 的累积延迟**（浏览器不会一丢包就报，它在攒帧，这段时间我们一直在发）→ 真实需求 591，是估算的 4.8 倍。修：`NACK_BUFFER_DEFAULT_SLOTS` **256 → 2048**（3.7s @557 包/s，余量 3.5×，3.2MB/会话） |
| 2026-09-20 | **关卡 9 ★ 排障字段不能用「两个不同时刻的值相减」**。我的 `nack_seq_gap` 是「最后一次请求 seq」减「当前最新 seq」—— 但**两者时刻不同**：浏览器是**爆发式**发 NACK（一串报完就长时间不发），而「最新 seq」还在涨 → 报出 **16363**（总共才发 16715 个包，荒谬）。★ 有意义的是「**请求发生那一瞬间**落后的包数」（实测 512）→ 改为 `u32_nack_seq_gap_peak` 取**峰值**（修复决策取决于最坏情况）。★ 且该值**应与槽位数并列观察**：若峰值接近槽位数 → 又该扩容了 |
| 2026-09-20 | **关卡 9 ★ 参数化测试的算术不能硬编码**。`rtcp_test.c` 里写死 `1000 + 256 = 1256` 构造「同下标覆盖」场景，容量改 2048 后这条**假失败**（1256 与 1000 不再是同下标）→ 该断言**测的是常量而不是逻辑**。改为 `1000 + NACK_BUFFER_DEFAULT_SLOTS` 与常量联动。★ 原则：改参数时测试应**跟着改**，而非崩掉 |
| 2026-09-20 | **关卡 9 修正观测口径①：kbps→bps 换算系数不统一**。同一个 `u32_bitrate_kbps` 在 `media_pipeline.c` 里用了**两种换算**：编码器 `*1024u`（→4194304）而 BWE 初始值 `*1000u`（→4096000），**差 98304 bps（2.4%）** → GCC 一启动就拿到 4096000 → **立刻把编码器从 4194304 调到 4096000，开局先白降 2.4%**，且两处再各自改动会越漂越大。修：集中成 `MEDIA_KBPS_TO_BPS()` **单一事实来源**。★ 选 1024 而非 1000（后者才是 SI 严格值）的理由：编码器那处**已在用 1024** 且它在**非 WebRTC 路径（RTSP）**上同样生效 → 换 1000 会改变 RTSP 输出码率，属**与本次无关的行为变更**（污染回归对比）。**关键在「一致」而非绝对值**。验证：板子日志启动第一条就是 `[4194304:...]`，`grep -c 4096000` = **0**（修复前必然为 1） |
| 2026-09-20 | **关卡 9 修正观测口径②：页面码率读数抖动 8%（GOP 混叠）**。页面用"相邻两次采样之差"，窗口≈1s，而 **GOP = 30帧@30fps = 正好 1 秒** → 两者几乎同周期 → **混叠**，读数在"含 IDR 窗口"(偏高)与"不含 IDR 窗口"(偏低)间扫。实测 200ms 粒度：含 IDR **287304 B** vs 不含 **138305 B**，**差 2.08 倍**；推算 P 帧≈23KB、**IDR≈368KB（16 倍）**。页面 10 次采样极差 **0.63 Mbps（8.0%）**。修：改 **5 秒滑动窗口**（5 个 GOP，必然含整数个 IDR）。★ **残余误差物理公式**：`误差 = 一个 IDR 超额 / 窗口总比特`，一个 IDR 超额 = (368000−23000)×8 = **2.76 Mbit** → 3s:11.2% / **5s:6.7%(实测7% ✅)** / 10s:3.3%(实测3% ✅) / 20s:1.7%。⚠️ **"窗口越长越准"是物理必然（误差 ∝ 1/窗口），代价是响应变慢**。验证：改后稳定在 **8.08~8.14**，极差 **0.06（0.7%），改善约 11 倍** |
| 2026-09-20 | **关卡 9 ★★ 实现滑动窗口时踩的坑：基线点选错 → 页面永远"采样中…"**。我第一版写"找**第一个 ≥ cutoff** 的点当基线"→ 取到的是窗口**最新**的点 → ① 实际窗口 = `W − 一个采样周期`（4s 而非 5s）② ⚠️⚠️ 配 `if (span < W) return null` 判据时**永远返回 null**，页面卡在"采样中…"再也不出数。**正确做法：基线 = 最后一个 < cutoff 的点**（`firstIn - 1`）→ 实际窗口 = `W + 一个周期`，**必然 ≥ W**。★★ 教训：**"边界取最后一侧还是第一侧"，判据与取法必须自洽** —— 判据写"≥W"、取法却给出"<W"，就是**逻辑上不可能满足的条件** |
| 2026-09-20 | **关卡 9 ★★★ 发现并修复：RTP 初始序号是「假随机」（拿指针当地址当种子）**。`random_seed = (uint32_t)(uintptr_t)pst_packetizer ^ 0x5A5A5A5A` —— 而打包器**内嵌在 `calloc` 分配的会话里** → **每次启动堆地址完全相同** → 指针可预测 → **序号可预测**。**实测证明**：连续创建 3 次打包器，指针都是 `0x55d1535f62a0` → seq 都是 **14586**；板上跨重启 ssrc 变了而 **seq 恒为 20994**（★ ssrc 变了而 seq 没变，因为 ssrc 算式里混入了时间戳，而 seq 只取指针低位）。**两个危害**：① 违反 RFC 3550 §5.1（序号可预测 → 推断启动次数、更易构造 RTP 注入/重放）② **多会话拿到同一初值 → 序号空间重叠** → 旧客户端的残留在途 NACK 被新会话"当成自己的"去查刚 reset 的缓冲 → **必然全部 `miss_never`**（★ 这正好解释了第 10 节那个"未定论"现象）。修：`getrandom()` + 时钟/pid 兜底；`twcc_seq` 也从熵源取不同位。验证：开发机 6 次进程 → `32113 64794 18485 17625 40557 48112`；板上跨重启 → `20812 → 25896`（不再相同） |
| 2026-09-20 | **关卡 9 ★★★ 方法论：我第一版测试「放过了」上面那个 bug**。第一版写"创建 16 个、数互不相同的个数、门槛 ≥8" —— 而**旧实现能拿到 8/16 勉强通过**（我每轮都 `free`，`malloc` 地址会漂移一点，于是"指针当种子"也产生 8 个不同值、且都挤在 32826~35050 的窄区间）。★ 而**板上真实情形是会话槽位反复复用 → 指针完全相同 → seq 完全相同**。→ 改为**测机制**：直接断言"**同一地址两次初始化，seq 必须不同**"（确定性断言；旧实现必然失败、新实现必然通过）。**必要性证明**：临时退回旧实现跑测试 → `seq1=35050 seq2=35050`、**FAIL、退出码 1**（测试确实能抓到）。★★ **法则：能用确定性断言的地方，不要用统计性断言** —— 统计门槛定宽了放过 bug、定窄了偶发失败 |
| 2026-09-20 | **关卡 9 ★★ 确立「必要性证明」的做法并固化为纪律**。两处用到：① NACK 容量 256→2048：断言"**旧容量 256 对落后 591 的请求必须未命中**" ② RTP 序号随机化：临时**退回旧实现**跑测试，确认**失败（退出码 1）**，再恢复。★ 原因：`hit` 从 0 变成 78/78 只能证明"新配置能过"，**不能证明旧配置不行** —— 若旧的其实也够，那这次改动就是**无用的**（白多了 3MB/会话）。**必须做新旧对照实验** |
| 2026-09-20 | **关卡 9 NACK 统计的正确解读（★ 别被 `hit=0` 吓到）**。干净单会话下实测 `nack_requested=1572`、`hit=0`、`never=100%`，但 **`Δreq=0`（8 秒内完全不动）** 且 `framesDropped=0`、`gcc_bps=8Mbps` 画面健康。→ 这是**启动瞬态**（首帧 IDR 突发 + 请求落在缓冲登记之前的窗口），**不是持续故障**。★ 判据：**看 `Δreq` 是否为 0** —— 冻结=良性瞬态；持续增长+`hit=0` 才是真问题。⚠️ 同理第 10 节那批也是瞬态（会话切换窗口）。**测量 NACK 必须同时看 `created`/`expired`（是否换过序号空间）+ `Δreq`（是否还在增长）** |
| 2026-09-20 | **关卡 9 ★★★ 故障注入挖出真 bug：重传污染延迟梯度**。局域网 1080p@30 **零丢包**（`nack_requested = 0`）→ 重传链路**永远不会被执行** → **无法验证**。而 `tc`/`iptables`/netem 在板子和开发容器里**全部不可用** → 只能在应用层注入（`CAM_FAKE_LOSS_PCT`，默认关闭）。3% 注入下 NACK 修好后 `hit/requested = 78/78`、`miss = 0`、**但 `gcc_bps` 崩到 104kbps**（`estimate` 系统性 +1040µs、`thresh` 96424、`over` 持续涨）—— **重传完美而码率崩溃**，说明污染在别处。**根因**：重传用**原 twcc 序号**（改了对端 jitter buffer 就对不上），而 `send_history` 里该序号记的是**首次发出**的时刻；浏览器报的到达时刻是**重传**那次 → Δd = 巨大正值 → 假拥塞。⚠️ 它是**系统性偏置不是噪声**（Kalman 假设零均值，滤不掉）→ 形成「丢包→重传→假拥塞→降码率→排队更久→信号更大」的**恶性循环**，一路降到下限。**越是弱网越严重，且日志毫无异常**。修：重传前用**现在**覆盖该 seq 的出发时刻（libwebrtc 是分配新序号，改动面大，取舍已记注释）。修后 `estimate` **-3~+8**、`thresh` 6000、`over` 0、`bps` 8Mbps |
| 2026-09-20 | **关卡 9 ★★★ 方法论：监控指标必须覆盖「正常路径」**。我把 `nack_seq_gap_peak` 只写在**未命中**分支（"未命中才需要知道落后多少"）—— 一旦修复生效（全命中），该字段**再也不更新** → **恰恰在工作正常时失去预警能力**，等再 miss 时才知道，而那时已晚。→ 改为命中/未命中**都记录**。★ 同为"只在失败路径采集"病根的还有两个：「只在批次末尾喂 usage」「只在变化时置 dirty」。**规律：指标要在事件发生时无条件采集，不能附加"仅在异常时"的条件** |
| 2026-09-20 | **关卡 9 ★★ 「改完能跑通」≠「改动是必需的」**。扩容 256→2048 后 `hit` 变 78/78，看似修好 —— 但该轮 `nack_seq_gap_peak` **只有 73**（< 256），即**这一轮的成功完全无法证明扩容必要**。→ 必须做**新旧参数对照**：同一组数据同一请求，断言 256 槽下**必须未命中**。已加为第 ⑦ 条断言。**证明必要性必须做对照实验，不能只看"新配置能过"** |
| 2026-09-20 | **关卡 9 ★★ 诊断字段要能「分类」，只给总数无法指导修复**。"100% 未命中"这个数字本身没用 —— 容量太小 / 序号空间不对 / 请求的是没发过的包，**三种原因修法完全不同**。→ 拆成 `miss_never`（槽位空）/`miss_old`（太旧，★扩容量有效）/`miss_new`（比存过的还新，★扩容量**无用**）/`miss_len`（长度超缓冲），并记录"槽位里实际躺着的 seq"。★ 我一开始只看总数就断定容量不够，白改一轮+白上板一轮。**没有分类就只能靠猜** |
| 2026-09-20 | **关卡 9 ★★ 消除「手抄常量」：`NACK_BUFFER_MAX_PACKET` 曾是写死的 1556**（= 关卡 9 之前的 `RTP_MAX_PACKET_BYTES`），加 8 字节 twcc 扩展后真值变 **1564** → 这个副本**悄悄过期**。★ 本次没出事纯属**运气**：缓冲存的是**明文**（最大 1420），两种值都够大。⚠️ 但若明文真的超过 1556，就是 `nack_buffer_put()` **静默返回 -1**（调用方是 `(void)` 未检查）→ 包没进缓冲 → 事后所有 NACK 都未命中 → 症状是"重传坏了"，根因在一个过期常量上。→ 改为 `#define NACK_BUFFER_MAX_PACKET RTP_MAX_PACKET_BYTES` + include，**单一事实来源** |
| 2026-09-20 | **关卡 9 ★★ 补测试基础设施 `app/tools/run_unit_tests.sh`**（一条命令跑全 8 个套件）。此前每次靠"临时敲 gcc 命令"，导致两个问题：① **漏跑**（改了公共头文件后只跑"记得起来"的几个）② **命令不可复现**（路径/宏不一致 → "上次能过这次不过"的假象）。→ 建立过程中立刻暴露 3 个隐藏问题：`rtp_h264.c` 用 `rtp/rtp_h264.h` 而测试用 `rtp_h264.h`（**需要两个 include 根**）、Kalman/rate 用 `sqrt/pow/exp`（**漏 `-lm`**）、`rtp_h264.c` 依赖 `cam_log_write`（**要链 `core/cam_log.c`**）。★ 这些只在**真的用脚本统一编译**时才会暴露 |
| 2026-09-20 | **★★★ 修掉关卡 6 遗留的重大 bug：RTP 时间戳按【固定 fps】合成 → 帧率变化时时间轴脱节（累积且不可自愈）**。`advance_timestamp()` 是 `timestamp = frame_count * 90000 / fps`（fps 会话创建时设 30，此后永不更新）→ **时间戳推进速度与真实时间无关，只与"发了多少帧"有关**。摄像头降到 7.1fps（ISP 暗光自动延长曝光）时，真实过 141ms 而时间戳只走 33ms → **每秒落后 0.762 秒**，且 `fps` 上限就是 30 → **永远追不回来**。★ 症状极具误导性：**板子侧全绿**（30fps / 8Mbps / pacer零丢弃 / twcc零丢包 / NACK 0/s / 编码 10.17ms），而**浏览器侧丢 65.5%、平均缓冲 1247ms、解码器却空闲（totalDecodeTime 仅 5.87ms）**。★★ "不自愈但刷新就好"的机制：偏移固化在 `frame_count` 里，只有重建会话才能清零。★ **修法**：打包前用帧自带的真实采集 PTS（`set_timestamp(pst_frame->pts_us)`）—— 这个 API **早已实现且有单测**、`pts_us` **早已从 V4L2 驱动拿到真实采集时刻**，只是**生产代码从未调用**（WebRTC/RTSP 两条路径都在用合成时间戳）。并给 `set_timestamp` 加**单调性保护**（PTS 倒退时保持原值，避免时间轴回退） |
| 2026-09-20 | **★★★ 本次排障的方法论教训（比 bug 本身更值钱）**。① **我连续提了 5 个错误理论**（多会话冲突 / IDR 截断 / 时间戳漂移 / pacer 截断 / 帧间隔失配），全被数据或用户否掉 —— **共同病根：一直用"间接派生量"推断，而没找"直接观测量"**；② **用会重置状态的操作验证"状态累积型"修复 = 无效验证** —— 我改完代码+重启固件看"好了"，用户一句"改完重启固件问题肯定恢复"点破：**重启本身就清零偏移** → 正确做法是**保持状态不变、只改触发条件**（只开关灯不重启）；③ **测量工具的判据要避免循环依赖** —— 我的探针用 `mediaTime推进/真实时间推进` 算比值，而 `mediaTime` **本身就是按 RTP 时间戳算的** → 时间戳错了它也错，比值恒 1.000 → **测不出问题**；④ **帧率变化是最易忽略的触发条件** —— 所有测试都在稳定 30fps 下做，而 ISP 自动曝光会**随时改变帧率** → 测试矩阵必须含"帧率变化"这一维 |
| 2026-09-20 | **关卡 9 新增两个观测工具**（都是本次排障逼出来的）。① **`app/tools/net/webrtc/bwe/watch_stats.sh`** —— 板子上的常驻记录器，每 2 秒把 23 个字段写 CSV，**并自动标记 6 类异常**（发送停滞/队列堆积/浏览器丢帧/网络丢包/发送突发/pacer溢出）。★ 设计要点：**只用 sh+awk**（板子无 python）、20 个字段的解析不准用 jq（用 `index()` 精确匹配 `"key":` 形式，**避免 `gcc_bps` 误匹配 `gcc_bps_changes` 的前缀陷阱**）、**计数器归零时必须重置基线**（否则会话切换会刷出 `pps=-186570` 这类荒谬告警，把真问题淹没）。② **页面帧级探针**（`requestVideoFrameCallback`）—— 记录每帧 `mediaTime` 与到达时刻，新增三个页面字段：`★到达帧率`（`framesDecoded+framesDropped` 的增速，**不能只看 framesDecoded** —— 故障时它只统计成功的，会把"帧都到了"误判成"帧没到"）、`★时间戳/真实`、`★帧间隔中位/极差` |

---

## 七、参考实现索引（本机现成，按关卡）

| 关卡 | 参考路径 | 看什么 |
|---|---|---|
| 1 SRTP | ⭐ **`sources/libsrtp/`**（已引入项目）| `crypto/replay/rdbx.c`（ROC）、`crypto/cipher/aes_icm_ossl.c`（IV+加密）、`test/roc_driver.c`（官方测试）|
| 1 SRTP | `~/go/pkg/mod/github.com/pion/srtp/v2@v2.0.18/` | `key_derivation.go`、`keying.go`、`*_cipher_*.go` |
| 2 STUN/ICE | ⭐ **`app/lib/net/webrtc/stun/`**（已实现）| `stun_message.c`（SHA1/HMAC/CRC32）、`stun_server.c`（UDP+分流）|
| 2 STUN/ICE | `.../pion/stun@v0.6.1/`、`.../pion/ice/` | ⭐ `rfc5769_test.go`（官方向量）、`integrity.go`、`fingerprint.go`、`xoraddr.go` |
| 3 DTLS | `.../pion/dtls/v2@v2.2.7/` | ⭐ `flight0handler.go`~`flight6handler.go`、`session.go`、`srtp_protection_profile.go` |
| 5 SDP | ⭐ **`app/lib/net/webrtc/sdp/`**（已实现）| `sdp_builder.c`（解析+生成+候选过滤）、`sdp_probe.c`（演练）|
| 5 SDP | `~/go/pkg/mod/github.com/pion/sdp/v3@v3.0.9/` | `unmarshal.go`、`marshal.go`、`media_description.go` |
| 7 RTCP | `.../pion/interceptor@v0.1.28/pkg/` | ⭐ `nack/send_buffer.go`、`nack/responder_interceptor.go`、`intervalpli/`、`report/` |
| 8 GCC | 同上 `pkg/gcc/` | ⭐ `adaptive_threshold.go`、`kalman.go`、`overuse_detector.go`、`delay_based_bwe.go`、`leaky_bucket_pacer.go` |
| 全貌 | `.../pion/webrtc/` | 最终形态长什么样 |

> **为什么用 pion 而不是 libwebrtc**：libwebrtc 的 GCC/NACK 埋在 `modules/` 下十几层
> 模板和 `rtc::` 抽象里；pion 是 Go 写的，**一个文件讲清一个概念**
> （`overuse_detector.go` 两百行读完）。对嵌入式 C 开发者，翻译 Go 到 C 是几天的事，
> 读 libwebrtc 是几周的事。
