#!/bin/bash
# ==============================================================================
#  build.sh —— 一键编译 app/tools 下的【宿主机测试】
# ==============================================================================
#
#  用法：
#    ./build.sh            编译全部并运行
#    ./build.sh srtp       只编 SRTP
#    ./build.sh stun       只编 STUN 全套
#    ./build.sh rtsp       只编 RTSP 协议层
#    ./build.sh rtp        只编 RTP 时间戳
#    ./build.sh -c         只编译，不运行
#    ./build.sh -v         冗余输出（显示完整 gcc 命令）
#
#  设计要点：
#    · 从本脚本所在目录推算路径，所以在哪调用都行
#    · 用与项目一致的严格编译选项（-Werror）
#    · 产物统一放 /tmp/，不污染源码树、不碰 compile_commands.json
# ==============================================================================

set -u

# ------------------------------------------------------------------------------
# 路径
# ------------------------------------------------------------------------------

# 脚本所在目录（= app/tools），无论从哪里调用都能定位
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TOOLS="$SCRIPT_DIR"
APP="$(cd "$TOOLS/.." && pwd)"
LIB="$APP/lib"

OUT_DIR="${TMPDIR:-/tmp}"

# 宿主机原生 gcc（不是交叉工具链）
CC="${CC:-gcc}"

# 与 app/Makefile 一致的严格选项
CFLAGS="-std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter"

# libsrtp 原生构建（meson out-of-tree 产物）
LIBSRTP_NATIVE="/tmp/libsrtp-native"

# ------------------------------------------------------------------------------
# 参数
# ------------------------------------------------------------------------------

TARGET="all"
RUN=1
VERBOSE=0

for arg in "$@"; do
    case "$arg" in
        -c) RUN=0 ;;
        -v) VERBOSE=1 ;;
        srtp|stun|rtsp|rtp|all) TARGET="$arg" ;;
        -h|--help)
            sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "未知参数：$arg（用 -h 看用法）" >&2
            exit 1
            ;;
    esac
done

# ------------------------------------------------------------------------------
# 计数器
# ------------------------------------------------------------------------------

PASS=0
FAIL=0
SKIP=0

# ------------------------------------------------------------------------------
# 工具函数
# ------------------------------------------------------------------------------

c_green()  { printf '\033[32m%s\033[0m' "$1"; }
c_red()    { printf '\033[31m%s\033[0m' "$1"; }
c_yellow() { printf '\033[33m%s\033[0m' "$1"; }
c_cyan()   { printf '\033[36m%s\033[0m' "$1"; }

hr() {
    printf '%s\n' "──────────────────────────────────────────────────────────────"
}

# 编译一个宿主机测试
# 参数： <输出名> <源文件...> -- <额外的 -I/-L/-l 参数...>
# 返回： 0 = 编译成功
build_one() {
    local name="$1"; shift
    local srcs=()
    local extra=()
    local in_extra=0

    for a in "$@"; do
        if [ "$a" = "--" ]; then
            in_extra=1
            continue
        fi
        if [ "$in_extra" -eq 1 ]; then
            extra+=("$a")
        else
            srcs+=("$a")
        fi
    done

    local out="$OUT_DIR/$name"

    if [ "$VERBOSE" -eq 1 ]; then
        echo "  gcc $CFLAGS -o $out ${srcs[*]} ${extra[*]}"
    fi

    if ! "$CC" $CFLAGS -o "$out" "${srcs[@]}" "${extra[@]}" 2>/tmp/build_$$.err; then
        c_red "  ✗ 编译失败"; echo " : $name"
        sed 's/^/      /' /tmp/build_$$.err
        rm -f /tmp/build_$$.err
        return 1
    fi
    rm -f /tmp/build_$$.err
    c_green "  ✓ 编译通过"; echo " : $name"
    return 0
}

# 运行一个测试
# 参数： <可执行文件> [环境变量...]
run_one() {
    local name="$1"; shift
    local out="$OUT_DIR/$name"

    if [ "$RUN" -eq 0 ]; then
        return 0
    fi

    echo
    c_cyan "  ── 运行 $name ──"; echo

    if env "$@" "$out"; then
        c_green "  ✅ $name 通过"; echo
        PASS=$((PASS + 1))
    else
        c_red "  ❌ $name 失败（退出码 $?）"; echo
        FAIL=$((FAIL + 1))
    fi
}

# ------------------------------------------------------------------------------
# SRTP（关卡 1）
# ------------------------------------------------------------------------------

build_srtp() {
    hr
    c_cyan "  关卡 1：SRTP"; echo
    hr

    if [ ! -d "$LIBSRTP_NATIVE" ]; then
        c_yellow "  ⚠ 找不到 $LIBSRTP_NATIVE"
        echo "     先构建 libsrtp 原生版："
        echo "       cd $APP/../sources/libsrtp"
        echo "       meson setup $LIBSRTP_NATIVE -Dtests=enabled \\"
        echo "           -Dcrypto-library=openssl -Dpcap-tests=disabled \\"
        echo "           -Dcrypto-library-kdf=disabled"
        echo "       ninja -C $LIBSRTP_NATIVE"
        SKIP=$((SKIP + 1))
        return
    fi

    if build_one srtp_session_test \
            "$TOOLS/net/srtp/srtp_session_test.c" \
            "$LIB/net/srtp/srtp_session.c" \
            -- -I"$LIB/net/srtp" \
               -I"$LIBSRTP_NATIVE/include" \
               -L"$LIBSRTP_NATIVE" -lsrtp2 -lcrypto; then
        run_one srtp_session_test "LD_LIBRARY_PATH=$LIBSRTP_NATIVE"
    fi
}

# ------------------------------------------------------------------------------
# STUN（关卡 2）
# ------------------------------------------------------------------------------

build_stun() {
    hr
    c_cyan "  关卡 2：STUN"; echo
    hr

    local STUN_DIR="$TOOLS/net/webrtc/stun"
    local STUN_SRC="$LIB/net/webrtc/stun"

    # ① 向量单测
    if build_one stun_test \
            "$STUN_DIR/stun_test.c" \
            "$STUN_SRC/stun_message.c" \
            -- -I"$STUN_SRC"; then
        run_one stun_test
    fi

    # ② 环回端到端
    if build_one stun_server_probe \
            "$STUN_DIR/stun_server_probe.c" \
            "$STUN_SRC/stun_server.c" \
            "$STUN_SRC/stun_message.c" \
            -- -I"$STUN_SRC" -lpthread; then
        run_one stun_server_probe
    fi

    # ③ 纯服务器（只编译，不自动运行 —— 它是常驻进程）
    build_one stun_server_daemon \
        "$STUN_DIR/stun_server_daemon.c" \
        "$STUN_SRC/stun_server.c" \
        "$STUN_SRC/stun_message.c" \
        -- -I"$STUN_SRC" -lpthread
}

# ------------------------------------------------------------------------------
# RTSP 协议层（宿主机跑）
# ------------------------------------------------------------------------------

build_rtsp() {
    hr
    c_cyan "  RTSP 协议层"; echo
    hr
    local RTSP_SRC="$LIB/net/rtsp"

    # ★ 为什么加 -ffunction-sections / -Wl,--gc-sections：
    #   rtsp_protocol.c 里除了本次要测的两个纯函数，还有几个
    #   【需要 socket / 线程】的函数（build_sdp 会去扫码流队列、
    #   parse_request 会解析 Range……）。本单测不引用它们，
    #   靠函数级 GC 把这些未引用函数（连同其外部依赖符号）
    #   整段剔除 —— 于是这个单测【只依赖 libc】。
    #
    #   ⚠️ 若关掉这两个选项，链接会报
    #      rtsp_playback_parse_range / rtp_extract_sps_pps 未定义（
    #      （它们属于被剔除的那几个函数）。
    if build_one test_rtsp_protocol \
            "$TOOLS/net/rtsp/test_rtsp_protocol.c" \
            "$RTSP_SRC/rtsp_protocol.c" \
            "$APP/lib/log/cam_log.c" \
            -- -I"$APP" -I"$RTSP_SRC" \
               -ffunction-sections -fdata-sections -Wl,--gc-sections \
               -lpthread; then
        run_one test_rtsp_protocol
    fi
}

# ------------------------------------------------------------------------------

build_rtp() {
    hr
    c_cyan "  RTP 打包（时间戳）"; echo
    hr

    # ★ 测的是什么：时间戳必须来自采集 PTS，而不是"发送帧计数"。
    #   核心断言 —— 丢一帧之后相邻包的时间戳差是 6000 刻（2 个帧间隔），
    #   不是 3000。用合成时钟时时间轴会被压缩，录出来的文件变短且不报错。
    #
    # ★ 同样用 -ffunction-sections / gc-sections：rtp_h264.c 里
    #   分片 / 发包相关函数在本单测中未被引用，靠 GC 剔除后可只依赖 libc。
    if build_one test_rtp_timestamp \
            "$TOOLS/net/rtp/test_rtp_timestamp.c" \
            "$LIB/net/rtp/rtp_h264.c" \
            "$APP/lib/log/cam_log.c" \
            -- -I"$APP" -I"$LIB/net/rtp" \
               -ffunction-sections -fdata-sections -Wl,--gc-sections \
               -lpthread; then
        run_one test_rtp_timestamp
    fi
}

# ------------------------------------------------------------------------------
# 移动侦测：【这里不再有宿主机目标】
# ------------------------------------------------------------------------------
#
# ★★ 2026-11-14 起，移动侦测无法在 x86 上离线评估。
#
#    生产后端换成了 Rockchip 的 libmd_share.so（third_party/rockchip_md/）。
#    那个库是 aarch64 二进制，而且 move_detection_init() 内部有
#    【硬件绑定校验】—— 读 /proc/device-tree/compatible 和
#    rockchip-efuse0/nvmem，x86 上恒返回 NULL。
#    ⇒ 链接它的程序在宿主机上根本跑不起来，编出来也没意义。
#
#    ⇒ 生产算法的评估改为【上板】：
#         tools/vision/cmp_md.c          同进程跑 SDK 与适配层，喂同一块缓冲
#         tools/vision/prep_ds_payload.sh 在 x86 上把 CDnet 序列压成小灰度帧
#         tools/vision/cmp_md_report.py  生成 Excel 报告
#      完整流程见 tools/vision/README.md。
#
#    ⇒ 旧背景减除算法的离线评估工具（motion_eval / run_cdnet_eval.sh /
#      make_report.py）已随算法一起归档到
#         archive/vision-motion-bgsub/tools/
#      它们是那份实现的对照参考，不再参与本项目构建。

# ------------------------------------------------------------------------------
# main
# ------------------------------------------------------------------------------

echo
echo "=============================================================="
echo "  app/tools 宿主机测试"
echo "=============================================================="
echo "  工具链   : $("$CC" --version | head -1)"
echo "  产物目录 : $OUT_DIR"
echo "  运行测试 : $([ "$RUN" -eq 1 ] && echo 是 || echo 否)"
echo

case "$TARGET" in
    srtp) build_srtp ;;
    stun) build_stun ;;
    rtsp) build_rtsp ;;
    rtp) build_rtp ;;
    all)
        build_srtp
        echo
        build_stun
        echo
        build_rtsp
        echo
        build_rtp
        ;;
esac

echo
hr
if [ "$RUN" -eq 1 ]; then
    if [ "$FAIL" -eq 0 ]; then
        c_green "  全部通过"; echo "（$PASS 个测试，跳过 $SKIP）"
    else
        c_red "  失败 $FAIL 个"; echo "（通过 $PASS，跳过 $SKIP）"
    fi
else
    echo "  只编译，未运行"
fi
hr
echo

[ "$FAIL" -eq 0 ]
