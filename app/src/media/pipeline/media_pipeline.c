/**
 * @file    media_pipeline.c
 * @brief   媒体链路接线与生命周期
 * @author  oysh
 * @date    2026-09-18
 *
 * 本文件是"创建顺序"这件事的唯一权威 —— 顺序错了画面就不对，
 * 所以顺序连同理由一起写在这里，而不是散在 main.c 里。
 */

#define _GNU_SOURCE

#include "src/media/pipeline/media_pipeline.h"
#include "src/media/pipeline/media_pipeline_internal.h"
#include "lib/log/cam_log.h"
#include "lib/media/stats/pipeline_stats.h"
#include "lib/media/stream/enc_worker.h"
#include "lib/media/frame/frame_pool.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ================================================================
 * 1. 链路句柄
 *
 * ★★ enc_channel_t 与 struct media_pipeline_t 的【定义】已搬到
 *    media_pipeline_internal.h（2026-10）。
 *
 *    原因：诊断与扫描逻辑（media_pipeline_diag.c）需要读几乎全部
 *    字段。给每个字段写 getter 会膨胀出几十个函数，且让诊断代码
 *    变成 get_x() 的堆砌 —— 那比直接读字段更难读。
 *
 *    提到 internal 头文件后：
 *      · 同模块的多个 .c 可以共享内部状态（这是我们要的）
 *      · 对外仍是【完全不透明指针】—— media_pipeline.h 只声明
 *        typedef 与函数，外部看不到任何字段，封装性没有降低
 *      · 用"只允许 src/ 下的本模块 .c 包含"这条纪律约束可见范围
 *        （见 internal.h 文件头的使用说明）
 * ================================================================ */


/* ================================================================
 * 3. 创建：按序建各模块（★ 顺序即正确性，理由逐条写在下面）
 *
 * ★★ 本文件里【只放】这个 create 函数与 start/stop/destroy 的顺序逻辑。
 *    "怎么建"（各模块的参数装配）在 media_pipeline_setup.c；
 *    "线程怎么跑"在 media_pipeline_runners.c；
 *    "统计怎么打"在 media_pipeline_diag.c。
 *
 *    拆分的判据是【变更原因】：改配置只碰 setup.c，
 *    改线程只碰 runners.c，而本文件只在"创建顺序"变化时改 —— 
 *    那是最罕见、也最需要慎重的改动。
 * ================================================================ */

media_pipeline_t *media_pipeline_create(const media_config_t *pst_config)
{
    media_pipeline_t *pst_pipeline;

    if (NULL == pst_config)
    {
        return NULL;
    }

    pst_pipeline = (media_pipeline_t *)calloc(1u, sizeof(*pst_pipeline));
    if (NULL == pst_pipeline)
    {
        CAM_LOG("out of memory for pipeline");
        return NULL;
    }

    pst_pipeline->st_config = *pst_config;

    /* ---------- ① 码流队列 ---------- */
    pst_pipeline->pst_stream_queue =
        stream_queue_create(pst_config->u32_queue_slots,
                            pst_config->u32_queue_frame_bytes);
    if (NULL == pst_pipeline->pst_stream_queue)
    {
        CAM_LOG("stream queue create failed (%u slots x %u bytes)",
                pst_config->u32_queue_slots, pst_config->u32_queue_frame_bytes);
        goto on_fail;
    }

    /* ---------- ② 采集与编码器（顺序耦合）----------
     * ★ 必须在 fanout 之前：fanout 的令牌槽位数 = 采集缓冲数，
     *   且它的回收回调需要采集实例作上下文。*/
    if (0 != pipeline_setup_capture_and_encoder(pst_pipeline))
    {
        goto on_fail;
    }

    /* ---------- ③ NV12 分发器（给编码/侦测各一路）----------
     * ★ 必须在建 worker【之前】：worker 需要它自己的帧池，
     *   而池由 fanout 按 sink 索引创建。*/
    if (0 != pipeline_setup_fanout(pst_pipeline))
    {
        goto on_fail;
    }

    /* ---------- ③.1 主通道运行时工作单元 ----------
     * ★ 位置由依赖链决定：chan_setup（在 ② 里）→ fanout_add_sink
     *   → 帧池 → worker。少一步池就是 NULL。*/
    if (0 != pipeline_chan_start_worker(pst_pipeline,
                                        &pst_pipeline->st_chan_main,
                                        "enc_main",
                                        pst_config->u32_bitrate_kbps * 1024u,
                                        0,      /* 不可控：见下方说明 */
                                        1))     /* 记录 pipeline_stats */
    {
        CAM_LOG("main encoder worker setup failed");
        goto on_fail;
    }

    /* ---------- ④ 录像实例（不启动，只创建）---------- */
    if (0 != pipeline_setup_recorder(pst_pipeline))
    {
        goto on_fail;
    }

    /* ---------- ⑤ 移动侦测（scaler + motion）---------- */
    if (0 != pipeline_setup_motion(pst_pipeline))
    {
        goto on_fail;
    }

    /* ---------- ⑤.1 NPU 目标检测（可选，依赖侦测作触发源）----------
     * ★ 必须排在 setup_motion 之后：它要读 st_config 里 motion 的配置
     *   来判断"有没有触发源"，且失败时会回滚自己的资源。
     * ★ 排在 setup_event_rec 之前：将来"有人才录事件"的联动需要
     *   事件录像实例已存在。目前只是置标志，顺序不敏感，
     *   但先建 NPU 更符合依赖方向（事件录制是消费者）。*/
    if (0 != pipeline_setup_npu(pst_pipeline))
    {
        goto on_fail;
    }

    /* ---------- ⑥ 事件录像（依赖侦测作为触发源）---------- */
    if (0 != pipeline_setup_event_rec(pst_pipeline))
    {
        goto on_fail;
    }

    /* ---------- ⑦ 子编码通道（WebRTC 专用，可选）----------
     * ★ 放在 fanout【之后】：要先知道子路的路索引。
     * ★ 放在主通道【之后】：它共用 st_encoder_format（采集真实格式），
     *   而那个字段由 pipeline_setup_capture_and_encoder 填。*/
    if (0 != pst_config->b_sub_encode_enable)
    {
        if (0 == pst_pipeline->s32_sub_enable)
        {
            CAM_LOG_ERR("!! sub encode requested but fanout has no sub sink - "
                    "sub encode DISABLED");
        }
        else if (0 != pipeline_chan_setup(pst_pipeline,
                                          &pst_pipeline->st_chan_sub,
                                          pst_pipeline->st_chan_sub.u32_sink_index,
                                          "enc_sub",
                                          pst_config->u32_sub_bitrate_kbps * 1024u,
                                          1,      /* 可控（GCC）*/
                                          0))     /* 不记 pipeline_stats */
        {
            CAM_LOG("sub encoder channel setup failed - sub encode DISABLED");
            pst_pipeline->s32_sub_enable = 0;
        }
        else if (0 != pipeline_chan_start_worker(
                     pst_pipeline, &pst_pipeline->st_chan_sub, "enc_sub",
                     pst_config->u32_sub_bitrate_kbps * 1024u,
                     1,      /* 可控（GCC）*/
                     0))     /* 不记 pipeline_stats */
        {
            /* ★ 码率可控是 WebRTC 的前提条件，不能降级 ——
             *   若 worker 建不起来，宁可整个子路关掉，
             *   否则 WebRTC 会跑在一条"改不了码率"的通道上。*/
            CAM_LOG("sub encoder worker setup failed - sub encode DISABLED");
            pst_pipeline->s32_sub_enable = 0;
        }
        else
        {
            CAM_LOG("sub encode: %ukbps (controlled by WebRTC GCC)",
                    pst_config->u32_sub_bitrate_kbps);
        }
    }

    /* ---------- ⑦ 回放索引（可选，供 RTSP /cam/playback）----------
     * ★ 只在开了录像时才有意义（没录像就没什么可回放）。
     * ★ 索引是一次性扫盘（readdir + stat），失败不影响推流：
     *   拿不到索引就只是"回放不可用"，DESCRIBE 会返回 404。*/
    if (0 != pst_config->b_record_enable)
    {
        pst_pipeline->pst_playback =
            playback_create(pst_config->str_record_dir,
                            PLAYBACK_INCLUDE_ALL);
        if (NULL == pst_pipeline->pst_playback)
        {
            CAM_LOG_ERR("!! playback index create failed - /cam/playback "
                    "will return 404");
        }
        else
        {
            playback_stats_t st_pb;

            (void)memset(&st_pb, 0, sizeof(st_pb));
            (void)playback_get_stats(pst_pipeline->pst_playback, &st_pb);
            CAM_LOG("playback index: %u segs (%u normal + %u event) "
                    "-> %s",
                    st_pb.u32_total, st_pb.u32_normal, st_pb.u32_event,
                    pst_config->str_record_dir);
        }
    }

    /* ---------- ⑧ 接线 ---------- */
    if (0 != pipeline_wire(pst_pipeline))
    {
        goto on_fail;
    }

    /* ---------- ⑥ RTSP 服务端（只建，不启动）---------- */    {
        rtsp_server_config_t st_rtsp_cfg;

        (void)memset(&st_rtsp_cfg, 0, sizeof(st_rtsp_cfg));
        st_rtsp_cfg.u16_port         = pst_config->u16_rtsp_port;
        st_rtsp_cfg.str_stream_path  = pst_config->str_stream_path;
        st_rtsp_cfg.pst_stream_queue = pst_pipeline->pst_stream_queue;
        st_rtsp_cfg.s32_is_h265      = pst_config->s32_is_h265;
        /* ★ 帧率必须传下去：RTP 时间戳由【采集 PTS 相对首帧的累计值】
         *   推出（见 rtp_packetizer_set_timestamp），fps 只用于回退方案
         *   与回放限速（tick = 1000/fps）。*/
        st_rtsp_cfg.u32_fps          = pst_config->u32_fps;

        /* ★ 回放：把索引实例交给 RTSP 共享（可为 NULL）*/
        st_rtsp_cfg.p_playback        = pst_pipeline->pst_playback;
        st_rtsp_cfg.str_playback_path = "/cam/playback";

        pst_pipeline->pst_rtsp_server = rtsp_server_create(&st_rtsp_cfg);
        if (NULL == pst_pipeline->pst_rtsp_server)
        {
            CAM_LOG("rtsp server create failed (port %u in use? need root?)",
                    pst_config->u16_rtsp_port);
            goto on_fail;
        }
    }

    /* ---------- ⑨ WebRTC（GStreamer webrtcbin，取子通道队列）----------
     * ★ 必须在子通道建立【之后】：它取的是 st_chan_sub.pst_queue。
     * ★ 顺序约束与归档前一致（那条隔离原则与 WebRTC 实现无关）。*/
    if (0 != pipeline_setup_wrtc(pst_pipeline))
    {
        goto on_fail;
    }

    CAM_LOG("pipeline created: %ux%u@%ufps -> rtsp :%u%s",
            pst_config->u32_width, pst_config->u32_height,
            pst_config->u32_fps, pst_config->u16_rtsp_port,
            pst_config->str_stream_path);

    return pst_pipeline;

on_fail:
    media_pipeline_destroy(pst_pipeline);

    return NULL;
}

/* ================================================================
 * 5. 启动 / 停止
 * ================================================================ */

int32_t media_pipeline_start(media_pipeline_t *pst_pipeline)
{
    int32_t s32_result;

    if (NULL == pst_pipeline)
    {
        return -1;
    }

    if (0 != atomic_load(&pst_pipeline->s32_running))
    {
        CAM_LOG("pipeline already running");
        return 0;
    }

    pipeline_stats_reset();

    /* ★ 采集→用户态的固有基线延迟（实测 32.66ms，恒定）。
     *   它是驱动填完 PTS 后，帧还要走完 ISP 输出 + DMA + vb2 队列 +
     *   select 唤醒 + DQBUF 才到用户态的物理耗时。
     *   它是【物理流水线深度】而非我们要观测的排队/计算开销，
     *   所以在统计里扣除，否则"帧池排队"会被虚报成 32.7ms+。
     *   ★ 该值与本平台强相关（不同 sensor/分辨率可能不同），
     *     实测方法见 app/tools/pts_probe.c。*/
    pipeline_stats_set_baseline_ns(32660000ULL);

    atomic_store(&pst_pipeline->s32_running, 1);

    /* ---------- ① 3A：必须在采集 STREAMON 之前 ----------
     * 无 3A 时 sensor 停在最小曝光，画面亮度仅 ~30，
     * 编出来的码流结构正确但人眼看到的是全黑 —— 这不是链路故障，
     * 而是"没启动 AE"的必然结果。所以这里失败只告警不终止：
     * 链路本身仍可验证。*/
    if (0 == aiq_init(&pst_pipeline->st_aiq, 0u,
                      pst_pipeline->st_config.str_iq_path))
    {
        pst_pipeline->s32_aiq_started = 1;
        CAM_LOG("AIQ started: sensor=%s iq=%s",
                aiq_get_sensor_name(&pst_pipeline->st_aiq),
                pst_pipeline->st_config.str_iq_path);
    }
    else
    {
        CAM_LOG_ERR("!! AIQ init failed - picture will be dark, check %s",
                pst_pipeline->st_config.str_iq_path);
    }

    /* ---------- ② RTSP 监听：先起来，客户端早点连上也不丢帧 ---------- */
    if (0 != rtsp_server_start(pst_pipeline->pst_rtsp_server))
    {
        CAM_LOG("rtsp server start failed on port %u",
                pst_pipeline->st_config.u16_rtsp_port);
        s32_result = -5;
        goto on_fail;
    }
    pst_pipeline->s32_rtsp_started = 1;
    CAM_LOG("rtsp server listening on :%u%s",
            pst_pipeline->st_config.u16_rtsp_port,
            pst_pipeline->st_config.str_stream_path);

    /* ---------- ③ 编码线程：先能消费，再开生产 ----------
     * ★ 线程生命周期已收进 enc_worker —— 这里只负责"何时起"，
     *   不再管"线程参数怎么传"（原实现要堆分配 enc_thread_arg_t
     *   以避免栈失效，那个坑现在由 enc_worker 内部处理）。*/
    if (0 != enc_worker_start(pst_pipeline->st_chan_main.pst_worker))
    {
        CAM_LOG("main encoder worker start failed");
        s32_result = -3;
        goto on_fail;
    }

    /* ---------- ③.0 子编码线程（WebRTC 专用）---------- */
    if (0 != pst_pipeline->s32_sub_enable)
    {
        if (0 != enc_worker_start(pst_pipeline->st_chan_sub.pst_worker))
        {
            /* ★ 子路起不来不该拖死整机：它是"额外能力"，
             *   而主路+录像才是产品核心职责。*/
            CAM_LOG_ERR("!! sub encoder worker start failed - sub encode OFF");
            pst_pipeline->s32_sub_enable = 0;
        }
    }

    /* ---------- ③.1 录像：先开录再开采集 ----------
     * ★ 顺序理由：recorder_start 要在第一个码流帧到达【之前】完成。
     *   若在采集启动之后再 start，前几帧会被 record 线程遇到
     *   尚未 active 的 recorder 而丢弃（recorder_feed 返回 -1），
     *   表现为每个录像文件开头少几帧。
     *
     * ★ 失败只告警不终止：录像依赖 SD 卡这种外部资源，
     *   它坏了不应连推流一起停 —— 推流是本进程的核心职责
     *   （用户能远程看到画面才能发现录像坏了）。*/
    if (NULL != pst_pipeline->pst_recorder)
    {
        if (0 != recorder_start(pst_pipeline->pst_recorder))
        {
            CAM_LOG_ERR("!! recorder_start failed - recording DISABLED "
                    "(dir=%s, SD card mounted?)",
                    pst_pipeline->st_config.str_record_dir);
            recorder_destroy(pst_pipeline->pst_recorder);
            pst_pipeline->pst_recorder = NULL;
        }
    }

    if (NULL != pst_pipeline->pst_recorder)
    {
        if (0 != pthread_create(&pst_pipeline->st_record_thread, NULL,
                                media_pipeline_record_thread, pst_pipeline))
        {
            CAM_LOG("record thread create failed, stopping recorder");
            (void)recorder_stop(pst_pipeline->pst_recorder);
            recorder_destroy(pst_pipeline->pst_recorder);
            pst_pipeline->pst_recorder = NULL;
        }
        else
        {
            atomic_store(&pst_pipeline->s32_record_thread_live, 1);
            CAM_LOG("recording to %s (seg=%us)",
                    pst_pipeline->st_config.str_record_dir,
                    pst_pipeline->st_config.u32_record_seg_sec);
        }
    }

    /* ---------- ③.2 移动侦测线程 ---------- */
    if (NULL != pst_pipeline->pst_motion)
    {
        if (0 != pthread_create(&pst_pipeline->st_motion_thread, NULL,
                                media_pipeline_motion_thread, pst_pipeline))
        {
            CAM_LOG("motion thread create failed - detection OFF");
        }
        else
        {
            atomic_store(&pst_pipeline->s32_motion_thread_live, 1);
        }
    }

    /* ---------- ③.3 事件录像：依赖码流队列与侦测 ----------
     * ★ 顺序理由：
     *   ① event_rec_start 要在第一个码流帧到达【之前】完成 ——
     *      否则前几帧会因"未启动"被 reject，预录缓冲开头就缺一块。
     *   ② 但 event_rec_start 不碰文件（事件文件在触发时才建），
     *      所以它可以在采集启动之前或之后，只要在事件线程之前。
     *
     * ★ 失败只告警不终止（与常录一致）：SD 卡/目录问题不应
     *   连推流一起停。*/
    if (NULL != pst_pipeline->pst_event_rec)
    {
        if (0 != event_rec_start(pst_pipeline->pst_event_rec))
        {
            CAM_LOG_ERR("!! event_rec_start failed - event recording DISABLED "
                    "(dir=%s, SD card mounted?)",
                    pst_pipeline->st_config.str_record_dir);
            event_rec_destroy(pst_pipeline->pst_event_rec);
            pst_pipeline->pst_event_rec = NULL;
        }
    }

    if (NULL != pst_pipeline->pst_event_rec)
    {
        if (0 != pthread_create(&pst_pipeline->st_event_thread, NULL,
                                media_pipeline_event_thread, pst_pipeline))
        {
            CAM_LOG("event thread create failed, stopping event rec");
            (void)event_rec_stop(pst_pipeline->pst_event_rec);
            event_rec_destroy(pst_pipeline->pst_event_rec);
            pst_pipeline->pst_event_rec = NULL;
        }
        else
        {
            atomic_store(&pst_pipeline->s32_event_thread_live, 1);
            CAM_LOG("event recording armed (pre-roll ready, waiting for motion)");
        }
    }

    /* ---------- ④ 开采集：数据开始流动 ---------- */
    if (0 != v4l2_capture_start(pst_pipeline->pst_capture))
    {
        CAM_LOG("capture start failed: %s", pst_pipeline->st_config.str_device);
        s32_result = -4;
        goto on_fail;
    }

    /* ---------- ⑤ WebRTC 信令：最后起 ----------
     * ★ 为什么放最后：客户端一连上就要拉流，此时子通道编码线程
     *   必须已就绪，否则第一个会话"取不到帧"。
     * ★ 失败只告警：WebRTC 是额外能力，推流+录像是核心职责。*/
    if (NULL != pst_pipeline->pst_wrtc)
    {
        if (0 != wrtc_bridge_start(pst_pipeline->pst_wrtc))
        {
            CAM_LOG_ERR("!! WebRTC start failed (port %u busy?) - "
                    "streaming/recording unaffected",
                    (unsigned)pst_pipeline->st_config.u16_webrtc_http_port);
        }
    }

    /* ---------- ⑥ 音频对讲上行：最后最后起 ----------
     * ★ 必须在 bridge 启动【之后】：
     *   采集一跑起来就会持续 push 包，bridge 还没起时那些包
     *   只是在空转（不会崩，但白编一堆），不如按顺序来。
     * ★ 与 WebRTC 同样的容错策略：失败只告警。
     *   ⚠️ 但注意它【失败不等于没声音】：更常见的情况是
     *      talk 正常、只是当前没有浏览器会话（push 返回 0）。*/
    if (NULL != pst_pipeline->pst_talk)
    {
        if (0 != media_audio_talk_start(pst_pipeline->pst_talk))
        {
            CAM_LOG_ERR("!! audio uplink start failed (microphone busy?) - "
                    "video monitoring unaffected");
        }
    }

    CAM_LOG("pipeline started, streaming at rtsp://<board-ip>:%u%s",
            pst_pipeline->st_config.u16_rtsp_port,
            pst_pipeline->st_config.str_stream_path);

    return 0;

on_fail:
    (void)media_pipeline_stop(pst_pipeline);

    return s32_result;
}

int32_t media_pipeline_stop(media_pipeline_t *pst_pipeline)
{
    if (NULL == pst_pipeline)
    {
        return -1;
    }

    if (0 == atomic_load(&pst_pipeline->s32_running))
    {
        return 0;
    }

    /* ★ 先清标志：各工作线程最多 200~500ms 后自然退出，
     *   不需要额外的条件变量去唤醒它们。 */
    atomic_store(&pst_pipeline->s32_running, 0);

    /* ---------- 逆序停止：先断生产，再断消费 ---------- */

    /* ① 停采集：不再有新帧产生 */
    if (NULL != pst_pipeline->pst_capture)
    {
        (void)v4l2_capture_stop(pst_pipeline->pst_capture);
    }

    /* ② 停编码线程（两个通道各一个）
     * ★ 线程生命周期由 enc_worker 自己管（它内部会 join）——
     *   编排层只需说"停"，不必知道线程句柄长什么样。
     *   ⚠️ 必须在销毁 fanout 之前停：否则线程还在 frame_pool_wait
     *      里，池就被释放了（use-after-free）。*/
    (void)enc_worker_stop(pst_pipeline->st_chan_main.pst_worker);
    (void)enc_worker_stop(pst_pipeline->st_chan_sub.pst_worker);

    /* ②.1 停侦测线程
     * ★ 必须在销毁 fanout 之前 join —— 否则线程还在
     *   frame_pool_wait 里，池就被释放了（use-after-free）。*/
    if (0 != atomic_load(&pst_pipeline->s32_motion_thread_live))
    {
        (void)pthread_join(pst_pipeline->st_motion_thread, NULL);
        atomic_store(&pst_pipeline->s32_motion_thread_live, 0);
    }

    /* ②.2 停录像线程
     * ★ 必须在 recorder_stop 之前 join：线程可能正在
     *   recorder_feed 里写文件，先 stop 会让 feed 在已关闭的
     *   muxer 上操作。*/
    if (0 != atomic_load(&pst_pipeline->s32_record_thread_live))
    {
        (void)pthread_join(pst_pipeline->st_record_thread, NULL);
        atomic_store(&pst_pipeline->s32_record_thread_live, 0);
    }

    /* ②.3 停事件录像线程
     * ★ 在 join 之前不能 event_rec_stop —— 线程可能正在
     *   event_rec_feed 里操作状态机。*/
    if (0 != atomic_load(&pst_pipeline->s32_event_thread_live))
    {
        (void)pthread_join(pst_pipeline->st_event_thread, NULL);
        atomic_store(&pst_pipeline->s32_event_thread_live, 0);
    }

    /* ②.4 收尾事件录像（"正在录"时关文件写 trailer）*/
    if (NULL != pst_pipeline->pst_event_rec)
    {
        (void)event_rec_stop(pst_pipeline->pst_event_rec);
    }

    /* ②.5 收尾常录：写 trailer / 关闭当前段。
     * ★ 录像线程已 join，此处无并发。
     * ★ 必须调用：不写 trailer 的话最后一个段没有完整索引。*/
    if (NULL != pst_pipeline->pst_recorder)
    {
        (void)recorder_stop(pst_pipeline->pst_recorder);
    }

    /* ③ 抽干 fanout 每一路：把剩余帧归还驱动，
     *    否则驱动侧缓冲会留悬挂引用。
     *    ★ 必须遍历【所有路】，不只是编码路 —— 侦测路里也可能
     *      有还没被取走的帧。*/
    if (NULL != pst_pipeline->pst_fanout)
    {
        uint32_t u32_sink_count =
            frame_fanout_get_sink_count(pst_pipeline->pst_fanout);
        uint32_t u32_sink_index;
        uint32_t u32_drained = 0u;

        for (u32_sink_index = 0u; u32_sink_index < u32_sink_count;
             u32_sink_index++)
        {
            frame_pool_t *pst_pool =
                frame_fanout_get_pool(pst_pipeline->pst_fanout, u32_sink_index);
            frame_t      *pst_frame;

            if (NULL == pst_pool)
            {
                continue;
            }

            while (NULL != (pst_frame = frame_pool_wait(pst_pool, 0)))
            {
                frame_pool_release(pst_pool, pst_frame);
                u32_drained++;
            }
        }

        if (0u != u32_drained)
        {
            CAM_LOG("drained %u leftover frames across %u sinks",
                    u32_drained, u32_sink_count);
        }
    }

    /* ④ 停 3A：必须在采集停止【之后】，
     *    否则 3A 会在已关闭的设备上读 ISP 统计量 */
    if (0 != pst_pipeline->s32_aiq_started)
    {
        aiq_deinit(&pst_pipeline->st_aiq);
        pst_pipeline->s32_aiq_started = 0;
    }

    /* ⑤ 停 RTSP：最后停，客户端能一直看到画面到这一刻 */
    if (0 != pst_pipeline->s32_rtsp_started)
    {
        (void)rtsp_server_stop(pst_pipeline->pst_rtsp_server);
        pst_pipeline->s32_rtsp_started = 0;
    }
    /* ⑥ 停音频上行：必须在停 WebRTC【之前】
     * ★ 采集线程一直在往 bridge 推包，若先拆了 bridge，
     *   采集线程就会持续往空会话表推（有锁不会崩，纯属浪费）。
     * ★ 本函数会阻塞到采集线程真正退出，返回后才是安全的。*/
    if (NULL != pst_pipeline->pst_talk)
    {
        media_audio_talk_stop(pst_pipeline->pst_talk);
    }

    /* ⑦ 停 WebRTC：在编码线程已停之后（否则会话还在拉帧）*/
    if (NULL != pst_pipeline->pst_wrtc)
    {
        (void)wrtc_bridge_stop(pst_pipeline->pst_wrtc);
    }

    CAM_LOG("pipeline stopped");

    return 0;
}

void media_pipeline_destroy(media_pipeline_t *pst_pipeline)
{
    if (NULL == pst_pipeline)
    {
        return;
    }

    /* 未 stop 就先 stop：保证线程已 join、缓冲已归还，
     * 否则下面的 destroy 会在有线程仍在使用这些对象时释放它们。*/
    (void)media_pipeline_stop(pst_pipeline);

    /* 逆序销毁（与创建顺序相反）*/
    if (NULL != pst_pipeline->pst_playback)
    {
        playback_destroy(pst_pipeline->pst_playback);
    }

    /* ★ 音频对讲销毁：必须在 pst_wrtc 销毁【之前】
     *   （它持有 pst_wrtc 指针并会调用它）*/
    if (NULL != pst_pipeline->pst_talk)
    {
        media_audio_talk_destroy(pst_pipeline->pst_talk);
        pst_pipeline->pst_talk = NULL;
    }

    /* ★ WebRTC 销毁：在 RTSP 之前、各编码通道之后
     *   （它引用了子通道的队列与编码格式信息）*/
    if (NULL != pst_pipeline->pst_wrtc)
    {
        wrtc_bridge_destroy(pst_pipeline->pst_wrtc);
        pst_pipeline->pst_wrtc = NULL;
    }

    /* ★★ 音频播放销毁：必须在 pst_wrtc 销毁【之后】
     *   —— bridge 的下行链（appsink 回调）会往它推 PCM。
     *      先拆 bridge 再拆播放，顺序反了就是 use-after-free。
     *
     * ★ 注意别和上面那个 `pst_playback`（**录像回放**）搞混 ——
     *   两者名字像但毫无关系。*/
    if (NULL != pst_pipeline->pst_speaker)
    {
        audio_speaker_destroy(pst_pipeline->pst_speaker);
        pst_pipeline->pst_speaker = NULL;
    }

    /* ★★ AEC 销毁：必须放在 pst_talk 与 pst_wrtc 【都之后】
     *   —— 它是被两者共享的对象：
     *        talk/采集 持有它的句柄（回调里会调用）
     *        bridge    持有它当参考信号回调的 user 指针
     *   任何一方还活着就把它释放掉 = 释放后使用（use-after-free）。
     *   ★ 顺序：talk → bridge → aec。*/
    if (NULL != pst_pipeline->pst_aec)
    {
        audio_aec_destroy(pst_pipeline->pst_aec);
        pst_pipeline->pst_aec = NULL;
    }

    if (NULL != pst_pipeline->pst_rtsp_server)
    {
        rtsp_server_destroy(pst_pipeline->pst_rtsp_server);
    }

    /* ★ 先销毁【主】通道：它持有 pst_stream_queue（RTSP 在用它），
     *   而 pst_stream_queue 只是别名（见 destroy 里的注释）。*/
    pipeline_chan_destroy(&pst_pipeline->st_chan_main);
    pst_pipeline->pst_stream_queue = NULL;

    pipeline_chan_destroy(&pst_pipeline->st_chan_sub);

    if (NULL != pst_pipeline->pst_event_rec)
    {
        event_rec_destroy(pst_pipeline->pst_event_rec);
    }

    if (NULL != pst_pipeline->pst_recorder)
    {
        recorder_destroy(pst_pipeline->pst_recorder);
    }

    if (NULL != pst_pipeline->pst_motion)
    {
        motion_destroy(pst_pipeline->pst_motion);
    }

    if (NULL != pst_pipeline->pst_motion_scaler)
    {
        scaler_destroy(pst_pipeline->pst_motion_scaler);
    }

    /* ---- NPU 目标检测 ----
     * ★ 顺序：先 destroy 检测器（它持 RKNN 上下文），
     *   再 destroy scaler，最后 free 画布。
     *   NPU 跑在 motion 线程里，而 motion 线程在这里之前
     *   已经 join 掉了（见上面的 stop 流程），所以不存在
     *   "正在推理时被销毁"的窗口。*/
    if (NULL != pst_pipeline->pst_npu)
    {
        npu_detector_destroy(pst_pipeline->pst_npu);
        pst_pipeline->pst_npu = NULL;
    }

    if (NULL != pst_pipeline->pst_npu_scaler)
    {
        scaler_destroy(pst_pipeline->pst_npu_scaler);
        pst_pipeline->pst_npu_scaler = NULL;
    }

    if (NULL != pst_pipeline->pu8_npu_canvas)
    {
        free(pst_pipeline->pu8_npu_canvas);
        pst_pipeline->pu8_npu_canvas = NULL;
    }

    if (NULL != pst_pipeline->pst_fanout)
    {
        frame_fanout_destroy(pst_pipeline->pst_fanout);
    }

    if (NULL != pst_pipeline->pst_capture)
    {
        v4l2_capture_destroy(pst_pipeline->pst_capture);
    }

    free(pst_pipeline);

    return;
}

/* ================================================================
 * 6. 观测
 * ================================================================ */

int32_t media_pipeline_set_sub_bps(media_pipeline_t *pst_pipeline,
                                   uint32_t u32_bps)
{
    if ((NULL == pst_pipeline) || (0u == u32_bps))
    {
        return -1;
    }

    /* ★ 子通道没开就明确拒绝（而不是静默丢弃）——
     *   调用方需要知道自己调的是空对象，否则会一直等"码率生效"。*/
    if (0 == pst_pipeline->s32_sub_enable)
    {
        return -2;
    }

    /* ★★ 全部码率策略（controllable / bps_min / 原子中转）都交给
     *    enc_worker 判断 —— 编排层不再自己实现一遍。
     *
     *    这样做的价值不只是少写代码：原先"下限检查"在两个地方
     *    各写了一份（这里与应用侧），改动时容易只改一处。
     *    现在只有一个权威实现，且它有单测覆盖。
     *
     *    返回值语义保持兼容：-2 = 通道不可控 / -3 = 低于下限。
     *    （-2 现在来自 enc_worker 的 controllable 检查，
     *      而它只在子通道建的 worker 上才为 1 —— 语义一致。）*/
    return enc_worker_request_bps(pst_pipeline->st_chan_sub.pst_worker,
                                  u32_bps);
}
