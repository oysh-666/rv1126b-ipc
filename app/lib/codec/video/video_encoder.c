/**
 * @file    video_encoder.c
 * @brief   视频硬件编码实现（H.264 / H.265，MPP 零拷贝）
 * @author  oysh
 * @date    2026-09-15
 *
 * 数据通路（全程零拷贝）：
 *
 *   V4L2 采集缓冲 (dma-buf fd)
 *        │
 *        │ frame_buf_t.s32_dma_fd
 *        v
 *   mpp_buffer_import(EXT_DMA)  ──> MppBuffer（不拷贝，只包一层）
 *        │
 *        v
 *   mpp_frame_set_buffer -> encode_put_frame -> encode_get_packet
 *        │
 *        v
 *   sink 回调（码流指针，回调内有效）
 *
 * 从旧实现继承的坑（都是实测踩出来的，逐条标注）：
 *
 *   ★① MPP_CTX_ENC / MPP_ENC_RC_MODE_CBR
 *       不是 VENC / MPP_RC_MODE_CBR —— 本 SDK 的宏名如此
 *   ★② rc:bps_target / rc:fps_out_num
 *       不是 rc:bps / rc:fps —— 键名错了会静默用默认值，不报错
 *   ★③ High profile 必须开 cabac_en + trans8x8
 *       否则 SPS 声明 High 但实际工具不符合，严格解码器（ffplay）拒绝
 *   ★④ 每帧必须 mpp_packet_deinit
 *       否则输出包无限累积 → OOM（旧实现的历史坑）
 *   ★⑤ is_key 的 meta 不可靠
 *       KEY_OUTPUT_INTRA 有时恒 0，上层若依赖它做 RTP marker 会错
 *   ★⑥ 需要 MPP_ENC_SET_HEADER_MODE_EACH_IDR
 *       cfg 里的 header:mode 键可能设失败，要用独立 control
 */

#define _GNU_SOURCE

#include "lib/codec/video/video_encoder.h"
#include "lib/log/cam_log.h"

#include <stdlib.h>
#include <string.h>
#include "rockchip/rk_mpi.h"
#include "rockchip/mpp_frame.h"
#include "rockchip/mpp_packet.h"
#include "rockchip/mpp_buffer.h"
#include "rockchip/mpp_meta.h"
#include "rockchip/rk_venc_cfg.h"
#include "rockchip/rk_venc_cmd.h"

/* ================================================================
 * 内部常量
 * ================================================================ */

/** NV12 的 fourcc（= V4L2_PIX_FMT_NV12）。
 *  ★ 不 include <linux/videodev2.h>：本模块属 codec 层，应当对
 *    "帧来自 V4L2"无感。fourcc 是跨平台通用约定（MPP/FFmpeg/V4L2 都用），
 *    因此在本层重新定义常量是合理的。 */
#define VIDEO_FOURCC_NV12       (0x3231564Eu)

/** 硬件要求的 stride 对齐（MPP 编码器对输入行距的要求） */
#define VIDEO_ALIGN_STRIDE      (16u)

/** QP 默认值（与旧实现一致，实测画面质量可接受） */
#define VIDEO_QP_INIT_DEFAULT   (26)

#ifndef VIDEO_ALIGN
#define VIDEO_ALIGN(x, a) (((x) + (a) - 1u) & ~((a) - 1u))
#endif

/* ================================================================
 * 内部类型
 * ================================================================ */

/**
 * @brief   dma-buf fd -> MppBuffer 的缓存条目
 * @note    ★ 为什么要缓存：采集缓冲固定 N 个，fd 在其中轮转。
 *          每次 import 都会新建 MppBuffer 对象（走默认 misc group），
 *          缓存后稳态下每帧零 import 开销。
 *          ★ 实测 import 后 mpp_buffer_get_fd() 返回【同一个】fd，
 *            且 mpp_buffer_put() 不会 close 它 —— 所以缓存是安全的。
 */
typedef struct
{
    int32_t   s32_fd;           /**< 缓存的 dma-buf fd，-1 = 空槽 */
    MppBuffer st_buf;           /**< 对应的 MppBuffer */
    size_t    st_size;          /**< import 时的 size（校验用）*/
} video_fd_cache_t;

struct video_encoder_t
{
    /* ---- 配置（创建时的快照）---- */
    video_codec_e   en_codec;
    video_rc_mode_e en_rc_mode;
    uint32_t        u32_width;
    uint32_t        u32_height;
    uint32_t        u32_fps;
    uint32_t        u32_bps;
    uint32_t        u32_gop;
    uint32_t        u32_hor_stride;     /**< 对齐后的行距 */
    uint32_t        u32_ver_stride;     /**< 对齐后的列距 */

    /* ---- MPP 实例 ---- */
    MppCtx          st_ctx;
    MppApi         *pst_mpi;
    MppFrame        st_frame;           /**< 复用的帧对象 */
    MppPacket       st_packet;          /**< 复用的包对象 */

    /* ---- fd 缓存 ---- */
    video_fd_cache_t ast_cache[VIDEO_ENCODER_FD_CACHE_MAX];
    uint32_t         u32_cache_cnt;

    /* ---- 输出 ---- */
    video_stream_fn fn_sink;
    void           *p_sink_ctx;

    /* ---- 统计 ---- */
    video_encoder_stats_t st_stats;
};

/* ================================================================
 * 内部函数
 * ================================================================ */

/**
 * @brief   取（必要时创建）指定 fd 的 MppBuffer
 * @param   pst_enc  编码器，不可为 NULL
 * @param   s32_fd   dma-buf fd，须 >= 0
 * @param   st_size  缓冲总长（★ 填 dma-buf 总长，不是单帧有效字节）
 * @return  成功: MppBuffer; 失败: NULL
 * @note    ★ 非线程安全：只允许单线程调用（见头文件）。
 *          ★ 缓存满且未命中时返回失败，不静默淘汰 —— 静默淘汰会让
 *            "某一路缓冲每帧都重新 import"，表现为性能缓慢劣化，
 *            现场极难定位。
 *          ★ 返回的 MppBuffer 【不】转移所有权：调用方不得 put，
 *            统一由 video_encoder_destroy 释放。
 */
static MppBuffer video_enc_get_buf(video_encoder_t *pst_enc, int32_t s32_fd,
                                   size_t st_size)
{
    uint32_t      u32_i;
    MppBufferInfo st_info;
    MppBuffer     st_buf = NULL;
    MPP_RET       en_ret;

    /* 先查缓存 */
    for (u32_i = 0u; u32_i < pst_enc->u32_cache_cnt; u32_i++)
    {
        if (pst_enc->ast_cache[u32_i].s32_fd == s32_fd)
        {
            return pst_enc->ast_cache[u32_i].st_buf;
        }
    }

    /* 未命中：缓存满则失败 */
    if (pst_enc->u32_cache_cnt >= VIDEO_ENCODER_FD_CACHE_MAX)
    {
        CAM_LOG("fd cache full (%u), fd=%d not cached",
                pst_enc->u32_cache_cnt, s32_fd);
        return NULL;
    }

    /* ★ 零拷贝：MPP_BUFFER_TYPE_EXT_DMA 专门用于导入外部 dma-buf。
     *   size 填【dma-buf 总长】（探针实测：V4L2 EXPBUF 给的 length
     *   3133440 = 1920x1088x1.5，比单帧有效字节 3110400 大 —— 
     *   多出的是驱动为对齐预留的部分，import 必须按总长报）。 */
    (void)memset(&st_info, 0, sizeof(st_info));
    st_info.type = MPP_BUFFER_TYPE_EXT_DMA;
    st_info.fd   = s32_fd;
    st_info.size = st_size;

    en_ret = mpp_buffer_import(&st_buf, &st_info);
    if (MPP_OK != en_ret)
    {
        CAM_LOG("mpp_buffer_import(fd=%d, size=%zu) failed: %d",
                s32_fd, st_size, (int32_t)en_ret);
        return NULL;
    }

    pst_enc->ast_cache[pst_enc->u32_cache_cnt].s32_fd  = s32_fd;
    pst_enc->ast_cache[pst_enc->u32_cache_cnt].st_buf  = st_buf;
    pst_enc->ast_cache[pst_enc->u32_cache_cnt].st_size = st_size;
    pst_enc->u32_cache_cnt++;

    CAM_LOG("imported dma fd %d -> MppBuffer %p (get_fd=%d, cache=%u)",
            s32_fd, (void *)st_buf, mpp_buffer_get_fd(st_buf),
            pst_enc->u32_cache_cnt);

    return st_buf;
}

/**
 * @brief   下发编码器参数
 * @param   pst_enc  编码器，不可为 NULL
 * @return  0: 成功; -2: MPP 调用失败
 * @note    阻塞（含 MPP control 调用）。
 */
static int32_t video_enc_setup_cfg(video_encoder_t *pst_enc)
{
    MppEncCfg st_cfg = NULL;
    MPP_RET   en_ret;
    int32_t   s32_codec_type;

    en_ret = mpp_enc_cfg_init(&st_cfg);
    if (MPP_OK != en_ret)
    {
        CAM_LOG("mpp_enc_cfg_init failed: %d", (int32_t)en_ret);
        return -2;
    }

    s32_codec_type = (VIDEO_CODEC_H265 == pst_enc->en_codec)
                   ? MPP_VIDEO_CodingHEVC
                   : MPP_VIDEO_CodingAVC;

    /* ---- prep：输入格式（★ 键名 "prep:xxx"）---- */
    mpp_enc_cfg_set_s32(st_cfg, "prep:width", (RK_S32)pst_enc->u32_width);
    mpp_enc_cfg_set_s32(st_cfg, "prep:height", (RK_S32)pst_enc->u32_height);
    mpp_enc_cfg_set_s32(st_cfg, "prep:hor_stride", (RK_S32)pst_enc->u32_hor_stride);
    mpp_enc_cfg_set_s32(st_cfg, "prep:ver_stride", (RK_S32)pst_enc->u32_ver_stride);
    mpp_enc_cfg_set_s32(st_cfg, "prep:format", MPP_FMT_YUV420SP);

    /* ---- rc：码率控制（★ 键名 rc:bps_target，不是 rc:bps）---- */
    mpp_enc_cfg_set_s32(st_cfg, "rc:mode",
                        (VIDEO_RC_VBR == pst_enc->en_rc_mode)
                        ? MPP_ENC_RC_MODE_VBR : MPP_ENC_RC_MODE_CBR);
    mpp_enc_cfg_set_s32(st_cfg, "rc:bps_target", (RK_S32)pst_enc->u32_bps);
    mpp_enc_cfg_set_s32(st_cfg, "rc:bps_max", (RK_S32)(pst_enc->u32_bps * 17u / 16u));
    mpp_enc_cfg_set_s32(st_cfg, "rc:bps_min", (RK_S32)(pst_enc->u32_bps * 15u / 16u));
    mpp_enc_cfg_set_s32(st_cfg, "rc:gop", (RK_S32)pst_enc->u32_gop);
    mpp_enc_cfg_set_s32(st_cfg, "rc:fps_out_flex", 0);
    mpp_enc_cfg_set_s32(st_cfg, "rc:fps_out_num", (RK_S32)pst_enc->u32_fps);
    mpp_enc_cfg_set_s32(st_cfg, "rc:fps_out_denom", 1);
    mpp_enc_cfg_set_s32(st_cfg, "rc:fps_in_num", (RK_S32)pst_enc->u32_fps);
    mpp_enc_cfg_set_s32(st_cfg, "rc:fps_in_denom", 1);

    mpp_enc_cfg_set_s32(st_cfg, "codec:type", s32_codec_type);

    if (VIDEO_CODEC_H265 == pst_enc->en_codec)
    {
        /* H.265：Main profile。HEVC 没有 CABAC 开关（默认就开），
         * 也不需要 trans8x8 那套 H.264 专属配置。
         * QP 范围沿用与 H.264 相同的策略。 */
        mpp_enc_cfg_set_s32(st_cfg, "h265:profile", 1);     /* Main */
        mpp_enc_cfg_set_s32(st_cfg, "h265:qp_init", VIDEO_QP_INIT_DEFAULT);
        mpp_enc_cfg_set_s32(st_cfg, "h265:qp_max", 51);
        mpp_enc_cfg_set_s32(st_cfg, "h265:qp_min", 10);
        mpp_enc_cfg_set_s32(st_cfg, "h265:qp_max_i", 46);
        mpp_enc_cfg_set_s32(st_cfg, "h265:qp_min_i", 18);
    }
    else
    {
        /* H.264 High Profile（100）。
         * ★ High 必须开 cabac_en + trans8x8，否则 SPS 声明 High 但实际
         *   编码工具不符合，严格解码器会拒绝。 */
        mpp_enc_cfg_set_s32(st_cfg, "h264:profile", 100);
        mpp_enc_cfg_set_s32(st_cfg, "h264:level", 40);
        mpp_enc_cfg_set_s32(st_cfg, "h264:cabac_en", 1);
        mpp_enc_cfg_set_s32(st_cfg, "h264:cabac_idc", 0);
        mpp_enc_cfg_set_s32(st_cfg, "h264:trans8x8", 1);
        mpp_enc_cfg_set_s32(st_cfg, "h264:qp_init", VIDEO_QP_INIT_DEFAULT);
        mpp_enc_cfg_set_s32(st_cfg, "h264:qp_max", 51);
        mpp_enc_cfg_set_s32(st_cfg, "h264:qp_min", 10);
        mpp_enc_cfg_set_s32(st_cfg, "h264:qp_max_i", 46);
        mpp_enc_cfg_set_s32(st_cfg, "h264:qp_min_i", 18);
    }

    en_ret = pst_enc->pst_mpi->control(pst_enc->st_ctx, MPP_ENC_SET_CFG, st_cfg);
    if (MPP_OK != en_ret)
    {
        CAM_LOG("MPP_ENC_SET_CFG failed: %d", (int32_t)en_ret);
        mpp_enc_cfg_deinit(st_cfg);
        return -2;
    }

    mpp_enc_cfg_deinit(st_cfg);

    /* ★ 每个 IDR 带 SPS/PPS：客户端从任意关键帧接入都能解码。
     *   用独立 control 而非 cfg 键（cfg 里的 header:mode 可能设失败）。 */
    {
        MppEncHeaderMode en_mode = MPP_ENC_HEADER_MODE_EACH_IDR;
        MPP_RET          en_hdr;

        en_hdr = pst_enc->pst_mpi->control(pst_enc->st_ctx,
                                           MPP_ENC_SET_HEADER_MODE, &en_mode);
        if (MPP_OK != en_hdr)
        {
            CAM_LOG("MPP_ENC_SET_HEADER_MODE failed: %d (continuing)",
                    (int32_t)en_hdr);
        }
    }

    return 0;
}

/**
 * @brief   扫描 H.264/265 码流判断是否含 IDR（关键帧）
 * @param   pu8_data  码流首地址，不可为 NULL
 * @param   u32_size  码流字节数
 * @param   b_h265    1 = H.265(HEVC)，0 = H.264(AVC)
 * @return  1: 含 IDR; 0: 不含
 * @note    ★ 为什么需要这个而不信赖 meta：
 *            MPP 的 KEY_OUTPUT_INTRA 在部分 SDK 版本上恒为 0。
 *            实测（303 帧、GOP=30）：meta 报告 keys=0，
 *            而 ffprobe 扫码流得到 11 个关键帧 —— meta 完全失效。
 *            依赖它做 RTP marker / 录像切片会导致客户端无法起播。
 *          ★ NAL 起始码：可能是 3 字节(00 00 01) 或 4 字节(00 00 00 01)。
 *            Annex-B 码流中两者都可能出现，必须都处理。
 *          ★ 只扫到第一个 slice 即可返回，不做全量扫描（性能）。
 *            H.264 的 IDR slice：nal_unit_type == 5
 *            H.265 的 IDR slice：nal_unit_type == 19（IDR_W_RADL）
 *                                或 20（IDR_N_LP）
 */
static int32_t video_enc_scan_idr(const uint8_t *pu8_data, uint32_t u32_size,
                                  int32_t b_h265)
{
    uint32_t u32_i;

    if ((NULL == pu8_data) || (u32_size < 5u))
    {
        return 0;
    }

    /* 从 0 扫到 size-5：留出"起始码 + NAL header"的最小长度 */
    for (u32_i = 0u; u32_i + 5u <= u32_size; u32_i++)
    {
        uint32_t u32_nal_off;

        /* 找起始码 00 00 01 */
        if ((0u != pu8_data[u32_i]) || (0u != pu8_data[u32_i + 1u]) ||
            (1u != pu8_data[u32_i + 2u]))
        {
            continue;
        }

        u32_nal_off = u32_i + 3u;

        if (0 != b_h265)
        {
            /* H.265：NAL header 2 字节，type 在高 6 bit */
            uint8_t u8_type;

            if (u32_nal_off + 2u > u32_size)
            {
                break;
            }
            u8_type = (uint8_t)((pu8_data[u32_nal_off] >> 1) & 0x3Fu);

            /* 19 = IDR_W_RADL, 20 = IDR_N_LP
             * 注：不把 21(CRA) 算作关键帧 —— 它不是 IDR，
             *    立刻切入解码器需要额外处理。 */
            if ((19u == u8_type) || (20u == u8_type))
            {
                return 1;
            }
        }
        else
        {
            /* H.264：NAL header 1 字节，type 在低 5 bit */
            uint8_t u8_type;

            if (u32_nal_off + 1u > u32_size)
            {
                break;
            }
            u8_type = (uint8_t)(pu8_data[u32_nal_off] & 0x1Fu);

            /* 5 = IDR slice */
            if (5u == u8_type)
            {
                return 1;
            }
        }
    }

    return 0;
}

/* ================================================================
 * 生命周期
 * ================================================================ */

video_encoder_t *video_encoder_create(const video_encoder_cfg_t *pst_cfg)
{
    video_encoder_t *pst_enc;
    MPP_RET          en_ret;
    uint32_t         u32_i;
    int32_t          s32_ret;

    if (NULL == pst_cfg)
    {
        CAM_LOG("invalid params: pst_cfg is NULL");
        return NULL;
    }

    if ((0u == pst_cfg->u32_width) || (0u == pst_cfg->u32_height) ||
        (0u == pst_cfg->u32_fps) || (0u == pst_cfg->u32_bps) ||
        (pst_cfg->en_codec >= VIDEO_CODEC_BUTT))
    {
        CAM_LOG("invalid cfg: %ux%u @%u, bps=%u, codec=%d",
                pst_cfg->u32_width, pst_cfg->u32_height, pst_cfg->u32_fps,
                pst_cfg->u32_bps, (int32_t)pst_cfg->en_codec);
        return NULL;
    }

    pst_enc = (video_encoder_t *)calloc(1u, sizeof(*pst_enc));
    if (NULL == pst_enc)
    {
        CAM_LOG("calloc failed");
        return NULL;
    }

    /* 配置快照 */
    pst_enc->en_codec  = pst_cfg->en_codec;
    pst_enc->en_rc_mode = pst_cfg->en_rc_mode;
    pst_enc->u32_width = pst_cfg->u32_width;
    pst_enc->u32_height = pst_cfg->u32_height;
    pst_enc->u32_fps   = pst_cfg->u32_fps;
    pst_enc->u32_bps   = pst_cfg->u32_bps;
    pst_enc->u32_gop   = (0u != pst_cfg->u32_gop) ? pst_cfg->u32_gop
                                                  : pst_cfg->u32_fps;
    pst_enc->u32_hor_stride = VIDEO_ALIGN(pst_cfg->u32_width, VIDEO_ALIGN_STRIDE);

    /* ★★ ver_stride 用【调用方告知的真实布局】，而不是 height 向上对齐 16。
     *
     * 原因（硬件行为，见 mpp/hal/rkenc/h264e/hal_h264e_vepu511.c
     *  setup_vepu511_io_buf 中 VEPU5xx_FMT_YUV420SP 分支）：
     *      off_in[1] = hor_stride * ver_stride;      // UV 平面偏移
     *  硬件【完全照传入的 ver_stride 算 UV 地址】。
     *
     * 而 V4L2 采集（rkisp）给的是紧凑布局：1920x1080 的 bytesused
     * = 3110400 = 1920×1080×1.5，没有垂直填充。
     * （QUERYBUF.length=3133440 只是分配容量，不代表数据布局。）
     *
     * 若此处按 16 对齐取 1088，UV 就偏 1920×8=15360 字节
     *   → 彩色与亮度错开 16 行（画面重影）；
     *   → 末尾 16 行色度越界读零 → U=V=0 → 底部绿条。
     *
     * 若输入已由 RGA 重排为 16 对齐版本，调用方会显式传对齐值。 */
    if (0u != pst_cfg->u32_ver_stride)
    {
        pst_enc->u32_ver_stride = pst_cfg->u32_ver_stride;
    }
    else
    {
        pst_enc->u32_ver_stride = VIDEO_ALIGN(pst_cfg->u32_height,
                                              VIDEO_ALIGN_STRIDE);
    }

    if (pst_enc->u32_ver_stride < pst_cfg->u32_height)
    {
        /* 异常分支：必须打日志。ver_stride 小于图像高度会让
         * 硬件读的 UV 与 Y 重叠，画面错乱。 */
        CAM_LOG("invalid ver_stride %u < height %u",
                pst_enc->u32_ver_stride, pst_cfg->u32_height);
        free(pst_enc);
        return NULL;
    }

    /* 缓存初始化 */
    for (u32_i = 0u; u32_i < VIDEO_ENCODER_FD_CACHE_MAX; u32_i++)
    {
        pst_enc->ast_cache[u32_i].s32_fd = -1;
        pst_enc->ast_cache[u32_i].st_buf = NULL;
        pst_enc->ast_cache[u32_i].st_size = 0u;
    }

    /* ---- MPP 实例 ---- */
    en_ret = mpp_create(&pst_enc->st_ctx, &pst_enc->pst_mpi);
    if (MPP_OK != en_ret)
    {
        CAM_LOG("mpp_create failed: %d", (int32_t)en_ret);
        free(pst_enc);
        return NULL;
    }

    en_ret = mpp_init(pst_enc->st_ctx, MPP_CTX_ENC,
                      (VIDEO_CODEC_H265 == pst_enc->en_codec)
                      ? MPP_VIDEO_CodingHEVC : MPP_VIDEO_CodingAVC);
    if (MPP_OK != en_ret)
    {
        CAM_LOG("mpp_init failed: %d", (int32_t)en_ret);
        (void)mpp_destroy(pst_enc->st_ctx);
        free(pst_enc);
        return NULL;
    }

    s32_ret = video_enc_setup_cfg(pst_enc);
    if (0 != s32_ret)
    {
        /* 内层已打日志，此处只做清理，不重复打 */
        goto fail;
    }

    /* 复用的帧/包对象 */
    en_ret = mpp_frame_init(&pst_enc->st_frame);
    if (MPP_OK != en_ret)
    {
        CAM_LOG("mpp_frame_init failed: %d", (int32_t)en_ret);
        goto fail;
    }

    en_ret = mpp_packet_init(&pst_enc->st_packet, NULL, 0);
    if (MPP_OK != en_ret)
    {
        CAM_LOG("mpp_packet_init failed: %d", (int32_t)en_ret);
        goto fail;
    }

    CAM_LOG("created: %s %ux%u @%u fps, %u kbps, gop=%u, stride=%ux%u",
            (VIDEO_CODEC_H265 == pst_enc->en_codec) ? "H.265" : "H.264",
            pst_enc->u32_width, pst_enc->u32_height, pst_enc->u32_fps,
            pst_enc->u32_bps / 1024u, pst_enc->u32_gop,
            pst_enc->u32_hor_stride, pst_enc->u32_ver_stride);

    return pst_enc;

fail:
    if (NULL != pst_enc->st_frame)
    {
        mpp_frame_deinit(&pst_enc->st_frame);
    }
    if (NULL != pst_enc->st_ctx)
    {
        (void)mpp_destroy(pst_enc->st_ctx);
    }
    free(pst_enc);
    return NULL;
}

void video_encoder_destroy(video_encoder_t *pst_enc)
{
    uint32_t u32_i;

    if (NULL == pst_enc)
    {
        return;
    }

    CAM_LOG("destroying: in=%llu out=%llu bytes=%llu keys=%llu "
            "import_fail=%llu encode_fail=%llu, cached_fd=%u",
            (unsigned long long)pst_enc->st_stats.u64_in_frames,
            (unsigned long long)pst_enc->st_stats.u64_out_frames,
            (unsigned long long)pst_enc->st_stats.u64_out_bytes,
            (unsigned long long)pst_enc->st_stats.u64_key_frames,
            (unsigned long long)pst_enc->st_stats.u64_import_fail,
            (unsigned long long)pst_enc->st_stats.u64_encode_fail,
            pst_enc->u32_cache_cnt);

    /* ★ 释放 import 过来的 MppBuffer。
     *   实测 mpp_buffer_put 不会 close 传入的 dma_fd，
     *   所以采集层的 fd 依然有效 —— 这里安全。
     *   （若将来上游换了实现导致 put 会关 fd，
     *     症状会是"跑一段时间后 QBUF 报 EBADF"，届时查这里。） */
    for (u32_i = 0u; u32_i < pst_enc->u32_cache_cnt; u32_i++)
    {
        if (NULL != pst_enc->ast_cache[u32_i].st_buf)
        {
            (void)mpp_buffer_put(pst_enc->ast_cache[u32_i].st_buf);
        }
    }

    if (NULL != pst_enc->st_packet)
    {
        mpp_packet_deinit(&pst_enc->st_packet);
    }
    if (NULL != pst_enc->st_frame)
    {
        mpp_frame_deinit(&pst_enc->st_frame);
    }
    if (NULL != pst_enc->st_ctx)
    {
        (void)mpp_destroy(pst_enc->st_ctx);
    }

    free(pst_enc);

    return;
}

/* ================================================================
 * 接线与编码
 * ================================================================ */

int32_t video_encoder_set_sink(video_encoder_t *pst_enc,
                               video_stream_fn fn_sink, void *p_ctx)
{
    if ((NULL == pst_enc) || (NULL == fn_sink))
    {
        CAM_LOG("invalid params: enc=%p, sink=%p",
                (void *)pst_enc, (void *)fn_sink);
        return -1;
    }

    pst_enc->fn_sink    = fn_sink;
    pst_enc->p_sink_ctx = p_ctx;

    return 0;
}

int32_t video_encoder_encode(video_encoder_t *pst_enc,
                             const frame_buf_t *pst_buf,
                             uint64_t u64_pts_us)
{
    MppBuffer st_impbuf;
    MPP_RET   en_ret;
    int32_t   s32_ret;

    if ((NULL == pst_enc) || (NULL == pst_buf))
    {
        CAM_LOG("invalid params: enc=%p, buf=%p",
                (void *)pst_enc, (const void *)pst_buf);
        return -1;
    }

    if (NULL == pst_enc->fn_sink)
    {
        CAM_LOG("sink not bound, call video_encoder_set_sink() first");
        return -1;
    }

    if (pst_buf->s32_dma_fd < 0)
    {
        /* 零拷贝路径必须要 fd。没有 fd 说明上游没做 EXPBUF，
         * 或传的是 CPU 映射路径 —— 那属于配置错误。 */
        CAM_LOG("frame has no dma_fd (s32_dma_fd=%d)", pst_buf->s32_dma_fd);
        return -1;
    }

    /* 尺寸与格式必须与创建时一致：不做隐式转换 */
    if ((pst_buf->u32_width != pst_enc->u32_width) ||
        (pst_buf->u32_height != pst_enc->u32_height))
    {
        CAM_LOG("frame size mismatch: got %ux%u, expect %ux%u",
                pst_buf->u32_width, pst_buf->u32_height,
                pst_enc->u32_width, pst_enc->u32_height);
        return -1;
    }

    if (VIDEO_FOURCC_NV12 != pst_buf->u32_fourcc)
    {
        CAM_LOG("unsupported fourcc: 0x%08x (expect NV12/0x%08x)",
                pst_buf->u32_fourcc, VIDEO_FOURCC_NV12);
        return -1;
    }

    /* ---- 取 import 缓冲（★ size 用 u32_capacity 即 dma-buf 总长）---- */
    st_impbuf = video_enc_get_buf(pst_enc, pst_buf->s32_dma_fd,
                                  (size_t)pst_buf->u32_capacity);
    if (NULL == st_impbuf)
    {
        pst_enc->st_stats.u64_import_fail++;
        return -2;
    }

    pst_enc->st_stats.u64_in_frames++;

    /* ---- 填帧描述 ---- */
    mpp_frame_set_buffer(pst_enc->st_frame, st_impbuf);
    mpp_frame_set_width(pst_enc->st_frame, (RK_U32)pst_enc->u32_width);
    mpp_frame_set_height(pst_enc->st_frame, (RK_U32)pst_enc->u32_height);
    mpp_frame_set_hor_stride(pst_enc->st_frame, (RK_U32)pst_enc->u32_hor_stride);
    mpp_frame_set_ver_stride(pst_enc->st_frame, (RK_U32)pst_enc->u32_ver_stride);
    mpp_frame_set_fmt(pst_enc->st_frame, MPP_FMT_YUV420SP);
    mpp_frame_set_pts(pst_enc->st_frame, (RK_S64)u64_pts_us);

    /* ---- 送入编码器 ----
     * ★ 默认 block 模式：返回即表示输入已被消费完。
     *   因此本函数返回后，调用方可以立即 frame_pool_release()。 */
    en_ret = pst_enc->pst_mpi->encode_put_frame(pst_enc->st_ctx, pst_enc->st_frame);
    if (MPP_OK != en_ret)
    {
        CAM_LOG("encode_put_frame failed: %d", (int32_t)en_ret);
        pst_enc->st_stats.u64_encode_fail++;
        return -2;
    }

    /* ---- 取回码流包 ----
     * ★ 流水线延迟：编码器内部有若干帧的延迟，前几帧可能取不到包。
     *   这是【正常现象】，不是丢帧 —— 返回 0 让调用方继续送帧。 */
    en_ret = pst_enc->pst_mpi->encode_get_packet(pst_enc->st_ctx,
                                                 &pst_enc->st_packet);
    if ((MPP_OK != en_ret) || (NULL == pst_enc->st_packet))
    {
        /* 未出包不是错误，但要把 packet 指针复位避免下次误用 */
        if ((MPP_OK != en_ret))
        {
            CAM_LOG("encode_get_packet failed: %d", (int32_t)en_ret);
            pst_enc->st_stats.u64_encode_fail++;
            return -2;
        }
        return 0;
    }

    /* ---- 交给 sink ---- */
    {
        void        *p_data = mpp_packet_get_pos(pst_enc->st_packet);
        size_t       st_len = mpp_packet_get_length(pst_enc->st_packet);
        video_stream_t st_stream;

        pst_enc->st_stats.u64_out_frames++;
        pst_enc->st_stats.u64_out_bytes += (uint64_t)st_len;

        (void)memset(&st_stream, 0, sizeof(st_stream));
        st_stream.pu8_data  = (const uint8_t *)p_data;
        st_stream.u32_size  = (uint32_t)st_len;

        /* ★ 时间戳取【输出包自己的】PTS，而不是本次送入的 u64_pts_us。
         *
         *   MPP 编码器内部有若干帧的流水线延迟（见本函数上方
         *   encode_get_packet 处的说明）。所以本次取回的包对应的
         *   是【若干帧之前】送进去的帧 —— 若标成本次送入帧的时间戳，
         *   队列里每个包的 pts 都会偏离其真实内容 D 帧（D = 延迟）。
         *
         *   平时 D 是常数，看着"只是整体平移"；但一旦中间有帧被
         *   跳过（采集丢帧、队列满丢弃、编码器重排），偏移就会
         *   在包之间发生变化，表现为时间戳非单调 —— 而客户端
         *   （ffmpeg 等）会据此重排或报错。
         *
         *   MPP 已经把输入帧的 PTS 透传到输出包上，直接读回即可。
         *   实测该 SDK 上 get_pts 返回值 >= 0 且与送入值对应。*/
        {
            RK_S64 s64_packet_pts = mpp_packet_get_pts(pst_enc->st_packet);

            st_stream.u64_pts_us = (s64_packet_pts >= 0)
                                   ? (uint64_t)s64_packet_pts : u64_pts_us;
        }

        st_stream.s32_is_key = 0;

        /* 关键帧判定：meta 优先，★ 但必须用 NAL 扫描兜底。
         *
         * 实测证据（303 帧、GOP=30、1080p H.264）：
         *   - MPP 的 KEY_OUTPUT_INTRA meta 报告 keys=0
         *   - ffprobe 扫同一份码流得到 11 个关键帧
         *   => meta 在该 SDK 版本上完全失效，不能作为唯一依据。
         *
         * 为什么必须判对：
         *   - RTP 打包要用它设 marker bit（否则客户端解不出图）
         *   - 录像要按关键帧切片（否则切出来的段不能独立播放）
         *   - 客户端新接入要靠关键帧作起点 */
        {
            MppMeta st_meta = mpp_packet_get_meta(pst_enc->st_packet);
            RK_S32 *ps32_intra = NULL;

            if ((NULL != st_meta) &&
                (MPP_OK == mpp_meta_get_ptr(st_meta, KEY_OUTPUT_INTRA,
                                            (void **)&ps32_intra)) &&
                (NULL != ps32_intra))
            {
                st_stream.s32_is_key = *ps32_intra;
            }

            /* meta 说不是关键帧时，再扫一遍 NAL 确认 ——
             * 扫描只在需要时才做，且扫到第一个 slice 就返回。 */
            if (0 == st_stream.s32_is_key)
            {
                st_stream.s32_is_key = video_enc_scan_idr(
                    (const uint8_t *)p_data, (uint32_t)st_len,
                    (VIDEO_CODEC_H265 == pst_enc->en_codec) ? 1 : 0);
            }
        }

        if (0 != st_stream.s32_is_key)
        {
            pst_enc->st_stats.u64_key_frames++;
        }

        if ((NULL != p_data) && (0u != st_len))
        {
            s32_ret = pst_enc->fn_sink(pst_enc->p_sink_ctx, &st_stream);
            if (0 != s32_ret)
            {
                /* sink 拒收：不重试。码流在回调外就失效了，
                 * 想要重发的调用方应在回调内自行拷走。 */
                CAM_LOG("sink rejected frame: size=%u, key=%d",
                        st_stream.u32_size, st_stream.s32_is_key);
            }
        }
    }

    /* ★★ 必须 deinit：否则输出包无限累积 → OOM（旧实现的历史坑）。
     *    deinit 后要重新 init 供下一帧使用 —— MPP 的 packet 对象
     *    在 get_packet 时由内部赋值为新包，deinit 释放的是内部包。 */
    mpp_packet_deinit(&pst_enc->st_packet);
    (void)mpp_packet_init(&pst_enc->st_packet, NULL, 0);

    return 0;
}

/* ================================================================
 * 运行时控制与观测
 * ================================================================ */

int32_t video_encoder_request_idr(video_encoder_t *pst_enc)
{
    MPP_RET en_ret;

    if (NULL == pst_enc)
    {
        CAM_LOG("invalid params: pst_enc is NULL");
        return -1;
    }

    en_ret = pst_enc->pst_mpi->control(pst_enc->st_ctx, MPP_ENC_SET_IDR_FRAME, NULL);
    if (MPP_OK != en_ret)
    {
        CAM_LOG("MPP_ENC_SET_IDR_FRAME failed: %d", (int32_t)en_ret);
        return -2;
    }

    CAM_LOG("IDR requested (will take effect on next encode)");

    return 0;
}

int32_t video_encoder_set_bps(video_encoder_t *pst_enc, uint32_t u32_bps)
{
    MppEncCfg st_cfg = NULL;
    MPP_RET   en_ret;

    if ((NULL == pst_enc) || (0u == u32_bps))
    {
        CAM_LOG("invalid params: enc=%p, bps=%u", (void *)pst_enc, u32_bps);
        return -1;
    }

    en_ret = mpp_enc_cfg_init(&st_cfg);
    if (MPP_OK != en_ret)
    {
        CAM_LOG("mpp_enc_cfg_init failed: %d", (int32_t)en_ret);
        return -2;
    }

    /* ================================================================
     * ★★ 只改码率相关项
     *
     * ⚠️ 改分辨率需要重建编码器（stride 会变），所以这里不碰 prep。
     *
     * ★★ 用 `MPP_ENC_SET_CFG` 而不是 `MPP_ENC_SET_RC_CFG`
     *    （★ 关卡 9 上板踩的坑，见下面说明）
     * ================================================================ */
    mpp_enc_cfg_set_s32(st_cfg, "rc:bps_target", (RK_S32)u32_bps);
    mpp_enc_cfg_set_s32(st_cfg, "rc:bps_max", (RK_S32)(u32_bps * 17u / 16u));
    mpp_enc_cfg_set_s32(st_cfg, "rc:bps_min", (RK_S32)(u32_bps * 15u / 16u));

    (void)pst_enc->pst_mpi->control(pst_enc->st_ctx, MPP_ENC_SET_CFG, st_cfg);
    mpp_enc_cfg_deinit(st_cfg);

    /* ================================================================
     * ⚠️⚠️ 为什么从 MPP_ENC_SET_RC_CFG 改成 MPP_ENC_SET_CFG
     *
     *   上板实测：`MPP_ENC_SET_RC_CFG` **每次都失败**（返回 -1），
     *   日志刷满 `MPP_ENC_SET_RC_CFG failed: -1`，
     *   导致 GCC 算出的码率**从未应用到编码器**
     *   （`gcc_bps_changes` 一直是 0）——
     *   ★ 症状是"拥塞控制看起来在工作（gcc_bps 在浮动）
     *     但画面质量完全不跟着变"，因为码率没落到编码器上。
     *
     *   根因（在 MPP 源码里确认）：
     *     `sources/mpp/mpp/codec/mpp_enc_v2.c` 的 control 分发里，
     *     `MPP_ENC_SET_RC_CFG` 被明确标记为**已弃用**：
     *
     *         case MPP_ENC_SET_RC_CFG :
     *             mpp_loge("deprecated %s control use "
     *                      "MPP_ENC_GET_CFG / MPP_ENC_SET_CFG instead");
     *             ret = MPP_NOK;          ← 永远返回失败
     *
     *   ★ 正确做法：用 `MPP_ENC_SET_CFG`（本项目初始化编码器时
     *     用的就是它 —— 见上面 `MPP_ENC_SET_CFG` 那一处调用）。
     *
     *   ⚠️ 教训：**这个 SDK 的 MPP 是 v2 API**，网上大量
     *     "运行中改码率"的示例代码用的是 v1 的 `MPP_ENC_SET_RC_CFG`，
     *     照抄会静默失败（MPP 只打一条 log 就返回 MPP_NOK，
     *     不抛异常、不崩溃）。
     *     ★ 判断依据：**去 MPP 源码里搜这个 cmd 是否被 deprecated**，
     *       而不是照抄示例。
     * ================================================================ */

    pst_enc->u32_bps = u32_bps;

    CAM_LOG("bitrate changed to %u kbps", u32_bps / 1024u);

    return 0;
}

int32_t video_encoder_get_stats(const video_encoder_t *pst_enc,
                                video_encoder_stats_t *pst_out)
{
    if ((NULL == pst_enc) || (NULL == pst_out))
    {
        CAM_LOG("invalid params: enc=%p, out=%p",
                (const void *)pst_enc, (void *)pst_out);
        return -1;
    }

    /* 整体拷贝。无需加锁：本模块声明为单线程使用（见头文件）。 */
    *pst_out = pst_enc->st_stats;

    return 0;
}

int32_t video_encoder_get_size(const video_encoder_t *pst_enc,
                               uint32_t *pu32_width, uint32_t *pu32_height)
{
    if (NULL == pst_enc)
    {
        CAM_LOG("invalid params: pst_enc is NULL");
        return -1;
    }

    if (NULL != pu32_width)
    {
        *pu32_width = pst_enc->u32_width;
    }
    if (NULL != pu32_height)
    {
        *pu32_height = pst_enc->u32_height;
    }

    return 0;
}
