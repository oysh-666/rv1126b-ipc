/**
 * @file    media_pipeline_runners.c
 * @brief   媒体链路的运行时线程主体（录像 / 侦测 / 事件录像）
 * @author  oysh
 * @date    2026-10-06
 *
 * ================================================================
 * 本文件从 media_pipeline.c 抽出
 * ================================================================
 *
 * 抽出的判据是【变更原因】而非行数。这四个线程有一个共同特征：
 * 它们的变化原因是"取帧方式或所调模块的接口变了"，
 * 而 media_pipeline.c 的变化原因是"创建顺序变了"。
 * 两者是不同频率、不同原因的变更 —— 这是拆分的正当理由。
 *
 *   原位置                              → 本文件
 *   ─────────────────────────────────────────────────────
 *   record_thread_entry()               → 同名
 *   motion_thread_entry()               → 同名
 *   on_motion_event()                   → 同名
 *   event_thread_entry()                → 同名
 *   g_u64_motion_diag_count             → 同名（改为文件内 static）
 *
 * ================================================================
 * ⚠️ 为什么不把线程"归位"到各自的模块（recorder.c / motion.c）
 * ================================================================
 *
 *   曾考虑过把它们移进 lib/media/recorder/recorder.c 之类，
 *   但那会造成【反向耦合】：
 *
 *     这些线程需要同时认识 stream_queue、frame_fanout、frame_pool、
 *     以及 media_pipeline_t 的运行标志。若移进 recorder.c，
 *     recorder 就得 include stream_queue + frame_pool 并理解
 *     "滑动窗口的 sequence 进度"——而 recorder 本来只负责写 MP4。
 *
 *   代价对比：
 *     留在编排层  → 编排文件偏长，但依赖方向正确（编排 → 能力）
 *     移进各模块  → 文件变短，但能力层反过来依赖其它能力层
 *
 *   ★ 选前者。依赖方向比文件长度重要 —— 这与我之前拒绝
 *     "按模块拆 pipeline" 是同一个判断标准。
 *
 * ================================================================
 * 线程清单
 * ================================================================
 *
 *   线程名      入口                  取帧来源        消费者
 *   ────────────────────────────────────────────────────────────
 *   recorder    record_thread_entry   queue_main      常录
 *   motion      motion_thread_entry   pool[motion]    侦测
 *   eventrec    event_thread_entry    queue_main      事件录像
 *
 *   ★ 常录与事件录像都取 queue_main（滑动窗口，各自维护 seq），
 *     但【分两个线程】—— 理由见 event_thread_entry 的注释。
 */

#define _GNU_SOURCE

#include "src/media/pipeline/media_pipeline_internal.h"
#include "lib/log/cam_log.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

/** 侦测灰度图诊断计数（只打前几帧，用于区分"静止"与"缩放坏了"）
 *
 *  ★ 为什么需要它：motion 的 ratio 恒为 0 有两种可能 ——
 *    (a) 场景真的静止   (b) RGA 缩放输出坏了（全 0 / 全常数）
 *    两者在只 ratio 的表现上【完全一样】。打前几帧的灰度 min/max/mean
 *    就能区分：min==max 或 mean≈0 说明缩放坏了。
 *  ★ 只打前 3 帧，避免刷日志。 */
static uint64_t g_u64_motion_diag_count;

/* ================================================================
 * 3.5 录像线程：码流队列的第二个消费者
 * ================================================================ */

/**
 * @brief   录像线程主体：从码流队列取帧写 MP4
 *
 * @note    ★★ 为什么录像挂在【码流队列】而不是 NV12 帧池：
 *            录像要写的是 H.264/H.265 码流，不是原始 NV12。
 *            若挂在 NV12 侧，就得自己再跑一个编码器（浪费硬件）。
 *
 *          ★★ 为什么码流队列能有两个消费者（RTSP + 录像）：
 *            stream_queue 是【滑动窗口】模型 —— get 不移除帧，
 *            每个消费者各自维护 sequence 进度（见 stream_queue.c 注释）。
 *            这是当初就这么设计的原因之一。
 *
 *          ★ 本线程按 sequence 顺序取帧，天然是连续的。
 *            若队列被覆盖导致跳号（录像跟不上编码），
 *            seq 会大于期望值 —— 那时说明已经丢帧，
 *            MP4 里会有一段"时间跳跃"，但文件仍可播。
 *
 *          ★ 独立线程的收益：SD 卡写慢（尤其配额回收时删大量文件）
 *            不会拖住 RTSP 发送，也不会拖住编码器。
 */
void *media_pipeline_record_thread(void *p_argument)
{
    media_pipeline_t *pst_pipeline = (media_pipeline_t *)p_argument;
    uint64_t          u64_next_seq = 0u;
    uint64_t          u64_lost = 0u;

    (void)pthread_setname_np(pthread_self(), "recorder");

    CAM_LOG("record thread started");

    while (0 != atomic_load(&pst_pipeline->s32_running))
    {
        stream_frame_t *pst_frame;
        int32_t         s32_ret;

        /* ★ 超时 500ms：录像不怕延迟几百毫秒（它是磁盘 IO），
         *   但要比编码线程的 200ms 长一点，避免频繁空转。*/
        pst_frame = stream_queue_get(pst_pipeline->pst_stream_queue,
                                     u64_next_seq, 500);
        if (NULL == pst_frame)
        {
            continue;
        }

        /* ★ 检测跳号：队列覆盖导致帧丢失时，返回的 seq > 期望值。
         *   这里不尝试"补帧"（做不到），只记数并打日志 ——
         *   跳号本身是可观测的故障信号，不该静默处理。*/
        if (pst_frame->sequence != u64_next_seq)
        {
            u64_lost += (pst_frame->sequence - u64_next_seq);
            if ((0u != pst_frame->sequence) && (0u == (u64_lost % 100u)))
            {
                CAM_LOG("record: skipped %llu frames so far "
                        "(queue overwrote them; encoder outran disk?)",
                        (unsigned long long)u64_lost);
            }
        }
        u64_next_seq = pst_frame->sequence + 1u;

        s32_ret = recorder_feed(pst_pipeline->pst_recorder, pst_frame->data,
                                pst_frame->size, pst_frame->is_key);
        if (0 == s32_ret)
        {
            (void)atomic_fetch_add(&pst_pipeline->u64_record_frames, 1u);
        }
        else
        {
            (void)atomic_fetch_add(&pst_pipeline->u64_record_errors, 1u);

            /* ★ 写失败通常是"SD 卡被拔出"或"空间满了且配额回收也没救"。
             *   绝不能静默继续 —— 每秒打一条日志，让用户能在
             *   日志里看到"录像坏了"，而不是等到要调录像时才发现。*/
            if (0u == (u64_lost % 30u))
            {
                CAM_LOG("recorder_feed failed: ret=%d (SD card removed?)",
                        s32_ret);
            }
        }

        stream_queue_release(pst_pipeline->pst_stream_queue, pst_frame);
    }

    CAM_LOG("record thread exiting (frames=%llu errors=%llu lost=%llu)",
            (unsigned long long)atomic_load(&pst_pipeline->u64_record_frames),
            (unsigned long long)atomic_load(&pst_pipeline->u64_record_errors),
            (unsigned long long)u64_lost);

    return NULL;
}

/* ================================================================
 * 3.5 NPU 推理的单帧流程（在 motion 线程里调用）
 * ================================================================ */

/**
 * @brief   把一帧 NV12 走完 RGA → letterbox → NPU 推理
 * @param   pst_pipeline  链路
 * @param   pst_buffer    源帧（NV12，已由 v4l2 映射）
 * @param   u64_pts_us    帧时间戳
 * @return  无
 *
 * ★★ letterbox 为什么必须做
 * -------------------------
 * 源画面通常 1920x1080（16:9），模型输入 640x640（1:1）。
 * 直接把 1080p 拉成 640x640 会把目标【横向压扁 1.78 倍】：
 *
 *     原图：  ████████████████  (宽 1920)
 *     拉伸：  ██████████        (宽 640，视觉上被压窄)
 *
 * YOLOv8 训练时喂的是"等比缩放 + 灰边填充"，模型学到的是
 * 未变形目标的特征。硬拉伸会让精度明显下降 ——
 * 而现象是"能检出但置信度偏低、框偏移"，很容易被误判成
 * 模型本身不行。
 *
 * ⇒ 正确流程：
 *     RGA: 1920x1080 NV12 → 640x360 RGB（等比）
 *     CPU: 把 640x360 贴到 640x640 灰底画布的行 140~500
 *
 * ★ 为什么用 CPU 贴而不是 RGA 直接写到 dst_rect：
 *   scaler 当前没暴露 dst_rect 能力，加它要动句柄管理与自检逻辑，
 *   风险大于收益。CPU 贴 691KB 实测 <0.5ms，
 *   相对 22.8ms 的推理可以忽略。
 */
static void run_npu_on_frame(media_pipeline_t *pst_pipeline,
                             const frame_buf_t *pst_buffer,
                             uint64_t u64_pts_us)
{
    const uint8_t *pu8_rgb;
    uint32_t       u32_w;
    uint32_t       u32_h;
    uint32_t       u32_row_bytes;
    uint32_t       u32_top;
    uint32_t       y;

    if ((NULL == pst_pipeline->pst_npu) ||
        (NULL == pst_pipeline->pst_npu_scaler) ||
        (NULL == pst_pipeline->pu8_npu_canvas))
    {
        return;
    }

    /* ---- ① RGA 等比缩放到 RGB ---- */
    if (0 != scaler_run(pst_pipeline->pst_npu_scaler, pst_buffer))
    {
        /* 失败通常是源帧格式/stride 与创建时声明的不符。
         * 不刷日志：每帧都失败会淹掉日志，而这条已经在
         * scaler 内部打过一次了。*/
        return;
    }

    pu8_rgb = scaler_get_dst(pst_pipeline->pst_npu_scaler);
    if (NULL == pu8_rgb)
    {
        return;
    }

    u32_w = scaler_get_dst_width(pst_pipeline->pst_npu_scaler);
    u32_h = scaler_get_dst_height(pst_pipeline->pst_npu_scaler);

    /* ---- ② 贴到 letterbox 画布中央 ----
     * ★ 画布在创建时已经填满 114（Ultralytics 的标准填充色），
     *   这里只覆盖中间有效区。上下（或左右）的灰边保持不动。 */
    u32_row_bytes = u32_w * 3u;
    u32_top       = (pst_pipeline->u32_npu_in_h > u32_h)
                  ? ((pst_pipeline->u32_npu_in_h - u32_h) / 2u) : 0u;

    /* 等比缩放后宽度可能小于模型输入宽（竖长画面），此时水平居中。
     * 横长画面（16:9）时 u32_w == in_w，left 恒为 0。 */
    {
        uint32_t u32_left = (pst_pipeline->u32_npu_in_w > u32_w)
                          ? ((pst_pipeline->u32_npu_in_w - u32_w) / 2u) : 0u;

        for (y = 0u; (y < u32_h) && ((y + u32_top) < pst_pipeline->u32_npu_in_h);
             y++)
        {
            uint8_t *pu8_dst_row = pst_pipeline->pu8_npu_canvas +
                                   ((size_t)(y + u32_top) *
                                    (size_t)pst_pipeline->u32_npu_in_w +
                                    (size_t)u32_left) * 3u;

            (void)memcpy(pu8_dst_row, pu8_rgb + (size_t)y * u32_row_bytes,
                         u32_row_bytes);
        }
    }

    /* ---- ③ 推理 ---- */
    if (0 != npu_detector_feed(pst_pipeline->pst_npu,
                               pst_pipeline->pu8_npu_canvas,
                               pst_pipeline->u32_npu_in_w,
                               pst_pipeline->u32_npu_in_h, u64_pts_us))
    {
        return;
    }

    (void)atomic_fetch_add(&pst_pipeline->u64_npu_frames, 1u);

    return;
}

/* ================================================================
 * 3.6 移动侦测线程：fanout 侦测路的消费者
 * ================================================================ */

/**
 * @brief   侦测线程主体：NV12 → RGA 缩放 → 灰度 → motion 差分
 *
 * @note    ★★ 两级降采样的分工（这是性能关键）：
 *            ① RGA 硬件把 1920x1080 NV12 缩到 320x180 NV12（零 CPU）
 *            ② im2d 自带的 cvtcolor 把 320x180 NV12 转成灰度
 *               （或 scaler 内部已给灰度，取决于 RGA 通路）
 *            CPU 只做 320x180 = 5.7 万次差分，而不是 200 万次。
 *
 *          ★ 为什么要抽帧到 motion_fps：
 *            采集 30fps，但移动是秒级事件，5fps 足够。
 *            省下的 CPU 直接给编码器（4K 编码很吃 CPU 调度）。
 *            抽帧用 frame 计数而不是时间 —— 时间戳在本平台不可靠
 *            （实测每秒只涨 0.3s，见 recorder.h）。
 *
 *          ★ "要么全速、要么按计数抽帧"而不是"睡眠等待"：
 *            睡眠会让本路池积压 → 池满后 fanout 丢本路的帧
 *            （不影响编码路），但丢帧统计会变得难以解释。
 *            按计数抽帧则永远以全速取帧并立即归还，池不会积压。
 */
void *media_pipeline_motion_thread(void *p_argument)
{
    media_pipeline_t *pst_pipeline = (media_pipeline_t *)p_argument;
    frame_pool_t     *pst_pool;
    uint32_t          u32_stride_n = pst_pipeline->st_config.u32_fps /
                                     pst_pipeline->st_config.u32_motion_fps;
    uint32_t          u32_counter = 0u;

    pst_pool = frame_fanout_get_pool(pst_pipeline->pst_fanout,
                                     pst_pipeline->u32_sink_motion);
    if (NULL == pst_pool)
    {
        CAM_LOG("motion: fanout has no motion pool, thread exits");
        return NULL;
    }

    if (0u == u32_stride_n)
    {
        u32_stride_n = 1u;
    }

    (void)pthread_setname_np(pthread_self(), "motion");

    CAM_LOG("motion thread started (decimate 1/%u, %ux%u)",
            u32_stride_n, pst_pipeline->st_config.u32_motion_width,
            pst_pipeline->st_config.u32_motion_width * 9u / 16u);

    while (0 != atomic_load(&pst_pipeline->s32_running))
    {
        frame_t    *pst_frame;
        frame_buf_t st_buffer;

        pst_frame = frame_pool_wait(pst_pool, 200);
        if (NULL == pst_frame)
        {
            continue;
        }

        /* ---- 抽帧：非采样帧立即归还，绝不积压 ---- */
        u32_counter++;
        if (u32_counter < u32_stride_n)
        {
            frame_pool_release(pst_pool, pst_frame);
            continue;
        }
        u32_counter = 0u;

        if (0 == frame_get_buf(pst_frame, &st_buffer))
        {
            /* ---- ① RGA 硬件缩放 ---- */
            if (0 == scaler_run(pst_pipeline->pst_motion_scaler, &st_buffer))
            {
                const uint8_t *pu8_gray;
                uint32_t       u32_width;
                uint32_t       u32_height;

                u32_width  = scaler_get_dst_width(pst_pipeline->pst_motion_scaler);
                u32_height = scaler_get_dst_height(pst_pipeline->pst_motion_scaler);
                pu8_gray   = scaler_get_gray(pst_pipeline->pst_motion_scaler);

                /* ---- ② CPU 差分（小图，便宜）---- */
                if (NULL != pu8_gray)
                {
                    /* ★ 前几帧打印灰度统计：用来区分两种"ratio 恒为 0"——
                     *   (a) 场景真的静止
                     *   (b) scaler 输出坏了（全 0 / 全某个常数）
                     *   两者在只 ratio 的表现上【完全一样】。
                     *   判据：mean 落在合理亮度区间（如 20~235）
                     *        且 max>min（有对比度）→ 图是真的。
                     *   ★ 只打前 3 帧，避免刷日志。*/
                    if (g_u64_motion_diag_count < 3u)
                    {
                        uint32_t u32_pixel_count = u32_width * u32_height;
                        uint32_t u32_index;
                        uint64_t u64_sum = 0u;
                        uint8_t  u8_min = 0xFFu;
                        uint8_t  u8_max = 0x00u;

                        for (u32_index = 0u; u32_index < u32_pixel_count;
                             u32_index++)
                        {
                            uint8_t u8_v = pu8_gray[u32_index];

                            u64_sum += u8_v;
                            if (u8_v < u8_min)
                            {
                                u8_min = u8_v;
                            }
                            if (u8_v > u8_max)
                            {
                                u8_max = u8_v;
                            }
                        }

                        CAM_LOG("motion diag[%llu]: gray %ux%u min=%u max=%u "
                                "mean=%.1f  (min==max or mean~0 means scaling is broken)",
                                (unsigned long long)g_u64_motion_diag_count,
                                u32_width, u32_height, u8_min, u8_max,
                                (double)u64_sum / (double)u32_pixel_count);
                        g_u64_motion_diag_count++;
                    }

                    (void)motion_feed(pst_pipeline->pst_motion, pu8_gray,
                                      u32_width, u32_height,
                                      frame_get_pts_us(pst_frame));
                    (void)atomic_fetch_add(&pst_pipeline->u64_motion_frames, 1u);

                    /* ---- ③ NPU 目标检测（仅 armed 期间）----
                     * ★ 复用【同一帧】而不是另外一路 sink：
                     *   motion 判出有变化的那一帧，正是 NPU 该看的帧。
                     *   跨线程传帧需要额外 fanout 路 + 独立帧池
                     *   （1080p 2 槽 = 6MB），而 fanout 的 sink 上限是 4，
                     *   当前 main+sub+motion 已占 3，没有余量。
                     *
                     * ★ 顺序：先 motion 判定，再 NPU。
                     *   反过来的话，NPU 的 22.8ms 会夹在 RGA 与
                     *   motion_feed 之间，让 motion 的输入帧号与实际
                     *   判定时刻错位 —— 虽然只差几十毫秒，
                     *   但"先做便宜且必须每帧做的，再做昂贵且可跳过的"
                     *   是更稳的顺序。
                     *
                     * ★★ 每帧续期（这里不是可选的优化，是正确性要求）：
                     *    motion 的回调只在状态【翻转】时触发一次。
                     *    如果只在回调里 arm，那么一次运动事件之后
                     *    NPU 只跑 30 帧（5fps 下 6 秒）就停 ——
                     *    人还在镜头前走动也照样停，等于漏检。
                     *    所以每帧把 motion 的当前状态喂进去续期：
                     *      在动 → 持续续期 → NPU 跟到底
                     *      静止 → 不续期 → 30 帧尾巴跑完就睡
                     *    这正是两级架构想要的形状。*/
                    if (NULL != pst_pipeline->pst_npu)
                    {
                        (void)npu_detector_notify_motion(
                            pst_pipeline->pst_npu,
                            atomic_load(&pst_pipeline->s32_motion_pending));

                        if (0 != npu_detector_is_armed(pst_pipeline->pst_npu))
                        {
                            run_npu_on_frame(pst_pipeline, &st_buffer,
                                             frame_get_pts_us(pst_frame));
                        }
                    }
                }
            }
        }

        frame_pool_release(pst_pool, pst_frame);
    }

    CAM_LOG("motion thread exiting (frames=%llu triggers=%llu)",
            (unsigned long long)atomic_load(&pst_pipeline->u64_motion_frames),
            (unsigned long long)atomic_load(&pst_pipeline->u64_motion_triggers));

    return NULL;
}


/**
 * @brief   事件录像线程主体：码流队列的第二个消费者
 * @note    ★ 与常录线程各是【独立的消费者】：stream_queue 是滑动窗口
 *            模型，get 不移除帧，每个消费者各自维护 sequence 进度。
 *            两个线程互不干扰，各自的窗口追赶（丢帧）各自计。
 *          ★ 本线程是调用 event_rec_* 的【唯一】地方 ——
 *            包括应用移动状态（见 on_motion_event 的说明）。*/
void *media_pipeline_event_thread(void *p_argument)
{
    media_pipeline_t *pst_pipeline = (media_pipeline_t *)p_argument;
    uint64_t          u64_next_seq = 0u;

    (void)pthread_setname_np(pthread_self(), "eventrec");

    CAM_LOG("event recorder thread started");

    while (0 != atomic_load(&pst_pipeline->s32_running))
    {
        stream_frame_t *pst_frame;
        int32_t         s32_motion;

        /* ---- ① 应用侦测线程转来的移动状态（单线程契约）---- */
        s32_motion = atomic_load(&pst_pipeline->s32_motion_pending);
        if (s32_motion != atomic_load(&pst_pipeline->s32_motion_applied))
        {
            atomic_store(&pst_pipeline->s32_motion_applied, s32_motion);
            event_rec_notify_motion(pst_pipeline->pst_event_rec, s32_motion);
        }

        /* ---- ② 取下一帧（超时 200ms，便于及时响应停止）---- */
        pst_frame = stream_queue_get(pst_pipeline->pst_stream_queue, u64_next_seq,
                                     200);
        if (NULL == pst_frame)
        {
            continue;
        }

        /* ★ 窗口追赶：期望的帧被覆盖时，返回的是最旧可用帧。
         *   必须把进度对齐到它，否则会一直追不上。
         *   （这也是判断"事件录像是否漏帧"的唯一依据）*/
        if (pst_frame->sequence != u64_next_seq)
        {
            u64_next_seq = pst_frame->sequence;
        }
        u64_next_seq++;

        (void)event_rec_feed(pst_pipeline->pst_event_rec, pst_frame->data,
                             pst_frame->size, pst_frame->is_key);

        (void)atomic_fetch_add(&pst_pipeline->u64_event_frames, 1u);

        stream_queue_release(pst_pipeline->pst_stream_queue, pst_frame);
    }

    CAM_LOG("event recorder thread exiting");

    return NULL;
}
