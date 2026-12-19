# Rockchip NPU 运行时（RKNN）

从 RV1126B SDK 收编，**不依赖外部 SDK 路径**。

## 目录内容

```
include/rknn_api.h    ← C API（2.3.2，纯 ASCII 无需转码）
lib/librknnrt.so      ← aarch64 运行时（7.4 MB）
LICENSE
```

## 来源

```
SDK 路径: external/rknpu2/runtime/Linux/librknn_api/
  include/rknn_api.h
  aarch64/librknnrt.so     ← 取 aarch64，不是 armhf
```

版本（板端 `rknn_query(RKNN_QUERY_SDK_VERSION)` 实测）：

```
api version: 2.3.2 (429f97ae6b@2025-04-09T09:09:27)
driver     : 0.9.8
```

## 与 libmd_share.so 的关键区别

| | `libmd_share.so`（移动侦测） | `librknnrt.so`（NPU） |
|---|---|---|
| 硬件绑定校验 | ✅ 有，x86 上 init 恒 NULL | ❌ 无 |
| 能否在开发机跑 | 不能 | 不能（没有 NPU 设备） |
| 单测策略 | 用 `fake_md.c` 替身 | 无需替身（不参与单测） |

⇒ RKNN 这条链路**只能上板验证**，但至少没有授权校验的麻烦。

## 板端部署

有**两条路径**，两条都配好了：

| 路径 | 触发方式 | 适用场景 |
|---|---|---|
| `/usr/lib/librknnrt.so` | 烧固件（`cam-app` recipe 装） | 出厂 / 刷机后开箱可用 |
| `/userdata/lib/librknnrt.so` | `make push` 或 `deploy_board.sh` | 换库不刷机 |

`media_main` 的 rpath 是 `$ORIGIN/lib:/userdata/lib:/usr/lib`，
所以 `/userdata/lib` 里的副本**优先于** rootfs 里的 ——
这正是"想试新库就推，不推就用固件那份"的效果。

依赖 `libstdc++.so.6` / `libgcc_s.so.1`，板端 `/usr/lib` 已自带，无需额外部署。

⚠️ 它在 `DT_NEEDED` 里是**无版本号**的名字（`librknnrt.so`，不是
`librknnrt.so.2`）。Yocto 默认会把无版本号的 `.so` 划进 `-dev` 包
（镜像不装 `-dev`）⇒ 运行时就找不到库，表现为 **exec 失败**。
`cam-app.bb` 里用 `FILES_SOLIBSDEV = ""` 挡掉了这个默认行为。

## 模型文件

模型不进 `librknnrt.so`，且**不随公开仓库分发**；需要 NPU 检测时自行生成并放到
`app/models/best.rknn`（4.8 MB，双输出，见 `app/models/README.md`）。设备上按两级顺序查找：

```
① /userdata/npu/best.rknn        ← 现场覆盖（adb push 即生效）
② /usr/share/cam/npu/best.rknn   ← 固件内置（烧完就有）
```

查找逻辑在 `src/media/media_config.c` 的 `resolve_npu_model()`。
两处都没有时只告警、降级为"无目标检测"，推流/录像照常。

## ⚠️ 最大的坑：YOLO 输出必须拆分

YOLOv8 导出的 ONNX 只有**一个**输出 `output0: [1, 4+ncls, nanchors]`：
前 4 通道是像素坐标（0~640），后面是类别分数（0~1，已 sigmoid）。

RKNN 对**每个张量只给一个 int8 scale**。于是：

```
为了让 640 的坐标不失真  →  scale = 2.693
类别分数 0~1  /  2.693   →  0 ~ 0.37 个 int8 级差
                         →  全部四舍五入成 0
```

实测后果（本项目实测，`best.onnx` 5 类）：

| 通道 | ONNX 范围 | RKNN int8 范围 | 余弦 |
|---|---|---|---|
| bbox | [2.8, 637.0] | [2.7, 643.6] | 0.9996 ✅ |
| **cls** | [0.000, **0.911**] | [0.000, **0.000**] | **0.0000** ❌ |

解码后：ONNX 检出 3 个框，RKNN **0 个框**。

**这个过程不报任何错误**，现象是"模型能跑、速度正常、但检不出东西"，
极容易被误判成"模型本身就这样"或"训练有问题"。

### 正确做法

```sh
# 1) 把单输出拆成 bbox / cls 两个张量，各自独立量化
python3 split_yolov8_output.py best.onnx -o best_split.onnx --ncls 5

# 2) 转换（脚本会拒绝未拆分的模型）
python3 convert_yolov8_rknn.py best_split.onnx -o best.rknn --calib calib.txt
```

拆开后：

```
output_bbox scale = 2.693028   （坐标用，范围 0~640）
output_cls  scale = 0.003783   （概率用，1 级差 = 0.0038，足够分辨）
```

结果：

| 通道 | 余弦 | mean\|d\| |
|---|---|---|
| bbox | 0.9996 | 4.75（0~640 尺度下 0.7%） |
| cls | 0.9938 | 0.0001 |

解码后两边都是 3 个框、类别一致、坐标差几像素、置信度 0.911→0.908。

### 为什么不用 w16a16 绕过

w16a16 精度更好（cls 余弦 0.9999），但代价：

| | int8（拆输出） | w16a16 |
|---|---|---|
| 模型大小 | 4.58 MB | 7.33 MB |
| 推理耗时 | 22.8 ms | 30.9 ms |
| 实测 fps | 41.6 | — |

对常开检测来说 int8 + 拆输出更划算，且拆输出**不增加任何计算量**。

## 实测性能（RV1126B，YOLOv8n 5 类，640×640）

```
npu_run :  22.78 ms  (min 21.49  max 24.09)
full    :  24.01 ms  (io 开销 1.24 ms)
fps     :  41.6
NPU load:  81%
```

- `npu_run` = 纯 NPU 计算
- `full` = 含输入量化 + 输出取回
- 模型 11.7 MB ONNX → 4.58 MB RKNN（压缩 2.6×）

## 环境搭建（转换工具在 x86 上）

`rknn-toolkit2` 依赖 `torch`（它的图优化里真的会调 `torch.reshape`，
**不能用存根绕过**）。

```sh
T=~/rknn-py
mkdir -p $T

# 1) toolkit 本体（--no-deps，避免它拉 CUDA 版 torch）
pip3 install --target $T --no-deps \
  <SDK>/external/rknn-toolkit2/rknn-toolkit2/packages/x86_64/\
rknn_toolkit2-2.3.2-cp38-cp38-manylinux_2_17_x86_64.manylinux2014_x86_64.whl

# 2) 依赖（清华镜像，都是小包）
pip3 install --target $T -i https://pypi.tuna.tsinghua.edu.cn/simple \
  "protobuf==4.25.4" "onnx==1.16.2" "onnxruntime==1.16.3" \
  scipy tqdm psutil ruamel.yaml fast-histogram "opencv-python-headless==4.9.0.80"

# 3) torch CPU 版（走交大镜像，195MB 约 1 分钟；
#    download.pytorch.org 直连会慢到不可用）
pip3 install --target $T --index-url https://mirror.sjtu.edu.cn/pytorch-wheels/cpu/ \
  "torch==2.4.0+cpu"

# 4) 用的时候
PYTHONPATH=$T python3 convert_yolov8_rknn.py ...
```

> 用 `--target` 而不是 venv：这台机器的 `python3 -m venv` 因
> `ensurepip` 缺依赖而失败。`--target` + `PYTHONPATH` 效果一样，
> 而且完全不影响系统 Python（系统里 protobuf 5.29 与 toolkit 要求的
> 4.25 冲突，`--target` 靠 PYTHONPATH 优先级让 target 目录胜出）。

## 已知约束

- 输入必须 32 的倍数（YOLOv8 有 5 次 stride=2）
- 改输入尺寸**不能**靠改 ONNX 的输入维度 —— Ultralytics 把锚点数
  硬编码进了 Concat/Reshape 的常量，改了之后 onnxruntime 加载会报
  `Concat [ShapeInferenceError]`。要 320 的模型必须拿 `.pt` 重新导出
  （`model.export(format='onnx', imgsz=320)`）
- `quantized_dtype` 合法值：`w8a8` / `w8a16` / `w16a16i` /
  `w16a16i_dfp` / `w4a16`（没有 `float16`）
