#!/bin/bash
# 对照实验：逐个隔离新版 rtsp_server 与旧版 rtsp_mini 的差异，
# 看哪个是 ffmpeg "Non-monotonous DTS" 的原因。
#
# 用法： bash app/tools/ts_experiment.sh

set -u
APP=/home/oysh/rv1126b-ipc/app
BOARD=192.168.0.158
PORT=8557
OUT=/tmp/rw.mp4

run_case() {
    local name="$1"; shift
    pkill -f rtsp_ts_rewrite_proxy >/dev/null 2>&1
    sleep 1
    cd "$APP" || return 1
    nohup python3 tools/rtsp_ts_rewrite_proxy.py "$@" > /tmp/rw.log 2>&1 &
    sleep 2

    local cnt
    cnt=$(timeout 30 ffmpeg -hide_banner -rtsp_transport tcp \
              -i "rtsp://127.0.0.1:${PORT}/cam/main" \
              -t 3 -c copy -y "$OUT" 2>&1 | grep -ciE "non-monoton")

    local frames
    frames=$(ffprobe -v error -select_streams v:0 -count_packets \
                 -show_entries stream=nb_read_packets -of csv=p=0 "$OUT" 2>/dev/null)

    printf "  %-34s Non-monotonous=%-4s frames=%s\n" "$name" "$cnt" "$frames"
    pkill -f rtsp_ts_rewrite_proxy >/dev/null 2>&1
    sleep 1
}

echo "================================================================"
echo " 对照实验（目标是让 Non-monotonous 归零）"
echo "================================================================"
run_case "A 基线：完全不改"                    "$PORT" "$BOARD" 554
run_case "B 仅注入 RTP-Info"                    "$PORT" "$BOARD" 554 --rtpinfo
run_case "C 仅固定步长 +3000"                   "$PORT" "$BOARD" 554 --fixed
run_case "D 固定步长 + 首帧归零"                "$PORT" "$BOARD" 554 --fixed --base0
run_case "E 全对齐旧版（三项全开）"             "$PORT" "$BOARD" 554 --fixed --base0 --rtpinfo
echo "================================================================"
pkill -f rtsp_ts_rewrite_proxy >/dev/null 2>&1
exit 0
