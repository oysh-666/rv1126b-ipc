# ==============================================================================
#  media_main —— 媒体进程（采集 + RTSP 推流）
# ==============================================================================
#
# 用法：
#   make                 交叉编译（默认，产出 app/build/media_main）
#   make clean           清理中间文件
#   make distclean       clean + 删掉产物
#
#   make push            编译 + adb 推到板子 /userdata
#   make run             在板子上后台启动（日志进 /userdata/log）
#   make stop            在板子上停掉
#   make size            看各段大小
#
# 交叉工具链（编译器本身）仍由 SDK 提供；第三方库已全部 vendored，
# 见 app/third_party/。想换工具链时用 make CC=... 覆盖即可。
# ==============================================================================

# ------------------------------------------------------------------------------
# 路径
# ------------------------------------------------------------------------------

# 项目根 = 本 Makefile 的上一级（app/ 的父目录）
ROOT            := $(abspath $(CURDIR)/..)

# 工作区根 = 项目根的上一级。
# ★ 为什么需要它：VS Code 的 C/C++ 扩展只会在【工作区根目录】
#   自动加载 compile_commands.json。本工作区下同时存在新项目
#   （rv1126b-ipc）与旧项目（smart-camera-platform），
#   所以索引要写到那里并合并两边（见 compile_commands 目标）。
WORKSPACE       := $(abspath $(ROOT)/..)

APP             := $(ROOT)/app
SRC             := $(APP)/src
LIB             := $(APP)/lib
# ★ cam_log 以前单放在 app/core/，整个目录只有一个模块，层级是虚的。
#   迁到 lib/log/ 后 lib/ 的语义统一：lib/ = 所有非进程入口代码。
LOG             := $(LIB)/log

# ------------------------------------------------------------------------------
# 第三方依赖（全部 vendored 在 app/third_party，构建不引用项目外 SDK）
# ------------------------------------------------------------------------------
# 这些头文件和库原先直接取 sources/*/oe-workdir 或 build/tmp 的产物，现统一
# 拷贝到 app/third_party/<name>/{include,lib}。版本、来源和许可证见
# app/third_party/README.md。
#
# 注意：升级任何库时，必须保证「编译用的头文件/库」与固件 rootfs 中的运行时
# 版本一致；不要只更新 .so 而不更新头文件。
#
# 变量用 ?= 定义，便于临时排查时在命令行覆盖。
MPP_DIR         ?= $(APP)/third_party/rockchip_mpp
RKAIQ_DIR       ?= $(APP)/third_party/rockchip_rkaiq
FFMPEG_DIR      ?= $(APP)/third_party/ffmpeg
RGA_DIR         ?= $(APP)/third_party/rockchip_rga
CURL_DIR        ?= $(APP)/third_party/curl
BZIP2_DIR       ?= $(APP)/third_party/bzip2
OPUS_DIR        ?= $(APP)/third_party/opus
ALSA_DIR        ?= $(APP)/third_party/alsa
OPENSSL_DIR     ?= $(APP)/third_party/openssl

# ===[新增] SpeexDSP（音频降噪，关卡 10 底噪治理）===
#
# ★ 为什么用 vendored 源码而不是 oe-workdir：
#   speexdsp 在 Yocto 里【还没有被编译过】（build/tmp/work 下无产物），
#   而我们要先在宿主机构出 aarch64 静态库才能继续开发。
#   源码版本 1.2.1 与 poky 配方登记的一致（sha256 已校验：
#     8c777343e4a6399569c72abc38a95b24db56882c83dbdb6c6424a5f4aeb54d3d）
#
# ★ 用【静态库】而不是共享库：
#   · 不需要往 rootfs 里放 .so，减少一次"改固件"的依赖
#   · 无 PLT 间接跳转，实时路径上少一层（虽然差异很小）
#
# ★ 固件侧：本变量指向 vendored 目录时，media_main 会把 speexdsp
#   静态链进去 —— 于是【最终固件里也有降噪】，满足"要加到固件"的要求。
#   而开发期只需 adb 推 media_main，不必每次刷机。
#
# ★★ 目录分工（2026-10-18 整理）：
#     third_party/speexdsp/        上游 1.2.1 源码，**进仓库**
#     third_party/speexdsp-build/  交叉编译产物，**不进仓库**（.gitignore）
#
#   为什么这么分（以前是两份完整源码树 speexdsp-1.2.1/ 与
#   speexdsp-aarch64/，各 204 个文件、源码逐字节相同）：
#     · 同一个版本在仓库里存两份，diff / 搜索 / 升级都容易只改一半
#     · 其中一份里还混着 config.log、*.o、.libs/、Makefile 等生成物，
#       它们随工具链和路径变化，是纯粹的噪声（也会让 git diff 假阳性）
#     · 静态库能从源码重建，二进制不该进版本控制
#
#   ⇒ 产物用 tools/build_speexdsp.sh 重建：
#        sh tools/build_speexdsp.sh            # aarch64
#        sh tools/build_speexdsp.sh --clean    # 清干净重编
#
# ⚠️ 不要把 SPEEXDSP_INC / SPEEXDSP_LIB 改回 sources/speexdsp/oe-workdir：
#     那会把构建重新绑到 Yocto 构建输出上，违背本项目的 vendored 规则。
SPEEXDSP_SRC    ?= $(APP)/third_party/speexdsp
SPEEXDSP_BUILD  ?= $(APP)/third_party/speexdsp-build
SPEEXDSP_DIR    ?= $(SPEEXDSP_SRC)
SPEEXDSP_INC    ?= $(SPEEXDSP_SRC)/include
SPEEXDSP_LIB    ?= $(SPEEXDSP_BUILD)/libspeexdsp/.libs/libspeexdsp.a

# ★ 缺库时给出可操作的提示，而不是让链接器报
#   "undefined reference to `speex_preprocess_run'"（看不出是库没编）。
ifeq ($(wildcard $(SPEEXDSP_LIB)),)
$(warning speexdsp 静态库不存在: $(SPEEXDSP_LIB))
$(warning 先运行: sh tools/build_speexdsp.sh)
endif

# 交叉工具链（外部，不随仓库分发）
# 默认取与项目同级的 ALIENTEK SDK；可用 ALIENTEK_SDK=... 或 CROSS_PREFIX=... 覆盖。
ALIENTEK_SDK    ?= $(abspath $(ROOT)/../linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk)
CROSS_PREFIX    ?= $(ALIENTEK_SDK)/buildroot/output/alientek_rv1126b/host/bin/aarch64-buildroot-linux-gnu-
export ALIENTEK_SDK
CC_CROSS        ?= $(CROSS_PREFIX)gcc

# ------------------------------------------------------------------------------
# FFmpeg（仅 MP4 封装，供录像用）
# ------------------------------------------------------------------------------
# 头文件 + 链接库：$(FFMPEG_DIR)/{include,lib}
# 运行时版本必须与固件 rootfs 的 FFmpeg 包一致。
# ------------------------------------------------------------------------------
# RGA（2D 硬件加速，供移动侦测的缩放下采样用）
# ------------------------------------------------------------------------------
# 头文件在 $(RGA_DIR)/include/rga（源码写 #include "im2d.h"），
# 链接库在 $(RGA_DIR)/lib。
# ★ 必须用 origin 判断：make 对 CC 有内置默认值 "cc"，# ★ 必须用 origin 判断：make 对 CC 有内置默认值 "cc"，
#   用 CC ?= 永远不会生效（变量早已被定义），结果是拿开发机 gcc 去编 aarch64。
#   只有调用方在命令行显式传了 CC（origin=command line）才尊重之。
ifeq ($(origin CC),default)
CC              := $(CC_CROSS)
endif
ifeq ($(origin CC),undefined)
CC              := $(CC_CROSS)
endif

# ------------------------------------------------------------------------------
# GStreamer（WebRTC 桥接用）
# ------------------------------------------------------------------------------
# 编译期头文件 + 库全部来自 app/third_party/gst-sysroot（sync_gst_sysroot.sh
# 从 ALIENTEK SDK sysroot 拷贝而来，构建时不访问 SDK）。运行期插件与完整
# 依赖闭包在 app/third_party/gst-runtime。
#
# 这里直接写 -I/-L/-l，不调用 pkg-config：vendored 目录里没有 .pc 文件，
# 也不希望构建依赖 SDK 里的 pkg-config 可执行文件。
# gstreamer-rtp-1.0 仍要显式列出：gstreamer-sdp 对它的 Requires.private
# 不会被 pkg-config --libs 展开，而代码直接使用了 libgstrtp 的 API。
GST_SYSROOT     ?= $(APP)/third_party/gst-sysroot
GST_CFLAGS      := -isystem $(GST_SYSROOT)/usr/include/gstreamer-1.0 \
                   -isystem $(GST_SYSROOT)/usr/include/glib-2.0 \
                   -isystem $(GST_SYSROOT)/usr/include/libmount \
                   -isystem $(GST_SYSROOT)/usr/include/blkid \
                   -isystem $(GST_SYSROOT)/usr/lib/glib-2.0/include
GST_LIBS        := -L$(GST_SYSROOT)/usr/lib \
                   -lgstwebrtc-1.0 -lgstapp-1.0 -lgstsdp-1.0 -lgstrtp-1.0 \
                   -lgstbase-1.0 -lgstreamer-1.0 -lgobject-2.0 -lglib-2.0

# ------------------------------------------------------------------------------
# 编译选项
# ------------------------------------------------------------------------------

# -Werror：本项目的纪律 —— 警告即错误，避免"能跑就行"的腐烂
CFLAGS          := -std=gnu11 -O2 -g \
                   -Wall -Wextra -Wshadow -Werror \
                   -Wno-unused-parameter \
                   -pthread

# 头文件搜索路径
#
# ★★ 只有一个工程内根：`-I$(APP)`，其余全部是 vendored 第三方（app/third_party）。
#
#   为什么（这是一次真实的维护成本）：
#     · 以前这里列了 20 条工程内 -I（lib/、lib/media/、lib/net/rtsp/…）
#       ⇒ 文件名本身不带位置信息：`#include "capture.h"` 到底是
#         lib/media/audio/ 还是将来别的模块？只能靠记忆或反查 -I 列表。
#       ⇒ 一旦两个模块出现同名头（capture.h / ring.h 这类通用名很常见），
#         `-I` 的先后顺序就悄悄决定了编译结果，且**不会报错**。
#       ⇒ 每加一个模块目录都要改 Makefile，而漏改的报错是
#         "没有那个文件或目录"，看不出是漏了 -I。
#
#   ⇒ 现在工程内一律写**相对 app/ 的完整路径**：
#         #include "lib/media/frame/frame_pool.h"
#         #include "lib/net/rtsp/rtsp_server.h"
#         #include "src/mgr/mgr_monitor.h"
#     这样"文件在哪"由 include 行自己说明，编译器无需搜索顺序，
#     重名也不会静默串台。
#
#   ⚠️ vendored 第三方头仍用各自的 -I：它们是外部代码，
#      不应为了我们的整洁去改它们的 include 写法。
INCLUDES        := -I$(APP) \
                   -I$(APP)/third_party/bsdiff \
                   -I$(APP)/third_party/rockchip_md/include \
                   -I$(APP)/third_party/rockchip_rknn/include \
                   -I$(BZIP2_DIR)/include \
                   -I$(CURL_DIR)/include \
                   -I$(FFMPEG_DIR)/include \
                   -I$(RGA_DIR)/include \
                   -I$(RGA_DIR)/include/rga \
                   -I$(MPP_DIR)/include \
                   -I$(RKAIQ_DIR)/include/rkaiq \
                   -I$(OPUS_DIR)/include \
                   -I$(ALSA_DIR)/include \
                   -I$(OPENSSL_DIR)/include \
                   -I$(SPEEXDSP_INC) \
                   $(GST_CFLAGS)

# 链接路径与库
#   ★ 所有第三方库都从 app/third_party 取；头文件和库必须来自同一份
#     vendored 版本，避免“编译用 A 版、运行用 B 版”。
#   ★ DT_NEEDED 只列真实依赖；OTA 有独立的精简链接列表。
LDFLAGS         := -L$(CURL_DIR)/lib \
                   -L$(BZIP2_DIR)/lib \
                   -L$(FFMPEG_DIR)/lib \
                   -L$(RGA_DIR)/lib \
                   -L$(MPP_DIR)/lib \
                   -L$(RKAIQ_DIR)/lib \
                   -L$(OPUS_DIR)/lib \
                   -L$(ALSA_DIR)/lib \
                   -L$(OPENSSL_DIR)/lib \
                   -L$(APP)/third_party/rockchip_md/lib \
                   -L$(APP)/third_party/rockchip_rknn/lib \
                   -Wl,-rpath,'$$ORIGIN/lib:/userdata/lib:/usr/lib'
# OpenSSL 的头文件与库来自 $(OPENSSL_DIR)（vendored），不再引用交叉工具链 sysroot。
LDLIBS          := -lavformat -lavcodec -lavutil -lrga -lcurl -lssl -lcrypto \
                   -lrockchip_mpp -lrkaiq -lopus -lasound -lmd_share \
                   -lrknnrt -lm -pthread \
                   $(SPEEXDSP_LIB) \
                   $(GST_LIBS)

# ------------------------------------------------------------------------------
# 源文件
#
# ⚠️ 手写 WebRTC 自研栈（关卡 1~10 完成）已于 2026-10-09 【归档】，不再参与编译：
#      归档路径：app/archive/handwritten-webrtc/（不在任何 SRCS 里）
#      原因：改用 GStreamer webrtcbin（板子出厂 rootfs 已预装）
#    ⇒ 曾经在这里的 lib/net/webrtc/** 与 lib/net/srtp/** 已移走。
#    ★ 保留的部分：lib/net/rtp/**（RTSP 在用）、子编码通道（通用基础设施）。
#
# ★★ 为什么改成按【模块目录】聚合的 wildcard，而不是逐文件列举：
#
#   ① 以前三份清单（SRCS / OTA_SRCS / MGR_SRCS）全是手写文件路径。
#      新增一个 .c 要记得加到正确的那份里；漏加的报错是
#      "undefined reference to xxx"，而且只在**链接阶段**才出现 ——
#      提示里没有"你可能忘了加进 Makefile"这条线索。
#   ② 移动/改名文件（如 main.c → media_main.c、core/ → lib/log/）
#      必须同步改 Makefile，否则报的是"没有那个文件或目录"，
#      看起来像文件丢了。
#   ③ 三份清单之间还有隐含的一致性要求（同一个 .c 不能在两个清单里
#      重复，否则 .o 被链两次 → "multiple definition"）。
#
#   ⇒ 现在按**目录边界**聚合。目录本身就是模块边界（见 src/ 与 lib/ 的分层），
#     所以"新增文件"天然生效，"加错模块"则不会生效 —— 这正是我们想要的。
#
#   ⚠️ 前提：lib/ 与 src/ 下不能有 test_*.c。
#      测试已全部移到 app/tests/unit/，所以 wildcard 不会误收测试。
#      `make check-layout` 会强制检查这一点（见文件末尾）。
#
#   ⚠️ 不要为了省事写成 `$(wildcard $(LIB)/**/*.c)`：
#      那会把 lib/ota/** 链进 media_main、把 curl/openssl 带进常驻的媒体进程，
#      而 OTA 独立、cam_mgr 精简正是本项目刻意维持的边界。
# ------------------------------------------------------------------------------

# 三个进程共享的基础模块
COMMON_SRCS     := $(wildcard $(LOG)/*.c) \
                   $(wildcard $(LIB)/ipc/*.c)

# ★ cJSON：lib/net/wrtc/wrtc_json.c 用它解析信令 JSON。
#   只编进 media_main（`-I$(APP)` 已在 INCLUDES 里，所以
#   `#include "third_party/cjson/cJSON.h"` 能解析）。
#   ⚠️ 上游代码，与我们的 -Werror 纪律有冲突风险；若它哪天报出
#      我们修不了的警告，再单独给它一份宽松的 per-file CFLAGS，
#      而不是把整个项目的 -Werror 关掉。

SRCS            := $(sort \
                     $(SRC)/media_main.c \
                     $(wildcard $(SRC)/media/*.c) \
                     $(wildcard $(SRC)/media/*/*.c) \
                     $(COMMON_SRCS) \
                     $(wildcard $(LIB)/hal/*/*.c) \
                     $(wildcard $(LIB)/codec/*/*.c) \
                     $(wildcard $(LIB)/media/*.c) \
                     $(wildcard $(LIB)/media/*/*.c) \
                     $(wildcard $(LIB)/net/*/*.c) \
                     $(wildcard $(LIB)/vision/*/*.c) \
                     $(APP)/third_party/cjson/cJSON.c)

# ------------------------------------------------------------------------------
# 目标机访问
# ------------------------------------------------------------------------------
#
# ★ 为什么 addr/命令单独抽出来：板子 IP 由 DHCP 分配，会变（.158 → .159 已经
#   发生过一次），原来写死在 push/run 的 echo 里 ⇒ 打印出来的地址是错的，
#   而错误只体现在"浏览器打不开"，不会在构建期暴露。
#   现在改一行（或命令行 make BOARD_IP=x.x.x.x run）即可。
#
# ★ ADB 用变量而不是直接写 adb：优先网络 adb（-s <ip>:5555），
#   但 USB 连接时 serial 是设备序列号，命令行覆盖更灵活：
#       make run ADB='adb -s c3a0b393042f0547'
BOARD_IP        ?= 192.168.0.159
ADB             ?= adb

# ------------------------------------------------------------------------------
# 产物
# ------------------------------------------------------------------------------

BUILD_DIR       := $(APP)/build
TARGET          := $(BUILD_DIR)/media_main
OBJS            := $(patsubst $(ROOT)/%.c,$(BUILD_DIR)/%.o,$(SRCS))
DEPS            := $(OBJS:.o=.d)

# ------------------------------------------------------------------------------
# OTA 升级进程（★ 与 media_main 分开的独立二进制）
# ------------------------------------------------------------------------------
#
# ★★ 为什么做成独立进程，而不是编进 media_main：
#
#   ① 升级完要重启设备。若在 media_main 里，重启前必须把采集/编码/
#      录像/WebRTC 全部优雅停下（尤其录像要写 MP4 trailer），
#      任何一处没停干净就丢数据。独立进程只需保证自己退出。
#
#   ② 升级失败不能拖垮主业务：独立进程崩了，视频照常在跑。
#
#   ③ 体积：OTA 带 curl+openssl，独立进程可以“用完就退”，
#      不必让常驻的媒体进程背着这些代码段。
#
#   ④ 只读根文件系统：media_main 在 squashfs 上，OTA 写的
#      /userdata 是另一个分区 —— 分开后权限边界也更清楚。
#
# ★ 代价：两个二进制共享的源码（cam_log 等）会被编两遍。
#   可接受（只多几十 KB）。
#
# ⚠️ OTA 内部头文件统一用相对 app/ 的完整路径（如 `#include "lib/ota/ota_pkg.h"`），
#    "lib/ota/keys/ota_public_key.h" 是内置公钥头文件（由
#    tools/gen_ota_keys.sh 生成）。没生成时会编译失败 ——
#    这是有意的：没有密钥就不该能构建出"会验签"的固件。
#
# ★ 源文件按目录聚合，边界即模块边界：
#     src/ota/ + lib/ota/ + lib/ipc/ + lib/proc/ + lib/log/ + third_party/bsdiff
#   ⇒ 新增一个 OTA 模块文件不需要改这里。
#   ⚠️ 但**绝不能**加 lib/media、lib/net —— OTA 只需要 curl + openssl。
OTA_TARGET      := $(BUILD_DIR)/ota_main
OTA_SRCS        := $(sort \
                     $(SRC)/ota_main.c \
                     $(wildcard $(SRC)/ota/*.c) \
                     $(wildcard $(LIB)/ota/*.c) \
                     $(wildcard $(LIB)/proc/*.c) \
                     $(COMMON_SRCS) \
                     $(APP)/third_party/bsdiff/bspatch.c)
OTA_OBJS        := $(patsubst $(ROOT)/%.c,$(BUILD_DIR)/%.o,$(OTA_SRCS))

# ★★ OTA 用【独立的精简链接库】，不沿用 media_main 的 LDLIBS。
#
#   为什么要单独列（而不是图省事用 $(LDLIBS)）：
#   OTA 实际只用到 libcurl（下载）+ libcrypto（RSA 验签）。
#   若沿用 LDLIBS，链接器会把 libavformat/librockchip_mpp/librkaiq/
#   libsrtp2/libopus/libasound 全都写进 DT_NEEDED ——
#   后果：
#     · 板子上必须有这些库 ota_main 才能启动（升级现场缺一个就升不了）
#     · 二进制变大（虽然动态库不算体积，但符号表/重定位会膨胀）
#     · 语义混乱：以后很难说清“OTA 到底依赖什么”
#   → 显式列出真实依赖，让“OTA 需要什么”一目了然。
#
#   ⚠️ curl 是动态库，所以 -lcurl 不够，还要 -lssl（curl 的依赖链）
#      以及 -lcrypto（我们自己的 RSA 验签）。
#   ⚠️ -lm/-pthread：curl 与 openssl 的常规依赖。
#   ⚠️ -lbz2：bspatch 解 BSDIFF40 补丁的三个 bzip2 压缩块用
#      （BZ2_bzRead）。缺它会在链时 undefined reference to `BZ2_bzReadOpen'。
OTA_LDLIBS      := -lcurl -lssl -lcrypto -lbz2 -lm -pthread

# ------------------------------------------------------------------------------
# cam_mgr supervisor (heartbeat + child supervision + OTA confirm)
# ------------------------------------------------------------------------------
#
# Deliberately lean: no curl/openssl/gst, and no OTA write code. Anything that
# touches a slot is delegated to ota_main, so the manager cannot corrupt boot
# state even in principle. ota_slot is linked read-only for the confirm check.
#
# Cost: cam_log and ota_slot get compiled a third time (a few KB). Acceptable
# in exchange for a manager that cannot damage the thing it supervises.
#
# ★ 源文件：src/mgr/ + lib/ipc/ + lib/proc/ + lib/log/ + **仅** ota_slot.c
#   ⚠️ 这里不能写 $(wildcard $(LIB)/ota/*.c)：
#      cam_mgr 一旦链进 ota_agent/ota_pkg/ota_download，它就能**写槽位**、
#      能把 curl/openssl 拖进常驻进程 —— 而"管理器不可能损坏被管理对象"
#      正是这个进程存在的理由。这一行是安全边界，不是优化。
MGR_TARGET      := $(BUILD_DIR)/cam_mgr
MGR_SRCS        := $(sort \
                     $(SRC)/mgr_main.c \
                     $(wildcard $(SRC)/mgr/*.c) \
                     $(wildcard $(LIB)/proc/*.c) \
                     $(COMMON_SRCS) \
                     $(LIB)/ota/ota_slot.c)
MGR_OBJS        := $(patsubst $(ROOT)/%.c,$(BUILD_DIR)/%.o,$(MGR_SRCS))
MGR_LDLIBS      := -lpthread

# ------------------------------------------------------------------------------
# 规则
# ------------------------------------------------------------------------------

.PHONY: all clean distclean push run stop size help ota mgr push-ota \
        compile_commands check-layout show-srcs

all: check-layout $(TARGET) $(OTA_TARGET) $(MGR_TARGET)

$(TARGET): $(OBJS) $(SPEEXDSP_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(OBJS) -o $@ $(LDFLAGS) $(LDLIBS)
	@echo ""
	@echo "  built: $@"

# ★ 缺静态库时自动重建（新克隆的仓库没有 speexdsp-build/）。
#   这样 `make` 在干净的仓库里直接可用，而不用先读文档才想起跑脚本。
#   脚本自己会检查交叉工具链是否存到，不存在时报的是可操作的错误。
$(SPEEXDSP_LIB):
	@echo "  speexdsp 静态库不存在，自动构建 ..."
	@bash $(APP)/tools/build_speexdsp.sh

$(OTA_TARGET): $(OTA_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(OTA_OBJS) -o $@ $(LDFLAGS) $(OTA_LDLIBS)
	@echo ""
	@echo "  built: $@"

# ★ 只编 OTA（改 OTA 代码时不必等整个 media_main 重链）
ota: $(OTA_TARGET)

$(MGR_TARGET): $(MGR_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(MGR_OBJS) -o $@ $(LDFLAGS) $(MGR_LDLIBS)
	@echo ""
	@echo "  built: $@"

mgr: $(MGR_TARGET)

# ------------------------------------------------------------------------------
# 目录布局自检（make check-layout）
# ------------------------------------------------------------------------------
#
# ★★ 为什么 wildcard 必须有这个配套检查：
#
#   wildcard 的优点是"新增文件自动生效"，代价是**也自动生效** ——
#   一个放错位置的 .c 会被静默编进某个二进制，而不会有任何提示。
#   反过来，若新增了某个 lib/ 子目录而 wildcard 模式没有覆盖到，
#   那个文件就**永远不被编译**，症状是运行到某条路径才崩
#   （或报 undefined reference，但提示指向调用方而不是"文件没编"）。
#
#   所以这里把两条不变量变成可执行的检查：
#     ① src/ 一级只允许三个 *_main.c（"入口层只做进程管理"由结构强制）
#     ② lib/ 与 src/ 下的每个 .c 都必须属于至少一个进程
#     ③ lib/ 与 src/ 下不允许出现 test_*.c（测试应在 tests/unit/）
#
#   `make` 默认会先跑它（失败即中止），因此结构退化不会拖到运行期。
ALL_LAYOUT_C   := $(shell find $(SRC) $(LIB) -name '*.c' 2>/dev/null | sort)
USED_LAYOUT_C  := $(sort $(SRCS) $(OTA_SRCS) $(MGR_SRCS))
ORPHAN_C       := $(filter-out $(USED_LAYOUT_C),$(ALL_LAYOUT_C))
ENTRY_C        := $(notdir $(wildcard $(SRC)/*.c))
BAD_TEST_C     := $(shell find $(SRC) $(LIB) -name 'test_*.c' 2>/dev/null)

.PHONY: check-layout
check-layout:
	@if [ "$(ENTRY_C)" != "media_main.c mgr_main.c ota_main.c" ]; then \
	    echo "  ✗ src/ 一级只允许三个入口文件（media_main.c/ota_main.c/mgr_main.c），实际："; \
	    echo "      $(ENTRY_C)"; \
	    exit 1; \
	fi
	@if [ -n "$(BAD_TEST_C)" ]; then \
	    echo "  ✗ lib/ 或 src/ 下不允许有测试文件（应在 tests/unit/）："; \
	    echo "      $(BAD_TEST_C)"; \
	    exit 1; \
	fi
	@if [ -n "$(ORPHAN_C)" ]; then \
	    echo "  ✗ 以下源文件不属于任何进程（新增目录忘记加进 wildcard？）："; \
	    echo "      $(ORPHAN_C)"; \
	    exit 1; \
	fi
	@echo "  layout ok: media=$(words $(SRCS)) ota=$(words $(OTA_SRCS)) mgr=$(words $(MGR_SRCS)) sources"

# 排查用：打印三个进程各自编了哪些源文件
.PHONY: show-srcs
show-srcs: check-layout
	@echo "--- media_main ($(words $(SRCS))) ---"; echo $(SRCS) | tr ' ' '\n' | sed 's/^/  /'
	@echo "--- ota_main ($(words $(OTA_SRCS))) ---"; echo $(OTA_SRCS) | tr ' ' '\n' | sed 's/^/  /'
	@echo "--- cam_mgr ($(words $(MGR_SRCS))) ---"; echo $(MGR_SRCS) | tr ' ' '\n' | sed 's/^/  /'

# ------------------------------------------------------------------------------
# IDE 索引（compile_commands.json）
# ------------------------------------------------------------------------------
# 用法：make compile_commands
#
# ★ 为什么需要它：本工程是裸 Makefile，编辑器默认拿不到编译参数，
#   于是"点函数跳转 / 找引用"全都失效（表现为：符号下方没有下划线、
#   F12 无响应）——那是**索引**问题，不是代码问题。
#
# ★ 为什么自己生成而不用 bear：
#   bear 靠拦截编译进程记录命令，要完整跑一遍编译；而本工程的
#   SRCS / CFLAGS / INCLUDES 在 Makefile 里本就是唯一权威，
#   直接翻译成 JSON 即可 —— 秒级生成，且与真实编译逐字一致
#   （不会出现"索引说能跳、实际编不过"的漂移）。
#
# ★ 输出：
#   ① $(ROOT)/compile_commands.json —— 项目自己的索引，始终生成；
#   ② $(WORKSPACE)/compile_commands.json —— 仅当本机存在旧项目的索引时
#      （作者的历史工作区）才额外合并一份；干净 clone 不依赖它。
#
# ★ 何时需要重跑：增删源文件、改 -I/-D、换工具链之后。
#   日常改 .c 内部实现**不需要**（跳转靠的是头文件声明位置）。
compile_commands:
	@echo "  generating compile_commands.json ..."
	@python3 $(APP)/tools/gen_compile_commands.py \
		--cc '$(CC)' \
		--cflags '$(CFLAGS)' \
		--includes '$(INCLUDES)' \
		--directory '$(APP)' \
		--out '$(ROOT)/compile_commands.json' \
		$$( [ -f '$(WORKSPACE)/smart-camera-platform/backend/build/compile_commands.json' ] && \
		   printf -- "--extra-db '%s' --workspace-out '%s'" \
		     '$(WORKSPACE)/smart-camera-platform/backend/build/compile_commands.json' \
		     '$(WORKSPACE)/compile_commands.json' ) \
		$(SRCS) $(OTA_SRCS) $(MGR_SRCS)

# 每个 .c 单独编译成 .o，并把头文件依赖写进 .d（改头文件能触发重编）
$(BUILD_DIR)/%.o: $(ROOT)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(INCLUDES) -MMD -MP -c $< -o $@

# ★★ 第三方源码（cJSON）走【宽松】编译选项，不参与 -Werror 纪律。
#
#   理由：-Werror 是约束【我们自己的代码】的纪律 —— 自己写的警告必须当场修。
#   而第三方代码的警告由上游决定，我们既修不了（一升级就冲突）、
#   也不该为了迁就它去改别人的源码。
#   实测：cJSON.c:599 有 `未使用的变量 'test'`（上游遗留），
#   在 -Werror 下直接编译失败。
#
#   ⚠️ 只放开这一个目录，项目其余代码仍受 -Werror 约束。
#   ⚠️ 模式规则里带路径前缀，比上面那条通用规则更具体 ⇒ make 会优先选它。
$(BUILD_DIR)/app/third_party/cjson/%.o: $(APP)/third_party/cjson/%.c
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -O2 -g -Wall -Wno-unused-variable \
		$(INCLUDES) -MMD -MP -c $< -o $@

-include $(DEPS) $(OTA_OBJS:.o=.d) $(MGR_OBJS:.o=.d)
# ------------------------------------------------------------------------------
# 清理
# ------------------------------------------------------------------------------
clean:
	rm -rf $(BUILD_DIR)/app
	rm -f $(TARGET) $(OTA_TARGET) $(MGR_TARGET)

distclean: clean
	rm -rf $(BUILD_DIR)

# ---- 上板：推到 /userdata（唯一可写分区）----
#
# ★ 为什么还要推 .so：
#   libmd_share.so（移动侦测）是【运行时动态库】，不在板子出厂 rootfs 里
#   （自建 Yocto 镜像和 ALIENTEK 出厂镜像都没有）。
#   而 / 是 squashfs 只读，/usr/lib 写不进去 ⇒ 放 /userdata/lib。
#   可执行文件里的 RPATH 已写成 '$ORIGIN/lib:/userdata/lib:/usr/lib'，
#   media_main 在 /userdata/media_main，$ORIGIN 即 /userdata
#   ⇒ 会自动找到 /userdata/lib/libmd_share.so，不需要设 LD_LIBRARY_PATH。
MD_LIB          := $(APP)/third_party/rockchip_md/lib/libmd_share.so
RKNN_LIB        := $(APP)/third_party/rockchip_rknn/lib/librknnrt.so

push: $(TARGET) $(MD_LIB) $(RKNN_LIB)
	$(ADB) push $(TARGET) /userdata/media_main
	$(ADB) shell 'chmod +x /userdata/media_main'
	$(ADB) shell 'mkdir -p /userdata/lib'
	$(ADB) push $(MD_LIB) /userdata/lib/libmd_share.so
	$(ADB) shell 'chmod 755 /userdata/lib/libmd_share.so'
	$(ADB) push $(RKNN_LIB) /userdata/lib/librknnrt.so
	$(ADB) shell 'chmod 755 /userdata/lib/librknnrt.so'
	@echo "  pushed to /userdata/media_main (+ /userdata/lib/*.so)"

# 后台跑，日志走 cam_log → rsyslogd → /userdata/log/media_main.log 与 debug.log
#
# ★ 校验用 pidof 而不是 `ps | grep -c`：
#   以前写的是 grep -c "[c]am_media"，进程改名成 media_main 后这条永远
#   输出 0 —— 不报错、不失败，看起来像"验证过"，其实什么都没验证。
run: push
	$(ADB) shell 'killall media_main 2>/dev/null; sleep 1'
	$(ADB) shell 'nohup /userdata/media_main >/dev/null 2>&1 &'
	@sleep 2
	@echo "  media_main pid: $$($(ADB) shell pidof media_main | tr -d '\r')"
	@echo "  rtsp://$(BOARD_IP):554/cam/main"

stop:
	$(ADB) shell 'killall media_main 2>/dev/null; true'
	@echo "  stopped"

help:
	@echo "make            交叉编译：media_main + ota_main + cam_mgr"
	@echo "make mgr        只编 cam_mgr"
	@echo "make ota        只编 ota_main"
	@echo "make check-layout  检查 src/ lib/ 结构不变量（默认构建会先跑）"
	@echo "make show-srcs  打印三个进程各自编了哪些源文件"
	@echo "make push       编译并推 media_main 到板子"
	@echo "make run        push + 后台启动"
	@echo "make stop       停掉板上的 media_main"
	@echo "make distclean  清理整个 app/build"
	@echo "make size       看各段大小"
	@echo "make clean      清理对象文件和三个产物"
	@echo ""
	@echo "  可覆盖变量："
	@echo "    BOARD_IP=...  （默认 $(BOARD_IP)）用于打印 RTSP 地址"
	@echo "    ADB='adb -s <serial>'  多设备/走 USB 时指定目标"
	@echo "    CC=...        换工具链"
	@echo "    ALIENTEK_SDK=... 外部交叉工具链 SDK 根目录"
	@echo "    CROSS_PREFIX=... 交叉工具链前缀（默认 $(CROSS_PREFIX)）"
	@echo ""
	@echo "  第三方库："
	@echo "    sh tools/build_speexdsp.sh [--clean|--host]"
	@echo "      （speexdsp 静态库缺失时 make 会自动调用）"
