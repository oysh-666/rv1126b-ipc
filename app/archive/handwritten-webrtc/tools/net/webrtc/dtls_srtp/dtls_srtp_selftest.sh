#!/bin/bash
# ==============================================================================
#  dtls_srtp_selftest.sh —— 关卡 4（DTLS ↔ SRTP 对接）自检
# ==============================================================================
#
#  用法：
#    ./dtls_srtp_selftest.sh          # 全跑
#    ./dtls_srtp_selftest.sh -c       # 先清理重建 libsrtp 原生库
#
#  三个阶段：
#    ① 编译 dtls_srtp.c（严格选项，-Werror 零警告）
#    ② 跑 C 单测（39 项断言：拆分偏移 + 角色对称 + 加解密 + 参数校验）
#    ③ ★ 跑【独立实现交叉验证】—— Python 手写 RFC 3711 解我们加密的包
#
#  ⚠️ 为什么 ③ 不可省略：
#     ①② 是"自己验自己" —— 如果对 RFC 的理解本身就错了，
#     C 单测会一起错（对称错误互相抵消，看起来"全过"）。
#     只有 ③ 用完全独立的实现解开我们的包，才能证明"能跟浏览器互通"。
#     这正是关卡 2（STUN）用 Python 交叉验证的同一个思路。
# ==============================================================================

set -u

# ------------------------------ 路径 ------------------------------
PROJ="/home/oysh/rv1126b-ipc"
APP="$PROJ/app"
SRC_DIR="$APP/lib/net/webrtc/dtls_srtp"
DTLS_DIR="$APP/lib/net/webrtc/dtls"
SRTP_DIR="$APP/lib/net/srtp"
TOOL_DIR="$APP/tools/net/webrtc/dtls_srtp"

LIBSRTP_SRC="$PROJ/sources/libsrtp"
LIBSRTP_NATIVE="/tmp/libsrtp-native"
WORK="/tmp/dtls_srtp_selftest"

CC="${CC:-gcc}"
CFLAGS="-std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter"

# 需要链接的三个源文件
LINK_SRCS="$SRC_DIR/dtls_srtp.c $DTLS_DIR/dtls_session.c $SRTP_DIR/srtp_session.c"
LINK_INCS="-I$SRC_DIR -I$DTLS_DIR -I$SRTP_DIR -I$LIBSRTP_NATIVE/include"
LINK_LIBS="-L$LIBSRTP_NATIVE -lsrtp2 -lssl -lcrypto"

mkdir -p "$WORK"

PASS=0
FAIL=0

hr() { echo "--------------------------------------------------------------"; }

echo "=============================================================="
echo "  关卡 4 自检 —— DTLS ↔ SRTP 密钥对接"
echo "=============================================================="

# ==============================================================================
# ㋐ 依赖准备
# ==============================================================================

echo
echo "[1/5] 依赖检查"
hr

printf '  gcc          : '; $CC --version | head -1
printf '  openssl      : '; openssl version
printf '  python3      : '; python3 --version 2>&1

if [ ! -f "$LIBSRTP_NATIVE/libsrtp2.so.1" ]; then
    echo "  ⚠ libsrtp 原生库不在 $LIBSRTP_NATIVE —— 现在构建"
    ( cd "$LIBSRTP_SRC" && \
      meson setup "$LIBSRTP_NATIVE" -Dtests=enabled \
            -Dcrypto-library=openssl -Dpcap-tests=disabled \
            -Dcrypto-library-kdf=disabled >/dev/null 2>&1 && \
      ninja -C "$LIBSRTP_NATIVE" >/dev/null 2>&1 ) \
        || { echo "  ❌ libsrtp 构建失败"; exit 1; }
    echo "  ✅ libsrtp 已构建"
else
    echo "  ✅ libsrtp 原生库就绪"
fi

# ==============================================================================
# ㋑ 编译被测源码（-Werror）
# ==============================================================================

echo
echo "[2/5] 编译 dtls_srtp.c（-Werror 零容忍）"
hr

if $CC $CFLAGS -c "$SRC_DIR/dtls_srtp.c" -o "$WORK/dtls_srtp.o" $LINK_INCS \
        2>"$WORK/compile.log"; then
    echo "  ✅ 编译通过（无警告）"
    PASS=$((PASS + 1))
else
    echo "  ❌ 编译失败"
    sed 's/^/     /' "$WORK/compile.log" | head -40
    FAIL=$((FAIL + 1))
    exit 1
fi

# ==============================================================================
# ㋒ C 单测
# ==============================================================================

echo
echo "[3/5] C 单测（拆分偏移 / 角色对称 / 加解密 / 参数校验）"
hr

if $CC $CFLAGS -o "$WORK/dtls_srtp_test" \
        "$TOOL_DIR/dtls_srtp_test.c" $LINK_SRCS $LINK_INCS $LINK_LIBS \
        2>"$WORK/test_compile.log"; then
    echo "  ✅ 单测编译通过"
else
    echo "  ❌ 单测编译失败："
    sed 's/^/     /' "$WORK/test_compile.log" | head -30
    FAIL=$((FAIL + 1))
    exit 1
fi

if LD_LIBRARY_PATH="$LIBSRTP_NATIVE" "$WORK/dtls_srtp_test" > "$WORK/test.out" 2>&1; then
    # 提取结果行
    grep -E "结果：" "$WORK/test.out" | sed 's/^/  /'
    PASS=$((PASS + 1))
else
    echo "  ❌ 单测失败："
    sed 's/^/     /' "$WORK/test.out" | tail -30
    FAIL=$((FAIL + 1))
fi

# ==============================================================================
# ㋓ 发射器 —— 生成待交叉验证的数据
# ==============================================================================

echo
echo "[4/5] 生成待交叉验证的数据（发射器）"
hr

if $CC $CFLAGS -o "$WORK/dtls_srtp_emit" \
        "$TOOL_DIR/dtls_srtp_emit.c" $LINK_SRCS $LINK_INCS $LINK_LIBS \
        2>"$WORK/emit_compile.log"; then
    echo "  ✅ 发射器编译通过"
else
    echo "  ❌ 发射器编译失败："
    sed 's/^/     /' "$WORK/emit_compile.log" | head -30
    FAIL=$((FAIL + 1))
    exit 1
fi

if LD_LIBRARY_PATH="$LIBSRTP_NATIVE" "$WORK/dtls_srtp_emit" \
        "$WORK/km.hex" "$WORK/pkt.hex" "$WORK/plain.hex" > "$WORK/emit.out" 2>&1; then
    # 只显示密文包那一行，其余太长
    grep -E "密文 SRTP 包|✅ 会话对已建立" "$WORK/emit.out" | sed 's/^/  /'
    PASS=$((PASS + 1))
else
    echo "  ❌ 发射器运行失败："
    sed 's/^/     /' "$WORK/emit.out" | tail -20
    FAIL=$((FAIL + 1))
    exit 1
fi

# ==============================================================================
# ㋔ ★ 独立实现交叉验证
# ==============================================================================

echo
echo "[5/5] ★ 交叉验证 —— Python 独立实现解我们的 SRTP 包"
hr
echo "      （这一步才是「能跟浏览器互通」的真证据）"
echo

if python3 "$TOOL_DIR/dtls_srtp_crosscheck.py" \
        "$WORK/km.hex" "$WORK/pkt.hex" "$WORK/plain.hex" \
        > "$WORK/cross.out" 2>&1; then
    # 只挑关键行展示，全量在 cross.out
    grep -E "^\s+(✅|✗|→)" "$WORK/cross.out" | sed 's/^/  /'
    PASS=$((PASS + 1))
else
    echo "  ❌ 交叉验证失败："
    sed 's/^/     /' "$WORK/cross.out" | tail -25
    FAIL=$((FAIL + 1))
fi

# ==============================================================================
# 汇总
# ==============================================================================

echo
echo "=============================================================="
if [ "$FAIL" -eq 0 ]; then
    echo -e "  \033[32m✅ 全部通过（$PASS 个阶段）\033[0m"
    echo "=============================================================="
    echo
    echo "  关卡 4 核心验证完成。关键结论："
    echo "    · 60 字节拆分偏移正确（含 salt 跨过对端 key+salt 的不连续）"
    echo "    · PRF 与 RFC 3711 附录 B.3 官方向量逐字节一致"
    echo "    · 【任何符合 RFC 3711 的实现】都能解开我们加密的包"
    echo "      → 包括浏览器的 libwebrtc"
    echo
    echo "  全量输出："
    echo "    单测    : $WORK/test.out"
    echo "    发射器  : $WORK/emit.out"
    echo "    交叉验证: $WORK/cross.out"
    echo
    echo "  下一步（关卡 5/6）："
    echo "    从 SDP offer 解析对端 SSRC → 建立接收会话（双向就绪）"
    exit 0
else
    echo -e "  \033[31m❌ 有 $FAIL 个阶段失败\033[0m（$PASS 个通过）"
    echo "=============================================================="
    echo "  日志在 $WORK/"
    exit 1
fi
