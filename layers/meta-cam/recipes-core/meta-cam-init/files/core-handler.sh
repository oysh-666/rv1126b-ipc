#!/bin/sh
# ==============================================================================
# core-handler.sh —— 内核 core_pattern pipe 调用的 core 文件保存脚本
# ==============================================================================
#
# 调用方式（由 /etc/init.d/core 写入 /proc/sys/kernel/core_pattern）：
#   |/usr/share/cam/core-handler.sh %e %p %t
#
# 参数：
#   $1 = %e  进程名（comm，最多 15 字符）
#   $2 = %p  进程 PID
#   $3 = %t  崩溃时间（epoch 秒）
#
# stdin：内核输出的 ELF core 流。
#
# 输出：
#   /userdata/log/core/<exe>.<pid>.<time>.core
#
# 保留策略：最多保留 KEEP 份（最新的），自动删除更老的，防止崩溃循环
# 把 /userdata 写满。KEEP 可按需修改。
#
# ⚠️ 这是内核 usermodehelper 直接执行的脚本，运行环境：
#   · 工作目录不确定，所以全部使用绝对路径
#   · stdout/stderr 被重定向到 /dev/null，不要指望输出可见
#   · 必须把 stdin 读完，否则内核会收到 SIGPIPE/写错误
#     （目录不可用等异常路径也要 drain stdin）
# ==============================================================================

CORE_DIR=/userdata/log/core
KEEP=5

EXE=$(printf '%s' "${1:-unknown}" | tr -c 'A-Za-z0-9_.-' '_')
PID="${2:-0}"
TS="${3:-0}"
NAME="${EXE}.${PID}.${TS}.core"

# 确保目录存在（正常由 /etc/init.d/core 创建，这里兜底）
mkdir -p "$CORE_DIR" 2>/dev/null

# 目录不可用：把 core 流读掉丢弃，避免内核写管道阻塞
if [ ! -d "$CORE_DIR" ]; then
    cat > /dev/null
    exit 0
fi

# 写入前先清理，保证写入后总数不超过 KEEP
# 列表按时间倒序，保留前 KEEP-1 份旧的（留给新文件腾位置）
OLD=$(ls -t "$CORE_DIR"/*.core 2>/dev/null | sed -n "${KEEP},\$p")
if [ -n "$OLD" ]; then
    echo "$OLD" | while read -r f; do
        rm -f "$f"
    done
fi

# 先写临时文件再原子改名，避免半截 core 被误认为完整文件
TMP="$CORE_DIR/.${NAME}.part"
cat > "$TMP"
mv -f "$TMP" "$CORE_DIR/$NAME"

# 再清理一次（应对并发崩溃/竞态）
ls -t "$CORE_DIR"/*.core 2>/dev/null | sed -n "$((KEEP + 1)),\$p" | while read -r f; do
    rm -f "$f"
done

if command -v logger >/dev/null 2>&1; then
    logger -t core-handler -p local0.notice "core saved: $CORE_DIR/$NAME" 2>/dev/null || true
fi

exit 0
