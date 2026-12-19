#!/bin/bash
# ==============================================================================
#  deploy_assets.sh —— 推送板端【静态资源】（证书 + 网页），不含二进制
# ==============================================================================
#
#  ⚠️ 2026-10-09：手写 WebRTC 自研栈已归档到 app/archive/handwritten-webrtc/，
#      media_main 不再提供 HTTP 信令服务 ⇒ 没有东西消费这些资源。
#      ⇒ 接入 GStreamer webrtcbin 后本脚本会重新需要。
#
#  ★ 2026-10-18：路径已从 archive/ 改回主树，不再依赖归档目录：
#      证书 -> app/tools/net/wrtc/certs/（不存在时由本脚本现场生成）
#      静态页 -> app/tools/net/wrtc/static/（现役那一份）
#    理由：部署脚本如果依赖一个"已归档"的目录，归档就永远删不掉；
#    而静态页本来就有现役版本，证书也能现场生成。
#    归档目录里那两份是历史产物（865 行的旧页面），不再使用。
#
# ==============================================================================
#
#  用法：
#    ./deploy_assets.sh            推送证书 + 静态页
#    ./deploy_assets.sh --install-cert   只(重新)生成证书再推送
#
#  ★★★ 为什么需要这个脚本（真实踩到的坑）：
#
#   `deploy_board.sh` 只推【二进制】，从不管证书和静态页。
#   之前环境里是手工建过 `/userdata/webrtc/{dtls.crt,dtls.key,static/}`，
#   所以问题没暴露。一旦 `/userdata` 被清（刷机/恢复出厂），
#   media_main 启动后：
#     · HTTP 服务在监听，但 `GET /` 返回 **404 not found**
#     · 浏览器完全无法测试（连页面都打不开）
#   而日志里只有一句 "webrtc ready: 浏览器打开 http://..." ——
#   ★ **日志在说谎**：它以为准备好了，实际静态目录是空的。
#
#   ⚠️ 这是"启动成功的日志"与"功能可用"脱节的典型例子。
#      与关卡 10 音频那条"发送成功但没声音"是同一类问题的两面。
#
#  ★ 证书为什么要固化进仓库（而不是每次临时生成）：
#    ① 指纹会变 → 浏览器每次都要重新信任，调试体验差
#    ② 临时生成的证书容易忘记有效期问题（本项目踩过过期证书的坑）
#    ③ 项目自包含原则（与 libopus / alsa-lib 集成一致）
#
#  ⚠️ 证书是**自签名**的，仅用于开发：
#      WebRTC 的 DTLS 用指纹（SDP 里的 a=fingerprint）做校验，
#      **不依赖 CA 信任链** —— 所以自签名证书完全够用。
#      生产环境应换成正式证书（但指纹机制不变）。
# ==============================================================================

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP="$(cd "$SCRIPT_DIR/.." && pwd)"

# ⚠️ 2026-10-18：不再指向 archive/（见文件头说明）。
#    证书放主树且不进版本控制（.gitignore 里的 *.key）—— 需要时现场生成：
#      缺 dtls.crt 或给 --install-cert 都会重新签发。
CERT_DIR="$APP/tools/net/wrtc/certs"
STATIC_DIR="$APP/tools/net/wrtc/static"

BOARD_IP="${BOARD_IP:-192.168.0.159}"
BOARD="${BOARD_IP}:5555"
BOARD_DIR="/userdata/webrtc"

adb_() { adb -s "$BOARD" "$@"; }

REGEN=0
[ "${1:-}" = "--install-cert" ] && REGEN=1

echo
echo "=============================================================="
echo "  推送板端静态资源"
echo "=============================================================="

# ------------------------------------------------------------------------------
# ① 证书
# ------------------------------------------------------------------------------

if [ "$REGEN" -eq 1 ] || [ ! -f "$CERT_DIR/dtls.crt" ]; then
    echo
    echo "=== ① 生成自签名证书（EC P-256，10 年）==="
    mkdir -p "$CERT_DIR"

    # ★ 用 EC 而不是 RSA：握手更快（板子是 A7，无硬件加速），
    #   且 Chrome 对 ECDSA 证书的支持很好。
    if ! openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 \
            -keyout "$CERT_DIR/dtls.key" -out "$CERT_DIR/dtls.crt" \
            -days 3650 -nodes -subj "/CN=rv1126b-ipc" 2>/dev/null; then
        echo "  ❌ 生成失败（openssl 可用吗？）" >&2
        exit 1
    fi
    chmod 600 "$CERT_DIR/dtls.key"
    echo "  ✅ 已生成"
else
    echo
    echo "=== ① 使用已有证书（--install-cert 可重新生成）==="
fi

echo "  证书: $CERT_DIR/dtls.crt"
openssl x509 -in "$CERT_DIR/dtls.crt" -noout -dates 2>/dev/null | sed 's/^/    /'
openssl x509 -in "$CERT_DIR/dtls.crt" -noout -fingerprint -sha256 2>/dev/null \
    | sed 's/^/    /'

# ------------------------------------------------------------------------------
# ② 静态页检查
# ------------------------------------------------------------------------------

echo
echo "=== ② 静态页 ==="
if [ ! -f "$STATIC_DIR/index.html" ]; then
    echo "  ❌ 找不到 $STATIC_DIR/index.html" >&2
    exit 1
fi
echo "  index.html: $(stat -c%s "$STATIC_DIR/index.html") 字节"

# ------------------------------------------------------------------------------
# ③ 推送
# ------------------------------------------------------------------------------

echo
echo "=== ③ 连接板子 ==="
if ! adb devices | grep -q "^${BOARD}[[:space:]]*device"; then
    adb connect "$BOARD" >/dev/null 2>&1
    sleep 1
fi
if ! adb devices | grep -q "^${BOARD}[[:space:]]*device"; then
    echo "  ❌ 连不上 $BOARD" >&2
    exit 1
fi
echo "  ✅ 已连接"

echo
echo "=== ④ 推送 ==="
adb_ shell "mkdir -p $BOARD_DIR/static"

adb_ push "$CERT_DIR/dtls.crt" "$BOARD_DIR/dtls.crt" 2>&1 | tail -n 1
adb_ push "$CERT_DIR/dtls.key" "$BOARD_DIR/dtls.key" 2>&1 | tail -n 1
adb_ push "$STATIC_DIR/index.html" "$BOARD_DIR/static/index.html" 2>&1 | tail -n 1

adb_ shell "chmod 600 $BOARD_DIR/dtls.key; ls -la $BOARD_DIR $BOARD_DIR/static"

echo
echo "=============================================================="
echo "  ✅ 完成"
echo "=============================================================="
echo
echo "  下一步（★ 分两步，避免一条命令跑太久）："
echo "    adb -s $BOARD shell 'for p in \$(pidof media_main); do kill \$p; done'"
echo "    然后重启 media_main："
echo "      ./tools/deploy_board.sh"
echo
