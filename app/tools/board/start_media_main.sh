#!/bin/sh
# ==============================================================================
# start_media_main.sh —— 拉起媒体进程（media_main）
#
# 谁调用它：cam_mgr（管理进程）。cam_mgr 用 fork + exec 执行本脚本，
#           之后靠 SIGCHLD / waitpid 判断"媒体进程还在不在"。
#
# 为什么不把启动参数写死在 cam_mgr 里，而是单独一个脚本：
#   media_main 必须带着两样"环境"才能起来，而这两样都会变、且和板子部署
#   强相关，不该混进管理逻辑：
#     ① gst-env.sh —— GStreamer 插件扫描路径等环境变量
#     ② LD_LIBRARY_PATH —— 指向 /userdata/webrtc/lib 和 gst/lib
#        （rootfs 是只读 squashfs，libopus / libgstwebrtc 装不进 /usr/lib，
#          不设这个变量 media_main 连 so 都找不到，直接 exec 失败)
#   固化在这里之后，cam_mgr 只管"启动 / 看门狗 / 拉起"，
#   业务参数（端口、网页目录、扬声器音量）改这里即可 —— 不用重编译 cam_mgr。
#
# ★★ 本脚本必须以 exec 交出进程身份，不能用 `./media_main ... &`：
#   cam_mgr 的 child **就是**这个脚本。若脚本用 `&` 起媒体进程然后自己退出：
#     · cam_mgr 会看到"child 退出且退出码 0" → 误判成一次异常退出并触发重启
#     · media_main 变成孤儿被 init 收养，cam_mgr 再也收不到它的退出通知，
#       只能等心跳超时（慢一个数量级，且拿不到退出码/信号）
#   用 exec：本 shell 被原地替换成 media_main，**PID 不变** ⇒
#   cam_mgr 的 child 就是媒体进程本体，waitpid 一返回就知道是谁、怎么死的。
# ==============================================================================

APP_DIR=/userdata
LIB_DIR=/userdata/webrtc/lib
GST_DIR=/userdata/gst
WRTC_STATIC=/userdata/wrtc/static
LOG_DIR=/userdata/log

# ★★ 运行时位置采用【rootfs 为主，/userdata 可覆盖】
#
#   2026-11-15 之前是相反的（全部靠 /userdata）。后果：/userdata 刷机时
#   被格式化 ⇒ 固件不自包含，烧完设备不工作，必须先连开发机跑脚本。
#
#   现在的规则：
#     · rootfs 那份是【基线】，保证烧完即用；
#     · /userdata 那份是【覆盖】，存在时优先 —— 这样改一行代码推一个
#       二进制就能试，不必每次刷固件。
#
#   ★ 为什么覆盖优先而不是反过来：
#     刷固件是"换整体"，推文件是"试局部"。后者的意图更明确
#     （我刚刚故意推上去的），所以它应该赢。
APP_DIR=/userdata
if [ -x /userdata/media_main ]; then
    MEDIA_BIN=/userdata/media_main
else
    MEDIA_BIN=/usr/bin/media_main
    APP_DIR=/
fi

# ★ GStreamer 插件目录：
#   rootfs 版本装在 /usr/lib/gstreamer-1.0（libgstreamer 的默认系统路径），
#   不需要设 GST_PLUGIN_PATH。/userdata/gst 若存在则叠加上去（覆盖用）。
if [ -d /userdata/gst/lib ]; then
    GST_DIR=/userdata/gst
else
    GST_DIR=
fi

# ★★ 这一行由 deploy_board.sh 【生成时覆盖】，请勿手工编辑：
#     deploy 会按当时的选项（--http / 默认 TLS）改写 MEDIA_EXTRA_ARGS，
#     所以"板子上跑的参数"和"部署时选的参数"永远一致。
#     仓库里这份是默认值（TLS + 扬声器），手工拷到板子上也能用。
MEDIA_EXTRA_ARGS="--webrtc-tls --webrtc-speaker --webrtc-speaker-volume 40"

# ★★ 可选：公网信令配置（单独文件，**不入库**）
#
#   为什么放文件而不是写在这个脚本里：
#   ① 里面含设备 token —— 写进仓库就等于把 token 公开了
#      （本仓库现在还是私有的，但一旦分享/开源就是事故）
#   ② 同一套固件要能换服务器（测试环境 / 生产环境）而不用改脚本
#   ③ 不想开公网时，删掉这个文件即可，固件行为退化为"只有局域网"
#
#   文件格式（shell 变量，一行一个）：
#       WRTC_WS_URL=wss://1.2.3.4:8443/ws
#       WRTC_WS_TOKEN=xxxx
#       WRTC_WS_ID=cam-01
#       WRTC_WS_CA=/userdata/webrtc/srv.crt   ← wss:// 时**必需**
#       WRTC_STUN=stun://1.2.3.4:3478
#       WRTC_TURN=turn://user:pass@1.2.3.4:3478
#       WRTC_ICE_RELAY=1                      ← 强制只走 TURN 中继（排障/兜底）
#
#   ⚠️ 注意不能只配 WS 不配 STUN/TURN：跨公网时双方拿不到可用的
#      候选地址，ICE 会一直停在 checking（画面永远不出来）。
#
#   ★★ WRTC_WS_CA 为什么必需：
#      本板 rootfs 没有 ca-certificates 包（连 /etc/ssl/certs/ 都不存在）
#      ⇒ curl 零信任根 ⇒ wss 握手必失败。
#      把服务端的 srv.crt 推上来，这里指向它。
#      ⚠️ 不要用 -k / VERIFYPEER=0 绕过：信令里带访问码和 SDP，
#         关验证等于把 wss 降级成“只防旁观”。
WRTC_SIGNAL_CONF=/userdata/webrtc/signal.conf
SIGNAL_ARGS=""

if [ -r "$WRTC_SIGNAL_CONF" ]; then
    # shellcheck disable=SC1090
    . "$WRTC_SIGNAL_CONF"
    [ -n "$WRTC_WS_URL" ]   && SIGNAL_ARGS="$SIGNAL_ARGS --webrtc-ws $WRTC_WS_URL"
    [ -n "$WRTC_WS_TOKEN" ] && SIGNAL_ARGS="$SIGNAL_ARGS --webrtc-ws-token $WRTC_WS_TOKEN"
    [ -n "$WRTC_WS_ID" ]    && SIGNAL_ARGS="$SIGNAL_ARGS --webrtc-ws-id $WRTC_WS_ID"
    [ -n "$WRTC_WS_CA" ]    && SIGNAL_ARGS="$SIGNAL_ARGS --webrtc-ws-ca $WRTC_WS_CA"
    [ -n "$WRTC_STUN" ]     && SIGNAL_ARGS="$SIGNAL_ARGS --webrtc-stun $WRTC_STUN"
    [ -n "$WRTC_TURN" ]     && SIGNAL_ARGS="$SIGNAL_ARGS --webrtc-turn $WRTC_TURN"
    # ★ 强制中继：非空且不为 0 就开。用途有两个——
    #   ① 排障：排除 IPv6 直连 / NAT 直连造成的“单向媒体”
    #   ② 兜底：某些 4G/企业网只放行到标准端口的流量
    #   ⚠️ 开了以后所有媒体都算服务器流量
    if [ -n "$WRTC_ICE_RELAY" ] && [ "$WRTC_ICE_RELAY" != "0" ]; then
        SIGNAL_ARGS="$SIGNAL_ARGS --webrtc-ice-relay"
    fi
fi

# ① GStreamer 运行时环境
#
#   rootfs 装的 GStreamer（librknnrt 同期进固件的那批）已经把插件放在
#   /usr/lib/gstreamer-1.0 —— 那是 libgstreamer 编译时的默认系统路径，
#   **不需要任何环境变量**。这是刻意的：少一个变量就少一个
#   "忘了设导致 webrtcbin 找不到"的坑。
#
#   /userdata/gst 只在【需要覆盖固件里的版本】时才存在（deploy_gst_runtime.sh
#   推的）。存在时把它加到插件路径和库路径的最前面。
if [ -n "$GST_DIR" ] && [ -r "$GST_DIR/gst-env.sh" ]; then
    echo "start_media_main: using /userdata/gst (override rootfs runtime)"
    . "$GST_DIR/gst-env.sh"
fi

# ② 插件扫描器
#
#   GStreamer 用它把插件扫描放到子进程（插件崩溃不带死主进程）。
#   编译时的默认路径取决于构建前缀 —— vendored 那份按 ALIENTEK 的
#   prefix 编的，未必等于 Yocto 的 /usr/libexec。这里显式指定，
#   避免"找不到扫描器"导致静默降级成进程内扫描。
if [ -x /usr/libexec/gstreamer-1.0/gst-plugin-scanner ]; then
    GST_PLUGIN_SCANNER=/usr/libexec/gstreamer-1.0/gst-plugin-scanner
    export GST_PLUGIN_SCANNER
fi

# ③ 动态库搜索路径
#
#   rootfs 里的库（GStreamer/NPU/motion）靠默认搜索路径就能找到，
#   **不需要** LD_LIBRARY_PATH。
#   只有 /userdata 下的覆盖副本需要显式加进去。
LP=""
[ -d "$LIB_DIR" ]              && LP="$LIB_DIR"
[ -n "$GST_DIR" ] && [ -d "$GST_DIR/lib" ] && LP="${LP:+$LP:}$GST_DIR/lib"
[ -d /userdata/lib ]           && LP="${LP:+$LP:}/userdata/lib"
[ -n "$LP" ] && LD_LIBRARY_PATH="$LP" && export LD_LIBRARY_PATH

# ④ 网页资源：/userdata 覆盖优先，否则用固件里的
if [ -d "$WRTC_STATIC" ]; then
    :
elif [ -d /usr/share/cam/wrtc ]; then
    WRTC_STATIC=/usr/share/cam/wrtc
fi

# ⑤ 日志：由 media_main 内部 cam_log_capture_stdio() 捕获 stderr 并
#    通过 syslog 发送给 rsyslogd；不再重定向到 cam.log。

# core dump：core_pattern 为 pipe 模式时不依赖 ulimit，
# 但显式放开可兼容未来改回直接文件路径。
ulimit -c unlimited 2>/dev/null || true

cd "$APP_DIR" || exit 1

exec "$MEDIA_BIN" \
    --sub-encode \
    --webrtc --webrtc-http-port 8000 \
    --webrtc-static "$WRTC_STATIC" \
    $MEDIA_EXTRA_ARGS \
    $SIGNAL_ARGS \
    "$@"
