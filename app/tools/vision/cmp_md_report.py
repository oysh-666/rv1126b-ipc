#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
cmp_md_report.py —— SDK(libmd_share.so) 与我们的 motion.c 的对比报告

输入
----
  --csv-dir    板端 cmp_md 拉回的 pay_<seq>.csv（默认灵敏度）
  --sweep-dir  可选，灵敏度扫描 s<NN>_<seq>.csv
  --label-dir  run_cdnet_eval.sh 生成的 <seq>.labels.txt
  --xlsx       输出 Excel

★ 为什么报告里必须带"全报基线"
--------------------------------
  CDnet 多数序列的帧级 GT 几乎全是 1（车辆源源不断），例如
  lowFramerate/turnpike 有 701 个正样本、0 个负样本。这种序列上
  "永远输出有移动"就能拿到 F1=1.000。

  实测印证：SDK 在灵敏度 99 下 shadow 的 F1=0.956，而全报基线
  恰好也是 0.956 —— 说明此时它已经退化成全报，F1 的增长完全来自
  "多说话"，不代表检测能力提升。

  所以每张表都并列"全报基线"，只有 F1 高于基线的部分才可信。

★ 为什么给 SDK 加面积阈值
--------------------------
  SDK 输出的 INFO_LIST 是【区域包围盒】，本身没有比例过滤；它内部
  也没有时间滤波（没有 need/idle 帧计数）。而我们的算法有
  ratio_thresh(0.8%) + need_frames + idle_frames 两道闸。

  直接拿裸 SDK 比我们的完整管线不是同类项。因为 cmp_md 已经把每帧
  的 sdk_area_bp（区域占全画面万分比）记进 CSV，这里离线扫一遍面积
  阈值，等价于给 SDK 补上 ratio_thresh。这才是公平口径。
"""

import argparse
import csv
import math
import os
import re
import sys

try:
    from openpyxl import Workbook
    from openpyxl.styles import Font, PatternFill, Alignment, Border, Side
    from openpyxl.utils import get_column_letter
except ImportError:
    sys.stderr.write("需要 openpyxl：pip3 install openpyxl\n")
    raise


# 我们算法的 ratio 阈值（与板端 --our-ratio 80 对应）
OUR_RATIO_BP = 80
# 给 SDK 扫的面积阈值（万分比）
# ★ 必须把 OUR_RATIO_BP 本身放进去，否则主对比会退到最近的小值
#   （曾经就因为 80 不在列表里，gate 静默变成 0 = 全报，
#     结果 SDK 的 R 全是 1.000，看起来"召回完美"，纯属假象）
AREA_THRESHOLDS = sorted(set([0, 50, OUR_RATIO_BP, 100, 200, 400, 800, 1600]))


# ============================================================
# 基础度量
# ============================================================
def read_labels(path):
    return [l.strip() for l in open(path) if l.strip()]


def confusion(labels, preds):
    tp = fp = fn = tn = 0
    for y, p in zip(labels, preds):
        if y not in ("0", "1"):
            continue
        y = int(y)
        if y and p:
            tp += 1
        elif y and not p:
            fn += 1
        elif (not y) and p:
            fp += 1
        else:
            tn += 1
    return tp, fp, fn, tn


def metrics(tp, fp, fn, tn):
    P = tp / (tp + fp) if (tp + fp) else 0.0
    R = tp / (tp + fn) if (tp + fn) else 0.0
    F1 = 2 * P * R / (P + R) if (P + R) else 0.0
    # MCC：对类别不均衡不敏感，是这份数据里唯一没被"全报"污染的指标
    den = (tp + fp) * (tp + fn) * (tn + fp) * (tn + fn)
    mcc = (tp * tn - fp * fn) / math.sqrt(den) if den > 0 else 0.0
    n = tp + fp + fn + tn
    # 平衡准确率 = (R + 特异度)/2
    spec = tn / (tn + fp) if (tn + fp) else float("nan")
    bal = (R + spec) / 2 if (tn + fp) else float("nan")
    return {
        "P": P, "R": R, "F1": F1, "MCC": mcc, "spec": spec, "bal": bal,
        "tp": tp, "fp": fp, "fn": fn, "tn": tn, "n": n,
    }


def always_one(labels):
    """全报基线：每帧都判"有移动"，用于暴露 F1 的可欺骗性"""
    tp = fp = fn = tn = 0
    for y in labels:
        if y not in ("0", "1"):
            continue
        if int(y) == 1:
            tp += 1
        else:
            fp += 1
    return metrics(tp, fp, fn, tn)


def score(labels, rows, pred_fn):
    preds = [pred_fn(r) for r in rows]
    return metrics(*confusion(labels, preds))


# ============================================================
# 求解
# ============================================================
def run(args):
    pat = re.compile(r"^pay_(.+)\.csv$")
    seqs = []
    for fn in sorted(os.listdir(args.csv_dir)):
        m = pat.match(fn)
        if m:
            seqs.append(m.group(1))

    out = []
    skipped = []

    for name in seqs:
        lab_path = os.path.join(args.label_dir, name + ".labels.txt")
        if not os.path.exists(lab_path):
            skipped.append(name)
            continue
        labels = read_labels(lab_path)
        rows = list(csv.DictReader(open(os.path.join(args.csv_dir,
                                                     "pay_%s.csv" % name))))

        base = always_one(labels)
        ours = score(labels, rows, lambda r: 1 if r["our_state"] == "1" else 0)

        # SDK：面积阈值扫描
        area = {}
        for thr in AREA_THRESHOLDS:
            area[thr] = score(
                labels, rows,
                lambda r, t=thr: 1 if int(r["sdk_area_bp"]) >= t else 0)

        n_neg = sum(1 for x in labels if x == "0")
        n_pos = sum(1 for x in labels if x == "1")

        # ★ 主对比用【固定 80bp】= 我们的 ratio 阈值，不用"最优阈值"。
        #   原因：按 F1 选最优阈值本身就是在测试集上调参，而且负样本少的
        #   序列上它一定挑到 0（全报）—— 那是给 SDK 选了个退化点，不是
        #   在比算法能力。
        gate = OUR_RATIO_BP
        if gate not in area:
            gate = min(AREA_THRESHOLDS)

        # 参考值：最优阈值。仅在负样本充足时才有意义，用 n_neg>=20 把关。
        if n_neg >= 20:
            best_t = max(AREA_THRESHOLDS, key=lambda t: area[t]["MCC"])
        else:
            best_t = None

        out.append({
            "name": name, "labels": labels, "rows": rows,
            "base": base, "ours": ours, "area": area,
            "gate": gate, "best_t": best_t,
            "n_neg": n_neg, "n_pos": n_pos,
            # 负样本太少时 F1/MCC 都不断言能力，只作参考
            "deg": n_neg < 20,
        })

    # 灵敏度扫描（可选）
    sweep = {}
    if args.sweep_dir and os.path.isdir(args.sweep_dir):
        for fn in sorted(os.listdir(args.sweep_dir)):
            m = re.match(r"^s(\d+)_(.+)\.csv$", fn)
            if not m:
                continue
            sens, name = int(m.group(1)), m.group(2)
            lab_path = os.path.join(args.label_dir, name + ".labels.txt")
            if not os.path.exists(lab_path):
                continue
            labels = read_labels(lab_path)
            rows = list(csv.DictReader(open(os.path.join(args.sweep_dir, fn))))
            s = score(labels, rows, lambda r: 1 if r["sdk_state"] == "1" else 0)
            sweep.setdefault(name, {})[sens] = s

    return out, sweep, skipped


# ============================================================
# Excel 输出
# ============================================================
HDR_FILL = PatternFill("solid", fgColor="4472C4")
HDR_FONT = Font(bold=True, color="FFFFFF", size=10)
BASE_FILL = PatternFill("solid", fgColor="FFF2CC")   # 全报基线：浅黄
WIN_FILL = PatternFill("solid", fgColor="C6EFCE")    # 胜出：浅绿
LOSE_FILL = PatternFill("solid", fgColor="FFC7CE")   # 落败：浅红
THIN = Side(style="thin", color="BFBFBF")
BORDER = Border(left=THIN, right=THIN, top=THIN, bottom=THIN)


def style_header(ws, row, ncol):
    for c in range(1, ncol + 1):
        cell = ws.cell(row=row, column=c)
        cell.fill = HDR_FILL
        cell.font = HDR_FONT
        cell.alignment = Alignment(horizontal="center", vertical="center",
                                   wrap_text=True)
        cell.border = BORDER


def autosize(ws, widths):
    for i, w in enumerate(widths, start=1):
        ws.column_dimensions[get_column_letter(i)].width = w


def sheet_summary(wb, res):
    ws = wb.create_sheet("汇总")
    ws["A1"] = "SDK libmd_share.so  vs  本项目 motion.c —— 板端同输入对比"
    ws["A1"].font = Font(bold=True, size=13)
    ws["A2"] = ("平台 RV1126B / CDnet 帧级标签 / 下采样 176x96 / "
                "双方均按 %.1f%% 面积门限判定（口径一致）" % (OUR_RATIO_BP / 100.0))
    ws["A2"].font = Font(size=9, color="666666")

    hdr = ["序列", "负样本", "正样本", "可评估",
           "全报基线F1", "我们 P", "我们 R", "我们 F1", "我们 MCC",
           "SDK P", "SDK R", "SDK F1", "SDK MCC",
           "差距(我们-SDK)"]
    r = 4
    for i, h in enumerate(hdr, start=1):
        ws.cell(row=r, column=i, value=h)
    style_header(ws, r, len(hdr))

    for d in res:
        r += 1
        s = d["area"][d["gate"]]
        o = d["ours"]
        b = d["base"]
        vals = [d["name"], d["n_neg"], d["n_pos"],
                "否" if d["deg"] else "是",
                round(b["F1"], 4),
                round(o["P"], 4), round(o["R"], 4), round(o["F1"], 4),
                round(o["MCC"], 4),
                round(s["P"], 4), round(s["R"], 4), round(s["F1"], 4),
                round(s["MCC"], 4),
                round(o["F1"] - s["F1"], 4)]
        for i, v in enumerate(vals, start=1):
            c = ws.cell(row=r, column=i, value=v)
            c.border = BORDER
            if i in (6, 7, 8, 9, 10, 11, 12, 13):
                c.number_format = "0.000"
        # 全报基线列标黄：低于它就是没学到东西
        ws.cell(row=r, column=5).fill = BASE_FILL
        # 谁赢标绿；只在可评估的序列上标色，避免误导
        if not d["deg"]:
            win = ws.cell(row=r, column=8 if o["F1"] >= s["F1"] else 12)
            win.fill = WIN_FILL
            lose = ws.cell(row=r, column=12 if o["F1"] >= s["F1"] else 8)
            lose.fill = LOSE_FILL

    # 结论区
    r += 2
    ws.cell(row=r, column=1, value="读法说明").font = Font(bold=True, size=11)
    notes = [
        "①「全报基线F1」= 每帧都判有移动的 F1。多数 CDnet 序列正样本占绝对多数，"
        "全报就能拿高分。任何算法的 F1 若不明显高于基线，说明它没有真正的区分能力。",
        "② 负样本=0 的序列（如 PTZ、turnpike）全报基线 F1=1.000，该序列的 F1 无参考价值，"
        "只能看召回率。",
        "③ MCC 对类别不均衡不敏感，是这份数据里最可信的单一指标。"
        "注意：负样本为 0 时 MCC 恒为 0（分母为 0），不代表算法差。",
        "④ SDK 的 INFO_LIST 是区域包围盒，本身无比例过滤、无时间滤波。"
        "本表已离线给它补上等价的面积阈值，与我们 ratio=0.8% 对齐后再比。",
        "⑤ 我们的算法还多一层 need_frames/idle_frames 时序滤波，"
        "所以这是「完整管线」对「纯空域算子+面积闸」的比较。",
        "⑥「可评估=否」表示该序列负样本不足 20 个，P/F1/MCC 都不具备区分能力，"
        "只应看召回率 R。绿/红底色也只在可评估序列上标注。",
    ]
    for t in notes:
        r += 1
        c = ws.cell(row=r, column=1, value=t)
        c.alignment = Alignment(wrap_text=True, vertical="top")
        ws.merge_cells(start_row=r, start_column=1, end_row=r, end_column=14)
        ws.row_dimensions[r].height = 30

    autosize(ws, [34, 8, 8, 9, 11, 9, 9, 9, 9, 9, 9, 9, 9, 15])


def sheet_detail(wb, res):
    """逐序列逐帧明细，便于追查具体是哪些帧判错"""
    ws = wb.create_sheet("逐帧明细")
    hdr = ["序列", "帧号", "标签",
           "我们state", "我们移动格", "我们占比bp",
           "SDK区域数", "SDK面积bp", "SDK state"]
    for i, h in enumerate(hdr, start=1):
        ws.cell(row=1, column=i, value=h)
    style_header(ws, 1, len(hdr))

    r = 1
    for d in res:
        for i, row in enumerate(d["rows"]):
            if i >= len(d["labels"]):
                break
            r += 1
            vals = [d["name"], i, d["labels"][i],
                    int(row["our_state"]), int(row["our_moved"]),
                    int(row["our_ratio_bp"]),
                    int(row["sdk_regions"]), int(row["sdk_area_bp"]),
                    int(row["sdk_state"])]
            for j, v in enumerate(vals, start=1):
                ws.cell(row=r, column=j, value=v)
    ws.freeze_panes = "A2"
    autosize(ws, [34, 8, 8, 11, 12, 12, 12, 12, 10])


def sheet_area(wb, res):
    """SDK 面积阈值扫描 —— 找给它多少闸门才和我们等价"""
    ws = wb.create_sheet("SDK面积阈值扫描")
    ws["A1"] = "给 SDK 加面积阈值（等价于我们的 ratio_thresh）后的表现"
    ws["A1"].font = Font(bold=True, size=12)
    ws["A2"] = ("阈值单位=万分比；我们用的是 %d（0.8%%）。最优行按 F1 高亮。"
                % OUR_RATIO_BP)
    ws["A2"].font = Font(size=9, color="666666")

    hdr = ["序列", "阈值bp", "P", "R", "F1", "MCC", "FP", "TN",
           "全报基线F1"]
    r = 4
    for i, h in enumerate(hdr, start=1):
        ws.cell(row=r, column=i, value=h)
    style_header(ws, r, len(hdr))

    for d in res:
        for thr in AREA_THRESHOLDS:
            r += 1
            s = d["area"][thr]
            vals = [d["name"], thr,
                    round(s["P"], 4), round(s["R"], 4), round(s["F1"], 4),
                    round(s["MCC"], 4), s["fp"], s["tn"],
                    round(d["base"]["F1"], 4)]
            for i, v in enumerate(vals, start=1):
                c = ws.cell(row=r, column=i, value=v)
                c.border = BORDER
                if i in (3, 4, 5, 6, 9):
                    c.number_format = "0.000"
            # 高亮"与我们等价的门限"；最优阈值仅作参考（且负样本不足时不标）
            if thr == d["gate"]:
                for i in range(1, len(hdr) + 1):
                    ws.cell(row=r, column=i).fill = WIN_FILL
            elif thr == d["best_t"]:
                for i in range(1, len(hdr) + 1):
                    ws.cell(row=r, column=i).fill = BASE_FILL
    ws.freeze_panes = "A5"
    autosize(ws, [34, 10, 9, 9, 9, 9, 8, 8, 12])


def sheet_sweep(wb, sweep):
    ws = wb.create_sheet("SDK灵敏度扫描")
    ws["A1"] = "SDK 灵敏度参数扫描（0~99，默认约等于 80）"
    ws["A1"].font = Font(bold=True, size=12)
    ws["A2"] = ("灵敏度越高越容易报。高于 90 后基本退化为全报，"
                "F1 会逼近全报基线 —— 那不是能力提升。")
    ws["A2"].font = Font(size=9, color="666666")

    hdr = ["序列", "灵敏度", "P", "R", "F1", "MCC", "FP"]
    r = 4
    for i, h in enumerate(hdr, start=1):
        ws.cell(row=r, column=i, value=h)
    style_header(ws, r, len(hdr))

    for name in sorted(sweep.keys()):
        for sens in sorted(sweep[name].keys()):
            r += 1
            s = sweep[name][sens]
            vals = [name, sens, round(s["P"], 4), round(s["R"], 4),
                    round(s["F1"], 4), round(s["MCC"], 4), s["fp"]]
            for i, v in enumerate(vals, start=1):
                c = ws.cell(row=r, column=i, value=v)
                c.border = BORDER
                if i in (3, 4, 5, 6):
                    c.number_format = "0.000"
    ws.freeze_panes = "A5"
    autosize(ws, [34, 10, 9, 9, 9, 9, 8])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--csv-dir", required=True)
    ap.add_argument("--label-dir", required=True)
    ap.add_argument("--sweep-dir", default=None)
    ap.add_argument("--xlsx", required=True)
    args = ap.parse_args()

    res, sweep, skipped = run(args)
    if skipped:
        sys.stderr.write("⚠ 缺标签跳过：%s\n" % ", ".join(skipped))
    if not res:
        sys.stderr.write("没有可评分的数据\n")
        return 2

    wb = Workbook()
    wb.remove(wb.active)
    sheet_summary(wb, res)
    sheet_area(wb, res)
    if sweep:
        sheet_sweep(wb, sweep)
    sheet_detail(wb, res)
    wb.save(args.xlsx)
    print("已写入 %s（%d 个序列，%d 个工作表）"
          % (args.xlsx, len(res), len(wb.sheetnames)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
