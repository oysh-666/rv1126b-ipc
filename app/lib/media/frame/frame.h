/**
 * @file    frame.h
 * @brief   媒体层通用帧描述（共享词汇）
 * @author  oysh
 * @date    2026-09-14
 *
 * 为什么单独一个头文件：
 *
 *   HAL（v4l2）与 media（帧池/总线）都需要描述"一帧"。若把该结构放在
 *   任何一侧，另一侧就得反向依赖 —— 形成编译期环。放在这里双方都向下
 *   依赖它，无环。这类文件在领域建模里叫 shared kernel（共享内核）：
 *   改动它等于同时改两侧接口，所以【保持极简、只放数据，不放函数】。
 *
 * 设计取舍：
 *   - 不叫 v4l2_xxx：媒体层不该出现 V4L2 词汇。fourcc 是跨平台通用
 *     约定（MPP / FFmpeg / RTSP 都用），故可直接作为字段。
 *   - 零拷贝句柄与 CPU 映射【并列存在】，不互相替代：
 *       s32_dma_fd → 给【别的驱动】用：MPP 编码器 mpp_buffer_import
 *       p_vaddr    → 给【CPU】用：RGA 的 VA 导入、调试 dump
 *     两者是同一块 DMA 内存的两个句柄（EXPBUF 与 mmap 取同一 offset），
 *     不是"新方案取代旧方案"的关系。走 dma-buf 省掉的是 memcpy，不是 mmap。
 *   - 用 int32_t 而非 unsigned 表达 fd：-1 是"无"的惯用值，
 *     无符号会让 -1 变成 0xFFFFFFFF，比较写起来别扭。
 */

#ifndef MEDIA_FRAME_H_
#define MEDIA_FRAME_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/**
 * @brief   一帧缓冲的裸描述（不含所有权信息）
 * @note    ★ 本结构体只描述"内存长什么样、能不能 DMA"，
 *          "归谁所有、引用计几"由持有它的容器（如帧池）负责。
 *          ★ 所有字段均为【拷贝语义】：结构体可自由复制，
 *          但 s32_dma_fd 是句柄，复制结构体不等于复制引用计数。
 */
typedef struct
{
    int32_t     s32_dma_fd;     /**< 零拷贝句柄（dma-buf fd）；-1 表示无。
                                     ★ 所有权属提供者，使用者不可 close。
                                     ★ 给【别的驱动】用（MPP import）。*/
    const void *p_vaddr;        /**< CPU 映射地址（与 s32_dma_fd 同一块内存）；
                                     NULL 表示未建立映射。
                                     ★ 【生产路径也需要】：RGA scaler 走 VA
                                       导入（见 lib/vision/scaler/scaler.c），
                                       缺了它运动侦测直接 -1；调试 dump 也用它。
                                     ⚠️ 但不要用它 memcpy 整帧数据 ——
                                       那会把 dma-buf 省下的带宽又赔回去。*/
    uint32_t    u32_size;       /**< 本帧【有效】字节数（如 plane.bytesused）*/
    uint32_t    u32_capacity;   /**< 映射总长度（可能大于 u32_size）*/
    uint32_t    u32_fourcc;     /**< 像素格式四字符码，如 V4L2_PIX_FMT_NV12 */
    uint32_t    u32_width;      /**< 宽（像素）*/
    uint32_t    u32_height;     /**< 高（像素）*/
    uint32_t    u32_stride;     /**< 每行字节数（可能含对齐填充）*/
} frame_buf_t;

#ifdef __cplusplus
}
#endif

#endif /* MEDIA_FRAME_H_ */
