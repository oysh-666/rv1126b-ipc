#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
convert_yolov8_rknn.py —— YOLOv8 ONNX → RKNN（RV1126B，int8 量化）

============================================================
依赖（都装到隔离目录，不污染系统 Python）
============================================================
    T=~/rknn-py
    pip3 install --target $T --no-deps <rknn_toolkit2 whl>
    pip3 install --target $T "torch==2.4.0+cpu" \
        --index-url https://download.pytorch.org/whl/cpu
    pip3 install --target $T protobuf==4.25.4 "numpy<=1.26.4" \
        scipy opencv-python-headless tqdm psutil ruamel.yaml fast-histogram

运行：
    PYTHONPATH=$T python3 convert_yolov8_rknn.py best.onnx -o best.rknn \
        --calib calib.txt

============================================================
为什么需要量化校准集
============================================================
ONNX 是 fp32，RKNN 在 NPU 上跑 int8。要把每层的浮点范围映射到 int8，
必须知道**真实输入的激活值分布**。

校准集不是"训练数据"——不需要标注，只要几十~几百张**真实场景**的图。
用随机噪声或纯色图校准，量化范围会严重偏移，精度可能掉 10 个点以上。

本项目直接用 CDnet 数据集里的帧（真实监控画面），一举两得。

============================================================
mean / std 怎么定
============================================================
Ultralytics 导出 ONNX 时，模型内部**不含**归一化，要求调用方传入
0~1 的浮点 RGB。而 RKNN 的输入是 uint8 0~255，所以：

    mean_values=[[0,0,0]]      std_values=[[255,255,255]]

等价于 x/255。设错这两个值是最常见的精度崩坏原因 ——
表现为模型能跑、输出不是乱的，但框全错或置信度极低。
"""

import argparse
import os
import sys


def _peek_onnx_outputs(path):
    """读 ONNX 的输出名与维度，用于提前发现"未拆分的 YOLO 输出"。

    返回 [(name, [dims...]), ...]；读不了（没装 onnx 等）返回 None ——
    此时不阻断流程，只是少了这道保护。
    """
    try:
        import onnx
    except ImportError:
        return None
    try:
        m = onnx.load(path)
    except Exception as e:              # noqa: BLE001 - onnx 异常类型不稳定
        sys.stderr.write("⚠ 预读 ONNX 失败（%s），跳过输出检查\n" % e)
        return None

    out = []
    for o in m.graph.output:
        dims = [d.dim_value for d in o.type.tensor_type.shape.dim]
        out.append((o.name, dims))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("onnx", help="输入 ONNX")
    ap.add_argument("-o", "--out", required=True, help="输出 .rknn")
    ap.add_argument("--calib", required=True,
                    help="校准集列表 txt（每行一个图片路径）")
    ap.add_argument("--target", default="rv1126b", help="目标平台")
    ap.add_argument("--no-quant", action="store_true",
                    help="跳过量化（fp16，精度最高但慢 2~4 倍）")
    ap.add_argument("--opt-level", type=int, default=3,
                    help="优化等级 0~3（3 最快）")
    ap.add_argument("--allow-unsplit", action="store_true",
                    help="允许未拆分的 YOLO 输出（会得到 cls 全零的坏模型）")
    args = ap.parse_args()

    try:
        from rknn.api import RKNN
    except ImportError as e:
        sys.stderr.write("导入 rknn 失败：%s\n" % e)
        sys.stderr.write("见本文件头部的依赖安装命令\n")
        return 2

    if not os.path.exists(args.onnx):
        sys.stderr.write("找不到 %s\n" % args.onnx)
        return 3
    if not os.path.exists(args.calib):
        sys.stderr.write("找不到校准集列表 %s\n" % args.calib)
        return 3

    n_calib = sum(1 for l in open(args.calib) if l.strip())
    if n_calib < 20:
        sys.stderr.write("⚠ 校准集只有 %d 张，建议 >=100 张\n" % n_calib)

    # ---- 自动检查输出是否已拆分 ----
    #
    # ★★ 这是本工具链上踩过的最大一个坑，必须在这里拦住：
    #   YOLOv8 的原始 ONNX 只有一个输出 [1, 4+ncls, nanchors]，
    #   前 4 通道是【像素坐标】（0~640），后面是【类别分数】（0~1）。
    #   RKNN 对每个张量只给一个量化 scale，于是：
    #       为了盖住 640 的坐标，scale ≈ 2.69
    #       类别分数 0~1 → 0~0.37 个 int8 级差 → 全部舍入成 0
    #   后果：bbox 正常，cls 全零，解码后一个框都检不出。
    #   而过程【不报错】，极容易被误判成"模型本身就这样"。
    #
    #   ⇒ 先跑 split_yolov8_output.py 把它拆成 output_bbox / output_cls，
    #     两个张量各自取 scale（cls 能到 0.0038，足够分辨）。
    out_names = _peek_onnx_outputs(args.onnx)
    if out_names is not None:
        if len(out_names) == 1:
            dims = out_names[0][1]
            if len(dims) == 3 and dims[1] > 4:
                sys.stderr.write(
                    "\n✘ 检测到未拆分的 YOLO 输出 %s %s\n"
                    "  int8 量化下 cls 通道会被 bbox 坐标的大 scale 压成全 0。\n"
                    "  先执行：\n"
                    "    python3 split_yolov8_output.py %s -o %%s.split.onnx "
                    "--ncls %d\n"
                    % (out_names[0][0], dims, args.onnx, dims[1] - 4))
                if not args.allow_unsplit:
                    return 7
                sys.stderr.write("  （--allow-unsplit 已指定，继续）\n")
        else:
            print("输出已是多张量（%s），量化 scale 可各自独立"
                  % ", ".join(n for n, _ in out_names))

    rknn = RKNN(verbose=False)

    # ---- 配置 ----
    # ★ 这三个值配错是本项目最容易踩的坑：
    #   mean/std  —— 模型要 0~1，RKNN 给 0~255，故 std=255
    #   reorder_channel —— ONNX 是 RGB，OpenCV 读的是 BGR；
    #                      这里交给调用方保证传入 RGB，所以设 '0 1 2'
    #                      （0-based，不交换）。若将来用 imread 直传，
    #                      必须改成 '2 1 0'，否则 R/B 互换，
    #                      精度会掉但不会报错。
    rknn.config(
        mean_values=[[0, 0, 0]],
        std_values=[[255, 255, 255]],
        target_platform=args.target,
        # ★ quantized_dtype 的合法取值（2.3.2 实测）：
        #     w8a8  / w8a16 / w16a16i / w16a16i_dfp / w4a16
        #   "float16" 不在其中，传了会报
        #   Invalid quantized_dtype ... 而不是静默回退。
        #   想"不量化"用 w16a16i（权重和激活都 16 位）。
        quantized_dtype="w16a16i" if args.no_quant
        else "asymmetric_quantized-8",
        optimization_level=args.opt_level,
    )

    print("[1/3] load_onnx %s" % args.onnx)
    ret = rknn.load_onnx(model=args.onnx)
    if ret != 0:
        sys.stderr.write("load_onnx 失败 ret=%d\n" % ret)
        return 4
    print("[2/3] build (quant=%s, calib=%d 张)"
          % (not args.no_quant, n_calib))
    ret = rknn.build(do_quantization=not args.no_quant,
                     dataset=args.calib)
    if ret != 0:
        sys.stderr.write("build 失败 ret=%d\n" % ret)
        return 5

    print("[3/3] export_rknn %s" % args.out)
    ret = rknn.export_rknn(args.out)
    if ret != 0:
        sys.stderr.write("export 失败 ret=%d\n" % ret)
        return 6

    rknn.release()

    if os.path.exists(args.out):
        sz = os.path.getsize(args.out)
        print("\n完成：%s  %.2f MB" % (args.out, sz / 1048576.0))

    return 0


if __name__ == "__main__":
    sys.exit(main())
