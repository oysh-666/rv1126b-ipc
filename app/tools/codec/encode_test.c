/**
 * @file    encode_test.c
 * @brief   视频编码端到端测试（板端）
 * @author  oysh
 * @date    2026-09-15
 *
 * 链路：
 *   采集线程 ──push──> 帧池 ──wait──> 编码线程
 *                                       ├─ video_encoder_encode  (MPP 零拷贝)
 *                                       └─ release               (立即归还)
 *              ↑
 *          AIQ（3A）—— 必须启动，否则画面极暗
 *
 * ★ 为什么要带 AIQ：
 *   实测对比（同一场景，都只跑 30 帧）：
 *     无 AIQ（mpp_probe）  : 亮度 29.7  ← sensor 停在极小曝光
 *     有 AIQ（capture_aiq）: 亮度 108.6
 *   编码器会"忠实地"编码它收到的暗画面 —— 码流结构完全正确，
 *   但人眼看到的是黑屏。这不是编码问题，是 3A 缺失。
 *   这也印证了 SDK 的架构选择：3A 必须与采集同进程。
 *
 * ★ 输入格式注意（行距对齐）：
 *   采集给的是 1920x1080 NV12，stride=1920（恰好 16 对齐）。
 *   若将来分辨率不是 16 的倍数（如 1080 宽），采集缓冲的 stride
 *   会被驱动对齐到 1088，而编码器要求的 hor_stride 也必须是 1088。
 *   本测试用 prep:hor_stride = ALIGN(width,16)，与 frame_buf.u32_stride
 *   的一致性由 video_encoder_encode 内部校验（不一致会返回 -1）。
 *
 * 用法：
 *   encode_test <dev> <w> <h> <fps> <frames> <bps_kbps> [dump_path]
 *   例：encode_test /dev/video23 1920 1080 30 300 4096 /userdata/enc.h264
 */

#define _GNU_SOURCE

#include "lib/media/frame/frame_pool.h"
#include "lib/hal/v4l2/v4l2.h"
#include "lib/log/cam_log.h"
#include "lib/hal/isp/aiq.h"
#include "lib/codec/video/video_encoder.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ================================================================
 * 测试参数
 * ================================================================ */

#define TEST_POOL_CAP       (6u)    /**< 帧池槽位（须 < 采集缓冲数）*/
#define TEST_BUF_CNT        (8u)    /**< 采集缓冲数 */
#define TEST_PROGRESS_EVERY (30u)   /**< 每多少帧打一行进度 */

/* ================================================================
 * 全局运行态
 * ================================================================ */

static volatile int32_t g_s32_running = 1;

static void on_sigterm(int s32_sig)
{
    (void)s32_sig;
    g_s32_running = 0;

    return;
}

/* ================================================================
 * 编码上下文
 * ================================================================ */

typedef struct
{
    frame_pool_t    *pst_pool;      /**< 帧池 */
    video_encoder_t *pst_enc;       /**< 编码器 */

    /* 统计 */
    atomic_uint      u32_consumed;  /**< 已消费帧数 */
    atomic_uint      u32_encode_fail;/**< 编码失败次数 */
} encode_ctx_t;

/* ================================================================
 * 码流 sink：写入文件（测试用）
 * ================================================================ */

static FILE   *g_p_h264 = NULL;
static uint64_t g_u64_bytes = 0u;
static uint32_t g_u32_out_frames = 0u;
static uint32_t g_u32_key_frames = 0u;

static int32_t on_stream(void *p_ctx, const video_stream_t *pst_stream)
{
    (void)p_ctx;

    if ((NULL == pst_stream) || (NULL == pst_stream->pu8_data) ||
        (0u == pst_stream->u32_size))
    {
        return 0;
    }

    if (NULL != g_p_h264)
    {
        size_t st_written;

        st_written = fwrite(pst_stream->pu8_data, 1u,
                            (size_t)pst_stream->u32_size, g_p_h264);
        if (st_written != (size_t)pst_stream->u32_size)
        {
            /* ★ 落盘失败只记账，不阻塞 —— 真实项目里这里是丢包或
             *   断开连接，不该让编码线程停下来 */
            CAM_LOG("write short: %zu/%u", st_written, pst_stream->u32_size);
        }
    }

    g_u64_bytes += pst_stream->u32_size;
    g_u32_out_frames++;

    if (0 != pst_stream->s32_is_key)
    {
        g_u32_key_frames++;
        printf("  [KEYFRAME] out#%u size=%u pts=%llu us\n",
               g_u32_out_frames, pst_stream->u32_size,
               (unsigned long long)pst_stream->u64_pts_us);
    }

    /* ★ 回调里只做落盘与记账：不得阻塞。
     *   真实项目应在此投递到 RTP/RTSP 的发送队列。 */
    return 0;
}

/* ================================================================
 * 编码线程
 * ================================================================ */

static void *encode_thread_fn(void *p_arg)
{
    encode_ctx_t *pst_ctx = (encode_ctx_t *)p_arg;
    frame_t      *pst_frame;
    frame_buf_t   st_buf;
    uint32_t      u32_seen = 0u;

    (void)pthread_setname_np(pthread_self(), "cam_encode");

    CAM_LOG("encode thread started");

    while (0 != g_s32_running)
    {
        pst_frame = frame_pool_wait(pst_ctx->pst_pool, 200);
        if (NULL == pst_frame)
        {
            continue;       /* 超时：没帧 */
        }

        (void)frame_get_buf(pst_frame, &st_buf);

        /* ---- MPP 零拷贝编码 ---- */
        if (0 != video_encoder_encode(pst_ctx->pst_enc, &st_buf,
                                      frame_get_pts_us(pst_frame)))
        {
            (void)atomic_fetch_add(&pst_ctx->u32_encode_fail, 1u);
        }

        u32_seen++;

        if (0u == (u32_seen % TEST_PROGRESS_EVERY))
        {
            video_encoder_stats_t st_stats;

            (void)video_encoder_get_stats(pst_ctx->pst_enc, &st_stats);

            printf("  [progress] in=%u stream_in=%llu out=%llu bytes=%llu "
                   "keys=%llu\n",
                   u32_seen,
                   (unsigned long long)st_stats.u64_in_frames,
                   (unsigned long long)st_stats.u64_out_frames,
                   (unsigned long long)st_stats.u64_out_bytes,
                   (unsigned long long)st_stats.u64_key_frames);
        }

        (void)atomic_fetch_add(&pst_ctx->u32_consumed, 1u);

        /* ★★ 关键：MPP 是 block 模式，encode 返回即表示输入已消费完，
         *    因此这里可以立即归还 —— 不必等编码结果落盘。 */
        frame_pool_release(pst_ctx->pst_pool, pst_frame);
    }

    CAM_LOG("encode thread exiting: consumed=%u",
            atomic_load(&pst_ctx->u32_consumed));

    return NULL;
}

/* ================================================================
 * 采集侧接线
 * ================================================================ */

static int32_t on_frame_from_cam(void *p_ctx, const v4l2_frame_t *pst_f)
{
    frame_buf_t  st_buf;
    frame_pool_t *pst_pool = (frame_pool_t *)p_ctx;

    (void)memset(&st_buf, 0, sizeof(st_buf));
    st_buf.s32_dma_fd   = pst_f->s32_dma_fd;
    st_buf.p_vaddr      = pst_f->p_vaddr;
    st_buf.u32_size     = pst_f->u32_size;
    st_buf.u32_capacity = pst_f->u32_capacity;
    st_buf.u32_fourcc   = pst_f->u32_fourcc;
    st_buf.u32_width    = pst_f->u32_width;
    st_buf.u32_height   = pst_f->u32_height;
    st_buf.u32_stride   = pst_f->u32_stride;

    return frame_pool_push(pst_pool, pst_f->u32_token, &st_buf,
                           pst_f->u64_pts_us);
}

static void on_frame_recycle(uint32_t u32_token, void *p_ctx)
{
    v4l2_capture_t *pst_cap = (v4l2_capture_t *)p_ctx;

    (void)v4l2_capture_release(pst_cap, u32_token);

    return;
}

/* ================================================================
 * 参数解析
 * ================================================================ */

typedef struct
{
    const char *str_dev;
    uint32_t    u32_w;
    uint32_t    u32_h;
    uint32_t    u32_fps;
    uint32_t    u32_frames;
    uint32_t    u32_bps_kbps;
    const char *str_dump;
} test_cfg_t;

static int32_t parse_args(int argc, char *argv[], test_cfg_t *pst_cfg)
{
    if (argc < 7)
    {
        printf("usage: %s <dev> <w> <h> <fps> <frames> <bps_kbps> [dump_path]\n",
               argv[0]);
        printf("  e.g. %s /dev/video23 1920 1080 30 300 4096 /userdata/enc.h264\n",
               argv[0]);
        return -1;
    }

    pst_cfg->str_dev     = argv[1];
    pst_cfg->u32_w       = (uint32_t)atoi(argv[2]);
    pst_cfg->u32_h       = (uint32_t)atoi(argv[3]);
    pst_cfg->u32_fps     = (uint32_t)atoi(argv[4]);
    pst_cfg->u32_frames  = (uint32_t)atoi(argv[5]);
    pst_cfg->u32_bps_kbps = (uint32_t)atoi(argv[6]);
    pst_cfg->str_dump    = (argc >= 8) ? argv[7] : NULL;

    if ((0u == pst_cfg->u32_w) || (0u == pst_cfg->u32_h) ||
        (0u == pst_cfg->u32_frames) || (0u == pst_cfg->u32_bps_kbps))
    {
        printf("invalid args\n");
        return -1;
    }

    return 0;
}

/* ================================================================
 * main
 * ================================================================ */

int main(int argc, char *argv[])
{
    test_cfg_t        st_cfg;
    v4l2_config_t     st_vcfg;
    v4l2_stats_t      st_vstats;
    frame_pool_stats_t st_pstats;
    video_encoder_cfg_t st_ecfg;
    frame_pool_t     *pst_pool = NULL;
    v4l2_capture_t   *pst_cap  = NULL;
    video_encoder_t  *pst_enc  = NULL;
    aiq_t             st_aiq;
    encode_ctx_t      st_ctx;
    pthread_t         st_tid;
    int32_t           s32_ret;
    int32_t           s32_exit = 1;
    uint32_t          u32_aiq_up = 0u;

    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    if (0 != parse_args(argc, argv, &st_cfg))
    {
        return 1;
    }

    (void)memset(&st_ctx, 0, sizeof(st_ctx));
    (void)memset(&st_aiq, 0, sizeof(st_aiq));

    printf("\n########## video encode e2e test ##########\n");
    printf("  device   : %s\n", st_cfg.str_dev);
    printf("  capture  : %ux%u @%u fps, bufs=%u\n",
           st_cfg.u32_w, st_cfg.u32_h, st_cfg.u32_fps, TEST_BUF_CNT);
    printf("  pool     : cap=%u\n", TEST_POOL_CAP);
    printf("  encode   : H.264 %ux%u @%u fps, %u kbps\n",
           st_cfg.u32_w, st_cfg.u32_h, st_cfg.u32_fps, st_cfg.u32_bps_kbps);
    printf("  frames   : %u\n", st_cfg.u32_frames);
    if (NULL != st_cfg.str_dump)
    {
        printf("  output   : %s\n", st_cfg.str_dump);
    }

    (void)signal(SIGINT, on_sigterm);
    (void)signal(SIGTERM, on_sigterm);

    /* ---------- ① 输出文件 ---------- */
    if (NULL != st_cfg.str_dump)
    {
        g_p_h264 = fopen(st_cfg.str_dump, "wb");
        if (NULL == g_p_h264)
        {
            printf("!! open %s failed: %s\n", st_cfg.str_dump, strerror(errno));
            goto cleanup;
        }
        printf("  ✅ opened output file\n");
    }

    /* ---------- ② 帧池 ---------- */
    pst_pool = frame_pool_create(TEST_POOL_CAP);
    if (NULL == pst_pool)
    {
        printf("!! frame_pool_create failed\n");
        goto cleanup;
    }

    /* ---------- ③ 编码器 ---------- */
    (void)memset(&st_ecfg, 0, sizeof(st_ecfg));
    st_ecfg.en_codec   = VIDEO_CODEC_H264;
    st_ecfg.en_rc_mode = VIDEO_RC_CBR;
    st_ecfg.u32_width  = st_cfg.u32_w;
    st_ecfg.u32_height = st_cfg.u32_h;
    st_ecfg.u32_fps    = st_cfg.u32_fps;
    st_ecfg.u32_bps    = st_cfg.u32_bps_kbps * 1024u;
    st_ecfg.u32_gop    = st_cfg.u32_fps;    /* 1 秒一个 IDR */

    pst_enc = video_encoder_create(&st_ecfg);
    if (NULL == pst_enc)
    {
        printf("!! video_encoder_create failed (MPP 不可用？)\n");
        goto cleanup;
    }

    if (0 != video_encoder_set_sink(pst_enc, on_stream, NULL))
    {
        printf("!! set_sink failed\n");
        goto cleanup;
    }

    /* ---------- ④ 采集实例 ---------- */
    (void)memset(&st_vcfg, 0, sizeof(st_vcfg));
    (void)strncpy(st_vcfg.str_device, st_cfg.str_dev,
                  sizeof(st_vcfg.str_device) - 1u);
    st_vcfg.u32_width        = st_cfg.u32_w;
    st_vcfg.u32_height       = st_cfg.u32_h;
    st_vcfg.u32_fps          = st_cfg.u32_fps;
    st_vcfg.u32_pixelformat  = V4L2_PIX_FMT_NV12;
    st_vcfg.u32_buffer_count = TEST_BUF_CNT;

    pst_cap = v4l2_capture_create(&st_vcfg);
    if (NULL == pst_cap)
    {
        printf("!! v4l2_capture_create failed\n");
        goto cleanup;
    }

    /* ---------- ⑤ 接线 ---------- */
    if (0 != v4l2_capture_set_sink(pst_cap, on_frame_from_cam, pst_pool))
    {
        printf("!! set_sink failed\n");
        goto cleanup;
    }

    if (0 != frame_pool_set_recycle_cb(pst_pool, on_frame_recycle, pst_cap))
    {
        printf("!! set_recycle_cb failed\n");
        goto cleanup;
    }

    /* ---------- ⑥ ★ AIQ（3A）—— 必须启动，否则画面极暗 ---------- */
    if (0 == aiq_init(&st_aiq, 0u, NULL))
    {
        u32_aiq_up = 1u;
        printf("  ✅ AIQ started (sensor=%s)\n", aiq_get_sensor_name(&st_aiq));
    }
    else
    {
        printf("  ⚠️  AIQ init failed — 画面会偏暗（但编码链路仍可验证）\n");
    }

    /* ---------- ⑦ 启动编码线程 ---------- */
    st_ctx.pst_pool = pst_pool;
    st_ctx.pst_enc  = pst_enc;

    s32_ret = pthread_create(&st_tid, NULL, encode_thread_fn, &st_ctx);
    if (0 != s32_ret)
    {
        printf("!! pthread_create failed: %d\n", s32_ret);
        goto cleanup;
    }

    /* ---------- ⑧ 启动采集 ---------- */
    if (0 != v4l2_capture_start(pst_cap))
    {
        printf("!! v4l2_capture_start failed\n");
        g_s32_running = 0;
        (void)pthread_join(st_tid, NULL);
        goto cleanup;
    }

    printf("\n--- running, %u frames ---\n", st_cfg.u32_frames);

    /* ---------- ⑨ 等待 ---------- */
    {
        uint32_t u32_waited = 0u;
        uint32_t u32_timeout_ms;

        u32_timeout_ms = (0u != st_cfg.u32_fps)
                       ? (st_cfg.u32_frames * 3000u / st_cfg.u32_fps) + 5000u
                       : 60000u;

        while (u32_waited < u32_timeout_ms)
        {
            if (atomic_load(&st_ctx.u32_consumed) >= st_cfg.u32_frames)
            {
                break;
            }
            if (0 == g_s32_running)
            {
                break;
            }

            (void)usleep(100000);
            u32_waited += 100u;
        }
    }

    /* ---------- ⑩ 收尾 ---------- */
    printf("\n--- stopping ---\n");

    (void)v4l2_capture_stop(pst_cap);

    g_s32_running = 0;
    (void)pthread_join(st_tid, NULL);

    {
        frame_t *pst_frame;
        uint32_t u32_drained = 0u;

        while (NULL != (pst_frame = frame_pool_wait(pst_pool, 0)))
        {
            frame_pool_release(pst_pool, pst_frame);
            u32_drained++;
        }

        printf("  drained leftover frames: %u\n", u32_drained);
    }

    if (0u != u32_aiq_up)
    {
        aiq_deinit(&st_aiq);
        printf("  AIQ stopped\n");
    }

    /* ---------- ⑪ 统计 ---------- */
    printf("\n=== statistics ===\n");

    (void)v4l2_capture_get_stats(pst_cap, &st_vstats);
    printf("  capture : frames=%llu timeouts=%llu errors=%llu "
           "pool_exhausted=%llu\n",
           (unsigned long long)st_vstats.u64_frames,
           (unsigned long long)st_vstats.u64_timeouts,
           (unsigned long long)st_vstats.u64_errors,
           (unsigned long long)st_vstats.u64_pool_exhausted);

    (void)frame_pool_get_stats(pst_pool, &st_pstats);
    printf("  pool    : pushed=%llu popped=%llu push_full=%llu "
           "recycled=%llu in_flight=%u\n",
           (unsigned long long)st_pstats.u64_pushed,
           (unsigned long long)st_pstats.u64_popped,
           (unsigned long long)st_pstats.u64_push_full,
           (unsigned long long)st_pstats.u64_recycled,
           st_pstats.u32_in_flight);

    {
        video_encoder_stats_t st_estats;

        (void)video_encoder_get_stats(pst_enc, &st_estats);
        printf("  encode  : in=%llu out=%llu bytes=%llu keys=%llu "
               "import_fail=%llu encode_fail=%llu\n",
               (unsigned long long)st_estats.u64_in_frames,
               (unsigned long long)st_estats.u64_out_frames,
               (unsigned long long)st_estats.u64_out_bytes,
               (unsigned long long)st_estats.u64_key_frames,
               (unsigned long long)st_estats.u64_import_fail,
               (unsigned long long)st_estats.u64_encode_fail);

        printf("  sink    : frames=%u bytes=%llu keys=%u\n",
               g_u32_out_frames, (unsigned long long)g_u64_bytes,
               g_u32_key_frames);
    }

    /* ---------- ⑫ 判定 ---------- */
    printf("\n=== verdict ===\n");

    if (0u != st_pstats.u64_push_full)
    {
        printf("  ⚠️  push_full=%llu — 编码挤占了槽位\n",
               (unsigned long long)st_pstats.u64_push_full);
    }
    else
    {
        printf("  ✅ push_full=0 — 编码未挤占槽位\n");
    }

    if (st_pstats.u64_pushed != st_pstats.u64_recycled)
    {
        printf("  ⚠️  pushed(%llu) != recycled(%llu)\n",
               (unsigned long long)st_pstats.u64_pushed,
               (unsigned long long)st_pstats.u64_recycled);
    }
    else
    {
        printf("  ✅ 全部 %llu 帧已回收，无泄漏\n",
               (unsigned long long)st_pstats.u64_pushed);
    }

    if (0u == g_u32_out_frames)
    {
        printf("  ❌ 没有产出任何码流\n");
    }
    else
    {
        printf("  ✅ 产出 %u 帧码流，%llu 字节，含 %u 个关键帧\n",
               g_u32_out_frames, (unsigned long long)g_u64_bytes,
               g_u32_key_frames);
    }

    s32_exit = 0;

cleanup:
    if (NULL != g_p_h264)
    {
        (void)fclose(g_p_h264);
        g_p_h264 = NULL;
    }
    if (NULL != pst_enc)
    {
        video_encoder_destroy(pst_enc);
    }
    if (NULL != pst_pool)
    {
        frame_pool_destroy(pst_pool);
    }
    if (NULL != pst_cap)
    {
        v4l2_capture_destroy(pst_cap);
    }

    printf("\n=== done (exit=%d) ===\n", s32_exit);

    return s32_exit;
}
