#!/bin/bash
# ==============================================================================
#  deploy_gst_runtime.sh —— 把【项目内 vendored 的】GStreamer 运行时
#                          拷贝到板子 /userdata，用 LD_LIBRARY_PATH 加载
# ==============================================================================
#
#  ★★★ 数据流（2026-10-30 起）
#
#       出厂 rootfs ──sync_gst_runtime.sh──▶ app/third_party/gst-runtime/
#                                                      │
#                                        deploy_gst_runtime.sh
#                                                      ▼
#                                            板子 /userdata/gst/
#
#  项目纪律：不允许依赖项目外的 SDK。所以本脚本**不再直接读
#  外部 rootfs 副本**，只从项目内副本搬运。
#
#      同步：bash app/tools/sync_gst_runtime.sh
#      校验：bash app/tools/sync_gst_runtime.sh --check
#
#  好处：换机器 / 别人 clone 下来，只要有 vendored 副本就能部署。
#
#  ★★★ 为什么用"拷贝"而不是"重建 Yocto 镜像"
#
#  背景（**2026-10-30 的历史状态，现已不成立**）：
#        当时板子跑的自建 Yocto rootfs（Poky 5.0.14）**没有 GStreamer**，
#        而 ALIENTEK 出厂 rootfs 有完整 WebRTC 全家桶
#        （webrtcbin + nice + srtp + dtls + sctp）。
#        ⇒ 用"拷到 /userdata"作为**快速验证**手段，优先消掉
#          「webrtcbin 在这板子上到底能不能跑」这个最大未知。
#
#  ★★★ 现状（2026-11-15 起）：**本脚本不再是部署的必要路径**
#        `layers/meta-cam/recipes-cam/cam-app/cam-app.bb` 已把
#        GStreamer 21 个插件 + libopus + gst-plugin-scanner 直接装进固件：
#        @code
#          ${libdir}/gstreamer-1.0/*.so
#          ${libexecdir}/gstreamer-1.0/gst-plugin-scanner
#        @endcode
#        验证：`unsquashfs -l out/Image/rootfs.img | grep gstreamer-1.0`
#        ⇒ 烧完固件**开箱即用**，不需要连开发机推文件。
#
#        本脚本保留的**唯一用途**：临时覆盖固件里的 GStreamer 版本做对比
#        实验（`start_media_main.sh` 里 `/userdata/gst` 存在时优先使用）。
#
#  ⚠️ 旧说明曾写「libopus / libgstwebrtc 装不进 /usr/lib（rootfs 只读
#     squashfs）」——**逻辑错误**：squashfs 只读指运行时不可改，
#     构建时完全可以把库打进镜像。不要再用这个理由。
#
#  ⇒ 实测验证了可行性（见下），而且它比重建镜像有几个决定性优势：
#     · 10 分钟 vs 1~3 小时
#     · **零风险**：只往 /userdata 加文件，不动 rootfs，不刷机
#     · 快速消掉【最大的未知】—— "webrtcbin 在这板子上到底能不能跑"
#     ★ 这正是"先拿快速反馈"原则：不要在不知道能否成功的事情上
#       先投入 1~3 小时的构建。
#
#  ★ 已验证的可行性证据（2026-10-09）
#
#   ① libc 类型一致：两边都是 glibc + aarch64（**不是 musl**）
#        出厂 libc.so.6  → "ELF 64-bit LSB ... ARM aarch64"
#        板子 libc.so.6  → "GNU C Library ... version 2.39"
#
#   ② glibc 版本兼容（这是最关键的检查）
#        扫出厂 rootfs 全部 713 个 .so：
#          · 只有 3 个要求 > GLIBC_2.39 —— 全是 **glibc 本体**
#            （libc.so.6 / libm.so.6 / libmvec.so.1，需 2.41）
#          · 其余 **710 个全部 ≤ GLIBC_2.38** ⇒ 板子 2.39 满足 ✅
#        ⇒ **只要不拷 glibc 本体，其余都能加载**（脚本已排除）
#
#   ③ 不覆盖板子任何东西
#        板子上**完全没有** glib/gobject/gio/gstreamer/libnice
#        ⇒ 是纯新增，而非替换
#
#  ⚠️ 两个必须遵守的约束（脚本已内置）
#
#   ① **绝不拷 glibc 本体**（libc/libm/libmvec）
#      出厂的是 glibc 2.41，板子是 2.39 —— 拷了必然崩。
#      ★ 这类"同名库但版本更高"的覆盖是最隐蔽的灾难：加载器会
#        报出与真实原因无关的符号错误。
#
#   ② **不用出厂的旧库覆盖板子上更新的库**
#      实测冲突项：
#        libidn2     出厂 0.3.8  <  板子 0.4.0
#        libunistring 出厂 5.0.0  <  板子 5.1.0
#      同 SONAME 时**用板子的**（新版本符号更全，向后兼容）。
#      ⚠️ 若反过来（用旧覆盖新），media_main 的 libcurl 依赖链可能坏掉 ——
#         而症状会出现在"与 GStreamer 无关"的地方，极难排查。
#
#  ⚠️ 这是【验证用】手段，不是最终交付形态
#
#    项目已有"装进 rootfs"的正规做法（见 layers/meta-cam/.../cam-app.bb
#    的说明：依赖解析、固件自包含、烧完即用）。
#    本脚本用于**快速验证协议栈可用性**；确认可行后，
#    应改为 Yocto 打包（可复用 cam-app 的"预编译文件"模式）。
# ==============================================================================

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP="$(cd "$SCRIPT_DIR/.." && pwd)"

# ★★ 运行时来源：**项目内的 vendored 副本**（不是项目外的 rootfs）
#
#   项目纪律：不允许依赖项目外的 SDK。
#   这个副本由 sync_gst_runtime.sh 从出厂 rootfs 同步而来：
#       bash app/tools/sync_gst_runtime.sh            # 同步
#       bash app/tools/sync_gst_runtime.sh --check    # 校验
#
#   ⇒ 本脚本只做"项目内 → 板子"的搬运，不再自己算依赖闭包。
#     插件清单的唯一权威在 sync_gst_runtime.sh（改清单只改那处）。
GST_SRC="${GST_SRC:-$APP/third_party/gst-runtime}"

BOARD_IP="${BOARD_IP:-192.168.0.159}"
BOARD="${BOARD_IP}:5555"
BOARD_DIR="/userdata/gst"          # 板子上的落点

STAGE="$(mktemp -d /tmp/gst-stage.XXXXXX)"
trap 'rm -rf "$STAGE"' EXIT

adb_() { adb -s "$BOARD" "$@"; }

echo
echo "=============================================================="
echo "  部署 GStreamer WebRTC 运行时（拷贝方式）"
echo "=============================================================="
echo "  来源: $GST_SRC"
echo "  目标: $BOARD:$BOARD_DIR"

if [ ! -d "$GST_SRC/gstreamer-1.0" ]; then
    echo "  ❌ 找不到 vendored 运行时: $GST_SRC/gstreamer-1.0" >&2
    echo "     先运行: bash app/tools/sync_gst_runtime.sh" >&2
    echo "     （或用 GST_SRC=<path> 指定别的来源）" >&2
    exit 1
fi

mkdir -p "$STAGE/lib" "$STAGE/gstreamer-1.0" "$STAGE/bin"

# 板子现有库清单（用于"已有的就用板子的"判断）
echo
echo "=== ⓪ 采集板子现有库清单 ==="
adb_ shell "ls /usr/lib /lib 2>/dev/null" 2>/dev/null | tr -d '\r' > "$STAGE/board_libs.txt"
echo "  板子现有 $(wc -l < "$STAGE/board_libs.txt") 个库"

# ------------------------------------------------------------------------------
# ① 从 vendored 副本挑选并拷贝（含 SONAME 软链）
# ------------------------------------------------------------------------------
echo
echo "=== ① 从项目内副本挑选 ==="

python3 - "$GST_SRC" "$STAGE" <<'PYEOF'
import os, re, shutil, sys

SRC, STAGE = sys.argv[1], sys.argv[2]

def soname(b):
    m = re.match(r'^(.*\.so\.\d+)', b)
    return m.group(1) if m else b

# ⚠️ 绝不拷贝：出厂 glibc 需 GLIBC_2.41，板子只有 2.39
#   ★ 用前缀判断而不是正则 —— `ld-linux-aarch64.so.1` 不是
#     `ld-linux.so`，用 `^(...|ld-linux)\.so` 会漏掉它，把动态加载器
#     拷到板子上。那是最难排查的一类事故（进程启动即崩，
#     报错与被拷的库完全无关）。
NEVER_COPY_PREFIX = (
    'libc.so', 'libm.so', 'libmvec.so',
    'libpthread.so', 'libdl.so', 'librt.so', 'libresolv.so',
    'ld-linux', 'ld-',
)

def is_glibc(name):
    return name.startswith(NEVER_COPY_PREFIX)

# 板子上已有的 SONAME（同 SONAME 时用板子的 —— 板子版本更新）
board_path = os.path.join(STAGE, 'board_libs.txt')
board = set(open(board_path).read().split()) if os.path.exists(board_path) else set()

def stage_copy(src, dst_dir):
    """拷真身 + 建 SONAME 软链"""
    b = os.path.basename(src)
    real = os.path.realpath(src)
    realname = os.path.basename(real)
    shutil.copy2(real, os.path.join(dst_dir, realname))
    for alias in {b, soname(b)}:
        link = os.path.join(dst_dir, alias)
        if alias != realname and not os.path.lexists(link):
            os.symlink(realname, link)

# --- 插件：全拷（插件 .so 无 SONAME 冲突问题）---
plug_src = os.path.join(SRC, 'gstreamer-1.0')
plugins = [os.path.join(plug_src, f) for f in sorted(os.listdir(plug_src))
           if f.endswith('.so')]
for p in plugins:
    stage_copy(p, f'{STAGE}/gstreamer-1.0')

# --- 依赖库：跳过板子已有的同 SONAME ---
lib_src = os.path.join(SRC, 'lib')
copied_libs, skipped = [], []
for f in sorted(os.listdir(lib_src)):
    p = os.path.join(lib_src, f)
    if os.path.islink(p):
        continue                 # 只处理真身，软链由 stage_copy 建
    if is_glibc(f):
        continue
    sn = soname(f)
    # ★ 板子已有同 SONAME → 用板子的（板子版本 >= 出厂）
    #   实测冲突：libidn2 出厂 0.3.8 < 板子 0.4.0
    #             libunistring 出厂 5.0.0 < 板子 5.1.0
    #   ⚠️ 反过来的话 media_main 的 libcurl 依赖链可能坏掉，
    #      而症状会出现在"与 GStreamer 无关"的地方。
    if f in board or sn in board:
        skipped.append(f)
        continue
    stage_copy(p, f'{STAGE}/lib')
    copied_libs.append(f)

# --- 命令行工具 ---
bins_src = os.path.join(SRC, 'bin')
n_bin = 0
for name in ['gst-inspect-1.0', 'gst-launch-1.0',
             'gst-discoverer-1.0', 'gst-typefind-1.0']:
    p = os.path.join(bins_src, name)
    if os.path.exists(p):
        shutil.copy2(p, f'{STAGE}/bin/{name}')
        os.chmod(f'{STAGE}/bin/{name}', 0o755)
        n_bin += 1

# --- 插件扫描器 ---
#   ⚠️ 不带上会报 "External plugin loader failed" 并退回进程内加载：
#      启动更慢，且插件段错误会直接杀掉主进程。
scanner = os.path.join(SRC, 'libexec', 'gst-plugin-scanner')
if os.path.exists(scanner):
    os.makedirs(f'{STAGE}/libexec', exist_ok=True)
    shutil.copy2(scanner, f'{STAGE}/libexec/gst-plugin-scanner')
    os.chmod(f'{STAGE}/libexec/gst-plugin-scanner', 0o755)

total = 0
for root, _, fs in os.walk(STAGE):
    for x in fs:
        pp = os.path.join(root, x)
        if not os.path.islink(pp):
            total += os.path.getsize(pp)

print(f"  GStreamer 插件 : {len(plugins)}")
print(f"  系统库         : {len(copied_libs)}")
print(f"  命令行工具     : {n_bin}")
print(f"  体积           : {total/1024/1024:.1f} MB")
print(f"  （跳过板子已有的 {len(set(skipped))} 个，排除 glibc 本体）")

if not plugins:
    print("  ❌ 没有拷到任何插件 —— 检查 vendored 目录是否完整")
    sys.exit(1)

print()
print("  跳过的（用板子的）: " + " ".join(sorted(set(skipped))[:12]) +
      (" ..." if len(set(skipped)) > 12 else ""))
PYEOF

if [ ! -d "$STAGE/lib" ] || [ -z "$(ls -A "$STAGE/lib" 2>/dev/null)" ]; then
    # lib 目录可能因为"板子全都有"而空 —— 那不算失败，插件才是关键
    if [ -z "$(ls -A "$STAGE/gstreamer-1.0" 2>/dev/null)" ]; then
        echo "  ❌ 既没拷到库也没拷到插件" >&2
        exit 1
    fi
fi

# ★★ 防线：暂存区里绝不能出现 glibc 本体 / 动态加载器
#
#   为什么在上面的 python 里已经排除了还要再查一次：
#   这类覆盖的后果是"进程启动即崩，且报错与被拷的库完全无关"，
#   排查成本极高 ⇒ 宁可多一次廉价的自检。
#
#   ★ 历史：第一版的正则 `^(...|ld-linux)\.so` 漏掉了
#     `ld-linux-aarch64.so.1`（不是 `ld-linux.so`），确实把加载器
#     拷进去过。这个检查就是为了让同类错误**在推送前**暴露。
GLIBC_LEAK="$(ls "$STAGE/lib" 2>/dev/null | \
    grep -E '^(libc\.so|libm\.so|libmvec\.so|libpthread\.so|libdl\.so|librt\.so|libresolv\.so|ld-linux|ld-)' || true)"
if [ -n "$GLIBC_LEAK" ]; then
    echo "  ❌ 暂存区里出现 glibc 本体（绝不能拷到板子）:" >&2
    echo "$GLIBC_LEAK" | sed 's/^/       /' >&2
    echo "     vendored 副本被污染了，重新运行:" >&2
    echo "       bash app/tools/sync_gst_runtime.sh" >&2
    exit 1
fi
echo "  ✅ 自检通过：暂存区无 glibc 本体"

# ------------------------------------------------------------------------------
# ② 推送
# ------------------------------------------------------------------------------
echo
echo "=== ② 推送到板子 ==="

adb_ shell "mkdir -p $BOARD_DIR" || { echo "  ❌ 无法连板子" >&2; exit 1; }

adb_ push "$STAGE/lib"          "$BOARD_DIR/" >/dev/null 2>&1
adb_ push "$STAGE/gstreamer-1.0" "$BOARD_DIR/" >/dev/null 2>&1
adb_ shell "mkdir -p $BOARD_DIR/bin"
adb_ push "$STAGE/bin/." "$BOARD_DIR/bin/" >/dev/null 2>&1
if [ -d "$STAGE/libexec" ]; then
    adb_ shell "mkdir -p $BOARD_DIR/libexec"
    adb_ push "$STAGE/libexec/." "$BOARD_DIR/libexec/" >/dev/null 2>&1
fi
adb_ shell "chmod -R 755 $BOARD_DIR"

echo "  ✅ 已推送"
adb_ shell "du -sh $BOARD_DIR; echo '--- 插件数 ---'; ls $BOARD_DIR/gstreamer-1.0 | wc -l"

# ------------------------------------------------------------------------------
# ③ 生成环境变量脚本（供后续 gst-launch / media_main 使用）
# ------------------------------------------------------------------------------
echo
echo "=== ③ 生成板端环境变量脚本 ==="

cat > "$STAGE/gst-env.sh" <<'ENVEOF'
#!/bin/sh
# GStreamer 运行时环境（拷贝式部署）
# 用法：  . /userdata/gst/gst-env.sh
#
# ★ GST_PLUGIN_SYSTEM_PATH 置空 + 只给 GST_PLUGIN_PATH：
#   避免 GStreamer 去扫板子 rootfs 里空的 /usr/lib/gstreamer-1.0
#   （扫空目录本身无害，但会让 registry 缓存产生误导性的记录）
export LD_LIBRARY_PATH="/userdata/gst/lib:$LD_LIBRARY_PATH"
export GST_PLUGIN_PATH="/userdata/gst/gstreamer-1.0"
export GST_PLUGIN_SYSTEM_PATH=""
# ★ 插件扫描器（子进程扫描插件：插件崩溃不带杀主进程）
if [ -x /userdata/gst/libexec/gst-plugin-scanner ]; then
    export GST_PLUGIN_SCANNER="/userdata/gst/libexec/gst-plugin-scanner"
fi
# ★ registry 缓存必须指定：板子可能没有可写的 $HOME，
#   而 GStreamer 默认写 $HOME/.cache/gstreamer-1.0/registry.xxx.bin
export GST_REGISTRY="/tmp/gst-registry.bin"
export PATH="/userdata/gst/bin:$PATH"
ENVEOF

adb_ push "$STAGE/gst-env.sh" "$BOARD_DIR/gst-env.sh" >/dev/null 2>&1
adb_ shell "chmod 755 $BOARD_DIR/gst-env.sh"

echo "  ✅ /userdata/gst/gst-env.sh"

# ------------------------------------------------------------------------------
# ④ 自检
# ------------------------------------------------------------------------------
echo
echo "=== ④ 自检（这是本次部署的关键验证）==="
echo

echo "--- ① gst-inspect 能否启动 ---"
adb_ shell ". $BOARD_DIR/gst-env.sh && gst-inspect-1.0 --version 2>&1 | head -n 5"

echo
echo "--- ② ★ webrtcbin 元素是否存在（决定方案成败）---"
if adb_ shell ". $BOARD_DIR/gst-env.sh && gst-inspect-1.0 webrtcbin >/dev/null 2>&1"; then
    echo "  ✅ webrtcbin 可用！"
    adb_ shell ". $BOARD_DIR/gst-env.sh && gst-inspect-1.0 webrtcbin 2>&1 | head -n 8"
else
    echo "  ❌ webrtcbin 不可用，详细信息："
    adb_ shell ". $BOARD_DIR/gst-env.sh && gst-inspect-1.0 webrtcbin 2>&1 | head -n 20"
fi

echo
echo "--- ③ 关键元素清单 ---"
for el in webrtcbin nicesrc nicesink dtlssrtpenc dtlssrtpdec srtpenc srtpdec \
          rtph264pay rtpopuspay rtpopusdepay opusdec opusenc appsrc appsink \
          audioconvert audioresample alsasink h264parse queue fakesink; do
    if adb_ shell ". $BOARD_DIR/gst-env.sh && gst-inspect-1.0 $el >/dev/null 2>&1"; then
        printf "  ✅ %s\n" "$el"
    else
        printf "  ❌ %s\n" "$el"
    fi
done

echo
echo "=============================================================="
echo "  完成"
echo "=============================================================="
echo "  用法："
echo "    adb shell"
echo "    . /userdata/gst/gst-env.sh"
echo "    gst-inspect-1.0 webrtcbin"
echo
echo "  ⚠️ 这是【验证用】手段。确认可行后应改为 Yocto 打包"
echo "     （可复用 cam-app.bb 的"预编译文件"模式）。"
echo "=============================================================="
