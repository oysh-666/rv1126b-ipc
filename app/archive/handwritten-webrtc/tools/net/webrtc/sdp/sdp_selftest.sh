#!/bin/bash
# ==============================================================================
#  sdp_selftest.sh —— 关卡 5（SDP 生成/解析）自检
# ==============================================================================
#
#  用法：
#    ./sdp_selftest.sh               # 全跑
#    ./sdp_selftest.sh my_offer.sdp  # 额外用指定的真实 offer 跑一遍演练
#
#  四个阶段：
#    ① 编译 sdp_builder.c（-Werror）
#    ② C 单测（100 项断言）
#    ③ 演练：解析样例 offer → 生成 answer（跨模块：dtls 提供真实指纹）
#    ④ ★ 字节级校验生成的 answer（CRLF / 无裸 LF / 必需字段）
#
#  ⚠️ 关于"能不能被 Chrome 接受"：
#     本脚本【测不了】。SDP 是纯文本，Chrome 的接受度取决于
#     字段组合的细节（有些是历史包袱，有些没文档）。
#     真正的验收在关卡 6：Chrome setRemoteDescription 不报错。
#     本脚本的价值是"排除低级错误"（格式/偏移/换行），
#     让关卡 6 的调试集中在真正难的地方。
# ==============================================================================

set -u

PROJ="/home/oysh/rv1126b-ipc"
APP="$PROJ/app"
SRC_DIR="$APP/lib/net/webrtc/sdp"
DTLS_DIR="$APP/lib/net/webrtc/dtls"
TOOL_DIR="$APP/tools/net/webrtc/sdp"
WORK="/tmp/sdp_selftest"

CC="${CC:-gcc}"
CFLAGS="-std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter"

mkdir -p "$WORK"

PASS=0
FAIL=0

hr() { echo "--------------------------------------------------------------"; }

echo "=============================================================="
echo "  关卡 5 自检 —— SDP 生成 / 解析"
echo "=============================================================="

# ==============================================================================
# ① 编译被测源码
# ==============================================================================

echo
echo "[1/4] 编译 sdp_builder.c（-Werror 零容忍）"
hr

if $CC $CFLAGS -c "$SRC_DIR/sdp_builder.c" -o "$WORK/sdp_builder.o" \
        -I"$SRC_DIR" 2>"$WORK/compile.log"; then
    echo "  ✅ 编译通过（无警告）"
    PASS=$((PASS + 1))
else
    echo "  ❌ 编译失败："
    sed 's/^/     /' "$WORK/compile.log" | head -30
    FAIL=$((FAIL + 1))
    exit 1
fi

# 检查老毛病：C 字符串里用 ASCII 双引号包中文
if grep -qE 'printf\("[^"]*"[^"]*"[^"]*"' "$SRC_DIR/sdp_builder.c" 2>/dev/null; then
    echo "  ⚠ 可疑：源码里可能有中文双引号问题（会导致 stray '\\347'）"
fi

# ==============================================================================
# ② C 单测
# ==============================================================================

echo
echo "[2/4] C 单测（100 项断言：解析 / 容错 / 生成 / 过滤 / 随机）"
hr

if $CC $CFLAGS -o "$WORK/sdp_builder_test" \
        "$TOOL_DIR/sdp_builder_test.c" "$SRC_DIR/sdp_builder.c" \
        -I"$SRC_DIR" 2>"$WORK/test_compile.log"; then
    echo "  ✅ 单测编译通过"
else
    echo "  ❌ 单测编译失败："
    sed 's/^/     /' "$WORK/test_compile.log" | head -30
    FAIL=$((FAIL + 1))
    exit 1
fi

if "$WORK/sdp_builder_test" > "$WORK/test.out" 2>&1; then
    grep -E "结果：" "$WORK/test.out" | sed 's/^/  /' | sed 's/^  *//; s/^/  /'
    PASS=$((PASS + 1))
else
    echo "  ❌ 单测失败："
    grep -A2 "✗" "$WORK/test.out" | sed 's/^/     /' | head -20
    tail -3 "$WORK/test.out" | sed 's/^/     /'
    FAIL=$((FAIL + 1))
fi

# ==============================================================================
# ③ 演练：offer → answer
# ==============================================================================

echo
echo "[3/4] 演练：解析 offer → 生成 answer（跨模块，用 DTLS 真实指纹）"
hr

if ! $CC $CFLAGS -o "$WORK/sdp_probe" \
        "$TOOL_DIR/sdp_probe.c" "$SRC_DIR/sdp_builder.c" \
        "$DTLS_DIR/dtls_session.c" \
        -I"$SRC_DIR" -I"$DTLS_DIR" -lssl -lcrypto 2>"$WORK/probe_compile.log"; then
    echo "  ❌ 演练工具编译失败："
    sed 's/^/     /' "$WORK/probe_compile.log" | head -30
    FAIL=$((FAIL + 1))
    exit 1
fi
echo "  ✅ 演练工具编译通过"

# 用样例 offer（模拟真实 Chrome 格式）
OFFER="$TOOL_DIR/sample_chrome_offer.sdp"
if [ ! -f "$OFFER" ]; then
    echo "  ❌ 缺少样例 offer：$OFFER"
    FAIL=$((FAIL + 1))
    exit 1
fi

if "$WORK/sdp_probe" "$OFFER" > "$WORK/probe.out" 2>&1; then
    # 关键结论行（去掉原行自带的 ✅，统一由脚本加前缀）
    grep -E "解析成功|选中 \[|生成成功|回读成功|指纹一致|ICE 凭据一致" \
        "$WORK/probe.out" | sed 's/^ *//; s/✅ //g; s/^/  ✅ /'
    PASS=$((PASS + 1))
else
    echo "  ❌ 演练失败："
    tail -20 "$WORK/probe.out" | sed 's/^/     /'
    FAIL=$((FAIL + 1))
    exit 1
fi

# ---- 如果调用方给了真实 offer，也跑一遍（★ 这才是真验证）----
if [ $# -ge 1 ] && [ -f "$1" ]; then
    echo
    echo "  ★ 用真实 offer 再跑一遍：$1"
    if "$WORK/sdp_probe" "$1" > "$WORK/probe_real.out" 2>&1; then
        grep -E "解析成功|选中 \[|生成成功|回读成功|指纹一致" \
            "$WORK/probe_real.out" | sed 's/^ *//; s/^/     /'
        echo "     ✅ 真实 offer 也能正确处理"
    else
        echo "     ❌ 真实 offer 处理失败："
        tail -12 "$WORK/probe_real.out" | sed 's/^/        /' 
        FAIL=$((FAIL + 1))
    fi
fi

# ==============================================================================
# ④ ★ 字节级校验 answer
# ==============================================================================

echo
echo "[4/4] ★ 字节级校验生成的 answer"
hr

ANSWER="/tmp/answer_generated.sdp"
if [ ! -f "$ANSWER" ]; then
    echo "  ❌ 找不到 $ANSWER"
    FAIL=$((FAIL + 1))
else
    # ---- 换行符：必须全是 CRLF，不能有裸 LF ----
    BARE_LF="$(python3 -c "
import sys
d = open('$ANSWER','rb').read()
n = sum(1 for i,b in enumerate(d) if b == 0x0a and (i == 0 or d[i-1] != 0x0d))
print(n)" 2>/dev/null)"

    CRLF_CNT="$(python3 -c "
d = open('$ANSWER','rb').read()
print(sum(1 for i,b in enumerate(d) if b == 0x0a and i > 0 and d[i-1] == 0x0d))" 2>/dev/null)"

    printf '  CRLF 行数        : %s\n' "${CRLF_CNT:-?}"
    printf '  裸 LF 数（须 0） : %s\n' "${BARE_LF:-?}"

    if [ "${BARE_LF:-1}" = "0" ]; then
        echo "  ✅ 换行格式正确（全 CRLF）"
        PASS=$((PASS + 1))
    else
        echo "  ❌ 存在裸 LF —— Chrome 可能报语法错误"
        FAIL=$((FAIL + 1))
    fi

    # ---- 必需字段逐一检查 ----
    check_field() {
        if grep -q "$1" "$ANSWER"; then
            printf '  ✅ %s\n' "$2"
            PASS=$((PASS + 1))
        else
            printf '  ❌ 缺少 %s（%s）\n' "$2" "$1"
            FAIL=$((FAIL + 1))
        fi
    }

    check_field "^v=0"                  "v=0"
    check_field "^m=video 9 UDP/TLS/RTP/SAVPF" "m=video 段"
    check_field "^a=ice-ufrag:"         "ice-ufrag"
    check_field "^a=ice-pwd:"           "ice-pwd"
    check_field "^a=fingerprint:sha-256" "fingerprint"
    check_field "^a=setup:passive"      "setup:passive（★ 我们是 DTLS server）"
    check_field "^a=rtcp-mux"           "rtcp-mux（WebRTC 强制）"
    check_field "^a=rtpmap:.* H264/90000" "rtpmap H264"
    check_field "packetization-mode=1"  "packetization-mode=1（FU-A 分片前提）"
    check_field "^a=candidate:"         "candidate"
    check_field "^a=end-of-candidates"  "end-of-candidates"
    check_field "^a=ssrc:.* msid:"      "ssrc + msid（否则 Chrome 建不出 track）"

    # ---- ICE 凭据长度（RFC 5245 下限）----
    UFRAG="$(grep -m1 '^a=ice-ufrag:' "$ANSWER" | cut -d: -f2 | tr -d '\r')"
    PWD="$(grep -m1 '^a=ice-pwd:' "$ANSWER" | cut -d: -f2 | tr -d '\r')"
    printf '  ICE ufrag 长度   : %s（须 ≥4）\n' "${#UFRAG}"
    printf '  ICE pwd 长度     : %s（须 ≥22）\n' "${#PWD}"

    if [ "${#UFRAG}" -ge 4 ] && [ "${#PWD}" -ge 22 ]; then
        PASS=$((PASS + 1))
    else
        echo "  ❌ ICE 凭据太短，Chrome 会拒绝"
        FAIL=$((FAIL + 1))
    fi
fi

# ==============================================================================
# 汇总
# ==============================================================================

echo
echo "=============================================================="
if [ "$FAIL" -eq 0 ]; then
    echo -e "  \033[32m✅ 全部通过\033[0m"
    echo "=============================================================="
    echo
    echo "  关卡 5 本地验证完成。"
    echo
    echo "  ⚠️ 但「Chrome 是否接受」测不了 —— 那要看关卡 6。"
    echo "     本脚本只能排除低级错误（格式/换行/必需字段）。"
    echo
    echo "  ★ 想做真验证：用 Chrome 生成真实 offer 后重跑"
    echo "     （见 get_offer.html 的说明）"
    echo
    echo "  日志："
    echo "    单测    : $WORK/test.out"
    echo "    演练    : $WORK/probe.out"
    echo "    answer  : /tmp/answer_generated.sdp"
    exit 0
else
    echo -e "  \033[31m❌ 有 $FAIL 项失败\033[0m（$PASS 项通过）"
    echo "=============================================================="
    echo "  日志在 $WORK/"
    exit 1
fi
