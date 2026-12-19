/**
 * @file    rtsp_test.c
 * @brief   RTSP 端到端测试（板端）：采集 → AIQ → 编码 → 队列 → RTSP 推流
 * @author  oysh
 * @date    2026-09-16
 *
 * 完整链路：
 *
 *   采集线程 ─push─> 帧池 ─wait─> 编码线程 ─sink─> 码流队列
 *                                                     │
 *                                          RTSP 服务端（每客户端拉取）
 *
 * ★ AIQ 必须启动：实测无 3A 时画面亮度仅 29.7（sensor 停在极小曝光），
 *   编码器会"忠实"编码出黑画面 —— 码流结构正确但人眼看不到内容。
 *   带 AIQ 后亮度 112.2。
 *
 * 用法：
 *   rtsp_test [device] [width] [height] [fps] [kbps] [port]
 * 默认：
 *   /dev/video23 1920 1080 30 4096 8554
 *
 * 验证：
 *   ffplay -rtsp_transport tcp rtsp://<板子IP>:8554/cam/main
 *   ffprobe -rtsp_transport tcp rtsp://<板子IP>:8554/cam/main
 */

#define _GNU_SOURCE

#include "lib/media/frame/frame_pool.h"
#include "lib/media/stream/stream_queue.h"
#include "lib/hal/v4l2/v4l2.h"
#include "lib/log/cam_log.h"
#include "lib/hal/isp/aiq.h"
#include "lib/codec/video/video_encoder.h"
#include "lib/net/rtsp/rtsp_server.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ================================================================
 * 配置
 * ================================================================ */

#define TEST_POOL_SLOTS         (6u)
#define TEST_BUFFER_COUNT       (8u)
#define TEST_STREAM_SLOTS       (32u)
#define TEST_STREAM_FRAME_BYTES (2u * 1024u * 1024u)

/* ================================================================
 * 运行态
 * ================================================================ */

static volatile int32_t g_running = 1;

static void on_signal(int32_t signal_number)
{
    (void)signal_number;
    g_running = 0;

    return;
}

/* ================================================================
 * 编码上下文
 * ================================================================ */

typedef struct
{
    frame_pool_t    *pst_frame_pool;
    video_encoder_t *pst_video_encoder;
    stream_queue_t  *pst_stream_queue;

    atomic_uint      consumed_frames;
    atomic_uint      encode_failures;
} encode_context_t;

/** 编码器码流回调：投递到码流队列 */
static int32_t on_encoded_stream(void *p_ctx, const video_stream_t *pst_stream)
{
    encode_context_t *pst_context = (encode_context_t *)p_ctx;

    if ((NULL == pst_stream) || (NULL == pst_stream->pu8_data) ||
        (0u == pst_stream->u32_size))
    {
        return 0;
    }

    /* ★ 队列满时返回 -1：本帧丢弃，编码线程继续。
     *   绝不在这里等待 —— 队列的 push 已保证非阻塞，
     *   而且 RTSP 是"广播"语义，丢历史帧比拖慢编码器好得多。 */
    if (0 != stream_queue_push(pst_context->pst_stream_queue,
                               pst_stream->pu8_data, pst_stream->u32_size,
                               pst_stream->s32_is_key, pst_stream->u64_pts_us))
    {
        /* 队列满：正常背压，不打日志（见编码规范）*/
    }

    return 0;
}

/* ================================================================
 * 编码线程
 * ================================================================ */

static void *encode_thread_entry(void *p_argument)
{
    encode_context_t *pst_context = (encode_context_t *)p_argument;
    frame_t          *pst_frame;
    frame_buf_t       st_frame_buffer;

    (void)pthread_setname_np(pthread_self(), "cam_encode");

    CAM_LOG("encode thread started");

    while (0 != g_running)
    {
        pst_frame = frame_pool_wait(pst_context->pst_frame_pool, 200);
        if (NULL == pst_frame)
        {
            continue;
        }

        (void)frame_get_buf(pst_frame, &st_frame_buffer);

        if (0 != video_encoder_encode(pst_context->pst_video_encoder,
                                      &st_frame_buffer,
                                      frame_get_pts_us(pst_frame)))
        {
            (void)atomic_fetch_add(&pst_context->encode_failures, 1u);
        }

        (void)atomic_fetch_add(&pst_context->consumed_frames, 1u);

        /* MPP 是 block 模式：encode 返回即表示输入已消费完 */
        frame_pool_release(pst_context->pst_frame_pool, pst_frame);
    }

    CAM_LOG("encode thread exiting: consumed=%u",
            atomic_load(&pst_context->consumed_frames));

    return NULL;
}

/* ================================================================
 * 采集接线
 * ================================================================ */

static int32_t on_capture_frame(void *p_ctx, const v4l2_frame_t *pst_frame)
{
    frame_buf_t  st_frame_buffer;
    frame_pool_t *pst_pool = (frame_pool_t *)p_ctx;

    (void)memset(&st_frame_buffer, 0, sizeof(st_frame_buffer));
    st_frame_buffer.s32_dma_fd   = pst_frame->s32_dma_fd;
    st_frame_buffer.p_vaddr      = pst_frame->p_vaddr;
    st_frame_buffer.u32_size     = pst_frame->u32_size;
    st_frame_buffer.u32_capacity = pst_frame->u32_capacity;
    st_frame_buffer.u32_fourcc   = pst_frame->u32_fourcc;
    st_frame_buffer.u32_width    = pst_frame->u32_width;
    st_frame_buffer.u32_height   = pst_frame->u32_height;
    st_frame_buffer.u32_stride   = pst_frame->u32_stride;

    return frame_pool_push(pst_pool, pst_frame->u32_token, &st_frame_buffer,
                           pst_frame->u64_pts_us);
}

static void on_capture_recycle(uint32_t u32_token, void *p_ctx)
{
    (void)v4l2_capture_release((v4l2_capture_t *)p_ctx, u32_token);

    return;
}

/* ================================================================
 * main
 * ================================================================ */

int main(int argc, char *argv[])
{
    const char         *str_device = (argc > 1) ? argv[1] : "/dev/video23";
    uint32_t            u32_width = (argc > 2) ? (uint32_t)atoi(argv[2]) : 1920u;
    uint32_t            u32_height = (argc > 3) ? (uint32_t)atoi(argv[3]) : 1080u;
    uint32_t            u32_fps = (argc > 4) ? (uint32_t)atoi(argv[4]) : 30u;
    uint32_t            u32_kbps = (argc > 5) ? (uint32_t)atoi(argv[5]) : 4096u;
    uint16_t            u16_port = (argc > 6) ? (uint16_t)atoi(argv[6]) : 8554u;

    frame_pool_t        *pst_frame_pool = NULL;
    stream_queue_t      *pst_stream_queue = NULL;
    video_encoder_t     *pst_video_encoder = NULL;
    v4l2_capture_t      *pst_capture = NULL;
    rtsp_server_t       *pst_rtsp_server = NULL;
    aiq_t                st_aiq;
    encode_context_t     st_encode_context;
    pthread_t            encode_thread;
    int32_t              encode_thread_created = 0;
    int32_t              aiq_started = 0;
    int32_t              exit_code = 1;

    v4l2_config_t        st_capture_config;
    video_encoder_cfg_t  st_encoder_config;
    rtsp_server_config_t st_rtsp_config;
    frame_pool_stats_t   st_pool_stats;
    stream_queue_stats_t st_queue_stats;
    rtsp_server_stats_t  st_rtsp_stats;
    video_encoder_stats_t st_encoder_stats;

    (void)memset(&st_aiq, 0, sizeof(st_aiq));
    (void)memset(&st_encode_context, 0, sizeof(st_encode_context));

    printf("\n########## RTSP end-to-end test ##########\n");
    printf("  device  : %s\n", str_device);
    printf("  capture : %ux%u @%u fps, buffers=%u\n",
           u32_width, u32_height, u32_fps, TEST_BUFFER_COUNT);
    printf("  encode  : H.264, %u kbps\n", u32_kbps);
    printf("  rtsp    : port %u, path /cam/main\n", u16_port);
    printf("\n  play with:\n");
    printf("    ffplay -rtsp_transport tcp rtsp://<board-ip>:%u/cam/main\n", u16_port);
    printf("    vlc rtsp://<board-ip>:%u/cam/main\n\n", u16_port);

    (void)signal(SIGINT, on_signal);
    (void)signal(SIGTERM, on_signal);

    /* ---------- ① 帧池 ---------- */
    pst_frame_pool = frame_pool_create(TEST_POOL_SLOTS);
    if (NULL == pst_frame_pool)
    {
        printf("!! frame_pool_create failed\n");
        goto cleanup;
    }

    /* ---------- ② 码流队列 ---------- */
    pst_stream_queue = stream_queue_create(TEST_STREAM_SLOTS,
                                           TEST_STREAM_FRAME_BYTES);
    if (NULL == pst_stream_queue)
    {
        printf("!! stream_queue_create failed\n");
        goto cleanup;
    }

    /* ---------- ③ 视频编码器 ----------
     * ★★ 必须等采集建立后才知道输入 buffer 的真实布局：
     *    rkisp 给的是紧凑布局（1920x1080 的 sizeimage=3110400），
     *    而 MPP 硬件按 hor_stride × ver_stride 算 NV12 的 UV 偏移。
     *    若 ver_stride 错报成 16 对齐的 1088，UV 会偏 8 行
     *    → 彩色与亮度错开 16 行（重影）+ 底部 16 行绿条。
     *    所以编码器的创建被移到【采集之后】。 */
    st_encode_context.pst_frame_pool    = pst_frame_pool;
    st_encode_context.pst_video_encoder = NULL;   /* 采集后填 */
    st_encode_context.pst_stream_queue  = pst_stream_queue;

    /* ---------- ④ 采集 ---------- */
    (void)memset(&st_capture_config, 0, sizeof(st_capture_config));
    (void)snprintf(st_capture_config.str_device,
                   sizeof(st_capture_config.str_device), "%s", str_device);
    st_capture_config.u32_width        = u32_width;
    st_capture_config.u32_height       = u32_height;
    st_capture_config.u32_fps          = u32_fps;
    st_capture_config.u32_pixelformat  = V4L2_PIX_FMT_NV12;
    st_capture_config.u32_buffer_count = TEST_BUFFER_COUNT;

    pst_capture = v4l2_capture_create(&st_capture_config);
    if (NULL == pst_capture)
    {
        printf("!! v4l2_capture_create failed\n");
        goto cleanup;
    }

    /* ---- ③ 视频编码器（必须在采集之后创建）----
     * 取驱动协商后的真实布局，把 ver_stride 告知编码器。 */
    {
        v4l2_actual_format_t st_actual_format;

        if (0 != v4l2_capture_get_format(pst_capture, &st_actual_format))
        {
            printf("!! v4l2_capture_get_format failed\n");
            goto cleanup;
        }

        printf("  ✅ capture format: %ux%u hor_stride=%u ver_stride=%u "
               "sizeimage=%u\n",
               st_actual_format.u32_width, st_actual_format.u32_height,
               st_actual_format.u32_hor_stride, st_actual_format.u32_ver_stride,
               st_actual_format.u32_sizeimage);

        (void)memset(&st_encoder_config, 0, sizeof(st_encoder_config));
        st_encoder_config.en_codec      = VIDEO_CODEC_H264;
        st_encoder_config.en_rc_mode    = VIDEO_RC_CBR;
        st_encoder_config.u32_width     = u32_width;
        st_encoder_config.u32_height    = u32_height;
        st_encoder_config.u32_fps       = u32_fps;
        st_encoder_config.u32_bps       = u32_kbps * 1024u;
        st_encoder_config.u32_gop       = u32_fps;      /* 1 秒一个 IDR */
        /* ★ 关键：用驱动的真实垂直行距，不是 height 向上对齐 16 */
        st_encoder_config.u32_ver_stride = st_actual_format.u32_ver_stride;

        pst_video_encoder = video_encoder_create(&st_encoder_config);
        if (NULL == pst_video_encoder)
        {
            printf("!! video_encoder_create failed (MPP 不可用?)\n");
            goto cleanup;
        }

        st_encode_context.pst_video_encoder = pst_video_encoder;

        if (0 != video_encoder_set_sink(pst_video_encoder, on_encoded_stream,
                                        &st_encode_context))
        {
            printf("!! video_encoder_set_sink failed\n");
            goto cleanup;
        }
    }

    if (0 != v4l2_capture_set_sink(pst_capture, on_capture_frame, pst_frame_pool))
    {
        printf("!! v4l2_capture_set_sink failed\n");
        goto cleanup;
    }

    if (0 != frame_pool_set_recycle_cb(pst_frame_pool, on_capture_recycle,
                                       pst_capture))
    {
        printf("!! frame_pool_set_recycle_cb failed\n");
        goto cleanup;
    }

    /* ---------- ⑤ RTSP 服务端 ---------- */
    (void)memset(&st_rtsp_config, 0, sizeof(st_rtsp_config));
    st_rtsp_config.u16_port         = u16_port;
    st_rtsp_config.str_stream_path  = "/cam/main";
    st_rtsp_config.pst_stream_queue = pst_stream_queue;
    st_rtsp_config.s32_is_h265      = 0;

    pst_rtsp_server = rtsp_server_create(&st_rtsp_config);
    if (NULL == pst_rtsp_server)
    {
        printf("!! rtsp_server_create failed (端口 %u 被占用? 需 root?)\n", u16_port);
        goto cleanup;
    }

    if (0 != rtsp_server_start(pst_rtsp_server))
    {
        printf("!! rtsp_server_start failed\n");
        goto cleanup;
    }

    printf("  ✅ RTSP server listening on port %u\n", u16_port);

    /* ---------- ⑥ ★ AIQ（3A）----------
     * 必须启动：无 3A 时 sensor 停在极小曝光，画面亮度仅 ~30，
     * 编码出的码流虽然结构正确但人眼看到的是黑屏。 */
    if (0 == aiq_init(&st_aiq, 0u, NULL))
    {
        aiq_started = 1;
        printf("  ✅ AIQ started (sensor=%s)\n", aiq_get_sensor_name(&st_aiq));
    }
    else
    {
        printf("  ⚠️  AIQ init failed — 画面会偏暗（链路仍可验证）\n");
    }

    /* ---------- ⑦ 启动编码线程 + 采集 ---------- */
    if (0 != pthread_create(&encode_thread, NULL, encode_thread_entry,
                            &st_encode_context))
    {
        printf("!! pthread_create encode thread failed\n");
        goto cleanup;
    }
    encode_thread_created = 1;

    if (0 != v4l2_capture_start(pst_capture))
    {
        printf("!! v4l2_capture_start failed\n");
        goto cleanup;
    }

    printf("\n--- streaming, press Ctrl+C to stop ---\n\n");

    /* ---------- ⑧ 主循环：定期打印统计 ---------- */
    {
        uint32_t u32_tick = 0u;

        while (0 != g_running)
        {
            (void)usleep(500000);
            u32_tick++;

            if (0u == (u32_tick % 10u))     /* 每 5 秒 */
            {
                (void)rtsp_server_get_stats(pst_rtsp_server, &st_rtsp_stats);
                (void)video_encoder_get_stats(pst_video_encoder, &st_encoder_stats);
                (void)stream_queue_get_stats(pst_stream_queue, &st_queue_stats);

                printf("[stats] clients=%u playing=%u | "
                       "enc in=%llu out=%llu key=%llu | "
                       "queue ready=%u overwritten=%llu | "
                       "sent frames=%llu bytes=%llu\n",
                       st_rtsp_stats.connected_clients,
                       st_rtsp_stats.playing_clients,
                       (unsigned long long)st_encoder_stats.u64_in_frames,
                       (unsigned long long)st_encoder_stats.u64_out_frames,
                       (unsigned long long)st_encoder_stats.u64_key_frames,
                       st_queue_stats.ready_count,
                       (unsigned long long)st_queue_stats.overwritten_count,
                       (unsigned long long)st_rtsp_stats.total_frames_sent,
                       (unsigned long long)st_rtsp_stats.total_bytes_sent);
            }
        }
    }

    /* ---------- ⑨ 收尾 ---------- */
    printf("\n--- stopping ---\n");

    (void)v4l2_capture_stop(pst_capture);

    g_running = 0;
    if (0 != encode_thread_created)
    {
        (void)pthread_join(encode_thread, NULL);
        encode_thread_created = 0;
    }

    {
        frame_t *pst_frame;
        uint32_t u32_drained = 0u;

        while (NULL != (pst_frame = frame_pool_wait(pst_frame_pool, 0)))
        {
            frame_pool_release(pst_frame_pool, pst_frame);
            u32_drained++;
        }
        printf("  drained leftover frames: %u\n", u32_drained);
    }

    if (0 != aiq_started)
    {
        aiq_deinit(&st_aiq);
        printf("  AIQ stopped\n");
    }

    (void)rtsp_server_stop(pst_rtsp_server);
    printf("  RTSP server stopped\n");

    /* ---------- ⑩ 统计与判定 ---------- */
    printf("\n=== statistics ===\n");

    (void)frame_pool_get_stats(pst_frame_pool, &st_pool_stats);
    printf("  frame pool  : pushed=%llu recycled=%llu push_full=%llu in_flight=%u\n",
           (unsigned long long)st_pool_stats.u64_pushed,
           (unsigned long long)st_pool_stats.u64_recycled,
           (unsigned long long)st_pool_stats.u64_push_full,
           st_pool_stats.u32_in_flight);

    (void)stream_queue_get_stats(pst_stream_queue, &st_queue_stats);
    printf("  stream queue: pushed=%llu overwritten=%llu ready=%u\n",
           (unsigned long long)st_queue_stats.pushed_count,
           (unsigned long long)st_queue_stats.overwritten_count,
           st_queue_stats.ready_count);

    (void)video_encoder_get_stats(pst_video_encoder, &st_encoder_stats);
    printf("  encoder     : in=%llu out=%llu bytes=%llu keys=%llu "
           "import_fail=%llu encode_fail=%llu\n",
           (unsigned long long)st_encoder_stats.u64_in_frames,
           (unsigned long long)st_encoder_stats.u64_out_frames,
           (unsigned long long)st_encoder_stats.u64_out_bytes,
           (unsigned long long)st_encoder_stats.u64_key_frames,
           (unsigned long long)st_encoder_stats.u64_import_fail,
           (unsigned long long)st_encoder_stats.u64_encode_fail);

    (void)rtsp_server_get_stats(pst_rtsp_server, &st_rtsp_stats);
    printf("  rtsp        : connections=%llu describes=%llu setups=%llu "
           "plays=%llu\n",
           (unsigned long long)st_rtsp_stats.total_connections,
           (unsigned long long)st_rtsp_stats.total_describes,
           (unsigned long long)st_rtsp_stats.total_setups,
           (unsigned long long)st_rtsp_stats.total_plays);
    printf("  rtsp send   : frames=%llu bytes=%llu errors=%llu\n",
           (unsigned long long)st_rtsp_stats.total_frames_sent,
           (unsigned long long)st_rtsp_stats.total_bytes_sent,
           (unsigned long long)st_rtsp_stats.total_send_errors);

    printf("\n=== verdict ===\n");

    if (0u == st_encoder_stats.u64_out_frames)
    {
        printf("  ❌ 编码无输出\n");
    }
    else
    {
        printf("  ✅ 编码正常产出 %llu 帧（%llu 个关键帧）\n",
               (unsigned long long)st_encoder_stats.u64_out_frames,
               (unsigned long long)st_encoder_stats.u64_key_frames);
    }

    if (st_pool_stats.u64_pushed != st_pool_stats.u64_recycled)
    {
        printf("  ⚠️  帧池有 %llu 帧未回收\n",
               (unsigned long long)(st_pool_stats.u64_pushed -
                                    st_pool_stats.u64_recycled));
    }
    else
    {
        printf("  ✅ 帧池全部 %llu 帧已回收\n",
               (unsigned long long)st_pool_stats.u64_pushed);
    }

    if (0u == st_rtsp_stats.total_frames_sent)
    {
        printf("  ⚠️  RTSP 未推流（无客户端连接过，或客户端未 PLAY）\n");
    }
    else
    {
        printf("  ✅ RTSP 已推流 %llu 帧 / %llu 字节\n",
               (unsigned long long)st_rtsp_stats.total_frames_sent,
               (unsigned long long)st_rtsp_stats.total_bytes_sent);
    }

    exit_code = 0;

cleanup:
    if (0 != encode_thread_created)
    {
        g_running = 0;
        (void)pthread_join(encode_thread, NULL);
    }

    if (0 != aiq_started)
    {
        aiq_deinit(&st_aiq);
    }

    if (NULL != pst_rtsp_server)
    {
        rtsp_server_destroy(pst_rtsp_server);
    }
    if (NULL != pst_frame_pool)
    {
        frame_pool_destroy(pst_frame_pool);
    }
    if (NULL != pst_stream_queue)
    {
        stream_queue_destroy(pst_stream_queue);
    }
    if (NULL != pst_video_encoder)
    {
        video_encoder_destroy(pst_video_encoder);
    }
    if (NULL != pst_capture)
    {
        v4l2_capture_destroy(pst_capture);
    }

    printf("\n=== done (exit=%d) ===\n", exit_code);

    return exit_code;
}
