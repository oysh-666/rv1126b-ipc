# 手写 WebRTC 自研协议栈（归档）

- **归档日期**：2026-10-09
- **归档时状态**：✅ 关卡 1~10 全部完成，19 个单元测试套件通过
- **归档原因**：改用 GStreamer webrtcbin 实现 WebRTC 模块（见文末「为什么改路线」）

---

## 这是什么

一套**从零手写**的 WebRTC 协议栈（C 语言，无第三方 WebRTC 库依赖），
2026-08 至 2026-10 逐步实现，用于 RV1126B 摄像头把 H.264/Opus
直接推给浏览器（不经 MediaMTX / GStreamer）。

### 内容清单

```
lib/net/webrtc/            自研协议栈（37 文件，约 22500 行含注释）
├── stun/        STUN 消息编解码 + server（ICE 连通性检查）
├── dtls/        DTLS 1.2 握手（基于 OpenSSL）
├── dtls_srtp/   DTLS → SRTP 密钥导出（RFC 5764）
├── sdp/         SDP offer/answer 生成与解析
├── rtcp/        RTCP 包（NACK / PLI / RR）+ NACK 重传缓冲
├── bwe/         GCC 拥塞控制
│   ├── twcc_feedback.c   TWCC 反馈解析
│   ├── gcc_delay.c       延迟梯度（分组→Kalman→过载检测→AIMD）
│   ├── gcc_send_history.c 发送记录表（环形，2048 槽）
│   ├── gcc_rate.c        码率控制（AIMD 状态机）
│   └── gcc_pacer.c       令牌桶 pacing
├── session/     webrtc_session.c（核心状态机，5400 行）
├── http/        HTTP 信令 + /api/webrtc/status 状态接口
└── server/      多会话管理（最多 8 个客户端）

lib/net/srtp/              SRTP 封装（薄封装，底层用 libsrtp2）

tools/net/webrtc/          开发期验证工具（各类 e2e / 单测 / 探针）
tools/net/srtp/            SRTP 单测
    session/static/        ★ 浏览器测试页面 index.html（含详细统计探针）
    dtls/certs/            DTLS 自签证书（本地测试用）
```

### ⚠️ 归档后发生的路径变更（读这份代码时会遇到）

本目录**不参与构建**（Makefile 里没有任何 `archive/` 路径），
所以下面的变更**不影响编译**，但会让这里的 `#include` 看起来指向不存在的文件：

| 归档里的写法 | 现在的实际位置 |
|---|---|
| `#include "audio_capture.h"` | `lib/media/audio/capture.h` |
| `#include "audio_ring.h"`    | `lib/media/audio/ring.h`    |
| `#include "audio_ns.h"`      | `lib/media/audio/ns.h`      |
| `#include "audio_aec.h"`     | `lib/media/audio/aec.h`     |
| `#include "audio_playback.h"`| `lib/media/audio/speaker.h` |

★ 变更时间：2026-10-09（把平铺在 `lib/media/` 的 `audio_*` 收进 `lib/media/audio/`，
  与既有的 `recorder/`、`playback/` 子目录保持一致）。

★ **这份归档代码本身**保持归档时的原样，不做同步修改 ——
  否则就与"归档时已验证通过的那一版"不一致了，失去参考价值。
  需要跑它时，按上表改 include 或临时加 `-Ilib/media/audio`。

### 已完成的能力

| 关卡 | 内容 | 状态 |
|---|---|---|
| 1 | SRTP 加解密 | ✅ |
| 2 | STUN 连通性检查 | ✅ |
| 3 | DTLS 1.2 握手 | ✅ |
| 4 | DTLS↔SRTP 密钥导出 | ✅ |
| 5 | ICE（简化，无 TURN） | ✅ |
| 6 | 自研协议栈出画面 | ✅ |
| 7 | RTCP（NACK/PLI）+ 重传 | ✅ |
| 8 | SDP 协商（含 H.264 参数集） | ✅ |
| 9 | GCC 拥塞控制（TWCC→Kalman→AIMD→pacer） | ⚠️ 见下 |
| 10 | 双向音频（设备→浏览器）| ✅ |
| — | 音频降噪（SpeexDSP，-40dB）| ✅ |
| — | 音量校准（PGA=10）| ✅ |

### ⚠️ 已知未解决问题

**弱网（400 kB/s 限速）下「每秒卡一次」** —— 长时间优化未解决，
详见 `docs/问题排查记录.md` **问题 #23**（含被证伪的假设、实测数据）。

回退时带回了两个**已知与 libwebrtc 不一致**的取值，如将来重启优化
**从这里开始**（不要再在 BWE 算法上使劲）：

| 常量 | 当前位置 | 归档时值 | libwebrtc |
|---|---|---|---|
| `GCC_PACER_RATE_MULT` | `bwe/gcc_pacer.h` | **1.5** | `1.1` |
| `SRTP_REPLAY_WINDOW` | `srtp/srtp_session.h` | **128** | `1024` |

外部证据（libwebrtc 源码）：
- `modules/pacing/pacing_controller.cc` → `kDefaultPaceMultiplierWithSendSideBwe = 1.1`
- `pc/srtp_session.cc` → `policy.window_size = 1024`

---

## 为什么改路线

归档时**没有**发现自研栈本身有严重缺陷（关卡 1~10 都通了），
改走 GStreamer 的原因是**投入产出比**：

1. **弱网优化长期无正反馈** —— 在 BWE 算法上打了 8 个补丁，
   而真正的两处修复（pacer 系数、SRTP replay window）都是配置级问题。
   继续投入属于沉没成本陷阱。
2. **GStreamer webrtcbin 已预装在板子上** ——
   出厂 rootfs 带 `libgstwebrtc/libgstnice/libgstsrtp/libgstsctp/libgstdtls`
   + `libnice/libsrtp2/libopus`，**零编译、零依赖获取**，成熟稳定。
3. **libwebrtc 源码路线被网络阻断** —— 见下。

### libwebrtc 为何不可行（2026-10-09 实测）

| 途径 | 结果 |
|---|---|
| `webrtc-sdk/webrtc` 预编译包 | ❌ 无 release |
| `shiguredo/webrtc-build` | ❌ 无 release |
| `aisouard/libwebrtc` | ⚠️ 2017 年，仅 x64，无 aarch64 |
| `DEPS` 依赖（47 个）| ❌ 全在 `chromium.googlesource.com`，**实测不可达** |
| gitee 镜像 | ⚠️ 缺 `libyuv`（视频必备）、`libvpx`、`depot_tools` |
| 构建工具 | ❌ 本机无 `gn` / `gclient` / `autoninja` |

⇒ **不是"难"，是物理上拿不到代码。**

---

## 如何取回使用

### 方式一：从本目录直接拷回（若 GStreamer 路线也不满意）

```bash
cd /home/oysh/rv1126b-ipc/app
mkdir -p lib/net tools/net
cp -a archive/handwritten-webrtc/lib/net/webrtc   lib/net/
cp -a archive/handwritten-webrtc/lib/net/srtp     lib/net/
cp -a archive/handwritten-webrtc/tools/net/webrtc tools/net/
cp -a archive/handwritten-webrtc/tools/net/srtp   tools/net/
```

然后需要恢复：
1. `Makefile` 的 include 路径与源文件列表（见 git 历史中的基线提交）
2. `src/media_pipeline_internal.h` 的 webrtc 头文件与结构体成员
3. `src/media_pipeline.c` / `media_pipeline_setup.c` 的接线
4. `src/media_config.{h,c}` 的配置项与 CLI 参数
5. `tools/run_unit_tests.sh` 的测试套件
6. `tools/deploy_board.sh` 的启动参数

### 方式二：git 历史

```bash
# 归档前的完整状态（基线提交）
git show 5da82d8 --stat          # 看都包含什么
git checkout 5da82d8 -- lib/net/webrtc lib/net/srtp
```

⚠️ **注意**：归档前的代码**没有**修好「每秒卡顿」问题，
是"关卡全通但弱网不佳"的状态。

---

## 经验教训（值得保留）

这些是自研过程中真正踩出来、且**换实现方案也依然有效**的认知：

1. **DTLS 三条铁律**（详见 `docs/WebRTC自研进度.md`）
   - `BIO_CTRL_DGRAM_SET_CONNECTED` 不替你 `connect()` socket
   - `X509_sign()` 成功返回**签名字节数**，不是 1
   - socket 层超时不能换成 BIO 层超时（会退化成 EOF）

2. **SRTP 发送侧也维护 replay window** ——
   重传复用原序号，窗口太小会被静默丢弃（无报错）。
   libwebrtc 用 1024。

3. **pacer 倍率必须接近 1** ——
   1.5 倍意味"队列永远排空 ⇒ 永远全速发" ⇒ 持续超发死循环。

4. **优化器不能逐块打补丁** ——
   libwebrtc 的丢包路是整体优化器，单调增量与长窗口平均混用会
   导致"降下去涨不回来"。

5. **"当前时刻"不能当"事件时刻"用** ——
   一次 TWCC 反馈里几百个包共用同一个 `now` ⇒ 时间跨度恒为 0
   ⇒ 依赖"窗口时长"的机制静默失效。

6. **验证盲区**：「只在上限运行」的限流器、「只在畅通网络测」的重传 ——
   判断机制是否被验证，要问"**它的反面场景触发过吗**"。

---

## 相关文档

| 文档 | 内容 |
|---|---|
| `docs/WebRTC自研进度.md` | 关卡 1~10 全过程（217KB，最详细） |
| `docs/问题排查记录.md` 问题 #23 | 弱网卡顿的完整复盘（含被证伪假设） |
| `docs/问题排查记录.md` 问题 #14/#15 | 音频 TWCC 污染、POST 大 offer |
| `docs/公网可达性与双向音频-设计方案.md` | 双向音频设计 |
