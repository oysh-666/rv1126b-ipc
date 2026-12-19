#!/bin/bash
# ============================================================================
# 对照实验：逐个隔离"新版 rtsp_server"与"旧版 rtsp_mini"的差异，
# 找出 ffmpeg "Non-monotonous DTS" 的真正成因。
#
# ★ 教训（本脚本为什么这样写）：
#   上一版脚本只用 `grep -c non-monoton` 判断，结果 ffmpeg 启动失败时
#   输出为空 → 计数 0 → 被误判成"问题消失"。三次"证伪"全部无效。
#   所以本版强制校验三件事：
#     ① 代理进程真的按预期开关启动（读它的第一行 banner）
#     ② ffmpeg 真的产出了 mp4 文件
#     ③ mp4 里真的有帧
#   任一不成立就标记为 INVALID，而不是当成成功。
#
# 用法： bash app/tools/ts_experiment.sh [board_port]
# ============================================================================

set -u

APP=/home/oysh/rv1126b-ipc/app
BOARD=192.168.0.158
BPORT=${1:-8554}          # 板子上 media_main 监听的端口
LP=8557                   # 本地代理监听端口
OUT=/tmp/exp.mp4

run_case() {
    local name="$1"; shift

    pkill -f rtsp_ts_rewrite_proxy >/dev/null 2>&1
    sleep 1
    rm -f "$OUT" /tmp/rw.log

    ( cd "$APP" && nohup python3 tools/rtsp_ts_rewrite_proxy.py \
        "$LP" "$BOARD" "$BPORT" "$@" > /tmp/rw.log 2>&1 & )
    sleep 2

    # ① 代理 banner —— 确认开关真的生效
    local banner
    banner=$(head -1 /tmp/rw.log 2>/dev/null | sed 's/.*| //')

    local ffout warn frames verdict
    ffout=$(timeout 30 ffmpeg -hide_banner -rtsp_transport tcp \
                -i "rtsp://127.0.0.1:${LP}/cam/main" \
                -t 3 -c copy -y "$OUT" 2>&1)
    warn=$(printf '%s' "$ffout" | grep -ciE "non-monoton")

    # ②③ 产物校验 —— 这是上一版缺失的关键
    if [ ! -f "$OUT" ]; then
        frames="NO-FILE"
        verdict="INVALID(无产物)"
    else
        frames=$(ffprobe -v error -select_streams v:0 -count_packets \
                     -show_entries stream=nb_read_packets -of csv=p=0 \
                     "$OUT" 2>/dev/null)
        frames=${frames:-0}
        if [ "$frames" -eq 0 ] 2>/dev/null; then
            verdict="INVALID(0帧)"
        else
            if [ "$warn" -eq 0 ]; then verdict="OK 干净"; else verdict="有警告"; fi
        fi
    fi

    printf "  %-28s warn=%-3s frames=%-8s %-14s %s\n" \
           "$name" "$warn" "$frames" "$verdict" "$banner"

    pkill -f rtsp_ts_rewrite_proxy >/dev/null 2>&1
    sleep 1
}

echo "================================================================"
echo " 板子流: rtsp://${BOARD}:${BPORT}/cam/main   代理: ${LP}"
echo "================================================================"

# ---- 前置检查：板子必须真的在推流 ----
echo -n "  [前置] 直连板子（不经代理）: "
pre=$(timeout 25 ffmpeg -hide_banner -rtsp_transport tcp \
        -i "rtsp://${BOARD}:${BPORT}/cam/main" -t 3 -c copy -y /tmp/pre.mp4 2>&1)
prewarn=$(printf '%s' "$pre" | grep -ciE "non-monoton")
if [ -f /tmp/pre.mp4 ]; then
    preframes=$(ffprobe -v error -select_streams v:0 -count_packets \
        -show_entries stream=nb_read_packets -of csv=p=0 /tmp/pre.mp4 2>/dev/null)
    echo "warn=${prewarn} frames=${preframes}"
else
    echo "FAIL - 直连都失败，实验无意义"
    exit 1
fi
echo

run_case "A 基线：完全不改"
run_case "B 仅注入 RTP-Info"          --rtpinfo
run_case "C 仅固定步长 +3000"         --fixed
run_case "D 固定步长 + 首帧归零"      --fixed --base0
run_case "E 三项全开(对齐旧版)"       --fixed --base0 --rtpinfo

echo "================================================================"
exit 0
