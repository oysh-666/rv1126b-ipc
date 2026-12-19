#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
cmp_md_score.py —— 把 cmp_md 的板端 CSV 与 CDnet 帧级标签合成 P/R/F1 对比

背景
----
板端 cmp_md 每帧输出一行：
    idx,our_moved,our_ratio_bp,our_state,sdk_regions,sdk_area_bp,sdk_state

标签与它一一对应（每行一个 0/1/x），来自 run_cdnet_eval.sh 生成的
<sequence>.labels.txt。直接按行号对齐即可，无需再解析 groundtruth。

★ 为什么标签要允许 'x'：
  CDnet 有 temporalROI.txt，它之前的帧 GT 是【全白】（官方表示"尚未
  开始评估"），那些帧不能计入指标，否则检出率会被稀释成接近 0 ——
  这个坑之前在 make_report.py 里踩过一次。

★ 两套算法的判据差异（必须在报告里写清楚）：
  我们 : motion_feed() 返回 state，内部含 need_frames / idle_frames
         时间滤波，是【时序状态机】的输出
  SDK  : 完全没有时间滤波，每帧独立判"有没有区域"
  所以这是"完整管线"对"纯空域算子"的对比，不是同构比较。
"""

import argparse
import csv
import os
import re
import sys


def read_labels(path):
    """读帧级标签，返回 list；'x'/'X'/'-' 表示不计指标"""
    out = []
    with open(path, "r") as f:
        for line in f:
            s = line.strip()
            if not s:
                continue
            out.append(s)
    return out


def read_csv(path):
    """读 cmp_md 输出，返回 list of dict"""
    rows = []
    with open(path, "r", newline="") as f:
        for r in csv.DictReader(f):
            rows.append(r)
    return rows


def score(labels, rows, col):
    """按列计算 P/R/F1。

    ★ rows 与 labels 长度可能不等（标签由独立工具生成），
      取交集长度，并在返回里报告实际参与计分的帧数。
    """
    tp = fp = fn = tn = 0
    n_eval = 0
    n_pos = 0
    n_neg = 0
    n_total = min(len(labels), len(rows))

    for i in range(n_total):
        lab = labels[i]
        if lab not in ("0", "1"):
            continue                      # 'x' → 不计指标
        pred = rows[i].get(col, "0").strip()
        pred = 1 if pred == "1" else 0
        y = int(lab)

        n_eval += 1
        if y == 1:
            n_pos += 1
        else:
            n_neg += 1

        if y == 1 and pred == 1:
            tp += 1
        elif y == 0 and pred == 1:
            fp += 1
        elif y == 1 and pred == 0:
            fn += 1
        else:
            tn += 1

    prec = tp / (tp + fp) if (tp + fp) else 0.0
    rec = tp / (tp + fn) if (tp + fn) else 0.0
    f1 = (2 * prec * rec / (prec + rec)) if (prec + rec) else 0.0

    return {
        "tp": tp, "fp": fp, "fn": fn, "tn": tn,
        "n_eval": n_eval, "n_pos": n_pos, "n_neg": n_neg,
        "prec": prec, "rec": rec, "f1": f1,
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--csv-dir", required=True,
                    help="板端拉回的 CSV 目录")
    ap.add_argument("--label-dir", required=True,
                    help="run_cdnet_eval.sh 输出的 <seq>.labels.txt 目录")
    ap.add_argument("--out", default=None, help="结果 CSV 输出路径")
    args = ap.parse_args()

    # CSV 名形如 pay_baseline_highway.csv；标签名形如 baseline_highway.labels.txt
    pat = re.compile(r"^pay_(.+)\.csv$")
    seqs = []
    for fn in sorted(os.listdir(args.csv_dir)):
        m = pat.match(fn)
        if m:
            seqs.append((m.group(1), os.path.join(args.csv_dir, fn)))

    if not seqs:
        sys.stderr.write("没找到 pay_*.csv，检查 --csv-dir\n")
        return 2

    results = []
    missing = []

    for name, csv_path in seqs:
        lab_path = os.path.join(args.label_dir, name + ".labels.txt")
        if not os.path.exists(lab_path):
            missing.append(name)
            continue

        labels = read_labels(lab_path)
        rows = read_csv(csv_path)

        ours = score(labels, rows, "our_state")
        sdk = score(labels, rows, "sdk_state")

        results.append((name, ours, sdk))

    if missing:
        sys.stderr.write("⚠ 缺标签，跳过：%s\n" % ", ".join(missing))

    # ---- 打印 ----
    hdr = ("%-42s %6s %6s | %6s %6s %6s | %6s %6s %6s"
           % ("sequence", "eval", "pos", "P_our", "R_our", "F1_our",
              "P_sdk", "R_sdk", "F1_sdk"))
    print(hdr)
    print("-" * len(hdr))

    sum_rows = []
    for name, o, s in results:
        print("%-42s %6d %6d | %6.3f %6.3f %6.3f | %6.3f %6.3f %6.3f"
              % (name, o["n_eval"], o["n_pos"],
                 o["prec"], o["rec"], o["f1"],
                 s["prec"], s["rec"], s["f1"]))
        sum_rows.append((name, o, s))

    if sum_rows:
        # 微平均：把混淆矩阵累加后再算，而不是平均各序列的比率
        #（宏平均会被"正样本极少的序列"扭曲）
        mo = {"tp": 0, "fp": 0, "fn": 0, "tn": 0}
        ms = {"tp": 0, "fp": 0, "fn": 0, "tn": 0}
        for _, o, s in sum_rows:
            for k in mo:
                mo[k] += o[k]
                ms[k] += s[k]

        def fin(m):
            p = m["tp"] / (m["tp"] + m["fp"]) if (m["tp"] + m["fp"]) else 0.0
            r = m["tp"] / (m["tp"] + m["fn"]) if (m["tp"] + m["fn"]) else 0.0
            f = (2 * p * r / (p + r)) if (p + r) else 0.0
            return p, r, f

        po, ro, fo = fin(mo)
        ps, rs, fs = fin(ms)
        print("-" * len(hdr))
        print("%-42s %6s %6s | %6.3f %6.3f %6.3f | %6.3f %6.3f %6.3f"
              % ("【微平均 全部序列】", "", "",
                 po, ro, fo, ps, rs, fs))

        avg_fo = sum(o["f1"] for _, o, _ in sum_rows) / len(sum_rows)
        avg_fs = sum(s["f1"] for _, s, _ in sum_rows) / len(sum_rows)
        print("%-42s %6s %6s | %6s %6s %6.3f | %6s %6s %6.3f"
              % ("【宏平均 各序列F1均值】", "", "", "", "", avg_fo,
                 "", "", avg_fs))

    if args.out:
        with open(args.out, "w", newline="") as f:
            w = csv.writer(f)
            w.writerow(["sequence", "eval_frames", "pos_frames",
                        "our_P", "our_R", "our_F1",
                        "sdk_P", "sdk_R", "sdk_F1",
                        "our_tp", "our_fp", "our_fn", "our_tn",
                        "sdk_tp", "sdk_fp", "sdk_fn", "sdk_tn"])
            for name, o, s in results:
                w.writerow([name, o["n_eval"], o["n_pos"],
                            "%.4f" % o["prec"], "%.4f" % o["rec"],
                            "%.4f" % o["f1"],
                            "%.4f" % s["prec"], "%.4f" % s["rec"],
                            "%.4f" % s["f1"],
                            o["tp"], o["fp"], o["fn"], o["tn"],
                            s["tp"], s["fp"], s["fn"], s["tn"]])
        print("\n结果已写入 %s" % args.out)

    return 0


if __name__ == "__main__":
    sys.exit(main())
