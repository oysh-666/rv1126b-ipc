#!/bin/bash
# ==============================================================================
#  run_cdnet_eval.sh —— 在 CDnet2014 上评估移动侦测
# ==============================================================================
#
#  用法：
#    ./run_cdnet_eval.sh <路径> [选项]
#
#  路径可以是：
#    数据集根目录  （含 baseline/ dynamicBackground/ ...）
#    类别目录      （含 highway/ office/ ... 子目录）
#    单个序列目录  （含 input/ 与 groundtruth/）
#
#  选项：
#    -o DIR         输出目录（默认 ./cdnet_eval_out）
#    --ds WxH       下采样尺寸（默认 160x90，与板端一致）
#    --categories L 只跑这些类别，逗号分隔（例：baseline,nightVideos）
#                    ⚠ 默认【不过滤】：官方单序列 zip 解压后没有类别层，
#                      过滤会把它们全滤掉。只有目录结构是
#                      <root>/<category>/<sequence>/ 时才需要它。
#    --min-ratio R  前景像素占比超过多少算"该帧有移动"（默认 0.002 = 0.2%）
#    --diff N       差值阈值
#    --ratio N      比例阈值（万分比）
#    --need N       连续多少帧触发
#    --idle N       连续多少帧释放
#    -v             逐帧打印状态翻转
#
# ==============================================================================
#
# ★★ 必须先读这一段，否则会得出错误结论：
#
#   ① 【本脚本算的是帧级指标，与 CDnet 官方排行榜不可比】
#      CDnet 官方用像素级指标（recall/specificity/FPR/FNR/PWC），
#      而 motion.c 只输出整帧一个 0/1。两者不是同一个量。
#      本脚本的价值是"回归测试 + 定位算法在哪些场景崩"，
#      不是"与 SOTA 比分数"。
#
#   ② 【必须遵守 temporalROI.txt】
#      它给出"从第 A 帧到第 B 帧才算有效评估区间"。
#      A 之前是背景模型初始化期，任何背景减除算法都会大面积误报。
#      A 之前的帧仍然【喂】给算法（让背景模型收敛），只是不计指标。
#
#   ③ 【分辨率不同 ⇒ 下采样倍率不同 ⇒ 结论不能直接搬到板端】
#      CDnet 多为 320x240 或 360x240，下采样到 160x90 只有 2~2.25 倍；
#      而板端 1920x1080 到 160x90 是 12 倍。
#      缩放倍率越大，噪声被平均得越充分，误报越少。
#      所以：CDnet 上的误报率通常【高于】板端实测，
#      这是保守方向（不会漏掉问题），但绝对值不可互换。
#
#   ④ 【不应用 ROI.bmp 遮罩】
#      CDnet 提供 ROI.bmp 标记"哪些像素才该被检测"。本脚本没用它，
#      因为大部分 baseline 序列的 ROI 是全白（全检测），而其余类别
#      用不用 ROI 会显著改变指标。为保持"所有序列同一口径"，
#      统一不用。这会让 dynamicBackground / intermittentObjectMotion
#      的指标偏悲观（GT 里含 ROI 外的真实移动）。
# ==============================================================================

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

EVAL_BIN="${EVAL_BIN:-/tmp/motion_eval}"
LABEL_GEN="$SCRIPT_DIR/cdnet_label_gen.py"
OUT_DIR="./cdnet_eval_out"
DS_W=160
DS_H=90
MIN_RATIO=0.002
CATEGORIES="baseline,dynamicBackground,cameraJitter,intermittentObjectMotion,shadow,thermal,badWeather,lowFramerate,nightVideos,PTZ,turbulence"
CATEGORIES_SET=0
DIFF=""
RATIO=""
NEED=""
IDLE=""
VERBOSE=0

die() { echo "错误：$*" >&2; exit 1; }

if [ $# -lt 1 ]; then
    sed -n '2,40p' "$0" | sed 's/^# \{0,1\}//'
    exit 1
fi

ROOT="$1"; shift

while [ $# -gt 0 ]; do
    case "$1" in
        -o)             OUT_DIR="$2"; shift 2 ;;
        --ds)           DS_W="${2%x*}"; DS_H="${2#*x}"; shift 2 ;;
        --categories)   CATEGORIES="$2"; CATEGORIES_SET=1; shift 2 ;;
        --min-ratio)    MIN_RATIO="$2"; shift 2 ;;
        --diff)         DIFF="$2"; shift 2 ;;
        --ratio)        RATIO="$2"; shift 2 ;;
        --need)         NEED="$2"; shift 2 ;;
        --idle)         IDLE="$2"; shift 2 ;;
        -v)             VERBOSE=1; shift ;;
        *)              die "未知参数：$1" ;;
    esac
done

command -v ffmpeg  >/dev/null 2>&1 || die "找不到 ffmpeg"
command -v ffprobe >/dev/null 2>&1 || die "找不到 ffprobe"
command -v python3 >/dev/null 2>&1 || die "找不到 python3"

[ -x "$EVAL_BIN" ] || {
    echo "找不到 $EVAL_BIN，先编译："
    echo "    cd $(cd "$SCRIPT_DIR/.." && pwd) && ./build.sh motion"
    exit 1
}
[ -f "$LABEL_GEN" ] || die "找不到 $LABEL_GEN"

mkdir -p "$OUT_DIR" || die "无法创建 $OUT_DIR"

EXTRA=""
[ -n "$DIFF"  ] && EXTRA="$EXTRA --diff $DIFF"
[ -n "$RATIO" ] && EXTRA="$EXTRA --ratio $RATIO"
[ -n "$NEED"  ] && EXTRA="$EXTRA --need $NEED"
[ -n "$IDLE"  ] && EXTRA="$EXTRA --idle $IDLE"
[ "$VERBOSE" -eq 1 ] && EXTRA="$EXTRA -v"

# ------------------------------------------------------------------------------
# 收集序列目录（含 input/ 与 groundtruth/ 的目录）
# ------------------------------------------------------------------------------

# ★ -L（跟随符号链接）：数据集常放在别的盘，用 symlink 挂进来是最常见的
#   做法，而 find 默认【不】跟随链接 —— 那会让"目录明明在"却报"没找到"。
SEQ_LIST=$(find -L "$ROOT" -maxdepth 4 -type d -name input -printf '%h\n' 2>/dev/null \
           | while read -r s; do
                 [ -d "$s/groundtruth" ] && echo "$s"
             done | sort)

[ -n "$SEQ_LIST" ] || die "$ROOT 下没找到任何含 input/ 与 groundtruth/ 的序列目录"

# 类别过滤（序列的父目录名 = 类别名）
#
# ★★ 只在用户【显式】给了 --categories 时才过滤。
#    原因：官方 CDnet zip 解压出来的层级是
#        <root>/pedestrians/{input,groundtruth}
#    而【没有】baseline/ 这一层；整包下载才有
#        <root>/baseline/pedestrians/...
#    所以"父目录名是不是合法类别名"完全取决于用户怎么下载/解压。
#    默认过滤会让单序列下载的用法直接报"过滤后没有序列"，
#    而用户看不出原因。默认全跑，需要挑的时候再显式指定。
SEQ_LIST_RAW="$SEQ_LIST"
if [ "$CATEGORIES_SET" -eq 1 ]; then
    FILTERED=""
    for s in $SEQ_LIST; do
        cat_name=$(basename "$(dirname "$s")")
        case ",$CATEGORIES," in
            *",$cat_name,"*) FILTERED="$FILTERED $s" ;;
        esac
    done
    SEQ_LIST="$FILTERED"
fi

[ -n "$SEQ_LIST" ] || {
    # ★ 把"实际找到了哪些类别"打出来。
    #   只报"过滤后没有"的话，用户无法判断是自己写错了 --categories，
    #   还是目录层级不对（比如把类别目录名拼错）。
    echo "错误：过滤后没有序列（--categories=$CATEGORIES）" >&2
    echo "      实际找到的类别：" >&2
    for s in $SEQ_LIST_RAW; do
        basename "$(dirname "$s")"
    done | sort -u | sed 's/^/        /' >&2
    exit 1
}

TOTAL=$(echo "$SEQ_LIST" | wc -l)
SUMMARY="$OUT_DIR/cdnet_summary.csv"

# ★ 把本次运行的参数落盘。
#   没有它，Excel 报告里的数字是【无主】的 —— 看到 F1=0.969 却不知道
#   那是 ratio=80 还是 200 跑出来的，只能靠文件名猜。
#   make_report.py 会把它读进去写在"汇总"页顶部。
{
    echo "# 本次评估的生效参数（由 run_cdnet_eval.sh 写入）"
    echo "ds=${DS_W}x${DS_H}"
    echo "min_ratio=$MIN_RATIO"
    echo "diff=${DIFF:-default(32)}"
    echo "ratio=${RATIO:-default(200)}"
    echo "need=${NEED:-default(3)}"
    echo "idle=${IDLE:-default(5)}"
    echo "algo=lib/vision/motion/motion.c (未改动)"
} > "$OUT_DIR/params.txt"

# 指标列：与指标函数逐项对应，方便直接读
echo "sequence,category,frames,scored,tp,fp,fn,tn,precision,recall,f1,note" \
    > "$SUMMARY"

echo "=============================================================="
echo "  CDnet2014 帧级评估（★ 与官方像素级指标不可比，见脚本头注释）"
echo "=============================================================="
echo "  数据集   : $ROOT"
if [ "$CATEGORIES_SET" -eq 1 ]; then
    echo "  类别     : $CATEGORIES"
else
    echo "  类别     : （不过滤，跑全部发现的序列）"
fi
echo "  下采样   : ${DS_W}x${DS_H}   min_ratio=$MIN_RATIO"
echo "  输出目录 : $OUT_DIR"
echo "  序列数   : $TOTAL"
echo

DONE=0
FAILED=0

for seq in $SEQ_LIST; do
    cat_name=$(basename "$(dirname "$seq")")
    seq_name=$(basename "$seq")
    tag="${cat_name}_${seq_name}"

    echo "  → $tag"

    # ---- temporalROI ----
    roi_file="$seq/temporalROI.txt"
    if [ -f "$roi_file" ]; then
        roi_start=$(awk '{print $1}' "$roi_file")
        roi_end=$(awk '{print $2}' "$roi_file")
    else
        # ★ 没有 temporalROI 就退化为"全帧计分"，并在汇总里标注。
        #   不能静默当作有：那会把初始化期算进指标，recall 被拉低而
        #   没人知道原因。
        roi_start=1
        roi_end=0
    fi
    [ -n "$roi_start" ] || roi_start=1
    [ -n "$roi_end" ]   || roi_end=0

    # ★ 必须校验是纯数字：temporalROI.txt 万一被编辑器改成 "170-1099"
    #   或带 BOM，`[ ... -le ... ]` 会报语法错误而脚本继续跑下去，
    #   结果是用错误的区间算指标 —— 比直接失败更糟。
    case "$roi_start" in
        ''|*[!0-9]*) roi_start=1; roi_end=0 ;;
    esac
    case "$roi_end" in
        ''|*[!0-9]*) roi_start=1; roi_end=0 ;;
    esac

    # ---- 总帧数 ----
    n_gt=$(ls "$seq/groundtruth" 2>/dev/null | grep -c '\.png$')
    n_in=$(ls "$seq/input"       2>/dev/null | grep -c '\.jpg$')
    [ "$n_gt" -gt 0 ] || { echo "    ✗ 没有 groundtruth，跳过"; FAILED=$((FAILED+1)); continue; }
    [ "$n_in" -gt 0 ] || { echo "    ✗ 没有 input，跳过"; FAILED=$((FAILED+1)); continue; }

    total_frames=$n_in
    [ "$total_frames" -le "$n_gt" ] || total_frames=$n_gt

    # ROI 缺失时统一用全帧
    note=""
    if [ "$roi_end" -eq 0 ]; then
        roi_start=1
        roi_end=$total_frames
        note="no-temporalROI"
        # ★ 必须显式警告：此时初始化期也被计入指标，recall 会被系统性拉低。
        #   打在 stdout 而不是只在 CSV 的 note 列里 —— 后者没人看。
        echo "    ⚠ 无 temporalROI.txt → 退化为全帧计分（含初始化期，recall 偏低）"
    fi
    # ROI 上限不能超过实际帧数
    [ "$roi_end" -le "$total_frames" ] || roi_end=$total_frames

    # ---- 分辨率 ----
    first_gt=$(ls "$seq/groundtruth"/*.png 2>/dev/null | head -1)
    res=$(ffprobe -v error -select_streams v:0 \
              -show_entries stream=width,height -of csv=p=0:s=x "$first_gt" \
              2>/dev/null | head -1)
    w="${res%x*}"; h="${res#*x}"
    if [ -z "$w" ] || [ -z "$h" ] || [ "$w" = "$res" ]; then
        echo "    ✗ 读不到分辨率，跳过"
        FAILED=$((FAILED+1)); continue
    fi

    # ---- 起始帧编号（有的序列不从 1 开始）----
    first_in=$(ls "$seq/input"/*.jpg 2>/dev/null | head -1)
    start_no=$(basename "$first_in" | grep -o '[0-9]\+' | head -1 | sed 's/^0*//')
    [ -n "$start_no" ] || start_no=1

    echo "    ${w}x${h}, ${total_frames} frames, ROI=[$roi_start,$roi_end]"

    label_file="$OUT_DIR/$tag.labels.txt"

    # ---- 生成帧级标签（像素级 GT → 每帧 0/1/x）----
    if ! ffmpeg -nostdin -v error -start_number "$start_no" \
            -i "$seq/groundtruth/gt%06d.png" \
            -f rawvideo -pix_fmt gray - 2>"$OUT_DIR/$tag.gt.log" \
        | python3 "$LABEL_GEN" -w "$w" -H "$h" --total "$total_frames" \
            --roi-start "$roi_start" --roi-end "$roi_end" \
            --min-ratio "$MIN_RATIO" > "$label_file" 2>"$OUT_DIR/$tag.label.log"
    then
        echo "    ✗ 标签生成失败（见 $OUT_DIR/$tag.label.log）"
        sed -n '1,3p' "$OUT_DIR/$tag.label.log" | sed 's/^/      /'
        FAILED=$((FAILED+1)); continue
    fi

    # ---- 跑评估 ----
    if ! ffmpeg -nostdin -v error -start_number "$start_no" \
            -i "$seq/input/in%06d.jpg" \
            -f rawvideo -pix_fmt nv12 - 2>"$OUT_DIR/$tag.ffmpeg.log" \
        | "$EVAL_BIN" -i - -w "$w" -H "$h" --ds "${DS_W}x${DS_H}" \
            --csv "$OUT_DIR/$tag.frames.csv" --label "$label_file" \
            $EXTRA 2>"$OUT_DIR/$tag.summary.txt"
    then
        echo "    ✗ 评估失败（见 $OUT_DIR/$tag.summary.txt）"
        FAILED=$((FAILED+1)); continue
    fi

    # ---- 抠指标 ----
    sm="$OUT_DIR/$tag.summary.txt"
    frames=$(sed -n 's/.*frames processed : \([0-9]*\).*/\1/p' "$sm" | head -1)
    scored=$(sed -n 's/.*evaluated=\([0-9]*\) of.*/\1/p' "$sm" | head -1)
    tp=$(sed -n 's/.*TP=\([0-9]*\).*/\1/p' "$sm" | head -1)
    fp=$(sed -n 's/.*FP=\([0-9]*\).*/\1/p' "$sm" | head -1)
    fn=$(sed -n 's/.*FN=\([0-9]*\).*/\1/p' "$sm" | head -1)
    tn=$(sed -n 's/.*TN=\([0-9]*\).*/\1/p' "$sm" | head -1)
    prec=$(sed -n 's/.*precision = \([0-9.]*\).*/\1/p' "$sm" | head -1)
    rec=$(sed -n 's/.*recall    = \([0-9.]*\).*/\1/p' "$sm" | head -1)
    f1=$(sed -n 's/.*F1        = \([0-9.]*\).*/\1/p' "$sm" | head -1)

    echo "      scored=${scored:-0}  P=${prec:-?}  R=${rec:-?}  F1=${f1:-?}"

    echo "$tag,$cat_name,${frames:-0},${scored:-0},${tp:-0},${fp:-0},${fn:-0},${tn:-0},${prec:-},${rec:-},${f1:-},$note" \
        >> "$SUMMARY"
    DONE=$((DONE+1))
done

echo
echo "=============================================================="
echo "  完成：$DONE 成功，$FAILED 失败"
echo "  汇总：$SUMMARY"
echo "=============================================================="
echo
if command -v column >/dev/null 2>&1; then
    echo "  按 F1 升序（最差的在前 —— 先看这些）："
    { head -1 "$SUMMARY"; tail -n +2 "$SUMMARY" | sort -t, -k11 -g; } \
        | column -s, -t
else
    echo "  汇总（按 F1 升序）："
    head -1 "$SUMMARY"
    tail -n +2 "$SUMMARY" | sort -t, -k11 -g
fi
echo
echo "  ⚠️ 再次提醒：这是帧级指标，与 CDnet 官方像素级排行榜不可比。"
echo "     它的用途是（a）回归测试（b）定位算法在哪些场景崩。"

[ "$FAILED" -eq 0 ]
