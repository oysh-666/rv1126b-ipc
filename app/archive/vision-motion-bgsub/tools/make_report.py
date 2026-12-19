#!/usr/bin/env python3
# ==============================================================================
#  make_report.py —— 把 CDnet 评估结果汇总成 Excel
# ==============================================================================
#
#  用法：
#    ./make_report.py --out-dir /tmp/zoo_out --xlsx report.xlsx
#    ./make_report.py --out-dir /tmp/zoo_out --xlsx r.xlsx \
#                     --data-root ~/datasets/cdnet --sweep 200 120 80 60
#
#  --out-dir     run_cdnet_eval.sh 的输出目录（含 cdnet_summary.csv）
#  --xlsx        输出文件
#  --data-root   CDnet 数据集根目录（可选；给了才能做"目标尺寸分桶"分析）
#  --sweep       附加一组 ratio 参数扫描（可选；需要 --data-root 才能重跑）
#  --sequences   只输出指定序列的逐帧明细（逗号分隔，默认全部）
#
# ==============================================================================
#
# ★★ 为什么单独做这个脚本，而不是在 run_cdnet_eval.sh 里直接写 xlsx：
#    ① xlsx 需要 openpyxl，而评估脚本（含 build.sh 单测链路）必须
#       零第三方依赖 —— 否则换台机器就跑不了；
#    ② 报告是"分析"而不是"测量"。测量要能随时重跑，分析则要能反复调整
#       呈现方式（加列、分桶、排序），两者节奏不同，混在一起两边都难受。
#
# ★★ 为什么要做"目标尺寸分桶"这一页：
#    单一 F1 是个平均值，会掩盖"算法多大程度上只对近处目标有效"这个关键
#    信息。按 GT 前景像素占比分桶后，能直接看出"在多大的目标上失效"——
#    这是决定"该调阈值还是该改算法"的依据。
#    （实测：CDnet pedestrians 上，前景 1~2% 的帧检出率只有 9.8%，
#      而 3~5% 的帧有 63.9%。这就是阈值卡在人群尺寸分布中段造成的。）
# ==============================================================================

import argparse
import csv
import os
import re
import subprocess
import sys

try:
    from openpyxl import Workbook
    from openpyxl.styles import Alignment, Font, PatternFill
    from openpyxl.utils import get_column_letter
except ImportError:
    print("需要 openpyxl：pip3 install openpyxl", file=sys.stderr)
    sys.exit(1)


# ------------------------------------------------------------------------------
# 样式
# ------------------------------------------------------------------------------

HEAD_FILL = PatternFill("solid", fgColor="1F4E78")
HEAD_FONT = Font(color="FFFFFF", bold=True)
BAD_FILL = PatternFill("solid", fgColor="FFC7CE")     # F1 < 0.7
WARN_FILL = PatternFill("solid", fgColor="FFEB9C")    # F1 < 0.85
GOOD_FILL = PatternFill("solid", fgColor="C6EFCE")    # F1 >= 0.85


def write_header(ws, headers, widths=None):
    ws.append(headers)
    for i, _ in enumerate(headers, start=1):
        c = ws.cell(row=1, column=i)
        c.fill = HEAD_FILL
        c.font = HEAD_FONT
        c.alignment = Alignment(horizontal="center", vertical="center")
    ws.freeze_panes = "A2"
    if widths:
        for i, w in enumerate(widths, start=1):
            ws.column_dimensions[get_column_letter(i)].width = w


def f1_fill(v):
    if v is None or v == "":
        return None
    try:
        f = float(v)
    except ValueError:
        return None
    if f < 0.7:
        return BAD_FILL
    if f < 0.85:
        return WARN_FILL
    return GOOD_FILL


# ------------------------------------------------------------------------------
# 读取 run_cdnet_eval.sh 的产物
# ------------------------------------------------------------------------------

def read_summary(out_dir):
    path = os.path.join(out_dir, "cdnet_summary.csv")
    if not os.path.isfile(path):
        print(f"找不到 {path}", file=sys.stderr)
        return []
    with open(path, newline="", encoding="utf-8") as f:
        return list(csv.DictReader(f))


def read_params(out_dir):
    """读 run_cdnet_eval.sh 落盘的 params.txt（key=value，'#' 开头为注释）"""
    path = os.path.join(out_dir, "params.txt")
    out = {}
    if not os.path.isfile(path):
        return out
    with open(path, encoding="utf-8") as f:
        for ln in f:
            ln = ln.strip()
            if not ln or ln.startswith("#") or "=" not in ln:
                continue
            k, v = ln.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def read_frames(out_dir, tag):
    path = os.path.join(out_dir, f"{tag}.frames.csv")
    if not os.path.isfile(path):
        return []
    with open(path, newline="", encoding="utf-8") as f:
        return list(csv.DictReader(f))


def resolve_tag(out_dir, cat, seq):
    """
    找出该序列在 out_dir 里实际使用的文件名前缀。

    ★★ 为什么要容错：run_cdnet_eval.sh 的 summary CSV 里 `sequence` 列
       写的是【已含类别前缀】的 tag（baseline_pedestrians），而
       `category` 列是 baseline。直接 f"{cat}_{seq}" 会拼成
       baseline_baseline_pedestrians —— 文件当然找不到，表现为
       "分桶页和扫描页整页空白"，且【不报错】。

       两种约定都有可能（取决于 summary 是哪个版本生成的），所以这里
       按"实际存在的文件"来判定，而不是假设某一种。
    """
    for cand in (seq, f"{cat}_{seq}", f"{cat}_{seq.split('_', 1)[-1]}"):
        if os.path.isfile(os.path.join(out_dir, f"{cand}.frames.csv")):
            return cand
    return seq


def resolve_seq_dir(data_root, cat, seq):
    """
    定位序列在数据集里的目录。

    ★ 官方单序列 zip 解压后没有类别层（<root>/<seq>），整包下载才有
      （<root>/<category>/<seq>）。两种都试。
    """
    bare = seq.split("_", 1)[1] if seq.startswith(f"{cat}_") else seq
    for cand in (os.path.join(data_root, cat, seq),
                 os.path.join(data_root, cat, bare),
                 os.path.join(data_root, seq),
                 os.path.join(data_root, bare)):
        if os.path.isdir(cand):
            return cand
    return None


def resolve_label(out_dir, tag):
    p = os.path.join(out_dir, f"{tag}.labels.txt")
    return p if os.path.isfile(p) else None


def read_labels(out_dir, tag):
    path = os.path.join(out_dir, f"{tag}.labels.txt")
    if not os.path.isfile(path):
        return None
    with open(path, encoding="utf-8") as f:
        return [ln.strip() for ln in f if ln.strip()]


# ------------------------------------------------------------------------------
# 目标尺寸分桶
# ------------------------------------------------------------------------------

def fg_ratio_by_frame(gt_dir, start_no, w, h):
    """
    把 CDnet 像素级 GT 解码成 gray 裸流，逐帧算前景像素占比。

    ★ 用 ffmpeg 一次解码到管道而不是逐张 PIL 打开：
      1000 张 PNG 用 PIL 要 3~5 秒，ffmpeg 不到 0.5 秒，且不依赖 PIL。
    ★ 判"非零"而不是"==255"：PNG 重新编码后可能出现中间值，
      非零判定与"是否前景"语义一致，对重编码免疫。
    """
    frame_bytes = w * h
    cmd = ["ffmpeg", "-v", "error", "-start_number", str(start_no),
           "-i", os.path.join(gt_dir, "gt%06d.png"),
           "-f", "rawvideo", "-pix_fmt", "gray", "-"]
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                           check=False)
    except FileNotFoundError:
        print("找不到 ffmpeg，跳过目标尺寸分析", file=sys.stderr)
        return None

    buf = p.stdout
    n = len(buf) // frame_bytes
    out = []
    for i in range(n):
        fb = buf[i * frame_bytes:(i + 1) * frame_bytes]
        # ★ 用 bytes.count(0) 比 Python 逐字节循环快 ~50 倍
        zeros = fb.count(0)
        out.append((frame_bytes - zeros) / frame_bytes)
    return out


BUCKETS = [
    (0.000, 0.002, "0 ~ 0.2%（几乎无目标）"),
    (0.002, 0.010, "0.2% ~ 1%（很小的目标）"),
    (0.010, 0.020, "1% ~ 2%（小目标）"),
    (0.020, 0.030, "2% ~ 3%（中等）"),
    (0.030, 0.050, "3% ~ 5%（较大）"),
    (0.050, 1.001, "> 5%（大目标）"),
]


def bucket_table(ratios, rows, labels=None):
    """
    ratios: 每帧前景占比（0-based，覆盖整个序列）
    rows:   motion_eval 的逐帧记录（idx 0-based）
    labels: 帧级标签（0/1/x）。★ 必须传，见下面的说明。

    ★★ 为什么必须按 labels 过滤掉 'x' 的帧：
       CDnet 的 temporalROI 之前那一段是【背景模型初始化期】，
       官方在那里的 GT 是【全白】（整幅标记为前景，因为还没有真值）。
       如果不排除，这些帧的 fg_ratio≈1.0，会全部落进 ">5%" 桶，
       而且检不出来 —— 于是最右边那一格显示成 "301 帧检出率 0.7%"，
       看起来像"算法对大目标失效"，完全是假象。
       （实测就是这么被骗过一次。）
    """
    stats = [[0, 0] for _ in BUCKETS]
    for r in rows:
        idx = int(r["idx"])
        if idx >= len(ratios):
            continue
        if labels is not None:
            if idx >= len(labels):
                continue
            if labels[idx] not in ("0", "1"):
                continue          # 'x' = 不参与评估
        fg = ratios[idx]
        det = 1 if int(r["state"]) == 1 else 0
        for bi, (lo, hi, _) in enumerate(BUCKETS):
            if lo <= fg < hi:
                stats[bi][0] += 1
                stats[bi][1] += det
                break
    return stats


# ------------------------------------------------------------------------------
# 主流程
# ------------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--xlsx", required=True)
    ap.add_argument("--data-root", default=None)
    ap.add_argument("--sweep", nargs="*", type=int, default=None)
    ap.add_argument("--sequences", default=None,
                    help="逗号分隔，只输出这些序列的逐帧明细")
    args = ap.parse_args()

    summary = read_summary(args.out_dir)
    if not summary:
        return 1

    want_seq = None
    if args.sequences:
        want_seq = set(s.strip() for s in args.sequences.split(",") if s.strip())

    wb = Workbook()

    # ------------------------------------------------------------------
    # Sheet 1：汇总
    # ------------------------------------------------------------------
    ws = wb.active
    ws.title = "汇总"

    # ---- 顶部：本次运行的参数（否则数字无主，看不出是哪套参数）----
    params = read_params(args.out_dir)
    ws.cell(row=1, column=1, value="移动侦测 CDnet2014 帧级评估").font = \
        Font(bold=True, size=14)
    row_i = 2
    if params:
        desc = [
            ("下采样尺寸", params.get("ds", "?")),
            ("差值阈值 diff", params.get("diff", "?")),
            ("比例阈值 ratio", params.get("ratio", "?")),
            ("触发帧数 need", params.get("need", "?")),
            ("释放帧数 idle", params.get("idle", "?")),
            ("GT 前景阈值", params.get("min_ratio", "?")),
            ("算法本体", params.get("algo", "?")),
        ]
        for k, v in desc:
            ws.cell(row=row_i, column=1, value=k).font = Font(bold=True, color="444444")
            ws.cell(row=row_i, column=2, value=v)
            row_i += 1
    ws.cell(row=row_i, column=1,
            value="⚠ 帧级指标，与 CDnet 官方像素级排行榜不可比；"
                  "用途是回归测试与定位失效场景。").font = \
        Font(italic=True, color="C00000")
    row_i += 2

    # ---- 指标表 ----
    header_row = row_i
    headers = ["序列", "类别", "帧数", "计分帧", "TP", "FP", "FN", "TN",
               "precision", "recall", "F1", "备注"]
    for i, hname in enumerate(headers, start=1):
        c = ws.cell(row=header_row, column=i, value=hname)
        c.fill = HEAD_FILL
        c.font = HEAD_FONT
        c.alignment = Alignment(horizontal="center", vertical="center")
    for i, w in enumerate([34, 24, 8, 9, 7, 7, 7, 7, 11, 9, 9, 16], start=1):
        ws.column_dimensions[get_column_letter(i)].width = w
    ws.freeze_panes = ws.cell(row=header_row + 1, column=1)

    f1s = []
    for rec in summary:
        try:
            f1 = float(rec["f1"]) if rec["f1"] else None
        except ValueError:
            f1 = None
        if f1 is not None:
            f1s.append(f1)
        ws.append([rec["sequence"], rec["category"], int(rec["frames"] or 0),
                   int(rec["scored"] or 0), int(rec["tp"] or 0),
                   int(rec["fp"] or 0), int(rec["fn"] or 0), int(rec["tn"] or 0),
                   float(rec["precision"]) if rec["precision"] else None,
                   float(rec["recall"]) if rec["recall"] else None,
                   f1, rec["note"]])
        row = ws.max_row
        for col in (9, 10, 11):
            ws.cell(row=row, column=col).number_format = "0.0000"
        fill = f1_fill(f1)
        if fill:
            ws.cell(row=row, column=11).fill = fill

    if f1s:
        ws.append([])
        ws.append(["平均 F1", "", "", "", "", "", "", "", "", "",
                   sum(f1s) / len(f1s), ""])
        ws.cell(row=ws.max_row, column=11).number_format = "0.0000"
        ws.cell(row=ws.max_row, column=1).font = Font(bold=True)

    # ------------------------------------------------------------------
    # Sheet 2：按类别汇总
    # ------------------------------------------------------------------
    ws2 = wb.create_sheet("按类别")
    write_header(ws2, ["类别", "序列数", "计分帧合计", "TP", "FP", "FN", "TN",
                       "precision", "recall", "F1"],
                 [26, 9, 12, 8, 8, 8, 8, 11, 9, 9])

    agg = {}
    for rec in summary:
        cat = rec["category"]
        a = agg.setdefault(cat, {"n": 0, "scored": 0, "tp": 0, "fp": 0,
                                 "fn": 0, "tn": 0})
        a["n"] += 1
        for k in ("scored", "tp", "fp", "fn", "tn"):
            a[k] += int(rec[k] or 0)

    for cat, a in sorted(agg.items(),
                         key=lambda kv: -(kv[1]["tp"] + kv[1]["fp"] or 1)):
        tp, fp, fn = a["tp"], a["fp"], a["fn"]
        p = tp / (tp + fp) if (tp + fp) else None
        r = tp / (tp + fn) if (tp + fn) else None
        f1 = (2 * p * r / (p + r)) if (p and r) else None
        ws2.append([cat, a["n"], a["scored"], tp, fp, fn, a["tn"], p, r, f1])
        row = ws2.max_row
        for col in (8, 9, 10):
            ws2.cell(row=row, column=col).number_format = "0.0000"
        fill = f1_fill(f1)
        if fill:
            ws2.cell(row=row, column=10).fill = fill

    # ------------------------------------------------------------------
    # Sheet 3：目标尺寸分桶（需要 --data-root）
    # ------------------------------------------------------------------
    if args.data_root:
        ws3 = wb.create_sheet("目标尺寸分桶")
        for i, wd in enumerate([32, 10, 10, 12], start=1):
            ws3.column_dimensions[get_column_letter(i)].width = wd

        ws3.cell(row=1, column=1,
                 value="按 GT 前景占比（≈目标大小）分桶的检出率").font = \
            Font(bold=True, size=12)
        ws3.cell(row=2, column=1,
                 value="用途：单一 F1 是平均值，会掩盖『算法只对近处目标有效』"
                       "这一关键信息。").font = Font(italic=True, color="666666")

        for rec in summary:
            tag = resolve_tag(args.out_dir, rec["category"], rec["sequence"])
            seq, cat = rec["sequence"], rec["category"]

            seq_dir = resolve_seq_dir(args.data_root, cat, seq)
            if seq_dir is None:
                continue
            gt = os.path.join(seq_dir, "groundtruth")
            if not os.path.isdir(gt):
                continue

            rows = read_frames(args.out_dir, tag)
            if not rows:
                continue

            gt_files = sorted(f for f in os.listdir(gt) if f.endswith(".png"))
            if not gt_files:
                continue
            first = gt_files[0]

            wh = subprocess.run(
                ["ffprobe", "-v", "error", "-select_streams", "v:0",
                 "-show_entries", "stream=width,height", "-of", "csv=p=0:s=x",
                 os.path.join(gt, first)],
                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
            m = re.match(r"(\d+)x(\d+)", wh.stdout.strip())
            if not m:
                continue
            w, h = int(m.group(1)), int(m.group(2))

            mm = re.search(r"(\d+)", first)
            start_no = int(mm.group(1)) if mm else 1

            ratios = fg_ratio_by_frame(gt, start_no, w, h)
            if not ratios:
                continue
            labels = read_labels(args.out_dir, tag)
            stats = bucket_table(ratios, rows, labels)

            # 小节标题
            title_row = ws3.max_row + 2
            ws3.cell(row=title_row, column=1,
                     value=f"{tag}   ({w}x{h})").font = Font(bold=True)

            # 表头
            hdr_row = title_row + 1
            for i, hname in enumerate(["GT 前景占比", "帧数", "检出", "检出率"],
                                      start=1):
                c = ws3.cell(row=hdr_row, column=i, value=hname)
                c.fill = HEAD_FILL
                c.font = HEAD_FONT
                c.alignment = Alignment(horizontal="center")

            # 数据行
            ri = hdr_row + 1
            for bi, (lo, hi, name) in enumerate(BUCKETS):
                cnt, det = stats[bi]
                if cnt == 0:
                    continue
                ws3.cell(row=ri, column=1, value=name)
                ws3.cell(row=ri, column=2, value=cnt)
                ws3.cell(row=ri, column=3, value=det)
                rate = det / cnt
                c = ws3.cell(row=ri, column=4, value=rate)
                c.number_format = "0.0%"
                c.fill = (BAD_FILL if rate < 0.5
                          else WARN_FILL if rate < 0.8 else GOOD_FILL)
                ri += 1

    # ------------------------------------------------------------------
    # Sheet 4：逐帧明细（每个序列一张，或全部合并）
    # ------------------------------------------------------------------
    tags = [resolve_tag(args.out_dir, r["category"], r["sequence"])
            for r in summary]
    if want_seq:
        tags = [t for t in tags if any(t.endswith(s) or t == s for s in want_seq)]

    for tag in tags:
        rows = read_frames(args.out_dir, tag)
        if not rows:
            continue
        name = tag[:31]          # Excel sheet 名上限 31 字符
        wsd = wb.create_sheet(name)
        write_header(wsd, ["帧号", "PTS(us)", "移动格数", "总格数",
                           "ratio(万分比)", "状态"],
                     [9, 13, 11, 10, 15, 7])
        for r in rows:
            wsd.append([int(r["idx"]) + 1, int(r["pts_us"]),
                        int(r["moved"]), int(r["total"]),
                        int(r["ratio_bp"]), int(r["state"])])
            if int(r["state"]) == 1:
                wsd.cell(row=wsd.max_row, column=6).fill = GOOD_FILL

    # ------------------------------------------------------------------
    # Sheet 5：参数扫描（可选，需要 --data-root）
    # ------------------------------------------------------------------
    if args.sweep and args.data_root:
        ws5 = wb.create_sheet("参数扫描")
        ws5.cell(row=1, column=1,
                 value="ratio 阈值扫描（diff 固定为默认 32）").font = \
            Font(bold=True, size=12)
        ws5.cell(row=2, column=1,
                 value="只扫第一个序列 —— 足够看出拐点，且省时间。").font = \
            Font(italic=True, color="666666")
        for i, wd in enumerate([8, 30, 7, 7, 7, 7, 11, 9, 9], start=1):
            ws5.column_dimensions[get_column_letter(i)].width = wd

        hdr_row = 4
        headers = ["ratio", "序列", "TP", "FP", "FN", "TN",
                   "precision", "recall", "F1"]
        for i, hname in enumerate(headers, start=1):
            c = ws5.cell(row=hdr_row, column=i, value=hname)
            c.fill = HEAD_FILL
            c.font = HEAD_FONT
            c.alignment = Alignment(horizontal="center")

        rec = summary[0]
        seq, cat = rec["sequence"], rec["category"]
        tag0 = resolve_tag(args.out_dir, cat, seq)
        seq_dir = resolve_seq_dir(args.data_root, cat, seq)
        if seq_dir is None:
            return 1
        inp = os.path.join(seq_dir, "input")
        lbl = resolve_label(args.out_dir, tag0)

        if os.path.isdir(inp) and os.path.isfile(lbl):
            jpgs = sorted(f for f in os.listdir(inp) if f.endswith(".jpg"))
            first = jpgs[0]
            mm = re.search(r"(\d+)", first)
            start_no = int(mm.group(1)) if mm else 1

            wh = subprocess.run(
                ["ffprobe", "-v", "error", "-select_streams", "v:0",
                 "-show_entries", "stream=width,height", "-of", "csv=p=0:s=x",
                 os.path.join(inp, first)],
                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
            m = re.match(r"(\d+)x(\d+)", wh.stdout.strip())

            if m:
                w, h = int(m.group(1)), int(m.group(2))
                ri = hdr_row + 1
                for ratio in args.sweep:
                    cmd = (f"ffmpeg -v error -start_number {start_no} "
                           f"-i '{inp}/in%06d.jpg' -f rawvideo -pix_fmt nv12 - "
                           f"2>/dev/null | /tmp/motion_eval -i - -w {w} -H {h} "
                           f"--ds 160x90 --ratio {ratio} --label '{lbl}' "
                           f"2>&1 >/dev/null")
                    out = subprocess.run(cmd, shell=True, stdout=subprocess.PIPE,
                                         text=True).stdout

                    def gf(key):
                        mm2 = re.search(rf"{key}\s*=\s*([0-9.]+)", out)
                        return float(mm2.group(1)) if mm2 else None

                    def gi(key):
                        mm2 = re.search(rf"{key}=(\d+)", out)
                        return int(mm2.group(1)) if mm2 else None

                    prec, rec_, f1 = gf("precision"), gf("recall"), gf("F1")
                    ws5.cell(row=ri, column=1, value=ratio)
                    ws5.cell(row=ri, column=2, value=f"{cat}/{seq}")
                    ws5.cell(row=ri, column=3, value=gi("TP"))
                    ws5.cell(row=ri, column=4, value=gi("FP"))
                    ws5.cell(row=ri, column=5, value=gi("FN"))
                    ws5.cell(row=ri, column=6, value=gi("TN"))
                    for col, v in ((7, prec), (8, rec_), (9, f1)):
                        c = ws5.cell(row=ri, column=col, value=v)
                        c.number_format = "0.0000"
                    fill = f1_fill(f1)
                    if fill:
                        ws5.cell(row=ri, column=9).fill = fill
                    ri += 1

    wb.save(args.xlsx)
    print(f"已写入 {args.xlsx}")
    print(f"  工作表：{', '.join(wb.sheetnames)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
