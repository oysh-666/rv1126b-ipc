#!/bin/sh
# ==============================================================================
# watch_stats.sh —— 常驻记录器：把 /status 采样成 CSV，并自动标记异常
# ==============================================================================
#
# ★ 为什么需要它（这次故障的教训）：
#
#   "开灯后卡顿、且不自愈"这种故障是【时间累积型】的 ——
#   可能跑了 40 分钟才出现，出现后也不自愈。
#   人眼盯不住 40 分钟，而一旦刷新页面现场就没了。
#
#   → 必须让机器 7x24 记录，事后回看时间线。
#
#   ★★ 关键设计：不只是"记下来"，还要【自动标出异常区间】。
#      3 万行 CSV 人眼没法看，所以脚本同时输出一个
#      "异常事件日志"（只在越界时写一行，带原因）。
#
# ★ 用法（在板子上后台跑）：
#     nohup sh /userdata/watch_stats.sh > /dev/null 2>&1 &
#
#   然后随时看：
#     tail -f /userdata/log/stats.csv     # 原始时间线
#     cat  /userdata/log/stats_alert.log  # ★ 只看异常事件（推荐）
#
#   停止：killall watch_stats.sh
#
# ★ 输出文件：
#     /userdata/log/stats.csv        时间戳 + 23 个字段（逗号分隔）
#     /userdata/log/stats_alert.log  只记录异常（带判定原因）
#
# ★ 为什么用 sh + awk 而不是 Python：
#   板子没有 python3（只有 busybox 工具集）。
# ==============================================================================

INTERVAL=2                                  # 采样间隔（秒）
CSV=/userdata/log/stats.csv
ALERT=/userdata/log/stats_alert.log
URL=http://127.0.0.1:8000/api/webrtc/status

# 字段顺序（★ 必须与下面 awk 里的下标一致）
FIELDS="packets_sent bytes_sent frames_sent pacer_queue pacer_dropped \
twcc_pkts_ok twcc_pkts_lost send_hist_miss \
nack_requested nack_retransmitted nack_miss nackbuf_hit send_errors \
rtcp_pli idr_requested rtcp_rr \
gcc_bps gcc_recv_bps gcc_estimate_us gcc_thresh_us gcc_over gcc_under \
gcc_bps_changes"

mkdir -p /userdata/log

# ---- 首次写入表头（只写一次）----
if [ ! -f "$CSV" ]; then
    {
        printf 'epoch_ms'
        for f in $FIELDS; do printf ',%s' "$f"; done
        printf '\n'
    } > "$CSV"
fi

echo "[$(date '+%F %T')] watch_stats 启动（间隔 ${INTERVAL}s）" >> "$ALERT"
echo "  CSV  : $CSV"
echo "  异常 : $ALERT"

# ---- 上一轮的累计值（用来算速率与检测"卡住"）----
PREV_PKTS=0
PREV_TWCC_LOST=0
PREV_PLI=0
PREV_SENT=0
PREV_BYTES=0
PREV_TS=0

while true; do
    # ---- 取一次 status（板子自己访问自己）----
    JSON=$(wget -q -O - --timeout=3 "$URL" 2>/dev/null)
    if [ -z "$JSON" ]; then
        sleep "$INTERVAL"
        continue
    fi

    # ---- 解析 JSON ----
    # ★ 不用 jq（板子没有），用 awk 的字符串匹配。
    #   ⚠️ 每个 key 都是唯一的，所以用 index() 精确匹配 "key": 形式，
    #      避免 "gcc_bps" 误匹配到 "gcc_bps_changes"（前缀陷阱）。
    LINE=$(echo "$JSON" | awk '
    {
        s = $0
        n = split("packets_sent bytes_sent frames_sent pacer_queue pacer_dropped twcc_pkts_ok twcc_pkts_lost send_hist_miss nack_requested nack_retransmitted nack_miss nackbuf_hit send_errors rtcp_pli idr_requested rtcp_rr gcc_bps gcc_recv_bps gcc_estimate_us gcc_thresh_us gcc_over gcc_under gcc_bps_changes", k, " ")
        out = ""
        for (i = 1; i <= n; i++) {
            key = "\"" k[i] "\":"
            p = index(s, key)
            if (p == 0) { out = out ",0"; continue }
            rest = substr(s, p + length(key))
            # 取到第一个非数字/- 字符为止
            if (match(rest, /^-?[0-9]+/)) {
                out = out "," substr(rest, RSTART, RLENGTH)
            } else { out = out ",0" }
        }
        print substr(out, 2)
    }')

    if [ -z "$LINE" ]; then
        sleep "$INTERVAL"
        continue
    fi

    # ---- 拆成变量（顺序与 FIELDS 一致）----
    set -- $(echo "$LINE" | tr ',' ' ')
    PS=$1; BY=$2; FR=$3; PQ=$4; PD=$5
    TOK=$6; TLOST=$7; HMI=$8
    NRQ=$9; NRT=${10}; NMS=${11}; NHI=${12}; SER=${13}
    PLI=${14}; IDR=${15}; RR=${16}
    GBPS=${17}; GRB=${18}; GEST=${19}; GTHR=${20}; GOV=${21}; GUN=${22}; GCHG=${23}

    NOW=$(date +%s)
    NOWMS=$((NOW * 1000))

    # ---- 写 CSV ----
    echo "$NOWMS,$LINE" >> "$CSV"

    # ---- 算速率（每秒增量）----
    #
    # ⚠️⚠️ 必须先处理【计数器归零】的情况 —— 这是我第一版的 bug：
    #
    #   会话被回收/重建时，新会话的统计从 0 开始，
    #   于是 `本期值 - 上期值` 变成【巨大的负数】
    #   → 日志里刷出 "pps=-186570" "发送过低 -2080398kbps" 这类荒谬告警
    #   → ★ 真正的问题被淹没在假告警里（这正是记录器要避免的事！）
    #
    #   ★ 判据：只要【任何一个累计计数器】变小了，就说明换了会话
    #          → 丢弃本轮速率，只重新记基线。
    if [ "$PREV_TS" -gt 0 ]; then
        if [ "$PS" -lt "$PREV_PKTS" ] || [ "$BY" -lt "$PREV_BYTES" ]; then
            echo "[$NOW] ── 会话切换（计数器归零）已重置基线" >> "$ALERT"
            PREV_TS=$NOW; PREV_PKTS=$PS; PREV_BYTES=$BY
            PREV_TWCC_LOST=$TLOST; PREV_PLI=$PLI; PREV_PD=$PD
            sleep "$INTERVAL"
            continue
        fi
    fi

    if [ "$PREV_TS" -gt 0 ]; then
        DT=$((NOW - PREV_TS))
        [ "$DT" -le 0 ] && DT=1

        R_PKTS=$(( (PS - PREV_PKTS) / DT ))
        R_SENT=$(( (BY - PREV_BYTES) * 8 / DT / 1000 ))          # kbps
        R_TLOST=$(( (TLOST - PREV_TWCC_LOST) / DT ))
        R_PLI=$(( (PLI - PREV_PLI) / DT ))

        # ================================================================
        # ★★★ 异常判定 —— 这是本脚本的核心价值
        #
        # 每条判据都对应一种【特定的病因】，这样一看就知道该查哪里：
        # ================================================================

        # A. 发送停滞：编码器/发送线程卡住（最严重）
        if [ "$R_PKTS" -lt 100 ] && [ "$PS" -gt 1000 ]; then
            echo "[$NOW] ★A 发送停滞 pps=$R_PKTS (应≈700) frames=$FR" >> "$ALERT"
        fi

        # B. 我们自己队列堆积：包发不出去 → 到达变晚（不是网络问题！）
        if [ "$PQ" -gt 150 ]; then
            echo "[$NOW] ★B pacer队列堆积 queue=$PQ (正常<50) pps=$R_PKTS" >> "$ALERT"
        fi

        # C. 浏览器在丢帧：PLI 是直接证据
        if [ "$R_PLI" -ge 1 ]; then
            echo "[$NOW] ★C 浏览器丢帧 PLI/s=$R_PLI (正常0) twcc丢/s=$R_TLOST" >> "$ALERT"
        fi

        # D. 网络真丢包（与 B/C 区分：这个才是链路问题）
        if [ "$R_TLOST" -gt 10 ]; then
            echo "[$NOW] ★D 网络丢包 twcc丢/s=$R_TLOST pps=$R_PKTS" >> "$ALERT"
        fi

        # E. 发送速率异常（过高=突发打爆接收端；过低=编码器没产出）
        if [ "$R_SENT" -gt 12000 ]; then
            echo "[$NOW] ★E 发送突发 ${R_SENT}kbps (>12M, pacer上限) queue=$PQ" >> "$ALERT"
        fi
        if [ "$R_SENT" -lt 1000 ] && [ "$PS" -gt 1000 ]; then
            echo "[$NOW] ★E 发送过低 ${R_SENT}kbps frames=$FR" >> "$ALERT"
        fi

        # F. pacer 溢出丢包
        if [ "$PD" -gt "${PREV_PD:-0}" ]; then
            echo "[$NOW] ★F pacer溢出丢弃 累计=$PD" >> "$ALERT"
        fi
    fi

    PREV_TS=$NOW
    PREV_PKTS=$PS
    PREV_TWCC_LOST=$TLOST
    PREV_PLI=$PLI
    PREV_BYTES=$BY
    PREV_SENT=$PS
    PREV_PD=$PD

    sleep "$INTERVAL"
done
