# Rockchip 移动侦测（libmd_share.so）

Rockchip 官方移动侦测算法，从 RV1126B SDK 收编进本仓库，**不再依赖外部 SDK 路径**。

## 目录内容

```
include/move_detection.h    ← 接口（已转 UTF-8 并补全语义说明，ABI 与 SDK 一致）
lib/libmd_share.so          ← aarch64 运行时库（19,648 字节，只依赖 libc）
LICENSE                     ← Rockchip BSD 风格许可（来自 common_algorithm/LICENSE）
```

## 来源

```
SDK 路径: external/common_algorithm/video/move_detect/
  include/move_detection.h
  lib64/libmd_share.so     ← 取的是 lib64（aarch64），不是 lib/（32 位 ARM）
  doc/doc/运动侦测代码说明.docx
```

## ABI 校验（改头文件前必读）

`include/move_detection.h` 的结构体布局与 SDK 原版**逐字节一致**，
已验证：

```
sizeof(INFO_LIST)=10  flag@0 up_left@2  down_right@6
sizeof(ROI_INFO)=12   flag@0 is_move@2  up_left@4 down_right@8
sizeof(MD_PARAMS)=140 pix_threshold@8
```

改动任何一个字段都会让 `.so` 里的偏移量对不上，表现为
**能编译、能跑、结果全错**（不崩溃、不报错）。

## ⚠️ 硬件绑定校验

`move_detection_init()` 内部会校验运行平台：

1. 读 `/proc/device-tree/compatible`，找 `rockchip` / `Rockchip` / `RK30board`
2. 都找不到则读 `/sys/bus/nvmem/devices/rockchip-efuse0/nvmem`
   （及 `rockchip-otp0/nvmem`），检查首 4 字节是否 `RK`
3. 两者都失败 → **返回 NULL**

实测确认（反汇编 `move_detection_init` @ 0x12e0）：

| 平台 | 结果 |
|---|---|
| RV1126B 真板（`rockchip,rv1126b-evb4-v10`） | ✅ 成功 |
| x86_64 + qemu-aarch64-static | ❌ 恒失败（两个路径都不存在） |

⇒ **单元测试不能链接这个库**，用 `app/tests/unit/vision/fake_md.c` 测试替身。
⇒ 不要在开发机上"伪造"这两个路径去绕过校验，那是绕过厂商保护机制。

## 部署

`app/Makefile` 的 `push` 目标会把库推到 `/userdata/lib/`：

```makefile
push: $(TARGET) $(MD_LIB)
	$(ADB) push $(MD_LIB) /userdata/lib/libmd_share.so
```

可执行文件的 RPATH 是 `$ORIGIN/lib:/userdata/lib:/usr/lib`，
`media_main` 位于 `/userdata/media_main`，故 `$ORIGIN/lib` = `/userdata/lib`
⇒ **不需要** 把 `/userdata/lib` 写进 `LD_LIBRARY_PATH`。

> 为什么放 `/userdata/lib` 而不是 `/usr/lib`：
> rootfs 是只读 squashfs（`/dev/root on / type squashfs (ro,...)`），装不进去。

## 已知约束

- 下采样宽高**必须是 16 的倍数**，非 16 倍数部分不检测
- 每帧调用前 `info_list` 和 `ROI_INFO.is_move` 必须清 0
- `move_detection()` 返回 `void`，失败**静默**
- 首帧只建参考帧
- ROI 只支持 1 个区域
- 灵敏度 0~99（表长 100 项，越界是读穿）
- **没有**面积阈值、**没有**时间滤波 —— 这两层由 `lib/vision/motion/motion.c` 补

## 实测性能（RV1126B 板端）

| 下采样尺寸 | 耗时 |
|---|---|
| 176x96 | 0.130 ms/帧 |
| 320x176 | 0.126 ms/帧 |

均为单核 CPU，33ms 帧预算的 0.4% 以内。

## 检出效果

9 个 CDnet 序列，与归档的背景减除实现对比（同 0.8% 面积门限）：

- 微平均 F1：**0.757 → 0.853**
- 最大改善：shadow/busStation 0.740 → 0.954，thermal 0.571 → 0.721
- 夜间高速 0.902 → 0.999（时间滤波压掉了 SDK 的持续误报）

完整数据见 `app/archive/vision-motion-bgsub/README.md`。
