#!/usr/bin/env python3
# ==============================================================================
#  cdnet_label_gen.py —— 把 CDnet2014 的【像素级】ground truth 归约成【帧级】标签
# ==============================================================================
#
#  用法（从 stdin 读 gray 裸流）：
#    ffmpeg -v error -i groundtruth/gt%06d.png -f rawvideo -pix_fmt gray - \
#      | python3 cdnet_label_gen.py -w 360 -H 240 --total 1099 \
#            --roi-start 170 --roi-end 1099 --min-ratio 0.002 > label.txt
#
#  输出：每行一个字符，共 --total 行
#    0  = 该帧无前景
#    1  = 该帧有前景（前景像素占比 >= --min-ratio）
#    x  = 该帧不参与指标（在 temporalROI 之外）
#
# ==============================================================================
#
# ★★ 为什么必须做这个归约（这是用 CDnet 时最容易错的一步）：
#    CDnet2014 的 ground truth 是【像素级分割掩码】（0/255 的 PNG），
#    官方排行榜用的是像素级指标（recall / specificity / FPR / FNR / PWC）。
#    而我们的 motion.c 只输出【整帧一个 0/1】。
#
#    所以两边算的根本不是同一个东西：
#      · 我们的帧级 F1 与 CDnet 论文表里的数字【不可比】
#      · 它能回答的问题是"该报的帧有没有报"，不能回答"漏了哪些像素"
#
#    把它当"粗略回归测试"用是对的；当"与 SOTA 对比"用是错的。
#
# ★★ 为什么必须遵守 temporalROI.txt：
#    每个序列的 temporalROI.txt 给出 "起始帧 结束帧"（1-based）。
#    起始帧之前是【背景模型初始化期】—— 那段时间任何背景减除算法
#    都必然大面积误报，把它们算进指标会把 recall 系统性拉低。
#    我们自己的 motion.c 也有 WARMUP_FRAMES=5，同理。
#
#    注意：ROI 范围【外】的帧仍然要"喂"给算法（motion_eval 会喂），
#    只是不计入指标。所以标签是 x 而不是直接截断。
#
# ★★ 为什么用 stdin 裸流而不是逐张读 PNG：
#    1000 张 PNG 逐张用 PIL 打开约 3~5 秒，而 ffmpeg 一次解码到管道
#    不到 0.5 秒，且不需要 PIL/numpy（换台机器也能跑）。
# ==============================================================================

import argparse
import sys


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Reduce CDnet pixel-level GT to per-frame 0/1 labels")
    ap.add_argument("-w", "--width", type=int, required=True)
    ap.add_argument("-H", "--height", type=int, required=True)
    ap.add_argument("--total", type=int, required=True,
                    help="total number of frames in the sequence")
    ap.add_argument("--roi-start", type=int, required=True,
                    help="first frame to score, 1-based (from temporalROI.txt)")
    ap.add_argument("--roi-end", type=int, required=True,
                    help="last frame to score, 1-based inclusive")
    ap.add_argument("--min-ratio", type=float, default=0.002,
                    help="foreground pixel ratio above which a frame counts "
                         "as 'has motion' (default 0.002 = 0.2%%)")
    args = ap.parse_args()

    frame_bytes = args.width * args.height
    labels: list[str] = []
    idx = 1                     # CDnet 帧号从 1 开始

    while True:
        buf = sys.stdin.buffer.read(frame_bytes)
        if not buf or len(buf) < frame_bytes:
            break

        # 计入指标的条件：落在 temporalROI 内且不超过总帧数
        in_roi = (args.roi_start <= idx <= args.roi_end and idx <= args.total)
        if not in_roi:
            labels.append("x")
            idx += 1
            continue

        # ★ 统计"非零像素"而不是"等于 255 的像素"：
        #   CDnet 的 GT 在语义上是二值（0/背景，255/前景），但 PNG 经过
        #   有损压缩/重新编码后可能出现 1~254 的中间值。
        #   非零判定与"是否为前景"语义一致，且对重新编码免疫。
        fg = sum(1 for b in buf if b != 0)
        labels.append("1" if (fg / frame_bytes) >= args.min_ratio else "0")
        idx += 1

    read = idx - 1
    if read == 0:
        print("cdnet_label_gen: no frames read from stdin — is the ffmpeg "
              "pipeline working?", file=sys.stderr)
        return 1
    if read != args.total:
        print(f"cdnet_label_gen: read {read} GT frames but --total says "
              f"{args.total}; labels cover {read} frames", file=sys.stderr)

    sys.stdout.write("\n".join(labels) + "\n")

    scored = sum(1 for c in labels if c != "x")
    pos = sum(1 for c in labels if c == "1")
    print(f"cdnet_label_gen: {len(labels)} frames, {scored} scored, "
          f"{pos} positive ({100.0 * pos / max(scored, 1):.1f}% of scored), "
          f"min_ratio={args.min_ratio}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
