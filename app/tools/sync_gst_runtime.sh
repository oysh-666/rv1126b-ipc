#!/usr/bin/env bash
# ==============================================================================
#  sync_gst_runtime.sh —— 把 GStreamer 的【运行期插件 + 依赖库】同步进项目
# ==============================================================================
#
#  ★★★ 为什么运行期也要 vendored
#
#  项目纪律：不允许依赖项目外的 SDK。GStreamer 有【两套】需要：
#
#      编译期（链接）  libgstwebrtc-1.0.so 等 7 个  → third_party/gst-sysroot/
#      运行期（插件）  webrtcbin/nice/opus 等 21 个  → third_party/gst-runtime/
#
#  两者不是一回事，**不能互相替代**：
#    · 编译期只需要能链接的 .so（符号表够用）
#    · 运行期需要的是【可 dlopen 的插件】，且元素实现全在插件里
#      （比如 webrtcbin 元素只在 libgstwebrtc.so 里，链接库中没有）
#
#  ⚠️ 缺插件的症状是"编译完全正常，运行时 gst_element_factory_make 返回 NULL"，
#     报错离真实原因很远 —— 这类问题排查成本极高，所以清单要精确。
#
#  ★ 插件清单怎么来的（不是猜的）
#
#  第一版曾漏掉 libgstvideoparsersbad.so，以为是 good/base 里的 —— 实际
#  h264parse 在 bad 包。教训：**按元素名反查插件，不能按插件名猜**：
#
#      strings <插件>.so | grep -x 'h264parse'
#
#  ★ 依赖闭包用 readelf 递归解析 DT_NEEDED
#
#  和 sync_gst_sysroot.sh 同一套方法。少了任何一个库，
#  症状往往出现在看起来无关的地方。
#
#  ⚠️ 绝不拷贝 glibc 本体
#     出厂 rootfs 的 libc 需要 GLIBC_2.41，板子是 2.39 —— 拷了必然崩。
#     而且这类"同名库版本更高"的覆盖最隐蔽：加载器报出的
#     是与真实原因无关的符号错误。
#
#  用法：
#      bash app/tools/sync_gst_runtime.sh                 # 从默认 rootfs 同步
#      bash app/tools/sync_gst_runtime.sh --src <rootfs>  # 指定别的 rootfs
#      bash app/tools/sync_gst_runtime.sh --check         # 只校验完整性
#
# ==============================================================================

set -euo pipefail

APP="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ROOT="$(cd "${APP}/.." && pwd)"
DST="${APP}/third_party/gst-runtime"

# 出厂 rootfs（GStreamer 运行时来源）
DEFAULT_SRC="${ROOT}/../rootfs_analyze"
SRC_ROOTFS="${GST_SRC:-${DEFAULT_SRC}}"

MODE="sync"
while [ $# -gt 0 ]; do
    case "$1" in
        --src)   SRC_ROOTFS="$2"; shift 2 ;;
        --check) MODE="check";    shift   ;;
        -h|--help)
            sed -n '2,50p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *)  echo "未知参数: $1（用 --help 看用法）" >&2; exit 2 ;;
    esac
done

die()  { echo "错误: $*" >&2; exit 1; }
info() { echo "  $*"; }
head2(){ echo; echo "=== $* ==="; }

# ------------------------------------------------------------------ 清单
#
# ⚠️ 这份清单与 deploy_gst_runtime.sh 曾经各有一份 —— 现在只有这一份，
#    deploy 脚本直接读 vendored 目录，不再自己算闭包。
#    ⇒ 改插件清单只改这里一处。

WANT_PLUGINS=(
    # ---- 核心：WebRTC 会话 ----
    libgstwebrtc.so        # webrtcbin
    libgstnice.so          # nicesrc / nicesink
    libgstsrtp.so          # srtpenc / srtpdec
    libgstdtls.so          # dtlsenc / dtlsdec / dtlssrtpenc / dtlssrtpdec / demux
    libgstsctp.so          # sctpenc / sctpdec

    # ---- RTP 打包 / 解包 ----
    libgstrtp.so           # rtph264pay / rtpopuspay / rtpopusdepay / rtpulpfec*
    libgstrtpmanager.so    # rtpbin / rtprtxsend / rtprtxreceive / rtpsession

    # ---- 视频 ----
    libgstvideoparsersbad.so   # ★ h264parse / h265parse（在 bad 里，不在 good/base）
    libgstvideoconvertscale.so # videoconvert / videoscale

    # ---- 音频（双向必需）----
    libgstopus.so              # opusenc / opusdec
    libgstaudioconvert.so      # audioconvert
    libgstaudioresample.so     # audioresample
    libgstaudioparsers.so      # opusparse 等
    libgstalsa.so              # alsasrc / alsasink（硬件出入口）
    libgstvolume.so            # volume

    # ---- 与我们代码的接口 ----
    libgstapp.so               # appsrc / appsink

    # ---- 基础元素（管道必备）----
    libgstcoreelements.so      # queue / capsfilter / funnel / fakesink ...
    libgstplayback.so
    libgsttypefindfunctions.so
)

# 调试用插件（命令行验证阶段很有用，运行时非必需）
#   ★ 也一并 vendored：它们是排查"为什么没声音"的第一手工具，
#     而排查往往发生在没有 SDK 的现场。
WANT_PLUGINS_DEBUG=(
    libgstaudiotestsrc.so
    libgstvideotestsrc.so
)

# 命令行工具（验证 / 排障）
WANT_BINS=(gst-inspect-1.0 gst-launch-1.0 gst-discoverer-1.0 gst-typefind-1.0)

# 绝不拷贝：出厂 glibc 需 GLIBC_2.41，板子只有 2.39
#
# ⚠️ 这个正则踩过坑：第一版写的是 `^(libc|...|ld-linux)\.so`，
#    结果 `ld-linux-aarch64.so.1` **没匹配上**（它是 `ld-linux-aarch64`
#    再跟 `.so.1`，不是 `ld-linux.so`）⇒ 动态加载器被拷进项目。
#
#    ★ 拷了 ld-linux 的后果不是"多一个文件"，而是：一旦有人把它
#      塞进 LD_LIBRARY_PATH 的搜索路径，就可能加载**错误版本的解释器**,
#      症状是进程启动即崩，报错与真实原因完全无关。
#
#    ⇒ 用前缀 + 后缀双重判断，覆盖所有形态：
#        libc.so.6 / libm.so.6 / libmvec.so.1
#        ld-linux-aarch64.so.1 / ld-2.41.so
NEVER_COPY_PREFIX=(
    libc.so libm.so libmvec.so
    libpthread.so libdl.so librt.so libresolv.so
    ld-linux ld-
)

# ------------------------------------------------------------------ 检查

[ -d "$SRC_ROOTFS" ] || die "源 rootfs 不存在: $SRC_ROOTFS"
[ -d "${SRC_ROOTFS}/usr/lib/gstreamer-1.0" ] || \
    die "源里没有 GStreamer 插件目录: ${SRC_ROOTFS}/usr/lib/gstreamer-1.0"

READELF="$(command -v readelf)" || die "找不到 readelf"

head2 "源 rootfs"
info "$SRC_ROOTFS"
head2 "目标"
info "$DST"

# ------------------------------------------------------------------ 校验模式

if [ "$MODE" = "check" ]; then
    head2 "校验 vendored 运行时完整性"
    miss=0; total=0
    for p in "${WANT_PLUGINS[@]}" "${WANT_PLUGINS_DEBUG[@]}"; do
        total=$((total+1))
        [ -f "${DST}/gstreamer-1.0/${p}" ] || { echo "缺插件: ${p}"; miss=$((miss+1)); }
    done
    for b in "${WANT_BINS[@]}"; do
        total=$((total+1))
        [ -x "${DST}/bin/${b}" ] || { echo "缺工具: ${b}"; miss=$((miss+1)); }
    done
    [ -x "${DST}/libexec/gst-plugin-scanner" ] || \
        { echo "缺扫描器: gst-plugin-scanner"; miss=$((miss+1)); }
    if [ "$miss" = 0 ]; then
        echo "✅ 完整（${total} 项）"
        exit 0
    fi
    echo "❌ ${miss} 处缺失 —— 运行: bash app/tools/sync_gst_runtime.sh"
    exit 1
fi

# ------------------------------------------------------------------ 拷贝（python 做闭包）

head2 "计算依赖闭包并拷贝"

python3 - "$SRC_ROOTFS" "$DST" "${WANT_PLUGINS[*]}" "${WANT_PLUGINS_DEBUG[*]}" \
         "${WANT_BINS[*]}" "${NEVER_COPY_PREFIX[*]}" <<'PYEOF'
import os, re, shutil, subprocess, sys

SRC, DST = sys.argv[1], sys.argv[2]
plugins   = sys.argv[3].split()
dbg       = sys.argv[4].split()
bins      = sys.argv[5].split()
never_pfx = tuple(sys.argv[6].split())

def is_glibc(basename):
    """glibc 本体（含动态加载器）绝不能拷"""
    return basename.startswith(never_pfx)

SEARCH = [f'{SRC}/lib', f'{SRC}/usr/lib', f'{SRC}/lib64', f'{SRC}/usr/lib64']
PLUGDIR = f'{SRC}/usr/lib/gstreamer-1.0'

def soname(b):
    m = re.match(r'^(.*\.so\.\d+)', b)
    return m.group(1) if m else b

def find(so):
    for d in SEARCH:
        p = os.path.join(d, so)
        if os.path.exists(p):
            return p
    return None

def needed(p):
    out = subprocess.run(['readelf', '-d', p], capture_output=True, text=True).stdout
    return re.findall(r'\(NEEDED\).*?\[([^\]]+)\]', out)

# --- 收集插件根 ---
roots, missing = [], []
for pat in plugins + dbg:
    p = os.path.join(PLUGDIR, pat)
    (roots.append(p) if os.path.exists(p) else missing.append(pat))
for m in missing:
    print(f"  ⚠️ 插件不存在: {m}")

if not roots:
    print("  ❌ 一个插件都没找到 —— 检查 --src 是否指向 rootfs")
    sys.exit(1)

# --- BFS 求闭包 ---
seen, stack = set(), list(roots)
while stack:
    p = stack.pop()
    rp = os.path.realpath(p)
    if rp in seen:
        continue
    seen.add(rp)
    for n in needed(p):
        q = find(n)
        if q:
            stack.append(q)

# --- 分类 ---
plug_files, lib_files, skipped = [], [], []
for f in sorted(seen):
    b = os.path.basename(f)
    if is_glibc(b):
        skipped.append(b)          # glibc 本体，绝不拷
        continue
    if '/gstreamer-1.0/' in f:
        plug_files.append(f)
    else:
        lib_files.append(f)

def stage_copy(src, dst_dir):
    """拷真身 + 建 SONAME 软链（真身/链接分开，避免重复占空间）"""
    b = os.path.basename(src)
    real = os.path.realpath(src)
    realname = os.path.basename(real)
    dst_real = os.path.join(dst_dir, realname)
    if not os.path.exists(dst_real):
        shutil.copy2(real, dst_real)
    for alias in {b, soname(b)}:
        link = os.path.join(dst_dir, alias)
        if alias != realname and not os.path.lexists(link):
            os.symlink(realname, link)

for d in ('lib', 'gstreamer-1.0', 'bin', 'libexec'):
    os.makedirs(os.path.join(DST, d), exist_ok=True)

for f in plug_files:
    stage_copy(f, f'{DST}/gstreamer-1.0')
for f in lib_files:
    stage_copy(f, f'{DST}/lib')

# --- 命令行工具 ---
n_bin = 0
for name in bins:
    p = f'{SRC}/usr/bin/{name}'
    if os.path.exists(p):
        dst = f'{DST}/bin/{name}'
        shutil.copy2(p, dst)
        os.chmod(dst, 0o755)
        n_bin += 1

# --- 插件扫描器 ---
#   ⚠️ 不带上会报 "External plugin loader failed" 并退回进程内加载：
#      启动更慢，且插件段错误会直接杀掉主进程。
scanner = None
for c in (f'{SRC}/usr/libexec/gstreamer-1.0/gst-plugin-scanner',
          f'{SRC}/usr/libexec/gst-plugin-scanner',
          f'{SRC}/usr/bin/gst-plugin-scanner'):
    if os.path.exists(c):
        scanner = c
        break
if scanner:
    dst = f'{DST}/libexec/gst-plugin-scanner'
    shutil.copy2(scanner, dst)
    os.chmod(dst, 0o755)

total = 0
for root, _, fs in os.walk(DST):
    for x in fs:
        pp = os.path.join(root, x)
        if not os.path.islink(pp):
            total += os.path.getsize(pp)

print(f"  插件    : {len(plug_files)}")
print(f"  依赖库  : {len(lib_files)}")
print(f"  工具    : {n_bin}")
print(f"  扫描器  : {'✅' if scanner else '❌ 未找到'}")
print(f"  体积    : {total/1024/1024:.1f} MB")
print(f"  排除    : {' '.join(sorted(set(skipped)))}")
PYEOF

# ------------------------------------------------------------------ 收尾

head2 "结果"
info "$(du -sh "$DST" | cut -f1)"
echo
echo "下一步:"
echo "  bash app/tools/sync_gst_runtime.sh --check   # 校验完整性"
echo "  bash app/tools/deploy_gst_runtime.sh         # 推到板子（读本项目内副本）"
