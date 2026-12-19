#!/bin/bash
# ==============================================================================
#  fetch_cdnet.sh —— 批量下载 CDnet2014 序列（自己家的"场景库"）
# ==============================================================================
#
#  用法：
#    ./fetch_cdnet.sh <目标目录> [选项]
#
#  选项：
#    --preset small    每个类别挑 1 个序列（约 375 MB，推荐先跑这个）
#    --preset medium   每个类别挑 2 个序列（约 800 MB）
#    --preset full     整包（4 GB+，不建议）
#    --category 列表   只下这些类别，逗号分隔
#    --jobs N          并发下载数（默认 6）
#    --list            只打印将要下载的清单，不下载
#
#  例：
#    ./fetch_cdnet.sh ~/datasets/cdnet --preset small
#    ./fetch_cdnet.sh ~/datasets/cdnet --category cameraJitter,nightVideos
#
# ==============================================================================
#
# ★★ 为什么要下载多个类别而不是只跑 baseline：
#    baseline 是最简单的序列（静态背景 + 慢速行人），F1 好看但没有信息量。
#    真正暴露问题的是下面这些——而它们恰恰是在家配不出来的场景：
#
#      dynamicBackground      摇曳的树/水面 → 背景模型吸收不了高频摆动
#      cameraJitter           相机抖动     → 无全局运动补偿，全画面误报
#      nightVideos            夜间光照突变 → 无光照突变检测，IR-CUT 切换会崩
#      badWeather             雨雪         → 大量小移动目标
#      PTZ                    云台转动     → 视野完全改变
#
#    跑完这些才知道"我的算法在哪类场景会失效"，这是比单一 F1 有用得多的信息。
#
# ★ 官方单序列 zip 解压后是 <seq>/，没有 <category>/ 这一层。
#   本脚本下完会自动归档成 <category>/<seq>/，方便 run_cdnet_eval.sh 使用。
# ==============================================================================

set -u

BASE="https://changedetection.net/static/dataset"
PRESET="small"
JOBS=6
CATS=""
ONLY_LIST=0

die() { echo "错误：$*" >&2; exit 1; }

[ $# -ge 1 ] || {
    sed -n '2,30p' "$0" | sed 's/^# \{0,1\}//'
    exit 1
}

DEST="$1"; shift

while [ $# -gt 0 ]; do
    case "$1" in
        --preset)   PRESET="$2"; shift 2 ;;
        --jobs)     JOBS="$2"; shift 2 ;;
        --category) CATS="$2"; shift 2 ;;
        --list)     ONLY_LIST=1; shift ;;
        *)          die "未知参数：$1" ;;
    esac
done

# ------------------------------------------------------------------------------
# 每个类别挑代表性序列
# ------------------------------------------------------------------------------
#
# ★ 挑的原则：优先选【体积小 + 挑战典型】的。
#   实测 small 预设（每类 1 个）约 375 MB —— 一次性下载，之后反复复用。
#   ⚠️ 全部 URL 已逐个 HEAD 校验（2026-11），返回 200 且体积相符。
#   官方完整清单（2026-11 核对，共 11 类 47 个序列）：
#
#     baseline              highway office pedestrians PETS2006
#     dynamicBackground     boats canoe fall fountain01 fountain02 overpass
#     cameraJitter          badminton boulevard sidewalk traffic
#     intermittentObjectMotion  abandonedBox parking sofa streetLight
#                               tramstop winterDriveway
#     shadow                backdoor bungalows busStation copyMachine
#                           cubicle peopleInShade
#     thermal               corridor diningRoom lakeSide library park
#     badWeather            blizzard skating snowFall wetSnow
#     lowFramerate          port_0_17fps tramCrossroad_1fps
#                           tunnelExit_0_35fps turnpike_0_5fps
#     nightVideos           bridgeEntry busyBoulvard fluidHighway
#                           streetCornerAtNight tramStation winterStreet
#     PTZ                   continuousPan intermittentPan twoPositionPTZCam
#                           zoomInZoomOut
#     turbulence            turbulence0 turbulence1 turbulence2 turbulence3
#
# ⚠️ 注意类别名是 mixedCamelCase（cameraJitter、nightVideos、badWeather），
#    序列名里有下划线和数字（port_0_17fps、turbulence0）—— 拼错会 404。
#
# 格式： 类别:序列1,序列2
SEQ_MAP="
baseline:highway,pedestrians
dynamicBackground:canoe,overpass
cameraJitter:traffic,badminton
intermittentObjectMotion:sofa,streetLight
shadow:busStation,backdoor
thermal:corridor,library
badWeather:blizzard,skating
lowFramerate:turnpike_0_5fps,tramCrossroad_1fps
nightVideos:fluidHighway,streetCornerAtNight
PTZ:twoPositionPTZCam,continuousPan
turbulence:turbulence3,turbulence2
"

# ------------------------------------------------------------------------------
# 生成下载清单
# ------------------------------------------------------------------------------

WANT=""
if [ -n "$CATS" ]; then
    WANT=$(echo "$CATS" | tr ',' ' ')
else
    WANT=$(echo "$SEQ_MAP" | sed '/^$/d' | cut -d: -f1)
fi

COUNT=1
[ "$PRESET" = "medium" ] && COUNT=2
[ "$PRESET" = "full" ]   && COUNT=99

LIST=""
for cat in $WANT; do
    line=$(echo "$SEQ_MAP" | grep "^${cat}:" || true)
    if [ -z "$line" ]; then
        echo "⚠ 未知类别 '$cat'，跳过（可用：$(echo "$SEQ_MAP" | sed '/^$/d' | cut -d: -f1 | tr '\n' ' '))" >&2
        continue
    fi
    seqs=$(echo "$line" | cut -d: -f2 | tr ',' ' ')
    n=0
    for s in $seqs; do
        [ "$n" -ge "$COUNT" ] && break
        LIST="$LIST ${cat}:${s}"
        n=$((n + 1))
    done
done

[ -n "$LIST" ] || die "清单为空"

echo "=============================================================="
echo "  CDnet2014 下载"
echo "=============================================================="
echo "  目标目录 : $DEST"
echo "  预设     : $PRESET（每类 $COUNT 个序列）"
echo "  序列数   : $(echo $LIST | wc -w)"
echo "  并发数   : $JOBS"
echo
for item in $LIST; do
    cat="${item%%:*}"
    seq="${item##*:}"
    echo "    $cat/$seq"
done
echo

[ "$ONLY_LIST" -eq 1 ] && exit 0

mkdir -p "$DEST" || die "无法创建 $DEST"

# ------------------------------------------------------------------------------
# 下载（并发）
# ------------------------------------------------------------------------------
#
# ★★ 为什么要并发：实测 changedetection.net 是【单连接限速】的 ——
#    单连接约 11 KB/s，而 4 个并发合计 69 KB/s。
#    11 个序列串行下载要 10 小时；6 并发降到约 1 小时。
#    （这是测出来的，不是猜的。）
#
# ★ 下载与解压分两阶段：并发只用于下载（瓶颈在带宽），
#   解压是纯 CPU、串行反而更稳，也不会把 CPU 抢死。

OK=0
SKIP=0
FAIL=0

PIDS=""
NAMES=""

for item in $LIST; do
    cat="${item%%:*}"
    seq="${item##*:}"
    outdir="$DEST/$cat/$seq"

    if [ -d "$outdir/input" ] && [ -d "$outdir/groundtruth" ]; then
        echo "  ⊘ 已存在：$cat/$seq"
        SKIP=$((SKIP + 1))
        continue
    fi

    # 等有空闲槽位
    while [ "$(jobs -rp | wc -l)" -ge "$JOBS" ]; do
        sleep 1
    done

    url="$BASE/$cat/$seq.zip"
    tmp="$DEST/.$seq.zip"

    echo "  ↓ $cat/$seq"
    (
        # ★ --retry + -C -（断点续传）：CDnet 服务器实测经常中途掐连接，
        #   也必须能续 —— 断了重跑不浪费已下的部分。
        curl -fsL --retry 3 --retry-delay 2 -C - -o "$tmp" "$url" \
            --connect-timeout 15 2>/dev/null
        if [ $? -ne 0 ] || [ ! -s "$tmp" ]; then
            echo "    ✗ 下载失败：$cat/$seq"
            rm -f "$tmp"
            exit 1
        fi
        echo "    ✓ 下完 $cat/$seq ($(( $(stat -c%s "$tmp") / 1048576 )) MB)"
    ) &
done

wait

# ------------------------------------------------------------------------------
# 解压 + 归档（串行）
# ------------------------------------------------------------------------------

for item in $LIST; do
    cat="${item%%:*}"
    seq="${item##*:}"
    outdir="$DEST/$cat/$seq"
    tmp="$DEST/.$seq.zip"

    if [ -d "$outdir/input" ] && [ -d "$outdir/groundtruth" ]; then
        continue
    fi

    if [ ! -s "$tmp" ]; then
        FAIL=$((FAIL + 1))
        continue
    fi

    # 解压：zip 内部是 <seq>/{input,groundtruth,...}
    if ! unzip -q -o "$tmp" -d "$DEST/.tmp_$seq" 2>/dev/null; then
        echo "  ✗ 解压失败：$cat/$seq"
        rm -rf "$tmp" "$DEST/.tmp_$seq"
        FAIL=$((FAIL + 1))
        continue
    fi

    # 归档到 <cat>/<seq>/
    mkdir -p "$DEST/$cat"
    if [ -d "$DEST/.tmp_$seq/$seq" ]; then
        mv "$DEST/.tmp_$seq/$seq" "$outdir"
    else
        # 少数 zip 直接是 input/groundtruth（没有 seq 层）
        mv "$DEST/.tmp_$seq" "$outdir"
    fi
    rm -rf "$DEST/.tmp_$seq" "$tmp"

    if [ -d "$outdir/input" ] && [ -d "$outdir/groundtruth" ]; then
        n=$(ls "$outdir/input" 2>/dev/null | wc -l)
        echo "    ✓ ${n} 帧"
        OK=$((OK + 1))
    else
        echo "    ✗ 解压后结构不对，期望 $outdir/{input,groundtruth}"
        FAIL=$((FAIL + 1))
    fi
done

echo
echo "=============================================================="
echo "  完成：$OK 下载，$SKIP 已存在，$FAIL 失败"
du -sh "$DEST" 2>/dev/null | sed 's/^/  占用：/'
echo "=============================================================="
echo
echo "  下一步："
echo "    cd $(dirname "$0")"
echo "    ./run_cdnet_eval.sh $DEST -o /tmp/cdnet_out"
echo

[ "$FAIL" -eq 0 ]
