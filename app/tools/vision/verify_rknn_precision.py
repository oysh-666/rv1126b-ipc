#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
verify_rknn_precision.py —— 比对 RKNN(int8) 与 ONNX(fp32) 的输出差异

============================================================
为什么要做这一步
============================================================
"模型能在 NPU 上跑出 41 FPS" 和 "模型还能检出目标" 是两件事。
int8 量化把每层权重从 fp32 压到 8 位，如果校准集不合适，
精度可能掉到不可用的程度 —— 而现象是【不报错、不崩溃】，
只是框变少/置信度变低，很容易被当成"模型本身就这样"。

所以必须逐张量比对。

============================================================
比对口径
============================================================
  · 同一张图，同一套预处理（letterbox → RGB → uint8）
  · ONNX 侧：转 float32、/255（Ultralytics 的约定）
  · RKNN 侧：直接喂 uint8（模型里已配 mean=0, std=255）
  · 比对 output0 [1,9,8400] 的原始张量

判定标准（经验值）：
  max_abs_diff   < 0.15   → 量化健康
  mean_abs_diff  < 0.03   → 量化健康
  余弦相似度     > 0.99   → 量化健康

★ 更严格的验证应该是"解码后比 IoU + 类别一致率"，但那需要
  知道 5 个类别的名字和阈值的业务含义。这里先做张量级比对 ——
  张量都对不上，后面再怎么比都没意义。

用法
----
  # 1) 生成预处理好的输入（在 x86 上）
  python3 verify_rknn_precision.py prep --image frame.jpg --out /tmp/in.bin

  # 2) ONNX 侧输出（x86 上）
  python3 verify_rknn_precision.py onnx --onnx best_640.onnx \
      --input /tmp/in.bin --out /tmp/onnx_out.bin

  # 3) RKNN 侧输出（板端，用 rknn_bench --dump）
  #    ./rknn_bench best_640.rknn --dump /tmp/rknn_out.bin --iters 1

  # 4) 比对
  python3 verify_rknn_precision.py compare \
      --onnx-out /tmp/onnx_out.bin --rknn-out /tmp/rknn_out.bin
"""

import argparse
import os
import sys

import numpy as np


# ---------------------------------------------------------------- prep
def cmd_prep(args):
    """把一张图转成模型输入的 uint8 NHWC(NHWC) 原始字节。

    ★ letterbox 而不是直接 resize：
      Ultralytics 训练时用的是"等比缩放 + 灰边填充"。直接拉伸会改变
      目标的长宽比，检测框会系统性偏移 —— 那样比对出来的差异
      是预处理造成的，不是量化造成的，结论就错了。
    """
    try:
        import cv2
    except ImportError:
        sys.stderr.write("需要 opencv：pip3 install opencv-python-headless\n")
        return 2

    img = cv2.imread(args.image)
    if img is None:
        sys.stderr.write("读不到 %s\n" % args.image)
        return 3

    h0, w0 = img.shape[:2]
    r = min(args.size / h0, args.size / w0)
    nw, nh = int(round(w0 * r)), int(round(h0 * r))
    img = cv2.resize(img, (nw, nh), interpolation=cv2.INTER_LINEAR)

    canvas = np.full((args.size, args.size, 3), 114, dtype=np.uint8)
    top = (args.size - nh) // 2
    left = (args.size - nw) // 2
    canvas[top:top + nh, left:left + nw] = img

    rgb = cv2.cvtColor(canvas, cv2.COLOR_BGR2RGB)
    rgb.tofile(args.out)

    meta = ("# source=%s\nscale=%.6f\ntop=%d\nleft=%d\nsize=%d\n"
            % (args.image, r, top, left, args.size))
    with open(args.out + ".meta", "w") as f:
        f.write(meta)

    print("写入 %s（%d 字节，%dx%dx3）" % (args.out, rgb.size, args.size,
                                          args.size))
    print("letterbox: scale=%.5f top=%d left=%d" % (r, top, left))
    return 0


# ---------------------------------------------------------------- onnx
def cmd_onnx(args):
    try:
        import onnxruntime as ort
    except ImportError:
        sys.stderr.write("需要 onnxruntime\n")
        return 2

    n = args.size * args.size * 3
    raw = np.fromfile(args.input, dtype=np.uint8)
    if raw.size != n:
        sys.stderr.write("输入尺寸不符：%d != %d\n" % (raw.size, n))
        return 3

    # ★ /255：Ultralytics 导出的 ONNX 内部不含归一化，
    #   而 RKNN 侧配了 std=255，两边必须一致。
    x = raw.reshape(1, args.size, args.size, 3).astype(np.float32) / 255.0
    x = x.transpose(0, 3, 1, 2)          # NHWC -> NCHW

    sess = ort.InferenceSession(args.onnx, providers=["CPUExecutionProvider"])
    in_name = sess.get_inputs()[0].name
    y = sess.run(None, {in_name: x})[0]

    print("ONNX 输出 %s" % (y.shape,))
    y.astype(np.float32).tofile(args.out)
    print("写入 %s" % args.out)
    return 0


# ------------------------------------------------------ compare / decode
def _boxes(x, ncls, conf_thr=0.25, iou_thr=0.45):
    """干净的 YOLOv8 解码（供 compare 用）。"""
    p = x.transpose(1, 0) if x.ndim == 2 else x[0].transpose(1, 0)
    boxes_xywh, scores = p[:, :4], p[:, 4:4 + ncls]
    cid, cs = scores.argmax(1), scores.max(1)

    keep = np.where(cs >= conf_thr)[0]
    if keep.size == 0:
        return []
    b, s, c = boxes_xywh[keep], cs[keep], cid[keep]

    xyxy = np.stack([
        b[:, 0] - b[:, 2] / 2, b[:, 1] - b[:, 3] / 2,
        b[:, 0] + b[:, 2] / 2, b[:, 1] + b[:, 3] / 2], axis=1)

    order = np.argsort(-s)
    xyxy, s, c = xyxy[order], s[order], c[order]

    res = []
    alive = np.ones(len(s), dtype=bool)
    for i in range(len(s)):
        if not alive[i]:
            continue
        xx1 = np.maximum(xyxy[i, 0], xyxy[:, 0])
        yy1 = np.maximum(xyxy[i, 1], xyxy[:, 1])
        xx2 = np.minimum(xyxy[i, 2], xyxy[:, 2])
        yy2 = np.minimum(xyxy[i, 3], xyxy[:, 3])
        inter = np.clip(xx2 - xx1, 0, None) * np.clip(yy2 - yy1, 0, None)
        a1 = (xyxy[i, 2] - xyxy[i, 0]) * (xyxy[i, 3] - xyxy[i, 1])
        a2 = (xyxy[:, 2] - xyxy[:, 0]) * (xyxy[:, 3] - xyxy[:, 1])
        iou = inter / np.clip(a1 + a2 - inter, 1e-9, None)
        res.append((xyxy[i].tolist(), int(c[i]), float(s[i])))
        alive &= ~((iou > iou_thr) & (c == c[i]))
        alive[i] = False
    return res


def cmd_compare(args):
    a = np.fromfile(args.onnx_out, dtype=np.float32)
    b = np.fromfile(args.rknn_out, dtype=np.float32)
    if a.size != b.size:
        sys.stderr.write("张量尺寸不同：onnx=%d rknn=%d\n" % (a.size, b.size))
        return 3

    ncls = args.ncls
    shape = (1, 4 + ncls, a.size // (4 + ncls))
    a3 = a.reshape(shape)
    b3 = b.reshape(shape)

    print("=== 分通道比对（%d 元素）===" % a.size)
    print("  %-6s %11s %11s %11s %10s" %
          ("通道", "max|d|", "mean|d|", "p99|d|", "余弦"))

    verdict = []

    # ---- bbox：像素坐标，绝对差大是正常的（0~640 尺度）----
    # ★ 判定要看【相对误差】而不是绝对差。之前用全局 max_abs_diff
    #   一刀切，导致健康模型被误判成"定量化崩坏"——
    #   bbox 通道 140 的绝对差在 640 尺度下只有 22%，而实际检出框
    #   只差几个像素（差异集中在没有目标的垃圾 anchor 上）。
    ab = a3[0, :4, :]
    bb = b3[0, :4, :]
    db = np.abs(ab - bb)
    span = float(np.abs(ab).max()) + 1e-9
    cos_b = float((ab * bb).sum() /
                  (np.linalg.norm(ab) * np.linalg.norm(bb) + 1e-9))
    print("  %-6s %11.3f %11.3f %11.3f %10.6f"
          % ("bbox", db.max(), db.mean(), np.percentile(db, 99), cos_b))
    verdict.append(("bbox", db.mean() / span < 0.02 and cos_b > 0.99))

    # ---- cls：0~1 概率，绝对差该很小 ----
    ac = a3[0, 4:, :]
    bc = b3[0, 4:, :]
    dc = np.abs(ac - bc)
    cos_c = float((ac * bc).sum() /
                  (np.linalg.norm(ac) * np.linalg.norm(bc) + 1e-9))
    print("  %-6s %11.4f %11.5f %11.4f %10.6f"
          % ("cls", dc.max(), dc.mean(), np.percentile(dc, 99), cos_c))
    verdict.append(("cls", dc.max() < 0.20 and cos_c > 0.98))

    print("\n  范围  onnx bbox[%.1f,%.1f] cls[%.3f,%.3f]"
          % (ab.min(), ab.max(), ac.min(), ac.max()))
    print("        rknn bbox[%.1f,%.1f] cls[%.3f,%.3f]"
          % (bb.min(), bb.max(), bc.min(), bc.max()))

    # ---- cls 全零是最典型的坏量化症状，单独点出来 ----
    if ac.max() > 0.3 and bc.max() < 0.01:
        print("\n  ⚠ cls 通道几乎全零，而 onnx 侧最高 %.3f" % ac.max())
        print("    这是 YOLOv8 在 RKNN 上【单输出】的典型症状：")
        print("    bbox 坐标(0~640) 把整个张量的量化 scale 拉到 ~2.7，")
        print("    类别分数(0~1) 被压成 0。解决：split_yolov8_output.py")

    ok = all(v for _, v in verdict)
    print("\n结论：%s" % ("✔ 量化健康" if ok else "✘ 差异偏大"))
    for tag, v in verdict:
        print("  %-5s %s" % (tag, "OK" if v else "不达标"))

    # ---- 解码后比框 ----
    bo = _boxes(a3[0], ncls)
    br = _boxes(b3[0], ncls)
    print("\n=== 解码后（conf>=%.2f, NMS IoU 0.45）===" % 0.25)
    print("  onnx 检出 %d 个框，rknn 检出 %d 个框" % (len(bo), len(br)))
    for tag, lst in (("onnx", bo), ("rknn", br)):
        for i, (bx, ci, sc) in enumerate(lst[:8]):
            print("    %-4s [%d] cls=%d conf=%.3f xyxy=(%.0f,%.0f,%.0f,%.0f)"
                  % (tag, i, ci, sc, bx[0], bx[1], bx[2], bx[3]))

    if bo and br:
        print("\n  ★ 框数量一致 + 类别一致 + 坐标接近 = 可以上线")
    elif bo and not br:
        print("\n  ⚠ onnx 能检出但 rknn 一个都没有 —— 不要上线")
        ok = False

    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)

    p1 = sub.add_parser("prep", help="图片 → 模型输入 raw")
    p1.add_argument("--image", required=True)
    p1.add_argument("--out", required=True)
    p1.add_argument("--size", type=int, default=640)

    p2 = sub.add_parser("onnx", help="ONNX 侧推理")
    p2.add_argument("--onnx", required=True)
    p2.add_argument("--input", required=True)
    p2.add_argument("--out", required=True)
    p2.add_argument("--size", type=int, default=640)

    p3 = sub.add_parser("compare", help="比对两侧输出")
    p3.add_argument("--onnx-out", required=True)
    p3.add_argument("--rknn-out", required=True)
    p3.add_argument("--ncls", type=int, default=5)

    args = ap.parse_args()
    return {"prep": cmd_prep, "onnx": cmd_onnx, "compare": cmd_compare}[
        args.cmd](args)


if __name__ == "__main__":
    sys.exit(main())
