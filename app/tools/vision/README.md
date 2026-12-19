# 移动侦测评估工具链

**2026-11-14 起，生产后端是 Rockchip 的 `libmd_share.so`**（收编在
`app/third_party/rockchip_md/`），原背景减除实现归档在
`app/archive/vision-motion-bgsub/`。

---

## 1. 为什么评估必须上板

`libmd_share.so` 的 `move_detection_init()` 内部做**硬件绑定校验**：

1. 读 `/proc/device-tree/compatible`，找 `rockchip` / `Rockchip` / `RK30board`
2. 都找不到则读 `/sys/bus/nvmem/devices/rockchip-efuse0/nvmem`
   （及 `rockchip-otp0/nvmem`），检查首 4 字节是否 `RK`
3. 两者都失败 → **返回 NULL**

| 平台 | 结果 |
|---|---|
| RV1126B 真板 | ✅ |
| x86_64 + qemu-aarch64-static | ❌ 恒失败 |

所以宿主机上无法评估生产算法。**不要伪造那两个路径去绕过校验。**

单元测试也不链接真库，而是用 `tests/unit/vision/fake_md.c` 测试替身
（只验证适配层的阈值/时序/回调逻辑，见 `run_unit_tests.sh` 的 `motion_test`）。

---

## 2. 工具清单

| 文件 | 在哪跑 | 作用 |
|---|---|---|
| `fetch_cdnet.sh` | x86 | 下载 CDnet2014 的 11 类场景 |
| `cdnet_label_gen.py` | x86 | 像素级 GT → 帧级 0/1/x 标签 |
| `prep_ds_payload.sh` | x86 | JPG 序列 → 下采样灰度 raw（板上直接用） |
| `cmp_md.c` | **板端** | 同进程跑 SDK 与适配层，喂同一块缓冲 |
| `cmp_md_score.py` | x86 | 板端 CSV + 标签 → P/R/F1/MCC |
| `cmp_md_report.py` | x86 | 生成 Excel（含全报基线、阈值/灵敏度扫描） |
| `analyze_static_target.py` | x86 | 诊断“物体停在画面里时还能不能检出”（需 numpy） |
| `probe_md.c` | 板端 | 探测 `move_detection_init` 接受哪些尺寸（诊断用） |
| `motion_test.c` | 板端 | 真实 V4L2 + RGA 跑一遍，看状态翻转与耗时 |

---

## 3. 完整流程

### 3.1 准备数据（x86）

```sh
cd app/tools/vision

# 下载数据集（可选，已有则跳过）
./fetch_cdnet.sh ~/datasets/cdnet

# 生成帧级标签（由 groundtruth 像素图算）
for d in ~/datasets/cdnet/*/*/; do
    n=$(echo "$d" | sed 's|.*/cdnet/||; s|/$||; s|/|_|g')
    python3 cdnet_label_gen.py "$d" -o "/tmp/labels/$n.labels.txt"
done

# 下采样成板端要的小灰度帧
./prep_ds_payload.sh ~/datasets/cdnet/baseline/highway /tmp/pay_highway 176 96
# → /tmp/pay_highway/frames.raw（1700 帧 27MB）+ meta.txt
```

**为什么先下采样**：直接传 NV12 整帧是 220MB，压成 176×96 灰度只要 27MB。
而且 `-sws_flags area` 等价于 RGA 的 `IM_INTERP_AVERAGE`（箱式平均），
保证板上板的输入分布与离线一致。

### 3.2 交叉编译对比工具

```sh
SDK=~/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk
CC=$SDK/buildroot/output/alientek_rv1126b/host/bin/aarch64-buildroot-linux-gnu-gcc

$CC -O2 -std=gnu11 -Wall -Wextra \
    -I~/rv1126b-ipc/app \
    -I~/rv1126b-ipc/app/third_party/rockchip_md/include \
    cmp_md.c \
    ../../lib/vision/motion/motion.c \
    ../../lib/log/cam_log.c \
    -L~/rv1126b-ipc/app/third_party/rockchip_md/lib -lmd_share \
    -lpthread -o /tmp/cmp_md
```

### 3.3 板上跑

```sh
A="adb -s 192.168.0.159:5555"
$A shell 'mkdir -p /userdata/mdtest/data'
$A push /tmp/cmp_md /userdata/mdtest/
$A push ~/rv1126b-ipc/app/third_party/rockchip_md/lib/libmd_share.so /userdata/mdtest/
$A push /tmp/pay_highway/frames.raw /userdata/mdtest/data/highway.raw

$A shell 'cd /userdata/mdtest && LD_LIBRARY_PATH=. \
    ./cmp_md --ds-in -i data/highway.raw -w 320 -H 240 \
             --ds 176x96 --our-ratio 80 --out out/highway.csv'
```

`--ds-in` 表示输入已经是下采样灰度帧（跳过解码与下采样）。
stderr 会打印两套算法的 ms/frame。

### 3.4 算指标 + 出报告（x86）

```sh
python3 cmp_md_score.py --csv-dir /tmp/cmp_out --label-dir /tmp/labels
python3 cmp_md_report.py --csv-dir /tmp/cmp_out --label-dir /tmp/labels \
        --xlsx ~/report.xlsx
```

---

## 4. 踩过的坑（每条都真实付过代价）

### 4.1 尺寸必须是 16 的倍数

SDK 只检测按 16 对齐的块，**非 16 倍数的部分（最右列 / 最下行）不检测**。

- 我们板上的配置是 320×176（1080p 按比例算得 320×180，再向下取整）
- 做对比时必须给 SDK 侧 176×96，而不是 160×90 ——
  否则是在用"它少干活"来证明"它不行"

`motion_create()` 对非 16 倍数直接返回 NULL，不会静默丢边缘。

### 4.2 CDnet 帧级 F1 会被"全报"刷分

多数序列正样本占绝对多数（turnpike 701 正 0 负、PTZ 1501 正 0 负），
"每帧都判有移动"就能拿高分：

| 序列 | 全报基线 F1 |
|---|---|
| shadow/busStation | 0.956 |
| thermal/corridor | 0.927 |
| nightVideos、PTZ | 1.000 |

实测 SDK 灵敏度 = 99 时 shadow F1 = **0.956**、thermal = **0.927** ——
与全报基线**一分不差**，说明那时它已退化成全报。

⇒ 报告里每行都并列"全报基线"；`可评估=否` 的序列（负样本 < 20）
不标胜负色。MCC 对类别不均衡不敏感，是这份数据里最可信的单一指标。

### 4.3 temporalROI 之前不能算指标

CDnet 部分序列有 `temporalROI.txt`，其之前的帧 GT **全白**（官方表示
"尚未开始评估"）。若计入，检出率会被稀释到接近 0，看起来像算法失效。
`cdnet_label_gen.py` 对这些帧输出 `x`，评分时跳过。

### 4.4 `find` 要跟符号链接

数据集目录用 symlink 挂载时，`find` 不加 `-L` 会漏掉整个序列，
报错却是"没找到序列"。

---

## 5. 实测结论

9 个 CDnet 序列，同 0.8% 面积门限，176×96：

| 序列 | 负样本 | 背景减除 F1 | SDK 后端 F1 |
|---|---|---|---|
| shadow/busStation | 80 | 0.740 | **0.954** |
| thermal/corridor | 664 | 0.571 | **0.721** |
| PTZ/twoPositionPTZCam | 0 | 0.722 | **0.871** |
| intermittent/sofa | 5 | 0.752 | **0.802** |
| baseline/highway | 1 | 0.955 | **1.000** |
| cameraJitter/traffic | 137 | 0.886 | **0.889** |
| dynamicBackground/canoe | 145 | 0.772 | 0.772 |
| lowFramerate/turnpike | 0 | 1.000 | 1.000 |
| nightVideos/fluidHighway | 0 | 0.902 | **0.999** |
| **微平均** | | **0.757** | **0.853** |

**耗时**（RV1126B 单核）：适配层 0.133 ms/帧，裸 SDK 0.126 ms/帧 ——
适配层开销 0.007 ms，33ms 帧预算的 0.02%。

---

## 5.1 ⚠️ 两者都检不出“停在画面里的物体”

这是帧差类方法的**共同本质**，不是参数问题。用
`analyze_static_target.py` 可以复现：

```sh
python3 analyze_static_target.py \
    --raw /tmp/pay_intermittentObjectMotion_sofa/frames.raw --w 176 --h 96 \
    --csv /tmp/cmp_out2/pay_intermittentObjectMotion_sofa.csv \
    --label /tmp/zoo80/intermittentObjectMotion_sofa.labels.txt
```

`intermittentObjectMotion/sofa`（专门测物体间歇停止），按帧间平均绝对
差分桶，只看 GT=1 的帧（官方把“停止的物体”也算前景）：

| 帧间差 | 帧数 | 本项目 | 裸 SDK |
|---|---|---|---|
| **< 0.8**（画面基本静止） | 911 | **19.8%** | **17.3%** |
| 0.8~1.5 | 635 | 98.9% | 100.0% |
| 1.5~3.0 | 649 | 100% | 100% |
| > 3.0 | 51 | 100% | 100% |

其他序列同规律：`shadow/busStation` 在 0.8~1.5 段两边 92.7% / 87.8%；
`thermal/corridor` 两边都是 42.9%。

**只要画面有一点变化，两者都满检出；画面一停，两者一起崩。**

### 一个曾经的错误归因（已修正）

SDK 导出了 `still_judgment_one_ref` / `still_judgment_two_ref` /
`still_value_set` 等符号，一度被推测为“静态目标处理”。**不成立：**

1. 反汇编显示它在 `move_detection()` 内部**输出区域之前**调用
   （`average_filter` → `rectangle_select` → `info_position_out`）
2. 若它是“检测静止目标”，低运动段检出率该上升；实测 SDK 反而更低
   （sofa 17.3% vs 本项目 19.8%）

⇒ 它的语义是**抑制静止区域的误报**，不是检测静止目标。

### 那要报“有人进来但站着不动”怎么办

必须接 **NPU 目标检测**（RV1126B 有 2 TOPS，SDK 带 rknpu2 +
rknn-toolkit2），做“人形检测”并与移动侦测并联：

- 移动侦测：低功耗常开，负责“有变化就唤醒”
- NPU 检测：被唤醒后周期性跑一遍，负责“确认是不是人、在不在”

帧差/背景减除**调参救不了**这个局限。

---

## 6. 历史

旧背景减除算法的离线评估工具（`motion_eval` / `run_cdnet_eval.sh` /
`make_report.py`）已随算法一起归档到
`app/archive/vision-motion-bgsub/tools/`，不再参与本项目构建。

---

## 7. NPU 目标检测（YOLOv8）

移动侦测检不出"停在画面里的物体"（见 §5.1），要解决必须接 NPU。
这条链路的工具链在同目录，运行时在 `third_party/rockchip_rknn/`。

### 7.1 工具

| 文件 | 在哪跑 | 作用 |
|---|---|---|
| `split_yolov8_output.py` | x86 | 把单输出拆成 bbox/cls（**必须做**，见下） |
| `convert_yolov8_rknn.py` | x86 | ONNX → RKNN int8（会拒绝未拆分的模型） |
| `resize_onnx_input.py` | x86 | 改输入尺寸（对 YOLOv8 实际不可用，见文件头） |
| `verify_rknn_precision.py` | x86 | ONNX vs RKNN 逐通道比对 + 解码比框 |
| `rknn_bench.c` | **板端** | 实测推理耗时，`--input` 喂真实图，`--dump` 落盘比对 |

### 7.2 完整流程

```sh
T=~/rknn-py   # 见 third_party/rockchip_rknn/README.md 的环境搭建

# ① 拆输出 —— 不做这步会得到 cls 全零的坏模型（不报错！）
PYTHONPATH=$T python3 split_yolov8_output.py best.onnx \
    -o best_split.onnx --ncls 5

# ② 转换（校准集用 CDnet 各序列的帧，覆盖 11 类场景）
PYTHONPATH=$T python3 convert_yolov8_rknn.py best_split.onnx \
    -o best.rknn --calib /tmp/rknn_calib/all_calib.txt --target rv1126b

# ③ 板端测速
$A push best.rknn /userdata/npu/
$A shell 'cd /userdata/npu && LD_LIBRARY_PATH=/userdata/lib \
    ./rknn_bench best.rknn --iters 200'

# ④ 精度验证（四步）
PYTHONPATH=$T python3 verify_rknn_precision.py prep \
    --image frame.jpg --out /tmp/in.bin
PYTHONPATH=$T python3 verify_rknn_precision.py onnx \
    --onnx best_split.onnx --input /tmp/in.bin --out /tmp/onnx_out.bin
$A shell 'cd /userdata/npu && LD_LIBRARY_PATH=/userdata/lib \
    ./rknn_bench best.rknn --input in.bin --dump /tmp/rknn_out.bin --iters 1'
PYTHONPATH=$T python3 verify_rknn_precision.py compare \
    --onnx-out /tmp/onnx_out.bin --rknn-out /tmp/rknn_out.bin --ncls 5
```

### 7.3 ★★ 最关键的一条：输出必须拆

YOLOv8 单输出 `[1, 4+ncls, 8400]` 里，bbox 是 0~640 的像素、
cls 是 0~1 的概率。RKNN 每个张量只给一个 int8 scale，
于是 scale 被 bbox 拉到 2.693，cls 全部舍入成 0：

| 通道 | ONNX | RKNN int8（未拆分） | 余弦 |
|---|---|---|---|
| bbox | [2.8, 637.0] | [2.7, 643.6] | 0.9996 ✅ |
| cls | [0, **0.911**] | [0, **0.000**] | **0** ❌ |

解码后 ONNX 3 个框，RKNN **0 个**。**全程不报错**。

拆开后 cls 的 scale 变成 0.0038，两边都检出 3 个框、类别一致、
坐标差几像素、置信度 0.911→0.908。

### 7.4 实测数据（YOLOv8n 5 类 640×640）

```
模型  : 11.7 MB ONNX → 4.58 MB RKNN
推理  : npu_run 22.78 ms / full 24.01 ms / 41.6 fps
NPU   : 负载 81%
精度  : bbox 余弦 0.9996, cls 余弦 0.9938
```

### 7.5 320×320 需要 .pt

Ultralytics 把锚点数硬编码进了 Concat/Reshape 常量，
改 ONNX 输入维度后 onnxruntime 加载会报
`Concat [ShapeInferenceError]`，所以 `resize_onnx_input.py` 对
YOLOv8 用不了（脚本末尾加了真实推理验证，会明确拒绝而不是假装成功）。
要 320 的模型必须重新导出：

```python
from ultralytics import YOLO
YOLO("best.pt").export(format="onnx", imgsz=320)
```

---

## 8. 运行时：两级架构（已接入 media_pipeline）

§7 只解决了"模型能不能跑"。真正上线还要解决**什么时候跑** ——
640×640 int8 单帧 23ms，常开会让 NPU 长期占 81%。

### 8.1 结构

```
采集帧 ─┬─ 主编码 → RTSP/录像
        ├─ 子编码 → WebRTC
        └─ motion 线程（5fps，每 6 帧取 1）
              ├─ RGA 1920x1080 → 320x176 灰度 → motion_feed  (~0.13ms)
              └─ 若 armed：RGA 1066x600 RGB → letterbox 640x640 → npu_feed (~23ms)
```

NPU 推理**跑在 motion 线程里**，不单独起线程。理由：

- 时机天然对齐 —— motion 判出变化的那一帧正是 NPU 该看的帧
- fanout 的 sink 上限是 4，main + sub + motion 已占 3，没有余量
- 否则要多一个 1080p 帧池（2 槽 ≈ 6MB）

### 8.2 armed 语义（被真实数据改写过一次）

`npu_detector_notify_motion(state)` 每调用一次就把配额重置为 30 帧。

**最初的实现有 bug**：只在配额耗尽后才重新 arm，理由是"怕画面一直在动
导致 NPU 常开"。但 motion 的回调**只在状态翻转那一刻触发一次** ——
于是在板上观察到：一次运动事件让 NPU 跑 6 秒后停摆，
**人还在镜头前持续走动也不续**。那不是省电，是漏检。

现在的取舍：

| 画面状态 | 行为 |
|---|---|
| 在动 | 每帧续期 → NPU 跟到底 |
| 静止 | 不续期 → 30 帧尾巴跑完就睡 |
| 由动转静 | 保留 30 帧尾巴，覆盖"走进画面后停下"的过渡窗口 |

### 8.3 letterbox 不能省

源画面 1920×1080（16:9），模型输入 640×640（1:1）。
直接拉伸会把目标**横向压扁 1.78 倍**，而 YOLOv8 训练时喂的是等比缩放 +
灰边填充。硬拉伸的现象是"能检出但置信度偏低、框偏移"，
很容易被误判成模型本身不行。

正确流程：RGA 等比缩放到 640×360 → CPU 贴到 640×640 灰底（填充 114，
Ultralytics 的标准值）的行 140~500。

### 8.4 实测（RV1126B，1080p 输入，5fps 侦测）

| 模式 | NPU 负载 | 推理帧比 | 单帧耗时 |
|---|---|---|---|
| 常开（评估模型用） | **81%** | 1510/1510 | 23.9 ms |
| 两级（生产默认） | **9%** | 207/214（仅 armed 期） | 24.1 ms |

典型日志（画面有变化但没人 → 第二级过滤掉误报）：

```
motion: TRIGGER moved=2048/56320 (3.63%)
npu: OBJECT pts=... boxes=1 best=0.628
npu:   box[0] cls=0 conf=0.628 xyxy=(374,249,640,489)
npu: frames=207/214(motion) armed=29 state=1 boxes=0
                             ↑ 持续续期   ↑ NPU 说"没有目标"
```

### 8.5 不区分类别

模型是 5 类的，但判据是 `u32_count > 0` —— **任何类别的检出都算数**。

按类别过滤会引入一个静默失效的前提："类别索引 i 必须是我以为的那个"。
这个前提一旦错了，表现是"模型检到了却永远被过滤掉"，日志上看不出异常。
两级架构的第一级已经把"完全没变化"挡掉了，所以不做类别过滤。

类别索引仍随结果返回（`npu_box_t::s32_class`），需要时再筛。

### 8.6 部署与固件

模型有**两级查找**，见 `src/media/media_config.h`：

```
① /userdata/npu/best.rknn        现场覆盖（ext4 可写，adb push 即生效）
② /usr/share/cam/npu/best.rknn   固件内置（squashfs 只读，烧完就有）
```

- 固件内置：保证设备开箱可用，且模型不会被误改
- /userdata 覆盖：重训模型后不必重新烧固件

库（`librknnrt.so` / `libmd_share.so`）同理：固件装进 `/usr/lib`，
部署脚本另推一份到 `/userdata/lib`（在 rpath 里，优先于 rootfs）。

```sh
# 只更新模型（不刷机）
adb push app/models/best.rknn /userdata/npu/best.rknn
killall media_main; killall cam_mgr; /etc/init.d/cam_app start
```

⚠️ 模型必须是**双输出**的（见 §7.3）。单输出模型会让 cls 全量化成 0，
表现为"0 个框、无任何报错"。
