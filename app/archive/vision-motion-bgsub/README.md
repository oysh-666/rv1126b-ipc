# 归档：背景减除版移动侦测（已被 SDK 版本取代）

**归档日期**：2026-11-14

## 为什么归档

原 `app/lib/vision/motion/motion.c` 是自己写的**背景减除**算法：
逐格与 running-average 背景模型差分，移动格占比超阈值即判定有移动。

在 CDnet 数据集上用同一批数据、同一个 0.8% 面积门限，与 Rockchip 官方
`libmd_share.so` 做同进程对比，结果是 **SDK 赢 6 输 1 平 2**：

| 序列 | 负样本 | 背景减除 F1 | SDK F1 |
|---|---|---|---|
| shadow/busStation | 80 | 0.740 | **0.940** |
| thermal/corridor | 664 | 0.571 | **0.721** |
| PTZ/twoPositionPTZCam | 0 | 0.722 | **0.869** |
| intermittentObjectMotion/sofa | 5 | 0.752 | **0.798** |
| baseline/highway | 1 | 0.955 | **1.000** |
| cameraJitter/traffic | 137 | 0.886 | **0.892** |
| dynamicBackground/canoe | 145 | 0.772 | 0.772 |
| lowFramerate/turnpike | 0 | 1.000 | 1.000 |
| nightVideos/fluidHighway | 0 | **0.902** | 0.799 |

## 根本差距在哪

不是参数问题，是空域检测的精细程度：背景减除是逐像素与 running-average
背景比，SDK 是分块判决 + 多参考帧 + 矩形合并，所以误报更少。
shadow/busStation 上误报与漏报合计使 F1 从 0.740 升到 0.940。

### ⚠️ 一处曾经的错误归因（2026-11-14 修正）

最初看到 SDK 导出了 `still_judgment_one_ref` / `still_judgment_two_ref` /
`still_value_set` / `still_out_pic_left` 这些符号，就推测它“有专门的静态
目标处理”，并把 shadow 上的改善归因于此。**这个结论不成立。**

反汇编 + 实测双重否定：

1. `still_judgment_*` 在 `move_detection()` 内部【输出区域之前】被调用
   （0x2bf4 → 0x2be4 分支 → `average_filter` → `rectangle_select` →
   `info_position_out`），配合 `still_threshold0/1` 参数
2. 若它真能“检测静止目标”，低运动段的检出率应当上升；实测反而是
   SDK 更保守（见下表）

⇒ 它的语义是**抑制静止区域的误报**（判定某块已静止就不再输出），
  而不是检测静止目标。

### 实测：两边都检不出“停在画面里的物体”

`intermittentObjectMotion/sofa`（专门测物体间歇停止），按帧间平均绝对差
分桶，只看 GT=1 的帧：

| 帧间差 | 帧数 | 背景减除 | SDK |
|---|---|---|---|
| **< 0.8**（画面基本静止） | 911 | **19.8%** | **17.3%** |
| 0.8~1.5 | 635 | 98.9% | 100.0% |
| 1.5~3.0 | 649 | 100% | 100% |
| > 3.0 | 51 | 100% | 100% |

其他序列同规律：

| 序列 | 帧间差 0.8~1.5 段 | 背景减除 | SDK |
|---|---|---|---|
| shadow/busStation | n=657 | 92.7% | 87.8% |
| thermal/corridor | n=3212 | 42.9% | 42.9% |

**只要画面有一点点变化，两者都是满检出；画面一停，两者一起崩。**

⇒ 帧差 / 背景减除这类方法**没有任何“记住这里有个物体”的能力**。
   要报“有人进来了但一直没动”，必须接 NPU 目标检测，不是调参能解决的。

## 这套代码现在还有用吗

**只作为参考实现保留，不参与编译。** 它有两个独特价值：

1. **零外部依赖、纯 C**，可以在 x86 上跑单元测试 ——
   而 SDK 库有硬件绑定校验，x86 上 `move_detection_init()` 恒返回 NULL
2. 它保留了我们自己的**时间滤波状态机**（need_frames / idle_frames）
   的原始出处 —— 这套状态机已经被移植进新的 `motion.c`，
   因为 SDK 本身**没有**时间滤波

## 如果要恢复到这套实现

```sh
cp app/archive/vision-motion-bgsub/motion_bgsub.c app/lib/vision/motion/motion.c
cp app/archive/vision-motion-bgsub/motion_bgsub.h app/lib/vision/motion/motion.h
# 然后从 app/Makefile 去掉 -lmd_share
```

注意：恢复后要同时改回 `media_pipeline_setup.c` 里的尺寸计算
（原实现没有 16 倍数要求）。

## 完整对比数据

- 工具：`app/tools/vision/cmp_md.c`（同进程跑两套算法，喂同一块缓冲）
- 报告：`~/sdk_vs_ours_report.xlsx`
  （汇总 / SDK面积阈值扫描 / SDK灵敏度扫描 / 逐帧明细）
- 结论解析：`app/tools/vision/README.md`
