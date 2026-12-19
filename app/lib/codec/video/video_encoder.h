/**
 * @file    video_encoder.h
 * @brief   视频硬件编码（H.264 / H.265，MPP）
 * @author  oysh
 * @date    2026-09-15
 *
 * ★ 命名约定（与 audio_encoder 严格区分）：
 *
 *   本模块处理【视频】：分辨率 / 帧率 / 码率 / GOP / 关键帧
 *   兄弟模块处理【音频】：采样率 / 位宽 / 声道   见 audio/video_encoder.h
 *
 *   两者前缀不同（video_encoder_ / audio_encoder_）、句柄类型不同、
 *   配置结构不同。理由是它们【概念上没有任何交集】：
 *   强行合成一个 encoder_t 会得到一个塞满互不相干字段的结构体，
 *   且谁都说不清某个字段对另一路是否有意义。
 *
 * 依赖（已查证，非猜测）：
 *   librockchip_mpp --ioctl(MPP_IOC_CFG_V1)--> /dev/mpp_service
 *   内核 drivers/video/rockchip/mpp/mpp_service.c -> mpp_rkvenc / mpp_vepu1
 *
 * ★ 为什么用 MPP 而不是"更底层"的接口：
 *   - Rockchip 编码器【不走 V4L2 M2M】（drivers/media/platform/rockchip/
 *     下无编码器驱动），V4L2 路径不存在
 *   - 直连 /dev/mpp_service 需自己拼变长消息协议（mpp_msg_v1 +
 *     变长 mpp_request[]，见 mpp_common.c 的 mpp_collect_msgs），
 *     相当于重写半个 MPP
 *   => MPP 就是这一层的 HAL，与 librga / rkaiq 同级
 *
 * ★ 零拷贝（本模块的核心价值）：
 *   输入走 frame_buf_t.s32_dma_fd，用 mpp_buffer_import 直接交给编码器，
 *   全程不 memcpy。对比旧实现（mpp_buffer_get + memcpy 3.1MB/帧）：
 *     1080p30 → 省下 93 MB/s 的内存带宽与 CPU
 *   实测（rga_probe/mpp_probe 验证）：
 *     - import 后 mpp_buffer_get_fd() 返回同一个 fd
 *     - mpp_buffer_put() 【不会】close 掉传入的 dma_fd，采集层安全
 *     - info.size 应填 dma-buf 总长（3133440），不是单帧有效字节（3110400）
 *
 * 典型用法（接到帧池）：
 *
 *     pst_enc = video_encoder_create(&st_cfg);
 *     video_encoder_set_sink(pst_enc, on_stream, p_ctx);
 *
 *     // 编码线程里，每帧：
 *     pst_frame = frame_pool_wait(pst_pool, 200);
 *     if (NULL != pst_frame)
 *     {
 *         frame_get_buf(pst_frame, &st_buf);
 *         video_encoder_encode(pst_enc, &st_buf, frame_get_pts_us(pst_frame));
 *         frame_pool_release(pst_pool, pst_frame);   // 编码已消费完，可归还
 *     }
 *
 * ★ 为什么 encode 返回后就能归还输入缓冲：
 *   MPP 的 encode_put_frame 默认是【block 模式】—— 返回即表示输入已被
 *   消费完。官方 mpi_enc_test.c 在其后立刻 mpp_frame_deinit 即为依据：
 *     "The default input timeout mode is block.
 *      User should release the input frame to meet the requirements of
 *      resource creator must be the resource destroyer."
 *
 * 返回值约定（全模块统一）：
 *     0  = 成功
 *    -1  = 参数错误
 *    -2  = MPP 调用失败
 */

#ifndef VIDEO_ENCODER_H_
#define VIDEO_ENCODER_H_

#include "lib/media/frame/frame.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 * 1. 常量
 * ================================================================ */

/** 单帧最大码流字节数（用于 sink 回调的边界检查）。
 *  1080p 关键帧实测约 23KB，4K 约 100KB；给 2MB 已经很宽松 */
#define VIDEO_ENCODER_MAX_FRAME_BYTES   (2u * 1024u * 1024u)

/** dma-buf fd 缓存条目数。
 *  ★ 为什么要缓存：采集缓冲固定 N 个（本项目 8 个），fd 在其中轮转。
 *    mpp_buffer_import 每次都会创建 MppBuffer 对象；
 *    按 fd 缓存后，稳态下每帧零 import 开销，只在首次引入。
 *    实测 import 是可行的（探针验证），但缓存能进一步省掉重复建对象。 */
#define VIDEO_ENCODER_FD_CACHE_MAX      (8u)

/* ================================================================
 * 2. 类型定义
 * ================================================================ */

/** 编码器句柄（不透明，完整定义在 video_encoder.c）*/
typedef struct video_encoder_t video_encoder_t;

/**
 * @brief   视频编码格式
 * @note    ★ 与 audio_codec_e 是两套独立枚举，不共用。
 */
typedef enum
{
    VIDEO_CODEC_H264 = 0,       /**< H.264 / AVC */
    VIDEO_CODEC_H265,           /**< H.265 / HEVC */
    VIDEO_CODEC_BUTT
} video_codec_e;

/**
 * @brief   码率控制模式
 */
typedef enum
{
    VIDEO_RC_CBR = 0,           /**< 恒定码率：网络传输首选（平滑） */
    VIDEO_RC_VBR,               /**< 可变码率：画质优先（同码率下更清晰） */
    VIDEO_RC_BUTT
} video_rc_mode_e;

/**
 * @brief   视频编码配置
 * @note    ★ 字段全部面向【视频】语义，与音频配置无任何重叠。
 */
typedef struct
{
    video_codec_e   en_codec;       /**< 编码格式 */
    video_rc_mode_e en_rc_mode;     /**< 码率控制模式 */

    uint32_t        u32_width;      /**< 输入宽（像素），须 > 0 */
    uint32_t        u32_height;     /**< 输入高（像素），须 > 0 */
    uint32_t        u32_fps;        /**< 帧率，须 > 0 */
    uint32_t        u32_bps;        /**< 目标码率（bit/s），须 > 0 */
    uint32_t        u32_gop;        /**< 关键帧间隔（帧数）；0 = 默认取 fps（1 秒）*/

    /**
     * @brief   输入缓冲的垂直行距（0 = 用 height 向上对齐 16）
     *
     * ★★ 这个值必须与【输入 buffer 的真实内存布局】一致，
     *    否则硬件按下式计算 UV 平面地址：
     *        off_uv = hor_stride * ver_stride   （NV12/NV21 专用）
     *    若 ver_stride 比真实布局大，UV 就被读错位置。
     *
     * 实测（RV1126B + ALIENTEK SDK + rkisp）：
     *    /dev/video23 输出 1920x1080 NV12，bytesused = 3110400
     *    = 1920 × 1080 × 1.5 —— 即【紧凑布局，无垂直填充】。
     *    但 QUERYBUF.length = 3133440 = 1920 × 1088 × 1.5，
     *    那只是驱动分配时向上取整的容量，并不代表数据布局。
     *
     * 若此处用 1088（height 对齐 16）而实际是 1080：
     *    UV 地址偏 1920×8 = 15360 字节 = 8 行色度 = 16 行图像
     *    → 彩色轮廓与亮度轮廓错开 16 行（画面出现“重影/叠加”）；
     *    → 末尾 16 行色度越界读到零值 → U=V=0 → 底部绿条。
     *
     * 反之，若输入已由 RGA 等重排为 16 对齐行距，则应传对齐后的值。
     */
    uint32_t        u32_ver_stride;

    uint32_t        u32_qp_init;    /**< 初始 QP（0 = 用默认 26）*/
} video_encoder_cfg_t;

/**
 * @brief   码流输出描述（仅在回调期间有效）
 * @note    ★ 指针在回调返回后即失效（底层 MppPacket 会被释放）。
 *          需要长期持有的（如写文件、推流），必须在回调内消费完，
 *          或自行拷走。
 *          ★ 不做内部排队：排队意味着要么 memcpy（丢掉零拷贝），
 *            要么持有 MppPacket（管理复杂且易泄漏）。
 *            如果将来 RTP 推流需要异步，应由调用方在自己的线程里
 *            直接做 socket 发送 —— 那本来就是非阻塞的。
 */
typedef struct
{
    const uint8_t *pu8_data;        /**< 码流数据首地址 */
    uint32_t       u32_size;        /**< 码流字节数 */
    int32_t        s32_is_key;      /**< 1 = 关键帧（IDR / I 帧）*/
    uint64_t       u64_pts_us;      /**< 时间戳（微秒），与输入帧一致 */
} video_stream_t;

/**
 * @brief   码流回调（sink）—— 每编码出一帧就调用一次
 * @param   p_ctx         video_encoder_set_sink 时传入的上下文
 * @param   pst_stream    码流描述，仅在本次调用期间有效
 * @return  0: 已接收; 非 0: 拒收（本帧丢弃，模块不重试）
 * @note    ★ 在【调用 video_encoder_encode 的那个线程】上下文执行。
 *          因此不得阻塞：不要在这里写文件、不要做 socket 阻塞发送。
 *          典型实现是"投递到自己的队列后立即返回"。
 *          ★ 本回调不得调用任何 video_encoder_* 接口。
 */
typedef int32_t (*video_stream_fn)(void *p_ctx,
                                   const video_stream_t *pst_stream);

/**
 * @brief   编码统计（由 video_encoder_get_stats 回填）
 */
typedef struct
{
    uint64_t u64_in_frames;         /**< 已送入的帧数 */
    uint64_t u64_out_frames;        /**< 已产出的码流帧数（可能少于送入）*/
    uint64_t u64_out_bytes;         /**< 累计码流字节数 */
    uint64_t u64_key_frames;        /**< 关键帧数 */
    uint64_t u64_import_fail;       /**< dma-buf import 失败次数 */
    uint64_t u64_encode_fail;       /**< 编码失败次数 */
} video_encoder_stats_t;

/* ================================================================
 * 3. 生命周期
 * ================================================================ */

/**
 * @brief   创建视频编码器
 * @param   pst_cfg  配置，不可为 NULL
 * @return  成功: 句柄（须由 video_encoder_destroy 释放）; 失败: NULL
 * @note    非阻塞。
 *          ★ 内部会创建 MPP 实例并下发编码参数。任一步失败即返回 NULL
 *            并回滚已分配资源，调用方无需清理。
 *          ★ 转移内存所有权：返回的指针由调用方负责释放。
 *          ★ 必须在使用前调用 video_encoder_set_sink，否则 encode 返回 -1。
 */
video_encoder_t *video_encoder_create(const video_encoder_cfg_t *pst_cfg);

/**
 * @brief   销毁视频编码器
 * @param   pst_enc  编码器，可为 NULL（此时直接返回）
 * @return  无
 * @note    ★ 释放所有权：本函数返回后 pst_enc 即失效。
 *          ★ 内部会释放全部缓存的 import 句柄与 MPP 实例。
 *          ★ 【不会】close 掉从 frame_buf_t 拿到的 dma_fd ——
 *            实测 mpp_buffer_put 也不会，那些 fd 属于采集层。
 *          ★ 前置条件：没有线程正在 video_encoder_encode 中。
 */
void video_encoder_destroy(video_encoder_t *pst_enc);

/* ================================================================
 * 4. 接线与编码
 * ================================================================ */

/**
 * @brief   绑定码流输出去向
 * @param   pst_enc  编码器，不可为 NULL
 * @param   fn_sink  码流回调，不可为 NULL
 * @param   p_ctx    回传给 fn_sink 的上下文，可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。可在运行中更换。
 *          ★ 本模块不接管 fn_sink / p_ctx 的生命周期，二者须比编码器活得久。
 */
int32_t video_encoder_set_sink(video_encoder_t *pst_enc,
                               video_stream_fn fn_sink, void *p_ctx);

/**
 * @brief   编码一帧（★ 零拷贝）
 * @param   pst_enc     编码器，不可为 NULL
 * @param   pst_buf     输入帧描述，不可为 NULL。必须含有效的 s32_dma_fd
 * @param   u64_pts_us  时间戳（微秒），会原样透传给 sink 回调
 * @return  0:  成功（码流已通过 sink 回调交出）
 *          -1: 参数错误（未绑定 sink / fd 非法 / 尺寸不匹配）
 *          -2: MPP 调用失败
 * @note    ★ 阻塞调用：MPP 默认 block 模式，返回时输入已被编码器消费完，
 *            输出码流已通过 sink 交出。
 *            【返回后即可安全归还输入缓冲】（frame_pool_release）。
 *          ★ 【非线程安全】：MPP 实例内含状态，只允许单线程调用。
 *          ★ 输入必须是 NV12，且尺寸与创建时一致。不做隐式缩放 ——
 *            那属于 RGA 的职责（见 vision/scaler）。
 *          ★ 只读 s32_dma_fd 与 u32_capacity，不修改 pst_buf。
 *          ★ 输出帧数可能少于输入帧数：编码器内部有像素流水线延迟，
 *            前几帧可能不出包（正常现象，不是丢帧）。
 */
int32_t video_encoder_encode(video_encoder_t *pst_enc,
                             const frame_buf_t *pst_buf,
                             uint64_t u64_pts_us);

/* ================================================================
 * 5. 运行时控制与观测
 * ================================================================ */

/**
 * @brief   请求下一个 I 帧（立即插入 IDR）
 * @param   pst_enc  编码器，不可为 NULL
 * @return  0: 成功; -1: 参数错误; -2: MPP 调用失败
 * @note    非阻塞（只是设标志，实际 IDR 在下一次 encode 时产生）。
 *          用途：客户端新接入时立刻给一个可解码的起点，
 *          不必等 GOP 到期。
 */
int32_t video_encoder_request_idr(video_encoder_t *pst_enc);

/**
 * @brief   动态修改码率
 * @param   pst_enc  编码器，不可为 NULL
 * @param   u32_bps  新码率（bit/s），须 > 0
 * @return  0: 成功; -1: 参数错误; -2: MPP 调用失败
 * @note    非阻塞。用于弱网自适应（检测到丢包/拥塞时降码率）。
 *          ★ 只改码率，不改分辨率 —— 改分辨率需要重建编码器
 *            （因为 stride 会变，输入缓冲的排布也要跟着改）。
 */
int32_t video_encoder_set_bps(video_encoder_t *pst_enc, uint32_t u32_bps);

/**
 * @brief   读取统计
 * @param   pst_enc  编码器，不可为 NULL
 * @param   pst_out  输出统计，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。只读，不重置计数器。
 */
int32_t video_encoder_get_stats(const video_encoder_t *pst_enc,
                                video_encoder_stats_t *pst_out);

/**
 * @brief   读取实际生效的分辨率
 * @param   pst_enc      编码器，可为 NULL
 * @param   pu32_width   输出宽，可为 NULL
 * @param   pu32_height  输出高，可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。供上层（如 RTP 打包、SDP 生成）获取协商结果，
 *          避免把配置值当作实际值缓存在调用方（会陈旧）。
 */
int32_t video_encoder_get_size(const video_encoder_t *pst_enc,
                               uint32_t *pu32_width, uint32_t *pu32_height);

#ifdef __cplusplus
}
#endif

#endif /* VIDEO_ENCODER_H_ */
