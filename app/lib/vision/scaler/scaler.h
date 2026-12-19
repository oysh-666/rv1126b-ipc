/**
 * @file    scaler.h
 * @brief   RGA 硬件缩放：全尺寸 NV12 -> 小尺寸灰度网格
 * @author  oysh
 * @date    2026-09-15
 *
 * 为什么独立成模块（而不是把 RGA 塞进 motion）：
 *
 *   ① 算法与硬件解耦：motion 只吃"一张小灰度图"，不关心它来自
 *      RGA、文件、还是测试合成数据。因此 motion 可以在宿主机上
 *      脱离硬件做单元测试（合成帧 + 断言），无需交叉编译。
 *
 *   ② RGA 可复用：人脸检测、智能分析、缩略图都要同一份小图。
 *
 *   ③ 失败可归因：RGA 的问题（格式/对齐/倍率）与算法的问题
 *      （阈值/误报）分属两个模块，排查时不会互相干扰。
 *
 * 实测硬件能力（RV1126B，rga_probe 验证）：
 *   RGA version : RGA_2_PRO
 *   scale limit : 0.0625 ~ 16      （即 1/16 ~ 16）
 *   max input   : 8192x8192
 *   1920x1080 -> 160x90（1/12）可用，实测与 CPU 参考 96.2% 一致
 *
 * ⚠️ 移动侦测现在用 320x176（1080p 按比例算得 320x180，再向下取到
 *    16 的倍数）—— SDK 算法要求宽高均为 16 的倍数，非 16 倍数部分
 *    不检测。本模块自己【没有】这个限制，320x180 也能缩，
 *    是上层 media_pipeline_setup.c 按后端要求取的尺寸。
 *
 * ★ 本模块【只依赖】librga（im2d API）与 media/frame.h（共享内核）。
 *   不认识 V4L2、帧池、编码器等任何上层概念。
 *
 * 典型用法：
 *
 *     pst_sc = scaler_create(1920, 1080, 320, 176);
 *
 *     // 消费者线程里，每帧：
 *     if (0 == scaler_run(pst_sc, pst_buf))
 *     {
 *         pu8_gray = scaler_get_gray(pst_sc);   // 320x176
 *         motion_feed(pst_motion, pu8_gray, 320, 176, pts);
 *     }
 *
 * 返回值约定（全模块统一）：
 *     0  = 成功
 *    -1  = 参数错误
 *    -2  = RGA 执行失败（硬件或参数不被支持）
 */

#ifndef SCALER_H_
#define SCALER_H_

#include "lib/media/frame/frame.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 * 1. 常量
 * ================================================================ */

/**
 * 源缓冲地址缓存条目数。
 * ★ 为什么要缓存：V4L2 采集缓冲是固定的 N 个（本项目 8 个），
 *   每帧的 p_vaddr 在其中轮转。若每次 run 都 importbuffer +
 *   releasebuffer，就多出两次 ioctl 开销。按 VA 缓存后，
 *   稳态下每帧零 import 开销。
 */
#define SCALER_HANDLE_CACHE_MAX     (8u)

/* ================================================================
 * 2. 类型定义
 * ================================================================ */

/** 缩放器句柄（不透明，完整定义在 scaler.c）*/
typedef struct scaler_t scaler_t;

/* ================================================================
 * 3. 生命周期
 * ================================================================ */

/**
 * @brief   缩放输出格式
 *
 * ★ 为什么需要两种：
 *     SCALER_FMT_GRAY —— 移动侦测用。它只关心“哪个格子变了”，
 *                        拿 Y 平面就够。缓冲按 NV12 大小分配
 *                        (w*h*3/2)，但 UV 部分是无效数据。
 *     SCALER_FMT_RGB  —— NPU 用。YOLOv8 的输入是 RGB888。
 *                        RGA 在缩放的同一趟里做色彩空间转换，
 *                        不需要额外的 CPU 转码 ——
 *                        1080p NV12 → 640x640 RGB 实测 <1ms。
 */
typedef enum
{
    SCALER_FMT_GRAY = 0,    /**< 灰度（NV12 布局，只用 Y 平面）*/
    SCALER_FMT_RGB  = 1,    /**< RGB888 紧凑排布（w*h*3 字节）*/
} scaler_fmt_t;

/**
 * @brief   创建缩放器
 * @param   u32_src_w  输入宽度（像素），须 > 0
 * @param   u32_src_h  输入高度（像素），须 > 0
 * @param   u32_dst_w  输出宽度（像素），须 > 0
 * @param   u32_dst_h  输出高度（像素），须 > 0
 * @return  成功: 句柄（须由 scaler_destroy 释放）; 失败: NULL
 * @note    非阻塞。等价于 scaler_create_ex(..., SCALER_FMT_GRAY)。
 *          ★ 创建时会做三件事，任一失败即返回 NULL：
 *            1) importbuffer 输出缓冲并校验
 *            2) imcheck_t 自检"该缩放比/格式是否被硬件支持"
 *            3) 记录 RGA 版本与缩放能力到日志（便于现场取证）
 *          ★ 不提供软退路（不做 CPU 降采样兜底）：实测 RGA 在本
 *            平台可用，加兜底只会掩盖真实故障。
 *          ★ 转移内存所有权：返回的指针由调用方负责释放。
 */
scaler_t *scaler_create(uint32_t u32_src_w, uint32_t u32_src_h,
                        uint32_t u32_dst_w, uint32_t u32_dst_h);

/**
 * @brief   创建缩放器（指定输出格式）
 * @param   en_fmt     输出格式，见 scaler_fmt_t
 * @return  成功: 句柄; 失败: NULL
 * @note    ★ RGB 输出时宽高不必是偶数（RGB888 无子采样）；
 *            但若是 4 的倍数，RGA 会走更快的通路。
 *          ★ 上采样仍不支持（理由同 scaler_create）。
 */
scaler_t *scaler_create_ex(uint32_t u32_src_w, uint32_t u32_src_h,
                           uint32_t u32_dst_w, uint32_t u32_dst_h,
                           scaler_fmt_t en_fmt);

/**
 * @brief   销毁缩放器
 * @param   pst_sc  缩放器，可为 NULL（此时直接返回）
 * @return  无
 * @note    ★ 释放所有权：本函数返回后 pst_sc 即失效。
 *          ★ 内部会 release 全部 import 过的 RGA 句柄并释放输出缓冲。
 *          ★ 前置条件：没有线程正在 scaler_run 中。
 */
void scaler_destroy(scaler_t *pst_sc);

/* ================================================================
 * 4. 执行接口
 * ================================================================ */

/**
 * @brief   执行一次缩放
 * @param   pst_sc   缩放器，不可为 NULL
 * @param   pst_buf  源帧描述，不可为 NULL
 * @return  0: 成功; -1: 参数错误; -2: RGA 执行失败
 * @note    ★ 阻塞调用（RGA 以 sync 模式提交，等硬件完成后返回）。
 *          ★ 成功后用 scaler_get_gray() 取结果。
 *          ★ 【非线程安全】：输出缓冲内部只有一份，多线程并发调用
 *            会互相覆盖。设计上只允许单个消费者线程调用。
 *          ★ 源帧必须是 NV12、且尺寸与创建时声明的一致；不一致直接
 *            返回 -1，不做隐式缩放（那是另一件事，应由调用方显式建模）。
 *          ★ 只读 p_vaddr，不碰 s32_dma_fd（RGA 走 VA 导入路径）。
 *            因此调用方无需 dup fd，也不存在 fd 所有权转移。
 */
int32_t scaler_run(scaler_t *pst_sc, const frame_buf_t *pst_buf);

/**
 * @brief   取上一次缩放得到的灰度图
 * @param   pst_sc  缩放器，不可为 NULL
 * @return  成功: 灰度缓冲首地址（尺寸 dst_w × dst_h，逐字节灰度）；
 *          失败: NULL（参数错误或尚未成功执行过）
 * @note    ★ 返回的是 RGA 输出缓冲的 Y 平面起点，不是独立副本。
 *          该指针在下一次 scaler_run() 后即失效 —— 调用方【不得】
 *          跨帧持有，必须在本帧内消费完。
 *            这也是移动侦测用 copy-out 风格的原因：降采样到自己
 *            的小缓冲，原帧立刻归还，不与编码器争槽位。
 *          ★ 输出为 NV12 布局（Y 平面 + UV 平面），但 UV 部分对
 *            移动侦测无用。只读前 dst_w × dst_h 字节即为 Y 平面。
 *            （不输出 YUV400 是为了规避 imresize 的格式转换限制，
 *              实测 UV 仅占 21600-14400=7200 字节，可忽略。）
 */
const uint8_t *scaler_get_gray(const scaler_t *pst_sc);

/**
 * @brief   取输出缓冲首地址（任意格式）
 * @param   pst_sc  缩放器，不可为 NULL
 * @return  成功: 输出缓冲首地址; 失败（未 run 过 / NULL）: NULL
 * @note    非阻塞。语义与 scaler_get_gray 相同，只是不限定灰度：
 *            GRAY 格式 → 指向 NV12 的 Y 平面
 *            RGB  格式 → 指向 RGB888 紧凑数据，共 dst_w*dst_h*3 字节，
 *                        通道顺序为 R,G,B
 *          ★ 返回的指针在下一次 scaler_run 前有效（同一块复用缓冲）。
 */
const uint8_t *scaler_get_dst(const scaler_t *pst_sc);

/**
 * @brief   读取输出宽度
 * @param   pst_sc  缩放器，可为 NULL
 * @return  输出宽度；参数错误返回 0
 * @note    非阻塞。供调用方传给 motion_feed，避免硬编码尺寸。
 */
uint32_t scaler_get_dst_width(const scaler_t *pst_sc);

/**
 * @brief   读取输出高度
 * @param   pst_sc  缩放器，可为 NULL
 * @return  输出高度；参数错误返回 0
 * @note    非阻塞。
 */
uint32_t scaler_get_dst_height(const scaler_t *pst_sc);

/**
 * @brief   读取累计执行次数与失败次数（可观测性）
 * @param   pst_sc        缩放器，不可为 NULL
 * @param   pu64_runs     输出成功次数，可为 NULL
 * @param   pu64_failures 输出失败次数，可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。用于长跑后确认 RGA 是否出现间歇性失败。
 */
int32_t scaler_get_stats(const scaler_t *pst_sc, uint64_t *pu64_runs,
                         uint64_t *pu64_failures);

#ifdef __cplusplus
}
#endif

#endif /* SCALER_H_ */
