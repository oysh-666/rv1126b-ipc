#!/bin/sh
# ==============================================================================
# run_unit_tests.sh —— 本项目的全量单元测试（一条命令跑完）
# ==============================================================================
#
# ★ 为什么要有这个脚本：
#
#   本项目此前每次跑测试都是"临时敲一遍 gcc 命令"，导致两个问题：
#     ① **漏跑** —— 改了公共头文件（如 rtcp_nack_buffer.h）后，
#        只跑了"记得起来"的那几个测试，回归覆盖不完整
#     ② **命令不可复现** —— 同一个测试不同时间敲的 include 路径/宏不一致，
#        出现"上次能过这次不过"的假象
#
#   ★ 纪律：**改完公共代码就跑一次本脚本**，全绿才算改完。
#
#   用法：
#     sh tools/run_unit_tests.sh          # 跑全部
#     sh tools/run_unit_tests.sh rtcp     # 只跑名字含 rtcp 的
#
#   ⚠️ 用开发机 gcc（不是交叉工具链）—— 单测是纯逻辑，不需要目标平台。
#      所以**不要**让 app/Makefile 的 CC 覆盖影响这里。
# ==============================================================================

set -u

APP_DIR=$(cd "$(dirname "$0")/.." && pwd)
cd "$APP_DIR" || exit 1

FILTER="${1:-}"
OUT_DIR=/tmp/ut_build
mkdir -p "$OUT_DIR"

# OTA 加密单测需要固定的临时设备密钥（测试专用，绝不使用生产密钥）。
OTA_TEST_DEV_DIR=/tmp/ut_ota_device
OTA_TEST_DEV_PRIV="$OTA_TEST_DEV_DIR/ota_device_private.pem"
OTA_TEST_DEV_PUB="$OTA_TEST_DEV_DIR/ota_device_public.pem"
mkdir -p "$OTA_TEST_DEV_DIR"
if [ ! -s "$OTA_TEST_DEV_PRIV" ] || [ ! -s "$OTA_TEST_DEV_PUB" ]; then
    rm -f "$OTA_TEST_DEV_PRIV" "$OTA_TEST_DEV_PUB"
    openssl genrsa -out "$OTA_TEST_DEV_PRIV" 3072 2>/dev/null
    chmod 600 "$OTA_TEST_DEV_PRIV"
    openssl rsa -in "$OTA_TEST_DEV_PRIV" -pubout -out "$OTA_TEST_DEV_PUB" 2>/dev/null
fi

CC_NATIVE=${CC_NATIVE:-gcc}
CFLAGS="-std=gnu11 -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter -g -O1"

# 需要在交叉编译时链接的库 —— 单测大多不碰 libsrtp/OpenSSL
# ⚠️ 只有 srtp/srtcp 类的测试需要，用 EXTRA_LIBS 单独给
EXTRA_LIBS=""

TOTAL_PASS=0
TOTAL_FAIL=0
TOTAL_SKIP=0
FAILED_NAMES=""
SKIPPED_NAMES=""

# ------------------------------------------------------------------------------
# skip_one <名字> <原因>
# ------------------------------------------------------------------------------
# ★ 为什么"跳过"要显式打出来：
#   这套脚本以前只报"通过/失败"两种结果，于是有 10 个测试文件虽然存在于
#   仓库里，却**没有任何一行引用它们** —— 既不算通过也不算失败，看起来
#   一片绿。显式 SKIP 至少让人知道"这部分没被验证"，而不是误以为覆盖全了。
skip_one()
{
    name="$1"
    reason="$2"

    if [ -n "$FILTER" ]; then
        case "$name" in
            *"$FILTER"*) ;;
            *) return ;;
        esac
    fi

    printf '\n\033[36m=== %s ===\033[0m\n' "$name"
    printf '  \033[33m⊘ 跳过：%s\033[0m\n' "$reason"
    TOTAL_SKIP=$((TOTAL_SKIP + 1))
    SKIPPED_NAMES="$SKIPPED_NAMES $name"
}

# ------------------------------------------------------------------------------
# run_one <名字> <源文件列表> [额外 include 目录...]
# ------------------------------------------------------------------------------
run_one()
{
    name="$1"
    shift
    srcs=""
    incs=""

    # 约定：最后一个参数以前的内容是 .c 文件，其余是 -I 目录
    for arg in "$@"; do
        case "$arg" in
            -I*) incs="$incs $arg" ;;
            *)   srcs="$srcs $arg" ;;
        esac
    done

    # 过滤
    if [ -n "$FILTER" ]; then
        case "$name" in
            *"$FILTER"*) ;;
            *) return ;;
        esac
    fi

    printf '\n\033[36m=== %s ===\033[0m\n' "$name"

    # shellcheck disable=SC2086
    if ! $CC_NATIVE $CFLAGS $incs $srcs -o "$OUT_DIR/$name" $EXTRA_LIBS 2>"$OUT_DIR/$name.err"; then
        printf '  \033[31m✗ 编译失败\033[0m\n'
        sed -n '1,15p' "$OUT_DIR/$name.err"
        TOTAL_FAIL=$((TOTAL_FAIL + 1))
        FAILED_NAMES="$FAILED_NAMES $name(编译)"
        return
    fi

    "$OUT_DIR/$name"
    rc=$?

    if [ "$rc" -eq 0 ]; then
        TOTAL_PASS=$((TOTAL_PASS + 1))
    else
        TOTAL_FAIL=$((TOTAL_FAIL + 1))
        FAILED_NAMES="$FAILED_NAMES $name"
    fi
}

# ==============================================================================
# ⚠️ 【已移除】关卡 1–8 的 WebRTC 单测（2026-10-09）
# ==============================================================================
#
#   原套件（已删）：stun_test / sdp_builder_test / rtcp_test
#   ⇒ 手写 WebRTC 自研栈归档到 app/archive/handwritten-webrtc/，
#     对应源码与测试一起移走，这里不再编译。
#
#   ★ 若将来取回自研栈，把这三个 run_one 块从
#     archive/handwritten-webrtc/README.md 的指引处恢复即可
#     （块内容见 git 历史中的基线提交 5da82d8）。
# ==============================================================================

# ★ 关卡 9：twcc 序号提取（从包字节里反解，含 CSRC 偏移）
#
# ★ 现在只需要一个 include 根 `-I.`（= app/）：工程内头文件一律写
#   相对 app/ 的完整路径（如 "lib/net/rtp/rtp_h264.h"）。
#   以前这里要同时给 -Ilib/net 和 -Ilib/net/rtp，因为 rtp_h264.c 与它
#   的测试用了**两种不同的相对写法** —— 这类“include 前缀与目录层级
#   不一致”的坑，只有在真的用脚本统一编译时才会暴露。
#
# ⚠️ 还要链上 `lib/log/cam_log.c` —— `rtp_h264.c` 里调了 `cam_log_write()`。
#    （这是除 rtcp/sdp 外少数几个会碰日志的模块，所以只有它需要）
run_one twcc_extract_test \
    tools/net/rtp/twcc_extract_test.c \
    lib/net/rtp/rtp_h264.c \
    lib/net/rtp/rtp_twcc_counter.c \
    lib/log/cam_log.c \
    -I. -lpthread

# ==============================================================================
# ⚠️ 【已移除】关卡 9：拥塞控制（GCC）四个套件（2026-10-09）
# ==============================================================================
#
#   原套件（已删）：twcc_test / gcc_delay_test / gcc_rate_test / gcc_pacer_test
#   ⇒ 源码（lib/net/webrtc/bwe/**）已归档，故测试一并移走。
#
#   ★ 注意上面那个 twcc_extract_test 【保留】了 ——
#     它依赖的是 lib/net/rtp/**（rtp_h264 + rtp_twcc_counter），
#     那是 RTSP 在用的模块，未归档。
# ==============================================================================

# ==============================================================================
# 关卡 10：双向音频
# ==============================================================================

# ① Opus 的 RTP 打包（★ 最重要的一条：时间戳增量必须是 960 而不是 320）
#
# ★ 为什么这个测试**不需要 libopus**（设计说明）：
#     `rtp_opus.c` 有意不 include `opus_encoder.h` ——
#     它是纯 RTP 打包逻辑，只需一个常量（时间戳增量）。
#     若 include 了就会间接依赖 libopus 头，宿主机跑单测就得装 libopus-dev
#     —— 而"RTP 头构造对不对"跟 libopus 毫无关系。
#
#   ⚠️ 代价：两边各自定义 FRAME_MS = 20。这个一致性约束由
#      `test_rtp_opus.c` 里的 **编译期 #error** 看守：
#      两边不一致 → 编译直接失败（而不是运行期悄悄错）。
#      ★ 实测有效：把 48000 改成 16000 后，编译就报
#        `#error "RTP 时间戳增量公式错误：应为 帧长(ms) × 48"`。
#
#   ⚠️ 测试文件里 `#include "opus_encoder.h"` 只为拿宏 ——
#      那个头只引 `<stdint.h>`，所以**不需要链 opus_encoder.c**。
run_one rtp_opus_test \
    tools/net/rtp/test_rtp_opus.c \
    lib/net/rtp/rtp_opus.c \
    lib/net/rtp/rtp_twcc_counter.c \
    lib/log/cam_log.c \
    -I. -lm -lpthread

# ② 环形缓冲（采集侧的抖动吸收 —— 保证帧长恒定 320）
#
# ★ 为什么值得单独测：它有两个"错了也能跑、但音质会坏"的语义：
#     ① 满了丢【最老的】（丢最新 → 断续咔哒声，靠耳朵难判断）
#     ② pop 不足量时【一个都不取】（部分取出 → Opus 编码失败）
#   外加环形缓冲的经典 bug 高发区：绕回（wrap-around）时的下标算术。
run_one audio_ring_test \
    tools/audio/audio_ring_test.c \
    lib/media/audio/ring.c \
    -I.

# ==============================================================================
# 关卡 11：OTA 升级
# ==============================================================================

# ⓪ bsdiff 差分还原（OTA 差分升级的基础）
#
# ★★ 本测试**必须用真实 `bsdiff` CLI** 生成补丁，不手工造：
#   BSDIFF40 里有 bzip2 流、有【非标准】的有符号 int64（符号位在最高字节的
#   最高位，而不是补码）、有"往回跳"的负偏移 —— 手工造补丁不可能造对，
#   而且只能验证"我理解的格式"，验证不了"真实 bsdiff 的格式"。
#   一旦两者有偏差，手工测试会过而**现场必然失败**。
#
# ★ 三条最容易漏的覆盖：
#   · **大文件跨 256KB 输出缓冲**（3MB）：缓冲边界的 st_out_used 清零、
#     old_pos 推进等 bug 只在这种规模暴露
#   · **负 z（旧文件往回跳）**：构造"新文件 = 旧文件片段重复两遍"
#     来强制 bsdiff 产生往回跳；符号位解析错会在这里【必然】失败
#   · **14MB 真实规模**：OTA 里的镜像就是这个量级
#
# ★ 需要 -lbz2。缺 bsdiff 命令时测试会 skip（不算失败），
#   但会打印安装提示 —— 因为跳过意味着这部分没有被验证。
run_one bspatch_test \
    third_party/bsdiff/test_bspatch.c \
    third_party/bsdiff/bspatch.c \
    lib/log/cam_log.c \
    -I. -Ithird_party/bsdiff -lbz2 -lpthread

# ① MD5（OTA 包校验 + 分区回读校验的基石）
#
# ★ 为什么先做它：OTA 流程里"包完整"与"分区写对"全靠 MD5 判定，
#   MD5 错了会导致两种极端后果 ——
#     · 假阴性：好包被拒（升级永远失败）
#     · 假阳性：坏镜像被写进槽（设备变砖）
#   所以它必须先用 RFC 1321 官方向量钉死，再让上层依赖它。
#
# ★ 三件事都在测：官方向量 / 分块流式一致性（1..128 每种块长）/
#   大输入（600MB，跨越 512MB 的 32 位长度计数边界）
run_one ota_md5_test \
    tests/unit/ota/test_ota_md5.c \
    lib/ota/ota_md5.c \
    -I.

# ② OTA 包解析 + 分区写入
#
# ★ 两类风险各自有覆盖：
#   · 包解析的越界 —— offset/size 来自网络，必须拒掉越界/溢出；
#     其中"用加法判 offset+size"是个真陷阱（uint32 回绕后看似合法）
#   · 分区回读只算"写入长度"而非整个分区 —— 分区比镜像大，
#     算整分区必然不匹配（旧项目踩过）
run_one ota_pkg_test \
    tests/unit/ota/test_ota_pkg.c \
    tests/unit/ota/ota_test_pkg.c \
    lib/ota/ota_pkg.c \
    lib/ota/ota_crypto.c \
    lib/ota/ota_md5.c \
    lib/log/cam_log.c \
    -I. -lcrypto -lpthread \
    "-DOTA_DEVICE_KEY_PATH=\"${OTA_TEST_DEV_PRIV}\""

# ③ A/B 槽位状态（misc 的 Android bootloader control 块）
#
# ★★ 两条最关键的断言：
#   · `set_active` 必须**同时改 slot_suffix 和 priority** ——
#     旧项目实测：只改 priority 不改 suffix，uboot 的 fit.c 仍按
#     slot_suffix 引导 → "OTA 报成功、重启后版本没变"
#   · 结构必须恰好 32 字节（28 + CRC4）—— 尺寸变了 uboot 就读错位，
#     去引导不存在的 boot_x（表现为"升级后起不来"，极难定位）
#
# ★ `-DOTA_MISC_DEV=...` 把"misc 设备"指向临时文件：
#   宿主机没有 /dev/disk/by-partlabel/misc。
#   ⚠️ 必须传在**编译命令**上而不是在 .c 里 #define ——
#      ota_slot.c 单独编译，看不到测试文件里的宏。
run_one ota_slot_test \
    tests/unit/ota/test_ota_slot.c \
    lib/ota/ota_slot.c \
    lib/log/cam_log.c \
    -I. '-DOTA_MISC_DEV="/tmp/ut_ota_misc.img"' -lpthread

# ④ OTA 包签名验签（★ 安全边界，负例比正例更重要）
#
# ★★ 为什么负例是重点：验签的错误有两种，都是灾难级 ——
#   · 假阴性（好包被拒）→ 设备永远升不了级，现场去查网络/服务端，方向全错
#   · 假阳性（坏包被接受）→ **任意远程代码执行**（OTA 写 boot/rootfs
#     并在重启后执行），这是整个系统的最高风险点
#
# ★ 测试覆盖 8 类负例，其中三条最关键：
#   · 改**包头**（含包头里的 MD5 字段）→ 必须拒绝
#     证明"包头也在签名范围内"；否则攻击者可改包头 MD5 去匹配篡改数据，
#     MD5 校验就形同虚设
#   · 用**另一对私钥**签的包 → 必须拒绝（证明公钥真的参与运算）
#   · 期望型号是包内型号的**前缀**时也必须拒绝
#     （用 strncmp 就会漏过 → "RV1126BX 的固件能刷进 RV1126B"）
#
# ★ 密钥在测试运行时**现场生成**（调 openssl CLI），不复用仓库里的密钥 ——
#   旧项目的私钥曾泄漏进 git 历史，这个教训必须落到做法上。
#
# ★ 需要 -lcrypto（EVP 验签）。
#   ⚠️ 公钥头文件由 `sh tools/gen_ota_keys.sh lib/ota/keys` 生成；
#      未生成时本测试会因找不到 ota/keys/ota_public_key.h 而编译失败 ——
#      这是有意的：**没有密钥就不该能通过验签相关测试**。
run_one ota_verify_test \
    tests/unit/ota/test_ota_verify.c \
    tests/unit/ota/ota_test_pkg.c \
    lib/ota/ota_verify.c \
    lib/ota/ota_pkg.c \
    lib/ota/ota_crypto.c \
    lib/ota/ota_md5.c \
    lib/log/cam_log.c \
    -I. -lcrypto -lpthread \
    "-DOTA_DEVICE_KEY_PATH=\"${OTA_TEST_DEV_PRIV}\""

# ⑤ 升级状态机持久化（断电续升）
#
# ★★ 三条最关键的语义：
#   · **原子写**：必须"写 .tmp + rename"，不能直接 fopen(路径,"w")
#     ——后者先截断再写，掉电就丢全部进度
#   · **非法内容整体拒绝**（不能"尽量解析"）——
#     带着可疑状态续升会**写到错误的槽**，比从头开始危险得多
#   · **DONE 不算"待续升"** —— 否则升级完成重启后
#     会再次触发整个升级流程 → 无限重启循环
run_one ota_state_test \
    tests/unit/ota/test_ota_state.c \
    lib/ota/ota_state.c \
    lib/ota/ota_file.c \
    lib/log/cam_log.c \
    -I. '-DOTA_DIR="/tmp/ut_ota_state_dir"' -lpthread

# ⑥ 固件包下载（HTTP 断点续传）
#
# ★★ 必须起【真实 HTTP 服务器】测，不能只测内部函数 ——
#   本模块的风险全在"与服务器交互"上：
#     · 服务端支不支持 Range（206 vs 200）
#     · 续传时两端对偏移的理解是否一致
#     · 404 时会不会把 HTML 错误页当固件存下来
#   测试自己起两个 python 服务器（一个支持 Range，一个永远返回 200 全量），
#   覆盖 5 类关键场景，其中两条最重要：
#     · **断点超前于文件实际大小**（掉电丢数据）→ 必须下调断点，
#       否则文件中间会出现空洞而"大小看起来正确"
#     · **服务端不支持 Range** → 必须从头重下。
#       若没处理，append 模式会拼出"旧前半段 + 完整新文件"→ 1.5 倍大小
#
# ★ libcurl 的【头文件】与【库】来源不同，这是环境所迫，不是随手写的：
#
#   头文件：本项目 vendored 的 third_party/curl-host/include
#     （来自 Yocto curl-native 8.7.1；宿主没装 libcurl4-openssl-dev）
#
#   库：宿主系统的 /usr/lib/.../libcurl.so.4
#     ⚠️ 不能用 curl-native 的 libcurl.so！它是 OpenSSL 3.0 编译的，
#        而宿主 OpenSSL 是 1.1.1f → 链接时大量
#        `undefined reference to EVP_...@OPENSSL_3.0.0`。
#        宿主自带的 libcurl.so.4.6.0 才是与 OpenSSL 1.1.1 匹配的版本。
#     ⚠️ 宿主只有 libcurl.so.4（运行时），没有 libcurl.so（开发用软链），
#        所以必须写完整路径，不能写 -lcurl。
#
#   ★ 这类"头文件与库来自不同来源"的做法只在单测里可接受；
#     交叉编译（app/Makefile）用的是项目 vendored 的 aarch64 curl 头/库。
CURL_NATIVE_INC="${APP_DIR}/third_party/curl-host/include"
CURL_HOST_LIB=/usr/lib/x86_64-linux-gnu/libcurl.so.4

# 测试用的 HTTP 服务器脚本（Range 行为可控，标准库不支持 Range）
OTA_TEST_SRV=${APP_DIR}/tools/ota_test_http_srv.py
export OTA_TEST_SRV

run_one ota_download_test \
    tests/unit/ota/test_ota_download.c \
    lib/ota/ota_download.c \
    lib/log/cam_log.c \
    -I. -I${CURL_NATIVE_INC} -lpthread \
    ${CURL_HOST_LIB}

# ⑦ 升级流程编排（把各子模块串起来）
#
# ★★ 本测试钉的最重要一条不变量：**任何一步失败，设备仍可启动**。
#   落地为"只有走到 SWITCH 阶段才改 misc 的 slot_suffix"。
#   测试让它失败在每一个可能阶段（下载/校验/写boot/写rootfs），
#   每次都验证 suffix 没被改过 ——
#   若"写 rootfs 失败"时已经切槽，下次启动会引导半成品 → 变砖。
#
# ★ 需要 -D 覆盖三个路径，全部指向 /tmp/ut_ota_agent：
#     OTA_DIR（状态/包/断点的根）、OTA_PART_PREFIX（分区节点前缀，
#     misc 与 boot_b/rootfs_b 都落在这个临时目录）、OTA_CUR_VER_PATH。
#   ★ 其余路径（pkg.bin / dl.state / misc）都由这两个宏派生，
#     不必再列 —— 布局只在一处定义（ota_layout.h）。
#   ⚠️ 必须传在【编译命令行】上：各 .c 单独编译，看不到测试文件里的宏。
#
# ★ 签名需要**与设备端内置公钥配对的那个私钥** ——
#   即 app/lib/ota/keys/ota_private.pem（由 tools/gen_ota_keys.sh 生成）。
#   用一个"别的密钥"签出来的包会被验签拒绝，测试会全线失败。
#   ⚠️ 若该私钥不存在，先跑：sh tools/gen_ota_keys.sh lib/ota/keys
OTA_KEY_DIR=${APP_DIR}/lib/ota/keys

# ★ 本目标额外链接了 ota_diff.c + bspatch + -lbz2（ota_agent 本身不再引用它们，
#   但保留这条链接线没有坏处，且方便在同一目标里扩展差分手测）。
run_one ota_agent_test \
    tests/unit/ota/test_ota_agent.c \
    tests/unit/ota/ota_test_pkg.c \
    lib/ota/ota_agent.c \
    lib/ota/ota_diff.c \
    lib/ota/ota_server.c \
    lib/ota/ota_version.c \
    lib/ota/ota_download.c \
    lib/ota/ota_verify.c \
    lib/ota/ota_pkg.c \
    lib/ota/ota_crypto.c \
    lib/ota/ota_slot.c \
    lib/ota/ota_state.c \
    lib/ota/ota_file.c \
    lib/ota/ota_md5.c \
    third_party/bsdiff/bspatch.c \
    lib/log/cam_log.c \
    -I. -Ithird_party/bsdiff \
    -I${CURL_NATIVE_INC} \
    ${CURL_HOST_LIB} -lcrypto -lbz2 -lpthread \
    '-DOTA_DIR="/tmp/ut_ota_agent"' \
    '-DOTA_PART_PREFIX="/tmp/ut_ota_agent/"' \
    '-DOTA_CUR_VER_PATH="/tmp/ut_ota_agent/fw_version"' \
    "-DOTA_TEST_PRIV_KEY=\"${OTA_KEY_DIR}/ota_private.pem\"" \
    "-DOTA_DEVICE_KEY_PATH=\"${OTA_TEST_DEV_PRIV}\""

# ⑧ 差分升级编排（版本比较 / 回落全量 / 还原校验）
#
# ★★ 四条最关键的语义：
#   · **版本号按数值比**（"1.0.10" > "1.0.9"）—— 字符串比会判反，
#     导致"永远认为已最新"或"反复降级"
#   · **无法差分时必须返回 NEED_FULL 而不是 ERROR** ——
#     读不到当前版本/服务端不可达/还原 MD5 不符都属此类。
#     这是**正常流程的一部分**：差分只是优化，没有它全量一样能升级。
#     若返回错误码，上层会当成"升级失败"而不去走全量 → 设备永远升不了级
#   · ★★ **还原 MD5 不符必须被检出** —— 这是唯一能发现"base 用错"的关口
#     （bsdiff 算法本身不校验 base，用错会静默产出错误结果）
#   · ★★ **base 取当前运行槽**（2026-11 修正，旧设计取备槽）
#     base 版本 = /etc/fw_version，与 base 字节同源；不再有 standby_ver
#
# ★ 需要 -lbz2（bspatch）与 -Ithird_party/bsdiff。
#
# ⚠️ 覆盖的路径必须传在【编译命令行】上（各 .c 单独编译，看不到测试文件的宏）。
#    OTA_TMP_DIR 也覆盖 —— 否则会往真实 /tmp 根下写一堆几十 MB 的临时文件。
# ★★ OTA_DIR **必须**覆盖：差分包与断点状态现在放在
#    持久分区（真实设备上是 /userdata/ota），宿主机上没有 /userdata，
#    不覆盖会让测试往根目录写、或创建出意外的 /userdata 目录。
run_one ota_diff_test \
    tests/unit/ota/test_ota_diff.c \
    tests/unit/ota/ota_test_pkg.c \
    lib/ota/ota_diff.c \
    lib/ota/ota_server.c \
    lib/ota/ota_version.c \
    lib/ota/ota_download.c \
    lib/ota/ota_verify.c \
    lib/ota/ota_pkg.c \
    lib/ota/ota_crypto.c \
    lib/ota/ota_slot.c \
    lib/ota/ota_state.c \
    lib/ota/ota_file.c \
    lib/ota/ota_md5.c \
    third_party/bsdiff/bspatch.c \
    lib/log/cam_log.c \
    -I. -Ithird_party/bsdiff -I${CURL_NATIVE_INC} \
    ${CURL_HOST_LIB} -lcrypto -lbz2 -lpthread \
    '-DOTA_DIR="/tmp/ut_ota_diff"' \
    '-DOTA_PART_PREFIX="/tmp/ut_ota_diff/"' \
    '-DOTA_CUR_VER_PATH="/tmp/ut_ota_diff/fw_version"' \
    '-DOTA_TMP_DIR="/tmp/ut_ota_diff"' \
    '-DOTA_BOOT_IMG_SIZE=524288' \
    "-DOTA_TEST_PRIV_KEY=\"${OTA_KEY_DIR}/ota_private.pem\"" \
    "-DOTA_DEVICE_KEY_PATH=\"${OTA_TEST_DEV_PRIV}\""

# ==============================================================================
# cam_mgr 基础：心跳 / IPC（AF_UNIX DGRAM + SCM_CREDENTIALS）
# ==============================================================================

# ★★ 这几条断言钉的是"身份可信"这个前提 —— 也是选 socket 而不是文件的理由：
#   · 心跳里的 pid 来自**内核**（SCM_CREDENTIALS），不是发送方自己填的
#     → 进程无法冒充别人；测试里断言收到的是发送进程的真实 pid
#   · 发送方**异常退出**（不 close）后，端点名必须能立即重用
#     → 抽象命名空间没有文件节点，崩溃不会留下"卡住下次启动"的残骸
#     这条若失败，说明退回成了文件路径 socket（EADDRINUSE 隐患回来了）
#   · 空转的订阅者不能误报 peer；静默超过阈值必须转 STALE
#   · 畸形包（magic 错 / 长度错）必须被拒且**不计入**"已接受心跳数"
#     （否则一堆垃圾流量会被当成健康信号）
#
# ⚠️ 覆盖两个编译期常量：
#   HB_PEER_TIMEOUT_MS  调到 300ms —— 否则 stale 用例要真等 3.5 秒
#   HB_MGR_NAME         换成测试专用名 —— 免得撞上正在运行的 cam_mgr
run_one hb_test \
    tests/unit/ipc/test_hb.c \
    lib/ipc/hb.c \
    lib/ipc/ipc_unix.c \
    lib/log/cam_log.c \
    -I. -lpthread \
    -DHB_PEER_TIMEOUT_MS=300 \
    '-DHB_MGR_NAME="ut_mgr.hb"'

# ==============================================================================
# OTA 服务端 URL 契约：一个基地址，三个端点
# ==============================================================================

# ★★ 这个套件存在的理由是一个真实的语义冲突：
#      ota.conf 里的 `url=` 先前被两条路径**当成不同的东西** ——
#        差分路径当"服务器基地址"（会拼 /ota/latest、/ota/diff?from=）
#        全量路径当"完整包地址"（原样下载）
#      ⇒ 无论填哪种，总有一条路径是坏的：
#          url=http://ip:8000       → 差分正常，全量下载到目录页
#          url=http://ip:8000/f.pkg → 全量正常，差分去查 /f.pkg/ota/latest
#      ★ 第二种最阴险：**看起来能跑**，但差分每次都静默回落全量，
#        日志只写 "query latest failed, fall back to full"，
#        像服务端没提供包，没人会去怀疑配置。
#
#      修法是把 URL 拼装集中到 ota_server 一处，三条路径共用同一个基地址。
#      所以本套件的核心断言是：**同一个基地址，三种 URL 都正确**。
#
# ★ 另有三类必须钉住的边界：
#   · 尾斜杠必须去掉 —— 否则拼出 "//ota/latest"，部分服务端直接 404
#   · 缓冲区不够时必须**报错**，不能截断 —— snprintf 会静默截断，
#     截出来的仍"像"一个 URL，调用方不检查返回值就会去错误地址下载
#   · 差分的 from 为空必须拒绝 —— 否则服务端按错误 base 生成补丁，
#     要等下载完、还原 MD5 不符时才暴露，离真正原因极远
#
# ★ 对照实验记录：把归一化的 while 循环改成 while(0) →
#   5 条断言失败，报出 'http://h:1//ota/latest' 这类形态。
run_one ota_server_test \
    tests/unit/ota/test_ota_server.c \
    lib/ota/ota_server.c \
    lib/log/cam_log.c \
    -I. -lpthread

# ==============================================================================
# cam_mgr 的进程控制：查找 / 领养 / 启动 / 回收
# ==============================================================================

# ★★ 这个套件是**因为一个真实缺陷**才写的，所以正反两个方向都必须断言：
#    proc_find() 用 /proc/<pid>/comm 找进程，而 comm 只有 15 字节。
#    缺陷版本把匹配写反了（name_matches() 返回 1 表示"匹配"，
#    调用方却 `if (0 != ...) continue;` 把匹配的跳过了）——
#    于是它返回**第一个 comm 不匹配的进程**：
#      · 宿主机上是 pid 1
#      · 板子上同理 ⇒ cam_mgr 把某个随机进程当成 media_main 领养，
#        真正的 media_main 永远起不来，而且重启逻辑可能去 kill 错进程
#
#    只断言"能查到目标"抓不到它（错误版本也会返回一个非零 pid），
#    必须同时断言"查不到的名字要返回 0"：
#      · 错误版本：查不到 → 返回 pid 1      ⇒ 该断言失败
#      · 正确版本：查不到 → 返回 0
#    ★ 对照实验记录：把极性改回去 → 5 条断言失败，报的就是 "got 1"。
#
# ★ 用 fork + prctl(PR_SET_NAME) 造出指定 comm 的子进程，
#   这样不需要为每个名字准备一个二进制，走的却是真实的 /proc 查找路径。
# ★ 覆盖 15 字节截断语义：comm 是内核截断的，测试名全部 ≤15 字符。
run_one proc_ctl_test \
    tests/unit/proc/test_proc_ctl.c \
    lib/proc/proc_ctl.c \
    lib/log/cam_log.c \
    -I. -lpthread

# ==============================================================================
# cam_mgr 的 OTA 生命周期：开机检查 + 槽位确认
# ==============================================================================

# ★★ 这个套件钉的是**开机自启 ota_main** 与**确认槽位**的先后关系，
#    因为两者用的是同一个二进制 + 同一把排它锁：
#      · ota_main 不传参数 = 产品模式（读 ota.conf，有升级就升，成功即重启）
#      · ota_main confirm   = 标记当前槽启动成功（关掉自动回滚计时器）
#      · ota_main 用 flock(/tmp/ota_main.lock) 保证单实例 ——
#        两个实例会互相写坏 pkg.bin / ota_state
#    ⇒ 如果开机检查在 confirm 期间启动，confirm 会拿不到锁而失败，
#      而 cam_mgr 把"confirm 失败"解读为"这版固件不行" → 放 U-Boot 回滚
#      **一个好固件**。所以两者必须串行：确认优先，开机检查等待。
#
# ★ 测试用桩 ota_main（生成的 shell 脚本）真的用 mkdir 抢跨进程锁，
#   把重叠记录成 OVERRUN 行 —— 这样"时序对不对"是被观测的事实，
#   不是从状态变量推断出来的。
#
# ★ 桩还会替换 lib/ota/ota_slot.c：宿主机没有 A/B 分区表，
#   槽位状态必须是可控输入，否则这台状态机的大部分分支根本走不到。
#
# ★ 本套件有 **对照实验记录**（见文件头注释）：
#   · 去掉串行化那行 → 4 条断言失败，其中 e_state 变成 GIVEUP(4)，
#     也就是"一个好固件正在被回滚"（测试真的能抓到该缺陷）
#   · 去掉延迟判定 → 2 条断言失败（grace period 断言有效）
run_one mgr_upgrade_test \
    tests/unit/mgr/test_mgr_upgrade.c \
    src/mgr/mgr_upgrade.c \
    lib/proc/proc_ctl.c \
    lib/ipc/hb.c \
    lib/ipc/ipc_unix.c \
    lib/log/cam_log.c \
    -I. -lpthread

# ==============================================================================
# 基础库与媒体基础设施
# ==============================================================================
#
# ★★ 这一节是补上的**覆盖缺口**（2026-10-18 目录整理时发现）：
#   以下 7 个测试文件此前存在于仓库里、也能编译通过，但
#   **没有任何一行脚本引用它们** —— 既不通过也不失败，跑全量时一片绿。
#   这正是"看起来验证过了"的最危险形态：回归发生时没有任何信号。
#   ⇒ 现在全部注册；跑不起来的 3 个用 skip_one 显式标出原因，
#     宁可显示"未验证"，也不要让它静默消失。

# ① 日志系统（格式化、级别映射、并发、线程名、开关）
#
# 2026-12 重构后 cam_log 走 syslog()，落盘/轮转由板端 rsyslogd 负责。
# 单测通过 cam_log_set_sink() 注入内存收集器，不依赖 /dev/log。
run_one cam_log_test \
    tests/unit/log/test_cam_log.c \
    lib/log/cam_log.c \
    -I. -lpthread

# ② 帧池（采集→编码的零拷贝通道）
#
# ★ 这是整个媒体通路的**所有权中心**：帧 buf 的 alloc/release 一旦有
#   漏放或重复放，表现是"跑几小时后 OOM"或"画面偶发花屏"，
#   现场极难定位。所以它必须有确定性单测。
run_one frame_pool_test \
    tests/unit/media/test_frame_pool.c \
    lib/media/frame/frame_pool.c \
    lib/log/cam_log.c \
    -I. -lpthread

# ③ 帧分发（一条采集流 → RTSP / WebRTC / 录像 多路消费者）
#
# ★ 关键语义：慢消费者不能拖慢快消费者，且**不能丢引用**
#   （丢引用 = 帧池永久泄漏一个 buf）。测试里用桩消费者制造"读得慢"。
run_one frame_fanout_test \
    tests/unit/media/test_frame_fanout.c \
    lib/media/frame/frame_fanout.c \
    lib/media/frame/frame_pool.c \
    lib/log/cam_log.c \
    -I. -lpthread

# ④ 码流队列（编码后的 NAL 队列，RTSP 发送线程的输入）
run_one stream_queue_test \
    tests/unit/media/test_stream_queue.c \
    lib/media/stream/stream_queue.c \
    lib/log/cam_log.c \
    -I. -lpthread

# ⑤ 预录缓冲（事件录像的"回溯 N 秒"）
#
# ★ 语义陷阱在**时间窗口**而不是环形缓冲本身：
#   必须是"保留最近 N 秒"而不是"保留最近 N 帧" —— 帧率变化
#   （白天 25fps / 夜间降帧）时按帧数算会让回溯时长漂移。
run_one prebuf_test \
    tests/unit/media/recorder/test_prebuf.c \
    lib/media/recorder/prebuf.c \
    lib/log/cam_log.c \
    -I. -lpthread -lm

# ⑥ H.264 打包（RTSP 与 WebRTC 共用）
#
# ★ 只需 `-I.`：rtp_h264.c 与测试都已统一写 "lib/net/rtp/rtp_h264.h"。
run_one rtp_h264_test \
    tests/unit/net/rtp/test_rtp_h264.c \
    lib/net/rtp/rtp_h264.c \
    lib/net/rtp/rtp_twcc_counter.c \
    lib/log/cam_log.c \
    -I. -lpthread

# ⑦ 移动侦测（适配层：面积换算 + 比例阈值 + 时序状态机）
#
# ★★ 2026-11-14 换后端后的关键变化：这里链接的是 fake_md.c，
#    不是 third_party/rockchip_md/lib/libmd_share.so。
#
#    原因：真库是 aarch64 二进制，而且 move_detection_init() 内部
#    有【硬件绑定校验】—— 读 /proc/device-tree/compatible 和
#    rockchip-efuse0/nvmem，x86 上恒返回 NULL。
#    链接真库的话 motion_create() 永远失败，一个用例都跑不了。
#
#    fake_md.c 是测试替身（帧间差分 + 包围盒），行为特征与真库对齐：
#    首帧只建参考、有效项连续排列、输出包围盒而非像素数。
#    ⇒ 它能验证 motion.c 的【适配层逻辑】（面积换算/阈值/时序/回调），
#      但验证不了 SDK 算法本身的检出能力 —— 那个只能在板子上用
#      tools/vision/cmp_md.c 配 CDnet 数据集测。
#
#    ⚠️ 加 -Ithird_party/rockchip_md/include：motion.c 要 include
#       "move_detection.h"。这里用的是我们自己的头文件（ABI 已验证与
#       SDK 原版一致），不是 SDK 目录里的那份 —— 项目不再依赖外部路径。
run_one motion_test \
    tests/unit/vision/test_motion.c \
    tests/unit/vision/fake_md.c \
    lib/vision/motion/motion.c \
    lib/log/cam_log.c \
    -I. -Ithird_party/rockchip_md/include -lpthread -lm

# ⑧ NPU 目标检测（YOLOv8 解码 + NMS + armed 状态机）
#
# ★★ 这里链接的是 fake_rknn.c，不是 librknnrt.so。
#
#    原因一：librknnrt.so 是 aarch64 二进制，x86 上链接不了。
#    原因二（更重要）：真库需要 /dev/rknpu，CI/开发机没有。
#    原因三（最关键）：真模型的输出取决于权重 —— 想造一个
#      "两个同类框重叠 80%" 的用例，得先找到一个能产生它的
#      真实图片，不可控。fake_rknn 让输入图像的【首字节】
#      决定输出，用例就能精确指定要测的场景。
#
#    fake_rknn.c 的行为约束（与生产代码的契约）：
#      · 必须返回【两个】输出（bbox + cls）—— npu_detector_create()
#        会拒绝单输出模型并报错，这是刻意的（单输出 int8 量化
#        会把 cls 全量化成 0，见 third_party/rockchip_rknn/README.md）
#      · anchors 布局是【通道优先】：cls[c * anchors + i]
#        —— 写成 [i * ncls + c] 是曾经踩过的 bug，会让 15 个用例失败
#
#    ⇒ 覆盖：创建/校验、armed 窗口、xywh→xyxy 解码、同类 NMS、
#      跨类不抑制、置信度阈值、need/idle 状态机、API 健壮性。
run_one npu_detector_test \
    tests/unit/vision/test_npu_detector.c \
    tests/unit/vision/fake_rknn.c \
    lib/vision/npu/npu_detector.c \
    lib/log/cam_log.c \
    -I. -Ithird_party/rockchip_rknn/include -lpthread -lm

# ==============================================================================
# HTTP 解析（lib/net/http/**）
# ==============================================================================
#
# ★★ 这一组的存在理由（2026-11-01 新增）：
#    `url_decode` 曾在生产路径上带一个**栈越界读** —— 触发方式是
#    `GET /api/%`（不需要认证）。根因是 `strchr(s, c)` 在 c == '\0' 时
#    返回指向终止符的非 NULL 指针，于是"是不是十六进制字符"的判断
#    在字符串结尾处**假阳性**，下一行就去读 p_src[2]。
#
#    ⇒ 这个模块是唯一被【外部输入直接驱动】的解析器：
#      任何能连 8000 端口的机器都能喂它任意字节。
#      所以它必须有确定性单测，而且必须在 ASan 下跑。
run_one http_url_test \
    tests/unit/net/http/test_http_url.c \
    lib/net/http/http_url.c \
    -I. -lpthread

# ② SDP 媒体定位（m-line 下标 + payload type）
#
# ★★ 夹具是**真实抓包**（tests/unit/net/wrtc/offer_fixture.h，
#    由 tools/net/wrtc/gen_offer_fixture.py 从 2026-10-31 实抓的
#    7558 字节 offer 生成）。
#
#    手搓的"最小 SDP"抓不到真正的问题：真实 offer 的 video 段里有
#    **10 条 H264/90000**，而原实现对每条匹配都覆盖出参、
#    没有"第一条就停"的短路 ⇒ 返回最后一条 121，
#    而设备 answer 里协商的是第一条 103。
#
# ⚠️ 用 `-Itests/unit/net/wrtc` 让测试能 `#include "offer_fixture.h"`。
run_one wrtc_sdp_test \
    tests/unit/net/wrtc/test_wrtc_sdp.c \
    lib/net/wrtc/wrtc_sdp.c \
    -I. -Itests/unit/net/wrtc -lpthread

# ②a wrtc 公共小工具（单调时钟 + promise 等待）
#
# ★★★ 这个套件抓到了一个**灾难性 bug**（拆 wist 模块时发现）：
#    原 `wait_finish()` 把「开机以来的毫秒数」当成**相对时长**
#    加到当前墙钟上：
#
#        uint64_t deadline = now_ms() + timeout_ms;     // 开机 2h = 7200000
#        clock_gettime(CLOCK_REALTIME, &ts);
#        ts.tv_sec += deadline / 1000;                  // ← 加的是 7203 秒！
#
#    ⇒ 3 秒超时实际变成「2 小时 + 3 秒」。
#      而那正是注释里声称要防的「永久占住 HTTP 连接线程」——
#      **防护写了，但是坏的**，比没写更危险。
#
# ★ 对照组验证过：把修复还原成原实现后，本套件在用例 [②] **直接卡死**
#   （30 秒被 timeout 杀掉，退出码 143）。
#   修复后 100ms 超时实测 100ms 返回。
run_one wrtc_util_test \
    tests/unit/net/wrtc/test_wrtc_util.c \
    lib/net/wrtc/wrtc_util.c \
    -I. -lpthread

# ②b WebRTC 信令的 JSON 解析与转义（基于 cJSON）
#
# ★★ 这个套件替代了原来 168 行手写的 json_get_string/json_escape。
#    它证明手写版的三个缺陷都被堵住了：
#
#    ① `strstr` 会在**值内部**误命中 key —— 用例 [②] 专门构造
#       "SDP 内容里含 \"sdp\":\"FAKE\"" 的输入
#    ② 输入截断在反斜杠处会越界读 —— 用例 [③]（ASan 下才看得出，
#       所以要另跑一次 -fsanitize=address）
#    ③ `\uXXXX` 丢成 '?' —— 用例 [④] 断言解出 UTF-8 é
#
#    再加本实现自己的约束：
#    ④ **绝不静默截断**长字符串 —— 用例 [⑤]（对照组验证过：改成
#       静默截断后 3 条断言立刻红）
#
# ⚠️ 需要 -Wno-unused-variable：cJSON 上游 print_number() 有 unused 变量。
# ⚠️ 需要 -lm：cJSON 用 floor/fabs。
run_one wrtc_json_test \
    tests/unit/net/wrtc/test_wrtc_json.c \
    lib/net/wrtc/wrtc_json.c \
    third_party/cjson/cJSON.c \
    -I. -Itests/unit/net/wrtc -Wno-unused-variable -lm -lpthread

# ②c 发送速率整形（pacing）的漏桶算法
#
# ★★ 为什么这个套件必须存在
#    pacing 的失败模式是**静默的**：sleep 恒为 0，日志里看不出异常，
#    但整形根本没发生 ⇒ 下游 TWCC 拿到的延迟梯度还是"我们自己的突发节奏"，
#    拥塞控制就是在给错误模型打补丁。
#
#    用例 [⑥] 用**真实发包模型**跑 100 帧
#      （每 33.3ms 来 4 个包，帧内瞬间到齐），
#      断言"每帧最多 1 个包不睡"+"总睡眠 ≈ 字节数/码率"。
#    对照组验证过：把欠账封顶那段删掉后，per-frame 0-sleep 计数立刻 >1，
#    两条断言同时变红。
#
# ★ 纯算法、零 GStreamer 依赖 ⇒ 可在宿主机直接跑（同 wrtc_sdp）。
#   实际调用点在 wrtc_bridge.c 的 RTP 出口 pad probe 里，需板上验证。
run_one wrtc_pace_test \
    tests/unit/net/wrtc/test_wrtc_pace.c \
    lib/net/wrtc/wrtc_pace.c \
    -I. -lpthread

# ②b GCC 拥塞控制（rtpgccbwe 的逐行 C 移植）
#
# ★ 只给 test 一个文件：测试里 `#include` 了 wrtc_gcc.c。
#   原因是被测的 samples_slope() / kalman_update() / lr_update() 都是 static，
#   而**对拍 Rust 自带的 #[cfg(test)] 用例**必须直接调它们。
#   若改成链接，那三个函数就测不到 —— 而它们正是最容易抄错的部分。
#
# ★ -lm 必需：卡尔曼用 sqrt()/pow()，AIMD 用 pow(1.08,·)/exp()/ceil()。
run_one wrtc_gcc_test \
    tests/unit/net/wrtc/test_wrtc_gcc.c \
    -I. -lm

# ③ cJSON vendoring 冒烟测试
#
# ★ 不测 cJSON 本身（它有上游测试套件），只测"抄进来的这份能不能用"：
#   重点验证 SDP 的 \r\n 反转义与 \uXXXX（原手写实现只会打 '?'）。
#
# ⚠️ 需要 -Wno-unused-variable：上游 print_number() 有一个 unused 变量。
# ⚠️ 需要 -lm：cJSON 用 floor/fabs 等。
run_one cjson_smoke_test \
    tests/unit/net/http/test_cjson_smoke.c \
    third_party/cjson/cJSON.c \
    -I. -Wno-unused-variable -lm -lpthread

# ④ HTTP 请求 / 响应 / 路由
#
# ★★ 为什么这三件事必须一起测（而不是拆成三个套件）：
#    它们在真实路径上是连着的：解析 → 匹配 → 填响应 → 序列化。
#    单独测"路由能匹配"没意义 —— 参数得能取出来、查询串得留着、
#    响应得能序列化，缺一个功能就是断的。
#
# ★ 这个套件抓到过一个真 bug：
#    `same_structure()` 返回 1 表示"结构相同"，但调用处写成
#    `if (0 != same_structure(...)) continue;` —— 逻辑反了，
#    于是"相同"被当成"不同"跳过，**冲突检测从未触发过**。
#    ⇒ 重复注册 `/api/candidate/:sid` 与 `/api/candidate/:id` 时
#      后者静默注册成功，但永远命中不了（路由顺序在前者之后）。
#    两条断言同时红才暴露了它。
run_one http_request_test \
    tests/unit/net/http/test_http_request.c \
    lib/net/http/http_request.c \
    lib/net/http/http_response.c \
    lib/net/http/http_router.c \
    lib/net/http/http_url.c \
    -I. -lpthread

# ⑤ 静态文件（路径穿越防护）
#
# ★★ 这个套件把 10 条路径穿越攻击串全过了一遍。
#    之所以能离线穷举，是因为 `http_static_resolve_path()` 是**纯函数**
#    （只做字符串检查，不碰文件系统）—— 这是把它拆成纯函数的直接收益。
#
# ★ 它还锁死了一件结构性的事：`u64_size` 来自 `fstat`，**同时**用作
#    "上限判断"和"Content-Length"。旧实现里这两件事取自不同常量，
#    于是能返回 200 + `Content-Length: 8192` 但只写 4096 字节
#    （浏览器报 ERR_CONTENT_LENGTH_MISMATCH，归档问题 #17）。
run_one http_static_test \
    tests/unit/net/http/test_http_static.c \
    lib/net/http/http_static.c \
    -I. -lpthread

# ⑥ 连接抽象 + 服务端端到端
#
# ★★ 为什么这两个必须一起测：conn 的价值全在"服务端能靠它跑起
#    keep-alive"，单独测 conn 只能证明"我按我以为的顺序调了函数"。
#
# ★ 本套件用**真 socket**（本机回环，不需要网卡），所以能覆盖到 fake
#   覆盖不到的坑：`\r\n\r\n` 的边界、Content-Length 之后残留的字节、
#   keep-alive 第二轮读之前缓冲里有没有上一轮的数据。
#
# ★ 它证明了三件旧实现做不到的事：
#    ① keep-alive 真的复用同一条连接（旧实现写死 `Connection: close`）
#    ② `Expect: 100-continue` 真的回了 100（否则 curl 每次 POST 白等 1 秒）
#    ③ body 缓冲按需分配且复用不越界（旧实现每连接常驻 128 KB）
run_one http_server_test \
    tests/unit/net/http/test_http_server.c \
    lib/net/http/http_conn.c \
    lib/net/http/http_server.c \
    lib/net/http/http_request.c \
    lib/net/http/http_response.c \
    lib/net/http/http_router.c \
    lib/net/http/http_url.c \
    lib/net/http/http_static.c \
    -I. -lpthread

# ==============================================================================
# ⚠️ 需要 FFmpeg 的套件 —— 宿主机无法运行
# ==============================================================================
#
# ★★ 为什么不能"顺手加上"：
#   这三个套件链接的模块（recorder.c / playback.c）直接 include
#   <libavformat/avformat.h> / <libavcodec/avcodec.h>，而这些头与库
#   来自 **aarch64 交叉 sysroot**。单测跑在 x86 宿主机上，
#   拿 aarch64 的 .so 链接会直接失败；宿主机也没装 libav*-dev。
#
# ⇒ 它们属于"板端测试"范畴（交叉编译后在设备上跑），不属于本脚本。
#   ⚠️ 用 skip_one 而不是注释掉：让输出里明确看到"有 3 个套件没跑"，
#     否则又会退化成"看着全绿、其实没覆盖"。
skip_one playback_test    "需要 FFmpeg（仅 aarch64 sysroot 提供），须在板端运行"
skip_one recorder_test    "需要 FFmpeg（仅 aarch64 sysroot 提供），须在板端运行"
skip_one event_rec_test   "需要 FFmpeg（仅 aarch64 sysroot 提供），须在板端运行"

# ==============================================================================
# ⑥-1 日志轮转脚本（rsyslog rotation.sizeLimitCommand，shell 逻辑）
# ==============================================================================
#
# 轮转已从 cam_log 移到 layers/.../cam-logrotate.sh。
# 该脚本在开发机上可直接跑（只操作临时目录），校验：
#   · 保留 4 份备份（.1 ~ .4）
#   · 第 5 次轮转删除最老一份
#   · 不传参数 / 不存在的路径时安全返回 0（不能让 rsyslog 挂起）
ROT_RUN=0
case "cam_logrotate_test" in
    *"$FILTER"*) ROT_RUN=1 ;;
esac
if [ "$ROT_RUN" -eq 1 ]; then
    printf '\n\033[36m=== cam_logrotate_test ===\033[0m\n'
    ROT_DIR=/tmp/ut_cam_logrotate
    ROT_SCRIPT="$APP_DIR/../layers/meta-cam/recipes-support/rsyslog/files/cam-logrotate.sh"
    rm -rf "$ROT_DIR"
    mkdir -p "$ROT_DIR"
    ROT_FAIL=0
    if [ ! -f "$ROT_SCRIPT" ]; then
        printf '  \033[31m✗ 找不到轮转脚本: %s\033[0m\n' "$ROT_SCRIPT"
        ROT_FAIL=1
    else
        # 6 次轮转：当前文件 + .1 ~ .4，.5 不应存在
        for n in 1 2 3 4 5 6; do
            echo "line-$n" > "$ROT_DIR/debug.log"
            sh "$ROT_SCRIPT" "$ROT_DIR/debug.log"
            rc=$?
            if [ "$rc" -ne 0 ]; then
                printf '  \033[31m✗ 第 %d 次轮转退出码 %d\033[0m\n' "$n" "$rc"
                ROT_FAIL=1
            fi
        done
        [ -f "$ROT_DIR/debug.log.1" ] && \
        [ -f "$ROT_DIR/debug.log.4" ] && \
        [ ! -f "$ROT_DIR/debug.log.5" ] || ROT_FAIL=1
        # 最近一次内容应在 .1
        if [ "$(cat "$ROT_DIR/debug.log.1" 2>/dev/null)" != "line-6" ]; then
            ROT_FAIL=1
        fi
        # 最老内容 line-1 应已被删除
        if grep -q "line-1" "$ROT_DIR"/debug.log.* 2>/dev/null; then
            ROT_FAIL=1
        fi
        # 无参数 / 不存在路径：必须安全返回 0
        sh "$ROT_SCRIPT" || ROT_FAIL=1
        sh "$ROT_SCRIPT" "$ROT_DIR/no_such.log" || ROT_FAIL=1
    fi
    rm -rf "$ROT_DIR"
    if [ "$ROT_FAIL" -eq 0 ]; then
        printf '  \033[32m★ 轮转脚本行为正确（.1~.4，最老删除，异常入参返回 0）\033[0m\n'
        TOTAL_PASS=$((TOTAL_PASS + 1))
    else
        printf '  \033[31m✗ 轮转脚本行为异常\033[0m\n'
        TOTAL_FAIL=$((TOTAL_FAIL + 1))
        FAILED_NAMES="$FAILED_NAMES cam_logrotate_test"
    fi
fi

# ==============================================================================
# ⑦ 静态检查：日志必须是纯 ASCII 英文
# ==============================================================================
#
# ★★ 为什么把它放进单测脚本，而不是只在文档里写规范：
#    只写在文档里的约定，三周后就没人记得了。
#    而"日志里混进中文"这类问题**不会**被任何编译器或单测发现 ——
#    编译全绿、单测全绿，现场 grep 却因为 BusyBox 不支持多字节匹配而失效。
#
# ★ 它会真正**让本次运行失败**（进 TOTAL_FAIL），不是只打个警告，
#   因为"警告"在满屏输出里没人看。
#
# ⚠️ 这是静态检查，不需要编译，也没有平台依赖（用 python3 按字节判断）。
printf '\n=== log_ascii_check ===\n'
if sh tools/check_logs.sh > /tmp/ut_build/log_check.txt 2>&1; then
    RESULT=$(grep -oE '全部通过：[0-9]+ 个 \.c 文件' /tmp/ut_build/log_check.txt \
             | head -1)
    printf '  \033[32m★ %s，日志均为纯 ASCII\033[0m\n' "${RESULT:-通过}"
    TOTAL_PASS=$((TOTAL_PASS + 1))
else
    printf '  \033[31m✗ 日志里有中文/非 ASCII\033[0m\n'
    sed -n '/发现/,$p' /tmp/ut_build/log_check.txt | sed -n '1,20p'
    TOTAL_FAIL=$((TOTAL_FAIL + 1))
    FAILED_NAMES="$FAILED_NAMES log_ascii_check"
fi

# ==============================================================================
# 汇总
# ==============================================================================

printf '\n================================================\n'
if [ "$TOTAL_FAIL" -eq 0 ]; then
    printf '  \033[32m★ 通过 %d 个套件\033[0m' "$TOTAL_PASS"
    if [ "$TOTAL_SKIP" -gt 0 ]; then
        printf '（\033[33m跳过 %d 个\033[0m：%s）' "$TOTAL_SKIP" "$SKIPPED_NAMES"
    fi
    printf '\n'
else
    printf '  \033[31m✗ %d 个套件失败（通过 %d）\033[0m\n' "$TOTAL_FAIL" "$TOTAL_PASS"
    printf '    失败：%s\n' "$FAILED_NAMES"
    [ "$TOTAL_SKIP" -eq 0 ] || printf '    跳过：%s\n' "$SKIPPED_NAMES"
fi
printf '================================================\n'

[ "$TOTAL_FAIL" -eq 0 ] || exit 1
exit 0
