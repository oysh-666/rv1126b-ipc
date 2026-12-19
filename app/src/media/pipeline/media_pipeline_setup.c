/**
 * @file    media_pipeline_setup.c
 * @brief   各模块的创建、参数装配与接线回调
 * @author  oysh
 * @date    2026-10-06
 *
 * ================================================================
 * 本文件从 media_pipeline.c 抽出
 * ================================================================
 *
 * 抽出的判据是【变更原因】：
 *
 *   media_pipeline.c       在"创建顺序"变化时改 —— 罕见、必须慎重
 *   media_pipeline_setup.c 在"某模块的配置项/接口"变化时改 —— 常见
 *
 * 分离后，日常改配置（加个编码参数、加个录像选项）不再触碰
 * 编排文件 —— 而编排文件里的顺序论证是最不该被顺手改动的。
 *
 * ================================================================
 * ⚠️⚠️ 顺序仍然由 media_pipeline_create 决定
 * ================================================================
 *
 *   ★★ 本文件里的函数【只是"怎么建"】，不决定"何时建"。
 *
 *      依赖顺序完整写在 media_pipeline_create 里（连同每一处的理由），
 *      因为那是"唯一权威"该在的位置：
 *
 *        chan_setup（在 setup_capture_and_encoder 内）
 *            → fanout_add_sink → 帧池 → chan_start_worker
 *        setup_capture_and_encoder 必须在 fanout 之前
 *            （编码器需要采集协商出的真实 ver_stride）
 *        setup_event_rec 在 setup_motion 之后（依赖侦测作触发源）
 *        （原 setup_webrtc）在子通道之后（它取子通道的队列）
 *            ⚠️ 已归档；GStreamer 接线必须遵守同一条约束
 *
 *      ⚠️ 若有人想在这一层把顺序"理顺"（比如把函数排成依赖顺序），
 *         那是错的 —— 顺序的可见性在 create 里。
 *         本文件的函数顺序是【按模块归类】，只为好找。
 *
 * ================================================================
 * 内容清单
 * ================================================================
 *
 *   回调（把模块串起来）       on_capture_frame / on_frame_recycle
 *                              on_motion_event
 *
 *   编码通道                   pipeline_chan_setup
 *                              pipeline_chan_start_worker
 *                              pipeline_chan_destroy
 *                              pipeline_setup_capture_and_encoder
 *
 *   分发 / 录像 / 侦测         pipeline_setup_fanout
 *                              pipeline_setup_recorder
 *                              pipeline_setup_event_rec
 *                              pipeline_setup_motion
 *
 *   RTSP                       pipeline_wire
 *
 *   ⚠️ WebRTC 相关函数（on_webrtc_request_idr /
 *      on_webrtc_apply_bitrate / pipeline_setup_webrtc）
 *      已于 2026-10-09 归档，见文件内说明。
 *
 *   ★ 所有函数由 media_pipeline.c 调用，声明在
 *     media_pipeline_internal.h（同模块内部接口）。
 */

#define _GNU_SOURCE

#include "src/media/pipeline/media_pipeline_internal.h"
#include "lib/log/cam_log.h"/* ★ 只为取 AUDIO_OPUS_SAMPLE_RATE / CHANNELS 这两个常量：

 *   bridge 的音频 caps 必须与编码器完全一致，否则表现为
 *   "连得上但声音变调"。让这里成为那组参数的【单一真相源】，
 *   bridge 侧再做一次合法性校验（见 wrtc_bridge_create）。*/

#include "lib/codec/audio/opus_encoder.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

/* ================================================================
 * fanout 路索引（固定编号，便于日志比对与排错）
 *
 * ★ 为什么写常量而不全靠 add_sink 的返回值：
 *   索引虽然由 add_sink 返回，但它的【语义】是固定的（哪路是谁）。
 *   写下来后，看日志里的 "main=0 sub=1 motion=2" 就知道对应关系，
 *   而不用去数 add 顺序。
 * ★ 若实际返回值与预期不符会打警告（见 pipeline_setup_fanout）。
 *
 * ★ 2026-10：随 setup 函数一起从 media_pipeline.c 搬来 ——
 *   它的唯一使用者就在这里（MEDIA_SINK_SUB 虽未被引用，
 *   但保留是为了让"两路的编号"成对可见）。
 * ================================================================ */
#define MEDIA_SINK_MAIN     (0u)
#define MEDIA_SINK_SUB      (1u)

/* ================================================================
 * 1. 回调：把各模块串起来
 *
 * ★ 这些回调随 setup 函数一起搬来（2026-10）—— 它们与"谁调用谁"
 *   同属接线，与"何时创建"无关。
 *
 * ⚠️ 回调的上下文纪律（在哪条线程执行）写在各自的 @note 里 ——
 *    它们全都在【别人的线程】里跑，这是最容易出错的地方。
 * ================================================================ */

/**
 * @brief   采集出帧 → 分发给各路消费者
 * @note    ★ 在采集线程上下文执行，必须立即返回。
 *          ★ 返回非 0 表示拒收，采集层当场把缓冲还给驱动（丢帧）。
 *            这是正确的背压行为：宁可丢一帧，也不能阻塞采集，
 *            否则驱动侧缓冲耗尽会整段卡住。
 *          ★ 帧的描述字段随帧携带（自描述），此处逐字段搬运即可，
 *            不要试图缓存格式 —— 那会在运行时改分辨率时静默失配。
 *          ★ fanout_push 返回 0 时上层【什么都不用做】：
 *            它已登记引用，等回收回调归还上游缓冲。
 */
static int32_t on_capture_frame(void *p_context, const v4l2_frame_t *pst_frame)
{
    frame_fanout_t *pst_fanout = (frame_fanout_t *)p_context;
    frame_buf_t     st_buffer;

    st_buffer.s32_dma_fd   = pst_frame->s32_dma_fd;
    st_buffer.p_vaddr      = pst_frame->p_vaddr;
    st_buffer.u32_size     = pst_frame->u32_size;
    st_buffer.u32_capacity = pst_frame->u32_capacity;
    st_buffer.u32_fourcc   = pst_frame->u32_fourcc;
    st_buffer.u32_width    = pst_frame->u32_width;
    st_buffer.u32_height   = pst_frame->u32_height;
    st_buffer.u32_stride   = pst_frame->u32_stride;

    return frame_fanout_push(pst_fanout, pst_frame->u32_token, &st_buffer,
                             pst_frame->u64_pts_us);
}

/**
 * @brief   帧池回收 → 把缓冲还给采集层
 * @note    ★ 回收时机 = 所有消费者都归还引用之后。
 *          这是零拷贝链路的关键：同一块 dma-buf 在编码期间不会
 *          被驱动复用，所以编码器读到的永远是本帧的数据。
 *          ★ 由 frame_pool_release 在内层调用，可能发生在任意线程 ——
 *            v4l2_capture_release 内部是线程安全的。
 */
static void on_frame_recycle(uint32_t u32_token, void *p_context)
{
    (void)v4l2_capture_release((v4l2_capture_t *)p_context, u32_token);

    return;
}

/* ================================================================
 * 3. 编码通道运行时
 *
 * ★★ 本节的"编码线程主体 / 码率中转 / 耗时直方图"已于 2026-10
 *    搬去 lib/media/stream/enc_worker.c。
 *
 *    搬走的判据是【职责】而非行数：
 *      · 从帧池取帧 → 编码 → 推入队列的循环
 *      · 运行期改码率（原子中转 + 下限保护）
 *      · 单帧编码耗时直方图
 *      · 上述三者的线程生命周期
 *    这些都是"一个编码通道自己的事"，与"哪个模块先创建"无关，
 *    属于运行时（runtime）而非编排（orchestration）。
 *
 *    ★ 搬走带来的实际收益（不只是文件变短）：
 *      码率中转现在可以单测了 —— 它是 3 个模块
 *      （GCC → pipeline → encoder）的粘合，逻辑微妙
 *      （下限保护、二次检查、原子顺序），
 *      原先埋在 2640 行文件里，无法构造测试。
 *
 *    ⚠️ 编排层【不要】再往这里加线程循环 ——
 *       新增的运行时逻辑应当进 enc_worker 或它自己的模块。
 *
 * ★★ 原 3.5 ~ 3.6 的四个线程入口（record / motion / on_motion_event /
 *    event）已于 2026-10 搬去 media_pipeline_runners.c。
 *    判据是【变更原因】：它们的变化来自"取帧方式或所调模块接口变了"，
 *    而本文件的变化来自"创建顺序变了"。两者频率与原因都不同。
 *    （为什么不归位到各模块 —— 见 runners.c 文件头的说明。）
 * ================================================================ */


/**
 * @brief   侦测状态翻转回调
 * @note    ★ 在【侦测线程】上下文执行，必须极短。
 *          ★ 当前只记数 + 打日志。将来接事件录像时，
 *            正确做法是在这里【置一个标志】，由别的线程去写文件 ——
 *            绝不能在本回调里直接写 MP4（那会拖住侦测线程）。
 */
static void on_motion_event(int32_t s32_motion, uint64_t u64_pts_us,
                            void *p_ctx)
{
    media_pipeline_t *pst_pipeline = (media_pipeline_t *)p_ctx;

    if (0 != s32_motion)
    {
        motion_stats_t st_stats;

        (void)atomic_fetch_add(&pst_pipeline->u64_motion_triggers, 1u);

        /* ★ 把触发时的占比打出来：只有"触发"而没有"多少格在动"
         *   会让人无法判断阈值调得是不是太灵敏。*/
        (void)memset(&st_stats, 0, sizeof(st_stats));
        if (0 == motion_get_stats(pst_pipeline->pst_motion, &st_stats))
        {
            CAM_LOG("motion: TRIGGER pts=%lluus moved=%llu/%llu (%u.%02u%%)",
                    (unsigned long long)u64_pts_us,
                    (unsigned long long)st_stats.u64_last_moved,
                    (unsigned long long)st_stats.u64_last_total,
                    st_stats.u32_last_ratio_bp / 100u,
                    st_stats.u32_last_ratio_bp % 100u);
        }
    }
    else
    {
        CAM_LOG("motion: release pts=%lluus", (unsigned long long)u64_pts_us);
    }

    /* ★★ 把移动状态转给事件录像 —— 但【不能直接调 event_rec_*】：
     *
     *    本回调在【侦测线程】上下文执行，而 event_rec_feed 也在
     *    事件录像线程调用。event_rec 明确是"非线程安全、只允许
     *    单线程调用"（内部有状态机与计数器）。
     *    在这里直接调 event_rec_notify_motion 就是两个线程同时
     *    碰状态机 —— 典型的"偶发错乱"（压测才复现，现场很难查）。
     *
     *    所以只写一个原子标志，由事件线程在下一帧取走并应用。
     *    代价是最多延迟一帧（33ms），对"事件录像"完全无感。*/
    atomic_store(&pst_pipeline->s32_motion_pending, s32_motion);

    /* ★ 注意：NPU 的 arm 不在这里做。
     *
     *   本回调【只在 motion 状态翻转那一刻】被调用（见 motion.c），
     *   所以在这里 notify 一次，NPU 只会续期 30 帧（5fps 下 6 秒）——
     *   之后即使人还在画面里持续走动，motion 状态一直是 1、
     *   不再翻转，NPU 就停摆了。那是漏检，不是省电。
     *
     *   ⇒ 续期改在 motion 线程里【每帧】做（见 runners 里的
     *     npu_detector_notify_motion 调用），用的是本函数刚写下的
     *     s32_motion_pending —— 它存的就是 motion 的当前状态。 */
    return;
}

/**
 * @brief   NPU 检测到目标进出的回调（在 motion 线程里执行）
 * @note    ★ 与 on_motion_event 同样的纪律：只写标志 + 打日志，
 *            绝不做重活。真正的消费者（事件录像、告警上报）
 *            应该在别的线程轮询这个标志。
 *
 *          ★ 不区分类别：模型是 5 类的，但这里任何类别的检出都算数。
 *            理由见 npu_detector.h 的文件头 —— 按类别过滤会引入
 *            一个静默失效的前提（类别索引必须是预期的那个）。
 *            `cls=` 仍打出来，需要时人工核对。
 */
static void on_npu_event(int32_t s32_present, uint64_t u64_pts_us,
                         void *p_ctx)
{
    media_pipeline_t *pst_pipeline = (media_pipeline_t *)p_ctx;
    npu_result_t      st_res;

    if (0 != s32_present)
    {
        (void)atomic_fetch_add(&pst_pipeline->u64_npu_triggers, 1u);

        (void)memset(&st_res, 0, sizeof(st_res));
        if (0 == npu_detector_get_result(pst_pipeline->pst_npu, &st_res))
        {
            CAM_LOG("npu: OBJECT pts=%lluus boxes=%u best=%.3f",
                    (unsigned long long)u64_pts_us, st_res.u32_count,
                    (st_res.u32_count > 0u)
                        ? (double)st_res.ast_boxes[0].f32_conf : 0.0);

            /* 逐框打出坐标与类别，便于现场核对检到的到底是什么。
             * ★ 坐标在模型输入坐标系（640x640），不是原始画面。*/
            {
                uint32_t i;
                uint32_t u32_n = (st_res.u32_count > 4u)
                               ? 4u : st_res.u32_count;

                for (i = 0u; i < u32_n; i++)
                {
                    CAM_LOG("npu:   box[%u] cls=%d conf=%.3f "
                            "xyxy=(%.0f,%.0f,%.0f,%.0f)",
                            i, st_res.ast_boxes[i].s32_class,
                            (double)st_res.ast_boxes[i].f32_conf,
                            (double)st_res.ast_boxes[i].f32_x1,
                            (double)st_res.ast_boxes[i].f32_y1,
                            (double)st_res.ast_boxes[i].f32_x2,
                            (double)st_res.ast_boxes[i].f32_y2);
                }
            }
        }
    }
    else
    {
        CAM_LOG("npu: no object pts=%lluus", (unsigned long long)u64_pts_us);
    }

    /* ★ 与 motion 一样只置标志，由别的线程取走 ——
     *   将来接入事件录像或告警上报时读这里。*/
    atomic_store(&pst_pipeline->s32_npu_present, s32_present);

    return;
}
/* ================================================================
 * 2. 各模块的创建函数
 *
 * ★ 函数顺序是【按模块归类】（便于查找），不是依赖顺序 ——
 *   依赖顺序见 media_pipeline_create。
 * ================================================================ */

/**
 * @brief   采集 + 编码器：一起建，因为顺序耦合
 * @return  0: 成功; 非 0: 失败（已回调清理）
 *
 * ★★ 为什么编码器必须在采集【之后】创建：
 *    rkisp 对 1920x1080 给的是紧凑布局（sizeimage = 1920×1080×1.5），
 *    而驱动分配缓冲时容量按 1920×1088×1.5 向上取整。
 *    MPP 是按下式算 NV12 的 UV 平面偏移的：
 *        off_uv = hor_stride × ver_stride
 *    只有拿到采集层协商后的真实 ver_stride，UV 才落在正确位置。
 *    若误用 height 对齐 16 的 1088：
 *      - UV 偏 1920×8 字节 = 8 行色度 = 16 行图像
 *        → 彩色轮廓与亮度轮廓错开 16 行，画面重影；
 *      - 末尾 16 行色度读到零值 → U=V=0 → 底部纯绿条。
 *    这个 bug 实测复现过，所以把两个模块的创建绑在一起，
 *    让"拿到真实格式"这一步在代码结构上无法被绕过。
 */
/**
 * @brief   建一个编码通道（编码器 + 码流队列 + 通道元数据）
 * @param   pst_pipeline  链路（提供真实采集格式）
 * @param   pst_chan      待填充的通道
 * @param   u32_sink_index  本通道在 fanout 里的路索引
 * @param   str_name      通道名（"enc_main" / "enc_sub"）
 * @param   u32_bps       目标码率（bps）
 * @param   s32_controllable  是否允许运行期改码率
 * @param   s32_record_stats  是否记录 pipeline_stats 打点
 * @return  0: 成功; 非 0: 失败
 * @note    ★ 不建线程 —— 线程在 start 里起（要等 running=1）。
 *
 *          ★★ u32_sink_index 必须是【参数】而不是建完再赋值：
 *            本函数开头会 memset(pst_chan) 清空整个结构体。
 *            我第一版是在外面先赋值再调本函数 —— 结果那个值被
 *            memset 冲掉了，两个编码线程都读到 sink=0，
 *            于是【从同一个帧池取帧】、互相抢帧。
 *            实测日志暴露了它（两行都是 sink=0，而 fanout 报 sub=1）。
 *            改成传参后，这种"赋值顺序被 memset 破坏"的可能性
 *            在类型层面就不存在了。
 */
int32_t pipeline_chan_setup(media_pipeline_t *pst_pipeline,
                                   enc_channel_t *pst_chan,
                                   uint32_t u32_sink_index,
                                   const char *str_name, uint32_t u32_bps,
                                   int32_t s32_controllable,
                                   int32_t s32_record_stats)
{
    const media_config_t *pst_config = &pst_pipeline->st_config;
    video_encoder_cfg_t   st_encoder_cfg;

    /* ★ 这四个参数在【本函数里】不再使用 —— 它们描述的是"运行时
     *   怎么跑"，已归 enc_worker 管，由 pipeline_chan_start_worker
     *   消费。
     *   ⚠️ 保留形参而不是简化签名的理由：调用点的可读性。
     *      两处调用（主/子通道）把"码率 / 是否可控 / 是否记打点"
     *      写在一起时，一眼能看出两路的差异；若拆到两个函数调用，
     *      差异就分散了，改错一侧不容易发现。*/
    (void)u32_bps;
    (void)s32_controllable;
    (void)s32_record_stats;

    (void)memset(pst_chan, 0, sizeof(*pst_chan));

    /* ★ 不存 str_name：通道名由 enc_worker 自己持有（用于线程名与
     *   日志前缀）。编排层不需要留一份副本 —— 两份名字迟早不一致。*/
    pst_chan->u32_sink_index = u32_sink_index;

    /* ---- 码流队列（每通道独立）----
     * ★ 为什么必须独立：队列是"广播"语义的实现（滑动窗口 + 各自
     *   sequence 进度），但它【不区分消费者优先级】。若 WebRTC 与
     *   RTSP 共用一个队列，一旦 WebRTC 侧因为拥塞堆积，
     *   队列的覆盖行为会把 RTSP 的帧也挤掉。
     *   两条独立的队列让"谁慢谁自己追"成为物理事实。*/
    pst_chan->pst_queue = stream_queue_create(pst_config->u32_queue_slots,
                                              pst_config->u32_queue_frame_bytes);
    if (NULL == pst_chan->pst_queue)
    {
        CAM_LOG("%s: stream queue create failed (%u slots x %u bytes)",
                str_name, pst_config->u32_queue_slots,
                pst_config->u32_queue_frame_bytes);
        return -1;
    }

    /* ---- 编码器 ---- */
    (void)memset(&st_encoder_cfg, 0, sizeof(st_encoder_cfg));
    st_encoder_cfg.en_codec       = (0 != pst_config->s32_is_h265)
                                    ? VIDEO_CODEC_H265 : VIDEO_CODEC_H264;
    st_encoder_cfg.en_rc_mode     = VIDEO_RC_CBR;
    st_encoder_cfg.u32_width      = pst_pipeline->st_encoder_format.u32_width;
    st_encoder_cfg.u32_height     = pst_pipeline->st_encoder_format.u32_height;
    st_encoder_cfg.u32_fps        = pst_config->u32_fps;
    st_encoder_cfg.u32_bps        = u32_bps;
    st_encoder_cfg.u32_gop        = pst_config->u32_fps;   /* 1 秒一个 IDR */
    st_encoder_cfg.u32_ver_stride = pst_pipeline->st_encoder_format.u32_ver_stride;

    pst_chan->pst_encoder = video_encoder_create(&st_encoder_cfg);
    if (NULL == pst_chan->pst_encoder)
    {
        CAM_LOG("%s: encoder create failed (MPP unavailable?)", str_name);
        stream_queue_destroy(pst_chan->pst_queue);
        pst_chan->pst_queue = NULL;
        return -1;
    }

    /* ★ 运行时工作单元（线程 + 码率控制 + 统计）不在这里创建 ——
     *   它需要帧池指针，而帧池要等 fanout 的 sink 建好才有。
     *   见 pipeline_chan_start_worker。*/
    pst_chan->pst_worker = NULL;

    return 0;
}

/**
 * @brief   建一个通道的运行时工作单元（必须在 fanout 建好之后调）
 * @param   pst_pipeline  链路
 * @param   pst_chan      通道（其 pst_encoder / pst_queue 须已就绪）
 * @param   u32_bps       初始码率
 * @param   s32_controllable  是否允许运行期改码率
 * @param   s32_record_stats  是否记录 pipeline_stats 打点
 * @return  0: 成功; 非 0: 失败
 *
 * @note    ★★ 为什么拆成两步（先 chan_setup、再 chan_start_worker）：
 *            工作单元需要【帧池】指针，而帧池由 fanout 按 sink 索引
 *            创建 —— 而 sink 索引又是 chan_setup 之后才能确定的
 *            （fanout_add_sink 的返回值要写回 enc_channel_t）。
 *            依赖链：chan_setup → fanout_add_sink → 池 → worker。
 *            硬要在一个函数里做完只会把 fanout 的创建也拖进来，
 *            让"哪个模块先建"这件事更难看清。
 *
 *          ★ 失败不回滚前一步（池与编码器保持有效）——
 *            调用方（create）走 on_fail 统一销毁，不必在这里重复。
 */
int32_t pipeline_chan_start_worker(media_pipeline_t *pst_pipeline,
                                          enc_channel_t *pst_chan,
                                          const char *str_name, uint32_t u32_bps,
                                          int32_t s32_controllable,
                                          int32_t s32_record_stats)
{
    enc_worker_cfg_t st_worker_cfg;

    (void)pst_pipeline;

    (void)memset(&st_worker_cfg, 0, sizeof(st_worker_cfg));
    st_worker_cfg.pst_pool =
        frame_fanout_get_pool(pst_pipeline->pst_fanout, pst_chan->u32_sink_index);
    st_worker_cfg.pst_encoder   = pst_chan->pst_encoder;
    st_worker_cfg.pst_queue     = pst_chan->pst_queue;
    st_worker_cfg.str_name      = str_name;
    st_worker_cfg.u32_bps       = u32_bps;
    st_worker_cfg.s32_controllable = s32_controllable;
    st_worker_cfg.u32_bps_min   = (0 != s32_controllable)
                                  ? pst_pipeline->st_config.u32_sub_bps_min : 0u;
    st_worker_cfg.s32_record_pipeline_stats = s32_record_stats;

    if (NULL == st_worker_cfg.pst_pool)
    {
        CAM_LOG("%s: fanout has no pool for sink %u", str_name,
                pst_chan->u32_sink_index);
        return -1;
    }

    pst_chan->pst_worker = enc_worker_create(&st_worker_cfg);
    if (NULL == pst_chan->pst_worker)
    {
        CAM_LOG("%s: enc_worker_create failed", str_name);
        return -1;
    }

    return 0;
}

/**
 * @brief   销毁一个编码通道（不含线程 —— 线程由 stop 负责 join）
 * @note    ★ 销毁顺序：先 worker（停线程）再编码器/队列 ——
 *            线程还在跑时销毁它持有指针的对象会造成踩空。
 *            enc_worker_destroy 内部会先 stop，所以这里是安全的。
 */
void pipeline_chan_destroy(enc_channel_t *pst_chan)
{
    if (NULL != pst_chan->pst_worker)
    {
        enc_worker_destroy(pst_chan->pst_worker);
        pst_chan->pst_worker = NULL;
    }

    if (NULL != pst_chan->pst_encoder)
    {
        video_encoder_destroy(pst_chan->pst_encoder);
        pst_chan->pst_encoder = NULL;
    }

    if (NULL != pst_chan->pst_queue)
    {
        stream_queue_destroy(pst_chan->pst_queue);
        pst_chan->pst_queue = NULL;
    }

    return;
}

/**
 * @brief   采集 + 主编码通道：一起建，因为顺序耦合
 * @return  0: 成功; 非 0: 失败（已回调清理）
 *
 * ★★ 为什么编码器必须在采集【之后】创建：
 *    rkisp 对 1920x1080 给的是紧凑布局（sizeimage = 1920×1080×1.5），
 *    而驱动分配缓冲时容量按 1920×1088×1.5 向上取整。
 *    MPP 是按下式算 NV12 的 UV 平面偏移的：
 *        off_uv = hor_stride × ver_stride
 *    只有拿到采集层协商后的真实 ver_stride，UV 才落在正确位置。
 *    若误用 height 对齐 16 的 1088：
 *      - UV 偏 1920×8 字节 = 8 行色度 = 16 行图像
 *        → 彩色轮廓与亮度轮廓错开 16 行，画面重影；
 *      - 末尾 16 行色度读到零值 → U=V=0 → 底部纯绿条。
 *    这个 bug 实测复现过，所以把两个模块的创建绑在一起，
 *    让"拿到真实格式"这一步在代码结构上无法被绕过。
 */
int32_t pipeline_setup_capture_and_encoder(media_pipeline_t *pst_pipeline)
{
    const media_config_t *pst_config = &pst_pipeline->st_config;
    v4l2_config_t         st_capture_cfg;
    v4l2_actual_format_t  st_format;

    /* ---------- 采集 ---------- */
    (void)memset(&st_capture_cfg, 0, sizeof(st_capture_cfg));
    (void)snprintf(st_capture_cfg.str_device, sizeof(st_capture_cfg.str_device),
                   "%s", pst_config->str_device);
    st_capture_cfg.u32_width        = pst_config->u32_width;
    st_capture_cfg.u32_height       = pst_config->u32_height;
    st_capture_cfg.u32_fps          = pst_config->u32_fps;
    st_capture_cfg.u32_pixelformat  = V4L2_PIX_FMT_NV12;
    st_capture_cfg.u32_buffer_count = pst_config->u32_buffer_count;

    pst_pipeline->pst_capture = v4l2_capture_create(&st_capture_cfg);
    if (NULL == pst_pipeline->pst_capture)
    {
        CAM_LOG("capture create failed: %s", pst_config->str_device);
        return -1;
    }

    /* ---------- 读回驱动协商后的真实格式 ---------- */
    if (0 != v4l2_capture_get_format(pst_pipeline->pst_capture, &st_format))
    {
        CAM_LOG("capture get_format failed");
        return -1;
    }

    /* ★ 存一份到链路：编码器/录像/侦测都要用真实宽高，
     *   避免三处各自 get_format（多一次 ioctl，且易漏）*/
    pst_pipeline->st_encoder_format = st_format;

    CAM_LOG("capture format: %ux%u hor_stride=%u ver_stride=%u sizeimage=%u",
            st_format.u32_width, st_format.u32_height,
            st_format.u32_hor_stride, st_format.u32_ver_stride,
            st_format.u32_sizeimage);

    /* ---------- 主编码通道：固定码率 ----------
     * ★★ s32_bps_controllable = 0 是【本方案的核心】：
     *    它的消费者是 RTSP + 常录 + 事件录像，画质不该被网络反馈影响。
     *    置 0 之后即使有人误置 pending 码率也会被线程拒绝。*/
    if (0 != pipeline_chan_setup(pst_pipeline, &pst_pipeline->st_chan_main,
                                 MEDIA_SINK_MAIN,
                                 "enc_main",
                                 pst_config->u32_bitrate_kbps * 1024u,
                                 0,      /* 不可控 */
                                 1))     /* 记录 pipeline_stats */
    {
        CAM_LOG("main encoder channel setup failed");
        return -1;
    }

    pst_pipeline->pst_stream_queue = pst_pipeline->st_chan_main.pst_queue;

    return 0;
}

/**
 * @brief   接线：采集 → fanout、编码器 → 各自的队列
 * @return  0: 成功; 非 0: 失败
 * @note    ★ 必须在 start 之前全部接好：采集层要求 start 时 sink 已就位。
 *          ★ fanout 的回收回调【不要】在这里设 —— 它由
 *            create 阶段用 v4l2_capture_release 绑定（见 create），
 *            因为 fanout 的路数必须在第一次 push 之前确定。
 *
 *          ★★ "编码器 → 各自队列"的接线【不】在这里做：
 *            它在 enc_worker_create 内部完成 —— 那条接线是本模块
 *            （enc_worker）核心契约的一部分，不该由编排层代劳。
 *            若由调用方接线，就多了一种"忘了接"或"接错队列"的
 *            失败模式，而接错队列会导致两路码率互串且现象隐蔽。
 */
int32_t pipeline_wire(media_pipeline_t *pst_pipeline)
{
    if (0 != v4l2_capture_set_sink(pst_pipeline->pst_capture,
                                   on_capture_frame,
                                   pst_pipeline->pst_fanout))
    {
        CAM_LOG("capture set_sink failed");
        return -1;
    }

    return 0;
}

/**
 * @brief   建 NV12 分发器并添加各路消费者
 * @return  0: 成功; 非 0: 失败
 * @note    ★ 令牌槽位数 = 采集缓冲数（fanout 要求知道令牌取值范围，
 *            见 frame_fanout_create 的说明）。
 *          ★ 池槽位数按"该路的实时性要求"给：
 *            主路（编码→录像）给 pool_slots：它是质量的底线，
 *            池太浅会丢帧（录像出现跳帧），所以给足。
 *            子路（WebRTC）给 2~3：它是可以降质的软目标，
 *            池满时自己丢帧即可，不该占住上游缓冲拖累主路。
 *            侦测路给 2：低频消费者，按计数抽帧。
 */
int32_t pipeline_setup_fanout(media_pipeline_t *pst_pipeline)
{
    const media_config_t      *pst_config = &pst_pipeline->st_config;
    frame_fanout_sink_config_t st_sink_cfg;
    int32_t                    s32_index;

    pst_pipeline->pst_fanout = frame_fanout_create(pst_config->u32_buffer_count);
    if (NULL == pst_pipeline->pst_fanout)
    {
        CAM_LOG("fanout create failed (token slots=%u)",
                pst_config->u32_buffer_count);
        return -1;
    }

    /* ★ 回收回调必须在第一次 push 之前绑定。
     *   这里用采集实例作上下文：所有路归还完毕后才把缓冲还给驱动。*/
    if (0 != frame_fanout_set_recycle_cb(pst_pipeline->pst_fanout,
                                        on_frame_recycle,
                                        pst_pipeline->pst_capture))
    {
        CAM_LOG("fanout set_recycle_cb failed");
        return -1;
    }

    /* ---------- 路 0：主编码（必在）---------- */
    (void)memset(&st_sink_cfg, 0, sizeof(st_sink_cfg));
    (void)snprintf(st_sink_cfg.str_name, sizeof(st_sink_cfg.str_name),
                   "%s", "enc_main");
    st_sink_cfg.u32_pool_slots = pst_config->u32_pool_slots;

    s32_index = frame_fanout_add_sink(pst_pipeline->pst_fanout, &st_sink_cfg);
    if (s32_index < 0)
    {
        CAM_LOG("fanout add main-encode sink failed: %d", s32_index);
        return -1;
    }
    pst_pipeline->st_chan_main.u32_sink_index = (uint32_t)s32_index;

    /* ---------- 路 1：子编码（WebRTC 专用，可选）---------- */
    pst_pipeline->s32_sub_enable = 0;

    if (0 != pst_config->b_sub_encode_enable)
    {
        (void)memset(&st_sink_cfg, 0, sizeof(st_sink_cfg));
        (void)snprintf(st_sink_cfg.str_name, sizeof(st_sink_cfg.str_name),
                       "%s", "enc_sub");
        /* ★ 只给 3 个槽位：本路是"可降质"的软目标。
         *   池满时它自己丢帧（WebRTC 本来就允许丢帧），
         *   给多了反而长期占住上游缓冲、把主路的帧挤掉。*/
        st_sink_cfg.u32_pool_slots = 3u;

        s32_index = frame_fanout_add_sink(pst_pipeline->pst_fanout, &st_sink_cfg);
        if (s32_index >= 0)
        {
            pst_pipeline->st_chan_sub.u32_sink_index = (uint32_t)s32_index;
            pst_pipeline->s32_sub_enable = 1;
        }
        else
        {
            CAM_LOG("fanout add sub-encode sink failed: %d (sub encode OFF)",
                    s32_index);
        }
    }

    /* ---------- 路 2+：移动侦测（可选）---------- */
    pst_pipeline->s32_motion_sink_present = 0;

    if (0 != pst_config->b_motion_enable)
    {
        (void)memset(&st_sink_cfg, 0, sizeof(st_sink_cfg));
        (void)snprintf(st_sink_cfg.str_name, sizeof(st_sink_cfg.str_name),
                       "%s", "motion");
        /* ★ 只给 2 个槽位：本路按计数抽帧，取帧后立刻归还，
         *   池里几乎不会有积压。给多了反而会长期占住上游缓冲。*/
        st_sink_cfg.u32_pool_slots = 2u;

        s32_index = frame_fanout_add_sink(pst_pipeline->pst_fanout, &st_sink_cfg);
        if (s32_index < 0)
        {
            CAM_LOG("fanout add motion sink failed: %d", s32_index);
            return -1;
        }
        pst_pipeline->u32_sink_motion = (uint32_t)s32_index;
        pst_pipeline->s32_motion_sink_present = 1;
    }

    CAM_LOG("fanout: %u sinks (%u token slots) [main=%u sub=%u(present=%d) "
            "motion=%u]",
            frame_fanout_get_sink_count(pst_pipeline->pst_fanout),
            pst_config->u32_buffer_count,
            pst_pipeline->st_chan_main.u32_sink_index,
            pst_pipeline->st_chan_sub.u32_sink_index,
            pst_pipeline->s32_sub_enable,
            pst_pipeline->u32_sink_motion);

    return 0;
}

/**
 * @brief   建录像实例（不启动；线程由 start 起）
 * @return  0: 成功（含"未启用"）; 非 0: 失败
 */
int32_t pipeline_setup_recorder(media_pipeline_t *pst_pipeline)
{
    const media_config_t *pst_config = &pst_pipeline->st_config;
    recorder_config_t     st_rec_cfg;

    if (0 == pst_config->b_record_enable)
    {
        return 0;
    }

    (void)memset(&st_rec_cfg, 0, sizeof(st_rec_cfg));
    (void)snprintf(st_rec_cfg.str_dir, sizeof(st_rec_cfg.str_dir),
                   "%s", pst_config->str_record_dir);
    /* ★ 分辨率取【编码器输出的分辨率】，不是配置里的采集分辨率：
     *   两者理论上一致，但采集层可能协商出别的尺寸
     *   （如 ISP 对齐到 1920x1088）。写进 MP4 codecpar 的必须是
     *   真实码流的分辨率，否则播放器显示的尺寸会错。*/
    st_rec_cfg.u32_width  = pst_pipeline->st_encoder_format.u32_width;
    st_rec_cfg.u32_height = pst_pipeline->st_encoder_format.u32_height;
    st_rec_cfg.u32_fps    = pst_config->u32_fps;
    st_rec_cfg.u32_seg_sec = pst_config->u32_record_seg_sec;
    st_rec_cfg.u64_max_bytes = (0u != pst_config->u32_record_max_mb)
                               ? ((uint64_t)pst_config->u32_record_max_mb *
                                  1024ULL * 1024ULL)
                               : 0ULL;      /* 0 → recorder 内部默认 */
    st_rec_cfg.s32_is_h265 = pst_config->s32_is_h265;

    pst_pipeline->pst_recorder = recorder_create(&st_rec_cfg);
    if (NULL == pst_pipeline->pst_recorder)
    {
        CAM_LOG("recorder create failed (dir=%s)", pst_config->str_record_dir);
        return -1;
    }

    CAM_LOG("recorder: dir=%s %ux%u@%ufps seg=%us",
            st_rec_cfg.str_dir, st_rec_cfg.u32_width, st_rec_cfg.u32_height,
            st_rec_cfg.u32_fps, st_rec_cfg.u32_seg_sec);

    return 0;
}

/**
 * @brief   建 WebRTC（GStreamer webrtcbin + HTTP 信令）
 * @return  0: 成功（含"未启用"）; 非 0: 失败
 *
 * @note    ★★ 三道前置校验（与归档前的设计一致，理由不变）：
 *            ① 必须有【独立子通道】—— 否则拥塞控制会污染录像码率
 *            ② 网页目录必须存在 —— 否则浏览器打开是 404
 *            ③ 必须有本机 IP（用于日志提示访问地址）
 *
 *          ★ 失败返回 0（不致命）：WebRTC 是额外能力，
 *            推流与录像是核心职责，不能因为它挂了就整体起不来。
 */
/**
 * @brief   把 WebRTC 下行吐出的「即将播放的 PCM」转交给 AEC 当参考信号
 *
 * @param   p_user    AEC 句柄（注册时传的）
 * @param   pi16_pcm  16kHz 单声道 S16（格式由 bridge 的 capsfilter 钉死）
 * @param   u32_samples 样本数（GStreamer 块大小决定，不恒定）
 *
 * @note    ★★ 本函数跑在 **GStreamer streaming 线程**上 ——
 *            全程只做一次入环拷贝，不分配内存、不加锁、不打印。
 *            这是硬性要求：阻塞它会直接造成下行音频断续。
 *
 *          ★ 这里就是“把两个模块接起来”的那个点：
 *              bridge 只负责吐 PCM（它不需要知道 AEC 的存在），
 *              采集只在回调里消回声（它不需要知道 WebRTC 的存在），
 *              而 pipeline 同时认识两者，所以由它做这个转发。
 *
 *          ⚠️ 采样率/声道不匹配时 audio_aec_push_ref 不会报错，
 *             只会让 AEC 悄悄失效 —— 所以格式是靠 **bridge 的
 *             capsfilter 强制**的，而不是靠这里检查。
 */
static void on_wrtc_ref_pcm(void *p_user, const int16_t *pi16_pcm,
                            uint32_t u32_samples)
{
    /* ★ 不检查返回值：环满时它会丢新数据并自己计数。
     *   在这里打印会淹没 streaming 线程的日志。*/
    (void)audio_aec_push_ref((audio_aec_t *)p_user, pi16_pcm, u32_samples);

    return;
}

/**
 * @brief   浏览器请求关键帧（RTCP PLI / FIR）→ 让子通道编码器插一个 IDR
 *
 * @param   p_user   media_pipeline_t *（不转移所有权）
 *
 * @par 为什么需要
 * 浏览器解码缺参考帧时会发 PLI 要 IDR。板子原来收到**毫无反应**
 * （webrtcbin 不发 GstForceKeyUnit 事件，而 `video_encoder_request_idr()`
 *  全项目零调用），只能等自然 GOP 边界 ⇒ **画面冻结最多 1 秒**。
 * 接上之后，丢包恢复从"最多 1 秒"降到"2~3 帧"。
 *
 * @par 为什么指向子通道
 * WebRTC 走子编码；主通道是 RTSP/录像的画质契约，不该被网络状况牵动。
 * （与 `on_webrtc_apply_bitrate` 同一条纪律。）
 *
 * @par ★★ 为什么必须"现场读" worker 指针
 * `pipeline_setup_wrtc()` 执行时 `st_chan_sub.pst_worker` **还是 NULL** ——
 * worker 要等 fanout 的 sink 建好后由 `pipeline_chan_start_worker()` 创建。
 * 若在注册回调时缓存该指针，会永远拿到 NULL ⇒ 功能静默失效。
 *
 * @par ★ 线程
 * 由 bridge 的**喂帧线程**调用（不在 webrtcbin 内部线程）。
 * 所以这里**绝不能阻塞** —— 喂帧线程一停视频就断。
 * `enc_worker_request_idr()` 只是置一个原子标志，符合要求。
 */
static void on_webrtc_need_keyframe(void *p_user)
{
    media_pipeline_t *pst_pipeline = (media_pipeline_t *)p_user;
    enc_worker_t     *pst_worker;

    if (NULL == pst_pipeline)
    {
        return;
    }

    /* ★ 子通道没开（纯录像模式）就没有可插 IDR 的对象 —— 静默返回。
     *   ⚠️ 不要在这里打日志：弱网下会每次 PLI 打一条，把日志淹掉。*/
    if (0 == pst_pipeline->s32_sub_enable)
    {
        return;
    }

    pst_worker = pst_pipeline->st_chan_sub.pst_worker;
    if (NULL == pst_worker)
    {
        /* ★ 正常情况下不该到这里（worker 在管线启动时就建好了）。
         *   真到了这里说明有 PLI 早于 worker 创建 —— 只可能发生在
         *   刚建会话的极窄窗口，丢掉这一次请求无影响
         *   （浏览器会周期性重发 PLI）。*/
        return;
    }

    (void)enc_worker_request_idr(pst_worker);

    return;
}

/**
 * @brief   ★★ 拥塞控制 → 子通道编码码率（"网络差不影响录像画质"的实现点）
 *
 * @par 谁调用它
 * `wrtc_gcc_apply_bitrate()`（`lib/net/wrtc/wrtc_bridge.c`）——
 * 由 RTP 出口探针**在 streaming 线程**里调用。
 *
 * @par 为什么必须走 `media_pipeline_set_sub_bps()` 而不是直接改编码器
 * 那个函数的语义是「**非阻塞**地置一个目标值，由子通道编码线程
 * 在**两帧之间**真正应用」。原因：
 *   · `SetChnAttr` 会让 VENC 重建码率控制状态（重操作）
 *   · 我们在 streaming 线程里，阻塞会卡住 RTP 发送
 *     ⇒ 发送变慢 ⇒ TWCC 反馈延迟 ⇒ 反过来判成更严重的拥塞
 *     ⇒ **正反馈震荡**
 * 项目里这个设计早就写好了（见本文件末尾"已移除"注释里的纪律），
 * GCC 接线时必须沿用。
 *
 * @par 为什么只动子通道
 * 主通道给 RTSP/录像，画质是产品契约。网络再差也不该影响录像。
 * `media_pipeline_set_sub_bps()` **没有**主通道的入口，结构上不可能误改。
 *
 * @par ★ 返回值不处理
 * `-3`（低于配置下限）是**正常**的：GCC 在极端拥塞时会算出很低的
 * 值，编码器侧有 `u32_sub_bitrate_min_bps` 兜底。打日志反而刷屏。
 */
static void on_webrtc_apply_bitrate(void *p_user, uint32_t u32_bps)
{
    media_pipeline_t *pst_pipeline = (media_pipeline_t *)p_user;
    int32_t           s32_ret;

    if ((NULL == pst_pipeline) || (0u == u32_bps))
    {
        return;
    }

    s32_ret = media_pipeline_set_sub_bps(pst_pipeline, u32_bps);

    /* ★ 只记录"被拒绝"的情况（参数错/子通道没开），因为这些是真问题；
     *   `-3`（低于下限）是预期行为，不单独打。*/
    if ((-1 == s32_ret) || (-2 == s32_ret))
    {
        CAM_LOG(".. webrtc CC requested %u bps but sub channel rejected it"
                " (ret=%d) - encode bitrate unchanged",
                (unsigned)u32_bps, (int)s32_ret);
    }
}

int32_t pipeline_setup_wrtc(media_pipeline_t *pst_pipeline)
{
    const media_config_t *pst_config = &pst_pipeline->st_config;
    wrtc_bridge_cfg_t     st_cfg;

    if (0 == pst_config->b_webrtc_enable)
    {
        return 0;
    }

    /* ★★ 校验 ①：必须有独立子通道。
     *   不开子通道就用主通道的话，拥塞控制一降码率录像就废了 ——
     *   所以宁可拒绝启动，也不静默降级。*/
    if (0 == pst_pipeline->s32_sub_enable)
    {
        CAM_LOG_ERR("!! --webrtc requires --sub-encode: without a dedicated sub-channel,"
                " congestion control would also lower the bitrate of the"
                " encoder used for recording."
                " WebRTC disabled.");
        return 0;
    }

    /* ★ 校验 ②：网页目录（缺失时浏览器看到 404，而非黑屏 —— 更好排查，
     *   但提前告知能省一轮往返）*/
    if (0 != access(pst_config->str_webrtc_static_dir, R_OK))
    {
        CAM_LOG_ERR("!! static dir not readable: %s",
                pst_config->str_webrtc_static_dir);
        CAM_LOG("   deploy: tools/deploy_board.sh pushes static/ into that dir");
        /* 不返回：目录缺失只影响页面，信令仍可用（可用 curl 测）*/
    }

    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    st_cfg.u16_http_port    = pst_config->u16_webrtc_http_port;
    st_cfg.psz_static_dir   = pst_config->str_webrtc_static_dir;

    /* ★★ 队列取【子通道】的 —— 见本函数头注释 */
    st_cfg.pst_stream_queue = pst_pipeline->st_chan_sub.pst_queue;
    st_cfg.u32_width        = pst_pipeline->st_encoder_format.u32_width;
    st_cfg.u32_height       = pst_pipeline->st_encoder_format.u32_height;
    st_cfg.u32_fps          = pst_config->u32_fps;
    st_cfg.s32_is_h265      = pst_config->s32_is_h265;

    /* ★★ pacing 目标 = 子编码通道的标称码率（单一真相源）
     *
     * 传**同一个配置项**（不是另外抄一个数字）⇒ 不可能与实际编码码率错配。
     * 踩过的坑：手配环境变量 1.2Mbps，而子通道实际 2048k
     * ⇒ 每帧欠 17ms 的账 ⇒ 413 帧后累积 7 秒延迟。
     *
     * ⚠️ 配置项单位是 **kbps**，这里转成 bps。*/
    st_cfg.u32_nominal_bps  = pst_config->u32_sub_bitrate_kbps * 1000u;

    /* ---- 音频（Phase D）----
     * ★ 采样率/声道数从 Opus 编码器模块取（上方的 include）：
     *   这三处（编码器 / appsrc caps / SDP）必须是同一个值。*/
    /* ---- HTTPS（信令服务）----
     * ★★ 必须在这里就把 SAN 定下来：证书是**按 SAN 生成**的，
     *    生成之后改 SAN 不会自动重新签 —— 现象是"HTTPS 连不上"，
     *    而且浏览器什么有用的提示都不给。
     * ⚠️ 调用前先 resolve（留空则探测本机 IP）。*/
    st_cfg.b_tls_enable = pst_config->b_webrtc_tls_enable;
    st_cfg.psz_tls_dir  = pst_config->str_webrtc_tls_dir;
    st_cfg.psz_tls_san  = pst_config->str_webrtc_tls_san;

    if (0 != pst_config->b_webrtc_tls_enable)
    {
        if (0 != media_config_resolve_tls_san(
                     (media_config_t *)&pst_pipeline->st_config))
        {
            CAM_LOG_ERR("!! cannot determine certificate SAN - HTTPS disabled"
                " (still serving over http)");
            st_cfg.b_tls_enable = 0;
        }
    }

    st_cfg.b_audio_enable      = pst_config->b_webrtc_audio_enable;
    st_cfg.u32_audio_rate      = AUDIO_OPUS_SAMPLE_RATE;
    st_cfg.u32_audio_channels  = AUDIO_OPUS_CHANNELS;

    /* ---- 扬声器下行（Phase E，2026-10-09 改成常驻播放模块）----
     *
     * ★★ 这里创建播放模块的**位置**是整个改造的关键，不能挪：
     *     它必须在 `media_audio_talk_create()`（下面几十行，那里会
     *     **打开采集设备**）之前执行。
     *
     * ★★ 为什么顺序这么要紧（实测结论，详见 speaker.h）：
     *     纯采集时 SAI 被配成 **RX-only**；之后再加播放要重配成 TX+RX，
     *     驱动做这一步**失败**（`soc_component_trigger ... -12`），
     *     现象是"一开扬声器，麦克风采集立刻彻底停摆"（双向都没声音）。
     *     反过来先开播放，SAI 一开始就带 TX，之后加 RX 完全没问题。
     *
     * ⚠️ 另一个约束：ALSA 只有 **1 个** playback 子设备，
     *    所以播放设备在这个进程里**只能被打开一次** ——
     *    这就是为什么必须由本模块（而不是每个会话的 alsasink）持有它。*/
    st_cfg.b_speaker_enable = pst_config->b_webrtc_speaker_enable;

    if (0 != st_cfg.b_speaker_enable)
    {
        audio_speaker_config_t st_spk_cfg;

        (void)memset(&st_spk_cfg, 0, sizeof(st_spk_cfg));

        /* ★ 空串 → NULL，让播放模块走 ALSA 的 "default"。
         *   ⚠️ 空串直接传下去会被当成设备名解析而失败。*/
        st_spk_cfg.psz_device = ('\0' != pst_config->str_webrtc_speaker_device[0])
                                   ? pst_config->str_webrtc_speaker_device
                                   : NULL;
        /* ★ 采样率/声道数留 0 = 用 speaker.h 的默认（16k/2ch），
         *   与采集侧**对称**。这是刻意的：两个方向同采样率能少一次
         *   驱动重配置，而重配置正是踩坑的地方。*/
        st_spk_cfg.u32_volume = pst_config->u32_webrtc_speaker_volume;
        /* ★ 打开前几帧的 PCM 日志 —— 这是"下行数据真的进来了"的
         *   第一手证据，排查"没声音"时值千金。*/
        st_spk_cfg.b_verbose  = 1;

        pst_pipeline->pst_speaker = audio_speaker_create(&st_spk_cfg);

        if (NULL == pst_pipeline->pst_speaker)
        {
            /* ★ 不致命：视频监控与"板子→浏览器"的上行音频都不受影响。
             *   ⚠️ 但必须**明确关掉** b_speaker_enable 并说清后果 ——
             *      否则 bridge 会以为自己该建下行链，
             *      日志显示"链路已建"但实际没人播，最难排查。*/
            CAM_LOG_ERR("!! speaker playback device open failed - two-way talk unavailable");
            CAM_LOG("   impact: browser audio will not reach the board speaker;"
                    " board-to-browser uplink audio and video are NOT affected");
            st_cfg.b_speaker_enable = 0;
        }
        else
        {
            /* ⚠️ 这句是有意"喊"出来的：一旦启用，板子扬声器会物理出声，
             *    现场如果有人会被吓到。*/
            CAM_LOG_ERR("!! speaker downlink enabled (browser mic -> board speaker)"
                    " - volume %u%%, device %s",
                    (unsigned)((0u != pst_config->u32_webrtc_speaker_volume)
                                   ? pst_config->u32_webrtc_speaker_volume
                                   : AUDIO_SPEAKER_VOLUME_DEFAULT),
                    (NULL != st_spk_cfg.psz_device) ? st_spk_cfg.psz_device
                                                   : "<ALSA default>");
            CAM_LOG_NOTICE("   * playback device stays open the whole time"
                    " (required for mic capture to work - do NOT "
                    "\"optimize\" this away)");
        }
    }

    /* ★ 交给 bridge：它只负责把解出来的 PCM 推进去，不碰 ALSA */
    st_cfg.pst_speaker = pst_pipeline->pst_speaker;
    /* ---- ★★ STUN / TURN（公网访问，2026-11-01）----
     *
     * ★ 空串 → NULL：空串直接传下去会被 wrtc_ice 当成"配了一个空 URL"，
     *   虽然它内部也会判空，但在这一层就转成 NULL 更彻底。
     *
     * ★★ 默认（不传参数）全部为 NULL ⇒ 局域网直连模式，
     *    与改造前的行为**完全一致** —— 不会因为加了公网能力而
     *    引入任何未知风险。*/
    st_cfg.psz_stun_server =
        ('\0' != pst_config->str_webrtc_stun[0])
            ? pst_config->str_webrtc_stun : NULL;
    st_cfg.psz_turn_server =
        ('\0' != pst_config->str_webrtc_turn[0])
            ? pst_config->str_webrtc_turn : NULL;
    st_cfg.b_ice_relay_only = pst_config->b_webrtc_ice_relay;

    /* ---- ★★ 对端请求关键帧（PLI/FIR）→ 让子通道编码器插 IDR ----
     *
     * @par 解决什么问题
     * 浏览器缺参考帧时会发 RTCP PLI 要 IDR。板子原来**收到也没有任何反应**
     * （webrtcbin 不发 GstForceKeyUnit，`video_encoder_request_idr()`
     *  全项目零调用），只能等自然 GOP 边界 ⇒ **画面冻结最多 1 秒**。
     *
     * @par 为什么指向**子通道**
     * WebRTC 走的是子编码（主通道给 RTSP/录像）。
     * 改子通道不影响录像画质 —— 与 `on_webrtc_apply_bitrate` 同一条纪律。
     *
     * @par ★ 为什么回调里"现场读" worker 指针
     * 本函数执行时 `st_chan_sub.pst_worker` **还是 NULL**
     * （worker 在 fanout 的 sink 建好后由 pipeline_chan_start_worker 创建）。
     * 若创建时缓存指针会永远拿到 NULL ⇒ 功能静默失效。
     *
     * @par ★ 生命周期安全
     * 回调由喂帧线程调用；`wrtc_bridge_destroy()` 第一步就 stop
     * （停掉喂帧线程），而它发生在 `pipeline_chan_destroy()`
     * （销毁 enc_worker）**之前** ⇒ 回调期间 worker 一定有效。*/
    st_cfg.pfn_keyframe_request = on_webrtc_need_keyframe;
    st_cfg.p_keyframe_user      = pst_pipeline;

    /* ---- ★★ 拥塞控制 → 子通道码率（`WRTC_CC=1` 时才会被调用）----
     *
     * ★ 不设这个回调的后果（见 `wrtc_gcc_apply_bitrate` 的注释）：
     *   GCC 算出新码率 → 只改 pacing → 编码器仍按 2048k 产出
     *   ⇒ 多出来的字节全堆在 appsrc ⇒ **延迟持续上升**而不是码率下降。
     *   也就是说"闭环没合上"，CC 等于白算。
     *
     * ⚠️ 线程：回调在 **streaming 线程**里执行。
     *   `media_pipeline_set_sub_bps()` 是"置标志位"式实现（非阻塞），
     *   符合要求。千万不要在这里改成直接调 VENC 的 API。*/
    st_cfg.pfn_set_encode_bps  = on_webrtc_apply_bitrate;
    st_cfg.p_encode_bps_user   = pst_pipeline;

    pst_pipeline->pst_wrtc = wrtc_bridge_create(&st_cfg);
    if (NULL == pst_pipeline->pst_wrtc)
    {
        CAM_LOG_ERR("!! WebRTC bridge creation failed (GStreamer plugin missing?)");
        return 0;       /* 不致命 */
    }

    /* ---- 音频对讲上行（麦克风 → 浏览器）----
     * ★★ 必须在本函数内、且 pst_wrtc 创建【之后】：
     *    它把编码好的包推给 pst_wrtc，所以 bridge 必须已存在。
     * ★ 失败只降级：ALSA 被占用 / 麦克风有问题时，
     *    视频监控必须照常工作（这是核心职责）。*/
    if (0 != pst_config->b_webrtc_audio_enable)
    {
        pst_pipeline->pst_talk = media_audio_talk_create(pst_pipeline->pst_wrtc);
        if (NULL == pst_pipeline->pst_talk)
        {
            CAM_LOG_ERR("!! audio talk creation failed - video monitoring is unaffected,"
                    " but browsers will not hear this board");
        }
    }
    else
    {
        CAM_LOG("audio uplink: disabled (--no-webrtc-audio)");
    }

    /* ---- 回声消除（Phase F）----
     * ★★ 这里必须把三件事都做完，少任何一件 AEC 都不工作：
     *      ① 创建 aec 对象
     *      ② 上行侧：把 aec 挂到采集链（采集回调里消回声）
     *      ③ 下行侧：把「即将播放的 PCM」注册给 aec 当参考信号
     *    ②③ 分属两个模块，无法在内部自动接起来 —— 这是 pipeline 的职责。
     *
     * ⚠️ 顺序：必须在 pst_talk 创建【之后】（采集已存在），
     *    且在 start 之前（采集线程还没跑）。本函数满足这两个条件。
     *
     * ★ 失败/关闭时只降级：对讲仍可用，只是能听到回声（半双工听感）。*/
    if (0 != pst_config->b_webrtc_aec_enable)
    {
        if (NULL == pst_pipeline->pst_talk)
        {
            CAM_LOG("AEC: skipped - audio uplink is not up, nothing to cancel");
        }
        else
        {
            pst_pipeline->pst_aec =
                audio_aec_create(pst_config->u32_webrtc_aec_filter_ms);
        }
    }

    if (NULL != pst_pipeline->pst_aec)
    {
        /* ② 上行：挂到采集链 */
        if (0 != media_audio_talk_set_aec(pst_pipeline->pst_talk,
                                          pst_pipeline->pst_aec))
        {
            CAM_LOG_ERR("!! AEC attach to capture chain failed - degraded to no AEC"
                " (echo will be audible)");
        }
        else
        {
            /* ③ 下行：注册参考信号源
             * ★★ 这一步是“把两半接起来”的关键：
             *    bridge 只负责吐出“即将播放的 PCM”，
             *    这里把它转交给 AEC —— pipeline 是唯一同时认识两者的地方。*/
            wrtc_bridge_set_ref_sink(pst_pipeline->pst_wrtc,
                                     on_wrtc_ref_pcm,
                                     pst_pipeline->pst_aec);
        }
    }
    else if (0 == pst_config->b_webrtc_aec_enable)
    {
        CAM_LOG("AEC: disabled (--no-webrtc-aec) - talk will echo");
    }

    CAM_LOG("WebRTC: http=%u static=%s -> SUB channel"
            " (main channel keeps fixed bitrate)",
            (unsigned)pst_config->u16_webrtc_http_port,
            pst_config->str_webrtc_static_dir);

    /* ---- ★★ WebSocket 反向信令（公网访问，2026-11-01）----
     *
     * @par 解决什么问题
     *   板子的 HTTP 信令（`:8000`）是个 **server**，在 NAT 后。
     *   局域网浏览器能直连；**公网浏览器连不上** ⇒ SDP 换不了。
     *   配上本客户端后，板子主动连公网信令服务器，由它转发 SDP。
     *
     * @par 启用条件：三项都填
     *   `--webrtc-ws` + `--webrtc-ws-id`（token 可空但**强烈建议**填）。
     *   ★ 缺任一项就不启用 ⇒ 退回纯局域网模式，与改造前一致。
     *
     * @par ★★ 为什么必须在 `pst_wrtc` 创建之后
     *   它收到 offer 会立刻调 `wrtc_negotiate(pst_wrtc, ...)`。
     *   bridge 还没建好就启动 ⇒ 第一条 offer 必然失败，
     *   而现象是"第一下连不上、再点一次就好"，极难归因。
     *
     * @par 创建 vs 启动
     *   这里只 **create**；`start` 在 pipeline 启动阶段做 ——
     *   那时媒体管线已就绪，协商才能立刻拿到编码参数。*/
    if (('\0' != pst_config->str_webrtc_ws[0]) &&
        ('\0' != pst_config->str_webrtc_ws_id[0]))
    {
        wrtc_ws_cfg_t st_ws_cfg;

        (void)memset(&st_ws_cfg, 0, sizeof(st_ws_cfg));
        st_ws_cfg.psz_url       = pst_config->str_webrtc_ws;
        st_ws_cfg.psz_token     = ('\0' != pst_config->str_webrtc_ws_token[0])
                                      ? pst_config->str_webrtc_ws_token : NULL;
        st_ws_cfg.psz_device_id = pst_config->str_webrtc_ws_id;
        st_ws_cfg.psz_ca_file   = ('\0' != pst_config->str_webrtc_ws_ca[0])
                                      ? pst_config->str_webrtc_ws_ca : NULL;
        st_ws_cfg.pst_bridge    = pst_pipeline->pst_wrtc;

        pst_pipeline->pst_wrtc_ws = wrtc_ws_create(&st_ws_cfg);
        if (NULL == pst_pipeline->pst_wrtc_ws)
        {
            /* ★ 不致命：局域网访问完全不受影响。
             *   但必须**明确说出来**，否则用户以为公网也配好了。*/
            CAM_LOG_ERR("!! WebSocket signaling creation failed"
                    " (public access unavailable; LAN still works)");
        }
        else
        {
            CAM_LOG("WebSocket signaling: %s as '%s'"
                    " (reverse-connect; board needs NO public IP)",
                    pst_config->str_webrtc_ws,
                    pst_config->str_webrtc_ws_id);
            if (0 == strncmp(pst_config->str_webrtc_ws, "wss://", 6u))
            {
                CAM_LOG("   TLS: on (%s)",
                        ('\0' != pst_config->str_webrtc_ws_ca[0])
                            ? pst_config->str_webrtc_ws_ca
                            : "NO CA FILE - handshake will FAIL");
            }
            else
            {
                CAM_LOG("   TLS: off (ws:// - access code and SDP travel "
                        "in cleartext over the public internet)");
            }
            if ('\0' != pst_config->str_webrtc_ws_token[0])
            {
                CAM_LOG("   device token: configured (masked in logs)");
            }
            else
            {
                CAM_LOG_ERR("   !! no --webrtc-ws-token: anyone could impersonate"
                        " this device");
            }
        }
    }
    else if ('\0' != pst_config->str_webrtc_ws[0])
    {
        CAM_LOG_ERR("!! --webrtc-ws given but --webrtc-ws-id missing"
                " -> public signaling DISABLED (id is required for routing)");
    }

    return 0;
}

/* ================================================================
 * ⚠️ 【已移除】旧 WebRTC 相关代码（2026-10-09）
 * ================================================================
 *
 * 原来这里有三个函数，随手写 WebRTC 自研栈一起归档：
 *
 *   static int32_t on_webrtc_request_idr(void *p_user)
 *     —— 新客户端接入时请求 IDR（走"等下一个 GOP 边界"，
 *       因为 video_encoder 当时还没有 force_idr 接口）
 *
 *   static int32_t on_webrtc_apply_bitrate(void *p_user, uint32_t u32_bps)
 *     —— ★★ 这是"网络拥塞不影响录像画质"的【实现点】：
 *        它只调 media_pipeline_set_sub_bps()（只动子通道），
 *        主通道没有任何入口可被外部改码率。
 *
 *   int32_t pipeline_setup_webrtc(media_pipeline_t *pst_pipeline)
 *     —— 建 HTTP 信令 + 多会话服务器，取【子通道】队列。
 *        含三道前置校验：必须有独立子通道 / 必须有本机 IP /
 *        证书私钥必须已存在。
 *
 * 归档路径：app/archive/handwritten-webrtc/
 * 取回方式：见 archive/handwritten-webrtc/README.md
 *
 * ★ 本文件【保留】的通用基础设施（GStreamer 方案同样需要）：
 *     · 子编码通道（st_chan_sub）—— 让 BWE 不污染录像码率
 *     · media_pipeline_set_sub_bps() —— 唯一的"外部改码率"入口
 *       ⚠️ 它的语义是"非阻塞置标志位，由子通道编码线程在两帧之间
 *          应用"，这正是 TWCC 反馈通路不能被阻塞的关键设计。
 *          GStreamer 接线时【必须沿用】这个接口，不要直接调
 *          video_encoder_set_bps()。
 * ================================================================ */

/**
 * @brief   建事件录像实例（不启动；线程由 start 起）
 * @return  0: 成功（含"未启用"）; 非 0: 失败
 * @note    ★ 依赖关系：事件录像靠【移动侦测触发】，所以侦测没开时
 *            事件录像没有任何触发源 —— 建了也不会产出文件。
 *            这里直接拒绝并说明原因，避免"开了却不工作"的困惑。
 */
int32_t pipeline_setup_event_rec(media_pipeline_t *pst_pipeline)
{
    const media_config_t *pst_config = &pst_pipeline->st_config;
    event_rec_config_t    st_evt_cfg;

    if (0 == pst_config->b_event_rec_enable)
    {
        return 0;
    }

    /* ★ 目前 b_motion_enable 恒为 1（motion 常开），这里保留判断
     *   作为防御 —— 万一将来改成可关，这条路径已经写对了。*/
    if (0 == pst_config->b_motion_enable)
    {
        CAM_LOG_ERR("!! event-rec requested but motion is OFF "
                "(no trigger source) - event recording DISABLED");
        return 0;       /* 配置矛盾，但不致死：推流照常 */
    }

    (void)memset(&st_evt_cfg, 0, sizeof(st_evt_cfg));
    (void)snprintf(st_evt_cfg.str_dir, sizeof(st_evt_cfg.str_dir), "%s",
                   pst_config->str_record_dir);
    st_evt_cfg.u32_width  = pst_pipeline->st_encoder_format.u32_width;
    st_evt_cfg.u32_height = pst_pipeline->st_encoder_format.u32_height;
    st_evt_cfg.u32_fps    = pst_config->u32_fps;
    st_evt_cfg.s32_is_h265 = pst_config->s32_is_h265;

    st_evt_cfg.u32_pre_sec  = pst_config->u32_event_pre_sec;
    st_evt_cfg.u32_min_sec  = pst_config->u32_event_min_sec;
    st_evt_cfg.u32_max_sec  = pst_config->u32_event_max_sec;
    st_evt_cfg.u32_idle_sec = pst_config->u32_event_idle_sec;
    st_evt_cfg.u64_max_bytes = (0u != pst_config->u32_record_max_mb)
                               ? ((uint64_t)pst_config->u32_record_max_mb *
                                  1024ULL * 1024ULL)
                               : 0ULL;

    pst_pipeline->pst_event_rec = event_rec_create(&st_evt_cfg);
    if (NULL == pst_pipeline->pst_event_rec)
    {
        CAM_LOG("event_rec create failed (dir=%s)", pst_config->str_record_dir);
        return -1;
    }

    CAM_LOG("event rec: dir=%s pre=%us min=%us max=%us idle=%us",
            st_evt_cfg.str_dir, st_evt_cfg.u32_pre_sec, st_evt_cfg.u32_min_sec,
            st_evt_cfg.u32_max_sec, st_evt_cfg.u32_idle_sec);

    return 0;
}

/**
 * @brief   建移动侦测相关实例（scaler + motion）
 * @return  0: 成功（含"未启用"）; 非 0: 失败
 * @note    ★ 目标高度按 16:9 推算。当前采集链路只支持 16:9
 *            （1920x1080 / 1280x720），写成通用比例计算反而会
 *            引入"非 16:9 时高度不整"的隐患。
 *          ★ scaler 创建时会做 RGA 自检（imcheck_t），
 *            硬件不支持就返回 NULL —— 那说明这条路走不通，
 *            应当明确报错而不是退化到 CPU 缩放（会拖垮整机）。
 */
int32_t pipeline_setup_motion(media_pipeline_t *pst_pipeline)
{
    const media_config_t *pst_config = &pst_pipeline->st_config;
    uint32_t              u32_dst_w;
    uint32_t              u32_dst_h;

    if (0 == pst_config->b_motion_enable)
    {
        return 0;
    }

    if (0 == pst_pipeline->s32_motion_sink_present)
    {
        /* 逻辑错：开了侦测却没加 fanout 路，说明接线顺序错了 */
        CAM_LOG("motion enabled but fanout has no motion sink");
        return -1;
    }

    u32_dst_w = pst_config->u32_motion_width;
    /* ★ 宽高都必须是 16 的倍数 —— 这是 SDK 移动侦测的硬性要求：
     *   非 16 倍数的部分（最右列 / 最下行）官方明确说明【不检测】。
     *
     *   ⚠️ 2026-11-14 换后端时踩到的坑：原背景减除实现只要求偶数，
     *      所以这里算出来是 320x180。换成 SDK 后 180 不是 16 的倍数，
     *      最下面 4 行永远不检测 —— 表现为"画面底部永远不报警"，
     *      而且看起来完全像算法问题，极难定位。
     *   ⇒ 现在先按比例算出高度，再【向下】取整到 16 的倍数。
     *      向下而不是向上：向上会超出源图比例，RGA 要额外裁切。
     *
     *   1080p 源 + motion_width=320 → 320x180 → 320x176（丢掉 4 行，
     *   占画面高度 2.2%，可接受；若在意可以把 motion_width 设成 336）。*/
    u32_dst_h = (u32_dst_w * pst_pipeline->st_encoder_format.u32_height /
                 pst_pipeline->st_encoder_format.u32_width);
    u32_dst_w = (u32_dst_w / 16u) * 16u;
    u32_dst_h = (u32_dst_h / 16u) * 16u;

    /* 极小图像下的兜底：至少留一个 16x16 检测块。
     * 正常情况下走不到这里（motion_width 默认 320），
     * 但如果有人把它配成 8，没有这个兜底就会传 0x0 给 scaler。*/
    if (0u == u32_dst_w)
    {
        u32_dst_w = 16u;
    }
    if (0u == u32_dst_h)
    {
        u32_dst_h = 16u;
    }

    pst_pipeline->pst_motion_scaler =
        scaler_create(pst_pipeline->st_encoder_format.u32_width,
                      pst_pipeline->st_encoder_format.u32_height,
                      u32_dst_w, u32_dst_h);
    if (NULL == pst_pipeline->pst_motion_scaler)
    {
        CAM_LOG("scaler create failed (RGA unavailable? %ux%u -> %ux%u)",
                pst_pipeline->st_encoder_format.u32_width,
                pst_pipeline->st_encoder_format.u32_height,
                u32_dst_w, u32_dst_h);
        return -1;
    }

    pst_pipeline->pst_motion = motion_create(u32_dst_w, u32_dst_h);
    if (NULL == pst_pipeline->pst_motion)
    {
        CAM_LOG("motion create failed (%ux%u)", u32_dst_w, u32_dst_h);
        return -1;
    }

    (void)motion_set_event_cb(pst_pipeline->pst_motion, on_motion_event,
                              pst_pipeline);

    CAM_LOG("motion: %ux%u -> %ux%u gray, %u fps",
            pst_pipeline->st_encoder_format.u32_width,
            pst_pipeline->st_encoder_format.u32_height,
            u32_dst_w, u32_dst_h, pst_config->u32_motion_fps);

    return 0;
}

/**
 * @brief   建 NPU 目标检测（不启动；在 motion 线程里按需调用）
 * @return  0: 成功（含"未启用"）; 非 0: 失败
 *
 * ================================================================
 * 两个不能省的准备工作
 * ================================================================
 * ① RGB scaler
 *    motion 用的是灰度 scaler；NPU 要 RGB。虽然是同一帧，
 *    但输出格式不同，必须各建一个。
 *    RGA 在缩放的同时做 NV12->RGB 的色彩转换，不需要 CPU 转码。
 *
 * ② letterbox 画布
 *    源画面通常是 16:9（1920x1080），模型输入是 1:1（640x640）。
 *    直接把 1080p 拉伸成 640x640 会把目标横向压扁 1.78 倍，
 *    检测精度会掉 —— 而 YOLOv8 训练时喂的是【等比缩放 + 灰边填充】。
 *
 *    ⇒ 正确做法：
 *         RGA: 1920x1080 NV12 --等比--> 640x360 RGB
 *         CPU: 把 640x360 贴到 640x640 的灰底画布中央
 *
 *    ★ 为什么用 CPU 贴而不是让 RGA 直接输出到画布的中间区域：
 *      RGA 的 imresize 支持 dst_rect，但当前 scaler 封装没暴露
 *      这个能力。加它要改 scaler 的句柄管理与自检逻辑，
 *      风险大于收益。CPU 贴一次 640x360x3 = 691KB，
 *      实测 <0.5ms，相对 22.8ms 的推理可以忽略。
 *
 *    ★ 灰色值取 114：这是 Ultralytics 在 letterbox 里用的标准填充色。
 *      用 0（纯黑）会让边缘产生强梯度，模型可能把填充区当目标。 */
int32_t pipeline_setup_npu(media_pipeline_t *pst_pipeline)
{
    const media_config_t *pst_config = &pst_pipeline->st_config;
    uint32_t              u32_src_w  = pst_pipeline->st_encoder_format.u32_width;
    uint32_t              u32_src_h  = pst_pipeline->st_encoder_format.u32_height;
    uint32_t              u32_scaled_w;
    uint32_t              u32_dst_h;
    size_t                st_canvas;

    pst_pipeline->pst_npu        = NULL;
    pst_pipeline->pst_npu_scaler = NULL;
    pst_pipeline->pu8_npu_canvas = NULL;

    /* ★★ 这里没有"是否启用 NPU"的判断 —— 本功能随固件常开。
     *
     *    它曾经是个 --npu 开关。实践下来那个开关只有一个效果：
     *    功能装着、参数没传、于是永远不跑，而除了日志里一行
     *    "npu=OFF" 之外没有任何提示。
     *
     *    ⇒ 真正需要判断的是"跑不起来"的情况，也就是下面两个：
     *      ① 没有触发源（motion 关着）
     *      ② 模型文件 / NPU 设备缺失
     *      这两个都会明确告警并降级，不需要额外的开关。*/

    /* ★ 目前 b_motion_enable 恒为 1（motion 常开），这里保留判断
     *   作为防御 —— 万一将来改成可关，这条路径已经写对了。*/
    if (0 == pst_config->b_motion_enable)
    {
        /* NPU 的推理循环跑在 motion 线程里，motion 就是它唯一的
         * 触发源。motion 关着时不建 —— 建了也是纯空转，
         * 还白占约 5MB（模型 + letterbox 画布），
         * 而且日志会显示 "npu created" 让人误以为在检测。*/
        CAM_LOG("npu: NOT created -- motion is OFF and there is no other "
                "trigger source (npu inference runs inside the motion "
                "thread)");
        return 0;
    }

    /* ---- ① 创建检测器 ---- */
    pst_pipeline->pst_npu = npu_detector_create(
        pst_config->str_npu_model,
        pst_config->u32_npu_in_w, pst_config->u32_npu_in_h,
        pst_config->s32_npu_ncls);
    if (NULL == pst_pipeline->pst_npu)
    {
        /* ★ 失败【不阻断】媒体链路。
         *   模型文件没部署、或板子没有 NPU 设备，都不该导致
         *   推流/录像不可用 —— 那些是核心功能，NPU 是增强。
         *   现场表现：视频正常，只是没有目标检测。日志会留痕。 */
        CAM_LOG("npu: create failed (model=%s) - running without object "
                "detection. Check the file exists and was converted with "
                "2 outputs (see third_party/rockchip_rknn/README.md)",
                pst_config->str_npu_model);
        return 0;
    }

    (void)npu_detector_set_threshold(pst_pipeline->pst_npu,
                                     pst_config->f32_npu_conf, 0.0f);
    (void)npu_detector_set_event_cb(pst_pipeline->pst_npu, on_npu_event,
                                    pst_pipeline);

    /* ---- ② RGB scaler（等比缩放，保持长宽比）---- */
    pst_pipeline->u32_npu_in_w = pst_config->u32_npu_in_w;
    pst_pipeline->u32_npu_in_h = pst_config->u32_npu_in_h;

    /* 等比：按【较紧的一侧】算，保证完整画面都进得去。
     *
     * ★ 这里必须两个方向都算，不能"宽固定 = in_w，只算高"。
     *   摄像头通常是 16:9（横长），此时按宽算刚好；
     *   但一旦换成 4:3 甚至竖装，"宽固定"就等于硬拉伸 ——
     *   和 letterbox 想避免的变形是同一个错误，只不过从
     *   纵向变成了横向。横长画面的结果与旧写法一致，不引入回归。*/
    {
        uint64_t u64_by_w = (uint64_t)u32_src_h * pst_pipeline->u32_npu_in_w /
                            u32_src_w;

        if (u64_by_w <= (uint64_t)pst_pipeline->u32_npu_in_h)
        {
            /* 横长：以宽为准，高度不足（上下加灰边）*/
            u32_scaled_w = pst_pipeline->u32_npu_in_w;
            u32_dst_h    = (uint32_t)u64_by_w;
        }
        else
        {
            /* 竖长：以高为准，宽度不足（左右加灰边）*/
            uint64_t u64_by_h = (uint64_t)u32_src_w *
                                pst_pipeline->u32_npu_in_h / u32_src_h;

            u32_dst_h    = pst_pipeline->u32_npu_in_h;
            u32_scaled_w = (uint32_t)u64_by_h;
        }
    }

    /* ★ RGA 的 RGB_888 输出对宽高没有偶数要求，但 4 的倍数会走
     *   更快的通路。这里向下取整到 4，避免硬件内部补边。
     *   ★ 取整只会让图变小，灰边变大 —— 不会再引入变形。*/
    u32_scaled_w = (u32_scaled_w / 4u) * 4u;
    u32_dst_h    = (u32_dst_h / 4u) * 4u;
    if (0u == u32_scaled_w)
    {
        u32_scaled_w = 4u;
    }
    if (0u == u32_dst_h)
    {
        u32_dst_h = 4u;
    }

    pst_pipeline->pst_npu_scaler =
        scaler_create_ex(u32_src_w, u32_src_h,
                         u32_scaled_w, u32_dst_h,
                         SCALER_FMT_RGB);
    if (NULL == pst_pipeline->pst_npu_scaler)
    {
        CAM_LOG("npu: RGB scaler create failed (%ux%u -> %ux%u); "
                "npu disabled", u32_src_w, u32_src_h,
                u32_scaled_w, u32_dst_h);
        npu_detector_destroy(pst_pipeline->pst_npu);
        pst_pipeline->pst_npu = NULL;
        return 0;
    }

    /* ---- ③ letterbox 画布 ---- */
    st_canvas = (size_t)pst_pipeline->u32_npu_in_w *
                (size_t)pst_pipeline->u32_npu_in_h * 3u;
    pst_pipeline->pu8_npu_canvas = (uint8_t *)malloc(st_canvas);
    if (NULL == pst_pipeline->pu8_npu_canvas)
    {
        CAM_LOG("npu: malloc canvas %zu failed; npu disabled", st_canvas);
        scaler_destroy(pst_pipeline->pst_npu_scaler);
        pst_pipeline->pst_npu_scaler = NULL;
        npu_detector_destroy(pst_pipeline->pst_npu);
        pst_pipeline->pst_npu = NULL;
        return 0;
    }
    (void)memset(pst_pipeline->pu8_npu_canvas, 114, st_canvas);

    (void)atomic_init(&pst_pipeline->s32_npu_present, 0);
    (void)atomic_init(&pst_pipeline->u64_npu_frames, 0);
    (void)atomic_init(&pst_pipeline->u64_npu_triggers, 0);

    /* ★ 打印【实际】的缩放目标尺寸，不是模型输入尺寸。
     *   两者在 16:9 时不同（640x360 vs 640x640）—— 灰边就是补在这个差额里。
     *   以前这里打的是 u32_npu_in_w，会让人误以为做了非等比拉伸。*/
    CAM_LOG("npu: %ux%u -> %ux%u RGB -> letterbox %ux%u (pad top/bottom), "
            "conf=%.2f, armed=%d frames @%ufps, classes NOT filtered",
            u32_src_w, u32_src_h,
            u32_scaled_w, u32_dst_h,
            pst_pipeline->u32_npu_in_w, pst_pipeline->u32_npu_in_h,
            (double)pst_config->f32_npu_conf,
            NPU_ARMED_FRAMES_DEFAULT, pst_config->u32_motion_fps);

    return 0;
}