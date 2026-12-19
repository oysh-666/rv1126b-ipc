#!/bin/bash
# ==============================================================================
#  run_motion_eval.sh —— 在开发机上对【数据集】跑移动侦测评估
# ==============================================================================
#
#  用法：
#    ./run_motion_eval.sh <视频文件|目录> [选项]
#
#  选项：
#    -o DIR         CSV 输出目录（默认 ./motion_eval_out）
#    --ds WxH       下采样尺寸（默认 160x90，与板端一致）
#    --frames N     每段最多处理 N 帧（默认全部）
#    --diff N       差值阈值
#    --ratio N      比例阈值（万分比）
#    --need N       连续多少帧触发
#    --idle N       连续多少帧释放
#    -v             逐帧打印状态翻转
#
#  例：
#    ./run_motion_eval.sh ~/datasets/md_clips/
#    ./run_motion_eval.sh clip.mp4 --diff 24 --ratio 150 -v
#    ./run_motion_eval.sh ~/datasets/md/ --ds 320x180
#
# ==============================================================================
#
# ★★ 为什么用 ffmpeg 转 NV12 而不是链接 libavformat 进来：
#    ① 评估工具要保持【零第三方依赖】，否则换台机器就跑不了；
#    ② ffmpeg 的 scale 默认是 bicubic，而我们需要的下采样由工具自己做
#       （box average，复刻板端 RGA 的 IM_INTERP_AVERAGE）。
#       所以这里【绝不能用 -vf scale】，只抽原分辨率的 YUV。
#
# ★ 为什么默认 160x90：
#    与 src/media/pipeline/media_pipeline_setup.c 里 scaler_create() 的
#    实际取值一致。换尺寸会让阈值的最优值偏移，评估结论就不再对应板端。
# ==============================================================================

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP="$(cd "$SCRIPT_DIR/../.." && pwd)"

EVAL_BIN="${EVAL_BIN:-/tmp/motion_eval}"
OUT_DIR="./motion_eval_out"
DS_W=160
DS_H=90
FRAMES=""
DIFF=""
RATIO=""
NEED=""
IDLE=""
VERBOSE=0

die() { echo "错误：$*" >&2; exit 1; }

# ---- 参数 ----
if [ $# -lt 1 ]; then
    sed -n '2,30p' "$0" | sed 's/^# \{0,1\}//'
    exit 1
fi

INPUT="$1"; shift

while [ $# -gt 0 ]; do
    case "$1" in
        -o)      OUT_DIR="$2"; shift 2 ;;
        --ds)    DS_W="${2%x*}"; DS_H="${2#*x}"; shift 2 ;;
        --frames) FRAMES="$2"; shift 2 ;;
        --diff)  DIFF="$2"; shift 2 ;;
        --ratio) RATIO="$2"; shift 2 ;;
        --need)  NEED="$2"; shift 2 ;;
        --idle)  IDLE="$2"; shift 2 ;;
        -v)      VERBOSE=1; shift ;;
        *)       die "未知参数：$1" ;;
    esac
done

# ---- 前置检查 ----
command -v ffmpeg  >/dev/null 2>&1 || die "找不到 ffmpeg"
command -v ffprobe >/dev/null 2>&1 || die "找不到 ffprobe"

if [ ! -x "$EVAL_BIN" ]; then
    echo "找不到 $EVAL_BIN，先编译："
    echo "    cd $APP/tools && ./build.sh motion"
    exit 1
fi

mkdir -p "$OUT_DIR" || die "无法创建输出目录 $OUT_DIR"

EXTRA=""
[ -n "$FRAMES" ] && EXTRA="$EXTRA --frames $FRAMES"
[ -n "$DIFF"   ] && EXTRA="$EXTRA --diff $DIFF"
[ -n "$RATIO"  ] && EXTRA="$EXTRA --ratio $RATIO"
[ -n "$NEED"   ] && EXTRA="$EXTRA --need $NEED"
[ -n "$IDLE"   ] && EXTRA="$EXTRA --idle $IDLE"
[ "$VERBOSE" -eq 1 ] && EXTRA="$EXTRA -v"

# ---- 收集待处理文件 ----
if [ -d "$INPUT" ]; then
    LIST=$(find "$INPUT" -maxdepth 1 -type f \
             \( -iname '*.mp4' -o -iname '*.mkv' -o -iname '*.mov' \
                -o -iname '*.avi' -o -iname '*.h264' -o -iname '*.h265' \
                -o -iname '*.nv12' -o -iname '*.yuv' \) | sort)
else
    LIST="$INPUT"
fi

[ -n "$LIST" ] || die "没有找到可处理的文件：$INPUT"

TOTAL=0
OK=0
FAILED=0
SUMMARY="$OUT_DIR/summary.csv"

# ★ 表头只用一次，追加写 —— 数据集可能几百个文件，
#   每次重开文件比拼字符串更省内存（列表可能很长）。
echo "clip,frames,triggers,releases,final_state,duration_s,resolution" \
    > "$SUMMARY"

echo "=============================================================="
echo "  移动侦测离线评估"
echo "=============================================================="
echo "  输入     : $INPUT"
echo "  下采样   : ${DS_W}x${DS_H}"
echo "  输出目录 : $OUT_DIR"
echo

for f in $LIST; do
    TOTAL=$((TOTAL + 1))
    base=$(basename "$f")
    stem="${base%.*}"
    csv="$OUT_DIR/$stem.csv"

    # ---- 读分辨率与时长 ----
    res=$(ffprobe -v error -select_streams v:0 \
              -show_entries stream=width,height -of csv=p=0:s=x "$f" 2>/dev/null \
          | head -1)
    dur=$(ffprobe -v error -show_entries format=duration \
              -of default=nw=1:nk=1 "$f" 2>/dev/null | head -1)
    [ -n "$dur" ] || dur=0

    w="${res%x*}"
    h="${res#*x}"

    if [ -z "$w" ] || [ -z "$h" ] || [ "$w" = "$res" ]; then
        echo "  ✗ $base — 读不到分辨率，跳过"
        FAILED=$((FAILED + 1))
        continue
    fi

    echo "  → $base  (${w}x${h}, ${dur}s)"

    # ---- 自动找标注 ----
    # 约定：与视频同目录、同主名的 .txt（如 clip.mp4 → clip.txt），
    # 每行一个 0/1。找不到就不算指标 —— 不报错，因为大多数素材没标注。
    LBL=""
    for cand in "${f%.*}.txt" "${f}.labels.txt"; do
        if [ -f "$cand" ]; then LBL="--label $cand"; break; fi
    done

    # ---- 转 NV12 并跑评估 ----
    # ★ -pix_fmt nv12 + -f rawvideo：只做色彩空间转换，不做缩放。
    # ★ -nostdin：ffmpeg 不抢终端输入（否则在循环里会吃掉后续内容）。
    if ! ffmpeg -nostdin -v error -i "$f" \
            -f rawvideo -pix_fmt nv12 - 2>"$OUT_DIR/$stem.ffmpeg.log" \
        | "$EVAL_BIN" -i - -w "$w" -H "$h" --ds "${DS_W}x${DS_H}" \
            --csv "$csv" $LBL $EXTRA 2>"$OUT_DIR/$stem.summary.txt"
    then
        echo "  ✗ $base — 处理失败（见 $OUT_DIR/$stem.summary.txt）"
        FAILED=$((FAILED + 1))
        continue
    fi

    # ---- 从摘要里抠出统计量（stderr 已存文件）----
    frames=$(sed -n 's/.*frames processed : \([0-9]*\).*/\1/p' \
                 "$OUT_DIR/$stem.summary.txt" | head -1)
    trig=$(sed -n 's/.*triggers         : \([0-9]*\).*/\1/p' \
                 "$OUT_DIR/$stem.summary.txt" | head -1)
    rel=$(sed -n 's/.*releases         : \([0-9]*\).*/\1/p' \
                 "$OUT_DIR/$stem.summary.txt" | head -1)
    state=$(sed -n 's/.*final state      : \([-0-9]*\).*/\1/p' \
                 "$OUT_DIR/$stem.summary.txt" | head -1)

    echo "    frames=${frames:-0} triggers=${trig:-0} releases=${rel:-0}"

    echo "$stem,${frames:-0},${trig:-0},${rel:-0},${state:-0},$dur,${w}x${h}" \
        >> "$SUMMARY"
    OK=$((OK + 1))
done

echo
echo "=============================================================="
echo "  完成：$OK 成功，$FAILED 失败，共 $TOTAL"
echo "  汇总：$SUMMARY"
echo "=============================================================="
echo
echo "  下一步（建议）："
echo "    column -s, -t $SUMMARY | head"
echo "    # 画状态曲线："
echo "    python3 -c \"import pandas as pd; d=pd.read_csv('$OUT_DIR/<clip>.csv');"
echo "                    d[['idx','ratio_bp','state']].plot()\""

[ "$FAILED" -eq 0 ]
