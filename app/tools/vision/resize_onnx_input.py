#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
resize_onnx_input.py —— 把固定 640x640 的 YOLOv8 ONNX 改成别的输入尺寸

============================================================
为什么可以这么改
============================================================
YOLOv8 是【全卷积网络】：没有全连接层，所有 striding 都是 32 倍下采样。
只要输入宽高是 32 的倍数，网络就能跑，输出锚点数按面积变化：

    输入 640x640 → 80x80 + 40x40 + 20x20 = 6400+1600+400 = 8400 锚点
    输入 320x320 → 40x40 + 20x20 + 10x10 = 1600+400+100  = 2100 锚点

所以不需要原始 .pt 权重，直接改 ONNX 的输入维度再重跑 shape inference
即可 —— 权重完全复用，一个字节都不用重训。

============================================================
⚠️ 对 YOLOv8 实际【用不了】（2026-11-14 实测结论）
============================================================
Ultralytics 导出 ONNX 时，把锚点数（640 输入下是 8400）硬编码进了
Concat / Reshape 的常量。改输入维度后：

  · onnx.checker            → 通过（只查结构合法性）
  · shape_inference         → "成功"（推不出就给 0，不报错）
  · onnxruntime 实际加载    → ✘ 失败
      Concat [ShapeInferenceError] Can't merge shape info

所以本脚本在末尾加了一步 onnxruntime 真实推理验证，验证不过就
删掉产物并报错 —— 不给"看起来成功"的假象。

要 320 的模型，正确做法是拿 .pt 重新导出：
    from ultralytics import YOLO
    YOLO("best.pt").export(format="onnx", imgsz=320)

本脚本保留是因为它对**不含这类硬编码**的全卷积网络仍然有效
（例如自己写的 backbone）。

用法：
  python3 resize_onnx_input.py best.onnx -o best_320.onnx --size 320
"""

import argparse
import os
import sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src", help="输入 ONNX（YOLOv8）")
    ap.add_argument("-o", "--out", required=True, help="输出 ONNX")
    ap.add_argument("--size", type=int, default=320,
                    help="目标正方形边长，必须是 32 的倍数（默认 320）")
    args = ap.parse_args()

    if args.size % 32 != 0:
        sys.stderr.write("--size 必须是 32 的倍数（YOLOv8 有 5 次 stride=2）\n")
        return 2

    try:
        import onnx
        from onnx import shape_inference
    except ImportError:
        sys.stderr.write("需要 onnx：pip3 install onnx\n")
        return 2

    m = onnx.load(args.src)
    g = m.graph

    if len(g.input) != 1:
        sys.stderr.write("只支持单输入模型，实际 %d 个\n" % len(g.input))
        return 3

    inp = g.input[0]
    dims = inp.type.tensor_type.shape.dim
    if len(dims) != 4:
        sys.stderr.write("输入不是 4 维，实际 %d 维\n" % len(dims))
        return 3

    old = [d.dim_value for d in dims]
    print("原输入: %s %s" % (inp.name, old))

    # NCHW：改 H/W
    dims[2].dim_value = args.size
    dims[3].dim_value = args.size

    # ★ 清除中间节点的 shape 缓存：ONNX 里每个节点都可能存了
    #   value_info（含推好的形状）。不清的话 shape inference 会沿用
    #   旧的 640 结果，导出的模型形状自相矛盾 —— RKNN 转换时会报
    #   "shape mismatch" 或更糟：静默产出错误的输出维度。
    for vi in list(g.value_info):
        g.value_info.remove(vi)
    for vi in list(g.output):
        for d in vi.type.tensor_type.shape.dim:
            d.Clear()

    try:
        m = shape_inference.infer_shapes(m)
    except Exception as e:      # noqa: BLE001 - onnx 抛的异常类型不稳定
        sys.stderr.write("shape inference 失败：%s\n" % e)
        sys.stderr.write("该模型可能含无法推导的算子，改用 "
                         "Ultralytics 的 model.export(imgsz=%d) 重新导出\n"
                         % args.size)
        return 4

    g = m.graph
    out = g.output[0]
    out_dims = [d.dim_value for d in out.type.tensor_type.shape.dim]
    print("新输入: %s [%d, 3, %d, %d]"
          % (inp.name, old[0], args.size, args.size))
    print("新输出: %s %s" % (out.name, out_dims))

    # 校验锚点数
    if len(out_dims) == 3 and out_dims[2] > 0:
        anchors = out_dims[2]
        expect = sum((args.size // s) ** 2 for s in (8, 16, 32))
        flag = "OK" if anchors == expect else "⚠ 不符"
        print("锚点数: %d（按 stride 8/16/32 算应为 %d） %s"
              % (anchors, expect, flag))

    onnx.checker.check_model(m)
    onnx.save(m, args.out)
    print("已写入 %s" % args.out)

    # ★★ 必须用 onnxruntime 真正跑一遍再宣布成功。
    #
    #   实测教训：对 YOLOv8 来说，改输入维度后
    #   · onnx.checker 能过（它只查结构合法性）
    #   · shape_inference 也"成功"（输出维度推不出来就给 0，不报错）
    #   但真正加载时会报
    #     Concat [ShapeInferenceError] Can't merge shape info
    #   因为 Ultralytics 导出时把锚点数（8400 等）硬编码进了
    #   Concat / Reshape 的常量里，跟输入尺寸不联动。
    #
    #   ⇒ 所以本脚本对 YOLOv8 基本【用不上】。真要 320 的模型，
    #     必须拿 .pt 重新 model.export(imgsz=320)。
    try:
        import numpy as np
        import onnxruntime as ort

        sess = ort.InferenceSession(args.out, providers=["CPUExecutionProvider"])
        dummy = np.zeros((1, 3, args.size, args.size), dtype=np.float32)
        y = sess.run(None, {sess.get_inputs()[0].name: dummy})
        print("✔ 运行验证通过，输出 %s" % (y[0].shape,))
    except Exception as e:              # noqa: BLE001
        sys.stderr.write(
            "\n✘ 运行验证失败：%s\n"
            "  该模型的锚点数被硬编码，改输入尺寸后网络不自洽。\n"
            "  ⇒ 请改用 .pt 重新导出：model.export(format='onnx', imgsz=%d)\n"
            % (str(e)[:200], args.size))
        try:
            os.remove(args.out)
        except OSError:
            pass
        return 5

    return 0


if __name__ == "__main__":
    sys.exit(main())
