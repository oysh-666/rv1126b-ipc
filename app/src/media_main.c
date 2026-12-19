/**
 * @file    media_main.c
 * @brief   媒体进程：采集 + RTSP 推流
 * @author  oysh
 * @date    2026-09-18
 *
 * 进程职责只有三件事：
 *
 *   ① 装载配置        media_config
 *   ② 驱动媒体链路    media_pipeline（采集 → 编码 → RTSP）
 *   ③ 活着，直到该退出
 *
 * 所有实现细节都在 lib/ 与同目录的 media_* 里，本文件刻意不出现
 * 任何 ioctl / MPP / socket / 线程体 —— 那些都属于模块内部。
 *
 * 用法：
 *   media_main [device] [width] [height] [fps] [kbps] [port]
 *   例：media_main /dev/video23 1920 1080 30 4096 554
 *
 * 播放：
 *   ffplay -rtsp_transport tcp rtsp://<板子IP>:554/cam/main
 */

#include "lib/log/cam_log.h"
#include "src/media/media_config.h"
#include "src/media/pipeline/media_pipeline.h"

#include <signal.h>
#include <stdio.h>
#include <unistd.h>

#include "lib/ipc/hb.h"

/* 进程生命周期：唯一需要全局可见的状态（信号处理函数拿不到局部变量）*/
static volatile sig_atomic_t g_s32_running = 1;

static void on_signal(int32_t s32_signal)
{
    (void)s32_signal;
    g_s32_running = 0;

    return;
}

/** 统计打印周期（微秒）。1 秒足够观察，又不至于刷爆 2MB 的日志轮转 */
#define STATS_INTERVAL_US   (1000000)

int main(int32_t s32_argc, char *past_argv[])
{
    media_config_t    st_config;
    media_pipeline_t *pst_pipeline = NULL;
    int32_t           s32_result;
    int32_t           s32_exit_code = 1;

    cam_log_init("media_main");
    cam_log_capture_stdio();

    s32_result = media_config_load(&st_config, s32_argc, past_argv);
    if (-2 == s32_result)
    {
        return 0;           /* --help：用法已打印，正常退出 */
    }
    if (0 != s32_result)
    {
        return 1;           /* 参数非法：原因已由 media_config 记入日志 */
    }

    (void)signal(SIGINT, on_signal);
    (void)signal(SIGTERM, on_signal);

    media_config_print(&st_config);

    pst_pipeline = media_pipeline_create(&st_config);
    if (NULL == pst_pipeline)
    {
        CAM_LOG_ERR("!! pipeline create failed");
        goto on_exit;
    }

    if (0 != media_pipeline_start(pst_pipeline))
    {
        CAM_LOG_ERR("!! pipeline start failed");
        goto on_exit;
    }

    /* ★ 诊断模式：子通道码率自动扫描，用于现场自证
     *   「网络拥塞不影响录像画质」。需配合 --sub-encode。*/
    if ((0 != st_config.b_sub_encode_enable) &&
        (0 != st_config.u32_bps_sweep_sec))
    {
        if (0 != media_pipeline_start_bps_sweep(pst_pipeline,
                                                st_config.u32_bps_sweep_sec))
        {
            CAM_LOG_ERR("!! bps sweep start failed (need --sub-encode)");
        }
    }

    CAM_LOG("media_main running, press Ctrl+C to stop");

    if (0 != hb_pub_open("media_main"))
    {
        CAM_LOG_ERR("!! heartbeat publisher failed (cam_mgr will not see us)");
    }

    while (0 != g_s32_running)
    {
        (void)usleep(STATS_INTERVAL_US);

        /* Report progress to cam_mgr. Deliberately inside the main loop: a
         * dedicated ticker thread would keep beating while this loop is
         * stuck, which is the one failure a heartbeat exists to catch. */
        hb_pub_beat();

        media_pipeline_log_stats(pst_pipeline);
    }

    s32_exit_code = 0;

on_exit:
    hb_pub_close();

    media_pipeline_destroy(pst_pipeline);

    CAM_LOG("media_main exit, code=%d", s32_exit_code);

    return s32_exit_code;
}
