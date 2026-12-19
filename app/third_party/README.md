# `app/third_party` —— vendored 第三方依赖

本项目在开发时有一条纪律：**构建不能依赖项目外的 SDK / Yocto 构建目录**。
构建需要的第三方头文件和库都拷贝到本目录下，再由 `app/Makefile` 引用。

> 这些库是**预编译产物**。升级时请保证「这里编译用的头/库」与「固件
> rootfs 中的运行库」版本一致，否则会出现“能链接、运行崩”的问题。

## 目录一览

| 目录 | 内容 | 来源 | 许可证 |
|---|---|---|---|
| `gst-sysroot/` | GStreamer / GLib 编译期头文件与链接库 | ALIENTEK SDK sysroot（`sync_gst_sysroot.sh` 同步） | LGPL-2.1+（GStreamer/GLib；插件需逐项确认） |
| `gst-runtime/` | GStreamer 运行期库与插件（webrtcbin/nice/opus 等） | ALIENTEK 出厂 rootfs（`sync_gst_runtime.sh` 同步） | 同上 |
| `rockchip_mpp/` | Rockchip MPP 头文件与 `librockchip_mpp.so*` | 项目 Yocto 构建产物（`sources/mpp`） | Apache-2.0 / MIT（见源码 `LICENSES/`） |
| `rockchip_rkaiq/` | RKAIQ ISP 头文件与运行库 | 项目 Yocto 构建产物（`sources/camera_engine_rkaiq`） | Apache-2.0（源码文件头声明） |
| `rockchip_rga/` | RGA 头文件与 `librga.so*` | 项目 Yocto 构建产物（`sources/linux-rga`） | Apache-2.0（见 `COPYING`） |
| `ffmpeg/` | FFmpeg 6.1.3 的 MP4 所需头文件与库 | 项目 Yocto 构建产物 | LGPL-2.1-or-later（GPL 组件已关闭） |
| `curl/` | libcurl 8.7.1 头文件与库（aarch64，目标构建用） | 项目 Yocto 构建产物 | curl 许可证（MIT 风格） |
| `curl-host/` | libcurl 8.7.1 头文件（x86_64，宿主机单元测试用） | 项目 Yocto curl-native sysroot | curl 许可证（MIT 风格） |
| `bzip2/` | `bzlib.h` 与 `libbz2.so*` | 项目 Yocto 构建产物 | BSD 风格 |
| `opus/` | Opus 头文件与 `libopus.so*` | 项目 Yocto 构建产物（`sources/opus`） | BSD（见 `COPYING`） |
| `alsa/` | ALSA 头文件与运行库 | 项目 Yocto 构建产物（`sources/alsa-lib`） | LGPL-2.1+ |
| `openssl/` | OpenSSL 3.2.1 头文件与 `libssl`/`libcrypto` | 交叉工具链 sysroot | Apache-2.0 |
| `speexdsp/` | SpeexDSP 1.2.1 **源码** | 上游源码（`build_speexdsp.sh` 编译） | BSD-3-Clause |
| `cjson/` | cJSON **源码** | 上游源码 | MIT |
| `bsdiff/` | bsdiff/bspatch **源码** | 上游源码 | BSD-2-Clause |
| `rockchip_md/` | 移动侦测 SDK 头文件与库（随仓库分发） | Rockchip / 开发板 SDK | BSD-3-Clause（见 `LICENSE`） |
| `rockchip_rknn/` | RKNN 运行时与头文件（随仓库分发） | Rockchip SDK | Rockchip Copyright Statement（非标准开源许可；公开分发前请确认） |

## 未 vendored 的内容

- **交叉工具链本身**（gcc/binutils 及其 sysroot 中的 glibc、libm、libgcc、
  内核 UAPI 头等）仍来自 SDK。它们是工具链基线，不是项目第三方库。
- `sources/`、`build/`、`device/`、`layers/meta-rockchip/` 是 Yocto / 固件
  构建输入，体积很大，按 `.gitignore` 不进入本仓库。
- `app/models/best.rknn` 是 YOLOv8 工作流产出的 RKNN 模型，**不随公开仓库分发**；
  启用 NPU 检测前请按 `app/models/README.md` 自行生成并放入 `app/models/`。

## 维护注意

- 新增/升级 vendored 库后，更新 `app/Makefile` 中对应的 `*_DIR` 变量，并执行
  `make -C app` 验证；宿主机单测用 `app/tools/run_unit_tests.sh`，它从
  `curl-host/` 取 curl 头文件、加载宿主机的 `libcurl.so.4`。
- `.gitignore` 对 `app/third_party/*/lib/*.so*` 有显式例外，否则 `*.so` 规则
  会把这些库忽略掉。
