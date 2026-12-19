#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
split_yolov8_output.py —— 把 YOLOv8 的单输出拆成 bbox / cls 两个输出

============================================================
为什么必须拆
============================================================
YOLOv8 导出的 ONNX 只有一个输出 `output0: [1, 4+ncls, nanchors]`，
前 4 个通道是**像素单位的边界框坐标**（0~640），后面是**类别分数**
（0~1，已经过 sigmoid）。

RKNN 做 int8 量化时，对【每个张量】只给一个 scale。于是发生了：

    scale = 2.693  （为了覆盖到 640 的 bbox 坐标）
    类别分数 0~1  /  2.693  =  0 ~ 0.37 个 int8 级差
                            → 全部四舍五入到 0

实测后果：ONNX 侧最高类别分 0.911，RKNN int8 侧**全是 0.000**，
解码后一个框都检不出来。而 bbox 通道看起来完全正常 ——
这种"一半对一半错"的现象极容易被误判成"模型就这样"。

拆开后：
    output_bbox [1,4,8400]  → 自己的 scale（约 2.7）
    output_cls  [1,5,8400]  → 自己的 scale（约 0.004，能分辨 0.01 的差异）

============================================================
为什么不用 w16a16 绕过
============================================================
w16a16 实测能跑通且精度完美（cls 余弦 0.9999），但代价：
  模型 4.6MB → 7.3MB，推理 22.9ms → 30.9ms，整链路 24ms → 90ms
对"常开检测"来说太贵。拆输出不增加任何计算量。

用法
----
  python3 split_yolov8_output.py best.onnx -o best_split.onnx --ncls 5
"""

import argparse
import sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("-o", "--out", required=True)
    ap.add_argument("--ncls", type=int, required=True,
                    help="类别数（从原输出第 2 维减 4 得到）")
    args = ap.parse_args()

    import onnx
    from onnx import helper, TensorProto, shape_inference
    import numpy as np

    m = onnx.load(args.src)
    g = m.graph

    if len(g.output) != 1:
        sys.stderr.write("只支持单输出模型，实际 %d 个\n" % len(g.output))
        return 2

    old = g.output[0]
    name = old.name
    dims = [d.dim_value for d in old.type.tensor_type.shape.dim]
    print("原输出: %s %s" % (name, dims))

    if len(dims) != 3:
        sys.stderr.write("输出不是 3 维，实际 %d 维\n" % len(dims))
        return 3

    ncls = args.ncls
    if dims[1] != 4 + ncls:
        sys.stderr.write(
            "维度不符：dims[1]=%d，但 4+ncls=%d。"
            "请确认 --ncls（原输出第二维 - 4 = %d）\n"
            % (dims[1], 4 + ncls, dims[1] - 4))
        return 3

    nanchors = dims[2]

    # ---- 用 Slice 沿 axis=1 切开 ----
    # ★ 不用 Split：ONNX 的 Split 在某些 opset 下对不等分需要 split 属性，
    #   而 Slice 语义更直白，RKNN 转换也更稳。
    def add_slice(out_name, start, end):
        axes = helper.make_tensor(out_name + "_axes",
                                  TensorProto.INT64, [1], [1])
        starts = helper.make_tensor(out_name + "_starts",
                                    TensorProto.INT64, [1], [start])
        ends = helper.make_tensor(out_name + "_ends",
                                  TensorProto.INT64, [1], [end])
        g.initializer.extend([axes, starts, ends])
        node = helper.make_node(
            "Slice", inputs=[name, out_name + "_starts",
                             out_name + "_ends", out_name + "_axes"],
            outputs=[out_name], name="Slice_" + out_name)
        g.node.append(node)
        return helper.make_tensor_value_info(
            out_name, TensorProto.FLOAT, [dims[0], end - start, nanchors])

    vi_bbox = add_slice("output_bbox", 0, 4)
    vi_cls = add_slice("output_cls", 4, 4 + ncls)

    # 原输出不再对外（但保留为中间张量，所以不能从 value_info 里删）
    g.output.remove(old)
    g.output.extend([vi_bbox, vi_cls])

    try:
        m = shape_inference.infer_shapes(m)
    except Exception as e:                  # noqa: BLE001
        sys.stderr.write("shape inference 失败：%s\n" % e)
        return 4

    onnx.checker.check_model(m)
    onnx.save(m, args.out)

    print("新输出: output_bbox [%d,4,%d], output_cls [%d,%d,%d]"
          % (dims[0], nanchors, dims[0], ncls, nanchors))
    print("已写入 %s" % args.out)

    # ---- 用 onnxruntime 验证拆分前后数值一致 ----
    # ★ 必须验证：Slice 的 axes/starts/ends 写错的话，
    #   checker 照样通过，但切出来的是别的通道 —— 那样训练全白费。
    try:
        import onnxruntime as ort

        s0 = ort.InferenceSession(args.src, providers=["CPUExecutionProvider"])
        s1 = ort.InferenceSession(args.out, providers=["CPUExecutionProvider"])
        x = np.random.rand(1, 3, 640, 640).astype(np.float32)
        y0 = s0.run(None, {s0.get_inputs()[0].name: x})[0]
        yb, yc = s1.run(None, {s1.get_inputs()[0].name: x})

        ok_b = np.allclose(y0[:, 0:4, :], yb, atol=1e-6)
        ok_c = np.allclose(y0[:, 4:4 + ncls, :], yc, atol=1e-6)
        print("数值一致性: bbox=%s cls=%s" % (ok_b, ok_c))
        if not (ok_b and ok_c):
            sys.stderr.write("✘ 拆分结果与原输出不一致，不要使用\n")
            return 5
    except ImportError:
        print("⚠ 未安装 onnxruntime，跳过数值一致性验证")

    return 0


if __name__ == "__main__":
    sys.exit(main())
