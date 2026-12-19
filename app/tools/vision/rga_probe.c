/**
 * @file    rga_probe.c
 * @brief   RGA 缩放能力探针（一次性验证程序，非生产代码）
 * @author  oysh
 * @date    2026-09-15
 *
 * 目的：在写正式 scaler 模块之前，先验证三件事
 *   ① librga 能否加载、/dev/rga 能否打开
 *   ② 1920x1080 NV12 --RGA--> 160x90 能否跑通（缩放比 1/12）
 *   ③ RGA 结果与 CPU 降采样是否一致（验证 wstride 处理正确）
 *
 * ★ 为什么本程序自包含（不复用 app/lib 下的模块）：
 *   它是探针，必须把"变量"降到最少。任何来自项目模块的失败都会
 *   干扰归因（是 RGA 的问题，还是采集层的问题？）。验证通过后
 *   本程序即可删除，正式实现走 scaler 模块。
 *
 * 用法：
 *   rga_probe [device]
 *   默认 /dev/video23（rkisp_mainpath）
 *
 * 输出：
 *   /tmp/rga_out.nv12   RGA 缩放结果（160x90 NV12，只用前面 Y 部分）
 *   /tmp/cpu_out.gray   CPU 降采样结果（160x90 灰度），用于对比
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

#include "im2d.h"
#include "rga.h"

/* ================================================================
 * 常量
 * ================================================================ */

#define PROBE_NBUF          (4u)
#define PROBE_SRC_W         (1920u)
#define PROBE_SRC_H         (1080u)
#define PROBE_DST_W         (160u)
#define PROBE_DST_H         (90u)

#define PROBE_OUT_RGA       "/tmp/rga_out.nv12"
#define PROBE_OUT_CPU       "/tmp/cpu_out.gray"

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

static void dump_u8(const char *str_path, const uint8_t *pu8_data, size_t st_len)
{
    FILE *p_file = fopen(str_path, "wb");

    if (NULL == p_file)
    {
        printf("  !! open %s failed: %s\n", str_path, strerror(errno));
        return;
    }

    if (st_len != fwrite(pu8_data, 1u, st_len, p_file))
    {
        printf("  !! fwrite %s short\n", str_path);
    }

    (void)fclose(p_file);
    printf("  dumped %zu bytes -> %s\n", st_len, str_path);
}

/**
 * @brief   CPU 参考降采样（5 点采样，与旧项目 cam_motion 同算法）
 * @note    ★ 用 u32_stride 做行距，不假设 stride == width
 */
static void cpu_downsample(const uint8_t *pu8_y, uint32_t u32_stride,
                           uint32_t u32_w, uint32_t u32_h,
                           uint8_t *pu8_out, uint32_t u32_dw, uint32_t u32_dh)
{
    uint32_t u32_bw = u32_w / u32_dw;
    uint32_t u32_bh = u32_h / u32_dh;
    uint32_t u32_dx;
    uint32_t u32_dy;

    for (u32_dy = 0u; u32_dy < u32_dh; u32_dy++)
    {
        for (u32_dx = 0u; u32_dx < u32_dw; u32_dx++)
        {
            uint32_t u32_x0 = u32_dx * u32_bw;
            uint32_t u32_y0 = u32_dy * u32_bh;
            uint32_t u32_sx1 = u32_x0 + u32_bw / 2u;
            uint32_t u32_sx2 = u32_x0 + u32_bw - 1u;
            uint32_t u32_sy1 = u32_y0 + u32_bh / 2u;
            uint32_t u32_sy2 = u32_y0 + u32_bh - 1u;
            uint32_t u32_sum = 0u;

            u32_sum += pu8_y[u32_y0 * u32_stride + u32_x0];
            u32_sum += pu8_y[u32_y0 * u32_stride + u32_sx2];
            u32_sum += pu8_y[u32_sy2 * u32_stride + u32_x0];
            u32_sum += pu8_y[u32_sy2 * u32_stride + u32_sx2];
            u32_sum += pu8_y[u32_sy1 * u32_stride + u32_sx1];

            pu8_out[u32_dy * u32_dw + u32_dx] = (uint8_t)(u32_sum / 5u);
        }
    }

    return;
}

/* ================================================================
 * main
 * ================================================================ */

int main(int argc, char *argv[])
{
    const char       *str_dev = (argc > 1) ? argv[1] : "/dev/video23";
    struct v4l2_format        st_fmt;
    struct v4l2_requestbuffers st_req;
    struct v4l2_buffer        st_buf;
    struct v4l2_plane         st_plane;
    struct v4l2_capability    st_cap;
    struct timeval            st_tv;
    fd_set                    st_rfds;
    im_handle_param_t         st_src_param;
    im_handle_param_t         st_dst_param;
    void                     *apv_map[PROBE_NBUF];
    uint32_t                  au32_len[PROBE_NBUF];
    int32_t                   s32_fd = -1;
    uint32_t                  u32_i;
    uint32_t                  u32_stride = 0u;
    uint32_t                  u32_planes = 0u;
    int32_t                   s32_ret;
    int32_t                   s32_exit = 1;

    /* RGA 相关 */
    uint8_t                  *pu8_dst_rga = NULL;
    uint8_t                  *pu8_dst_cpu = NULL;
    rga_buffer_handle_t       u32_src_handle = 0u;
    rga_buffer_handle_t       u32_dst_handle = 0u;
    rga_buffer_t              st_src_buf;
    rga_buffer_t              st_dst_buf;
    rga_buffer_t              st_pat_buf;
    im_rect                   st_src_rect;
    im_rect                   st_dst_rect;
    im_rect                   st_pat_rect;
    IM_STATUS                 en_status;
    const char               *str_info;
    const uint8_t            *pu8_y;
    uint32_t                  u32_diff_max = 0u;
    uint64_t                  u64_diff_sum = 0u;
    uint32_t                  u32_diff_cnt = 0u;
    uint32_t                  u32_dx;
    uint32_t                  u32_dy;

    printf("===== RGA probe =====\n");
    printf("device   : %s\n", str_dev);
    printf("scale    : %ux%u -> %ux%u (1/%u)\n",
           PROBE_SRC_W, PROBE_SRC_H, PROBE_DST_W, PROBE_DST_H,
           PROBE_SRC_W / PROBE_DST_W);

    /* ---------- 0. 打印 RGA 硬件能力 ---------- */
    printf("\n--- [0] RGA hardware info ---\n");
    str_info = querystring(RGA_VENDOR);
    printf("  vendor      : %s\n", (NULL != str_info) ? str_info : "(null)");
    str_info = querystring(RGA_VERSION);
    printf("  version     : %s\n", (NULL != str_info) ? str_info : "(null)");
    str_info = querystring(RGA_SCALE_LIMIT);
    printf("  scale limit : %s\n", (NULL != str_info) ? str_info : "(null)");
    str_info = querystring(RGA_MAX_INPUT);
    printf("  max input   : %s\n", (NULL != str_info) ? str_info : "(null)");

    /* ---------- 1. 打开并配置 V4L2 ---------- */
    printf("\n--- [1] V4L2 capture %ux%u NV12 ---\n", PROBE_SRC_W, PROBE_SRC_H);

    s32_fd = open(str_dev, O_RDWR | O_NONBLOCK);
    if (s32_fd < 0)
    {
        printf("  !! open %s failed: %s\n", str_dev, strerror(errno));
        goto cleanup;
    }

    if (xioctl(s32_fd, VIDIOC_QUERYCAP, &st_cap) < 0)
    {
        printf("  !! QUERYCAP failed: %s\n", strerror(errno));
        goto cleanup;
    }

    if (0u == (st_cap.capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE))
    {
        printf("  !! not a MPLANE capture device\n");
        goto cleanup;
    }

    memset(&st_fmt, 0, sizeof(st_fmt));
    st_fmt.type                 = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    st_fmt.fmt.pix_mp.width     = PROBE_SRC_W;
    st_fmt.fmt.pix_mp.height    = PROBE_SRC_H;
    st_fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    st_fmt.fmt.pix_mp.field     = V4L2_FIELD_NONE;
    st_fmt.fmt.pix_mp.num_planes = 1u;

    if (xioctl(s32_fd, VIDIOC_S_FMT, &st_fmt) < 0)
    {
        printf("  !! S_FMT failed: %s\n", strerror(errno));
        goto cleanup;
    }

    /* ★ mplane 下 bytesperline 在 plane_fmt[0] 里，不在顶层 */
    u32_stride = st_fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    u32_planes = st_fmt.fmt.pix_mp.num_planes;
    printf("  actual   : %ux%u fourcc=0x%08x stride=%u planes=%u sizeimage=%u\n",
           st_fmt.fmt.pix_mp.width, st_fmt.fmt.pix_mp.height,
           st_fmt.fmt.pix_mp.pixelformat, u32_stride, u32_planes,
           st_fmt.fmt.pix_mp.plane_fmt[0].sizeimage);

    if (PROBE_SRC_W != st_fmt.fmt.pix_mp.width ||
        PROBE_SRC_H != st_fmt.fmt.pix_mp.height)
    {
        printf("  !! driver refused requested size\n");
        goto cleanup;
    }

    memset(&st_req, 0, sizeof(st_req));
    st_req.count  = PROBE_NBUF;
    st_req.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    st_req.memory = V4L2_MEMORY_MMAP;

    if (xioctl(s32_fd, VIDIOC_REQBUFS, &st_req) < 0)
    {
        printf("  !! REQBUFS failed: %s\n", strerror(errno));
        goto cleanup;
    }
    printf("  bufs     : %u\n", st_req.count);

    for (u32_i = 0u; u32_i < st_req.count; u32_i++)
    {
        memset(&st_buf, 0, sizeof(st_buf));
        memset(&st_plane, 0, sizeof(st_plane));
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
        apv_map[u32_i]  = mmap(NULL, st_plane.length, PROT_READ | PROT_WRITE,
                               MAP_SHARED, s32_fd, st_plane.m.mem_offset);
        if (MAP_FAILED == apv_map[u32_i])
        {
            printf("  !! mmap[%u] failed: %s\n", u32_i, strerror(errno));
            apv_map[u32_i] = NULL;
            goto cleanup;
        }

        memset(&st_buf, 0, sizeof(st_buf));
        memset(&st_plane, 0, sizeof(st_plane));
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

    /* ---------- 2. 抓一帧 ---------- */
    printf("\n--- [2] grab one frame ---\n");

    {
        uint32_t u32_got = 0u;
        uint32_t u32_try;

        for (u32_try = 0u; u32_try < 100u; u32_try++)
        {
            FD_ZERO(&st_rfds);
            FD_SET(s32_fd, &st_rfds);
            st_tv.tv_sec  = 1;
            st_tv.tv_usec = 0;

            s32_ret = select(s32_fd + 1, &st_rfds, NULL, NULL, &st_tv);
            if (s32_ret <= 0)
            {
                printf("  select timeout/err (try %u)\n", u32_try);
                continue;
            }

            memset(&st_buf, 0, sizeof(st_buf));
            memset(&st_plane, 0, sizeof(st_plane));
            st_buf.type     = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            st_buf.memory   = V4L2_MEMORY_MMAP;
            st_buf.length   = 1u;
            st_buf.m.planes = &st_plane;

            if (xioctl(s32_fd, VIDIOC_DQBUF, &st_buf) < 0)
            {
                continue;
            }

            u32_i  = st_buf.index;
            u32_got = 1u;
            printf("  got frame: index=%u bytesused=%u pts=%llu\n",
                   u32_i, st_plane.bytesused,
                   (unsigned long long)st_buf.timestamp.tv_sec);
            break;
        }

        if (0u == u32_got)
        {
            printf("  !! no frame grabbed\n");
            goto cleanup;
        }
    }

    pu8_y = (const uint8_t *)apv_map[u32_i];
    printf("  Y plane at %p, capacity=%u, stride=%u\n",
           (const void *)pu8_y, au32_len[u32_i], u32_stride);

    /* ---------- 3. RGA 缩放 ---------- */
    printf("\n--- [3] RGA resize ---\n");

    pu8_dst_rga = (uint8_t *)malloc((size_t)PROBE_DST_W * PROBE_DST_H * 3u / 2u);
    pu8_dst_cpu = (uint8_t *)malloc((size_t)PROBE_DST_W * PROBE_DST_H);
    if ((NULL == pu8_dst_rga) || (NULL == pu8_dst_cpu))
    {
        printf("  !! malloc failed\n");
        goto cleanup;
    }
    memset(pu8_dst_rga, 0, (size_t)PROBE_DST_W * PROBE_DST_H * 3u / 2u);
    memset(pu8_dst_cpu, 0, (size_t)PROBE_DST_W * PROBE_DST_H);

    /* 源：import 采集缓冲的 VA（DMA 内存，物理连续/IOMMU 可见）
     * ★ 纯 C 下没有 importbuffer_virtualaddr(va, size) —— 那个是 C++ 重载
     *   （见 im2d_buffer.h 被 #ifdef __cplusplus 包住的部分）。
     *   C 下只能用 (va, im_handle_param_t*)，参数里带 w/h/format。 */
    st_src_param.width  = PROBE_SRC_W;
    st_src_param.height = PROBE_SRC_H;
    st_src_param.format = RK_FORMAT_YCbCr_420_SP;

    u32_src_handle = importbuffer_virtualaddr((void *)pu8_y, &st_src_param);
    if (0u == u32_src_handle)
    {
        printf("  !! importbuffer_virtualaddr(src) failed\n");
        goto cleanup;
    }
    printf("  src handle = %u\n", u32_src_handle);

    /* ★ wstride 必须传驱动给的 stride，不能传 width —— 否则斜切 */
    st_src_buf = wrapbuffer_handle(u32_src_handle,
                                   (int32_t)PROBE_SRC_W, (int32_t)PROBE_SRC_H,
                                   RK_FORMAT_YCbCr_420_SP,
                                   (int32_t)u32_stride, (int32_t)PROBE_SRC_H);

    /* 目的：普通 malloc 内存，输出 NV12（只用其 Y 部分） */
    st_dst_param.width  = PROBE_DST_W;
    st_dst_param.height = PROBE_DST_H;
    st_dst_param.format = RK_FORMAT_YCbCr_420_SP;

    u32_dst_handle = importbuffer_virtualaddr((void *)pu8_dst_rga, &st_dst_param);
    if (0u == u32_dst_handle)
    {
        printf("  !! importbuffer_virtualaddr(dst) failed\n");
        goto cleanup;
    }
    printf("  dst handle = %u\n", u32_dst_handle);

    st_dst_buf = wrapbuffer_handle(u32_dst_handle,
                                   (int32_t)PROBE_DST_W, (int32_t)PROBE_DST_H,
                                   RK_FORMAT_YCbCr_420_SP,
                                   (int32_t)PROBE_DST_W, (int32_t)PROBE_DST_H);

    /* 校验：创建时自检（正式实现里失败即退出） */
    memset(&st_pat_buf, 0, sizeof(st_pat_buf));
    memset(&st_src_rect, 0, sizeof(st_src_rect));
    memset(&st_dst_rect, 0, sizeof(st_dst_rect));
    memset(&st_pat_rect, 0, sizeof(st_pat_rect));

    en_status = imcheck_t(st_src_buf, st_dst_buf, st_pat_buf,
                          st_src_rect, st_dst_rect, st_pat_rect, 0);
    printf("  imcheck_t   : %d (%s)\n", (int32_t)en_status,
           imStrError_t(en_status));

    /* 执行缩放：sync=1 阻塞等完成，插值用 AVERAGE（降采样原生支持） */
    en_status = imresize_t(st_src_buf, st_dst_buf, 0.0, 0.0,
                           IM_INTERP_AVERAGE, 1);
    printf("  imresize_t  : %d (%s)\n", (int32_t)en_status,
           imStrError_t(en_status));

    if (IM_STATUS_SUCCESS != en_status)
    {
        printf("  !! RGA resize FAILED\n");
        goto cleanup;
    }

    printf("  ✅ RGA resize OK\n");

    /* ---------- 4. CPU 参考实现 ---------- */
    printf("\n--- [4] CPU reference downsample ---\n");

    cpu_downsample(pu8_y, u32_stride, PROBE_SRC_W, PROBE_SRC_H,
                   pu8_dst_cpu, PROBE_DST_W, PROBE_DST_H);
    printf("  done\n");

    /* ---------- 5. 对比 ---------- */
    printf("\n--- [5] compare RGA vs CPU (Y plane) ---\n");

    for (u32_dy = 0u; u32_dy < PROBE_DST_H; u32_dy++)
    {
        for (u32_dx = 0u; u32_dx < PROBE_DST_W; u32_dx++)
        {
            uint32_t u32_idx = u32_dy * PROBE_DST_W + u32_dx;
            int32_t  s32_diff = (int32_t)pu8_dst_rga[u32_idx] -
                                (int32_t)pu8_dst_cpu[u32_idx];

            if (s32_diff < 0)
            {
                s32_diff = -s32_diff;
            }

            if ((uint32_t)s32_diff > u32_diff_max)
            {
                u32_diff_max = (uint32_t)s32_diff;
            }
            u64_diff_sum += (uint64_t)s32_diff;
            u32_diff_cnt++;

            /* 超过 8 视为不一致，打印前几个便于定位 */
            if ((s32_diff > 8) && (u32_diff_cnt <= 12u))
            {
                printf("  differ at (%u,%u): rga=%u cpu=%u diff=%d\n",
                       u32_dx, u32_dy, pu8_dst_rga[u32_idx],
                       pu8_dst_cpu[u32_idx], s32_diff);
            }
        }
    }

    printf("  samples    : %u\n", u32_diff_cnt);
    printf("  max diff   : %u\n", u32_diff_max);
    printf("  mean diff  : %.2f\n",
           (double)u64_diff_sum / (double)u32_diff_cnt);

    /* 平均值对比（整体亮度是否一致） */
    {
        uint64_t u64_sum_rga = 0u;
        uint64_t u64_sum_cpu = 0u;

        for (u32_dy = 0u; u32_dy < PROBE_DST_H; u32_dy++)
        {
            for (u32_dx = 0u; u32_dx < PROBE_DST_W; u32_dx++)
            {
                uint32_t u32_idx = u32_dy * PROBE_DST_W + u32_dx;

                u64_sum_rga += pu8_dst_rga[u32_idx];
                u64_sum_cpu += pu8_dst_cpu[u32_idx];
            }
        }

        printf("  mean RGA   : %.2f\n",
               (double)u64_sum_rga / (double)u32_diff_cnt);
        printf("  mean CPU   : %.2f\n",
               (double)u64_sum_cpu / (double)u32_diff_cnt);
    }

    /* ---------- 6. dump ---------- */
    printf("\n--- [6] dump ---\n");
    dump_u8(PROBE_OUT_RGA, pu8_dst_rga,
            (size_t)PROBE_DST_W * PROBE_DST_H * 3u / 2u);
    dump_u8(PROBE_OUT_CPU, pu8_dst_cpu,
            (size_t)PROBE_DST_W * PROBE_DST_H);

    printf("\n===== RESULT =====\n");
    if (u32_diff_max <= 8u)
    {
        printf("✅ PASS  RGA works, matches CPU reference (max diff %u)\n",
               u32_diff_max);
    }
    else
    {
        printf("⚠️  RGA ran but differs from CPU (max diff %u)\n",
               u32_diff_max);
        printf("    (插值算法不同会有差异，但 >8 需排查 stride/格式)\n");
    }
    s32_exit = 0;

cleanup:
    printf("\n--- cleanup ---\n");

    if (0u != u32_src_handle)
    {
        (void)releasebuffer_handle(u32_src_handle);
        printf("  released src handle\n");
    }
    if (0u != u32_dst_handle)
    {
        (void)releasebuffer_handle(u32_dst_handle);
        printf("  released dst handle\n");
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
        }

        (void)close(s32_fd);
        printf("  closed v4l2\n");
    }

    free(pu8_dst_rga);
    free(pu8_dst_cpu);

    return s32_exit;
}
