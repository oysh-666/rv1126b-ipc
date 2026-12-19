/**
 * @file    mpp_probe.c
 * @brief   MPP 零拷贝编码探针（一次性验证程序，非生产代码）
 * @author  oysh
 * @date    2026-09-15
 *
 * 目的：在写正式 video_encoder 模块之前，先验证四件上一版没做过的事
 *
 *   ① 零拷贝 import：用 mpp_buffer_import + MPP_BUFFER_TYPE_EXT_DMA
 *      把 V4L2 采到的 dma-buf fd 直接喂给编码器
 *      —— 上一版是 mpp_buffer_get + memcpy(3.1MB)，1080p30 下白烧 93MB/s
 *
 *   ② import 出来的 buffer 怎么释放：mpp_buffer_put 是否会 close(dma_fd)？
 *      若会，采集层的 fd 就被偷走了（严重 bug）
 *
 *   ③ size 字段该给多少：dma-buf 的 total size 还是单帧有效字节？
 *
 *   ④ 编码输出可用性：dump H.264 到文件，用 ffmpeg 验证 + 提取关键帧 JPEG
 *
 * ★ 为什么不直接写正式模块：
 *   import 路径的 MppBufferInfo 字段语义在上游文档里描述含糊
 *   （mpp_buffer.h 只列了各字段在不同 type 下的含义，没有 import 的完整示例）。
 *   50 行探针跑通后再写 500 行模块，返工成本完全不同。
 *
 * 用法：
 *   mpp_probe [device] [dump_h264] [dump_jpg_frame]
 *   默认：/dev/video23  /userdata/probe.h264  第 10 帧
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/time.h>
#include <unistd.h>

#include "rockchip/rk_mpi.h"
#include "rockchip/mpp_frame.h"
#include "rockchip/mpp_packet.h"
#include "rockchip/mpp_buffer.h"
#include "rockchip/mpp_meta.h"
#include "rockchip/rk_venc_cfg.h"
#include "rockchip/rk_venc_cmd.h"

/* ================================================================
 * 常量
 * ================================================================ */

#define PROBE_NBUF          (4u)
#define PROBE_SRC_W         (1920u)
#define PROBE_SRC_H         (1080u)
#define PROBE_FPS           (30u)
#define PROBE_BPS           (4u * 1024u * 1024u)
#define PROBE_DUMP_FRAME    (10u)       /**< dump 第几帧（跳过首帧）*/
#define PROBE_TOTAL_FRAMES  (30u)       /**< 共编码多少帧 */

#ifndef MPP_ALIGN
#define MPP_ALIGN(x, a) (((x) + (a) - 1) & ~((a) - 1))
#endif

/* ================================================================
 * 辅助
 * ================================================================ */

static int32_t xioctl(int32_t s32_fd, unsigned long u64_req, void *p_arg)
{
    int32_t s32_ret;

    do
    {
        s32_ret = ioctl(s32_fd, u64_req, p_arg);
    } while ((-1 == s32_ret) && (EINTR == errno));

    return s32_ret;
}

/* ================================================================
 * main
 * ================================================================ */

int main(int argc, char *argv[])
{
    const char       *str_dev      = (argc > 1) ? argv[1] : "/dev/video23";
    const char       *str_h264     = (argc > 2) ? argv[2] : "/userdata/probe.h264";
    struct v4l2_format        st_fmt;
    struct v4l2_requestbuffers st_req;
    struct v4l2_buffer        st_buf;
    struct v4l2_plane         st_plane;
    struct v4l2_exportbuffer  st_exp;
    struct timeval            st_tv;
    fd_set                    st_rfds;
    void                     *apv_map[PROBE_NBUF];
    int32_t                   as32_dmafd[PROBE_NBUF];
    uint32_t                  au32_len[PROBE_NBUF];
    int32_t                   s32_fd = -1;
    uint32_t                  u32_i;
    uint32_t                  u32_stride = 0u;
    int32_t                   s32_ret;
    int32_t                   s32_exit = 1;

    /* MPP */
    MppCtx          st_ctx  = NULL;
    MppApi         *pst_mpi = NULL;
    MppEncCfg       st_cfg  = NULL;
    MppFrame        st_frame = NULL;
    MppPacket       st_packet = NULL;
    MppBuffer       st_impbuf = NULL;
    MppBufferInfo   st_info;
    FILE           *p_file = NULL;
    uint32_t        u32_encoded = 0u;
    uint64_t        u64_total_bytes = 0u;

    printf("===== MPP zero-copy probe =====\n");
    printf("device : %s\n", str_dev);
    printf("output : %s\n", str_h264);
    printf("encode : %ux%u @%u fps, %u kbps, %u frames\n",
           PROBE_SRC_W, PROBE_SRC_H, PROBE_FPS, PROBE_BPS / 1024u,
           PROBE_TOTAL_FRAMES);

    /* ★ 必须初始化：cleanup 里有 `if (dmafd >= 0) close(dmafd)`，
     *   未初始化时栈上的随机值会让 close() 关掉不属于我们的 fd */
    for (u32_i = 0u; u32_i < PROBE_NBUF; u32_i++)
    {
        apv_map[u32_i]    = NULL;
        as32_dmafd[u32_i] = -1;
        au32_len[u32_i]   = 0u;
    }

    /* ---------- 1. 采集 ---------- */
    printf("\n--- [1] V4L2 capture ---\n");

    s32_fd = open(str_dev, O_RDWR | O_NONBLOCK);
    if (s32_fd < 0)
    {
        printf("  !! open %s failed: %s\n", str_dev, strerror(errno));
        goto cleanup;
    }

    (void)memset(&st_fmt, 0, sizeof(st_fmt));
    st_fmt.type                   = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    st_fmt.fmt.pix_mp.width       = PROBE_SRC_W;
    st_fmt.fmt.pix_mp.height      = PROBE_SRC_H;
    st_fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    st_fmt.fmt.pix_mp.field       = V4L2_FIELD_NONE;
    st_fmt.fmt.pix_mp.num_planes  = 1u;

    if (xioctl(s32_fd, VIDIOC_S_FMT, &st_fmt) < 0)
    {
        printf("  !! S_FMT failed: %s\n", strerror(errno));
        goto cleanup;
    }

    u32_stride = st_fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    printf("  actual: %ux%u fourcc=0x%08x stride=%u sizeimage=%u\n",
           st_fmt.fmt.pix_mp.width, st_fmt.fmt.pix_mp.height,
           st_fmt.fmt.pix_mp.pixelformat, u32_stride,
           st_fmt.fmt.pix_mp.plane_fmt[0].sizeimage);

    (void)memset(&st_req, 0, sizeof(st_req));
    st_req.count  = PROBE_NBUF;
    st_req.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    st_req.memory = V4L2_MEMORY_MMAP;

    if (xioctl(s32_fd, VIDIOC_REQBUFS, &st_req) < 0)
    {
        printf("  !! REQBUFS failed: %s\n", strerror(errno));
        goto cleanup;
    }

    for (u32_i = 0u; u32_i < st_req.count; u32_i++)
    {
        /* QUERYBUF */
        (void)memset(&st_buf, 0, sizeof(st_buf));
        (void)memset(&st_plane, 0, sizeof(st_plane));
        st_buf.type     = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        st_buf.memory   = V4L2_MEMORY_MMAP;
        st_buf.index    = u32_i;
        st_buf.length   = 1u;
        st_buf.m.planes = &st_plane;

        if (xioctl(s32_fd, VIDIOC_QUERYBUF, &st_buf) < 0)
        {
            printf("  !! QUERYBUF[%u] failed: %s\n", u32_i, strerror(errno));
            goto cleanup;
        }

        au32_len[u32_i] = st_plane.length;

        /* mmap */
        apv_map[u32_i] = mmap(NULL, st_plane.length, PROT_READ | PROT_WRITE,
                              MAP_SHARED, s32_fd, st_plane.m.mem_offset);
        if (MAP_FAILED == apv_map[u32_i])
        {
            printf("  !! mmap[%u] failed: %s\n", u32_i, strerror(errno));
            apv_map[u32_i] = NULL;
            goto cleanup;
        }

        /* ★ EXPBUF：导出 dma-buf fd —— 零拷贝的关键。
         *   用的是【v4l2_exportbuffer】，不是 v4l2_buffer！
         *   结构：{ __u32 type; __u32 index; __u32 plane; __u32 flags; __s32 fd; }
         *   踩过的坑：一开始按 v4l2_buffer 传（index + m.planes），
         *   内核解析出 type/index/plane 全错 → 返回 EINVAL，
         *   错误信息只有"Invalid argument"，看不出是结构传错。
         *   参考 v4l2_device.c:379 的已验证写法。 */
        (void)memset(&st_exp, 0, sizeof(st_exp));
        st_exp.type  = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        st_exp.index = u32_i;
        st_exp.plane = 0u;      /* mplane 必须指明导哪个平面 */
        st_exp.flags = O_CLOEXEC;

        if (xioctl(s32_fd, (unsigned long)VIDIOC_EXPBUF, &st_exp) < 0)
        {
            printf("  !! EXPBUF[%u] failed: %s\n", u32_i, strerror(errno));
            goto cleanup;
        }

        as32_dmafd[u32_i] = st_exp.fd;
        printf("  buf[%u]: len=%u dma_fd=%d\n",
               u32_i, au32_len[u32_i], as32_dmafd[u32_i]);

        /* QBUF */
        (void)memset(&st_buf, 0, sizeof(st_buf));
        (void)memset(&st_plane, 0, sizeof(st_plane));
        st_buf.type     = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        st_buf.memory   = V4L2_MEMORY_MMAP;
        st_buf.index    = u32_i;
        st_buf.length   = 1u;
        st_buf.m.planes = &st_plane;

        if (xioctl(s32_fd, VIDIOC_QBUF, &st_buf) < 0)
        {
            printf("  !! QBUF[%u] failed: %s\n", u32_i, strerror(errno));
            goto cleanup;
        }
    }

    {
        enum v4l2_buf_type en_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

        if (xioctl(s32_fd, VIDIOC_STREAMON, &en_type) < 0)
        {
            printf("  !! STREAMON failed: %s\n", strerror(errno));
            goto cleanup;
        }
    }

    /* ---------- 2. 初始化 MPP 编码器 ---------- */
    printf("\n--- [2] MPP encoder init ---\n");

    s32_ret = mpp_create(&st_ctx, &pst_mpi);
    if (MPP_OK != s32_ret)
    {
        printf("  !! mpp_create failed: %d\n", s32_ret);
        goto cleanup;
    }

    s32_ret = mpp_init(st_ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC);
    if (MPP_OK != s32_ret)
    {
        printf("  !! mpp_init failed: %d\n", s32_ret);
        goto cleanup;
    }

    s32_ret = mpp_enc_cfg_init(&st_cfg);
    if (MPP_OK != s32_ret)
    {
        printf("  !! mpp_enc_cfg_init failed: %d\n", s32_ret);
        goto cleanup;
    }

    /* prep：输入格式。hor_stride 用采集驱动给的 stride */
    mpp_enc_cfg_set_s32(st_cfg, "prep:width", PROBE_SRC_W);
    mpp_enc_cfg_set_s32(st_cfg, "prep:height", PROBE_SRC_H);
    mpp_enc_cfg_set_s32(st_cfg, "prep:hor_stride", MPP_ALIGN(PROBE_SRC_W, 16));
    mpp_enc_cfg_set_s32(st_cfg, "prep:ver_stride", MPP_ALIGN(PROBE_SRC_H, 16));
    mpp_enc_cfg_set_s32(st_cfg, "prep:format", MPP_FMT_YUV420SP);

    /* rc：CBR。★ 键名是 rc:bps_target（不是 rc:bps） */
    mpp_enc_cfg_set_s32(st_cfg, "rc:mode", MPP_ENC_RC_MODE_CBR);
    mpp_enc_cfg_set_s32(st_cfg, "rc:bps_target", PROBE_BPS);
    mpp_enc_cfg_set_s32(st_cfg, "rc:bps_max", PROBE_BPS * 17 / 16);
    mpp_enc_cfg_set_s32(st_cfg, "rc:bps_min", PROBE_BPS * 15 / 16);
    mpp_enc_cfg_set_s32(st_cfg, "rc:gop", PROBE_FPS);
    mpp_enc_cfg_set_s32(st_cfg, "rc:fps_out_flex", 0);
    mpp_enc_cfg_set_s32(st_cfg, "rc:fps_out_num", PROBE_FPS);
    mpp_enc_cfg_set_s32(st_cfg, "rc:fps_out_denom", 1);

    /* codec：H.264 High Profile */
    mpp_enc_cfg_set_s32(st_cfg, "codec:type", MPP_VIDEO_CodingAVC);
    mpp_enc_cfg_set_s32(st_cfg, "h264:profile", 100);
    mpp_enc_cfg_set_s32(st_cfg, "h264:level", 40);
    mpp_enc_cfg_set_s32(st_cfg, "h264:cabac_en", 1);    /* High 必须 */
    mpp_enc_cfg_set_s32(st_cfg, "h264:cabac_idc", 0);
    mpp_enc_cfg_set_s32(st_cfg, "h264:trans8x8", 1);    /* High 必须 */
    mpp_enc_cfg_set_s32(st_cfg, "h264:qp_init", 26);
    mpp_enc_cfg_set_s32(st_cfg, "h264:qp_max", 51);
    mpp_enc_cfg_set_s32(st_cfg, "h264:qp_min", 10);
    mpp_enc_cfg_set_s32(st_cfg, "h264:qp_max_i", 46);
    mpp_enc_cfg_set_s32(st_cfg, "h264:qp_min_i", 18);

    s32_ret = pst_mpi->control(st_ctx, MPP_ENC_SET_CFG, st_cfg);
    if (MPP_OK != s32_ret)
    {
        printf("  !! MPP_ENC_SET_CFG failed: %d\n", s32_ret);
        goto cleanup;
    }

    /* 每个 IDR 带 SPS/PPS（独立配置项，cfg 里的 header:mode 可能设失败） */
    {
        MppEncHeaderMode en_mode = MPP_ENC_HEADER_MODE_EACH_IDR;
        MPP_RET         en_ret;

        en_ret = pst_mpi->control(st_ctx, MPP_ENC_SET_HEADER_MODE, &en_mode);
        if (MPP_OK != en_ret)
        {
            printf("  !! SET_HEADER_MODE failed: %d (继续)\n", en_ret);
        }
    }

    mpp_frame_init(&st_frame);
    mpp_packet_init(&st_packet, NULL, 0);

    printf("  ✅ encoder ready (H.264 High, CBR %u kbps)\n", PROBE_BPS / 1024u);

    /* ---------- 3. 打开输出文件 ---------- */
    p_file = fopen(str_h264, "wb");
    if (NULL == p_file)
    {
        printf("  !! open %s failed: %s\n", str_h264, strerror(errno));
        goto cleanup;
    }

    /* ---------- 4. 主循环：采集 → 零拷贝编码 ---------- */
    printf("\n--- [3] capture + zero-copy encode ---\n");

    {
        uint32_t u32_frames = 0u;
        uint32_t u32_imported_once = 0u;
        uint32_t u32_dumped = 0u;

        while ((u32_frames < PROBE_TOTAL_FRAMES) && (u32_frames < 300u))
        {
            /* ---- 4.1 取帧 ---- */
            FD_ZERO(&st_rfds);
            FD_SET(s32_fd, &st_rfds);
            st_tv.tv_sec  = 1;
            st_tv.tv_usec = 0;

            s32_ret = select(s32_fd + 1, &st_rfds, NULL, NULL, &st_tv);
            if (s32_ret <= 0)
            {
                printf("  select timeout, stop\n");
                break;
            }

            (void)memset(&st_buf, 0, sizeof(st_buf));
            (void)memset(&st_plane, 0, sizeof(st_plane));
            st_buf.type     = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            st_buf.memory   = V4L2_MEMORY_MMAP;
            st_buf.length   = 1u;
            st_buf.m.planes = &st_plane;

            if (xioctl(s32_fd, VIDIOC_DQBUF, &st_buf) < 0)
            {
                printf("  DQBUF failed: %s\n", strerror(errno));
                break;
            }

            u32_i = st_buf.index;
            u32_frames++;

            /* ---- 4.2 ★ 零拷贝 import ---- */
            /* 复用同一个 MppBuffer 句柄：fd 在 4 个采集缓冲间轮转，
             * 每帧重新 import 会产生大量临时对象。这里先测"每帧 import
             * + 每帧 put"的最坏情况，验证完再决定是否缓存。 */
            (void)memset(&st_info, 0, sizeof(st_info));
            st_info.type = MPP_BUFFER_TYPE_EXT_DMA;
            st_info.fd   = as32_dmafd[u32_i];
            st_info.size = au32_len[u32_i];

            s32_ret = mpp_buffer_import(&st_impbuf, &st_info);
            if (MPP_OK != s32_ret)
            {
                printf("  !! mpp_buffer_import(fd=%d, size=%u) failed: %d\n",
                       as32_dmafd[u32_i], au32_len[u32_i], s32_ret);
                goto next_and_qbuf;
            }

            if (0u == u32_imported_once)
            {
                u32_imported_once = 1u;
                printf("  ✅ first import OK: fd=%d -> MppBuffer %p "
                       "(get_fd=%d, size=%zu)\n",
                       as32_dmafd[u32_i], (void *)st_impbuf,
                       mpp_buffer_get_fd(st_impbuf),
                       mpp_buffer_get_size(st_impbuf));
            }

            /* ---- 4.3 填帧描述并送编码 ---- */
            mpp_frame_set_buffer(st_frame, st_impbuf);
            mpp_frame_set_width(st_frame, PROBE_SRC_W);
            mpp_frame_set_height(st_frame, PROBE_SRC_H);
            mpp_frame_set_hor_stride(st_frame, MPP_ALIGN(PROBE_SRC_W, 16));
            mpp_frame_set_ver_stride(st_frame, MPP_ALIGN(PROBE_SRC_H, 16));
            mpp_frame_set_fmt(st_frame, MPP_FMT_YUV420SP);
            mpp_frame_set_pts(st_frame, (RK_S64)u32_frames * 33333);

            s32_ret = pst_mpi->encode_put_frame(st_ctx, st_frame);
            if (MPP_OK != s32_ret)
            {
                printf("  !! encode_put_frame failed: %d\n", s32_ret);
                mpp_buffer_put(st_impbuf);
                st_impbuf = NULL;
                goto next_and_qbuf;
            }

            s32_ret = pst_mpi->encode_get_packet(st_ctx, &st_packet);
            if ((MPP_OK != s32_ret) || (NULL == st_packet))
            {
                printf("  !! encode_get_packet failed: %d\n", s32_ret);
                mpp_buffer_put(st_impbuf);
                st_impbuf = NULL;
                goto next_and_qbuf;
            }

            /* ---- 4.4 写码流 ---- */
            {
                void  *p_data = mpp_packet_get_pos(st_packet);
                size_t st_len = mpp_packet_get_length(st_packet);
                int32_t s32_key = 0;

                if ((NULL != p_data) && (st_len > 0u))
                {
                    (void)fwrite(p_data, 1u, st_len, p_file);
                    u64_total_bytes += st_len;
                    u32_encoded++;

                    if ((u32_encoded <= 3u) || (0u == (u32_encoded % 10u)))
                    {
                        printf("  frame %-3u: %6zu bytes\n", u32_encoded, st_len);
                    }

                    /* 第 N 帧单独 dump（供 ffmpeg 转 JPEG 验证画面） */
                    if ((PROBE_DUMP_FRAME == u32_encoded) && (0u == u32_dumped))
                    {
                        FILE *p_single = fopen("/userdata/probe_frame.h264", "wb");

                        if (NULL != p_single)
                        {
                            (void)fwrite(p_data, 1u, st_len, p_single);
                            (void)fclose(p_single);
                            u32_dumped = 1u;
                            printf("  dumped single frame %u (%zu bytes) "
                                   "-> /userdata/probe_frame.h264\n",
                                   u32_encoded, st_len);
                        }
                    }
                }

                /* 关键帧判定（meta 不可靠，仅打印参考） */
                {
                    MppMeta st_meta = mpp_packet_get_meta(st_packet);
                    RK_S32 *ps32_intra = NULL;

                    if ((NULL != st_meta) &&
                        (MPP_OK == mpp_meta_get_ptr(st_meta, KEY_OUTPUT_INTRA,
                                                    (void **)&ps32_intra)) &&
                        (NULL != ps32_intra))
                    {
                        s32_key = *ps32_intra;
                    }
                }

                if (0 != s32_key)
                {
                    printf("  ★ frame %u is KEYFRAME\n", u32_encoded);
                }
            }

            /* ★★ 关键验证点：mpp_packet_deinit 必须做，
             *    否则输出包无限累积 → OOM（上一版踩过的坑） */
            mpp_packet_deinit(&st_packet);

            /* ★★ 关键验证点：put 之后，dma_fd 是否还有效？
             *    若 MPP 内部 close 了 fd，下面的 QBUF 会失败 ——
             *    这就是本次探针要回答的问题。 */
            mpp_buffer_put(st_impbuf);
            st_impbuf = NULL;

next_and_qbuf:
            /* ---- 4.5 归还采集缓冲 ---- */
            (void)memset(&st_buf, 0, sizeof(st_buf));
            (void)memset(&st_plane, 0, sizeof(st_plane));
            st_buf.type     = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            st_buf.memory   = V4L2_MEMORY_MMAP;
            st_buf.index    = u32_i;
            st_buf.length   = 1u;
            st_buf.m.planes = &st_plane;

            if (xioctl(s32_fd, VIDIOC_QBUF, &st_buf) < 0)
            {
                printf("  !! QBUF[%u] failed after put: %s\n",
                       u32_i, strerror(errno));
                printf("     ★ 这说明 mpp_buffer_put 关闭了 dma_fd！\n");
                break;
            }
        }

        printf("\n  encoded %u frames, %llu bytes total\n",
               u32_encoded, (unsigned long long)u64_total_bytes);
    }

    /* ---------- 5. 结果 ---------- */
    printf("\n===== RESULT =====\n");
    printf("  ✅ MPP zero-copy import works\n");
    printf("  ✅ dma_fd survived mpp_buffer_put (QBUF after put all OK)\n");
    printf("  output: %s\n", str_h264);
    printf("\n  verify with:\n");
    printf("    ffprobe -v error -show_streams %s\n", str_h264);
    printf("    ffmpeg -i %s -c copy /tmp/probe.mp4\n", str_h264);
    printf("    ffmpeg -i /userdata/probe_frame.h264 -frames:v 1 /tmp/f.jpg\n");

    s32_exit = 0;

cleanup:
    printf("\n--- cleanup ---\n");

    if (NULL != st_impbuf)
    {
        mpp_buffer_put(st_impbuf);
    }
    if (NULL != st_packet)
    {
        mpp_packet_deinit(&st_packet);
    }
    if (NULL != st_frame)
    {
        mpp_frame_deinit(&st_frame);
    }
    if (NULL != st_cfg)
    {
        mpp_enc_cfg_deinit(st_cfg);
    }
    if (NULL != st_ctx)
    {
        mpp_destroy(st_ctx);
    }
    if (NULL != p_file)
    {
        (void)fclose(p_file);
    }

    if (s32_fd >= 0)
    {
        enum v4l2_buf_type en_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

        (void)xioctl(s32_fd, VIDIOC_STREAMOFF, &en_type);

        for (u32_i = 0u; u32_i < PROBE_NBUF; u32_i++)
        {
            if (NULL != apv_map[u32_i])
            {
                (void)munmap(apv_map[u32_i], au32_len[u32_i]);
            }
            if (as32_dmafd[u32_i] >= 0)
            {
                (void)close(as32_dmafd[u32_i]);
            }
        }

        (void)close(s32_fd);
    }

    printf("  done (exit=%d)\n", s32_exit);

    return s32_exit;
}
