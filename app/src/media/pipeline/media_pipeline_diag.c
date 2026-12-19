/**
 * @file    media_pipeline_diag.c
 * @brief   媒体链路的统计、日志与诊断
 * @author  oysh
 * @date    2026-10-06
 *
 * ================================================================
 * 本文件从 media_pipeline.c 抽出
 * ================================================================
 *
 * 抽出的判据是【职责】：这些内容全部是"读状态并打日志"，
 * 不参与创建/接线/生命周期 —— 属于诊断（diagnostics）而非编排。
 *
 *   原位置                          → 本文件
 *   ─────────────────────────────────────────────────────
 *   media_pipeline_get_stats()      → 同名（逐字搬迁）
 *   media_pipeline_log_stats()      → 同名（逐字搬迁）
 *   media_pipeline_start_bps_sweep()→ 同名（逐字搬迁）
 *   static pipeline_sweep_tick()    → media_pipeline_sweep_tick()
 *                                     （改非 static —— 见下）
 *
 * ★ pipeline_sweep_tick 从 static 改为外部可见的理由：
 *   它被 media_pipeline_log_stats 调用，而后者现在在【另一个
 *   编译单元】。声明的落点在 media_pipeline_internal.h，
 *   因为它是同模块内部接口而非对外接口。
 *
 * ================================================================
 * 为什么这些代码值得单独放
 * ================================================================
 *
 *   ① get_stats 是把 9 个模块的统计结构体逐一搬运成一个大结构体，
 *      是纯粹的"数据搬运"—— 它不该和"哪个模块先创建"混在一起。
 *      读者想查某个统计字段从哪来时，直接看这个文件即可。
 *
 *   ② bps sweep 是【诊断动作】，它会改变运行时状态（改子通道码率）。
 *      把它放在编排文件里容易让人误以为它也是编排逻辑的一部分。
 *      单独成文件后，"它只在被显式调用后才改码率"这件事更醒目。
 *
 *   ③ 这些代码全是"读多写少"，没有并发难点 —— 搬动风险低。
 *
 * ⚠️ 使用纪律：本文件【不是】对外接口。它通过
 *    media_pipeline_internal.h 访问链路内部字段，
 *    该头文件只允许本模块的 .c 包含（见其文件头说明）。
 */

#define _GNU_SOURCE

#include "src/media/pipeline/media_pipeline_internal.h"
#include "lib/log/cam_log.h"
#include "lib/media/stats/pipeline_stats.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ================================================================
 * 1. 统计快照
 * ================================================================ */

int32_t media_pipeline_get_stats(const media_pipeline_t *pst_pipeline,
                                 media_pipeline_stats_t *pst_out_stats)
{
    v4l2_stats_t           st_capture_stats;
    frame_pool_stats_t     st_pool_stats;
    video_encoder_stats_t  st_encoder_stats;
    stream_queue_stats_t   st_queue_stats;
    rtsp_server_stats_t    st_rtsp_stats;

    if ((NULL == pst_pipeline) || (NULL == pst_out_stats))
    {
        return -1;
    }

    (void)memset(pst_out_stats, 0, sizeof(*pst_out_stats));

    if (0 == v4l2_capture_get_stats(pst_pipeline->pst_capture,
                                    &st_capture_stats))
    {
        pst_out_stats->u64_capture_frames    = st_capture_stats.u64_frames;
        pst_out_stats->u64_capture_errors    = st_capture_stats.u64_errors;
        pst_out_stats->u64_capture_pool_full = st_capture_stats.u64_pool_exhausted;
        pst_out_stats->u64_capture_bytes     = st_capture_stats.u64_bytes;
        pst_out_stats->s32_capture_available = st_capture_stats.s32_buffers_available;
        pst_out_stats->u32_capture_buffers   = st_capture_stats.u32_buffer_count;
    }

    /* ★ 帧池统计取【主编码路】的池：它是需要盯背压的那一路
     *   （它的下游是录像，丢帧会直接体现在文件里）。
     *   子路池满只会让 WebRTC 少几帧 —— 那是可接受行为，不必报警。*/
    if (NULL != pst_pipeline->pst_fanout)
    {
        frame_pool_t *pst_pool =
            frame_fanout_get_pool(pst_pipeline->pst_fanout,
                                  pst_pipeline->st_chan_main.u32_sink_index);

        if ((NULL != pst_pool) &&
            (0 == frame_pool_get_stats(pst_pool, &st_pool_stats)))
        {
            pst_out_stats->u64_pool_pushed    = st_pool_stats.u64_pushed;
            pst_out_stats->u64_pool_recycled  = st_pool_stats.u64_recycled;
            pst_out_stats->u32_pool_in_flight = st_pool_stats.u32_in_flight;
            pst_out_stats->u32_pool_free      = st_pool_stats.u32_free_count;
            pst_out_stats->u32_pool_ready     = st_pool_stats.u32_ready_count;
            pst_out_stats->u64_pool_push_full = st_pool_stats.u64_push_full;
        }
    }

    /* ---- 主通道编码统计 ---- */
    if (0 == video_encoder_get_stats(pst_pipeline->st_chan_main.pst_encoder,
                                     &st_encoder_stats))
    {
        pst_out_stats->u64_encode_in_frames   = st_encoder_stats.u64_in_frames;
        pst_out_stats->u64_encode_out_frames  = st_encoder_stats.u64_out_frames;
        pst_out_stats->u64_encode_out_bytes   = st_encoder_stats.u64_out_bytes;
        pst_out_stats->u64_encode_key_frames  = st_encoder_stats.u64_key_frames;
        pst_out_stats->u64_encode_import_fail = st_encoder_stats.u64_import_fail;
    }

    /* ★ 编码失败数由 enc_worker 统计（不是 video_encoder）：
     *   encoder 内部只统计"MPP 返回错误"，而 worker 还包含
     *   "取帧失败/编码返回非 0"等更外层的失败 —— 后者才是
     *   现场要看的"这一路到底有没有在正常出帧"。*/
    {
        enc_worker_stats_t st_worker_stats;

        if (0 == enc_worker_get_stats(pst_pipeline->st_chan_main.pst_worker,
                                      &st_worker_stats))
        {
            pst_out_stats->u64_encode_failures = st_worker_stats.u64_encode_failures;
        }
    }

    /* ---- 子通道编码统计（仅当它存在）---- */
    pst_out_stats->s32_sub_active = 0;
    if ((0 != pst_pipeline->s32_sub_enable) &&
        (NULL != pst_pipeline->st_chan_sub.pst_encoder))
    {
        pst_out_stats->s32_sub_active  = 1;
        pst_out_stats->u32_sub_bps     =
            enc_worker_get_bps(pst_pipeline->st_chan_sub.pst_worker);

        if (0 == video_encoder_get_stats(pst_pipeline->st_chan_sub.pst_encoder,
                                         &st_encoder_stats))
        {
            pst_out_stats->u64_sub_out_frames = st_encoder_stats.u64_out_frames;
            pst_out_stats->u64_sub_out_bytes  = st_encoder_stats.u64_out_bytes;
        }

        {
            enc_worker_stats_t st_worker_stats;

            if (0 == enc_worker_get_stats(pst_pipeline->st_chan_sub.pst_worker,
                                          &st_worker_stats))
            {
                atomic_store(&pst_out_stats->u64_sub_encode_failures,
                             st_worker_stats.u64_encode_failures);
            }
        }
    }

    if (0 == stream_queue_get_stats(pst_pipeline->pst_stream_queue,
                                    &st_queue_stats))
    {
        pst_out_stats->u32_queue_ready       = st_queue_stats.ready_count;
        pst_out_stats->u64_queue_pushed      = st_queue_stats.pushed_count;
        pst_out_stats->u64_queue_dropped     = st_queue_stats.dropped_count;
        pst_out_stats->u64_queue_overwritten = st_queue_stats.overwritten_count;
    }

    if (0 == rtsp_server_get_stats(pst_pipeline->pst_rtsp_server, &st_rtsp_stats))
    {
        pst_out_stats->u32_rtsp_clients      = st_rtsp_stats.connected_clients;
        pst_out_stats->u32_rtsp_playing      = st_rtsp_stats.playing_clients;
        pst_out_stats->u64_rtsp_frames_sent  = st_rtsp_stats.total_frames_sent;
        pst_out_stats->u64_rtsp_bytes_sent   = st_rtsp_stats.total_bytes_sent;
        pst_out_stats->u64_rtsp_send_errors  = st_rtsp_stats.total_send_errors;
    }

    /* ---- 录像 ---- */
    pst_out_stats->u64_record_frames =
        atomic_load(&pst_pipeline->u64_record_frames);
    pst_out_stats->u64_record_errors =
        atomic_load(&pst_pipeline->u64_record_errors);
    pst_out_stats->s32_record_active =
        (NULL != pst_pipeline->pst_recorder)
        ? recorder_is_active(pst_pipeline->pst_recorder) : 0;

    /* ---- 移动侦测 ---- */
    pst_out_stats->u64_motion_frames =
        atomic_load(&pst_pipeline->u64_motion_frames);
    pst_out_stats->u64_motion_triggers =
        atomic_load(&pst_pipeline->u64_motion_triggers);
    if (NULL != pst_pipeline->pst_motion)
    {
        motion_stats_t st_motion_stats;

        (void)memset(&st_motion_stats, 0, sizeof(st_motion_stats));
        if (0 == motion_get_stats(pst_pipeline->pst_motion, &st_motion_stats))
        {
            pst_out_stats->s32_motion_state    = st_motion_stats.s32_state;
            pst_out_stats->u32_motion_ratio_bp = st_motion_stats.u32_last_ratio_bp;
        }
    }

    /* ---- 事件录像 ---- */
    pst_out_stats->u64_event_frames =
        atomic_load(&pst_pipeline->u64_event_frames);
    if (NULL != pst_pipeline->pst_event_rec)
    {
        event_rec_stats_t st_evt_stats;

        (void)memset(&st_evt_stats, 0, sizeof(st_evt_stats));
        if (0 == event_rec_get_stats(pst_pipeline->pst_event_rec, &st_evt_stats))
        {
            pst_out_stats->u64_event_pre_roll = st_evt_stats.u64_pre_roll_dumped;
            pst_out_stats->u64_event_events   = st_evt_stats.u64_events;
            pst_out_stats->s32_event_recording = st_evt_stats.s32_state;
        }
    }

    return 0;
}

/* ================================================================
 * 2. 子通道码率扫描（诊断）
 * ================================================================ */

int32_t media_pipeline_start_bps_sweep(media_pipeline_t *pst_pipeline,
                                       uint32_t u32_period_s)
{
    if (NULL == pst_pipeline)
    {
        return -1;
    }

    if (0 == pst_pipeline->s32_sub_enable)
    {
        return -2;
    }

    pst_pipeline->u32_sweep_period_s = u32_period_s;
    pst_pipeline->u32_sweep_step     = 0u;
    pst_pipeline->u64_sweep_last_ms  = 0ULL;

    if (0u != u32_period_s)
    {
        CAM_LOG_ERR("!! bps sweep STARTED: sub channel will swing 100%% -> 15%% "
                "-> 100%% every %us. Watch 'aux-sub:' main out rate - "
                "it must stay CONSTANT.", u32_period_s);
    }
    else
    {
        CAM_LOG("bps sweep stopped");
    }

    return 0;
}

/**
 * @brief   推进码率扫描（由 log_stats 每秒调用一次）
 * @note    ★ 台阶序列：100% → 50% → 15% → 100% ...
 *            15% 就是"严重拥塞"的极端情况，用它把差异放大到
 *            一眼可见（而不是在 95%~100% 之间抖，看不出区别）。
 *
 *          ★ 本函数会【改变运行时状态】（改子通道码率）——
 *            这是唯一一个"非纯读"的诊断函数。
 *            它之所以可以改，是因为"扫描"这个动作的本质就是
 *            制造可控的码率抖动，用来现场自证隔离是否生效。
 *            影响面被严格限制在子通道，且只在显式开启后才生效。
 */
void media_pipeline_sweep_tick(media_pipeline_t *pst_pipeline)
{
    static const uint32_t au32_pct[] = { 100u, 50u, 15u };
    uint32_t               u32_base;
    uint32_t               u32_target;
    uint64_t               u64_now_ms;
    uint32_t               u32_step_count;

    if ((0u == pst_pipeline->u32_sweep_period_s) ||
        (0 == pst_pipeline->s32_sub_enable))
    {
        return;
    }

    /* ★ 用 CLOCK_MONOTONIC 而非调 log_stats 的节奏：
     *   log_stats 的调用周期取决于调用方，不能当计时基准。*/
    {
        struct timespec st_ts;

        (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);
        u64_now_ms = (uint64_t)st_ts.tv_sec * 1000ULL +
                     (uint64_t)st_ts.tv_nsec / 1000000ULL;
    }

    if (0ULL == pst_pipeline->u64_sweep_last_ms)
    {
        pst_pipeline->u64_sweep_last_ms = u64_now_ms;
        return;
    }

    if ((u64_now_ms - pst_pipeline->u64_sweep_last_ms) <
        ((uint64_t)pst_pipeline->u32_sweep_period_s * 1000ULL))
    {
        return;
    }

    pst_pipeline->u64_sweep_last_ms = u64_now_ms;

    u32_step_count = (uint32_t)(sizeof(au32_pct) / sizeof(au32_pct[0]));
    pst_pipeline->u32_sweep_step = (pst_pipeline->u32_sweep_step + 1u) %
                                   u32_step_count;

    /* 基准取配置的标称值（而不是当前值）——
     * 否则会越扫越低（每次都在上一次的基础上打折）。*/
    u32_base = pst_pipeline->st_config.u32_sub_bitrate_kbps * 1024u;
    u32_target = (u32_base / 100u) * au32_pct[pst_pipeline->u32_sweep_step];

    /* ★ 下限会被 enc_worker 拦掉（它返回 -3）——
     *   这里取 max 让扫描既能压到最低、又不触发拒绝日志刷屏。
     *   ★ 下限直接读配置而不读通道结构体：该值本就是配置的副本，
     *     而"码率下限"的权威在 enc_worker 内部（它按此拒绝请求）。*/
    if (u32_target < pst_pipeline->st_config.u32_sub_bps_min)
    {
        u32_target = pst_pipeline->st_config.u32_sub_bps_min;
    }

    CAM_LOG_ERR("!! sweep step %u: sub -> %u kbps (main untouched at %u kbps)",
            pst_pipeline->u32_sweep_step, u32_target / 1024u,
            enc_worker_get_bps(pst_pipeline->st_chan_main.pst_worker) / 1024u);

    (void)media_pipeline_set_sub_bps(pst_pipeline, u32_target);

    return;
}

/* ================================================================
 * 3. 日志
 * ================================================================ */

void media_pipeline_log_stats(const media_pipeline_t *pst_pipeline)
{
    media_pipeline_stats_t st_stats;

    /* ★ 诊断扫描借用这个每秒一次的节奏推进（不另起线程）*/
    media_pipeline_sweep_tick((media_pipeline_t *)pst_pipeline);

    if (0 != media_pipeline_get_stats(pst_pipeline, &st_stats))
    {
        return;
    }

    CAM_LOG("stats: cap=%llu drop=%llu err=%llu bufs=%d/%u | "
            "pool free=%u ready=%u flight=%u full=%llu | "
            "enc in=%llu out=%llu key=%llu fail=%llu | "
            "queue=%u drop=%llu | rtsp cli=%u play=%u sent=%llu err=%llu",
            (unsigned long long)st_stats.u64_capture_frames,
            (unsigned long long)st_stats.u64_capture_pool_full,
            (unsigned long long)st_stats.u64_capture_errors,
            st_stats.s32_capture_available, st_stats.u32_capture_buffers,
            st_stats.u32_pool_free, st_stats.u32_pool_ready,
            st_stats.u32_pool_in_flight,
            (unsigned long long)st_stats.u64_pool_push_full,
            (unsigned long long)st_stats.u64_encode_in_frames,
            (unsigned long long)st_stats.u64_encode_out_frames,
            (unsigned long long)st_stats.u64_encode_key_frames,
            (unsigned long long)st_stats.u64_encode_failures,
            st_stats.u32_queue_ready,
            (unsigned long long)st_stats.u64_queue_dropped,
            st_stats.u32_rtsp_clients, st_stats.u32_rtsp_playing,
            (unsigned long long)st_stats.u64_rtsp_frames_sent,
            (unsigned long long)st_stats.u64_rtsp_send_errors);

    /* ★ 录像/侦测单独一行：它们的取值可能是"未启用"，
     *   混在主行里会让那一行时而有时而无，不利于日志比对。*/
    if ((NULL != pst_pipeline->pst_recorder) ||
        (NULL != pst_pipeline->pst_motion) ||
        (NULL != pst_pipeline->pst_event_rec))
    {
        CAM_LOG("aux: rec active=%d frames=%llu err=%llu | "
                "motion frames=%llu trig=%llu state=%d ratio=%u.%02u%% | "
                "evt frames=%llu rec=%d events=%llu pre_roll=%llu",
                st_stats.s32_record_active,
                (unsigned long long)st_stats.u64_record_frames,
                (unsigned long long)st_stats.u64_record_errors,
                (unsigned long long)st_stats.u64_motion_frames,
                (unsigned long long)st_stats.u64_motion_triggers,
                st_stats.s32_motion_state,
                st_stats.u32_motion_ratio_bp / 100u,
                st_stats.u32_motion_ratio_bp % 100u,
                (unsigned long long)st_stats.u64_event_frames,
                st_stats.s32_event_recording,
                (unsigned long long)st_stats.u64_event_events,
                (unsigned long long)st_stats.u64_event_pre_roll);

        /* ★ NPU 单独一行：它的存在与否取决于模型是否加载成功，
         *   而且"armed vs 推理了多少帧"是判断两级架构是否按预期
         *   工作的关键比值 —— 如果 frames 一直等于 motion frames，
         *   说明 armed 窗口没有生效（退化成常开）。*/
        if (NULL != pst_pipeline->pst_npu)
        {
            npu_stats_t st_npu;

            if (0 == npu_detector_get_stats(pst_pipeline->pst_npu,
                                            &st_npu))
            {
                uint64_t u64_mf =
                    (uint64_t)atomic_load(&pst_pipeline->u64_motion_frames);

                CAM_LOG("npu: frames=%llu/%llu(motion) armed=%d state=%d "
                        "boxes=%u | trig=%llu rel=%llu | "
                        "infer avg=%.1fms max=%.1fms",
                        (unsigned long long)st_npu.u64_frames,
                        (unsigned long long)u64_mf,
                        st_npu.s32_armed_left,
                        st_npu.s32_state,
                        st_npu.u32_last_count,
                        (unsigned long long)st_npu.u64_triggers,
                        (unsigned long long)st_npu.u64_releases,
                        (st_npu.u64_frames > 0u)
                            ? ((double)st_npu.u64_infer_us /
                               (double)st_npu.u64_frames / 1000.0) : 0.0,
                        (double)st_npu.u64_max_infer_us / 1000.0);
            }
        }
    }

    /* ★★ 两路编码耗时分布分开打印 —— 这是"隔离真的生效"的观测依据。
     *   按桶打印的目的是看清长尾：若绝大多数落在 5-10ms 桶、
     *   但最慢一帧达 80ms，那问题在抖动而非均值。
     *
     * ★ 为什么必须分开：主/子两路的耗时本来就不同（码率不同 →
     *   编码器内部决策不同）。混在一起看会得到一个"平均值"，
     *   既不能反映主路是否积压，也不能反映子路是否成为瓶颈。
     *
     * ★ enc_worker_log_stats 自己会带通道名（"enc_cost[enc_main]"），
     *   所以这里不需要再传 tag —— 传 NULL 的 worker 会被静默跳过。*/
    enc_worker_log_stats(pst_pipeline->st_chan_main.pst_worker);
    enc_worker_log_stats(pst_pipeline->st_chan_sub.pst_worker);

    /* ★★ 隔离验证的关键一行：子通道码率与输出速率单独可见。
     *   排查"网络拥塞影响录像"时应看：
     *     子路 bps 在变（说明 GCC 在工作），
     *     而主路 out_bytes 的增长速率不变（说明录像质量没被拖）。
     *   两路混在一起打印就失去了这个对比能力。*/
    if (0 != st_stats.s32_sub_active)
    {
        CAM_LOG("aux-sub: bps=%uk out=%llu frames=%llu err=%llu | "
                "main out=%llu frames=%llu (should be UNCHANGED)",
                st_stats.u32_sub_bps / 1024u,
                (unsigned long long)st_stats.u64_sub_out_bytes,
                (unsigned long long)st_stats.u64_sub_out_frames,
                (unsigned long long)st_stats.u64_sub_encode_failures,
                (unsigned long long)st_stats.u64_encode_out_bytes,
                (unsigned long long)st_stats.u64_encode_out_frames);
    }

    /* ★ 全链路各环节耗时（仅当有客户端消费时才输出 ——
     *   发送环节的统计由客户端发送线程填写，无客户端时永远是 0）。*/
    pipeline_stats_log("latency");

    return;
}
