# `app/models`

## `best.rknn`

> 当前公开仓库**不包含**模型文件（`.gitignore` 已忽略 `app/models/*.rknn`）。
> 启用 NPU 目标检测前，请按下面方式自行生成并放到本目录。

- 用途：RV1126B NPU 目标检测模型（YOLOv8n 5 类，640×640，双输出 `bbox` / `cls`）。
- 读取路径：`/userdata/npu/best.rknn`（现场覆盖）→ `/usr/share/cam/npu/best.rknn`（固件内置）。
- 生成方式：见 [`app/third_party/rockchip_rknn/README.md`](../third_party/rockchip_rknn/README.md)
  和 `app/tools/vision/` 下的 `split_yolov8_output.py`、`convert_yolov8_rknn.py`。
- `cam-app.bb` 会把本文件打进固件；缺失时构建会报错。只更新模型时可用
  `adb push best.rknn /userdata/npu/best.rknn`，不必重刷固件。

## 许可证

本模型由 YOLOv8 工作流转换而来；如使用 Ultralytics 的工具链，模型分发可能涉及
AGPL 等许可证要求。公开仓库不包含该模型；如自行生成/分发，请确认相应许可证要求。
