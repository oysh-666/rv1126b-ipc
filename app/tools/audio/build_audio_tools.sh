#!/bin/bash
# ==============================================================================
#  build_audio_tools.sh —— 交叉编译并运行板端音频工具
# ==============================================================================
#
#  用法：
#    ./build_audio_tools.sh                    列出可用工具
#    ./build_audio_tools.sh diag               编译 alsa_diag 并推板运行
#    ./build_audio_tools.sh diag mix           给工具传参数（all/mix/pcm/hw/cap/gain）
#    ./build_audio_tools.sh chain              编译 audio_chain_test 并推板运行
#    ./build_audio_tools.sh chain 5            传参数（秒数）
#    ./build_audio_tools.sh -b diag            只编译，不推板不运行
#    ./build_audio_tools.sh -a                 全部编译（不运行）
#
#  工具说明：
#    diag   alsa_diag       —— ALSA 环境诊断（mixer 控件 / PCM 能力 / 采集电平）
#    chain  audio_chain_test —— 采集 + Opus 编码 全链路验证
#    noise  audio_noise_probe —— 麦克风底噪来源定位（扫增益 / 声道 / ALC）
#    noise  audio_noise_probe —— 麦克风底噪来源定位（扫增益 / 声道 / ALC）
#
#  为什么单独一个脚本（不并入 tools/build.sh）：
#    · tools/build.sh 是【宿主机】测试（本机 gcc + libsrtp native）
#    · 本脚本产物必须在【板端】跑（要访问真实声卡 /dev/snd）
#    → 工具链与运行位置都不同，混在一起会互相干扰
#
#  ★ 依赖：项目 vendored 的 app/third_party/alsa 与 app/third_party/opus
#    （不再读 sources/*/oe-workdir）
# ==============================================================================

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP="$(cd "$SCRIPT_DIR/../.." && pwd)"
ROOT="$(cd "$APP/.." && pwd)"

ALIENTEK_SDK="${ALIENTEK_SDK:-${ROOT}/../linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk}"
CROSS_PREFIX="${CROSS_PREFIX:-${ALIENTEK_SDK}/buildroot/output/alientek_rv1126b/host/bin/aarch64-buildroot-linux-gnu-}"
CC="${CC:-${CROSS_PREFIX}gcc}"

ALSA_DIR="$APP/third_party/alsa"
OPUS_DIR="$APP/third_party/opus"

BOARD_IP="${BOARD_IP:-192.168.0.159}"
BOARD="${BOARD_IP}:5555"
adb_() { adb -s "$BOARD" "$@"; }

# 与 app/Makefile 一致的严格选项 —— 工具也要守纪律
CFLAGS="-std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter"

# ★ 工程内只需一个根（同 app/Makefile）：include 一律写相对 app/ 的完整路径。
INCLUDES="-I$APP \
          -I$ALSA_DIR/include \
          -I$OPUS_DIR/include"

# ★ 两个 -L 都必须给（同 app/Makefile 的理由）：
#   *-dev/usr/lib  → .so 链接符号（-lxxx 找的是它）
#   */usr/lib      → SONAME 实体（libasound.so.2 / libopus.so.0）
LIBS="-L$ALSA_DIR/lib -L$OPUS_DIR/lib -lasound -lopus -lm -lpthread"

CAM_LOG_SRC="$APP/lib/log/cam_log.c"

# 公共库源（两个工具都需要的）
AUDIO_LIB_SRC="$APP/lib/media/audio/capture.c $APP/lib/codec/audio/opus_encoder.c"

# ------------------------------------------------------------------------------
# 依赖检查
# ------------------------------------------------------------------------------

check_deps() {
    local s32_bad=0

    if [ ! -d "$ALSA_DIR/include/alsa" ]; then
        echo "  ❌ 缺少 vendored ALSA 头文件：$ALSA_DIR/include/alsa"
        echo "     修复：确认 app/third_party/alsa 已被完整拷贝（不要改回 sources/*/oe-workdir）"
        s32_bad=1
    fi

    if [ ! -d "$OPUS_DIR/include/opus" ]; then
        echo "  ❌ 缺少 vendored libopus 头文件：$OPUS_DIR/include/opus"
        echo "     修复：确认 app/third_party/opus 已被完整拷贝"
        s32_bad=1
    fi

    return $s32_bad
}

# ------------------------------------------------------------------------------
# 编译
# ------------------------------------------------------------------------------

# build_tool <名字> <主源文件> [额外源文件...]
build_tool() {
    local name="$1"; shift
    local main_src="$1"; shift
    local extra_srcs="$*"
    local out="$APP/build/$name"

    if [ ! -f "$main_src" ]; then
        echo "  ❌ 找不到源码：$main_src"
        return 1
    fi

    if ! $CC $CFLAGS $INCLUDES -o "$out" "$main_src" $extra_srcs $CAM_LOG_SRC $LIBS; then
        echo "  ❌ $name 编译失败"
        return 1
    fi

    echo "  ✅ $name（$(stat -c%s "$out") 字节）"

    # ★ 确认真的链上了需要的库（而不是"碰巧"编过）
    local s32_missing=0
    for lib in libasound; do
        if ! "${CROSS_PREFIX}readelf" -d "$out" 2>/dev/null | grep -q "$lib"; then
            echo "     ⚠️  readelf 没看到 $lib 依赖"
            s32_missing=1
        fi
    done

    return $s32_missing
}

# ------------------------------------------------------------------------------
# 推送 + 运行
# ------------------------------------------------------------------------------

push_and_run() {
    local name="$1"; shift
    local out="$APP/build/$name"
    local board_args="$*"

    echo
    echo "=== 推送 $name ==="
    if ! adb devices | grep -q "^${BOARD}[[:space:]]*device"; then
        adb connect "$BOARD" >/dev/null 2>&1
        sleep 1
    fi
    if ! adb devices | grep -q "^${BOARD}[[:space:]]*device"; then
        echo "  ❌ 连不上 $BOARD" >&2
        return 1
    fi

    adb_ push "$out" "/userdata/$name" 2>&1 | tail -n 1
    adb_ shell "chmod +x /userdata/$name"

    echo "=== 板端库检查 ==="
    adb_ shell 'ls /usr/lib/libasound.so.2 >/dev/null 2>&1 \
                && echo "  ✅ libasound 在" \
                || echo "  ❌ 缺 libasound —— 先刷含 alsa-lib 的固件"; \
                ls /usr/lib/libopus.so.0 >/dev/null 2>&1 \
                && echo "  ✅ libopus 在" \
                || echo "  ❌ 缺 libopus"'

    echo
    echo "=== 运行 $name $board_args ==="
    # ⚠️ 这些工具【只读不写】声卡，不会让板子喇叭出声
    adb_ shell "cd /userdata && ./$name $board_args"

    return 0
}

# ------------------------------------------------------------------------------
# 参数解析
# ------------------------------------------------------------------------------

DO_BUILD_ONLY=0
TOOL=""
TOOL_ARGS=""

while [ $# -gt 0 ]; do
    case "$1" in
        -b|--build-only) DO_BUILD_ONLY=1 ;;
        -a|--all)        TOOL="__all__" ;;
        -h|--help)       sed -n '2,25p' "$0"; exit 0 ;;
        *)
            if [ -z "$TOOL" ]; then
                TOOL="$1"
            else
                TOOL_ARGS="$TOOL_ARGS $1"
            fi
            ;;
    esac
    shift
done

echo
echo "=============================================================="
echo "  板端音频工具（交叉编译）"
echo "=============================================================="
echo "  工具链: $($CC --version | head -1)"
echo

if ! check_deps; then
    exit 1
fi

case "$TOOL" in
    diag)
        build_tool alsa_diag "$SCRIPT_DIR/alsa_diag.c" || exit 1
        if [ "$DO_BUILD_ONLY" -eq 0 ]; then
            push_and_run alsa_diag $TOOL_ARGS
        fi
        ;;

    chain)
        build_tool audio_chain_test "$SCRIPT_DIR/audio_chain_test.c" \
                   "$APP/lib/media/audio/ring.c" \
                   "$APP/lib/media/audio/capture.c" \
                   "$APP/lib/codec/audio/opus_encoder.c" || exit 1
        if [ "$DO_BUILD_ONLY" -eq 0 ]; then
            push_and_run audio_chain_test $TOOL_ARGS
        fi
        ;;

    noise)
        # ★ 不依赖 audio_capture.c —— 自己直接操作 ALSA，
        #   这样才能【独立】扫增益而不受模块内部默认值影响。
        build_tool audio_noise_probe "$SCRIPT_DIR/audio_noise_probe.c" || exit 1
        if [ "$DO_BUILD_ONLY" -eq 0 ]; then
            push_and_run audio_noise_probe $TOOL_ARGS
        fi
        ;;

    __all__)
        build_tool alsa_diag "$SCRIPT_DIR/alsa_diag.c" || true
        build_tool audio_chain_test "$SCRIPT_DIR/audio_chain_test.c" \
                   "$APP/lib/media/audio/ring.c" \
                   "$APP/lib/media/audio/capture.c" \
                   "$APP/lib/codec/audio/opus_encoder.c" || true
        build_tool audio_noise_probe "$SCRIPT_DIR/audio_noise_probe.c" || true
        echo
        echo "  （只编译。指定工具名可推板运行，如：$0 chain）"
        ;;

    "")
        echo "  用法："
        echo "    $0 diag [mix|pcm|hw|cap N|gain]    ALSA 环境诊断"
        echo "    $0 chain [秒数]                    采集+编码全链路验证"
        echo "    $0 noise [秒数|chan|alc|PGA VOL]   底噪来源定位"
        echo "    $0 -a                              全部编译"
        echo "    $0 -b diag                         只编译不运行"
        echo
        echo "  可用工具：diag, chain, noise"
        ;;

    *)
        echo "  ❌ 未知工具：$TOOL（可用：diag, chain）" >&2
        exit 1
        ;;
esac

echo
