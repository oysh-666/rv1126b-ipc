#!/bin/bash
# ==============================================================================
#  deploy_board.sh —— 一键把 media_main 部署到 RV1126B 板子并启动
# ==============================================================================
#
#  用法：
#    ./deploy_board.sh             编译 + 推送 + 启动（默认开 HTTPS）
#    ./deploy_board.sh -n          只推送，不启动（先看日志时用）
#    ./deploy_board.sh -k          只停止正在跑的 media_main
#    ./deploy_board.sh --ip X.X.X.X  指定板子 IP（默认取 BOARD_IP，否则 192.168.0.159）
#    ./deploy_board.sh --http      不开 HTTPS（纯 http，桌面调试更省事）
#                                 ⚠️ 手机浏览器在 http 下拿不到麦克风
#    ./deploy_board.sh --with-mgr  连 cam_mgr 一起部署，由它拉起/看护 media_main
#                                 （★ 与 rootfs 里的 cam_app init 行为一致）
#
#  ★ 为什么要有 --with-mgr：cam_mgr 是"决定谁该跑"的那一层。
#    不带它时本脚本自己 setsid 起 media_main，只适合单独调试媒体进程；
#    带上它之后 media_main 由 cam_mgr 启动，因此**本脚本不再直接启动它** ——
#    两条启动路径同时存在的话，现场排查时根本说不清是谁把进程拉起来的。
#
#  为什么需要这个脚本（血泪教训）：
#    · media_main 依赖 libopus.so.0，但 rootfs 是【只读 squashfs】，
#      在 libopus 进镜像之前 /usr/lib 里没有它 →
#      不带 LD_LIBRARY_PATH 启动会直接：
#        error while loading shared libraries: libopus.so.0: cannot open ...
#      /etc 也是只读的，改不了 ld.so.conf，所以只能靠环境变量。
#    · 这个脚本把 LD_LIBRARY_PATH 固定下来，避免每次手敲漏掉。
#
#  ★ 镜像重建后（CORE_IMAGE_EXTRA_INSTALL += "libopus" 生效）libopus 会进
#    /usr/lib，届时 LD_LIBRARY_PATH 变成冗余但无害 —— 保留它可同时兼容
#    「已刷镜像」和「临时推库」两种状态。
# ==============================================================================

set -u

# ------------------------------------------------------------------------------
# 参数
# ------------------------------------------------------------------------------

# ★ 板子 IP 由 DHCP 分配，会变（.158 → .159 已经发生过）。
#   优先级：命令行 --ip  >  环境变量 BOARD_IP  >  下面的默认值。
BOARD_IP="${BOARD_IP:-192.168.0.159}"
BOARD="${BOARD_IP}:5555"
DO_START=1
WITH_MGR=0

# ★ 默认开 HTTPS：
#   浏览器只在【安全上下文】里提供 getUserMedia()。
#      https://<IP>:8000   ✅ 麦克风可用
#      http://<IP>:8000    ❌ navigator.mediaDevices 直接是 undefined
#      http://localhost    ✅ 特例（走不了 iPhone）
#   ⇒ 只要还想用手机开麦，就必须走 https。
#   ⚠️ 开了 https 后，**每一次**浏览器访问都会因为自签证书跳警告：
#      桌面调试嫌麻烦就用 --http；手机端必须 https（并装证书）。
TLS_ENABLE=1

while [ $# -gt 0 ]; do
    case "$1" in
        -n|--no-start) DO_START=0 ;;
        -k|--kill)     DO_START=2 ;;
        --with-mgr)    WITH_MGR=1 ;;
        --http)        TLS_ENABLE=0 ;;
        --ip)          shift; BOARD_IP="$1"; BOARD="${BOARD_IP}:5555" ;;
        # ★ 不要写 sed -n '2,25p' 这种固定行号：用法段每加一条选项就会
        #   整体下移，而 --help 会**静默截断**（既不报错也不提示少了一段）。
        #   这里数分隔线：第 3 条分隔线就是头部注释的结尾，加多少行都安全。
        -h|--help)     awk 'NR>1 { if ($0 ~ /^# =+$/) n++; if (n >= 3) exit; print }' "$0"; exit 0 ;;
        *) echo "未知参数: $1（用 -h 看用法）" >&2; exit 1 ;;
    esac
    shift
done

# ------------------------------------------------------------------------------
# 路径（从脚本位置推算，所以在哪调用都行）
# ------------------------------------------------------------------------------

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP="$(cd "$SCRIPT_DIR/.." && pwd)"
BIN="$APP/build/media_main"

# 板子上应用与库的位置
BOARD_APP_DIR="/userdata"
BOARD_LIB_DIR="/userdata/webrtc/lib"
BOARD_LOG_DIR="/userdata/log"
BOARD_GST_DIR="/userdata/gst"          # GStreamer 运行时（拷贝式部署）
BOARD_WRTC_STATIC="/userdata/wrtc/static"  # WebRTC 网页与信令
BOARD_MGR_DIR="/userdata/mgr"          # cam_mgr 的启动脚本与配置
BOARD_CONF_DIR="/userdata/ota"         # ota.conf 所在目录
# ★ NPU 模型的【现场覆盖】位置。
#   查找顺序是这里 → /usr/share/cam/npu/best.rknn（固件内置），
#   所以推到这里就立即生效，重训模型不必重新烧固件。
BOARD_NPU_DIR="/userdata/npu"
# ★ NPU 库的位置 —— 必须与 media_main 的 rpath 一致。
#   app/Makefile 里写的是：
#       -Wl,-rpath,'$ORIGIN/lib:/userdata/lib:/usr/lib'
#   ⇒ 用 /userdata/lib（而不是 webrtc/lib）。放对位置就不依赖
#     LD_LIBRARY_PATH，即使手工起进程也能找到库。
BOARD_APP_LIB_DIR="/userdata/lib"

# 扬声器 / HTTPS 的额外参数（拼成变量，方便一眼看出实际启动了什么）
# ★★ 必须定义在【推送】之前：--with-mgr 会把它写进板子上的
#    start_media_main.sh，而那一步在推送段落里。定义在使用之后 =
#    "未绑定的变量"（脚本开了 set -u，会直接中断）。
WRTC_SPK_ARGS="--webrtc-speaker --webrtc-speaker-volume 40"
WRTC_TLS_ARGS=""
if [ "$TLS_ENABLE" = 1 ]; then
    # ★ SAN 不传：程序自行探测本机 IP（media_config_resolve_tls_san）
    WRTC_TLS_ARGS="--webrtc-tls"
fi

# 统一走一个 adb 包装，避免每条命令都写 -s
adb_() { adb -s "$BOARD" "$@"; }

# ------------------------------------------------------------------------------
# 检查 adb 连接
# ------------------------------------------------------------------------------

echo "=== ① 检查板子连接（$BOARD）==="
if ! adb devices | grep -q "^${BOARD}[[:space:]]*device"; then
    echo "  未连接，尝试 adb connect ..."
    adb connect "$BOARD" >/dev/null 2>&1
    sleep 1
fi
if ! adb devices | grep -q "^${BOARD}[[:space:]]*device"; then
    echo "  ❌ 连不上 $BOARD" >&2
    echo "     ① 确认板子开机、网络通：ping $BOARD_IP" >&2
    echo "     ② 手动连：adb connect $BOARD" >&2
    exit 1
fi
echo "  ✅ 已连接"

# ------------------------------------------------------------------------------
# 只停止
# ------------------------------------------------------------------------------

if [ "$DO_START" = 2 ]; then
    echo "=== 停止 cam_mgr / media_main ==="
    # ★ 顺序很重要：先停 cam_mgr，再停 media_main。
    #   反过来的话 cam_mgr 会看到 media_main 退出并立刻把它拉起来 ——
    #   看起来就像"kill 没用"。
    # ★ 不能用 killall：BusyBox 的 killall 是按名字杀，但 media_main 是
    #   直接 exec 的二进制（不是 sh 脚本），所以 killall 其实可用；
    #   这里仍按 PID 杀以兼容 nohup 包装的情况。
    adb_ shell 'for p in $(pidof cam_mgr); do kill $p; done; sleep 1; \
                for p in $(pidof media_main); do kill $p; done; sleep 1; \
                { pidof cam_mgr || pidof media_main; } >/dev/null \
                  && echo "  仍有进程在跑（可能没退出）" \
                  || echo "  ✅ 已停止"'
    exit 0
fi

# ------------------------------------------------------------------------------
# 编译
# ------------------------------------------------------------------------------

echo
echo "=== ② 交叉编译 ==="
if ! make -C "$APP" 2>&1 | tail -n 3; then
    echo "  ❌ 编译失败" >&2
    exit 1
fi
if [ ! -f "$BIN" ]; then
    echo "  ❌ 产物不存在：$BIN" >&2
    exit 1
fi
echo "  ✅ $BIN"

# ------------------------------------------------------------------------------
# 推送
# ------------------------------------------------------------------------------

echo
echo "=== ③ 推送 ==="

# 先停掉旧进程：替换正在运行的可执行文件会 EBUSY
# ★ 先停 cam_mgr：不停它的话，它会在 media_main 被杀的瞬间把旧二进制
#   重新拉起来，而那一瞬间二进制正被替换 —— 表现为随机 EBUSY / 段错误。
if [ "$WITH_MGR" = 1 ]; then
    adb_ shell 'for p in $(pidof cam_mgr); do kill $p; done' 2>/dev/null
fi
adb_ shell 'for p in $(pidof media_main); do kill $p; done' 2>/dev/null
sleep 1

adb_ push "$BIN" "$BOARD_APP_DIR/media_main" 2>&1 | tail -n 1
adb_ shell "chmod +x $BOARD_APP_DIR/media_main"
echo "  ✅ 已推送并 chmod"

# ---- cam_mgr + 它的启动脚本 ----
if [ "$WITH_MGR" = 1 ]; then
    adb_ shell "mkdir -p $BOARD_MGR_DIR $BOARD_LOG_DIR" >/dev/null 2>&1

    # ★ start_media_main.sh 是【生成】的，不是直接拷仓库里那份：
    #   媒体参数（TLS / 扬声器）取决于本次部署的选项，而 cam_mgr 只是
    #   exec 这个脚本、不传业务参数。生成一次即可长期生效，
    #   修改后重新部署会自动覆盖。
    MGR_TMP="$(mktemp)"
    sed "s|^MEDIA_EXTRA_ARGS=.*|MEDIA_EXTRA_ARGS=\"$WRTC_SPK_ARGS $WRTC_TLS_ARGS\"|" \
        "$APP/tools/board/start_media_main.sh" > "$MGR_TMP"
    # ★ 必须验证替换真的发生了：sed 的锚点在脚本被改名后会静默失配，
    #   那时板子上会跑一套和部署选项不一致的参数，且没有任何报错。
    if ! grep -q "^MEDIA_EXTRA_ARGS=\"$WRTC_SPK_ARGS" "$MGR_TMP"; then
        echo "  ❌ 生成 start_media_main.sh 失败（MEDIA_EXTRA_ARGS 未替换）" >&2
        rm -f "$MGR_TMP"
        exit 1
    fi
    adb_ push "$MGR_TMP" "$BOARD_MGR_DIR/start_media_main.sh" 2>&1 | tail -n 1
    rm -f "$MGR_TMP"
    adb_ shell "chmod +x $BOARD_MGR_DIR/start_media_main.sh"
    echo "  ✅ 启动脚本 → $BOARD_MGR_DIR/start_media_main.sh"

    # ★★ mgr.conf 覆盖：让 cam_mgr 用 /userdata 里的这份脚本与 ota_main。
    #
    #   固件里的 cam_mgr 默认指向 rootfs（/usr/share/cam/start_media_main.sh
    #   和 /usr/bin/ota_main）—— 那是"烧完即用"的基线。
    #   本脚本是开发期工具，推的是 /userdata 版本，所以要显式指过去，
    #   否则 cam_mgr 会去跑 rootfs 里那份旧的，让人误以为推送没生效。
    #
    #   ⚠️ 不要覆盖用户可能已有的 mgr.conf 全内容：那份可能还带着
    #      别的现场调参。这里只做"键存在则替换、不存在则追加"。
    MGRCONF_TMP="$(mktemp)"
    if adb_ shell "[ -f $BOARD_MGR_DIR/mgr.conf ]" 2>/dev/null; then
        adb_ pull "$BOARD_MGR_DIR/mgr.conf" "$MGRCONF_TMP" >/dev/null 2>&1
    fi
    touch "$MGRCONF_TMP"
    for kv in "media_script=$BOARD_MGR_DIR/start_media_main.sh" \
              "ota_bin=$BOARD_APP_DIR/ota_main"; do
        k="${kv%%=*}"
        if grep -qE "^[[:space:]]*$k[[:space:]]*=" "$MGRCONF_TMP"; then
            sed -i "s|^[[:space:]]*$k[[:space:]]*=.*|$kv|" "$MGRCONF_TMP"
        else
            echo "$kv" >> "$MGRCONF_TMP"
        fi
    done
    adb_ push "$MGRCONF_TMP" "$BOARD_MGR_DIR/mgr.conf" 2>&1 | tail -n 1
    rm -f "$MGRCONF_TMP"
    echo "  ✅ mgr.conf → $BOARD_MGR_DIR/mgr.conf（指向 /userdata 版本）"

    adb_ push "$APP/build/cam_mgr" "$BOARD_APP_DIR/cam_mgr" 2>&1 | tail -n 1
    adb_ shell "chmod +x $BOARD_APP_DIR/cam_mgr"
    echo "  ✅ cam_mgr → $BOARD_APP_DIR/cam_mgr"

    # ota_main 是开机检查的执行者；没有它 cam_mgr 只会在日志里报
    # "cannot start ... for the boot check"，升级能力等于没有。
    adb_ push "$APP/build/ota_main" "$BOARD_APP_DIR/ota_main" 2>&1 | tail -n 1
    adb_ shell "chmod +x $BOARD_APP_DIR/ota_main"
    echo "  ✅ ota_main → $BOARD_APP_DIR/ota_main"

    # ★ ota_main 是常驻进程：没有 url 时它会静默等待（每 poll_sec 重读一次
    #   ota.conf），所以这里只提示、不生成 —— 服务器地址是现场信息。
    if adb_ shell "[ -f $BOARD_CONF_DIR/ota.conf ]" 2>/dev/null; then
        echo "  ✅ $BOARD_CONF_DIR/ota.conf 存在"
        adb_ shell "grep -E '^(url|poll_sec)=' $BOARD_CONF_DIR/ota.conf" \
            2>/dev/null | sed 's/^/      /'
        echo "      （改这个文件即生效，不需要重启 ota_main）"
    else
        echo "  ⚠️  $BOARD_CONF_DIR/ota.conf 不存在：升级守护会静默等待"
        echo "      需要时写入：url=http://<服务器>:<端口>  /  poll_sec=10"
    fi
fi

# ---- ★ NPU 运行时 + 模型 ----
#
# 这两类东西【固件里也有】（见 layers/meta-cam/recipes-cam/cam-app/cam-app.bb）。
# 这里仍然推一份，理由是它们服务于两种不同的场景：
#
#   ① 库推到 /userdata/lib —— 兼容"还没重刷固件"的板子。
#      media_main 的 rpath 是 $ORIGIN/lib:/userdata/lib:/usr/lib，
#      所以 /userdata/lib 里的副本会**优先于** rootfs 里的。
#      代价只是多占 7.7MB，换来"改库不用刷机"。
#
#   ② 模型推到 /userdata/npu —— 这是【现场覆盖】位置。
#      查找顺序是 /userdata/npu/best.rknn → /usr/share/cam/npu/best.rknn，
#      所以推上去就立即生效，重训模型不必重新烧固件。
#
# ★ 只在源文件存在时才推：仓库里没有模型/库时不该让部署失败
#   （比如别人 clone 下来还没放模型）。
echo "  推送 NPU 运行时与模型 ..."
adb_ shell "mkdir -p $BOARD_APP_LIB_DIR $BOARD_NPU_DIR" >/dev/null 2>&1

for LIBF in "$APP/third_party/rockchip_rknn/lib/librknnrt.so" \
            "$APP/third_party/rockchip_md/lib/libmd_share.so"; do
    if [ -f "$LIBF" ]; then
        adb_ push "$LIBF" "$BOARD_APP_LIB_DIR/" >/dev/null 2>&1
        adb_ shell "chmod 755 $BOARD_APP_LIB_DIR/$(basename "$LIBF")"
        echo "    ✅ $(basename "$LIBF") → $BOARD_APP_LIB_DIR"
    else
        echo "    ⚠️  缺 $(basename "$LIBF")（固件里若已有则无影响）"
    fi
done

# ★ 模型只在本地有更新版时才覆盖板上那份。
#   用一个大小+修改时间都不同的简单判定会让逻辑变复杂，
#   这里直接推（4.8MB，adb 走 USB/局域网都只需零点几秒），
#   代价可忽略而行为可预期 —— "部署 = 板上就是仓库里那份"。
MODEL_SRC="$APP/models/best.rknn"
if [ -f "$MODEL_SRC" ]; then
    adb_ push "$MODEL_SRC" "$BOARD_NPU_DIR/best.rknn" 2>&1 | tail -n 1
    adb_ shell "chmod 644 $BOARD_NPU_DIR/best.rknn"
    echo "    ✅ best.rknn → $BOARD_NPU_DIR（现场覆盖，优先于固件内置）"
else
    echo "    ⚠️  仓库里没有 $MODEL_SRC —— 将使用固件内置模型"
    echo "        （$BOARD_NPU_DIR 不存在时 media_main 会回落到 /usr/share/cam/npu）"
fi

# 顺带确认库在位
echo
echo "=== ④ 检查板子上的库 ==="
# ★ /usr/lib 是只读 squashfs → libopus 只在镜像重建后才有
adb_ shell "ls $BOARD_LIB_DIR/libopus.so.0 2>/dev/null && echo '  ✅ $BOARD_LIB_DIR 有 libopus' \
            || { ls /usr/lib/libopus.so.0 2>/dev/null && echo '  ✅ /usr/lib 有 libopus（镜像已含）' \
                 || echo '  ⚠️  两处都没有 libopus —— 启动会失败，先推送库或重建镜像'; }"

# ★ NPU 相关的三个必备件：缺任何一个都会让目标检测失效，
#   而它们的失败现象各不相同，所以要分别报。
adb_ shell "ls $BOARD_APP_LIB_DIR/librknnrt.so >/dev/null 2>&1 || ls /usr/lib/librknnrt.so >/dev/null 2>&1 \
            && echo '  ✅ librknnrt.so 在位' \
            || echo '  ❌ librknnrt.so 缺失 —— media_main 会 exec 失败'"
adb_ shell "ls $BOARD_APP_LIB_DIR/libmd_share.so >/dev/null 2>&1 || ls /usr/lib/libmd_share.so >/dev/null 2>&1 \
            && echo '  ✅ libmd_share.so 在位' \
            || echo '  ❌ libmd_share.so 缺失 —— media_main 会 exec 失败'"
adb_ shell "[ -f $BOARD_NPU_DIR/best.rknn ] || [ -f /usr/share/cam/npu/best.rknn ] \
            && echo '  ✅ 模型在位（目标检测可用）' \
            || echo '  ⚠️  模型缺失 —— 推流/录像正常，但没有目标检测'"

if [ "$DO_START" = 0 ]; then
    echo
    echo "（-n 指定：不启动）"
    exit 0
fi

# ------------------------------------------------------------------------------
# 启动
# ------------------------------------------------------------------------------

echo
echo "=== ⑤ 启动 ==="
adb_ shell "mkdir -p $BOARD_LOG_DIR"

# ★ LD_LIBRARY_PATH 是本节的关键：
#   libopus 尚未进镜像时靠它找到 /userdata/webrtc/lib 里的 .so；
#   镜像重建后它变成冗余，但保留可兼容两种状态。
#
# ⚠️⚠️ 必须用 `setsid sh -c "..." < /dev/null > /dev/null 2>&1 &`，
#     这是【实测】出来的唯一不挂住的写法。
#
#   ★ 我试过的错误写法（都会卡死，退出码 124）：
#     ① `nohup ./media_main ... > log 2>&1 &`
#        —— stdout/stderr 重定向了，但 **stdin 未重定向**
#     ② `nohup ./media_main ... > log 2>&1 < /dev/null &`
#        —— 看起来该好了，**实测仍然卡住**！
#        （busybox ash 对 `< /dev/null &` 的解析与 bash 不同，
#         实际上没把 stdin 交给后台进程）
#
#   ★ 为什么 setsid 版能立即返回：
#     `setsid` 会**新建会话**并脱离控制终端，
#     加上**显式**给 sh -c 那一层重定向 stdin/stdout/stderr，
#     远端 shell 的三个 fd 全部关闭 → adb 立即返回。
#
#   ★ 另一个必需项：`setsid` 让进程**脱离 adb 的会话**，
#     所以 adb 断开后 media_main 不会收到 SIGHUP 而死。
#     实测：setsid 版 0.057s 返回，且进程持续运行。
#
#   ⚠️ 这是本项目【第二次】踩同一个坑：
#     记忆里已记“后台启进程必须 setsid ... < /dev/null“，
#     但写新脚本时我又用了 nohup —— 再次卡住。
#     ★ 教训：这类“平台相关的 shell 语义”必须**照抄验证过的写法**，
#       不要“凭经验改得更直观”。
# ★★ 2026-10-09：接 GStreamer webrtcbin —— 启动需要两件事：
#
#  ① 【导入 GStreamer 环境】
#     我们的运行时是"拷贝式部署"（/userdata/gst），不是烧进 rootfs 的。
#     gst-env.sh 里设了：
#         LD_LIBRARY_PATH  ← 找 libgstwebrtc-1.0.so 等
#         GST_PLUGIN_PATH  ← 找插件（webrtcbin/nice/srtp...）
#         GST_REGISTRY     ← 插件缓存（板子可能没有可写的 $HOME）
#         GST_PLUGIN_SCANNER ← 子进程扫描插件（插件崩溃不带杀主进程）
#     ⚠️ media_main 自己也链接了 libgstwebrtc-1.0.so ⇒ 若 LD_LIBRARY_PATH
#        没包含 /userdata/gst/lib，**程序根本起不来**（不是功能失效）。
#
#  ② 【--webrtc 必须配 --sub-encode】
#     子编码通道让 WebRTC 用独立编码器 —— 拥塞控制只能降它，
#     不能污染 RTSP+录像的码率。
#
#  ③ 【--webrtc-speaker】打开下行（浏览器麦克风 → 板子扬声器）。
#     ⚠️ 扬声器是**独占 ALSA 设备**：同时只能有一个会话持有它的
#        alsasink，否则新管道的 set_state(PLAYING) 会失败
#        ⇒ offer 返回 404。程序内部用 u32_speaker_owner + 看门狗处理。
#
#  ④ 【--webrtc-tls】给信令服务套 HTTPS（见脚本开头的说明）。
#     证书第一次启动时自动生成到 /userdata/wrtc/：
#         srv.crt  ← 证书（带 CA:TRUE，iPhone 要靠它受信任）
#         srv.key  ← 私钥（0600）
#         srv.san  ← 上次签发用的 SAN，IP 变了就自动重签

# 确保 rsyslogd 在跑（正常由 S11syslog 启动）——
# 必须在启动 cam_mgr / media_main 之前，否则 syslog() 会静默丢弃启动日志。
if ! adb_ shell 'pidof rsyslogd' >/dev/null 2>&1; then
    echo "  ⚠️  rsyslogd 未运行，尝试启动 /etc/init.d/syslog ..."
    adb_ shell '/etc/init.d/syslog start' 2>/dev/null || true
    sleep 1
fi

if [ "$WITH_MGR" = 1 ]; then
    echo "  启动 cam_mgr（由它拉起 media_main 与开机检查）"
    # ★ 环境变量在这里【不必】设：media_main 的 LD_LIBRARY_PATH 与
    #   GStreamer 变量都由 start_media_main.sh 负责。cam_mgr 自己只依赖
    #   libc，正是为了"在其它运行时还没准备好时也能启动"。
    #
    # ⚠️⚠️ 必须照抄下面这个结构（本文档开头已写过，我这次又踩了一遍）：
    #      setsid sh -c '<内层重定向到日志>' < /dev/null > /dev/null 2>&1 &
    #
    #   写错的样子（实测 adb 不返回，像卡死）：
    #      setsid ./cam_mgr --conf ... < /dev/null >> log 2>&1 &
    #   —— 进程**确实起来了**，但 adb 一直挂着等不到 EOF：
    #      重定向只作用在 setsid 这条简单命令上，而 `cd && cmd &` 这层
    #      子 shell 的 stdout 仍是 adb 的管道。
    #
    #   正确结构有两点同时成立：内层 sh 把输出写日志，外层（子 shell 本身）
    #   三个 fd 全部指向 /dev/null，adb 才能立刻读到 EOF。
    #   ★ 这与 media_main 的启动写法必须保持完全一致 —— 两处都活下来，
    #     才能说明"这套模式在本平台成立"，而不是碰巧。
    adb_ shell "cd $BOARD_APP_DIR && \
        setsid sh -c './cam_mgr --conf $BOARD_MGR_DIR/mgr.conf' \
        < /dev/null > /dev/null 2>&1 &"
    sleep 3
else
    adb_ shell "cd $BOARD_APP_DIR && \
        setsid sh -c '. $BOARD_GST_DIR/gst-env.sh; cd $BOARD_APP_DIR && \
            LD_LIBRARY_PATH=$BOARD_LIB_DIR:$BOARD_GST_DIR/lib ./media_main \
                --sub-encode \
                --webrtc --webrtc-http-port 8000 \
                --webrtc-static $BOARD_WRTC_STATIC \
                $WRTC_SPK_ARGS $WRTC_TLS_ARGS' \
            < /dev/null > /dev/null 2>&1 &"
    sleep 1
fi

# ---- 推送网页与 GStreamer 运行时 ----
STATIC_SRC="$APP/tools/net/wrtc/static"
echo "  推送网页 → $BOARD_WRTC_STATIC"
adb_ shell "mkdir -p $BOARD_WRTC_STATIC" >/dev/null 2>&1
adb_ push "$STATIC_SRC/." $BOARD_WRTC_STATIC/ >/dev/null 2>&1

sleep 2

# ------------------------------------------------------------------------------
# 验证
# ------------------------------------------------------------------------------

echo
echo "=== ⑥ 验证 ==="
if [ "$WITH_MGR" = 1 ]; then
    MGR_PID="$(adb_ shell 'pidof cam_mgr' 2>/dev/null | tr -d '\r')"
    MED_PID="$(adb_ shell 'pidof media_main' 2>/dev/null | tr -d '\r')"

    if [ -z "$MGR_PID" ]; then
        echo "  ❌ cam_mgr 没起来，最后 20 行日志："
        adb_ shell "tail -n 20 $BOARD_LOG_DIR/debug.log" 2>/dev/null
        exit 1
    fi
    echo "  ✅ cam_mgr 在跑（PID $MGR_PID）"

    if [ -z "$MED_PID" ]; then
        echo "  ❌ media_main 没被拉起，最后 20 行日志："
        adb_ shell "tail -n 20 $BOARD_LOG_DIR/debug.log" 2>/dev/null
        exit 1
    fi
    echo "  ✅ media_main 在跑（PID $MED_PID，由 cam_mgr 启动）"

    # ★ 心跳是"真的在监督"的证据：进程活着不等于它在被看护，
    #   而心跳走的是 IPC（内核校验发送方身份），伪造不了。
    if adb_ shell "grep -q 'hb: peer .* online' $BOARD_LOG_DIR/debug.log" \
       2>/dev/null; then
        echo "  ✅ 心跳已建立（cam_mgr 已确认 media_main 的身份与活性）"
    else
        echo "  ⚠️  还没看到心跳日志（可能是启动日志被截断），稍后看："
        echo "      adb shell grep 'hb: peer' $BOARD_LOG_DIR/debug.log"
    fi
elif adb_ shell 'pidof media_main' >/dev/null 2>&1 && \
     [ -n "$(adb_ shell 'pidof media_main' 2>/dev/null | tr -d '\r')" ]; then
    echo "  ✅ 进程在跑（PID $(adb_ shell 'pidof media_main' | tr -d '\r')）"
else
    echo "  ❌ 进程没起来，最后 15 行日志："
    adb_ shell "tail -n 15 $BOARD_LOG_DIR/debug.log" 2>/dev/null
    exit 1
fi

echo
if [ "$TLS_ENABLE" = 1 ]; then
    echo "  ★ WebRTC（HTTPS）：https://$BOARD_IP:8000/"
    echo "      桌面浏览器会跳自签证书警告 —— 接受即可"
    echo "  ★ iPhone 开麦（三步，第③步最容易漏）："
    echo "      ① Safari 打开 https://$BOARD_IP:8000/srv.crt 并下载描述文件"
    echo "      ② 设置 → 通用 → VPN与设备管理 → 安装"
    echo "      ③ ★ 设置 → 通用 → 关于本机 → 证书信任设置 → 打开它"
    echo "      ④ 回到 Safari 打开 https://$BOARD_IP:8000/ ，点开始，开麦对讲"
else
    echo "  ★ WebRTC（HTTP）：http://$BOARD_IP:8000/"
    echo "      ⚠️ 此模式下手机浏览器拿不到麦克风（非安全上下文）"
fi
echo "  RTSP  ：rtsp://$BOARD_IP:554/cam/main"
echo "  日志  ：adb -s $BOARD shell tail -f $BOARD_LOG_DIR/debug.log"
echo "        （按进程：$BOARD_LOG_DIR/media_main.log / cam_mgr.log / ota_main.log）"
