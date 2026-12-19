#!/bin/sh
# ==============================================================================
# cam-logrotate.sh —— rsyslog omfile rotation.sizeLimitCommand 调用的轮转脚本
# ==============================================================================
#
# 调用方式：
#   rsyslog 8.2402 的 rotation.sizeLimitCommand 不会自动附加文件名，
#   因此配置里必须把文件路径写在命令字符串中（脚本名后加空格）：
#     rotation.sizeLimitCommand="/usr/share/cam/cam-logrotate.sh /userdata/log/debug.log"
#   rsyslog 以 execlp(program, program, arg, NULL) 调用，脚本收到 $1=文件路径。
#
# 行为：
#   file    -> file.1
#   file.1  -> file.2
#   file.2  -> file.3
#   file.3  -> file.4
#   file.4  -> 删除
#
# 保留 4 份备份（加当前文件共 5 个），与旧 cam_log 的 FILE_MAX=5 一致。
#
# 退出码必须为 0：rsyslog 在脚本返回后重新打开原文件，
# 脚本失败会导致该 action 被挂起（不再写该文件）。
# ==============================================================================

set -u

KEEP=4

# rsyslog 会把超过 sizeLimit 的文件名作为最后一个参数传入。
# 某些配置下可能不会传参（或传的是脚本路径本身），此时无法确定目标文件：
# 直接返回 0（不做轮转，但不让 rsyslog 挂起）。
FILE="${1:-}"

if [ -z "$FILE" ]; then
    exit 0
fi

# 只接受绝对路径且必须是普通文件
case "$FILE" in
    /*) ;;
    *)  exit 0 ;;
esac

if [ ! -f "$FILE" ]; then
    exit 0
fi

i="$KEEP"
rm -f "$FILE.$i"

i=$((KEEP - 1))
while [ "$i" -ge 1 ]; do
    if [ -f "$FILE.$i" ]; then
        mv -f "$FILE.$i" "$FILE.$((i + 1))"
    fi
    i=$((i - 1))
done

mv -f "$FILE" "$FILE.1"

exit 0
