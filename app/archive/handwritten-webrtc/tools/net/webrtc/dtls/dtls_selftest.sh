#!/bin/bash
# ==============================================================================
#  dtls_selftest.sh —— DTLS 模块自检
# ==============================================================================
#
#  三个用途：
#    ① 检查开发机的 OpenSSL 版本与头文件
#    ② 编译 dtls_session.c（严格选项），把警告/错误分类汇总
#    ③ 用 openssl s_client 做【真实 DTLS 客户端】完成端到端握手
#
#  为什么用 openssl s_client 当客户端（而不是自己写）：
#    s_client 是【独立实现】，能验证我们服务端的正确性。
#    这正是关卡 2 里"Python 交叉验证"的同样思路。
# ==============================================================================

set -u

TOOLS="/home/oysh/rv1126b-ipc/app/tools"
LIB="/home/oysh/rv1126b-ipc/app/lib"
DTLS_DIR="$TOOLS/net/webrtc/dtls"
DTLS_SRC="$LIB/net/webrtc/dtls"

CC="${CC:-gcc}"
CFLAGS="-std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter"

echo "=============================================================="
echo "  DTLS 模块自检"
echo "=============================================================="

# ------------------------------------------------------------------------------
# ① 环境检查
# ------------------------------------------------------------------------------

echo
echo "[1/4] 环境检查"
echo "--------------------------------------------------------------"

printf '  gcc        : '; gcc --version | head -1
printf '  openssl(库) : '; openssl version
printf '  openssl(头) : '
if [ -f /usr/include/openssl/ssl.h ]; then
    grep -m1 "OPENSSL_VERSION_TEXT" /usr/include/openssl/opensslv.h 2>/dev/null \
        | sed 's/.*"\(.*\)".*/\1/' || echo "存在但读不到版本"
else
    echo "❌ 缺 /usr/include/openssl/ssl.h —— 需要 libssl-dev"
    echo "     安装： sudo apt install libssl-dev"
fi

printf '  pkg-config : '
if pkg-config --exists openssl 2>/dev/null; then
    pkg-config --modversion openssl
else
    echo "(无)"
fi

# ------------------------------------------------------------------------------
# ② 编译
# ------------------------------------------------------------------------------

echo
echo "[2/4] 编译 dtls_session.c"
echo "--------------------------------------------------------------"

if [ ! -f "$DTLS_SRC/dtls_session.c" ]; then
    echo "  ❌ 找不到 $DTLS_SRC/dtls_session.c"
    exit 1
fi

COMPILE_LOG="/tmp/dtls-compile.log"
if $CC $CFLAGS -c "$DTLS_SRC/dtls_session.c" \
        -o /tmp/dtls_session.o -I"$DTLS_SRC" 2>"$COMPILE_LOG"; then
    echo "  ✅ 编译通过（无警告）"
else
    echo "  ❌ 编译失败"
    echo
    echo "  ---- 错误分类 ----"
    echo "  [deprecated] 弃用 API（OpenSSL 3.x 常见）："
    grep -c "deprecated" "$COMPILE_LOG" 2>/dev/null || echo "      0"
    echo "  [implicit] 缺失头文件："
    grep "implicit declaration" "$COMPILE_LOG" 2>/dev/null \
        | sed 's/.*function //' | sort -u | sed 's/^/      /'
    echo
    echo "  ---- 完整输出（前 60 行）----"
    head -60 "$COMPILE_LOG" | sed 's/^/  /'
    echo
    echo "  ---- 如果是 deprecated 警告，处理办法 ----"
    echo "    在 dtls_session.c 顶部（#include 之前）加："
    echo "      #pragma GCC diagnostic ignored \"-Wdeprecated-declarations\""
    echo "    或用条件编译包住相关函数"
    exit 1
fi

# ------------------------------------------------------------------------------
# ③ 编译测试程序
# ------------------------------------------------------------------------------

echo
echo "[3/4] 编译 dtls_probe（测试用服务端）"
echo "--------------------------------------------------------------"

if [ ! -f "$DTLS_DIR/dtls_probe.c" ]; then
    echo "  ⚠ 找不到 dtls_probe.c，跳过端到端测试"
    echo "     （需要先创建这个测试程序，见 README）"
    exit 0
fi

if $CC $CFLAGS -o /tmp/dtls_probe "$DTLS_DIR/dtls_probe.c" \
        "$DTLS_SRC/dtls_session.c" \
        -I"$DTLS_SRC" -lssl -lcrypto 2>/tmp/dtls-probe-compile.log; then
    echo "  ✅ 编译通过"
else
    echo "  ❌ 编译失败："
    head -40 /tmp/dtls-probe-compile.log | sed 's/^/  /'
    exit 1
fi

# ------------------------------------------------------------------------------
# ④ 端到端握手测试
# ------------------------------------------------------------------------------

echo
echo "[4/4] 端到端 DTLS 握手（客户端 = openssl s_client）"
echo "--------------------------------------------------------------"

PORT=4445
SRV_LOG=/tmp/dtls-probe-srv.log
CLI_LOG=/tmp/dtls-probe-cli.log

pkill -f "dtls_probe" 2>/dev/null
sleep 0.5

# 起我们的 DTLS 服务端
# ★ 优先用已有证书文件（走 SSL_CTX_use_certificate_file，标准路径）
#   —— 自动生成自签证书那条路在 OpenSSL 1.1.1 上有问题，见下
if [ -f /tmp/dtls-normal.crt ] && [ -f /tmp/dtls-normal.key ]; then
    echo "  [使用证书 /tmp/dtls-normal.crt]"
    /tmp/dtls_probe "$PORT" /tmp/dtls-normal.crt /tmp/dtls-normal.key \
        > "$SRV_LOG" 2>&1 &
else
    echo "  [未找到 /tmp/dtls-normal.crt，尝试自动生成]"
    /tmp/dtls_probe "$PORT" > "$SRV_LOG" 2>&1 &
fi
SRV_PID=$!
sleep 1.5

if ! kill -0 "$SRV_PID" 2>/dev/null; then
    echo "  ❌ 服务端启动失败："
    sed 's/^/      /' "$SRV_LOG"
    exit 1
fi

echo "  [服务端 pid=$SRV_PID 监听 $PORT]"
echo

# openssl s_client 当客户端
timeout 10 openssl s_client \
    -dtls1_2 -connect "127.0.0.1:$PORT" \
    -use_srtp SRTP_AES128_CM_SHA1_80 \
    > "$CLI_LOG" 2>&1
CLI_RC=$?

sleep 1
kill "$SRV_PID" 2>/dev/null
wait "$SRV_PID" 2>/dev/null

echo "  ---- 服务端日志 ----"
sed 's/^/      /' "$SRV_LOG"
echo
echo "  ---- 客户端关键输出 ----"
grep -iE "verify|Cipher|Protocol|SRTP|error|expired" "$CLI_LOG" 2>/dev/null \
    | head -15 | sed 's/^/      /'
echo

echo "  ---- 判定 ----"
CIPHER="$(grep -E '^ *Cipher *:' "$CLI_LOG" 2>/dev/null | head -1 | sed 's/.*: *//')"
printf '  Cipher: %s\n' "${CIPHER:-（无）}"

if [ -z "${CIPHER:-}" ] || [ "$CIPHER" = "0000" ] || [ "$CIPHER" = "(NONE)" ]; then
    printf '  \033[31m❌ 握手失败\033[0m\n'
    echo
    echo "  排查方向："
    echo "    1. 看服务端日志里的 [openssl] 行"
    echo "    2. 检查 DTLSv1_listen 是否通过 cookie 交换"
    echo "    3. 客户端退出码=$CLI_RC"
    exit 1
fi

printf '  \033[32m✅ 握手成功\033[0m\n'
echo
if grep -qi "SRTP" "$SRV_LOG" 2>/dev/null; then
    echo "  ★ SRTP profile 已协商（服务端日志里有 SRTP 行）"
fi
echo
echo "=============================================================="
echo "  关键验证点"
echo "=============================================================="
echo "  · 服务端日志应出现：cookie 校验通过 → ★ DTLS 握手成功"
echo "  · 服务端应打出指纹（可拿去和证书文件比对）"
echo "  · 服务端应打出 SRTP profile 名"
echo "  · 若一切正常 → DTLS 模块可用，可进关卡 4（密钥对接）"
echo "=============================================================="
echo "  日志：$SRV_LOG"
echo "        $CLI_LOG"
echo "=============================================================="