/**
 * @file    move_detection.h
 * @brief   Rockchip 官方移动侦测算法（libmd_share.so）接口
 *
 * ================================================================
 * 来源与归属
 * ================================================================
 * 本文件取自 RV1126B SDK：
 *   external/common_algorithm/video/move_detect/include/move_detection.h
 *
 * ★ 改动只有两点，**不涉及 ABI**：
 *   ① 原文件注释是 GBK 编码，在 UTF-8 工程里是乱码 —— 转为 UTF-8，
 *      并按官方 doc/运动侦测代码说明.docx 补全语义说明
 *   ② 加 include guard（原名只有一个下划线开头的宏，属于保留标识符）
 *   ⇒ 所有 struct 的字段顺序、类型、函数签名与 SDK 完全一致。
 *     改动任何一个都会让 .so 里的偏移量对不上，表现为
 *     "能编译、能跑，但结果全错"。
 *
 * ================================================================
 * ⚠️ 这个库有硬件绑定校验（不是普通 .so）
 * ================================================================
 * move_detection_init() 内部会：
 *   ① 读 /proc/device-tree/compatible，找 "rockchip" / "Rockchip" /
 *      "RK30board"
 *   ② 都找不到则读 /sys/bus/nvmem/devices/rockchip-efuse0/nvmem
 *      （及 rockchip-otp0/nvmem），检查首 4 字节是否 "RK"
 *   ③ 两者都失败 → 直接返回 NULL
 *
 * ⇒ 在 x86 开发机上（含 qemu-aarch64）**永远返回 NULL**。
 *   所以本项目的单元测试用 tests/unit/vision/fake_md.c 这个测试替身，
 *   而不是真的链接本库。
 *
 * ================================================================
 * 调用约定（踩过的坑，逐条记）
 * ================================================================
 * · 下采样图的宽和高都必须是 **16 的整数倍**。非 16 倍数的部分
 *   （最右列 / 最下行）官方明确说明"不检测" —— 传 160x90 会白丢
 *   最下面 10 行，看起来像算法对画面底部失效。
 * · 每帧调用 move_detection() 前，info_list 必须 memset 清 0，
 *   且 ROI_INFO.is_move 也要清 0。不清会读到上一帧的残留。
 * · move_detection() 返回 void，失败是**静默**的（无返回值、无 errno）。
 *   唯一间接判断是"一帧都解析不出区域"。
 * · INFO_LIST 里的坐标是【原始图】坐标系。若 init 时 src 尺寸与 ds
 *   尺寸相同，两者重合，坐标可直接当 ds 坐标用。
 * · 首帧只建立参考帧，不产出结果。
 * · ROI 目前只支持 1 个区域。
 * · 没有时间滤波（没有"连续 N 帧"逻辑），也没有比例阈值 ——
 *   这两层需要调用方自己加（本项目的 motion.c 就补了这两层）。
 */

#ifndef THIRD_PARTY_ROCKCHIP_MD_MOVE_DETECTION_H_
#define THIRD_PARTY_ROCKCHIP_MD_MOVE_DETECTION_H_

#ifdef __cplusplus
extern "C"
{
#endif

/**
 * @brief 单个移动区域的包围盒
 * @note  有效项在数组里【连续排列在前】，遇到 flag==0 即可停止遍历。
 *        这是官方 demo 的遍历方式（不是逐项判断 flag）。
 */
typedef struct
{
    unsigned short flag;            /**< 1=本项有效; 0=无效（数组结束）*/
    unsigned short up_left[2];      /**< 左上角，[0]=y 坐标，[1]=x 坐标 */
    unsigned short down_right[2];   /**< 右下角，[0]=y 坐标，[1]=x 坐标 */
} INFO_LIST;

/**
 * @brief 感兴趣区域（ROI）
 * @note  目前官方只支持 1 个 ROI。is_move 是**输入输出**参数，
 *        每次调用前必须由调用方清 0。
 */
typedef struct
{
    unsigned short flag;            /**< 1=本 ROI 有效 */
    unsigned short is_move;         /**< 运动标志（调用前清 0）*/
    unsigned short up_left[2];      /**< 左上角，[0]=y，[1]=x */
    unsigned short down_right[2];   /**< 右下角，[0]=y，[1]=x */
} ROI_INFO;

/** 算法上下文（不透明，完整定义在 .so 内部）*/
struct md_ctx;

/**
 * @brief 可调参数
 * @note  官方未公开各字段取值范围，本项目只使用 pix_threshold，其余保持 0。
 */
typedef struct
{
    int still_threshold0;
    int still_threshold1;
    int pix_threshold;
    int reserved[32];
} MD_PARAMS;

/**
 * @brief 初始化移动侦测上下文
 * @param width          原始图宽（用于把输出坐标映射回原图）
 * @param height         原始图高
 * @param width_ds       下采样图宽，**必须是 16 的倍数**
 * @param height_ds      下采样图高，**必须是 16 的倍数**
 * @param is_single_ref  1=单参考帧（内存约 450KB，640x360 下约 3ms）
 *                       0=多参考帧（内存约 1125KB，约 3~4ms）
 *                       ★ 多参考帧对"静止后重新运动"的目标更敏感，
 *                         且官方文档称可中途切到单参考帧但切不回来。
 * @return 成功返回上下文；失败返回 NULL（含硬件校验未通过）
 */
struct md_ctx *move_detection_init(int width, int height, int width_ds,
                                   int height_ds, int is_single_ref);

/**
 * @brief 设置算法参数
 * @return 0 成功；负值失败（具体语义官方未公开）
 */
int move_detection_set_params(struct md_ctx *ctx, MD_PARAMS param);

/**
 * @brief 释放上下文
 * @note  ctx 可为 NULL（幂等）
 */
void move_detection_deinit(struct md_ctx *ctx);

/**
 * @brief 送入一帧下采样灰度图并检测
 * @param ctx                 上下文
 * @param downscale_frame_y   下采样灰度图首地址（紧凑排布，无 padding）
 * @param p_roi_in            ROI，可为 NULL 表示全图
 * @param info_list           输出区域数组，调用前必须 memset 清 0
 * @note  返回 void —— 失败静默。首帧只建参考帧。
 */
void move_detection(struct md_ctx *ctx, void *downscale_frame_y,
                    ROI_INFO *p_roi_in, INFO_LIST *info_list);

/**
 * @brief 设置灵敏度
 * @param value 0~99。越大越敏感（99 时几乎退化为"每帧都报"，实测证实）
 * @return 0 成功；负值失败
 */
int move_detection_set_sensitivity(struct md_ctx *ctx, int value);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* THIRD_PARTY_ROCKCHIP_MD_MOVE_DETECTION_H_ */
