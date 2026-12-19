#!/bin/bash
# ==============================================================================
#  verify_duplex.sh —— 在板子上验证「全双工不互相干扰」
# ==============================================================================
#
#  背景：改造前，只要 GStreamer 的 alsasink 一开，
#        板子的麦克风采集就彻底停摆（`delay: 0`、硬件指针不动），
#        现象是「双向都没声音」。
#        详见 lib/media/audio/speaker.h 的文件头。
#
#  本脚本把判据一次列全，避免每次手敲一长串带引号的 adb 命令
#  （手敲易错，而且终端历史会互相干扰）。
#
#  用法：  ./verify_duplex.sh [板子IP]
#         默认 192.168.0.158
#
#  ★ 判据（全部满足才算通过）：
#     ① 两侧 PCM 都是 RUNNING
#     ② 采集的 `delay` **不为 0**（= 硬件在推进）
#     ③ 音频包序号持续增长（= 采集线程在产出）
#     ④ 播放帧数持续增长（= 播放线程在写 ALSA）
#     ⑤ 零错误：管道失败 / 协商失败 / 播放错误 / SAI 驱动错误
# ==============================================================================

set -u

BOARD_IP="${1:-${BOARD_IP:-192.168.0.159}}"
BOARD="${BOARD_IP}:5555"
LOG="/userdata/log/debug.log"

adb_() { adb -s "$BOARD" "$@"; }

if ! adb devices | grep -q "^${BOARD}[[:space:]]*device"; then
    adb connect "$BOARD" >/dev/null 2>&1
    sleep 1
fi

echo "=============================================="
echo " 全双工验证（板子 $BOARD_IP）"
echo "=============================================="

PID="$(adb_ shell pidof media_main 2>/dev/null | tr -d '\r')"
if [ -z "$PID" ]; then
    echo "❌ media_main 没在运行"
    exit 1
fi
echo "PID = $PID"
echo

# ---- ① 采集硬件状态 ----
echo "=== ① 采集硬件状态 ==="
CAP_STATUS="$(adb_ shell "cat /proc/asound/card0/pcm0c/sub0/status" 2>/dev/null | tr -d '\r')"
echo "$CAP_STATUS" | sed 's/^/    /'

CAP_STATE="$(echo "$CAP_STATUS" | awk -F': *' '/^state/{print $2}')"
CAP_DELAY="$(echo "$CAP_STATUS" | awk -F': *' '/^delay/{print $2}')"

if [ "$CAP_STATE" = "RUNNING" ]; then
    echo "    ✅ 采集 RUNNING"
else
    echo "    ❌ 采集状态异常: $CAP_STATE"
fi

if [ "${CAP_DELAY:-0}" -gt 0 ]; then
    echo "    ✅ 采集 delay=$CAP_DELAY（硬件在推进）"
else
    echo "    ❌ 采集 delay=$CAP_DELAY ⇒ ★ 硬件停摆（这就是改造前的故障现象）"
fi
echo

# ---- ② 播放硬件状态 ----
echo "=== ② 播放硬件状态 ==="
PB_STATUS="$(adb_ shell "cat /proc/asound/card0/pcm0p/sub0/status" 2>/dev/null | tr -d '\r')"
echo "$PB_STATUS" | sed 's/^/    /'

PB_STATE="$(echo "$PB_STATUS" | awk -F': *' '/^state/{print $2}')"
if [ "$PB_STATE" = "RUNNING" ]; then
    echo "    ✅ 播放 RUNNING"
else
    echo "    ❌ 播放状态异常: $PB_STATE"
fi
echo

# ---- ③ / ④ 采样两次，看**硬件指针**是否推进 ----
#
# ★★ 为什么用 `hw_ptr` 而不是日志里的计数：
#    日志是**限流**打印的（音频包每 500 包 = 10 秒才一行），
#    采样间隔短于打印间隔时会读到"没变化" ⇒ **假阴性**。
#    （这个坑本脚本第一版就踩了，差点误判成"采集又死了"。）
#    `hw_ptr` 是内核里的硬件指针，每消耗/产出一个样本就推进 ——
#    它不动才是真的停了（改造前的故障正是 `hw_ptr == appl_ptr`）。
echo "=== ③ 采样两次（间隔 5 秒），看硬件指针是否推进 ==="

read_hwptr() {
    adb_ shell "cat /proc/asound/card0/pcm0$1/sub0/status" 2>/dev/null \
        | tr -d '\r' | awk -F': *' '/^hw_ptr/{print $2}'
}

C1="$(read_hwptr c)"
C2="$C1"
P1="$(read_hwptr p)"
P2="$P1"

echo "    T0  采集 hw_ptr=$C1   播放 hw_ptr=$P1"
sleep 5
C2="$(read_hwptr c)"
P2="$(read_hwptr p)"
echo "    T1  采集 hw_ptr=$C2   播放 hw_ptr=$P2"
echo "    差值 采集 $((C2 - C1)) 帧/5s（期望 ≈ 80000 = 16000×5）"
echo "         播放 $((P2 - P1)) 帧/5s（期望 ≈ 80000）"

if [ "$C2" -gt "$C1" ]; then
    echo "    ✅ 采集硬件在推进（★ 这是改造前做不到的）"
else
    echo "    ❌ 采集硬件停摆！delay 与 hw_ptr 都要复查"
fi

if [ "$P2" -gt "$P1" ]; then
    echo "    ✅ 播放硬件在推进"
else
    echo "    ❌ 播放硬件停摆"
fi
echo

# ---- ⑦ 采集产出的**功能性**证据：音频包是否真的在扇出 ----
echo "=== ④ 采集功能证据（音频包序号 / 命中会话数）==="
adb_ shell "grep -a '音频包 #' $LOG | tail -n 2" 2>/dev/null | tr -d '\r' \
    | sed 's/^/    /'
echo "    ★ 命中 1 会话 = 浏览器已接入，上行音频在扇出"
echo "    ⚠️ 该日志每 500 包（10 秒）才一行，短时间采样看不到变化是正常的"
echo

# ---- ⑤ 错误计数 ----
echo "=== ⑤ 错误计数（应全为 0）==="
for pat in '管道无法' 'not-negotiated' 'speaker: !!' 'soc_component_trigger'; do
    n="$(adb_ shell "grep -ac '$pat' $LOG" 2>/dev/null | tr -d '\r')"
    if [ "${n:-0}" -eq 0 ]; then
        printf '    ✅ %-24s %s\n' "$pat" "$n"
    else
        printf '    ❌ %-24s %s\n' "$pat" "$n"
    fi
done
echo

# ---- 扬声器输出通路开关（决定"能不能真出声"）----
echo "=== ⑥ 扬声器输出通路开关（决定能否真的出声）==="
adb_ shell "/userdata/alsa_pb_probe" 2>/dev/null | tr -d '\r' \
    | grep -A 3 -E '\[02\] "Speaker"|\[62\] "hp switch"|\[63\] "spk switch"' \
    | grep -E '\[|播放开关' | sed 's/^/    /'
echo "    ★ 期望：Speaker=on、spk switch=on、hp switch=OFF"
echo

# ---- 会话与下行链 ----
echo "=== ⑦ 会话 / 下行链 ==="
adb_ shell "grep -a '扬声器下行已建' $LOG | tail -n 1" 2>/dev/null | tr -d '\r' | sed 's/^/    /'
adb_ shell "grep -a '音频包 #' $LOG | tail -n 1" 2>/dev/null | tr -d '\r' | sed 's/^/    /'
echo "    ★ 若最后那行是「命中 1 会话」⇒ 浏览器已接入，上行音频在扇出"
echo

echo "=============================================="
echo " 判据回顾（全部满足才算全双工就绪）"
echo "   ① 两侧 RUNNING   ② 采集 delay > 0"
echo "   ③ 采集计数增长   ④ 播放计数增长   ⑤ 零错误"
echo "   ★ 但「真的出声」只能靠耳朵 —— 上面的开关只是必要条件"
echo "=============================================="
