# RV1126B IPC

**基于瑞芯微 RV1126B 的智能摄像头（IPC）设备端固件：V4L2 采集 → MPP 硬编码 → RTSP / WebRTC → 录像回放 → 双向音频 → A/B 差分 OTA。**

<!-- TODO: 放一张 WebRTC 页面截图或板子实拍 + 一段 10~20 秒的演示 GIF，效果最好 -->

## 项目简介

`rv1126b-ipc` 是一套运行在 RV1126B 开发板上的 IPC 设备端应用与固件集成工程。
它把摄像头从“采集到出图”的完整链路做了一遍，包括实时推流、录像回放、双向对讲、
移动/目标检测、进程看护和固件升级。

适用人群：对**嵌入式 Linux、音视频链路、IoT 设备端开发**感兴趣的开发者。

| 项目 | 说明 |
|---|---|
| 目标平台 | ALIENTEK RV1126B 开发板 |
| 代码语言 | C / C++（少量 Python 测试与打包脚本） |
| 构建方式 | Makefile 交叉编译 + Yocto（`meta-cam` 层） |
| 项目状态 | 个人技术项目 / 开发中（**非生产级**） |
| 主要组成 | `media_main`、`cam_mgr`、`ota_main` 三个设备端进程 |

> **定位说明**：这是一个技术学习 / 作品展示型项目，不是可直接量产的商业 IPC 产品。
> 它依赖外部 ALIENTEK RV1126B SDK 提供的交叉工具链，以及 Yocto 构建环境；
> 第三方运行库已 vendored 到 `app/third_party/`（部分厂商组件的许可证需自行确认）。
> 目前只在 ALIENTEK RV1126B 开发板上验证过。

## 核心特性

| 模块 | 能力 |
|---|---|
| **视频链路** | V4L2 采集、RKAIQ ISP、MPP 硬件编码（H.264 / H.265），主/子码流 |
| **RTSP** | 自研 RTSP 服务端：单线程 epoll、TCP 交织、IDR 对齐；支持实时预览与按时间轴回放 |
| **录像/回放** | 24/7 连续录像 + 移动事件录像；fMP4 分段、预录（pre-roll）、空间配额回收 |
| **WebRTC** | 基于 GStreamer `webrtcbin` 的视频预览与双向音频；支持 STUN/TURN、反向 WebSocket 信令 |
| **音频** | ALSA 采集/播放、Opus 编码、SpeexDSP AEC + 降噪（NS）；全双工通话链路 |
| **智能分析** | Rockchip `libmd_share.so` 移动侦测；RKNN 双输出 YOLOv8 目标检测（模型需自行提供） |
| **OTA** | A/B 双槽、AES-256-GCM 固件包加密、RSA-2048 验签、MD5 校验、断点续传、bsdiff 差分、状态持久化、启动确认与自动回滚 |
| **可靠性** | `cam_mgr` 进程看护；Unix socket 心跳；媒体/升级进程隔离 |
| **固件集成** | Yocto `meta-cam` 层、init 启动脚本、A/B 分区与 `update.img` 打包 |

> WebRTC 是当前的接入路线，接口和行为仍在持续联调中。
> 早期从零手写的 WebRTC 协议栈（约 2.2 万行）已归档在 [`app/archive/handwritten-webrtc/`](app/archive/handwritten-webrtc/)，保留作参考。

## 架构

```mermaid
flowchart TB
    subgraph proc [进程模型]
        mgr["cam_mgr - 看护 / 心跳 / 启动确认"]
        media["media_main - 采集 / 编码 / RTSP / 录像 / WebRTC / 音频"]
        ota["ota_main - A/B OTA"]
        slots["A/B 分区"]
        mgr -->|fork/exec + 心跳| media
        mgr -->|fork/exec + 心跳| ota
        ota -->|写备槽 / 切槽| slots
    end

    subgraph flow [媒体数据流]
        cam["摄像头"] --> v4l2["V4L2 采集"] --> isp["RKAIQ ISP"] --> enc["MPP 硬编码 H.264 / H.265"] --> fan["帧分发"]
        fan --> rtsp["RTSP (实时 / 回放)"]
        fan --> rec["录像 fMP4"]
        fan --> wrtc["GStreamer webrtcbin"]
        mic["麦克风"] --> dsp["AEC -> NS"] --> opus["Opus"] --> wrtc
        wrtc --> speaker["扬声器"]
    end

    browser["浏览器 / RTSP 播放器"] <-->|RTSP / WebRTC| rtsp
    browser <-->|WebRTC| wrtc
```

三个进程的职责边界：

- **`media_main`**：采集、编码、推流、录像回放、WebRTC、音频、移动/目标检测。
- **`cam_mgr`**：唯一常驻的管理进程；拉起并看护另外两个进程，通过本地心跳判断“活着还是卡死”，
  新固件启动后负责 `ota_main confirm`。
- **`ota_main`**：常驻升级进程；按配置轮询版本、下载、验签、写备槽、切槽。

`cam_mgr` 只链接最少的库（不碰媒体/网络栈），`ota_main` 也不链接媒体依赖，避免“升级进程被媒体问题拖死”。

## 工程看点

- **自研 RTSP 服务端**：单线程 epoll + TCP 交织 + IDR 对齐；录像回放把多段 fMP4 还原成连续时间轴。
- **A/B OTA 的安全设计**：只写备槽、切槽是最后一步；先验签再解密；验签覆盖包头、加密扩展与密文；断电续升；差分失败自动回落全量；连续启动失败由 SPL 回滚。
- **进程治理**：`cam_mgr` 用抽象命名空间 Unix socket + `SCM_CREDENTIALS` 做心跳，身份来自内核，不可伪造。
- **可解释的文档**：仓库里保留了从零讲起的设计文档和排障复盘，包括**被证伪的假设**，比只写“最终答案”更有参考价值。

## 仓库结构

```text
.
├── app/                    # 设备端 C/C++ 应用
│   ├── src/                # 进程入口：media / mgr / ota
│   ├── lib/                # hal / codec / media / net / ota / vision / ipc / log / proc
│   ├── tools/              # 宿主机测试、板端调试工具、打包与部署脚本
│   ├── tests/unit/         # 宿主机单元测试
│   ├── third_party/        # vendored 第三方库（GStreamer、MPP、RKAIQ、FFmpeg 等）
│   ├── models/             # RKNN 模型（不随仓库分发；见 app/models/README.md）
│   └── archive/            # 归档代码（手写 WebRTC 栈等），不参与构建
├── layers/meta-cam/        # Yocto layer：应用安装、init 脚本、内核/U-Boot/驱动配置
├── docs/                   # 设计文档、源码导读、验证记录与排障复盘
├── patches-local/          # U-Boot / 内核 / DTS 补丁
├── scripts/                # update.img 打包脚本
└── tools/                  # 打包工具与辅助脚本
```

## 构建与运行

> ⚠️ 当前仓库是**开发快照**：应用构建仍需要外部 ALIENTEK RV1126B SDK 提供交叉工具链，
> 完整固件构建还需要 Yocto 环境；`sources/`、`build/` 等源码/构建树不随仓库分发。
> 第三方库已 vendored 到 `app/third_party/`，构建不再从外部 SDK 取库。
> 工具链路径可用 `ALIENTEK_SDK` 覆盖，完整环境搭建见 [`docs/Yocto重构计划.md`](docs/Yocto重构计划.md) 和
> [`docs/外部依赖.md`](docs/外部依赖.md)。

### 前置条件

- 硬件：ALIENTEK RV1126B 开发板
- SDK：ALIENTEK RV1126B Linux 6.1 SDK（提供交叉工具链；内核/U-Boot 等源码按 Yocto 构建文档准备）
- 构建环境：Ubuntu x86_64 + Yocto（Poky）+ `adb`

### 编译应用

```sh
# 工具链保持外部引用；默认取与项目同级的 ALIENTEK SDK，也可显式指定：
make -C app ALIENTEK_SDK=/path/to/atk_dlrv1126b_linux6.1_sdk

# 产物：app/build/media_main、app/build/cam_mgr、app/build/ota_main
```

### 宿主机单元测试

```sh
sh app/tools/run_unit_tests.sh
```

### 固件与板端部署

- **目标检测模型不随仓库分发**；完整固件构建前请按 [`app/models/README.md`](app/models/README.md) 生成并放到 `app/models/best.rknn`。
- 板端部署/调试：`app/tools/deploy_board.sh`
- 固件包生成：`scripts/build-update-img.sh`
- Yocto 镜像集成：`layers/meta-cam/`

## 文档索引

这个项目的文档和代码同等重要，很多协议/调优细节在文档里讲得更清楚。

| 想了解 | 从这里开始 |
|---|---|
| RTSP 协议与实现 | [`docs/RTSP模块介绍.md`](docs/RTSP模块介绍.md) |
| 录像与回放 | [`docs/录像回放模块介绍.md`](docs/录像回放模块介绍.md) |
| 音频子系统（AEC / NS / 全双工） | [`docs/音频子系统-设计与复盘.md`](docs/音频子系统-设计与复盘.md) |
| WebRTC 接入设计 | [`docs/GStreamer-WebRTC接入设计.md`](docs/GStreamer-WebRTC接入设计.md)、[`docs/GStreamer-WebRTC-源码导读.md`](docs/GStreamer-WebRTC-源码导读.md) |
| 公网信令与 TURN | [`docs/公网信令-WebSocket协议.md`](docs/公网信令-WebSocket协议.md)、[`docs/公网访问-coturn部署与验证.md`](docs/公网访问-coturn部署与验证.md) |
| OTA 设计 | [`app/lib/ota/README.md`](app/lib/ota/README.md) |
| 进程管理 | [`app/src/mgr/README.md`](app/src/mgr/README.md) |
| Yocto 构建 | [`docs/Yocto重构计划.md`](docs/Yocto重构计划.md) |
| 外部依赖与工具链 | [`docs/外部依赖.md`](docs/外部依赖.md) |
| 调试记录 | [`docs/问题排查记录.md`](docs/问题排查记录.md) |
| 学习路线 | [`docs/音视频学习路线.md`](docs/音视频学习路线.md)、[`docs/摄像头驱动学习路线.md`](docs/摄像头驱动学习路线.md) |

## 已知限制

- 仅在 **ALIENTEK RV1126B** 开发板 + 当前 Yocto 配置上验证过，未适配其他板卡。
- 交叉工具链仍是外部依赖（可通过 `ALIENTEK_SDK` 指定）；完整固件构建还需要 Yocto 与 `sources/` 源码树。
- 第三方库已 vendored 到 `app/third_party/`；Rockchip RKNN Runtime 的 LICENSE 是厂商 Copyright Statement，分发前请确认。
- RKNN 模型不随仓库分发（YOLOv8 派生模型需要自行确认许可证）；启用 NPU 检测前请自行生成并放到 `app/models/best.rknn`，见 `app/models/README.md`。
- WebRTC（GStreamer webrtcbin 路线）仍在持续联调，行为和接口可能变化。
- 未做完整的安全性、长期稳定性和合规审计，**不适合直接用于生产环境**。
- 不包含完整的云端/手机端业务；仓库里的信令服务器与网页主要用于调试演示。

## 第三方组件与许可

- 第三方库的来源、版本和许可证逐项列在 [`app/third_party/README.md`](app/third_party/README.md)；
  主要包括 GStreamer 1.24.13、Rockchip MPP / RKAIQ / RGA、FFmpeg 6.1.3、curl 8.7.1、
  bzip2、Opus、ALSA、OpenSSL 3.2.1、SpeexDSP 1.2.1、cJSON、bsdiff 和 Rockchip 移动侦测库。
- **Rockchip RKNN Runtime** 的 LICENSE 是厂商的 Copyright Statement，不是标准开源许可；分发前请确认。
- YOLOv8 派生的 RKNN 模型**不随仓库分发**；若自行启用 NPU 检测，请确认 Ultralytics 等许可证要求。

> OTA 签名私钥和设备解密私钥**都不应**进入仓库。分别运行 `app/tools/gen_ota_keys.sh`（发布签名）与 `app/tools/gen_ota_dev_key.sh`（设备加密），并按 `app/lib/ota/README.md` 部署设备私钥。
> 文档中的示例 IP、证书、token 仅用于本地调试，不要用于生产。

## 许可证

本项目自写的代码采用 MIT 许可证，见 [LICENSE](LICENSE)。
第三方库与厂商组件分别适用各自的许可证，清单见
[`app/third_party/README.md`](app/third_party/README.md) 和
[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)。

## English overview

RV1126B IPC is an end-to-end device-side firmware for a Rockchip RV1126B smart camera.
It covers V4L2 capture, RKAIQ ISP, MPP hardware H.264/H.265 encoding, a self-written RTSP server
with timeline playback, GStreamer `webrtcbin` video + two-way audio, segmented fMP4 recording
with pre-roll, motion/NPU object detection, process supervision, and A/B OTA with signature
verification, resumable downloads and diff updates.

It is a learning/reference project, not a production-ready product. It requires the ALIENTEK
RV1126B SDK for its cross toolchain and a Yocto build environment for firmware sources;
third-party runtime libraries are vendored under `app/third_party/` (some vendor components
need their own license confirmation; see `app/third_party/README.md`).
The YOLOv8-derived RKNN model is intentionally not distributed because of its license;
see `app/models/README.md`. Third-party license notices are in `THIRD_PARTY_NOTICES.md`.
