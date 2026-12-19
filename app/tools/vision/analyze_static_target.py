#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
analyze_static_target.py —— 诊断"物体停在画面里时算法还能不能检出"

============================================================
为什么需要这个工具
============================================================
帧级的 P/R/F1 会掩盖一个关键现象：目标【停住】之后算法还能不能检出？
这个问题在安防里是要命的 —— "有人进来但站着不动"必须能报。

但 CDnet 的帧级标签分不出"运动"和"停住"：
intermittentObjectMotion 整个序列的 GT 都是 1（官方把停止的物体也算前景）。

⇒ 本工具的做法：先从灰度帧算出【帧间平均绝对差】，用它代表"画面此刻
   到底有没有在动"，再按这个量分桶统计检出率。

   画面静止 + GT=1 + 检不出  ⇒  算法没有目标记忆能力

============================================================
输出怎么读
============================================================
  帧间差 < 0.8 的桶（画面基本静止）如果检出率很低，而 > 0.8 的桶接近
  100%，说明该算法【完全依赖帧间变化】，检不出静止目标。

  这是帧差 / 背景减除类方法的共同本质，不是参数问题。

============================================================
用法
============================================================
  python3 analyze_static_target.py \\
      --raw /tmp/pay_sofa/frames.raw --w 176 --h 96 \\
      --csv /tmp/cmp_out2/pay_intermittentObjectMotion_sofa.csv \\
      --label /tmp/zoo80/intermittentObjectMotion_sofa.labels.txt

  # 还支持多列对比（cmp_md 的 CSV 里 our_state / sdk_state 并存）
  python3 analyze_static_target.py ... --cols our_state,sdk_state

依赖：numpy（pip3 install numpy）
"""

import argparse
import csv
import os
import sys

try:
    import numpy as np
except ImportError:
    sys.stderr.write("需要 numpy：pip3 install numpy\n")
    raise


def frame_diff(path, w, h):
    """逐帧平均绝对差。返回数组，d[i] 表示第 i+1 帧相对第 i 帧的变化量。

    ★ 用 numpy 的 diff 而不是手写循环：这份数据动辄 5000 帧 x 16900 像素，
      纯 Python 循环要跑几分钟，向量化只要几秒。
    """
    a = np.fromfile(path, dtype=np.uint8)
    n = a.size // (w * h)
    if n < 2:
        raise SystemExit("frames.raw 太小，至少需要 2 帧")
    a = a[: n * w * h].reshape(n, h, w).astype(np.int16)
    return np.abs(np.diff(a, axis=0)).mean(axis=(1, 2)), n


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--raw", required=True, help="下采样灰度帧 raw")
    ap.add_argument("--w", type=int, required=True)
    ap.add_argument("--h", type=int, required=True)
    ap.add_argument("--csv", required=True, help="cmp_md 的输出 CSV")
    ap.add_argument("--label", required=True, help="帧级标签 0/1/x")
    ap.add_argument("--cols", default="our_state,sdk_state",
                    help="要对比的状态列，逗号分隔")
    ap.add_argument("--bands", default="0,0.8,1.5,3.0,999",
                    help="分桶边界（递增）")
    args = ap.parse_args()

    d, n_total = frame_diff(args.raw, args.w, args.h)
    rows = list(csv.DictReader(open(args.csv)))
    labels = [l.strip() for l in open(args.label) if l.strip()]
    cols = [c.strip() for c in args.cols.split(",") if c.strip()]

    for c in cols:
        if rows and c not in rows[0]:
            sys.stderr.write("CSV 里没有列 '%s'，可选：%s\n"
                             % (c, ",".join(rows[0].keys())))
            return 2

    bounds = [float(x) for x in args.bands.split(",")]
    if len(bounds) < 2:
        sys.stderr.write("--bands 至少要两个边界\n")
        return 2

    print("帧数 %d（raw）/%d（CSV）/%d（标签），帧间差中位数 %.2f"
          % (n_total, len(rows), len(labels), float(np.median(d))))
    print()

    hdr = "%-16s %7s" % ("帧间差区间", "帧数")
    for c in cols:
        hdr += " %10s" % c.replace("_state", "")
    print(hdr)
    print("-" * len(hdr))

    for i in range(len(bounds) - 1):
        lo, hi = bounds[i], bounds[i + 1]
        # d[k] 对应第 k+1 帧；只看 GT=1 且标签为 0/1 的帧
        idx = [k + 1 for k in range(len(d))
               if lo <= d[k] < hi
               and (k + 1) < len(labels) and labels[k + 1] == "1"
               and (k + 1) < len(rows)]
        if not idx:
            continue
        line = "%-16s %7d" % ("%.1f~%.1f" % (lo, hi), len(idx))
        for c in cols:
            hit = sum(1 for k in idx if rows[k][c] == "1")
            line += " %9.1f%%" % (100.0 * hit / len(idx))
        print(line)

    print()
    print("读法：低帧间差那一行（画面基本静止）如果检出率很低，而高帧间差")
    print("      接近 100%，说明该算法只认帧间变化，检不出静止目标。")
    print("      ⇒ 要报\"有人进来但一直不动\"，得接 NPU 目标检测。")

    # ---- 连续静止段的退化过程 ----
    thr = bounds[1] if len(bounds) > 2 else 1.0
    low = d < thr
    segs = []
    i = 0
    while i < len(low):
        if low[i]:
            j = i
            while j < len(low) and low[j]:
                j += 1
            if j - i >= 30:
                segs.append((i + 1, j + 1))
            i = j
        else:
            i += 1

    if segs:
        print()
        print("连续静止段（帧间差<%.1f 且长度>=30）：%d 段" % (thr, len(segs)))
        print("%-16s %6s | 各算法在段内的检出率" % ("段(帧)", "长度"))
        for a, b in segs[:10]:
            line = "%-16s %6d |" % ("%d-%d" % (a, b - 1), b - a)
            for c in cols:
                ks = [k for k in range(a, b) if k < len(rows)]
                r = (100.0 * sum(1 for k in ks if rows[k][c] == "1") / len(ks)
                     ) if ks else 0.0
                line += " %s=%.0f%%" % (c.replace("_state", ""), r)
            print(line)

    return 0


if __name__ == "__main__":
    sys.exit(main())
