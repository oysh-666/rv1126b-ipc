#!/usr/bin/env bash
# ==============================================================================
#  sync_gst_sysroot.sh —— 把 GStreamer 的【头文件 + 链接库】同步进项目
# ==============================================================================
#
#  ★★★ 为什么需要这个脚本
#
#  项目纪律（从第一天就定的）：**不允许依赖项目外的 SDK**，
#  用到的东西必须拷到当前项目下。而 GStreamer 之前是唯一违反这条的：
#
#      GST_SYSROOT = $(ROOT)/../linux6.1_sdk_rv1126b/.../sysroot   ← 越界
#
#  后果（真实风险）：
#    · 换一台机器 / 别人 clone 下来 → 项目编不了
#    · SDK 目录被清理/升级 → 项目静默编不了，且报错看不出原因
#    · 一年后回看"这段代码依赖哪个版本的 glib"，无从追溯
#
#  ⇒ 把编译期真正用到的东西拷进 app/third_party/gst-sysroot/，
#    Makefile 只指向项目内路径。
#
#  ★ 与 speexdsp 的区别（重要）
#
#      speexdsp：third_party/speexdsp/ 放源码，产物由 build_speexdsp.sh 重建
#      GStreamer：**没有源码**（我们不用它的源码，只用预编译产物）
#
#    ⇒ 这里拷的是二进制 + 头文件，**两者都进仓库**。
#      这也是为什么要在根 .gitignore 里对 *.so 开一个例外。
#
#  ★ 为什么不用 pkg-config
#
#  原来 Makefile 用 buildroot 的 pkg-config + PKG_CONFIG_SYSROOT_DIR 生成
#  flags。但 pkg-config 二进制本身也在 SDK 里 —— 拷走 flags 依赖，
#  却留下工具依赖，等于只解决一半。
#
#  ⇒ 改成硬编码 -I/-L/-l（与 FFMPEG / RGA / SPEEXDSP 的写法一致）。
#    好处：vendored 后路径固定且短，且**零外部工具依赖**。
#
#  ★ 拷什么：不是"看着像 GStreamer 的都拷"
#
#  从 libgstwebrtc-1.0 / libgstapp-1.0 / libgstreamer-1.0 出发，
#  递归解析 DT_NEEDED 得到**完整传递闭包**（19 个库）。
#  少了任何一个，链接或运行期就会缺库 —— 而且症状往往出现在
#  看起来无关的地方（比如 libgstapp 缺 libgstvideo，报错却是
#  "undefined reference to gst_video_info_from_caps"）。
#
#  ⚠️ 不拷 glibc（libc/libm/libpthread/ld-linux）：
#     它们由交叉工具链自带，不属于第三方库。拷了反而会搞坏工具链。
#
#  用法：
#      sh app/tools/sync_gst_sysroot.sh                 # 从默认 SDK 同步
#      sh app/tools/sync_gst_sysroot.sh --sdk <path>    # 指定别的 sysroot
#      sh app/tools/sync_gst_sysroot.sh --check         # 只校验，不写文件
#
# ==============================================================================

set -euo pipefail

# ------------------------------------------------------------------ 路径

APP="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ROOT="$(cd "${APP}/.." && pwd)"

DST="${APP}/third_party/gst-sysroot"

# 外部工具链/SDK（不随仓库分发）：默认与项目同级，可用 ALIENTEK_SDK=... 覆盖
ALIENTEK_SDK="${ALIENTEK_SDK:-${ROOT}/../linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk}"

# 默认源：ALIENTEK 出厂 buildroot 的 sysroot
DEFAULT_SDK="${ALIENTEK_SDK}/buildroot/output/alientek_rv1126b/host/aarch64-buildroot-linux-gnu/sysroot"
SRC_SYSROOT="${GST_SRC_SYSROOT:-${DEFAULT_SDK}}"

# readelf 用于递归解析 DT_NEEDED（用交叉工具链自带的那个）
READELF="${ALIENTEK_SDK}/buildroot/output/alientek_rv1126b/host/bin/aarch64-buildroot-linux-gnu-readelf"

# ------------------------------------------------------------------ 参数

MODE="sync"
while [ $# -gt 0 ]; do
    case "$1" in
        --sdk)    SRC_SYSROOT="$2"; shift 2 ;;
        --check)  MODE="check";     shift   ;;
        -h|--help)
            sed -n '2,60p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *)  echo "未知参数: $1（用 --help 看用法）" >&2; exit 2 ;;
    esac
done

# ------------------------------------------------------------------ 清单

# 头文件目录（相对 <sysroot>/usr）
#   ★ 只列 **编译期真正 include 到** 的：
#     gstreamer-1.0 → gst/gst.h 等
#     glib-2.0      → glib.h / gmain.h ...
#     libmount/blkid→ gio 头文件的传递依赖（gst.h → gst/gst.h → gio.h）
#   ⚠️ 不要列 usr/include 本身（302MB，含整份 libc 头），
#      那些由交叉工具链自带。
INC_DIRS=(
    "include/gstreamer-1.0"
    "include/glib-2.0"
    "include/libmount"
    "include/blkid"
)

# glibconfig.h 不在 include/ 下，是配置期生成的、带 ABI 参数的
# （G_BYTE_ORDER / gsize 宽度 / G_HAVE_* 等），**必须与 .so 同批**
GLIBCONFIG="lib/glib-2.0/include/glibconfig.h"

# 库起始点（递归闭包的根）
SEED_LIBS=(
    "libgstwebrtc-1.0"
    "libgstapp-1.0"
    "libgstreamer-1.0"
)

# 这些不是"第三方库"，由交叉工具链提供，绝不拷贝
SKIP_PREFIX=(
    "libc.so" "libm.so" "libpthread" "libdl.so" "librt.so"
    "libresolv" "ld-linux" "libgcc_s" "libstdc++"
)

# ------------------------------------------------------------------ 函数

die() { echo "错误: $*" >&2; exit 1; }
info() { echo "  $*"; }
head2() { echo; echo "=== $* ==="; }

# 递归解析 DT_NEEDED，输出闭包里每个库的"基名"（不含 .so.X）
resolve_closure() {
    local -A seen=()
    local -a order=()

    _walk() {
        local name="$1"
        [ -n "${seen[$name]:-}" ] && return 0
        seen[$name]=1
        order+=("$name")

        local soname="$name.so.0"
        local path="${SRC_SYSROOT}/usr/lib/${soname}"
        # SONAME 未必是 .so.0（如 libffi.so.8 / libmount.so.1）
        if [ ! -e "$path" ]; then
            path=""
            local cand
            for cand in "${SRC_SYSROOT}"/usr/lib/"${name}".so.*; do
                # 跳过符号链接，只要能读到动态段就行
                [ -e "$cand" ] && { path="$cand"; break; }
            done
        fi
        [ -n "$path" ] || { echo "WARN: 找不到 ${name}" >&2; return 0; }

        local dep
        while IFS= read -r dep; do
            [ -n "$dep" ] || continue
            local skip=0 p
            for p in "${SKIP_PREFIX[@]}"; do
                case "$dep" in "$p"*) skip=1; break ;; esac
            done
            [ "$skip" = 1 ] && continue
            # libX.so.0 / libX.so.8 / libX.so.2.1.0 → libX
            _walk "$(echo "$dep" | sed -E 's/\.so(\.[0-9]+)*$//')"
        done < <("$READELF" -d "$path" 2>/dev/null | sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p')
    }

    local s
    for s in "${SEED_LIBS[@]}"; do _walk "$s"; done
    printf '%s\n' "${order[@]}"
}

# ------------------------------------------------------------------ 前置检查

[ -d "$SRC_SYSROOT" ] || die "源 sysroot 不存在: $SRC_SYSROOT"
[ -x "$READELF" ]     || die "readelf 不存在: $READELF"

head2 "源 sysroot"
info "$SRC_SYSROOT"
head2 "目标"
info "$DST"

# ------------------------------------------------------------------ 解析闭包

head2 "解析依赖闭包"
mapfile -t CLOSURE < <(resolve_closure)
info "共 ${#CLOSURE[@]} 个库"

# ------------------------------------------------------------------ 校验模式

if [ "$MODE" = "check" ]; then
    head2 "校验 vendored 目录完整性"
    miss=0
    for d in "${INC_DIRS[@]}"; do
        [ -d "${DST}/usr/${d}" ] || { echo "缺目录: usr/${d}"; miss=$((miss+1)); }
    done
    [ -f "${DST}/usr/${GLIBCONFIG}" ] || { echo "缺文件: usr/${GLIBCONFIG}"; miss=$((miss+1)); }
    for lib in "${CLOSURE[@]}"; do
        [ -e "${DST}/usr/lib/${lib}.so" ] || { echo "缺库: ${lib}.so"; miss=$((miss+1)); }
        [ -e "${DST}/usr/lib/${lib}.so.0" ] || \
        ls "${DST}/usr/lib/${lib}".so.* >/dev/null 2>&1 || \
            { echo "缺 SONAME: ${lib}.so.*"; miss=$((miss+1)); }
    done
    if [ "$miss" = 0 ]; then
        echo "✅ 完整"
        exit 0
    else
        echo "❌ ${miss} 处缺失 —— 运行: sh app/tools/sync_gst_sysroot.sh"
        exit 1
    fi
fi

# ------------------------------------------------------------------ 拷贝

mkdir -p "${DST}/usr/include" "${DST}/usr/lib"

head2 "拷贝头文件"
for d in "${INC_DIRS[@]}"; do
    src="${SRC_SYSROOT}/usr/${d}"
    [ -d "$src" ] || die "缺头文件目录: $src"
    mkdir -p "$(dirname "${DST}/usr/${d}")"
    cp -a "$src" "${DST}/usr/${d}"
    info "$d"
done

head2 "拷贝 glibconfig.h"
mkdir -p "${DST}/usr/$(dirname "$GLIBCONFIG")"
cp -a "${SRC_SYSROOT}/usr/${GLIBCONFIG}" "${DST}/usr/${GLIBCONFIG}"
info "$GLIBCONFIG"

head2 "拷贝链接库"
copied=0
for lib in "${CLOSURE[@]}"; do
    # 三个形态都要：
    #   libX.so          → 给 -lX 用（链接期）
    #   libX.so.0        → 给 DT_NEEDED 用（运行期）
    #   libX.so.0.2413.0 → 真实文件
    got=0
    for f in "${SRC_SYSROOT}"/usr/lib/"${lib}".so "${SRC_SYSROOT}"/usr/lib/"${lib}".so.*; do
        if [ -e "$f" ] || [ -L "$f" ]; then
            cp -a "$f" "${DST}/usr/lib/"
            got=1
        fi
    done
    if [ "$got" = 1 ]; then
        info "$lib"
        copied=$((copied+1))
    else
        echo "WARN: 未拷到 $lib" >&2
    fi
done

# ------------------------------------------------------------------ 收尾

head2 "结果"
info "库: ${copied}/${#CLOSURE[@]}"
info "体积: $(du -sh "$DST" | cut -f1)"
echo
echo "下一步:"
echo "  1) make -C app clean && make -C app       # 重新编译验证"
echo "  2) sh app/tools/sync_gst_sysroot.sh --check  # 随时校验完整性"
