#!/bin/bash
# ==============================================================================
#  dtls_cert_date_test.sh —— DTLS 证书有效期是否被校验？
# ==============================================================================
#
#  背景（2026-09-19 发现）：
#    MediaMTX 的 webrtcServerCert/webrtcServerKey 是【HTTPS 信令】的证书，
#    不是 DTLS 证书 —— DTLS 证书由 MediaMTX 内部【每次会话随机生成】。
#    所以没法用 MediaMTX 做"指定一张过期证书"的实验。
#
#  本脚本改用 openssl 自己的 DTLS client/server 做对照：
#    组 A：过期证书（2019-2020）
#    组 B：正常证书（2000-2100）
#    观察：DTLS 握手是否成功，以及是否报证书日期错误
#
#  注意：openssl s_client 不是 Chrome，行为可能有差异。
#        本脚本只能回答"DTLS 层是否做日期校验"，
#        不能 100% 等价于"Chrome 是否做日期校验"。
#
#  用法： bash dtls_cert_date_test.sh
# ==============================================================================

set -u

PORT=4444
DTLS_DIR="/home/oysh/rv1126b-ipc/app/tools/net/webrtc/dtls"
TMP="/tmp/dtls-date-test"
mkdir -p "$TMP"

SRV_LOG="$TMP/s_server.log"
CLI_LOG="$TMP/s_client.log"

c_ok()   { printf '\033[32m%s\033[0m' "$1"; }
c_bad()  { printf '\033[31m%s\033[0m' "$1"; }
c_warn() { printf '\033[33m%s\033[0m' "$1"; }

# ------------------------------------------------------------------------------
# 跑一组测试
# 参数： <名称> <证书> <私钥>
# ------------------------------------------------------------------------------
run_case() {
    local name="$1" crt="$2" key="$3"

    printf '\n==============================================================\n'
    printf '  组：%s\n' "$name"
    printf '==============================================================\n'

    printf '  证书日期：'
    openssl x509 -in "$crt" -noout -dates 2>&1 | tr '\n' ' '
    printf '\n'

    printf '  指纹    ：'
    openssl x509 -in "$crt" -noout -fingerprint -sha256 2>&1 | cut -d= -f2
    printf '\n'

    # ---- 起 DTLS 服务端 ----
    pkill -f "s_server.*$PORT" 2>/dev/null
    sleep 0.5

    # ★ 必须用 -listen：DTLS 防放大要先生HelloVerifyRequest
    # ★ 不用 nohup，避免输出缓冲导致日志不及时
    timeout 15 openssl s_server \
        -dtls1_2 -listen -accept "$PORT" \
        -cert "$crt" -key "$key" \
        -use_srtp SRTP_AES128_CM_SHA1_80 \
        -state -msg \
        > "$SRV_LOG" 2>&1 &
    local srv_pid=$!

    # ★ 轮询等待它真正开始监听（日志里出现 ACCEPT）
    local waited=0
    while [ "$waited" -lt 40 ]; do
        if grep -q "ACCEPT" "$SRV_LOG" 2>/dev/null; then
            break
        fi
        # 已退出就不用等了
        if ! kill -0 "$srv_pid" 2>/dev/null; then
            break
        fi
        sleep 0.1
        waited=$((waited + 1))
    done

    if ! kill -0 "$srv_pid" 2>/dev/null; then
        c_bad "  ✗ 服务端启动失败（已退出）"; printf '\n'
        sed 's/^/      /' "$SRV_LOG" | head -20
        return
    fi
    printf '  [服务端就绪，等了 %d0ms]\n' "$waited"

    # ---- DTLS 客户端连接 ----
    # ★ -verify_return_error：让验证失败时真的退出，
    #   否则 openssl 默认"验证失败也继续"，会看到假的 Verify OK
    timeout 8 openssl s_client \
        -dtls1_2 -connect "127.0.0.1:$PORT" \
        -use_srtp SRTP_AES128_CM_SHA1_80 \
        -verify_return_error \
        > "$CLI_LOG" 2>&1
    local cli_rc=$?

    sleep 1
    kill "$srv_pid" 2>/dev/null
    wait "$srv_pid" 2>/dev/null

    # ---- 分析结果 ----
    printf '  客户端退出码：%d\n' "$cli_rc"

    # ★★ 关键判据：Cipher 是不是真的协商出来了
    #    openssl 在握手失败时也会打印 "Verify return code: 0 (ok)"，
    #    因为那时它【根本没验证任何东西】。只有 Cipher 非 0000/NONE
    #    才能证明握手真的建立了。
    local cipher_val
    cipher_val="$(grep -E '^ *Cipher *:' "$CLI_LOG" 2>/dev/null | head -1 | sed 's/.*: *//')"
    printf '  Cipher  ：%s\n' "${cipher_val:-（无）}"

    if [ -z "$cipher_val" ] || [ "$cipher_val" = "0000" ] || \
       [ "$cipher_val" = "(NONE)" ]; then
        c_bad "  握手结果：失败（Cipher=0000/NONE）"; printf '\n'
        printf '  ⚠ 本组数据【无效】，先解决环境问题\n'
        printf '  ---- 客户端日志前 20 行 ----\n'
        head -20 "$CLI_LOG" | sed 's/^/      /'
        printf '  ---- 服务端日志前 20 行 ----\n'
        head -20 "$SRV_LOG" | sed 's/^/      /'
        return
    fi

    c_ok "  握手结果：成功"; printf '（Cipher=%s）\n' "$cipher_val"

    # ---- 日期相关错误 ----
    printf '  日期错误：'
    if grep -qiE "expired|not yet valid|has expired" "$CLI_LOG" "$SRV_LOG" 2>/dev/null; then
        c_bad "有"; printf '\n'
        grep -iE "expired|not yet valid" "$CLI_LOG" "$SRV_LOG" | head -3 | sed 's/^/      /'
    else
        c_ok "无"; printf '\n'
    fi

    # ---- SRTP 是否协商上（WebRTC 必需）----
    printf '  SRTP  ：'
    if grep -qi "SRTP" "$CLI_LOG" 2>/dev/null; then
        c_ok "已协商"; printf '\n'
        grep -i "SRTP" "$CLI_LOG" | head -3 | sed 's/^/      /'
    else
        c_warn "未看到"; printf '\n'
    fi

    # ---- verify 结果 ----
    printf '  ---- verify 相关行 ----\n'
    grep -iE "Verify return code|Verification: " "$CLI_LOG" 2>/dev/null \
        | head -3 | sed 's/^/      /'
}

# ------------------------------------------------------------------------------
# main
# ------------------------------------------------------------------------------

echo
echo "=============================================================="
echo "  DTLS 证书有效期是否被校验？"
echo "=============================================================="
echo "  openssl : $(openssl version)"
echo

# 确认证书都在
for f in "$DTLS_DIR/../../../../.." ; do : ; done

normal_crt="/tmp/dtls-normal.crt"; normal_key="/tmp/dtls-normal.key"
exp_crt="/tmp/dtls-expired.crt";   exp_key="/tmp/dtls-expired.key"

if [ ! -f "$normal_crt" ]; then
    echo "缺少 $normal_crt，先生成："
    echo "  cd $DTLS_DIR"
    echo "  python3 gen_dtls_cert.py --out /tmp/dtls-normal"
    echo "  python3 gen_dtls_cert.py --out /tmp/dtls-expired \\"
    echo "      --not-before 2019-01-01 --not-after 2020-01-01"
    exit 1
fi

run_case "B 正常证书（2000-2100）" "$normal_crt" "$normal_key"
run_case "A 已过期证书（2019-2020）" "$exp_crt" "$exp_key"

pkill -f "s_server.*$PORT" 2>/dev/null

echo
echo "=============================================================="
echo "  结论怎么看"
echo "=============================================================="
echo "  · 两组都成功、且都无日期错误"
echo "      → DTLS 层【不校验】证书日期"
echo "      → 风险 #1 解除（但注意：s_client ≠ Chrome）"
echo
echo "  · 正常证书成功、过期证书失败并报 expired"
echo "      → DTLS 层【会校验】日期"
echo "      → 风险 #1 确认存在，必须解决时钟问题"
echo
echo "  · 都失败"
echo "      → 实验环境有问题（不是证书日期问题）"
echo "      → 看上面的日志定位"
echo
echo "  日志：$SRV_LOG"
echo "        $CLI_LOG"
echo "=============================================================="
