#!/bin/bash
# ==============================================================================
#  build_speexdsp.sh —— 交叉编译 vendored SpeexDSP 为 aarch64 静态库
# ==============================================================================
#
#  用法：
#    ./build_speexdsp.sh               交叉编译（默认，aarch64）
#    ./build_speexdsp.sh --host       用宿主 gcc 编（只看逻辑时用，不用于固件）
#    ./build_speexdsp.sh --clean      清掉构建目录再编
#
#  产出：
#    app/third_party/speexdsp-build/libspeexdsp/.libs/libspeexdsp.a
#    （该目录被 .gitignore 忽略 —— 二进制不进仓库）
#
#  ★ 为什么源码进仓库、产物不进：
#    静态库 .a 是 400KB 的二进制，diff 无意义、平台相关、且能从源码复原。
#    仓库只留 1.2.1 的上游源码（含 configure 脚本，与 poky 配方登记的
#    sha256 一致），产物由本脚本重建。
#
#  ★ 为什么还必须留一份 .a 在构建机上：
#    media_main 每次链接都要它。缺了会得到 undefined reference to
#    `speex_preprocess_run` 之类 —— 看不出是"库没编"。所以
#    app/Makefile 里有一处 ifeq 检查，缺库时直接给出"跑这个脚本"的提示。
#
#  ★ 为什么 --enable-static --disable-shared：
#    静态链进 media_main ⇒ 固件里不需要额外的 .so，也不必担心
#    目标板上 LD_LIBRARY_PATH 是否包含它。
# ==============================================================================

set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
APP="$(cd "$SCRIPT_DIR/.." && pwd)"
ROOT="$(cd "$APP/.." && pwd)"
SRC="$APP/third_party/speexdsp"
BUILD="$APP/third_party/speexdsp-build"

ALIENTEK_SDK="${ALIENTEK_SDK:-${ROOT}/../linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk}"
CROSS_BIN="${CROSS_BIN:-${ALIENTEK_SDK}/buildroot/output/alientek_rv1126b/host/bin}"
CROSS="${CROSS_PREFIX:-aarch64-buildroot-linux-gnu-}"

HOST_MODE=0
CLEAN=0

for arg in "$@"; do
    case "$arg" in
        --host)   HOST_MODE=1 ;;
        --clean)  CLEAN=1 ;;
        -h|--help)
            awk 'NR>1 { if ($0 ~ /^# =+$/) n++; if (n >= 3) exit; print }' "$0"
            exit 0
            ;;
        *) echo "未知参数: $arg（用 -h 看用法）" >&2; exit 1 ;;
    esac
done

if [ ! -f "$SRC/configure" ]; then
    echo "✗ 找不到 $SRC/configure —— 源码目录不完整" >&2
    exit 1
fi

if [ "$CLEAN" -eq 1 ]; then
    echo "  清理 $BUILD"
    rm -rf "$BUILD"
fi

mkdir -p "$BUILD"

# ------------------------------------------------------------------------------
# 工具链
# ------------------------------------------------------------------------------
# ★ 必须用与 app/Makefile 相同的工具链：混用会在链接时炸一大片
#   "undefined reference to __atomic_*" / ABI 不匹配之类的错误，
#   而提示完全不指向"你用错编译器了"。
if [ "$HOST_MODE" -eq 1 ]; then
    CC_BIN="gcc"
    AR_BIN="ar"
    RANLIB_BIN="ranlib"
    HOST_ARG=""
    echo "  ⚠️ 宿主模式：产物是 x86_64，不能用于固件"
else
    CC_BIN="$CROSS_BIN/${CROSS}gcc"
    AR_BIN="$CROSS_BIN/${CROSS}ar"
    RANLIB_BIN="$CROSS_BIN/${CROSS}ranlib"
    HOST_ARG="--host=${CROSS%-}"

    if [ ! -x "$CC_BIN" ]; then
        echo "✗ 交叉编译器不存在: $CC_BIN" >&2
        echo "  用 CROSS_BIN=... / CROSS_PREFIX=... 覆盖，或 --host 走宿主编译" >&2
        exit 1
    fi
fi

# ------------------------------------------------------------------------------
# 配置 + 编译
# ------------------------------------------------------------------------------
# ★ 在源码目录【之外】构建（VPATH / out-of-tree）：
#   源码目录保持"上游原样"，随时可以和 tarball 做 diff -r 校验。
#
# ★ --disable-neon：
#     RV1126B 的 Cortex-A53 有 NEON，但 speexdsp 1.2.1 的 neon 汇编
#     路径在 aarch64 下编译会走到 fixed_arm4.h 的 32 位寄存器约束。
#     实测不过；纯 C 路径在降噪这种低频任务上性能足够。
echo "  配置 ($BUILD) ..."
(
    cd "$BUILD"
    CC="$CC_BIN" AR="$AR_BIN" RANLIB="$RANLIB_BIN" \
    "$SRC/configure" \
        $HOST_ARG \
        --enable-static \
        --disable-shared \
        --disable-examples \
        --disable-neon \
        --prefix="$BUILD/out" \
        > "$BUILD/configure.out" 2>&1 || {
            echo "✗ configure 失败，详见 $BUILD/configure.out" >&2
            exit 1
        }
)

echo "  编译 ..."
make -C "$BUILD" -j"$(nproc)" > "$BUILD/build.out" 2>&1 || {
    echo "✗ make 失败，详见 $BUILD/build.out" >&2
    exit 1
}

LIB="$BUILD/libspeexdsp/.libs/libspeexdsp.a"
if [ ! -f "$LIB" ]; then
    echo "✗ 构建完成但没有产出 $LIB" >&2
    exit 1
fi

echo ""
echo "  ✓ $LIB"
echo "    $(du -h "$LIB" | cut -f1)"
