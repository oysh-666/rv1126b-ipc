# Yocto 重构计划（RV1126B IPC 固件）

> 目的：把现有 buildroot + fs-overlay 手工拼装的固件，用 Yocto 从 0 重建一套**可维护、可复现、可版本化**的 BSP + 应用。
>
> 本文档 = **操作手册**，不是思路文档。每步都给命令、判断依据、验收标准。
>
> 创建：2026-09-11
> 前提调研：见本文档第 2 节（已实测，非猜测）

---

## 0. TL;DR（先看这里）

**最大的认知纠偏：你不是从零开始。**

SDK 里已经带了一套完整 Yocto 树：

```
/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/yocto/
├── poky/                  ← 5.0.14 scarthgap
├── bitbake/
├── meta-openembedded/     ← meta-oe / meta-python / meta-networking / meta-multimedia
├── meta-rockchip/         ← Rockchip BSP（含 mpp/rga/rkaiq/alsa-config/rkwifibt recipe）
├── meta-clang/ meta-browser/ meta-lts-mixins/
├── oe-init-build-env
└── build/conf/            ← 只有 bblayers.conf，**无 local.conf，从未构建过**
```

**但 meta-rockchip 完全没有 RV1126B 支持**（全树 grep `rv1126` = 空）。

所以第一阶段的工作量在 **「新建 BSP machine 定义」**，不在「移植库」。库 90% 现成。

```mermaid
graph LR
    A[阶段0<br/>环境+骨架] --> B[阶段1<br/>minimal 启动]
    B --> C[阶段2<br/>内核/uboot 本地化<br/>+A/B 分区]
    C --> D[阶段3<br/>Rockchip 私有库]
    D --> E[阶段4<br/>通用依赖库]
    E --> F[阶段5<br/>cam_app recipe 化]
    F --> G[阶段6<br/>OTA 集成]
    G --> H[阶段7<br/>服务化+看门狗]
    H --> I[阶段8<br/>打包烧写验收]
```

**关键纪律：阶段 1 跑通之前，不要碰任何多媒体库。** 骨架不对，上层全是浪费。

---

## 1. 目标产物

| 项 | 现状（buildroot） | 目标（Yocto） |
|---|---|---|
| BSP 管理 | SDK 的 `device/rockchip/` + `build.sh` 大杂烩 | `meta-rockchip` + 自建 `meta-cam` layer |
| 应用集成 | 手工把 `cam_app` 拷进 `fs-overlay/usr/bin/` | `recipes-apps/cam-app/cam-app.bb` |
| 依赖来源 | buildroot defconfig（Kconfig 会被重置，踩过坑） | recipe `DEPENDS`/`RDEPENDS` 声明式 |
| 版本追溯 | 无 | Yocto `SRCREV` + `buildhistory` |
| 可复现性 | 依赖 output/ 缓存，脏了就编不出 | 干净环境 `bitbake` 可复现 |
| rootfs 裁剪 | 靠 `post-build.sh` 手删文件（**踩过大坑**） | `IMAGE_INSTALL` 白名单，不加就不进 |
| 内核/uboot 改动 | 直接改 SDK 源码树（易丢） | `.patch` 文件，进 layer |

**核心收益**：`post-build.sh` 那种「删库导致音频坏掉」的事故，在 Yocto 里结构上不会发生 —— 你只声明要装什么，没声明的根本不会出现。

---

## 2. 现状盘点（实测数据）

### 2.1 cam_app 运行库依赖

实测方式（可复现）：

```bash
cd /home/oysh/smart-camera-platform/backend
CROSS=/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/buildroot/output/alientek_rv1126b/host/bin/aarch64-buildroot-linux-gnu-readelf
$CROSS -d build/cam_app | grep NEEDED
ls -lh build/cam_app    # 6.4M
```

实测输出：

```
libboost_system.so.1.83.0    ← api/ (Boost.Beast)
libboost_json.so.1.83.0      ← api/ (JSON)
libbz2.so.1.0                ← ota/bsdiff (bspatch)
libcurl.so.4                 ← ota_download.c
libcrypto.so.3               ← ota_verify.c (OpenSSL)
libresolv.so.2               ← onvif/ (gSOAP stdsoap2)
librga.so.2                  ← cam_stream (旋转 2D)
librockchip_mpp.so.1         ← cam_encoder / cam_audio
libasound.so.2               ← cam_audio (ALSA)
libavformat.so.58            ← cam_recorder / cam_playback (FFmpeg)
libavcodec.so.58
libavutil.so.56
libstdc++ / libm / libc / ld-linux
```

### 2.2 依赖分类清单

#### A. 通用库 —— Yocto 现成 recipe，直接开

| 库 | 用途 | Yocto recipe | 版本 |
|---|---|---|---|
| boost | `api/` | `poky/meta/recipes-support/boost/boost_1.84.0.bb` | 1.83 → **1.84** |
| alsa-lib | `cam_audio.c` | `poky/meta/recipes-multimedia/alsa/alsa-lib_1.2.11.bb` | 1.2.11 |
| pulseaudio | 出厂音频方案 | `poky/meta/recipes-multimedia/pulseaudio/pulseaudio_17.0.bb` | 17.0 |
| bzip2 | `ota/bsdiff` | `poky/meta/recipes-extended/bzip2/bzip2_1.0.8.bb` | 1.0.8 |
| curl | `ota_download.c` | `poky/meta/recipes-support/curl/curl_8.7.1.bb` | 8.7.1 |
| openssl | `ota_verify.c` | `poky/meta/recipes-connectivity/openssl/openssl_3.2.6.bb` | 3.2.6 |
| sqlite3 | `db`（将来） | `poky/meta/recipes-support/sqlite/sqlite3_3.45.3.bb` | 3.45.3 |
| mosquitto | `mqtt`（将来） | `meta-oe/recipes-connectivity/mosquitto/mosquitto_2.0.22.bb` | 2.0.22 |
| paho-mqtt-c | `mqtt`（将来） | `meta-oe/recipes-connectivity/paho-mqtt-cpp/` | — |
| **FFmpeg** | `cam_recorder`/`cam_playback` | `poky/meta/recipes-multimedia/ffmpeg/ffmpeg_6.1.3.bb` | 4.4.4 → **6.1.3** ⚠️ |

#### B. Rockchip 私有库 —— `meta-rockchip` 已有 recipe（但要改 SRCREV）

| 库 | recipe 路径 |
|---|---|
| `rockchip_mpp` | `meta-rockchip/recipes-multimedia/rockchip-mpp/rockchip-mpp.bb` |
| `librga` | `meta-rockchip/recipes-graphics/rockchip-librga/rockchip-librga.bb` |
| `camera_engine_rkaiq` | `meta-rockchip/recipes-multimedia/rockchip-rkaiq/rockchip-rkaiq.bb` |
| `rockchip-alsa-config` | `meta-rockchip/recipes-multimedia/alsa/rockchip-alsa-config.bb` |
| `rkwifibt-firmware` | `meta-rockchip/recipes-kernel/rkwifibt-firmware/` |
| `rk-binary-native`（打包工具） | `meta-rockchip/recipes-bsp/rk-binary/rk-binary-native.bb` |
| `rockchip-npu` | `meta-rockchip/recipes-bsp/rockchip-npu/` |

#### C. 必须新写 recipe（Yocto 里没有）

| 组件 | 源码位置（buildroot 参考） | 优先级 |
|---|---|---|
| **`rockit`** | `external/rockit`（预编译 `lib/arm/rv1126b/linux/librockit.so`） | 中（只有走 VQE 路线才要） |
| **`rkupdate` / updateEngine** | `external/rkupdate` | **高（OTA 必需）** |
| `ipc_drv_ko` | `external/ipc_drv_ko` | 中（IPC 内核模块模式才要） |
| `recovery` | `external/recovery` | 低（要用 recovery 分区才要） |

`rockit` / `rkupdate` 的 buildroot `.mk` 可直接翻译成 Yocto `.bb`：

- `external/rkupdate` 是 **Makefile 工程** → 用 `inherit` + `do_compile` 包
- `external/rockit` 是 **CMake 工程** → `inherit cmake`，参考 buildroot 里 `ROCKIT_CONF_OPTS += -DRV1126B=TRUE`

#### D. ⚠️ 版本对不上的组件（最危险的一类）

SDK 本地各组件都是 **单 commit squash（commit message = `repository init!`）**，和 `meta-rockchip` recipe 里引用的 GitHub `SRCREV` **完全对不上**：

| 组件 | SDK 本地 commit | meta-rockchip recipe 引用 | 日期 |
|---|---|---|---|
| mpp | `15bf88a0` | `b29e4b79` | 2026-03-02 |
| rga | `03499e8f` | `c6105b06` | 2026-03-02 |
| rkaiq | `91dee445` | `bd19d1ee` | 2026-03-17 |
| u-boot | `085bb779` | `a93658f8` | 2026-04-24 |
| kernel-6.1 | `a04e4b3c`（RK 官方 6.1.141） | `ea9e2a93`（JeffyCN `kernel-6.1-2024_04_14`） | 2026-04-24 |
| rockit | `364083a` | （无 recipe） | 2026-03-02 |

**关键点：`linux-rockchip_6.1.bb` 指向的 JeffyCN 分支里根本没有 `rv1126b-alientek.dtsi`。**

→ **这些 recipe 必须改成引用 SDK 本地源码**（见阶段 2）。

复现命令：

```bash
cd /home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk
for d in kernel-6.1 u-boot external/mpp external/camera_engine_rkaiq \
         external/linux-rga external/rockit external/rkupdate; do
  printf "%-32s " "$d"
  git -C "$d" --no-pager log -1 --format="%h %ad" --date=short
done
```

#### E. 不用移植的东西（已废弃 / 已内化）

| 项 | 原因 |
|---|---|
| live555 | 已废弃。`rtsp_server.cpp` 未链进 `cam_app`（`readelf` 无 `libliveMedia`） |
| mediamtx + ffmpeg CLI | 已废弃的过渡推流方案 |
| gSOAP 库 | 已 vendored 源码（`backend/src/onvif/stdsoap2.h` = `GSOAP_VERSION 208144`），自编即可，**不用** meta-oe 的 2.8.126 |
| bsdiff | 已在 `backend/third_party/bsdiff/` |
| `tools/vqe_*.c`（14 个探针） | 一次性调试工具 |
| `buildroot/board/alientek/atk-dlrv1126b/post-build.sh` | ⚠️ **这是把音频搞坏的元凶**，Yocto 里绝对不要再有 |

### 2.3 内核 / U-Boot 定制（精确行数）

```bash
cd /home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk
git -C u-boot --no-pager diff --stat
git -C kernel-6.1 --no-pager diff --stat
```

实测结果：

```
u-boot（3 文件，213 行）
  arch/arm/mach-rockchip/board.c            +48
      → bootargs_add_dtb_dtbo：strstr 检测已有 root=PARTLABEL=rootfs_ 时过滤 dts 的 root=
      → board_fdt_chosen_bootargs：主动 fdt_setprop 写 bootargs + NOSPACE 扩容
  arch/arm/mach-rockchip/fit.c             +170
      → rk_get_boot_slot：读 misc 分区 BCB 槽位，选 boot_<slot>
      → env_update 设 root=PARTLABEL=rootfs_<slot>
  configs/alientek_rv1126b_defconfig         ±2
      → # CONFIG_SPL_AB is not set（保留 CONFIG_AVB_LIBAVB_AB=y，fastboot 依赖）

kernel-6.1（3 文件）
  arch/arm64/boot/dts/rockchip/rv1126b-alientek.dtsi      8 行
      → chosen/bootargs 删掉 root=PARTUUID=614e0000-0000
  arch/arm64/configs/alientek_rv1126b_defconfig         194 行
  arch/arm64/configs/rockchip_linux_defconfig             5 行

external/mpp     0 改动（纯上游）✅
external/rga     0 改动 ✅
external/rkaiq   0 改动 ✅
external/rockit  0 改动 ✅
external/ipc_drv_ko  仅 .o 编译产物（无源码改动）
```

**这 213 行 uboot + kernel 改动是你 OTA A/B 全链路的核心资产，必须做成 `.patch` 带进 Yocto。**

### 2.4 现有分区表（必须原样保留）

`device/rockchip/.chips/rv1126b/parameter.txt`：

```
uboot_a   8M   @0x00004000
uboot_b   8M   @0x00006000
misc      8M   @0x00008000
boot     64M   @0x0000a000     ← 实际未用（历史遗留）
boot_a   64M   @0x0002a000
boot_b   64M   @0x0004a000
rootfs_a 384M  @0x0006a000
rootfs_b 384M  @0x0012a000
userdata grow  @0x001ea000
```

**注意**：`meta-rockchip/wic/generic-gptdisk.wks.in` 是**旧的单分区方案**（idblock + uboot + trust + boot + rootfs），**没有 A/B**。必须自己写新的 `.wks`（见阶段 2.4）。

### 2.5 磁盘与资源

```
/dev/sda5  294G  已用 103G  剩 178G  37%      ← 已扩至 300G
```

✅ 空间充足（Yocto 全量构建约需 100G+）。仍建议：

1. `meta-browser`（chromium）、`meta-clang` **不加入** `bblayers.conf`（省时间）
2. `INHERIT += "rm_work"`（编完删 workdir，省 50%+）

### 2.6 SDK 是 repo 工程（拷贝前必读）🔴

实测：

```bash
$ ls -la kernel-6.1/.git
lrwxrwxrwx  kernel-6.1/.git -> ../.repo/projects/kernel-6.1.git
```

**`.git` 不是目录，是指向 `.repo/projects/*.git` 的软链接！**

| 后果 | 说明 |
|---|---|
| `cp -r` → `.git` **断链** | 新目录里 `git status` 报错 |
| `cp -a` → 仍是断链 | 指向已不存在的 `../.repo/...` |
| ✅ 正确做法 | `git clone .repo/projects/<name>.git` → 得到**真目录 + 完整历史** |

**所有组件（含 Yocto 树）都可 clone**：

```bash
$ ls .repo/projects/
kernel-6.1.git  u-boot.git  rkbin.git  device/  external/  yocto/

$ ls .repo/projects/yocto/
poky.git  meta-openembedded.git  meta-rockchip.git
meta-clang.git  meta-browser.git  meta-lts-mixins.git
```

**实测：Yocto 树全部 0 本地改动**（纯上游）→ 直接 clone 即纯正。

### 2.7 SDK 组件体积（拷贝决策）

| 组件 | 体积 | 取舍 |
|---|---|---|
| `kernel-6.1` | 2.2G | ✅ 必需 |
| `yocto/` | 116M | ✅ 必需 |
| `u-boot` | 275M | ✅ 必需 |
| `rkbin` | 76M | ✅ 必需 |
| `device/rockchip` | 383M | ⚠️ 只要 `.chips/rv1126b` |
| `external/mpp` | 17M | ✅ 必需 |
| `external/linux-rga` | 15M | ✅ 必需 |
| `external/alsa-config` | 320K | ✅ 必需 |
| `external/rkupdate` | 408K | ✅ 必需 |
| `external/camera_engine_rkaiq` | 627M | ✅ 必需（体积待裁） |
| `external/rockit` | 77M | ⏸️ 可选（VQE 路线才要） |
| `external/ipc_drv_ko` | 28M | ⏸️ 可选（IPC 内核模块才要） |
| ~~`buildroot/`~~ | 43G | ❌ 被 Yocto 取代 |
| ~~`prebuilts/gcc`~~ | 3.6G | ❌ Yocto 自带工具链 |
| ~~`.repo/`~~ | 5.5G | ❌ 只需 clone 内容 |
| ~~`external/rknpu2`~~ | 1.2G | ❌ NPU 不用 |
| ~~`external/rknn-toolkit2`~~ | 1.2G | ❌ 不用 |
| ~~`external/rknn-llm`~~ | 619M | ❌ 不用 |
| ~~`external/avs`~~ | 299M | ❌ 全景拼接 |
| ~~`external/rkwifibt`~~ | 283M | ❌ wifi 已弃 |
| ~~`external/security`~~ | 126M | ❌ 不用 |
| ~~`external/iva`~~ | 78M | ❌ 智能分析 |
| ~~`rtos/`~~ `docs/` `debian/` | 3G+ | ❌ 无关 |

**必需总量**：约 **2.8G**

---

## 3. 项目目录

### 3.1 目标结构

```
/home/oysh/rv1126b-ipc/
├── layers/                                  ← 配方
│   ├── meta-cam/                            ← 【新建】你的私有 layer
│   │   ├── conf/layer.conf
│   │   ├── conf/machine/include/rv1126b.inc     ← SoC 定义
│   │   ├── conf/machine/rv1126b-alientek.conf   ← 板级定义
│   │   ├── recipes-bsp/u-boot/
│   │   │   ├── u-boot-rockchip.bbappend
│   │   │   └── files/                           ← A/B patch（213 行）
│   │   ├── recipes-kernel/linux/
│   │   │   ├── linux-rockchip_6.1.bbappend
│   │   │   └── files/                           ← dts patch + defconfig
│   │   ├── recipes-multimedia/{rockit,rkupdate}/
│   │   ├── recipes-apps/cam-app/
│   │   │   ├── cam-app.bb
│   │   │   └── files/S90camapp
│   │   ├── recipes-core/images/cam-image.bb     ← IMAGE_INSTALL 白名单
│   │   └── wic/rv1126b-abdisk.wks.in            ← A/B 分区
│   │
│   └── meta-rockchip/                       ← clone 上游（只加 machine conf）
│
├── sources/                                 ← 原料
│   ├── poky/  meta-openembedded/
│   ├── bitbake -> poky/bitbake              ← 软链接
│   ├── oe-init-build-env -> poky/...        ← 软链接
│   ├── kernel/  u-boot/  rkbin/
│   ├── mpp/  linux-rga/  alsa-config/  rkupdate/
│   └── camera_engine_rkaiq/
│
├── patches-local/                           ← 你的定制 patch（6 个）
├── app/                                     ← 摄像头应用（原 backend/）
├── device/rockchip/.chips/rv1126b/          ← 仅 .its + parameter.txt
├── docs/  tools/  scripts/
├── build/conf/                              ← Yocto 构建目录
└── .gitignore
```

**设计要点**：
1. **`layers/` 与 `sources/` 分离** —— 配方 / 原料，Yocto 社区惯例
2. **`meta-cam` 独立** —— 所有定制集中一处
3. **`app/` 是你真正要开源的代码**

### 3.2 建目录步骤

#### 0) 建骨架

```bash
mkdir -p /home/oysh/rv1126b-ipc/{layers,sources,app,device,docs,tools,scripts,patches-local,build/conf}
```

#### 1) 🔴 导出定制 patch（**不能跳**）

**为什么必须先做**：如果直接拷贝 kernel/u-boot 工作树，你的 213+207 行改动会「**变成基线**」—— 之后 `git diff` 是空的，永远不知道原厂长什么样、自己改了什么。

```bash
SDK=/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk
P=$HOME/rv1126b-ipc/patches-local

cd $SDK/u-boot
git diff arch/arm/mach-rockchip/board.c              > $P/0001-uboot-board-bootargs.patch
git diff arch/arm/mach-rockchip/fit.c                > $P/0002-uboot-fit-ab-slot.patch
git diff configs/alientek_rv1126b_defconfig          > $P/0003-uboot-defconfig.patch

cd $SDK/kernel-6.1
git diff arch/arm64/boot/dts/rockchip/rv1126b-alientek.dtsi > $P/0004-kernel-dts.patch
git diff arch/arm64/configs/alientek_rv1126b_defconfig      > $P/0005-kernel-defconfig.patch
git diff arch/arm64/configs/rockchip_linux_defconfig        > $P/0006-kernel-rockchip-linux-defconfig.patch

wc -l $P/*.patch    # 验证非空
```

**实测行数**（已验证）：66 / 197 / 13 / 19 / 319 / 16

> ⚠️ 不要用 `| tee`（曾因 `^C` 打断留下 0 字节文件），直接 `>` 重定向并立即 `wc -l` 验证。

#### 2) clone u-boot / kernel / rkbin

```bash
SDK=/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk
S=$HOME/rv1126b-ipc/sources

git clone $SDK/.repo/projects/kernel-6.1.git $S/kernel
git clone $SDK/.repo/projects/u-boot.git     $S/u-boot
git clone $SDK/.repo/projects/rkbin.git      $S/rkbin
```

> 本地 clone（不走网络），数据直接从 `.repo` 硬链接。

#### 3) 应用 patch

```bash
P=$HOME/rv1126b-ipc/patches-local
S=$HOME/rv1126b-ipc/sources

cd $S/u-boot && git apply $P/0001-*.patch $P/0002-*.patch $P/0003-*.patch
cd $S/kernel && git apply $P/0004-*.patch $P/0005-*.patch $P/0006-*.patch
```

**✅ 验收（本阶段最关键）**：

```bash
git -C $S/u-boot --no-pager diff --stat
# 期望：3 files changed, 213 insertions(+), 7 deletions(-)

git -C $S/kernel --no-pager diff --stat
# 期望：3 files changed, 125 insertions(+), 82 deletions(-)

find $S -name "*.rej" -o -name "*.orig"    # 应为空
```

**这个输出证明改动「可见可追踪」**，是迁移的核心价值。

#### 4) clone Yocto 树

```bash
SDK=/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk
S=$HOME/rv1126b-ipc/sources

cd $S
git clone $SDK/.repo/projects/yocto/poky.git               poky
git clone $SDK/.repo/projects/yocto/meta-openembedded.git  meta-openembedded
git clone $SDK/.repo/projects/yocto/meta-rockchip.git      $HOME/rv1126b-ipc/layers/meta-rockchip

# 重建顶层软链接（缺一个 source 就失败）
ln -sfn poky/bitbake           bitbake
ln -sfn poky/oe-init-build-env oe-init-build-env
ln -sfn poky/scripts           scripts
ln -sfn poky/meta-poky         meta-poky
ln -sfn poky/.templateconf     .templateconf
```

**验证**：

```bash
ls -la $S/ | grep '\->'          # 5 个软链接
readlink -f $S/bitbake           # 输出存在的目录，非空
```

#### 5) 拷私有库

```bash
SDK=/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk
S=$HOME/rv1126b-ipc/sources

for i in mpp linux-rga alsa-config rkupdate; do
    cp -a $SDK/external/$i $S/$i
done
cp -a $SDK/external/camera_engine_rkaiq $S/camera_engine_rkaiq

# 清理 repo 断链
find $S -maxdepth 2 -type l -name ".git" -delete
find $S -maxdepth 2 -type l -name ".git" | wc -l    # 应为 0
```

#### 6) 拷 device（精简）

```bash
SDK=/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk
D=$HOME/rv1126b-ipc/device/rockchip/.chips/rv1126b

mkdir -p $D
cp -a $SDK/device/rockchip/.chips/rv1126b/*.its                              $D/
cp -a $SDK/device/rockchip/.chips/rv1126b/parameter.txt                      $D/
cp -a $SDK/device/rockchip/.chips/rv1126b/01_atk_dlrv1126b_automipi_defconfig $D/
```

#### 7) 移入应用 + 文档 + 工具

```bash
SRC=/home/oysh/smart-camera-platform
P=$HOME/rv1126b-ipc

cp -a $SRC/backend/. $P/app/
cp -a $SRC/docs/.    $P/docs/

mkdir -p $P/tools
cp -a $SRC/backend/tools/*.py $P/tools/
cp -a $SRC/backend/tools/ota_server/server.py $P/tools/
cp -a $SRC/backend/tools/keys $P/tools/

# ⚠️ 清理不该带过来的
rm -rf $P/app/build $P/app/frame0.jpg $P/app/out.h264 $P/app/frame0_1280x720.yuv
rm -rf $P/app/src/hello/hello
rm -rf $P/app/tools/ota_server/versions       # 🔴 316M 固件库
```

#### 8) 建 .gitignore（在 `git add` 之前）

```bash
cd $P && git init
```

```gitignore
# ============ 密钥（绝对不提交）============
*.pem
*.der
*.key
*.p12
*_rsa
id_rsa*
secret*
credential*

# ============ Yocto 构建产物 ============
build/tmp/
build/sstate-cache/
build/downloads/
build/cache/
build/buildhistory/

# ============ 源码（体积大，独立上游）============
sources/
layers/meta-rockchip/
device/

# ============ 固件与镜像 ============
*.img
*.bin
*.tar.gz
*.zip
rockdev/

# ============ 测试数据 ============
*.h264
*.h265
*.yuv
*.mp4
*.pcm
*.wav

# ============ 构建产物 ============
app/build/
*.o
*.a
*.so
*.so.*
CMakeCache.txt
CMakeFiles/

# ============ 编辑器 ============
.vscode/
.idea/
*.swp
*~
.DS_Store
```

> **设计考量**：`sources/` 与 `layers/meta-rockchip/` 被 ignore（上游原料）。
> 代价是项目**不再 `git clone` 即自包含** → 阶段 8 评估 submodule 化。
> **但 `layers/meta-cam/` 必须进 git** —— 那是你的定制。

#### 9) 验证

```bash
P=$HOME/rv1126b-ipc

find $P -xtype l | head                          # 无断链
readlink -f $P/sources/bitbake                   # 软链接正常
git -C $P/sources/u-boot --no-pager diff --stat | tail -1
git -C $P/sources/kernel --no-pager diff --stat | tail -1
du -sh $P                                        # 约 3.4G
cd $P/sources && source oe-init-build-env ../build && bitbake --version
```

---

## 4. 阶段计划

---

### 阶段 0：建项目目录（含环境与骨架）

**目标**：把 SDK 依赖源码拷入自包含项目目录，并让 Yocto 环境能初始化、`bitbake -e` 能解析配置。**不构建任何东西。**

> 📌 建目录的完整步骤见 **第 3.2 节**（含 repo 软链接陷阱、patch 导出）。
> 本节只讲 Yocto 侧配置。

#### 0.1 初始化构建环境

```bash
cd /home/oysh/rv1126b-ipc/sources
source oe-init-build-env ../build
```

**判断依据**：命令结束后 `pwd` 应变为 `.../yocto/build`，且 `bitbake` 命令可用。

```bash
which bitbake
bitbake --version
```

#### 0.2 创建 local.conf

`build/conf/local.conf` 不存在，从模板复制：

```bash
cd /home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/yocto
cp poky/meta-poky/conf/templates/default/local.conf.sample build/conf/local.conf
```

然后**必须**改这几项（用编辑器打开）：

```conf
MACHINE = "rv1126b-alientek"

# ============ 磁盘与性能 ============
# 磁盘紧张 → 编完删 workdir（关键！省 50%+ 空间）
INHERIT += "rm_work"

# 并行度（按 VM CPU 核数调，先看 nproc）
BB_NUMBER_THREADS = "8"
PARALLEL_MAKE = "-j 8"

PACKAGE_CLASSES = "package_ipk"

# ============ 审计与可追溯 ============
# rootfs 包级变化可见（加东西时立即可 diff）
INHERIT += "buildhistory"
BUILDHISTORY_COMMIT = "0"

# ============ 最小可信基线（MTB）瘦身 —— 见第 11 章 ============
# poky 默认 27 项特性，IPC 用不上，全部显式剔除
DISTRO_FEATURES:remove = " \
    bluetooth debuginfod pcmcia 3g nfc seccomp \
    x11 wayland opengl vulkan \
    ptest multiarch zeroconf nfs \
"
# 保留：acl alsa ext2 ipv4 ipv6 usbgadget usbhost xattr vfat
# ⚠️ usbgadget 必须保留（adb 依赖）
# ⚠️ wifi 已按决策移除（D8）
DISTRO_FEATURES:remove = "wifi"

# 关掉 SPDX 生成（省时省空间，产品发布阶段再开）
INHERIT:remove = "create-spdx"

# ============ 保命项（第 10 章，唯一允许显式加的调试设施）============
# ⚠️ 不设这个，android-tools-conf-rockchip 的 adbd.sh 会直接 exit 0，adb 不启动
USB_DEBUGGING_ENABLED = "1"
```

**关于 init 系统**：poky 默认就是 **sysvinit**（`poky.conf:74` → `POKY_INIT_MANAGER = "sysvinit"`），**不需要额外配置**。你的 `S90camapp` 脚本可直接复用。

验证 CPU 核数：

```bash
nproc
free -g     # 内存也影响并行度，建议 PARALLEL_MAKE 不超过 内存GB/2
```

> ⚠️ `DISTRO_FEATURES:remove` 写两次是合法的（Yocto 会累积），但更推荐合并成一次，见第 11 章完整版。

#### 0.3 收窄 bblayers.conf

编辑 `build/conf/bblayers.conf`，**暂时移除** `meta-browser/meta-chromium`、`meta-clang`（省磁盘、省编译时间）：

```conf
BBLAYERS ?= " \
  ${TOPDIR}/../meta-openembedded/meta-oe \
  ${TOPDIR}/../meta-openembedded/meta-python \
  ${TOPDIR}/../meta-openembedded/meta-networking \
  ${TOPDIR}/../meta-openembedded/meta-multimedia \
  ${TOPDIR}/../meta-rockchip \
  ${TOPDIR}/../meta-cam \
  ${TOPDIR}/../poky/meta \
  ${TOPDIR}/../poky/meta-poky \
  ${TOPDIR}/../poky/meta-yocto-bsp \
"
```

注意 `meta-lts-mixins` 也删掉了（它给 rust 用，我们不需要）。

#### 0.4 新建 meta-cam layer

```bash
cd /home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/yocto
mkdir -p meta-cam/conf
```

创建 `meta-cam/conf/layer.conf`：

```conf
BBPATH .= ":${LAYERDIR}"

BBFILES += "${LAYERDIR}/recipes-*/*/*.bb \
            ${LAYERDIR}/recipes-*/*/*.bbappend"

BBFILE_COLLECTIONS += "cam"
BBFILE_PATTERN_cam := "^${LAYERDIR}/"
BBFILE_PRIORITY_cam = "10"

LICENSE_PATH += "${LAYERDIR}/licenses"

LAYERDEPENDS_cam = "core rockchip openembedded-layer"
LAYERSERIES_COMPAT_cam = "scarthgap"
```

#### 0.5 写 SoC 定义 `meta-rockchip/conf/machine/include/rv1126b.inc`

参考 `rk3562.inc`（同代 SoC）写法，**但去掉 `mali.inc`（RV1126B 无 GPU）**：

```conf
# RV1126B SoC 定义
require conf/machine/include/arm/armv8a/tune-cortexa53.inc
require conf/machine/include/rockchip-common.inc

RK_SOC_FAMILY := "rv1126b"

# ⚠️ 不 require mali.inc —— RV1126B 无 GPU
# ⚠️ RK_ISP_VERSION 待确认（buildroot 用的是 isp3.x，需查 SDK）
RK_ISP_VERSION := "3.0"
```

`tune-cortexa53` 的依据（已核实）：

```bash
# 内核 dts 里 CPU 就是 cortex-a53
grep -A3 "cpu@0" kernel-6.1/arch/arm64/boot/dts/rockchip/rv1126b.dtsi
# → compatible = "arm,cortex-a53"

# buildroot 也是 cortex_a53
grep "^BR2_cortex" buildroot/output/alientek_rv1126b/.config
# → BR2_cortex_a53=y
```

`RK_ISP_VERSION` 待办命令：

```bash
grep -rn "ISP_HW_VERSION\|rkaiq.*version" external/camera_engine_rkaiq/CMakeLists.txt \
  buildroot/package/rockchip/camera-engine-rkaiq/*.mk 2>/dev/null | head
```

#### 0.6 写板级定义 `meta-rockchip/conf/machine/rv1126b-alientek.conf`

```conf
#@TYPE: Machine
#@NAME: ALIENTEK RV1126B (ATK-DLRV1126B)
#@DESCRIPTION: RV1126B 智能摄像头开发板

require conf/machine/include/rv1126b.inc

# ⚠️ 必须是内核 dts/rockchip/Makefile 里已注册的 dtb，否则 make 直接报错
# 选 -ipc 变体的理由（实测）：
#   ① 已注册，可编（rv1126b-alientek.dtb 不存在，写它会失败）
#   ② 额外禁用 rkvpss_vir1 → 只有 CSI0 一路采集链路
#      → 从设备树层消除 /dev/video-camera0 软链接冲突
#        （原来靠 S90camapp 里 fix_video_link() 运行时规避）
#   ③ 从已验证的 mipi720x1280 派生，只差 1 个节点，风险低
KERNEL_DEVICETREE = "rockchip/rv1126b-alientek-mipi720x1280-ipc.dtb"

UBOOT_MACHINE = "alientek_rv1126b_defconfig"

SERIAL_CONSOLES = "1500000;ttyFIQ0"
```

**可用 DTS 实测清单**（`kernel/arch/arm64/boot/dts/rockchip/Makefile:385-395`）：

| DTS | 已注册 | 说明 |
|---|---|---|
| `rv1126b-alientek-mipi720x1280` | ✅ | 双路采集（有 symlink 冲突），你原来用的 |
| `rv1126b-alientek-mipi720x1280-ipc` | ✅ | ⭐ **单路采集（选这个）** |
| `rv1126b-alientek-mipi800x1280` / `1080x1920` | ✅ | 其他屏型号 |
| `...-amp-mcu` | ✅ | AMP 双系统（MCU） |
| `...-fastboot` | ✅ | fastboot 模式 |
| ~~`rv1126b-alientek-nodisplay`~~ | ❌ | **SDK bug**：Makefile 注册名是 `mipinodisplay`，实际文件叫 `nodisplay`，**编不出来** |

`SERIAL_CONSOLES` 的波特率需核实：

```bash
grep -rn "baudrate\|1500000\|console=" \
  device/rockchip/.chips/rv1126b/parameter.txt \
  kernel-6.1/arch/arm64/boot/dts/rockchip/rv1126b-alientek.dtsi 2>/dev/null | head
```

#### 阶段 0 验收标准

```bash
cd /home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/yocto
source oe-init-build-env build

# 1. machine 能被识别（不会报 "Machine rv1126b-alientek not found"）
bitbake -e | grep -E "^MACHINE=|^TUNE_ARCH=|^KERNEL_DEVICETREE="

# 期望：MACHINE="rv1126b-alientek"、TUNE_ARCH="aarch64"、KERNEL_DEVICETREE 含 rv1126b-alientek-mipi720x1280-ipc.dtb

# 2. layer 被正确解析
bitbake-layers show-layers | grep -E "cam|rockchip"

# 3. 无解析错误
bitbake -p      # 只解析，不构建
```

**失败排查**：
- `Machine ... not found` → `rv1126b-alientek.conf` 文件名/MACHINE 名不匹配
- `LAYERSERIES_COMPAT` 报错 → layer.conf 里必须写 `"scarthgap"`
- `tune-cortexa53.inc` 找不到 → 检查 poky 是否为 scarthgap（`grep DISTRO_CODENAME poky/meta-poky/conf/distro/poky.conf`）

---

### 阶段 1：core-image-minimal 启动跑通 ⭐ 关键里程碑

**目标**：用**现有 SDK 内核/uboot**（先不改），构建出能启动到串口 shell 的最小镜像。

**为什么这一步最重要**：验证 BSP 骨架、工具链、分区、启动链路全对。**不加载任何 Rockchip 多媒体库。**

#### 1.1 先不管内核 recipe（用 SDK 编好的）

阶段 1 只用 Yocto 构建 **rootfs**，内核/uboot 暂时沿用 SDK 现成的 `rockdev/` 产物。这样能把「Yocto 构建系统」和「内核集成」两个问题分离。

先构建最小 rootfs：

```bash
cd /home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/yocto
source oe-init-build-env build
bitbake core-image-minimal
```

**首次构建预期**：30 分钟 ~ 2 小时（VM 性能决定），下载量 ~5-10G。

监控磁盘：

```bash
watch -n 30 'df -h /home | tail -1; du -sh tmp sstate-cache downloads 2>/dev/null'
```

#### 1.2 找到产物

```bash
find tmp/deploy/images/rv1126b-alientek/ -maxdepth 1 -type f -o -type l | head -20
```

期望看到：
- `core-image-minimal-rv1126b-alientek.rootfs.ext4`（或其他 fstype）
- `core-image-minimal-rv1126b-alientek.rootfs.tar.bz2`
- 内核相关（阶段 1 可能没有，正常）

#### 1.3 手工组装启动验证

**这一步先不追求自动化**，用最土的办法确认能启动：

```bash
cd /home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk

# 用 SDK 现成的 boot.img + 新编的 rootfs，手工组一个 update.img
ls rockdev/        # 看现有产物
```

**推荐路径**：直接把新 rootfs 塞进 SDK 的打包流程：

```bash
# 1. 备份现有 rootfs
cp rockdev/rootfs.ext4 rockdev/rootfs.ext4.sdk_bak

# 2. 换成 Yocto 的
cp yocto/build/tmp/deploy/images/rv1126b-alientek/core-image-minimal-*.rootfs.ext4 \
   rockdev/rootfs.ext4

# 3. 用 SDK 脚本打包
./build.sh firmware
ls -lh rockdev/update.img
```

⚠️ 注意：`./build.sh firmware` 会重置 `RK_EXTRA_PARTITION_NUM` 等配置（**踩过的坑**）。分区表必须以 `parameter.txt` 为准。

#### 1.4 刷机验证

```bash
# 板子进 loader 模式（USB）
./rkflash.sh update
# 或
./rkflash.sh      # 完整刷
```

**验收标准**：
1. 串口有内核启动日志
2. 进到 shell（`login:` 提示或直接 root shell）
3. `cat /etc/os-release` 显示 **Yocto/Poky**（不是 buildroot）
4. `uname -a` 显示 aarch64
5. `df -h` 显示分区正常

```bash
adb devices
adb shell cat /etc/os-release
adb shell uname -a
adb shell df -h
```

#### 阶段 1 失败排查

| 现象 | 排查方向 |
|---|---|
| 内核起不来 / 卡在 uboot | 分区表或 boot.img 不对；用 SDK 原 rootfs 做对照实验 |
| 内核起但 panic 找不到 rootfs | rootfs fstype 不匹配（sdks 用 squashfs，Yocto 默认 ext4）→ `local.conf` 设 `IMAGE_FSTYPES = "ext4"` 对齐 |
| init 起不来 | Yocto 用 systemd 还是 sysvinit？poky 默认 **systemd**，SDK 是 busybox init → 先确认，必要时切 sysvinit |
| 磁盘满 | 见 2.5 节对策 |

**init 系统确认**（重要，影响阶段 7）：

```bash
grep -E "INIT_MANAGER|VIRTUAL-RUNTIME_init_manager" build/conf/local.conf poky/meta-poky/conf/distro/poky.conf
```

SDK 是 busybox init + `/etc/init.d/S*` 脚本。如果要沿用现有 `S90camapp` 脚本风格，需切 sysvinit：

```conf
# local.conf
VIRTUAL-RUNTIME_init_manager = "busybox"
VIRTUAL-RUNTIME_initscripts = "initscripts"
DISTRO_FEATURES_BACKFILL_CONSIDERED = "sysvinit"
```

---

### 阶段 2：内核 / U-Boot 本地化 + A/B 分区

**目标**：把内核/uboot recipe 指向 SDK 本地源码，并把 213 行定制做成 patch 带进来。恢复 A/B 双分区能力。

#### 2.1 内核 recipe 指向本地源码

**方案选择**（推荐 A）：

| 方案 | 适用 | 说明 |
|---|---|---|
| **A. `externalsrc.bbclass`** | **开发期推荐** | 直接指向 SDK 源码目录，改了立即重编，迭代最快 |
| B. `SRC_URI = "git://.../kernel-6.1;protocol=file"` | 发布期 | 需要 commit 固定，规范但每次改动要 commit |

**方案 A：`meta-cam/recipes-kernel/linux/linux-rockchip_6.1.bbappend`**

```bitbake
inherit externalsrc

EXTERNALSRC = "/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/kernel-6.1"
EXTERNALSRC_BUILD = "${EXTERNALSRC}"
```

⚠️ `externalsrc` 与 `SRCREV` 冲突，会报错。需要在 bbappend 里清掉：

```bitbake
SRCREV = ""
SRC_URI = ""
```

以及注意 `linux-rockchip.inc` 里 `do_kernel_metadata:prepend` 会 `rm -f ${WORKDIR}/defconfig`，配合我们的 defconfig 需处理。

**关键风险**：`linux-rockchip.inc` 里有这段 hack（已读源码确认）：

```python
python () {
    if not d.getVar('KERNEL_DEVICETREE'):
        raise bb.parse.SkipPackage('KERNEL_DEVICETREE is not specified!')
    if d.getVar('ROCKCHIP_KERNEL_IMAGES'):
        # 生成 <dts>.img（rockchip 风格）
        d.setVar('KERNEL_IMAGETYPE_FOR_MAKE',
                ' ' + d.getVar('KERNEL_DEVICETREE').replace('rockchip/','').replace('.dtb','.img'))
}
```

**这依赖内核 Makefile 里有 `<dts>.img` 目标 —— SDK 的内核有（因为 SDK 也是 RK 官方树），应该 OK**，但**必须验证**：

```bash
cd /home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/kernel-6.1
grep -rn "\.img:" arch/arm64/Makefile arch/arm64/boot/Makefile 2>/dev/null | head
grep -rn "zboot\|boot.img\|%.img" arch/arm64/Makefile | head
```

若不存在，需在 bbappend 里设 `ROCKCHIP_KERNEL_IMAGES = ""` 并改走标准 `Image` + `linux-rockchip.inc` 之外的打包。

#### 2.2 内核 defconfig：必须先选定（关键陷阱 🔴）

**这是阶段 2 最容易搞错的地方。** 先看机制。

`rockchip-common.inc` 定义：

```bitbake
KBUILD_DEFCONFIG ?= "rockchip_linux_defconfig"
```

而 `linux-rockchip.inc:48-60` 的逻辑：

```sh
do_kernel_metadata:prepend() {
    rm -f ${WORKDIR}/defconfig
    cd "${S}/arch/${ARCH}/configs"
    if [ ! -f "${KBUILD_DEFCONFIG}" ]; then      # ← 文件存在则整个 if 跳过
        DEFCONFIGS="rockchip_linux_defconfig ${RK_SOC_FAMILY}_linux.config"
        cat ${KBUILD_DEFCONFIGS} > ${KBUILD_DEFCONFIG} || true
    fi
}
```

**结论：默认走 `rockchip_linux_defconfig`，你辛苦裁剪的 `alientek_rv1126b_defconfig`（194 行改动）根本不会被读取。**

##### 两个 defconfig 的实测差异

```bash
cd kernel-6.1/arch/arm64/configs
diff rockchip_linux_defconfig alientek_rv1126b_defconfig \
  | grep -c "^<"      # 75 行只在 rockchip_linux
diff rockchip_linux_defconfig alientek_rv1126b_defconfig \
  | grep -c "^>"      # 135 行只在 alientek
```

**决定性差异（板级驱动）**：

| 配置项 | `rockchip_linux`（Yocto 默认） | `alientek_rv1126b`（SDK 原厂） |
|---|---|---|
| `CONFIG_SND_SOC_ES8389`（**音频 codec**） | ❌ **—** | ✅ y |
| `CONFIG_VIDEO_IMX335`（**sensor**） | ❌ **—** | ✅ y |
| `CONFIG_VIDEO_IMX586`（**sensor**） | ❌ **—** | ✅ y |
| `CONFIG_RTC_DRV_PCF8563`（RTC） | ❌ **—** | ✅ y |
| `CONFIG_ROCKCHIP_DVBM` | ❌ **—** | ✅ y |
| `CONFIG_EXFAT_FS` | ❌ **—** | ✅ y |
| `CONFIG_ROCKCHIP_MPP_SERVICE` | ✅ y | ✅ y |
| `CONFIG_FIQ_DEBUGGER`（**串口保命**） | ✅ y | ✅ y |
| `CONFIG_USB_CONFIGFS_F_FS`（**adb 保命**） | ✅ y | ✅ y |

`alientek` 相对 `rockchip_linux` **关闭**了（75 行）：`BT`（蓝牙）、`MTD`、`NETFILTER`、`CAN`、`TOUCHSCREEN`（6 种）、`USB_RTL815x`、`R8168`、`DRM_DW_HDMI`、`MFD_RKX110_X120` 等。

`alientek` **额外打开**了：`ES8389`（音频）、`IMX335`/`IMX586`（sensor）、`PCF8563`（RTC）、`DVBM`、`EXFAT_FS`、`PPP`、`LEDS_TRIGGER`、`KERNEL_COMPRESSED`+`GZIP`。

##### ⚠️ 决策：必须用 `alientek_rv1126b_defconfig`

| 方案 | 可行性 |
|---|---|
| 用默认 `rockchip_linux_defconfig` | ❌ **不可行** —— 没有 `ES8389`（音频 codec）+ `IMX335`/`IMX586`（sensor）→ 音频和摄像头都不工作 |
| **显式指定 `alientek_rv1126b_defconfig`** | ✅ **必须这样做** |

> 📌 上一轮我曾建议「阶段 1 先用默认的 rockchip_linux_defconfig 更原始」—— **该建议已被实测数据证伪，作废。** 它缺板级驱动，板子根本跑不了摄像头和音频。

**做法**（`meta-cam/recipes-kernel/linux/linux-rockchip_6.1.bbappend`）：

```bitbake
# 显式指定板级 defconfig（SDK 原厂那份，含 ES8389/IMX335/RTC）
KBUILD_DEFCONFIG = "alientek_rv1126b_defconfig"

# 去掉 poky 注入的 debug 内核配置（它会静默改 .config）
KERNEL_EXTRA_FEATURES:remove = "features/debug/debug-kernel.scc"
```

**验证生效（必做）**：

```bash
bitbake virtual/kernel
grep -E "CONFIG_SND_SOC_ES8389|CONFIG_VIDEO_IMX335|CONFIG_FIQ_DEBUGGER|CONFIG_USB_CONFIGFS_F_FS" \
  tmp/work/rv1126b-alientek*/linux-rockchip/*/build/.config
# 期望：4 项全部 =y
```

#### 2.3 内核 patch 化

把 SDK 的 kernel 改动导出：

```bash
cd /home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/kernel-6.1

# 导出 dts 改动（8 行）
git --no-pager diff arch/arm64/boot/dts/rockchip/rv1126b-alientek.dtsi \
  > /tmp/0001-rv1126b-alientek-dts.patch

git --no-pager diff arch/arm64/configs/alientek_rv1126b_defconfig \
  > /tmp/0002-alientek-defconfig.patch

git --no-pager diff arch/arm64/configs/rockchip_linux_defconfig \
  > /tmp/0003-rockchip-linux-defconfig.patch
```

> `alientek_rv1126b_defconfig` 已被 `KBUILD_DEFCONFIG` 直接引用（见 2.2），这份 patch 主要是**存档**，便于对比 SDK 原厂改动。

**推荐做法**：defconfig **不要用 diff patch**，改用 Yocto 标准的 **`.cfg` fragment**（更清晰、更符合 Yocto 习惯）：

```bash
# 从 SDK 的 defconfig 提取关键配置项
grep -E "^CONFIG_(ROCKCHIP_MPP|SPL_AB|AVB_LIBAVB_AB|RK_BOOT_COMPRESSED)" \
  kernel-6.1/arch/arm64/configs/alientek_rv1126b_defconfig
```

放到 `meta-cam/recipes-kernel/linux/files/rv1126b-alientek.cfg`：

```conf
# A/B 必需：关闭 SPL_AB（RK 自带用 AVB 格式，与手写 BCAB 在 misc 偏移 2048 冲突）
# CONFIG_SPL_AB is not set
# 但保留 AVB_LIBAVB_AB（fastboot 依赖，单独关会链接错误）
CONFIG_AVB_LIBAVB_AB=y

# 内置 MPP（非 IPC 模式）
CONFIG_ROCKCHIP_MPP_SERVICE=y
```

⚠️ **重要教训**（来自 buildroot 时期）：**SDK 的 Kconfig 在重新 build 时会用默认值覆盖 defconfig 里没显式写的配置**。所以关键配置**必须显式写进 fragment**，改完要验证：

```bash
bitbake -c menuconfig virtual/kernel   # 或
grep -E "CONFIG_SPL_AB|CONFIG_AVB" tmp/work/*/linux-rockchip/*/build/.config
```

#### 2.4 U-Boot patch 化

```bash
cd /home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/u-boot

# 导出 213 行改动
git --no-pager diff arch/arm/mach-rockchip/board.c arch/arm/mach-rockchip/fit.c \
  > /tmp/0001-ab-slot-bootargs.patch
git --no-pager diff configs/alientek_rv1126b_defconfig \
  > /tmp/0002-alientek-uboot-defconfig.patch
```

放到 `meta-cam/recipes-bsp/u-boot/files/`。

`u-boot-rockchip.bb` 用的是 `inherit auto-patch` + `PATCHPATH = "${CURDIR}/u-boot-rockchip"`。所以 bbappend 里要覆盖来源（同样建议 externalsrc 开发期）：

```bitbake
# meta-cam/recipes-bsp/u-boot/u-boot-rockchip.bbappend
inherit externalsrc
EXTERNALSRC = "/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/u-boot"
EXTERNALSRC_BUILD = "${EXTERNALSRC}"
SRCREV = ""
SRC_URI = ""
```

⚠️ 注意：`RKBOOT`/`rkbin` 的预编译 bin（`rv1126b_spl_v1.05.bin`、`rv1126b_bl31_v1.13.elf`、DDR bin）**来自 SDK 的 `rkbin/` 目录**，不是 u-boot 源码树。需要单独 recipe 或 `DEPENDS` 指过去。

验证 rkbin 覆盖 rv1126b：

```bash
cd /home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk
ls rkbin/bin/rv11/ | grep rv1126b | head -20
grep -i "rv1126b" rkbin/RKBOOT/*.ini | head
```

**风险**：`meta-rockchip` 的 `rk-binary-native.bb` 引用的是 GitHub 的 rkbin（`branch=rkbin-2021_10_13`，SRCREV `c41b714c`），**版本比 SDK 本地老**。RV1126B 是较新 SoC，老 rkbin 可能没有对应 bin。

→ **必须验证**：要么把 `rk-binary-native.bb` 覆盖为本地 SDK 路径，要么确认 GitHub 那个 SRCREV 里有 rv1126b bin。

#### 2.4 A/B 分区表（wic）

`meta-rockchip/wic/generic-gptdisk.wks.in` 是**单分区**方案，不能用。需新写 `meta-cam/wic/rv1126b-abdisk.wks.in`：

```
# RV1126B A/B 双分区（对照 device/rockchip/.chips/rv1126b/parameter.txt）
bootloader --ptable gpt

part --source rawcopy --sourceparams="file=idblock.img"  --align 32 --no-table
part --source rawcopy --sourceparams="file=uboot_a.img"  --part-name uboot_a  --align 32 --fixed-size 8192K
part --source rawcopy --sourceparams="file=uboot_b.img"  --part-name uboot_b  --align 32 --fixed-size 8192K
part --source rawcopy --sourceparams="file=misc.img"     --part-name misc     --align 32 --fixed-size 8192K
part --source rawcopy --sourceparams="file=boot.img"     --part-name boot     --align 32 --fixed-size 65536K
part --source rawcopy --sourceparams="file=boot_a.img"   --part-name boot_a   --align 32 --fixed-size 65536K
part --source rawcopy --sourceparams="file=boot_b.img"   --part-name boot_b   --align 32 --fixed-size 65536K
part --source rootfs --fstype ext4 --part-name rootfs_a  --align 32 --fixed-size 393216K
part --source rootfs --fstype ext4 --part-name rootfs_b  --align 32 --fixed-size 393216K
part --source empty  --fstype ext4 --part-name userdata  --align 32 --size 1024M
```

**⚠️ 高风险/待验证**：RK 平台的固件打包实际上**不走 wic**，而是走 `RKBOOT.ini` + `firmwareMerger` 生成 `update.img`。wic 生成的是裸 GPT 磁盘镜像。

所以有**两条路**：

| 路线 | 做法 | 评估 |
|---|---|---|
| **路线 1：沿用 SDK 打包**（推荐先走） | Yocto 只产 rootfs + boot.img，然后用 SDK 的 `parameter.txt` + `build.sh firmware` 打包 | 成熟可靠，你已验证过 |
| 路线 2：Yocto 全接管 | 自己接 `firmwareMerger` 到 Yocto image 流程 | 工作量大，需要研究 meta-rockchip 的 `RK_KERNEL_IMAGES` hack |

**建议：阶段 2~7 都走路线 1（Yocto 管 rootfs/kernel，SDK 管打包），阶段 8 再评估要不要路线 2。**

#### 阶段 2 验收标准

```bash
bitbake virtual/kernel
find tmp/deploy/images/rv1126b-alientek/ -name "*.dtb" -o -name "*.img" | head

# 确认 dtb 是我们定制的（改了 root= 的那个）
bitbake -c devshell virtual/kernel
# 或直接检查编译产物
find tmp/work/rv1126b-alientek*/linux-rockchip/*/build -name "rv1126b-alientek.dtb"
```

启动后验证 A/B：

```bash
adb shell cat /proc/cmdline | tr ' ' '\n' | grep root=
# 期望：root=PARTLABEL=rootfs_a 或 rootfs_b

adb shell dmesg | grep "Mounted root"
adb shell ls /dev/block/by-name/
```

---

### 阶段 3：Rockchip 私有库 recipe 本地化

**目标**：让 `rockchip-mpp` / `librga` / `rkaiq` / `alsa-config` 引用 **SDK 本地源码**（版本对齐），而不是 GitHub 老版本。

#### 3.1 批量改 SRCREV（4 个 recipe）

要对齐的 commit（已实测）：

| recipe | SDK 本地 commit | 当前 SRCREV |
|---|---|---|
| `rockchip-mpp.bb` | `15bf88a0` | `b29e4b79` |
| `rockchip-librga.bb` | `03499e8f` | `c6105b06` |
| `rockchip-rkaiq.bb` | `91dee445` | `bd19d1ee` |
| `rockchip-alsa-config.bb` | （本地无改动） | `1e0c4b53` |

**做法**：在 `meta-cam` 里写 bbappend，用 `externalsrc` 指到 SDK 本地：

```bitbake
# meta-cam/recipes-multimedia/rockchip-mpp/rockchip-mpp.bbappend
inherit externalsrc
EXTERNALSRC = "/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/external/mpp"
EXTERNALSRC_BUILD = "${EXTERNALSRC}"
SRCREV = ""
SRC_URI = ""
```

依次为 `librga`（`external/linux-rga`）、`rkaiq`（`external/camera_engine_rkaiq`）、`alsa-config`（`external/alsa-config`）建同样的 bbappend。

⚠️ **rkaiq 特别注意**：recipe 里有大段 `do_generate_toolchain_file:append` 的 sed hack（修 cmake 的 sysroot 问题），那些是给 GitHub 版本打的。用 SDK 本地源码后**可能不需要**，也可能**仍需要**——逐个验证，不要盲目删。

#### 3.2 验证 SoC 宏

buildroot 里 rockit 用 `-DRV1126B=TRUE`。检查 mpp 的 CMakeLists 是否支持 RV1126B：

```bash
cd /home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/external/mpp
grep -rn "RV1126B\|rv1126b\|RKPLATFORM" CMakeLists.txt | head -20
```

如果 mpp 不认 `-DRV1126B`，需要在 bbappend 的 `EXTRA_OECMAKE` 里补。

#### 3.3 新写 rockit recipe

参考 buildroot 的 `rockit.mk`（已读源码）：

```makefile
ROCKIT_SITE = $(TOPDIR)/../external/rockit
ROCKIT_DEPENDENCIES = rockchip-mpp rockchip-rga alsa-lib
ROCKIT_CONF_OPTS += -DRV1126B=TRUE
$(eval $(cmake-package))
```

翻译成 `meta-cam/recipes-multimedia/rockit/rockit.bb`：

```bitbake
SUMMARY = "Rockchip rockit multimedia API"
LICENSE = "Apache-2.0"
LIC_FILES_CHKSUM = "file://LICENSE;md5=..."

inherit cmake externalsrc

EXTERNALSRC = "/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/external/rockit"

DEPENDS = "rockchip-mpp rockchip-librga alsa-lib"

EXTRA_OECMAKE = "-DRV1126B=TRUE"
```

⚠️ `librockit.so` for rv1126b 是**预编译的**（`external/rockit/lib/arm/rv1126b/linux/librockit.so`），recipe 需要处理 install 规则。

#### 阶段 3 验收标准

```bash
bitbake rockchip-mpp rockchip-librga rockchip-rkaiq rockchip-alsa-config rockit
find tmp/deploy/ipk -name "*mpp*" -o -name "*rga*" -o -name "*rockit*"
```

板端验证库存在且有正确符号：

```bash
adb shell ls -l /usr/lib/librockchip_mpp* /usr/lib/librga* /usr/lib/librockit*
adb shell strings /usr/lib/librockchip_mpp.so.1 | grep -i "version" | head
```

---

### 阶段 4：通用依赖库

**目标**：把 `cam_app` 需要的通用库都装进 image。

#### 4.1 写 image recipe

`meta-cam/recipes-core/images/cam-image.bb`：

```bitbake
SUMMARY = "Smart Camera IPC image"
LICENSE = "MIT"

require recipes-core/images/core-image-minimal.bb

# ============ 保命项（第 10 章）============
# ⚠️ android-tools-conf-rockchip 提供 adbd.sh + android-gadget-setup
#    没有它 → adb 不可用（开发瘫痪）
IMAGE_INSTALL:append = " \
    android-tools \
    android-tools-conf-rockchip \
"

# ============ 应用依赖 ============
IMAGE_INSTALL:append = " \
    boost \
    boost-json \
    alsa-lib \
    alsa-utils \
    alsa-plugins \
    pulseaudio-server \
    libpulse \
    bzip2 \
    curl \
    libcurl \
    openssl \
    libcrypto \
    sqlite3 \
    mosquitto \
    mosquitto-clients \
    ffmpeg \
    libavformat \
    libavcodec \
    libavutil \
    rockchip-mpp \
    rockchip-librga \
    rockchip-rkaiq \
    rockchip-rkaiq-server \
    rockchip-rkaiq-iqfiles \
    rockchip-alsa-config \
    rkupdate \
    cam-app \
"

IMAGE_FSTYPES = "ext4"

# RV1126B 无 GPU，去掉这些（core-image-minimal 的 DISTRO_FEATURES 可能带进来）
IMAGE_INSTALL:remove = " mesa "
```

**注意**：具体包名需用 `oe-pkgdata-util` 查实，不要猜：

```bash
# 列出某个 recipe 产生的所有包名
oe-pkgdata-util list-pkgs -p boost
oe-pkgdata-util list-pkgs -p ffmpeg
oe-pkgdata-util list-pkgs -p pulseaudio

# 反查：某个文件属于哪个包
oe-pkgdata-util find-path '*/usr/lib/libboost_json*'
```

#### 4.2 FFmpeg 裁剪（对齐 buildroot 的裁剪配置）

buildroot 里你裁成（**踩过坑，必须照搬**）：

```conf
BR2_PACKAGE_FFMPEG_FFMPEG=n
BR2_PACKAGE_FFMPEG_MUXERS="mp4"
BR2_PACKAGE_FFMPEG_DEMUXERS="mov"          ← 不是 "mp4"！！
BR2_PACKAGE_FFMPEG_PROTOCOLS="file"        ← 必须含 file
BR2_PACKAGE_FFMPEG_BSFS="h264_mp4toannexb"
BR2_PACKAGE_FFMPEG_ENCODERS=""
BR2_PACKAGE_FFMPEG_DECODERS=""
BR2_PACKAGE_FFMPEG_FILTERS=""
BR2_PACKAGE_FFMPEG_PARSERS=""
BR2_PACKAGE_FFMPEG_SWSCALE=n
```

Yocto 里对应 `PACKAGECONFIG`。先看 recipe 支持哪些：

```bash
bitbake -e ffmpeg | grep -E "^PACKAGECONFIG="
```

写 `meta-cam/recipes-multimedia/ffmpeg/ffmpeg_%.bbappend`：

```bitbake
# 极简裁剪：只留 mp4 muxer + mov demuxer + file 协议 + h264_mp4toannexb
PACKAGECONFIG = " \
    ${@bb.utils.contains('LICENSE_FLAGS_ACCEPTED', 'commercial', 'gpl', '', d)} \
"

EXTRA_OECONF = " \
    --disable-everything \
    --enable-muxer=mp4 \
    --enable-demuxer=mov \
    --enable-protocol=file \
    --enable-bsf=h264_mp4toannexb \
    --disable-programs \
    --disable-doc \
"
```

⚠️ **FFmpeg 6.1.3 的 configure 选项名可能和 4.4 不同**，必须验证：

```bash
bitbake -c configure ffmpeg && grep -E "CONFIG_MP4_MUXER|CONFIG_MOV_DEMUXER|CONFIG_H264_MP4TOANNEXB_BSF" \
  tmp/work/*/ffmpeg/*/build/config.h
```

**验证方法（关键）**：编完后检查库里的能力，而不是相信配置：

```bash
adb shell ffmpeg -muxers 2>/dev/null | grep mp4     # 若装了 CLI
# 或用代码验证：avformat_alloc_output_context2 返回非 NULL
```

#### 4.3 API 兼容性验证（FFmpeg 4.4 → 6.1）

`cam_recorder.c` / `cam_playback.c` 用到的 API 清单：

| API | 4.4 → 6.1 变化 | 风险 |
|---|---|---|
| `avformat_alloc_output_context2` | 无变化 | 低 |
| `av_opt_set(priv_data, "movflags", "frag_keyframe+default_base_moof")` | 选项名无变化 | 低 |
| `av_interleaved_write_frame` | 无变化 | 低 |
| `avio_open` / `avio_closep` / `avio_tell` | 无变化 | 低 |
| `avformat_write_header` / `av_write_trailer` | 无变化 | 低 |
| `libavutil/opt.h` `libavutil/time.h` | 无变化 | 低 |

**但必须实测**，尤其：
1. **fragmented MP4 是否还按 IDR 切 fragment**（`frag_keyframe`）
2. **中断不写坏文件**的特性是否保持（这是你的核心特性）
3. `h264_mp4toannexb` BSF 是否可用（回放依赖）

验证命令（板端）：

```bash
# 录一段，中途 kill -9
adb shell kill -9 $(adb shell pidof cam_app)
# 拉回来 ffprobe
ffprobe -v error -show_format -show_streams camera_4k_record.mp4
# 期望：codec=h264, 3840x2160, duration 非 0，能解出帧
ffmpeg -v error -i camera_4k_record.mp4 -f null - && echo "DECODE OK"
```

---

### 阶段 5：cam_app recipe 化

**目标**：`cam_app` 从「手工拷进 fs-overlay」变成标准 recipe。

#### 5.1 准备源码

现状：`/home/oysh/smart-camera-platform`，用 CMake + 自定义 toolchain 文件（`backend/cmake/rv1126b.toolchain.cmake`）。

**Yocto 里必须去掉那个 toolchain 文件**（Yocto 自己提供 toolchain，再用会冲突）。

排查硬编码路径：

```bash
grep -rn "BR_SDK\|linux6.1_sdk\|CMAKE_SYSROOT\|TOOLCHAIN_PREFIX" \
  /home/oysh/smart-camera-platform/backend --include=CMakeLists.txt --include=*.cmake
```

`backend/cmake/rv1126b.toolchain.cmake` 里全是硬编码路径（已读），Yocto 下**不能传** `CMAKE_TOOLCHAIN_FILE`。

#### 5.2 写 recipe

`meta-cam/recipes-apps/cam-app/cam-app.bb`：

```bitbake
SUMMARY = "Smart Camera IPC application"
LICENSE = "CLOSED"
LIC_FILES_CHKSUM = ""

inherit cmake externalsrc

# 开发期：直接指工作目录
EXTERNALSRC = "/home/oysh/smart-camera-platform/backend"
EXTERNALSRC_BUILD = "${EXTERNALSRC}/build_yocto"

SRCREV = ""
SRC_URI = ""

DEPENDS = " \
    boost \
    alsa-lib \
    bzip2 \
    curl \
    openssl \
    ffmpeg \
    rockchip-mpp \
    rockchip-librga \
"

OECMAKE_SOURCEPATH = "${S}"
OECMAKE_BUILDDIR  = "${B}"

# 不要静态链（先动态，稳定后再考虑 -static）
EXTRA_OECMAKE = "-DCAM_STATIC_LINK=OFF -DCAM_BUILD_TESTS=OFF"

do_install:append() {
    install -d ${D}${sysconfdir}/init.d
    install -m 0755 ${S}/../files/S90camapp ${D}${sysconfdir}/init.d/S90camapp
}

FILES:${PN} = "${bindir}/cam_app ${sysconfdir}/init.d/S90camapp"
```

⚠️ `EXTERNALSRC` 用 `${S}/..` 时路径要小心。建议把自启动脚本放 `meta-cam/recipes-apps/cam-app/files/S90camapp`，用 `${WORKDIR}` 引用或 `FILESPATH`。

#### 5.3 CMakeLists 需要的适配

现有 `backend/src/*/CMakeLists.txt` 里用了大量：

```cmake
find_path(RGA_INC rga/RgaApi.h PATHS ${CMAKE_SYSROOT}/usr/include)
find_library(ALSA_LIB asound PATHS ${CMAKE_SYSROOT}/usr/lib)
```

Yocto 下 `CMAKE_SYSROOT` 由 OE 提供，**这些 `PATHS` 会失效或不必要**。但通常不影响（find_path 会在 sysroot 里找）。**先试，报错再改。**

**更规范的做法**（推荐逐步迁移）：在 recipe 里用 `DEPENDS` 声明，CMake 里靠 `find_package`/`pkg-config`。但**第一版不要大改**，先让它能编出来。

#### 5.4 RF 依赖检查（重要）

Yocto 有 `insane` 检查，会报 `QA Issue: not found in RDEPENDS`。如果 `cam_app` 动态链接了库但 recipe 没声明 `RDEPENDS`，会有 undeclared 依赖警告。

修正方法：

```bitbake
RDEPENDS:${PN} = " \
    boost-json \
    libasound \
    libbz2 \
    libcurl \
    libcrypto \
    libavformat \
    libavcodec \
    libavutil \
    rockchip-mpp \
    rockchip-librga \
"
```

包名用 `oe-pkgdata-util` 查实。

#### 阶段 5 验收标准

```bash
bitbake cam-app

# 检查编译产物
find tmp/work/rv1126b-alientek*/cam-app/*/build_yocto -name cam_app
readelf -d <出来的 cam_app> | grep NEEDED

# 检查 QA 警告
bitbake cam-app 2>&1 | grep -i "QA Issue\|WARNING"
```

**QA 检查不应有 `ERROR`**。WARNING 可逐个评估。

---

### 阶段 6：OTA 集成

**目标**：`rkupdate` recipe + 设备端 OTA 模块打包。

#### 6.1 rkupdate recipe

buildroot 的 `rkupdate.mk`（已读）：

```makefile
RKUPDATE_SITE = $(TOPDIR)/../external/rkupdate
RKUPDATE_CFLAGS = $(TARGET_CFLAGS) -fPIC -lpthread -luuid
RKUPDATE_DEPENDENCIES = libpthread-stubs util-linux
RKUPDATE_BUILD_CMDS: $(MAKE) -C $(@D) CXX="$(TARGET_CXX)" CFLAGS="..."
RKUPDATE_INSTALL_TARGET_CMDS: install -D -m 755 $(@D)/rkupdate $(TARGET_DIR)/usr/bin/
```

翻译成 `meta-cam/recipes-support/rkupdate/rkupdate.bb`：

```bitbake
SUMMARY = "Rockchip update engine (updateEngine)"
LICENSE = "Apache-2.0"
LIC_FILES_CHKSUM = "file://LICENSE;md5=..."

inherit externalsrc

EXTERNALSRC = "/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/external/rkupdate"

SRCREV = ""
SRC_URI = ""

DEPENDS = "util-linux"
RDEPENDS:${PN} = "util-linux-uuidgen bash"

EXTRA_OEMAKE = "CXX='${CXX}' CFLAGS='${CFLAGS} -fPIC -lpthread -luuid'"

do_compile() {
    oe_runmake -C ${S}
}

do_install() {
    install -d ${D}${bindir}
    install -m 0755 ${S}/rkupdate ${D}${bindir}/
}
```

⚠️ `libpthread-stubs` 在 Yocto 里可能不存在（glibc 2.34+ 已并入 libc）。查：

```bash
find yocto/poky yocto/meta-openembedded -name "libpthread-stubs*" -not -path "*/.git/*"
```

若没有，直接从 `DEPENDS` 去掉（现代 glibc 不需要）。

#### 6.2 OTA 签名（原厂 ARM Trusted Firmware 签名）

`CONFIG_USE_SIGNATURE_FW` 相关。buildroot 里是 `BR2_PACKAGE_RKUPDATE_SINGNATURE_FW`。若启用，需要签名工具（`rk_sign_tool`）。

```bash
cd /home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk
find . -name "rk_sign_tool*" -o -name "*sign*" -maxdepth 4 2>/dev/null | head
```

**建议：阶段 6 先不启用固件签名**（你的自定义 OTA 已经做了 MD5 + 自己的 RSA 签名，见 `ota_verify.c`）。

#### 6.3 PC 端工具（不移植进 image）

这些**留在开发机**，不进 rootfs：

| 工具 | 位置 | 用途 |
|---|---|---|
| `build_ota_pkg.py` | `backend/tools/` | 打 OTA 包 |
| `build_ota_diff.py` | `backend/tools/` | 打差分包 |
| `ota_server/server.py` | `backend/tools/ota_server/` | 测试服务端 |
| `format_c.py` | `backend/tools/` | 代码格式化 |

但**要保证它们在新流程下仍能用**（它们读的是 `update.img` 或分区镜像）：

```bash
cd /home/oysh/smart-camera-platform/backend/tools
python3 build_ota_pkg.py --help
```

若路径硬编码了 buildroot 产物，需改成参数化。

#### 阶段 6 验收标准

```bash
bitbake rkupdate cam-app
adb shell which rkupdate
adb shell rkupdate --help 2>&1 | head

# 端到端：打一个 OTA 包，走一遍完整流程
# （用现有 ota_main 的 diff/full 子命令验证）
```

⚠️ **纪律**（来自你的记忆）：用 `ota_main diff <server>`（安全，不 reboot），**禁用无参 smart**（会回落全量 + reboot 写坏系统）。危险操作前 `dd` 备份活动槽。

---

### 阶段 7：服务化 + 看门狗 + 产品化

**目标**：开机自启动、看门狗恢复、单实例、日志。

#### 7.1 init 脚本

现有 `S90camapp`（已读源码，75 行）做了 4 件事：
1. 修 `/dev/video-camera0` 软链接（定位 `rkisp-vir0` 的 mainpath，**防空摄像头**）
2. 清残留实例 + 清锁文件
3. 等设备节点
4. `nohup` 后台启动

这个脚本**可以原样复用**（若阶段 1 选了 busybox/sysvinit），但路径要改成 Yocto 布局。

**若用 systemd**（poky 默认），需写 `cam-app.service`：

```ini
[Unit]
Description=Smart Camera IPC Application
After=network.target

[Service]
Type=simple
ExecStartPre=/usr/bin/fix-video-link.sh
ExecStart=/usr/bin/cam_app
Restart=on-failure
RestartSec=3

[Install]
WantedBy=multi-user.target
```

**推荐：沿用 sysvinit + busybox**，因为：
- 现有脚本可直接复用（省事）
- 启动更快（嵌入式）
- 你的 `rkaiq_daemons.sh`、`S50pulseaudio` 等都是 sysvinit 风格

#### 7.2 看门狗

你的 `cam_watchdog.c` 用 `linux/watchdog.h`（已确认 include）。需要：
1. 内核开 `CONFIG_WATCHDOG`
2. 恢复 `cam_watchdog_start()` 调用（现在 `main.c` 里注释掉了）
3. 确认 WDT 设备节点（`/dev/watchdog` 或 `/dev/watchdog0`）

验证：

```bash
adb shell ls -l /dev/watchdog*
adb shell cat /proc/devices | grep -i watchdog
```

⚠️ **危险**：看门狗开启后，`kill -9 cam_app` 会在 15s 后复位整板。测试时用 `SIGTERM` 优雅退出。

#### 7.3 日志

现有 `cam_log.c` 用 stdout + `stdbuf -oL`（踩过缓冲坑）。产品化建议：
- 落 `/var/log/` 或用 `syslog`
- 加 rotation（你已有 rotate 逻辑，注意 `double-close` bug 已修）

#### 阶段 7 验收标准

```bash
adb shell reboot      # 重启
sleep 45
adb shell pidof cam_app                # 应有一个 PID
adb shell ls -l /dev/video-camera0     # 应指向 rkisp-vir0 的 mainpath
ffprobe rtsp://192.168.0.158:554/cam/main    # 应能拉到流
```

---

### 阶段 8：打包烧写验收

**目标**：完整 `update.img` 生成 + 刷机 + 全功能回归。

#### 8.1 打包路线决策

回到阶段 2.4 的两条路：

- **路线 1（推荐）**：Yocto 产 `rootfs.ext4` + `boot.img`，SDK 的 `build.sh firmware` 打包
- **路线 2**：Yocto 全接管 `firmwareMerger`

**路线 1 的具体操作**：

```bash
cd /home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk

# 1. Yocto 编镜像
cd yocto && source oe-init-build-env build && bitbake cam-image && cd ..

# 2. 替换 SDK rockdev 产物
cp yocto/build/tmp/deploy/images/rv1126b-alientek/cam-image-*.rootfs.ext4 rockdev/rootfs.ext4
cp yocto/build/tmp/deploy/images/rv1126b-alientek/boot.img rockdev/boot.img

# 3. 打包
./build.sh firmware

# 4. 检查体积（<64M 目标）
ls -lh rockdev/update.img
```

**自动化**：写一个 `tools/build_image.sh` 把上面串起来，避免手抖。

#### 8.2 全功能回归清单

刷机后逐项验证（**这是项目真正的验收**）：

| # | 功能 | 验证命令 | 期望 |
|---|---|---|---|
| 1 | 系统启动 | `adb shell uname -a` | aarch64, 6.1.141 |
| 2 | 网络 | `adb shell ifconfig eth0` | 192.168.0.158 |
| 3 | 视频采集 | ffprobe RTSP | 4K@30 H.264 |
| 4 | 音频采集 | `arecord` + PC 分析 | 双声道有信号（非噪声） |
| 5 | RTSP 直播 | `ffplay -rtsp_transport tcp rtsp://.../cam/main` | 画面正常 |
| 6 | RTSP 回放 | `ffplay rtsp://.../cam/playback` + PLAY Range | 历史录像可播 |
| 7 | 本地录像 | 检查 SD 卡 | 切片 + 配额循环 |
| 8 | 预录事件 | 触发移动侦测 | EVT_ 文件生成 |
| 9 | ONVIF 发现 | Windows ODM | 自动发现 |
| 10 | ONVIF 拉流 | ODM 播放 | 4K 画面 |
| 11 | OTA 全量 | `ota_main` 全量 | 写槽成功 |
| 12 | OTA 差分 | `ota_main diff` | 省 80%+ 流量 |
| 13 | A/B 切换 | 切槽 + 重启 | 启动新槽 |
| 14 | 看门狗 | `kill -9` cam_app | 15s 后复位 |
| 15 | 自启动 | reboot | cam_app 自动跑 |

---

## 5. 必要性白名单（Necessity Whitelist）⭐

> **核心原则：只编绝对需要的组件进镜像。**
>
> **判据是「必要性」（语义，稳定），不是「体积」（代理指标，脆弱）。** 盯体积容易走到"乱删"。

### 5.1 三问判据

一个包要进镜像，必须通过其中一问：

| # | 判据 | 例子 |
|---|---|---|
| 1️⃣ | **不为它就开不了机** | busybox、initscripts、e2fsprogs |
| 2️⃣ | **核心功能要用** | mpp（编码）、rkaiq（出图）、ffmpeg（录像）、alsa（音频） |
| 3️⃣ | **保命用的** | android-tools（adb，丢了开发瘫痪）、FIQ 串口 |

**三问都不过 → 一律不进。** 不需要论证"它可能有用"。

### 5.2 为什么 Yocto 能做到（vs buildroot 的痛）

| | buildroot | Yocto |
|---|---|---|
| **模型** | 先全装，再**删** | **不加就不存在** |
| **裁剪动作** | `post-build.sh` 手动 `rm` | 改 `IMAGE_INSTALL` 白名单 |
| **依赖处理** | 你负责猜会不会删坏 | 构建期自动解析 |
| **删错后果** | 运行时炸（音频没了） | **构建时失败** |
| **残留问题** | ⚠️ 源文件删了 target 还留着 | 从干净 rootfs 组装，**无残留** |
| **缓存僵死** | ⚠️ `.stamp_target_installed` 导致库不重装 | sstate 内容寻址，改配置自动重编 |

**你当时痛苦的根因**：buildroot 是「装完再收拾」，删谁都是猜。
**Yocto 是「一开始就不让它进来」** —— 不可能越裁越乱，因为没有可乱的状态。

### 5.3 工具链（由粗到细）

| 层级 | 手段 | 效果 |
|---|---|---|
| **全局特性** | `DISTRO_FEATURES:remove` | 一刀切掉 x11/wayland/bluetooth/nfc → 连带消失几万文件 |
| **镜像内容** | `IMAGE_INSTALL` 白名单 | 只列你要的包 |
| **弱依赖** | `NO_RECOMMENDATIONS = "1"` | 砍掉 `RRECOMMENDS` 拖进来的"顺手包"（**体积失控常见元凶**） |
| **硬排除** | `PACKAGE_EXCLUDE = "..."` | **被依赖则构建失败** ← 安全网 |
| **单包功能** | `PACKAGECONFIG` | 编译期就不编不需要的（如 ffmpeg 只留 mp4 muxer） |
| **内核模块** | `kernel-module-*` 逐项 | 不装整个 `kernel-modules` |
| **完全不看** | `BBMASK` | 某些 recipe 连解析都跳过 |

**`PACKAGE_EXCLUDE` 是关键** —— 反向暴露依赖：

```conf
PACKAGE_EXCLUDE = "python3 perl perl-modules qtbase samba nginx"
```

若谁依赖它 → **构建时直接报错告诉你**，而不是装进去或运行时崩溃。

### 5.4 清单

**✅ 通过（必需）**

| 层 | 组件 | 判据 |
|---|---|---|
| init/shell | busybox、initscripts | 1️⃣ |
| 文件系统 | e2fsprogs、util-linux | 1️⃣ |
| 网络 | 内核内置 eth 驱动 + dhcpcd/udhcpc | 2️⃣ |
| 视频编码 | `rockchip-mpp` | 2️⃣ |
| 2D/旋转 | `rockchip-librga` | 2️⃣ |
| ISP + 3A | `rockchip-rkaiq` + `-server` + `-iqfiles` | 2️⃣ |
| 音频 | `alsa-lib`、`alsa-plugins`、`rockchip-alsa-config` | 2️⃣ |
| 录像 | ffmpeg（**极简裁**） | 2️⃣ |
| 应用 | `cam-app` + boost(json/system) + libcurl + openssl + bzip2 | 2️⃣ |
| OTA | `rkupdate` | 2️⃣ |
| **保命** | `android-tools` + `android-tools-conf-rockchip` | 3️⃣ |

**❓ 待定**

| 组件 | 问题 | 待定于 |
|---|---|---|
| **pulseaudio** | 出厂音频用它，但 `cam_audio.c` 走**裸 ALSA**（`snd_pcm_readi`）→ **app 本身不需要**。留否取决于是否还要出厂那套 | 阶段 4 |
| **kernel-modules** | 不能装全部（`MACHINE_EXTRA_RRECOMMENDS` 会拖进来）。要逐项列，具体哪几个待定 | 阶段 3 |
| **dropbear/ssh** | 有 adb 了，还需要吗？ | 阶段 4 |

**✅ 已确认不需要**

| 组件 | 原因 |
|---|---|
| `gsoap`（meta-oe 包） | ONVIF 用 vendored 源码自编，不需要 |

**❌ 明确排除（三问全不过）**

```
python3 (107M)   perl5 (39M)    qt5 (21M+)      samba (17M)
dri/OSMesa (23M) ← OpenGL/3D，RV1126B 无 GPU
gstreamer        ← 除非要用
x11  wayland  weston   ← 无显示输出
bluetooth  nfc  3g  pcmcia   ← 硬件都没有
rknn*            ← NPU 不用
rockchip-test  lvgl_demo     ← 厂商 demo
nginx  chromium  nodejs      ← 无关
```

> **注意**：这些**大部分不在 `core-image-minimal` 里**，是被 poky 默认 `DISTRO_FEATURES` 拉进来的。
> 所以第一步改 `DISTRO_FEATURES:remove` 就能让它们**根本不出现**。

### 5.4b 内核侧可裁剪项（实测，IPC 无屏）

**背景**：板子不接显示屏，但下面这些**仍在编译**（已用 defconfig 实测）：

```conf
CONFIG_DRM=y
CONFIG_DRM_ROCKCHIP=y
CONFIG_ROCKCHIP_DW_MIPI_DSI=y            ← MIPI DSI 显示控制器
CONFIG_ROCKCHIP_DW_DP=y                  ← DisplayPort
CONFIG_ROCKCHIP_DW_HDCP2=y               ← HDCP 内容保护
CONFIG_BACKLIGHT_CLASS_DEVICE=y
CONFIG_BACKLIGHT_PWM=y                   ← 背光
CONFIG_ROCKCHIP_SERDES_DRM_PANEL=y
```

> ⚠️ 已确认这些**不是**默认关闭的：
> `DRM_DW_HDMI` / `DRM_PANEL_SIMPLE` / `FB` 确实是 `is not set`，
> 但 **MIPI DSI / DP / HDCP2 / 背光 是开着的** → 真实可裁剪。

**处理时机与方式**：

| 时机 | 动作 |
|---|---|
| 阶段 2 | **先不动** —— 优先把「Yocto 能启动」验证掉，变量最少 |
| 阶段 3/4 | 写成 `.cfg` fragment 关闭，**必须有基线可回退** |

**为什么必须延后**：同时改 DTS + defconfig，一旦启动失败无法判断是哪个引起的。
（buildroot 时期的教训：一次改太多，定位成本极高）

**fragment 草稿**（`meta-cam/recipes-kernel/linux/files/no-display.cfg`）：

```conf
# IPC 产品无本地显示输出，关闭整个 DRM 显示子系统
# CONFIG_ROCKCHIP_DW_MIPI_DSI is not set
# CONFIG_ROCKCHIP_DW_DP is not set
# CONFIG_ROCKCHIP_DW_HDCP2 is not set
# CONFIG_ROCKCHIP_SERDES_DRM_PANEL is not set
# CONFIG_BACKLIGHT_CLASS_DEVICE is not set
# CONFIG_BACKLIGHT_PWM is not set
```

⚠️ **验证方法**（改完必做）：

```bash
bitbake virtual/kernel
grep -E "DW_MIPI_DSI|DW_DP|BACKLIGHT" tmp/work/*/linux-rockchip/*/build/.config
bitbake -c diffconfig virtual/kernel     # 确认只多了你预期的差异
```

**另有一个 SDK bug 可顺手修**：

```
Makefile:394   rv1126b-alientek-mipinodisplay.dtb     ← 注册名
实际文件        rv1126b-alientek-nodisplay.dts        ← 文件名
```

名字不匹配 → `nodisplay`（真正的无屏 DTS）**目前编不出来**。
修好后可用它替代当前方案（DTS 层面彻底去掉显示节点）。属**低优先级**——因为驱动是否编译由 defconfig 决定，DTS 只管运行时是否 probe。

### 5.5 工作流：从 minimal 长出来

```bash
# 起点：绝对下限
bitbake core-image-minimal

# 记录基线包清单
cat buildhistory/images/.../files-in-image.txt | wc -l

# 加一个功能，看 diff
bitbake cam-image
buildhistory-diff      # 只应看到你刚加的那几个包
```

**每次 `buildhistory-diff` 只应出现预期的新增包。** 出现意外包 = 有东西通过 `RRECOMMENDS` 或依赖链拖进来了 → 追查。

**这个工作流本身就是持续验证「只编必要组件」的手段。**

### 5.6 反查工具（不靠人肉读 rootfs）

```bash
# 反查：某文件属于哪个包
oe-pkgdata-util find-path '*/usr/lib/libfoo*'

# 查某 recipe 产生的所有包
oe-pkgdata-util list-pkgs -p rkaiq

# 追踪依赖链
bitbake -g cam-app && grep -E '^"' pn-depends.dot | head -30
```

> **方法论转变**：buildroot 时代必须人肉预读 rootfs（因为构建系统不告诉你）；
> Yocto 里构建系统会告诉你 → 正确姿势是**立规矩 + 让它报错**。

### 5.7 不裁源码树

> **原则：裁配置（defconfig / IMAGE_INSTALL），不裁源码。**

实测对比：

```
kernel-6.1/sound/soc/codecs/*.c   390 个源文件
defconfig 启用                     23 个
真正被硬件用到                      1 个（ES8389）
编译产物 boot.img                  ≈13M
```

**源码树 1.8G，编译出来的内核才十几 M。** 源码在不在 ≠ 编不编进去。

**不要裁 kernel 源码树的理由**：
1. 裁剪源码 = 改上游 → SDK 升级要重裁，维护成本 >> 省的磁盘
2. **可能裁掉隐藏依赖** —— Kconfig 的 `select`/`depends on` 链路复杂
3. 磁盘有 178G，1.8G 不是问题

**唯一值得裁的**：`camera_engine_rkaiq` 的 `iqfiles`（各 sensor 标定 JSON）+ `algos` 预编译库，塞了所有 sensor，你只用 1 个 → 阶段 3 处理。

---

## 6. 风险登记簿

| # | 风险 | 影响 | 对策 | 阶段 |
|---|---|---|---|---|
| R1 | ~~磁盘只剩 67G~~ | ✅ 已解决（扩至 300G，余 178G） | — | 0 |
| R2 | **meta-rockchip 无 rv1126b** | 需从零写 machine | 对照 `rk3562.inc` 仿写 | 0 |
| R3 | **kernel recipe 指向的 GitHub 无 rv1126b dts** | 内核编不出 | 用 `externalsrc` 指 SDK 本地 | 2 |
| R4 | **rkbin 版本可能太老**（缺 rv1126b bin） | uboot 编不出/起不来 | 覆盖 `rk-binary-native` 为本地 `rkbin/` | 2 |
| R5 | **`<dts>.img` make 目标依赖** | 内核 image 类型错 | 先验证 `arch/arm64/Makefile` 有该目标 | 2 |
| R6 | **FFmpeg 4.4 → 6.1** | 录像/回放行为变化 | 逐项实测（fragmented MP4 是重点） | 4 |
| R7 | **`build.sh firmware` 重置分区配置** | 固件超 64M | 分区表以 `parameter.txt` 为准，每次验证 | 2/8 |
| R8 | **init 系统不一致** | 启动脚本失效 | ✅ poky 默认即 sysvinit，无需配置 | 1 |
| R9 | **`externalsrc` 与 SRCREV 冲突** | 解析报错 | bbappend 里清空 `SRCREV`/`SRC_URI` | 2 |
| R10 | **rkaiq recipe 的 sed hack 是为 GitHub 版写的** | 编译失败或产生错误补丁 | 用本地源码后逐个验证是否还需要 | 3 |
| R11 | **配方 QA issue**（undeclared RDEPENDS） | 运行时缺库 | `oe-pkgdata-util` 查实包名，补全 `RDEPENDS` | 5 |
| R12 | **看门狗误复位** | 开发期频繁重启 | 测试期注释 `cam_watchdog_start()`，停用 `kill -9` | 7 |
| **R13** | 🔴 **默认 `KBUILD_DEFCONFIG=rockchip_linux_defconfig` 缺 `ES8389`/`IMX335`** | **音频+摄像头全废** | 显式 `KBUILD_DEFCONFIG = "alientek_rv1126b_defconfig"`（见 4.2.2） | 2 |
| **R14** | 🔴 **`USB_DEBUGGING_ENABLED` 未设 → `adbd.sh` 直接 exit 0** | **adb 不可用，开发瘫痪** | `local.conf` 设 `USB_DEBUGGING_ENABLED = "1"` | 1 |
| **R15** | 🔴 **`board.c` 重写 bootargs 时冲掉 `console=ttyFIQ0`** | **串口失联** | A/B patch 里显式保留 `console=`（见 8.2） | 2 |
| **R16** | **`create-spdx` 默认开启**（`poky.conf:81`） | 每包生成 SPDX，费时费空间 | `INHERIT:remove = "create-spdx"` | 1 |
| **R17** | **`KERNEL_EXTRA_FEATURES` 注入 `debug-kernel.scc`** | **静默修改内核配置** | `KERNEL_EXTRA_FEATURES:remove` | 2 |
| **R18** | **`kernel-modules` 被机械注入**（`MACHINE_EXTRA_RRECOMMENDS`） | rootfs 体积膨胀 | 按需替换为具体模块名 | 4 |
| **R19** | **`RRECOMMENDS` 拖入意外包** | 违背必要性原则 | `NO_RECOMMENDATIONS = "1"` + `buildhistory-diff` 审计 | 4 |
| **R20** | 🔴 **`KERNEL_DEVICETREE` 写成不存在的 dtb**（如 `rv1126b-alientek.dtb`） | **内核 make 直接失败** | 必须用 Makefile 已注册的 dtb；选 `-mipi720x1280-ipc`（见 4.0 节） | 0 |
| **R21** | **显示驱动仍在编译**（MIPI DSI/DP/背光）—— IPC 无屏 | 内核体积虚增 | 阶段 3/4 写 `.cfg` fragment 关；**不可与 DTS 同改** | 3 |
| **R22** | **SDK 的 DTS 名笔误**（Makefile `mipinodisplay` vs 文件 `nodisplay`） | 真正无屏 DTS 不可用 | 低优先级；修 Makefile 即可（阶段 3.12） | 3 |

---

## 7. TodoList

> 详细操作见各阶段章节。做完一项改 `[x]`；卡住就在该项后加 `⚠️ 问题：...`

### 阶段 0：建项目目录 + 环境骨架

**0A. 建目录（详见 3.2）**
- [ ] **0A.1** 建骨架 `mkdir -p $PROJ/{layers,sources,app,device,docs,tools,scripts,patches-local,build/conf}`
- [ ] **0A.2** 🔴 **导出 6 个 patch** 到 `patches-local/`（**不能跳**，否则改动变基线）
- [ ] **0A.3** `git clone` u-boot / kernel / rkbin（从 `.repo/projects/`）
- [ ] **0A.4** 🔴 **`git apply` 6 个 patch**，验证 `diff --stat` = **213 / 125 行**
- [ ] **0A.5** `git clone` Yocto 树（poky / meta-openembedded / meta-rockchip）
- [ ] **0A.6** 重建 5 个顶层软链接（bitbake / oe-init-build-env / scripts / meta-poky / .templateconf）
- [ ] **0A.7** 拷私有库（mpp / linux-rga / alsa-config / rkupdate / camera_engine_rkaiq）
- [ ] **0A.8** 清理 repo 断链 `.git`（`find ... -type l -name ".git" -delete`）
- [ ] **0A.9** 精简拷 `device/rockchip/.chips/rv1126b/`（仅 .its + parameter.txt + defconfig）
- [ ] **0A.10** 移入 `app/`（原 backend）+ `docs/` + PC 工具（🔴 **排除 316M `ota_server/versions/`**）
- [ ] **0A.11** 清理 `app/` 垃圾（build/ / frame0*.yuv / out.h264 / hello）
- [ ] **0A.12** 🔴 建 `.gitignore`（**在 `git add` 之前**）后 `git init`
- [ ] **0A.13** 验收：`find $PROJ -xtype l` 无断链；`du -sh $PROJ` ≈3.4G

**0B. Yocto 环境**
- [ ] **0B.1** `source oe-init-build-env ../build` 成功，`bitbake --version` 有输出
- [ ] **0B.2** 从模板创建 `build/conf/local.conf`（`MACHINE` / 并行度 / `rm_work`）
- [ ] **0B.3** 🔴 `DISTRO_FEATURES:remove` 瘦身（27 → 8 项，含 `wifi`）
- [ ] **0B.4** 🔴 `USB_DEBUGGING_ENABLED = "1"`（**不设 = adb 不可用**，R14）
- [ ] **0B.5** `INHERIT:remove = "create-spdx"`（R16）
- [ ] **0B.6** 🔴 **`NO_RECOMMENDATIONS = "1"`**（必要性原则，R19）
- [ ] **0B.7** `INHERIT += "buildhistory"` + `BUILDHISTORY_COMMIT = "0"`（审计用）
- [ ] **0B.8** `bblayers.conf` 收窄（移除 chromium/clang/lts-mixins，加入 `meta-cam`）
- [ ] **0B.9** 创建 `meta-cam/conf/layer.conf`（`LAYERSERIES_COMPAT_cam = "scarthgap"`）
- [ ] **0B.10** 写 `include/rv1126b.inc`（cortexa53，**不要 mali**）
- [ ] **0B.11** 写 `rv1126b-alientek.conf`
- [ ] **0B.12** 确认 `RK_ISP_VERSION` 正确值（查 rkaiq 源码）
- [ ] **0B.13** 确认 `SERIAL_CONSOLES`（默认已是 `1500000;ttyFIQ0`）
- [ ] **0B.14** 验收：`bitbake -p` 无报错；`bitbake -e | grep ^DISTRO_FEATURES=` 只剩 8 项
- [ ] **0B.15** 验证 init 系统 = sysvinit（poky 默认即是，无需配置）

### 阶段 1：core-image-minimal 启动跑通 ⭐

- [ ] **1.1** `bitbake core-image-minimal` 成功（首次 30min~2h）
- [ ] **1.2** 确认 `IMAGE_FSTYPES` 与 SDK 对齐（ext4 vs squashfs）
- [ ] **1.3** 监控磁盘，确认没爆
- [ ] **1.4** 用 SDK `build.sh firmware` 打包（boot.img 用 SDK 的，rootfs 用 Yocto 的）
- [ ] **1.5** 刷机 + 串口确认进 shell
- [ ] **1.6** `cat /etc/os-release` 显示 Yocto
- [ ] **1.7** 🔴 **串口验证**：串口有完整启动日志（不卡 uboot）
- [ ] **1.8** 🔴 **adb 验证**：`adb devices` 能看到设备
- [ ] **1.9** 若失败：用 SDK 原 rootfs 做对照，二分定位

### 阶段 2：内核 / U-Boot 本地化 + A/B 分区

- [ ] **2.1** 验证内核 Makefile 有 `<dts>.img` 目标（R5）
- [ ] **2.2** 🔴 `KBUILD_DEFCONFIG = "alientek_rv1126b_defconfig"`（R13：默认那份缺 `ES8389`/`IMX335`，音频+摄像头全废）
- [ ] **2.3** 🔴 `KERNEL_EXTRA_FEATURES:remove = "features/debug/debug-kernel.scc"`（R17）
- [ ] **2.4** 写 `linux-rockchip_6.1.bbappend`（`externalsrc` + 清 `SRCREV`）
- [ ] **2.5** `bitbake virtual/kernel` 成功，产出 `rv1126b-alientek.dtb`
- [ ] **2.6** 🔴 验证 `.config` 含 `CONFIG_SND_SOC_ES8389=y` + `CONFIG_VIDEO_IMX335=y`
- [ ] **2.7** 🔴 验证保命项：`CONFIG_FIQ_DEBUGGER=y` + `CONFIG_USB_CONFIGFS_F_FS=y`
- [ ] **2.8** `bitbake -c diffconfig virtual/kernel` 输出接近空（R17 生效）
- [ ] **2.9** 写 `u-boot-rockchip.bbappend`（`externalsrc`）
- [ ] **2.10** 🔴 **检查 `board.c` 重写 bootargs 时保留 `console=ttyFIQ0`**（R15）
- [ ] **2.11** 处理 rkbin（R4）：覆盖 `rk-binary-native` 为本地 `rkbin/`，确认含 rv1126b bin
- [ ] **2.12** `bitbake virtual/bootloader` 成功
- [ ] **2.13** 写 `meta-cam/wic/rv1126b-abdisk.wks.in`（A/B 9 分区）
- [ ] **2.14** 启动后 `cat /proc/cmdline` 有 `root=PARTLABEL=rootfs_X`
- [ ] **2.15** 🔴 `cat /proc/cmdline` 同时含 `console=ttyFIQ0`
- [ ] **2.16** 切槽测试：写 misc → 重启 → 从另一个槽启动

### 阶段 3：Rockchip 私有库 recipe 本地化

- [ ] **3.1** `rockchip-mpp` bbappend（externalsrc → `sources/mpp`）
- [ ] **3.2** `librga` bbappend（→ `sources/linux-rga`）
- [ ] **3.3** `rkaiq` bbappend（→ `sources/camera_engine_rkaiq`），**逐个验证 sed hack 是否还需要（R10）**
- [ ] **3.4** `alsa-config` bbappend
- [ ] **3.5** 检查 mpp 是否认 `-DRV1126B`，不行则补 `EXTRA_OECMAKE`
- [ ] **3.6** 新写 `rockit.bb`（**仅当走 VQE 路线**）
- [ ] **3.7** `bitbake rockchip-mpp rockchip-librga rockchip-rkaiq` 全成功
- [ ] **3.8** 板端 `ls -l /usr/lib/librockchip_mpp* librga*` 存在
- [ ] **3.9** 确定 `kernel-module-*` 清单（R18，**不用整个 `kernel-modules`**）
- [ ] **3.10** 评估裁 `rkaiq` 的 `iqfiles`（只留用到的 sensor）
- [ ] **3.11** 🔴 **裁剪无用的显示驱动**（IPC 无屏，实测仍在编译）
      `CONFIG_ROCKCHIP_DW_MIPI_DSI` / `CONFIG_ROCKCHIP_DW_DP` / `CONFIG_ROCKCHIP_DW_HDCP2`
      / `CONFIG_BACKLIGHT_CLASS_DEVICE` / `CONFIG_BACKLIGHT_PWM` / `CONFIG_ROCKCHIP_SERDES_DRM_PANEL`
      → 写成 `.cfg` fragment；**改完必须对比 `.config` 与 `diffconfig` 验证**
- [ ] **3.12** （可选）修 SDK 的 DTS 名笔误：Makefile 的 `mipinodisplay` → `nodisplay`
      修好后可用真正的无屏 DTS（当前不可用）

### 阶段 4：通用依赖库 + 必要性白名单 ⭐

- [ ] **4.1** `oe-pkgdata-util list-pkgs` 查实 boost/ffmpeg/alsa 的包名
- [ ] **4.2** 写 `cam-image.bb`，`IMAGE_INSTALL` 白名单（**逐项过三问，见第 5 章**）
- [ ] **4.3** 🔴 **加入 `android-tools` + `android-tools-conf-rockchip`**（adb 保命）
- [ ] **4.4** `PACKAGECONFIG` 裁剪 ffmpeg（muxer=mp4, demuxer=**mov**, proto=file, bsf=h264_mp4toannexb）
- [ ] **4.5** 验证 ffmpeg 6.1 configure 选项名与 4.4 的差异（R6）
- [ ] **4.6** 设置 `PACKAGE_EXCLUDE`（硬排除 + 构建报错安全网）
- [ ] **4.7** 定 `pulseaudio` 去留（裸 ALSA 已够？）
- [ ] **4.8** 定 `dropbear/ssh` 去留（有 adb 了）
- [ ] **4.9** `bitbake cam-image` 成功
- [ ] **4.10** 🔴 验证 rootfs 有 `/var/usb-debugging-enabled` + `/etc/init.d/adbd.sh`
- [ ] **4.11** 板端验证：录制 + `kill -9` + ffprobe 能解（fragmented MP4 特性保持）

### 🔍 审计（阶段 4 完成后做一次完整审计）

- [ ] **A1** `bitbake -e` 快照 diff，确认差异 == 保命项清单（第 10.4 节 6 项）
- [ ] **A2** `bitbake -c diffconfig virtual/kernel` 输出接近空
- [ ] **A3** `buildhistory-diff` 无意外包（**R19 验证**）
- [ ] **A4** `cat buildhistory/.../cam-image/files-in-image.txt` 无 x11/wayland/opengl/bluetooth/python3/perl/qt
- [ ] **A5** 与出厂 rootfs `/home/oysh/rootfs_analyze/usr/bin` diff，差异可解释
- [ ] **A6** `bitbake -g cam-image && wc -l pn-buildlist` 规模合理

### 阶段 5：cam_app recipe 化

- [ ] **5.1** 排查并去掉 `rv1126b.toolchain.cmake` 的硬编码路径引用
- [ ] **5.2** 写 `cam-app.bb`（cmake + externalsrc，`CAM_STATIC_LINK=OFF`）
- [ ] **5.3** `bitbake cam-app` 编译成功
- [ ] **5.4** `readelf -d` 的 NEEDED 与 recipe `DEPENDS` 一致
- [ ] **5.5** 补全 `RDEPENDS`，消除 QA undeclared 警告（R11）
- [ ] **5.6** 把 `S90camapp` 放进 recipe `files/`，随 image 安装

### 阶段 6：OTA 集成

- [ ] **6.1** 查 `libpthread-stubs` 在 Yocto 里是否存在，不存在则从 DEPENDS 去掉
- [ ] **6.2** 写 `rkupdate.bb`（Makefile 工程 + externalsrc）
- [ ] **6.3** 决定是否启用固件签名（**建议先不启用**，已有自研 OTA 签名）
- [ ] **6.4** `bitbake rkupdate` 成功，板端 `rkupdate --help` 有输出
- [ ] **6.5** 验证 PC 端 `build_ota_pkg.py` / `build_ota_diff.py` 在新流程下仍可用
- [ ] **6.6** 端到端：全量 OTA 写槽成功
- [ ] **6.7** 端到端：差分 OTA（`ota_main diff`）成功，省流量 >80%
- [ ] **6.8** 验证 `ota_main switchslot` 切槽 + 重启生效

### 阶段 7：服务化 + 看门狗 + 产品化

- [ ] **7.1** 适配 `S90camapp` 到 Yocto 路径
- [ ] **7.2** 确认 `rkisp-vir0` 软链接修复逻辑在新 rootfs 下有效
- [ ] **7.3** 确认内核 `CONFIG_WATCHDOG` 已开，`/dev/watchdog` 存在
- [ ] **7.4** 恢复 `cam_watchdog_start()` 调用（**测试期先注释**）
- [ ] **7.5** 日志落盘 + rotation（注意已修的 `double-close` bug）
- [ ] **7.6** 单实例锁 `/tmp/cam_app.lock` 生效
- [ ] **7.7** reboot 后 cam_app 自动运行

### 阶段 8：打包烧写验收

- [ ] **8.1** 写 `scripts/build-image.sh` 自动化（Yocto 编 → 拷 rockdev → `build.sh firmware`）
- [ ] **8.2** `./build.sh firmware` 生成 `update.img`
- [ ] **8.3** `./rkflash.sh update` 刷机成功
- [ ] **8.4** **15 项全功能回归**（见阶段 8 表格）全通过
- [ ] **8.5** 写完成报告到 `docs/问题排查记录.md`
- [ ] **8.6** 评估是否把 `sources/` submodule 化（提升自包含性）
- [ ] **8.7** 评估是否做路线 2（Yocto 全接管打包）

---

## 8. 附录：常用命令速查

```bash
# 环境初始化（每个新 shell 都要）
cd /home/oysh/rv1126b-ipc/sources
source oe-init-build-env ../build

# 解析配置
bitbake -e <recipe> | grep -E "^VAR="        # 看变量展开
bitbake -p                                    # 只解析
bitbake-layers show-layers
bitbake-layers show-recipes | grep -i rockchip

# 单个 recipe 操作
bitbake <recipe>
bitbake -c clean <recipe>
bitbake -c cleansstate <recipe>
bitbake -c devshell <recipe>                  # 进源码环境
bitbake -c menuconfig virtual/kernel
bitbake -c menuconfig virtual/bootloader
bitbake -c diffconfig virtual/kernel          # 看 defconfig 差异 ← 极有用

# 查包名
oe-pkgdata-util list-pkgs -p <recipe>
oe-pkgdata-util find-path '*/usr/lib/libfoo*'
oe-pkgdata-util lookup-recipe libfoo

# 看依赖
bitbake -g <recipe> && cat pn-depends.dot | grep -v -e '-native' | grep -v digraph \
  | grep -v openssl | sort | uniq

# 空间管理
du -sh tmp sstate-cache downloads
find tmp/work -maxdepth 3 -type d -name "*linux-rockchip*"
```

---

## 9. 关键决策点（动手前需确认）

| # | 决策 | 选项 | 建议 |
|---|---|---|---|
| D1 | **init 系统** | systemd（poky 默认） / busybox sysvinit | **sysvinit**（现有脚本可复用） |
| D2 | **内核源码接入方式** | externalsrc / git+protocol=file | **externalsrc**（开发期） |
| D3 | **打包路线** | 路线 1（SDK 打包）/ 路线 2（Yocto 全接管） | **路线 1**（先跑通） |
| D4 | **是否做 rockit/VQE** | 做 / 不做 | 看音频方案是否要恢复 IPC 路线 |
| D5 | **固件签名** | 用 rkupdate 签名 / 用自研 OTA 签名 | **自研**（已有） |
| D6 | **静态链接** | 动态 / 静态 | **动态**（先）；稳定后再评估 -static |
| D7 | **sstate 位置** | /home（67G 紧） / 外挂盘 | 若有更大分区，务必外挂 |
| **D8** | **wifi 特性** | 保留 / 移除 | ✅ **已定：移除**（主用有线） |
| **D9** | **内核 defconfig** | `rockchip_linux_defconfig` / `alientek_rv1126b_defconfig` | ✅ **已定：`alientek_rv1126b_defconfig`**（默认那份缺 `ES8389`/`IMX335`，见 R13） |

---

## 10. 串口与 ADB 保命清单 🔴

> **这是整套计划的最高优先级。** 丢串口 = 看不到启动失败原因；丢 adb = 开发彻底瘫痪。
> 每一阶段构建后，**先验证本章，再做其他事**。

### 10.1 串口：`ttyFIQ0`（Rockchip 私有 FIQ debugger）

**这不是普通 8250 串口**，是 FIQ debugger。链路四要素：

| # | 要素 | 当前值 | 证据 |
|---|---|---|---|
| 1 | bootargs | `earlycon=uart8250,mmio32,0x20810000 console=ttyFIQ0` | `rv1126b-alientek.dtsi:20` |
| 2 | dts 节点 | `&fiq_debugger { status = "okay"; };` | `rv1126b-alientek.dtsi:246` |
| 3 | 内核 config（5 项） | 见下表 | `alientek_rv1126b_defconfig` |
| 4 | 波特率 | **1500000**（不是 115200！） | `rockchip-common.inc` |

内核 FIQ 配置（5 项缺一不可）：

```conf
CONFIG_FIQ_DEBUGGER=y
CONFIG_FIQ_DEBUGGER_NO_SLEEP=y
CONFIG_FIQ_DEBUGGER_CONSOLE=y
CONFIG_FIQ_DEBUGGER_CONSOLE_DEFAULT_ENABLE=y
CONFIG_FIQ_DEBUGGER_TRUST_ZONE=y
```

**好消息**：`SERIAL_CONSOLES ?= "1500000;ttyFIQ0"` 已在 `rockchip-common.inc` 默认定义；
5 项 FIQ 配置在**两个 defconfig 里都有**。
→ **阶段 1 不用做任何事，串口就是通的。**

**唯一风险**：`board.c` 的 A/B patch 会**重写 bootargs**（`board_fdt_chosen_bootargs`），
极易冲掉 `console=ttyFIQ0`。**这是 R15，必须盯。**

验证方法（编译后）：

```bash
# dts 编译产物里 fiq_debugger 必须是 okay
dtc -I dtb -O dts tmp/deploy/images/rv1126b-alientek/rv1126b-alientek.dtb 2>/dev/null \
  | grep -A3 fiq_debugger
# 期望：status = "okay"
```

启动后：

```bash
adb shell cat /proc/cmdline | tr ' ' '\n' | grep -E "console=|root="
# 期望：console=ttyFIQ0  +  root=PARTLABEL=rootfs_X
```

### 10.2 ADB：依赖链 4 环，任一断掉就没了

**内核侧**（两个 defconfig 都有）：

```conf
CONFIG_USB_GADGET=y
CONFIG_USB_CONFIGFS=y
CONFIG_USB_CONFIGFS_F_FS=y      ← FunctionFS，adb 必需
```

**用户态侧**：

| 组件 | 来源 | 说明 |
|---|---|---|
| `/usr/bin/adbd` | recipe `android-tools` | adb daemon |
| `/usr/bin/android-gadget-setup` | recipe `android-tools-conf-rockchip` | configfs 建 `ffs.usb0` |
| `/usr/bin/android-gadget-start` | 同上 | 启动 gadget |
| `/usr/bin/android-gadget-cleanup` | 同上 | 清理 |
| `/etc/init.d/adbd.sh` | 同上 | init 脚本 |

#### 🔴 关键陷阱：`USB_DEBUGGING_ENABLED`

`android-tools-conf-rockchip.bb` 里：

```sh
if [ "${USB_DEBUGGING_ENABLED}" = "1" ]; then
    touch ${D}/var/usb-debugging-enabled
fi
```

而 `adbd.sh` 的**第一行有效逻辑**：

```sh
test -f /var/usb-debugging-enabled || exit 0
```

**默认 `USB_DEBUGGING_ENABLED` 未定义 → 标志文件不创建 → `adbd.sh` 直接退出 → adb 不启动。**

**→ 必须在 `local.conf` 设 `USB_DEBUGGING_ENABLED = "1"`（R14）**

#### ⚠️ 两套机制不要混用

| | 当前固件（buildroot） | Yocto（meta-rockchip） |
|---|---|---|
| 脚本 | `/usr/bin/usb-gadget` | `/usr/bin/android-gadget-setup` 等 |
| gadget 名 | `ffs.adb` | `ffs.usb0` |
| functionfs 挂载点 | `/dev/usb-ffs/adb` | `/dev/usb-ffs/adb` |
| init 脚本 | `/etc/init.d/S50usb-gadget.sh` | `/etc/init.d/adbd.sh` |
| 额外依赖 | 需 `/dev/pts` + `lo` 环回 | `adbd.sh` 内不依赖 |

功能等价。**Yocto 里用 `android-tools-conf-rockchip`，不要自己搬 `usb-gadget` 脚本。**

验证方法（编译后）：

```bash
ls tmp/work/rv1126b-alientek*/cam-image/*/rootfs/usr/bin/adbd
ls tmp/work/rv1126b-alientek*/cam-image/*/rootfs/etc/init.d/adbd.sh
ls tmp/work/rv1126b-alientek*/cam-image/*/rootfs/var/usb-debugging-enabled   # ← 必须有
```

启动后：

```bash
adb devices
adb shell cat /proc/cmdline
```

### 10.3 终极兜底：USB loader 模式

**真正的逃生通道** —— 不经过内核、不经过 rootfs，只要板子能进 loader 就能救回。

```bash
lsusb | grep -i rockchip      # 确认设备在
cd /home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk
./rkflash.sh                  # 完整刷（或 ./rkflash.sh update）
```

**纪律三条**：

1. **每次刷机前**，保留上一个已知可用的 `update.img`
2. **刷非活动槽**（A/B 的价值就在此）—— 新固件写 `boot_b`/`rootfs_b`，确认能起再切槽
3. **第一次刷 Yocto 固件时，串口线必须接着** —— 这是唯一能看到失败原因的地方

### 10.4 保命项白名单（唯一允许的"非原始"配置）

| # | 项 | 位置 | 是否需要显式加 |
|---|---|---|---|
| 1 | `SERIAL_CONSOLES = "1500000;ttyFIQ0"` | `rockchip-common.inc` | ✅ 默认已有 |
| 2 | `CONFIG_FIQ_DEBUGGER*`（5 项） | 内核 defconfig | ✅ 默认已有 |
| 3 | `CONFIG_USB_CONFIGFS_F_FS=y` | 内核 defconfig | ✅ 默认已有 |
| 4 | `&fiq_debugger { status="okay"; }` | dts | ✅ 已有（patch 时勿删） |
| 5 | `USB_DEBUGGING_ENABLED = "1"` | `local.conf` | ⚠️ **必须显式加** |
| 6 | `android-tools` + `android-tools-conf-rockchip` | image recipe | ⚠️ **必须显式加** |

**注意 1-4 全是默认就有的** —— 保命项天然安全。
**真正要显式加的只有 5、6 两条。**

---

## 11. 最小可信基线（MTB）与污染隔离 🧪

> 目标：让构建产物**除保命项外全部保持原始**，并且能用审计手段**证明**这一点。

### 11.1 先纠正一个认知

**Yocto 的"原始状态"并不干净。** poky 默认输出是"开发板全家桶"，不是 IPC 基线。

三层污染源（全部实测）：

#### 第一层：poky 全局注入（影响所有 recipe）

| 污染项 | 位置 | 后果 |
|---|---|---|
| `DISTRO_FEATURES` 27 项 | `default-distrovars.inc:28` + `poky.conf:16` | 拉进 x11/wayland/opengl 一堆包 |
| `INHERIT += "create-spdx"` | `poky.conf:81` | 每包生成 SPDX，费时费空间 |
| `KERNEL_EXTRA_FEATURES:append = "features/debug/debug-kernel.scc"` | `poky.conf` | **静默改内核配置**，开 debug 项 |

✅ 好消息：`POKY_INIT_MANAGER = "sysvinit"`（`poky.conf:74`）→ **poky 默认就是 sysvinit**，你的 `S90camapp` 可复用。

#### 第二层：meta-rockchip 机械注入

```bitbake
MACHINE_EXTRA_RRECOMMENDS:append = " ${RK_WIFIBT_RRECOMMENDS} kernel-modules"
```

⚠️ **`kernel-modules` = 全部内核模块**，rootfs 体积大头。

#### 第三层：21 个自动生效的 bbappend

```
recipes-core/{busybox,coreutils,glibc,glibc-locale,systemd,sysvinit,util-linux}
recipes-graphics/{drm,mesa,wayland,weston,xorg-xserver}
recipes-multimedia/gstreamer/*（4 个）
recipes-kernel/perf
```

逐个查过，**改动都温和**（busybox 加 gpt-label.cfg、util-linux 关 mountfd、coreutils 设 native 变量），
不会破坏基线。但**将来出诡异问题优先怀疑这里**。

### 11.2 MTB 完整配置

`build/conf/local.conf` 的最小可信基线部分：

```conf
# ============ ① 特性瘦身（27 项 → 8 项）============
DISTRO_FEATURES:remove = " \
    bluetooth debuginfod pcmcia 3g nfc seccomp \
    x11 wayland opengl vulkan \
    ptest multiarch zeroconf nfs wifi \
"
# 保留：acl alsa ext2 ipv4 ipv6 usbgadget usbhost xattr vfat
# ⚠️ usbgadget 必须保留（adb 依赖）
# ⚠️ wifi 已按决策移除（D8）

# ============ ② 关掉 SPDX ============
INHERIT:remove = "create-spdx"

# ============ ③ 保命项 ============
USB_DEBUGGING_ENABLED = "1"

# ============ ④ 审计 ============
INHERIT += "buildhistory"
BUILDHISTORY_COMMIT = "0"

# ============ ⑤ 空间 ============
INHERIT += "rm_work"
```

内核侧（`linux-rockchip_6.1.bbappend`）：

```bitbake
# 去掉 poky 注入的 debug 内核配置（R17）
KERNEL_EXTRA_FEATURES:remove = "features/debug/debug-kernel.scc"

# 板级 defconfig（R13，必须）
KBUILD_DEFCONFIG = "alientek_rv1126b_defconfig"
```

镜像侧（`cam-image.bb`）：

```bitbake
# 去掉全量内核模块（RK 机械注入），按需替换为具体模块
MACHINE_EXTRA_RRECOMMENDS:remove = "kernel-modules"
# 阶段 3 确定具体模块后：
# IMAGE_INSTALL:append = " kernel-module-rkvenc kernel-module-rkisp ..."
```

### 11.3 审计：如何证明没有夹带 🔍

**方法论：构建两次，diff 三次。**

```mermaid
graph TB
    A["构建1：纯基线<br/>零改动 poky+meta-rockchip"] --> B[快照1]
    C["构建2：+ 保命项"] --> D[快照2]
    B --> E[diff]
    D --> E
    E --> F["确认差异 == 保命项清单<br/>（第 10.4 节的 6 项）"]
```

#### 手段 1：变量快照 diff

```bash
cd .../yocto && source oe-init-build-env build
bitbake -e > /tmp/e_baseline.txt
# 加保命项后
bitbake -e > /tmp/e_keepalive.txt
diff /tmp/e_baseline.txt /tmp/e_keepalive.txt | grep -E "^[<>] (DISTRO_FEATURES|IMAGE_INSTALL|RDEPENDS)"
```

#### 手段 2：内核配置差异（最有用）⭐

```bash
# 看 .config 相对 defconfig 的所有差异 —— 每一行都是"偏离原始"的地方
bitbake -c diffconfig virtual/kernel

# 直接验证保命项 + 板级驱动
grep -E "CONFIG_(FIQ_DEBUGGER|USB_CONFIGFS_F_FS|SND_SOC_ES8389|VIDEO_IMX335)" \
  tmp/work/rv1126b-alientek*/linux-rockchip/*/build/.config
```

**判断标准**：`diffconfig` 输出应**为空或只有极少数必要项**。
出现几十行 → 有东西在偷偷改配置（优先怀疑 R17）。

#### 手段 3：rootfs 包清单 + buildhistory

```bash
# 装了什么包，一目了然
cat buildhistory/images/rv1126b-alientek/glibc/cam-image/files-in-image.txt | sort

# 和历史版本 diff（加东西时立即可见）
buildhistory-diff
```

#### 手段 4：对比出厂 rootfs（最有说服力）⭐

**出厂固件就是你已验证过的"原始状态"基准**（解包在 `/home/oysh/rootfs_analyze`）：

```bash
ls /home/oysh/rootfs_analyze/usr/bin        > /tmp/factory_bins.txt
ls tmp/work/rv1126b-alientek*/cam-image/*/rootfs/usr/bin > /tmp/yocto_bins.txt
diff /tmp/factory_bins.txt /tmp/yocto_bins.txt
```

#### 手段 5：依赖图规模

```bash
bitbake -g cam-image
wc -l pn-buildlist      # 数量应远小于瘦身之前
```

### 11.4 判断标准小结

| 检查项 | 通过标准 |
|---|---|
| `diffconfig` 输出 | 空，或仅极少数必要的 A/B/MPP 项 |
| `DISTRO_FEATURES` | 只剩 8 项（acl alsa ext2 ipv4 ipv6 usbgadget usbhost xattr vfat） |
| 保命项 6 条 | 全部存在（第 10.4 节） |
| `files-in-image.txt` | 无 x11/wayland/opengl/bluetooth 相关包 |
| vs 出厂 rootfs | 差异可解释（无意外新增） |

---

## 12. 与现有文档的关系

| 文档 | 内容 | 关系 |
|---|---|---|
| `docs/问题排查记录.md` | 踩坑记录 | 本文档的**风险依据来源** |
| `docs/音视频学习路线.md` | 学习/实验记录 | 参考 |
| `docs/技术方案.md` | 应用架构 | 阶段 5/6/7 的依据 |
| `docs/编码规范.md` | 代码规范 | 阶段 5 改代码时遵守 |
| `/mnt/hgfs/ubuntu-share/OTA升级记录文档.md` | OTA 完整方案 | 阶段 6 的依据（**权威版本**） |
| **本文档** | Yocto 重构建计划 | 新建 |

---

## 13. 版本记录

| 日期 | 变更 |
|---|---|
| 2026-09-11 | 初版：现状盘点（readelf 实测依赖）、阶段 0-8 计划、12 项风险 |
| 2026-09-11 | **修订 1**：新增串口/ADB 保命清单、最小可信基线（MTB）、内核 defconfig 陷阱（**推翻原建议**）、风险 +R13-R18 |
| 2026-09-11 | **修订 2（合并）**：①并入「建目录方案」为 **第 2.6/2.7 节 + 第 3 章**（含 repo 软链接陷阱、组件体积表、9 步流程）②新增 **第 5 章「必要性白名单」**（三问判据 + 加法制 + `PACKAGE_EXCLUDE`/`NO_RECOMMENDATIONS`）③风险 +R19（`RRECOMMENDS` 拖包）④R1 磁盘标记已解决（300G）⑤R8 标记已解决（poky 默认 sysvinit）⑥TodoList 重组（阶段 0 拆 0A/0B，新增审计组）⑦删除冗余的 `Yocto重构TodoList.md` 与 `Yocto新项目建目录方案.md` |
| 2026-09-11 | **修订 3**：①🔴 修正 `KERNEL_DEVICETREE` 错误值（原写 `rv1126b-alientek.dtb`，此文件**不存在** → 会编译失败），改为 `-mipi720x1280-ipc.dtb` ②新增可用 DTS 实测清单表（含 SDK 名笔误）③新增 **5.4b 内核侧显示驱动可裁剪项**（实测 MIPI DSI/DP/HDCP2/背光**仍在编译**）④风险 +R20（DTS 名错→编译失败）/R21（显示驱动未裁）/R22（SDK DTS 名笔误）⑤TodoList 阶段 3 新增 3.11（裁显示驱动）3.12（修 DTS 名） |

---

## 14. 附：两个 defconfig 的实测差异（阶段 2.2 依据）

```bash
cd kernel-6.1/arch/arm64/configs
diff rockchip_linux_defconfig alientek_rv1126b_defconfig | grep -c "^<"   # 75
diff rockchip_linux_defconfig alientek_rv1126b_defconfig | grep -c "^>"   # 135
```

**板级驱动（决定性）**：

| 配置项 | `rockchip_linux` | `alientek_rv1126b` |
|---|---|---|
| `CONFIG_SND_SOC_ES8389`（音频 codec） | ❌ | ✅ |
| `CONFIG_VIDEO_IMX335`（sensor） | ❌ | ✅ |
| `CONFIG_VIDEO_IMX586`（sensor） | ❌ | ✅ |
| `CONFIG_RTC_DRV_PCF8563`（RTC） | ❌ | ✅ |
| `CONFIG_ROCKCHIP_DVBM` | ❌ | ✅ |
| `CONFIG_EXFAT_FS` | ❌ | ✅ |
| `CONFIG_ROCKCHIP_MPP_SERVICE` | ✅ | ✅ |
| `CONFIG_FIQ_DEBUGGER`（串口） | ✅ | ✅ |
| `CONFIG_USB_CONFIGFS_F_FS`（adb） | ✅ | ✅ |

**`alientek` 关闭了**（75 行）：`BT`（蓝牙 11 项）、`MTD`（6 项）、`NETFILTER`、`CAN`、`TOUCHSCREEN`（6 种）、`USB_RTL815x`、`USB_USBNET`、`R8168`、`RTL8733BU`、`DRM_DW_HDMI`、`DRM_PANEL_SIMPLE`、`MFD_RKX110_X120`、`PWM_RKX120`、`VT_HW_CONSOLE_BINDING` 等。

**`alientek` 额外打开**：`ES8389`、`IMX335`/`IMX586`、`PCF8563`、`DVBM`、`EXFAT_FS`、`PPP`（9 项）、`LEDS_TRIGGERS`+`HEARTBEAT`+`GPIO`、`SENSORS_PWM_FAN`、`RKNPU_PROC_FS`+`RKNPU_DMA_HEAP`、`KERNEL_COMPRESSED`+`KERNEL_GZIP`、`SYNC_FILE`。

> 注：`alientek_rv1126b_defconfig` 的 194 行 git 改动 = 我们自己的裁剪（关 BT/MTD/NETFILTER/touchscreen/HDMI 等）。**SDK 原厂提交版就含 `ES8389`/`IMX335`/`PCF8563`**，所以用 `alientek_rv1126b_defconfig` 既是板级正确、又是原厂基线。
