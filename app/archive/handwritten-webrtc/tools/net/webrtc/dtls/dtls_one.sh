#!/bin/bash
# 单次 DTLS 握手测试：正常证书
# 用法： bash dtls_one.sh <crt> <key> <标签>

set -u
CRT="${1:?需要证书路径}"
KEY="${2:?需要私钥路径}"
TAG="${3:-test}"
PORT=4444
OUT="/tmp/dtls-one-$TAG"

pkill -f "s_server.*$PORT" 2>/dev/null
sleep 0.5

# ---- 服务端 ----
nohup timeout 10 openssl s_server \
    -dtls1_2 -listen -accept "$PORT" \
    -cert "$CRT" -key "$KEY" \
    -use_srtp SRTP_AES128_CM_SHA1_80 \
    > "$OUT-srv.log" 2>&1 &
SRV_PID=$!

sleep 1.5

# ---- 客户端 ----
timeout 6 openssl s_client \
    -dtls1_2 -connect "127.0.0.1:$PORT" \
    -use_srtp SRTP_AES128_CM_SHA1_80 \
    > "$OUT-cli.log" 2>&1
CLI_RC=$?

sleep 0.5
pkill -f "s_server.*$PORT" 2>/dev/null

# ---- 汇总 ----
echo "==================== [$TAG] ===================="
echo "证书日期: $(openssl x509 -in "$CRT" -noout -dates 2>&1 | tr '\n' ' ')"
echo "客户端退出码: $CLI_RC"
echo

echo "--- 握手是否建立 ---"
if grep -q "Verify return code" "$OUT-cli.log" 2>/dev/null; then
    grep "Verify return code" "$OUT-cli.log" | head -2
else
    echo "(客户端日志无 Verify return code)"
fi

if grep -qE "SSL-Session|Cipher is|CONNECTION ESTABLISHED" "$OUT-cli.log" 2>/dev/null; then
    echo "★ 有 SSL-Session / Cipher / CONNECTION ESTABLISHED → 握手可能成功"
else
    echo "★ 无 SSL-Session 迹象 → 握手可能失败"
fi
echo

echo "--- 日期相关错误 ---"
if grep -qiE "expired|not yet valid" "$OUT-cli.log" "$OUT-srv.log" 2>/dev/null; then
    grep -iE "expired|not yet valid" "$OUT-cli.log" "$OUT-srv.log" | head -5
else
    echo "(无)"
fi
echo

echo "--- 客户端日志尾部 ---"
tail -18 "$OUT-cli.log" 2>/dev/null
echo

echo "--- 服务端日志尾部 ---"
tail -10 "$OUT-srv.log" 2>/dev/null
echo "================================================"
