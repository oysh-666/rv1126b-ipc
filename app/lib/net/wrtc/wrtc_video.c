/**
 * @file    wrtc_video.c
 * @brief   视频喂帧线程 —— 从 stream_queue 取编码帧、灌进 appsrc
 * @author  oysh
 * @date    2026-11-01
 *
 * @par 本线程负责什么
 *
 *   stream_queue（H.264 编码后的帧，与 RTSP 消费者共用）
 *        ↓  按队列供给节奏取帧（生产者定时入队 ⇒ 天然约 30fps）
 *   首帧对齐 + PTS 换算
 *        ↓  gst_app_src_push_buffer()
 *   appsrc → rtph264pay → webrtcbin
 *
 * ★ 注意：本线程**不做 fps 节拍控制**。
 *   唯一的阻塞是 `stream_queue_get()` 的等待；队列里有帧就立刻取。
 *   节奏完全由编码侧入队速度决定（正常情况下约 30fps）。
 *   ⚠️ 历史上这里误写为"按 fps 节拍取帧"，实际代码从来没有这个逻辑 ——
 *      `u32_fps` 只用于算 `GST_BUFFER_DURATION`。
 *
 * @par ★★★ 首帧对齐（延迟 1 秒的修复点，实测 2026-10-14）
 *
 * 问题：首帧「帧陈旧」= **1103ms**，后续稳定在 46ms。
 *   1103ms ≈ 队列 32 槽 / 30fps = 1067ms ⇒ 完全对上。
 *
 * 根因在 stream_queue 的"追赶"语义：新会话的 `u64_seq` 是 calloc 出来的 0，
 *   而队列从开机就在跑，`oldest_sequence` 已是几千 ⇒ `0 < oldest`
 *   ⇒ 被对齐到 **oldest**（= 32 帧前的帧！）。
 *
 * 为什么这会变成端到端延迟（不只是"起点晚"）：
 *   紧接着会用**首帧的 pts_us** 当 PTS 基准：
 *       `u64_pts_base_us = pst_frame->pts_us;`
 *   而这个"第 0 帧"其实是 1 秒前采的 ⇒ 整条 PTS 时间轴被平移 1 秒 ⇒
 *   webrtcbin 生成的 RTCP Sender Report 里「NTP 时刻 ↔ RTP 时间戳」
 *   的对应关系因此偏了 1 秒 ⇒ 浏览器依据 SR 推算出"这帧该在 1 秒后播"
 *   ⇒ **稳定 1 秒延迟**。
 *
 * 为什么手写自研栈 / RTSP 没有这个问题（同一队列、不同消费方式）：
 *   · 手写栈用自实现的字节率 pacer（1.5× 目标速率）⇒ 有积压时加速发，自动追平
 *   · RTSP 在等 IDR 期间"跳过非关键帧"（`continue` 不带等待）
 *     ⇒ 循环无等待地跑完积压，瞬间排空
 *   · GStreamer 这条路是"有就拿、没有等"，虽然也会追赶（46ms 即追完），
 *     **但首帧基准已经被定在 1 秒前** ⇒ 追赶救不了已经平移的时间轴
 *
 * 修法：**会话首帧时，把序号直接对齐到队列"最新已生产"的那一帧**，
 *   而不是让 stream_queue 把我们拉到 1 秒前。
 *
 * @par 为什么本线程也顺手承担 stats 轮询
 *
 * `wrtc_stats_poll()` 由本线程调用 —— 它本来就在跑循环，
 * 加一个节流检查几乎零成本，不必为此另起一个线程。
 *   来源：`wrtc_stats.c`
 *
 * @par 文件结构（2026-11-18 重构）
 *
 * 原实现把全部逻辑塞在 `wrtc_video_feed_thread()` 里（698 行、
 * 71.9% 是诊断打印、最大嵌套 8 层），超出编码规范第七章"≤60 行"太多。
 * 现按职责拆成 6 个 static 函数，**逻辑一行未改**：
 *
 * | 函数                        | 职责                              |
 * |-----------------------------|-----------------------------------|
 * | `feed_align_first_frame()`  | 首帧序号对齐（修 1 秒延迟）        |
 * | `feed_handle_keyframe_req()`| 响应 PLI/FIR → 请求 IDR            |
 * | `feed_track_frame_age()`    | 统计帧陈旧度（诊断）               |
 * | `feed_set_pts_base()`       | 设定 PTS 基准（只做一次）          |
 * | `feed_build_and_push()`     | 建 buffer + 打 PTS + push          |
 * | `feed_dump_diag()`          | 每 10 秒的诊断输出（原样搬家）      |
 * | `wrtc_video_feed_thread()`  | 主循环，串起上述步骤               |
 */

#include "lib/net/wrtc/wrtc_internal.h"
#include "lib/net/wrtc/wrtc_util.h"

#include <stdlib.h>
#include <string.h>

#include "lib/log/cam_log.h"

/* ============================ 内部常量 ============================ */

/** 诊断输出周期（ms）—— 见 feed_dump_diag() 的说明 */
#define FEED_DIAG_PERIOD_MS     (10000u)

/** `stream_queue_get()` 的等待超时（ms）—— 让主循环能周期性检查退出标志 */
#define FEED_QUEUE_WAIT_MS      (200)

/** `feed_build_and_push()` 的返回码 */
#define FEED_PUSH_OK            (0)     /**< 已成功灌入，可以跑诊断 */
#define FEED_PUSH_SKIP          (1)     /**< 本帧被跳过，继续主循环 */
#define FEED_PUSH_ABORT         (2)     /**< 管道正在拆，必须退出循环 */

/* ======================= ① 首帧序号对齐 ======================= */

/**
 * @brief 把会话的读序号对齐到队列"最新已生产"的那一帧
 *
 * @param pst_sess   会话（读写 u64_seq）
 * @param pst_bridge 桥（取 stream_queue 句柄）
 *
 * @note 只在 `b_pts_base_set == 0` 时执行一次。
 *       详见文件头「首帧对齐」章节 —— 这是「稳定 1 秒延迟」的修复点。
 *
 * @warning 不对齐关键帧：WebRTC 侧浏览器会发 PLI 要 IDR，
 *          比我们猜"哪帧是关键帧"可靠。
 */
static void feed_align_first_frame(wrtc_session_t *pst_sess,
                                   wrtc_bridge_t  *pst_bridge)
{
    stream_queue_stats_t st_qs;

    if (0 != pst_sess->b_pts_base_set)
    {
        return;
    }

    (void)memset(&st_qs, 0, sizeof(st_qs));

    if (0 != stream_queue_get_stats(pst_bridge->st_cfg.pst_stream_queue, &st_qs))
    {
        return;
    }

    /* ★ next_sequence 是"下一个将入队的序号"⇒ 减 1 就是最新已入队的。
     *   ⚠️ 必须处理 next_sequence == 0（队列还没生产过任何帧），
     *      否则会下溢成 UINT64_MAX。*/
    if ((st_qs.next_sequence > 0u) &&
        (pst_sess->u64_seq < (st_qs.next_sequence - 1u)))
    {
        CAM_LOG_NOTICE("[wrtc] session %u: * first-frame align %llu -> %llu"
                " (skipped %llu queued frames; oldest=%llu next=%llu)"
                " - without this the first frame would be 1s old"
                " and the whole PTS timeline would shift",
                (unsigned)pst_sess->u32_id,
                (unsigned long long)pst_sess->u64_seq,
                (unsigned long long)(st_qs.next_sequence - 1u),
                (unsigned long long)((st_qs.next_sequence - 1u) -
                                     pst_sess->u64_seq),
                (unsigned long long)st_qs.oldest_sequence,
                (unsigned long long)st_qs.next_sequence);

        pst_sess->u64_seq = st_qs.next_sequence - 1u;
    }
}

/* ==================== ② 响应关键帧请求（PLI/FIR） ==================== */

/**
 * @brief 对端要关键帧时，请求编码器插入一个 IDR
 *
 * @note 必须在**取帧之前**调用：
 *       `pfn_keyframe_request()` 只是设标志，真正的 IDR 在编码器下一次
 *       encode 时产生 —— 放在取帧前，那一帧就能是关键帧。
 *
 * @note 为什么不在 stats 回调里直接调：那个回调跑在 webrtcbin 内部线程上，
 *       且回调里碰会话指针有野指针风险（会话可能已回收）。
 *       这里拿到的保证是活会话。
 *
 * @warning 必须判 `b_pts_base_set`：首帧还没对齐时请求 IDR，
 *          会插在被跳过的历史帧里，白白浪费一次关键帧。
 */
static void feed_handle_keyframe_req(wrtc_session_t *pst_sess,
                                     wrtc_bridge_t  *pst_bridge)
{
    if ((0 == pst_sess->b_pts_base_set) ||
        (NULL == pst_bridge->st_cfg.pfn_keyframe_request) ||
        (0 == wrtc_stats_take_keyframe_request(pst_sess)))
    {
        return;
    }

    /* ★ 计数用会话内字段，不用 static ——
     *   多个会话各有一条喂帧线程，static 会串台。*/
    pst_bridge->st_cfg.pfn_keyframe_request(
        pst_bridge->st_cfg.p_keyframe_user);

    pst_sess->u64_diag_idr_cnt++;
    CAM_LOG("[wrtc] session %u: peer asked for a keyframe"
            " -> IDR requested (total %llu)",
            (unsigned)pst_sess->u32_id,
            (unsigned long long)pst_sess->u64_diag_idr_cnt);
}

/* ===================== ③ 帧陈旧度统计（诊断） ===================== */

/**
 * @brief 记录"这帧已经多陈旧"
 *
 * @note 见 `wrtc_session_t` 里 `u64_diag_age_max_ms` 的说明。
 *
 * @warning 必须在 push **之前**调用：push 可能阻塞（appsrc 满），
 *          而阻塞的那部分属于「GStreamer 侧」的账，不能算进这一项。
 */
static void feed_track_frame_age(wrtc_session_t       *pst_sess,
                                 const stream_frame_t *pst_frame)
{
    uint64_t u64_take_us = wrtc_now_us();
    uint32_t u32_age_ms  = 0u;

    if (pst_frame->pts_us < u64_take_us)
    {
        u32_age_ms = (uint32_t)((u64_take_us - pst_frame->pts_us) / 1000u);
    }

    pst_sess->u64_diag_age_last_ms = (uint64_t)u32_age_ms;
    if (pst_sess->u64_diag_age_last_ms > pst_sess->u64_diag_age_max_ms)
    {
        pst_sess->u64_diag_age_max_ms = pst_sess->u64_diag_age_last_ms;
    }
}

/* ===================== ④ 设定 PTS 基准（一次性） ===================== */

/**
 * @brief 把会话首帧的 pts 记为 PTS 基准
 *
 * @note 后续所有帧的 PTS 都减去这个基准，避免过大的绝对时间戳。
 *       ⚠️ 这个基准一旦定下，整条时间轴就锚定了 ——
 *          所以首帧必须是"当下采集的"（见文件头「首帧对齐」）。
 */
static void feed_set_pts_base(wrtc_session_t       *pst_sess,
                              const stream_frame_t *pst_frame)
{
    if (0 != pst_sess->b_pts_base_set)
    {
        return;
    }

    pst_sess->u64_pts_base_us = pst_frame->pts_us;
    pst_sess->b_pts_base_set  = 1;
}

/* ==================== ⑤ 建 buffer + 打 PTS + push ==================== */

/**
 * @brief 把一帧 H.264 ES 数据灌进 appsrc
 *
 * @param pst_sess  会话
 * @param pst_frame 从 stream_queue 取到的帧（调用方负责 release）
 * @param u32_fps   帧率（用于填 GST_BUFFER_DURATION）
 *
 * @return FEED_PUSH_OK    —— 已成功灌入，调用方可跑诊断
 *         FEED_PUSH_SKIP  —— 本帧被跳过（buffer 分配失败），继续主循环
 *         FEED_PUSH_ABORT —— 管道正在拆，调用方必须退出循环
 *
 * @warning 无论返回什么，**调用方都必须 release 该帧并推进序号** ——
 *          跳过一帧不等于可以停住（否则下一帧会永远取不到）。
 */
static int32_t feed_build_and_push(wrtc_session_t *pst_sess,
                                   stream_frame_t *pst_frame,
                                   uint32_t        u32_fps)
{
    GstBuffer    *pst_buf;
    GstFlowReturn e_ret;
    uint64_t      u64_pts_ns;
    uint64_t      u64_t0;
    uint64_t      u64_dt;

    pst_buf = gst_buffer_new_allocate(NULL, pst_frame->size, NULL);
    if (NULL == pst_buf)
    {
        /* ★ 修复（2026-11-18）：原来这里是**静默丢帧** —— 不记账、不打日志，
         *   序号照推、帧照释放 ⇒ 这一帧永久消失且排查时零线索。
         *   编码规范 §五 要求"非成功返回的每条分支都必须先 CAM_LOG"。*/
        CAM_LOG_ERR("[wrtc] session %u: !! gst_buffer_new_allocate(%u B) failed"
                " - frame dropped (this log is new in the 2026-11-18 refactor)",
                (unsigned)pst_sess->u32_id, (unsigned)pst_frame->size);
        return FEED_PUSH_SKIP;
    }

    (void)gst_buffer_fill(pst_buf, 0u, pst_frame->data, pst_frame->size);

    /* ★ 显式 PTS（而非 do-timestamp）：
     *   丢帧时显式 PTS 能保住"时间轴不变"；
     *   do-timestamp 会按到达时刻重打 ⇒ 丢帧时视频"快放"。
     *   ★ 减首帧基准：避免过大的绝对时间戳。*/
    u64_pts_ns = (pst_frame->pts_us - pst_sess->u64_pts_base_us) * 1000u;
    GST_BUFFER_PTS(pst_buf)      = (GstClockTime)u64_pts_ns;
    GST_BUFFER_DURATION(pst_buf) = (GstClockTime)(1000000000u / u32_fps);

    /* ★★ 量 push 的耗时 —— appsrc 队列满时（block 默认 TRUE）
     *   这里会阻塞，是"GStreamer 侧背压"的直接证据。*/
    u64_t0 = wrtc_now_us();
    e_ret  = gst_app_src_push_buffer(GST_APP_SRC(pst_sess->pst_appsrc), pst_buf);
    u64_dt = wrtc_now_us() - u64_t0;

    if (u64_dt > pst_sess->u64_diag_push_max_us)
    {
        pst_sess->u64_diag_push_max_us = u64_dt;
    }

    if (GST_FLOW_OK != e_ret)
    {
        return FEED_PUSH_ABORT;
    }

    pst_sess->u64_frames_pushed++;

    return FEED_PUSH_OK;
}

/* ==================== ⑥ 周期诊断输出（10 秒一次） ==================== */

/**
 * @brief 每 10 秒输出一组诊断日志（latency / pacer / frame / GCC / OWD）
 *
 * @param pst_sess   会话
 * @param pst_bridge 桥
 *
 * @note ★ 为什么是 10 秒而不是 2 秒：
 *   这些量是**排查工具**不是运行指标 —— 稳态下它们不变，
 *   2 秒一组会把日志刷满（每分钟几十行），反而淹没真正异常的行。
 *   ⚠️ 但**不能删** —— 下次再怀疑延迟时，看这几行就知道卡在哪一段。
 *
 * @note 本函数由 `wrtc_video_feed_thread()` 内联展开而来（2026-11-18 重构），
 *       **逻辑与原来逐字一致**，只是搬到了一个独立函数里。
 */
static void feed_dump_diag(wrtc_session_t *pst_sess,
                           wrtc_bridge_t  *pst_bridge)
{
    uint64_t u64_now = wrtc_now_ms();
    guint64  u64_level;
    uint64_t u64_level_kb;

    /* ---- 节流：每 10 秒一次 ---- */
    if ((0u != pst_sess->u64_diag_last_log_ms) &&
        ((u64_now - pst_sess->u64_diag_last_log_ms) < FEED_DIAG_PERIOD_MS))
    {
        return;
    }

    u64_level    = gst_app_src_get_current_level_bytes(
                       GST_APP_SRC(pst_sess->pst_appsrc));
    u64_level_kb = (uint64_t)(u64_level / 1024u);

    if (u64_level_kb > pst_sess->u64_diag_level_max_kb)
    {
        pst_sess->u64_diag_level_max_kb = u64_level_kb;
    }

    /* ============================================================
     * ① 延迟分段（latency）+ 对端活性
     *
     * ★ 三个数一起看才能定位：
     *      age 大 + push 快 + level 小 ⇒ 延迟在【我们的流队列】里
     *      age 小 + push 慢 + level 大 ⇒ 延迟在【appsrc 队列】里
     *      三个都小（且 lag≈0）        ⇒ 延迟在下游（网络/浏览器）
     *      lag 恒为正的大数            ⇒ 在按时钟 pace，积压=延迟
     *      lag 为负数                  ⇒ 不 pace，延迟在更下游
     * ============================================================ */
    {
        const wrtc_peer_slot_t *pst_ps =
            &pst_bridge->ast_peer[pst_sess->u32_peer_slot];
        int32_t i32_alive = wrtc_stats_peer_is_alive(pst_sess, u64_now);

        CAM_LOG_NOTICE("[wrtc] session %u latency: frame_age=%ums"
                " (peak %ums) | push=%lluus | appsrc_backlog=%lluKB"
                " (peak %lluKB) | * rtp_lag=%lldms (min %lld) |"
                " pushed %llu frames",
                (unsigned)pst_sess->u32_id,
                (unsigned)pst_sess->u64_diag_age_last_ms,
                (unsigned)pst_sess->u64_diag_age_max_ms,
                (unsigned long long)pst_sess->u64_diag_push_max_us,
                (unsigned long long)u64_level_kb,
                (unsigned long long)pst_sess->u64_diag_level_max_kb,
                (long long)pst_sess->s64_diag_rtp_lag_ms,
                (long long)pst_sess->s64_diag_rtp_lag_min,
                (unsigned long long)pst_sess->u64_frames_pushed);

        /* ★★ 对端活性观测（问题 #25）
         *  判读要点：
         *    seq 每秒涨 ~30（30fps 序号）且持续增大 = 正常；
         *    seq / pushed 双双冻结 = **对端已走**（僵尸）；
         *    have_rb=0 且 valid=0 = 字段名不匹配或未填充
         *    （此时绝不能判死！）*/
        CAM_LOG("[wrtc] session %u peer liveness: %s |"
                " seq=%llu pushed=%llu have_rb=%d valid=%d |"
                " lost=%lld |"
                " silent=%llums | req=%llu rsp=%llu bad=%llu",
                (unsigned)pst_sess->u32_id,
                (0 != i32_alive) ? "alive" : "* probably gone",
                (unsigned long long)pst_ps->u64_seq,
                (unsigned long long)pst_ps->u64_pushed,
                (int)pst_ps->s32_have_rb,
                (int)pst_ps->s32_valid,
                /* ★ 对端报的累计丢包（负值 = 重复包过多）。
                 *  -1 = 这版 GStreamer 没填该字段。*/
                (0 != pst_ps->s32_lost_valid)
                    ? (long long)pst_ps->s64_lost : -1LL,
                (0u != pst_ps->u64_seen_ms)
                    ? (unsigned long long)(u64_now - pst_ps->u64_seen_ms) : 0u,
                (unsigned long long)pst_ps->u64_req_cnt,
                (unsigned long long)pst_ps->u64_rsp_cnt,
                (unsigned long long)pst_ps->u64_bad_cnt);
    }

    /* ============================================================
     * ② pacer 整形可观测性
     *
     * @par 为什么必须有这一组
     * pacing 的失败模式是**静默的**：sleep 恒为 0，
     * 日志里看不出异常，但整形根本没发生。
     *
     * @par 怎么判读
     *   `avg` ≈ `1200*8*1e6/bps`  ⇒ ✅ 整形生效
     *   `avg` ≈ 0                 ⇒ ❌ 未启用或算法失效
     *   `over` 在涨               ⇒ ⚠️ 供给快于目标码率
     *
     * ⚠️ 只在真正启用 pacing 时打印（未启用时一行都不多）。
     *
     * ⚠️⚠️ 已知性能债（2026-11-18 评估时发现，本次重构**未改**）：
     *   下面一次 `g_object_get()` 取 27 个属性，而 `wrtc_pacer.c` 的
     *   getter 对**每个属性各自加锁一次**（`gst_wrtc_pacer_get_property`），
     *   也就是每 10 秒抢 pacer 的锁 27 次 —— 而 pacer 的 task 线程
     *   正在同一把锁里跑 DrainQueue + gst_pad_push。
     *   ⇒ 正确做法是给 pacer 加一个"一次性返回全部统计"的结构体 getter
     *     （符合编码规范 §五"由上层按需读取，如 frame_pool_get_stats"）。
     *   ⇒ 实际影响很小（10 秒一次，每次 <100us），但方向是错的。
     * ============================================================ */
    if (0u != pst_sess->u32_pace_bps)
    {
        uint64_t u64_avg_us = 0u;
        uint64_t u64_avg_sz = 0u;

        /* ★★ 元素模式：直接读 `wrtcpacer` 的只读统计属性。
         *   之前这里读的是 `st_pace`（pad probe 方案的结构），
         *   但 `b_use_pacer=1` 时 probe 不睡 ⇒ `st_pace` 永远是 0
         *   ⇒ 日志恒显示 `pkts=0 NOT-EFFECTIVE`，
         *   把「看不见」误当成「没生效」。 */
        if ((0 != pst_sess->b_use_pacer) && (NULL != pst_sess->pst_pacer))
        {
            guint64 u64_in              = 0u;
            guint64 u64_out             = 0u;
            guint64 u64_ticks           = 0u;
            guint64 u64_qb              = 0u;
            guint64 u64_qbmax           = 0u;
            guint64 u64_burstmax        = 0u;
            guint64 u64_debt            = 0u;
            guint64 u64_boost           = 0u;
            guint   u32_adj             = 0u;
            guint   u32_exp_ms          = 0u;
            guint64 u64_f_rounds        = 0u;
            guint64 u64_f_span_us       = 0u;
            guint   u32_f_bytes         = 0u;
            guint   u32_f_pkts          = 0u;
            guint64 u64_f_cnt           = 0u;
            guint64 u64_fl_rounds       = 0u;
            guint64 u64_fl_span_us      = 0u;
            guint   u32_fl_bytes        = 0u;
            guint   u32_fl_pkts         = 0u;
            guint64 u64_big_rounds      = 0u;
            guint64 u64_big_span_us     = 0u;
            guint64 u64_big_gap_us      = 0u;
            guint   u32_big_bytes       = 0u;
            guint64 u64_big_rounds_max  = 0u;
            guint64 u64_big_span_max_us = 0u;
            guint64 u64_big_gap_max_us  = 0u;
            guint64 u64_big_cnt         = 0u;

            g_object_get(pst_sess->pst_pacer,
                         "packets-in", &u64_in,
                         "packets-out", &u64_out,
                         "ticks", &u64_ticks,
                         "queue-bytes", &u64_qb,
                         "queue-bytes-max", &u64_qbmax,
                         "burst-bytes-max", &u64_burstmax,
                         "media-debt", &u64_debt,
                         "adjusted-rate", &u32_adj,
                         "expected-queue-ms", &u32_exp_ms,
                         "drain-boosts", &u64_boost,
                         "frame-rounds-max", &u64_f_rounds,
                         "frame-span-max-us", &u64_f_span_us,
                         "frame-bytes-max", &u32_f_bytes,
                         "frame-pkts-max", &u32_f_pkts,
                         "frame-cnt", &u64_f_cnt,
                         "frame-rounds-last", &u64_fl_rounds,
                         "frame-span-last-us", &u64_fl_span_us,
                         "frame-bytes-last", &u32_fl_bytes,
                         "frame-pkts-last", &u32_fl_pkts,
                         "big-rounds-last", &u64_big_rounds,
                         "big-span-last-us", &u64_big_span_us,
                         "big-gap-last-us", &u64_big_gap_us,
                         "big-bytes-last", &u32_big_bytes,
                         "big-rounds-max", &u64_big_rounds_max,
                         "big-span-max-us", &u64_big_span_max_us,
                         "big-gap-max-us", &u64_big_gap_max_us,
                         "big-cnt", &u64_big_cnt,
                         NULL);

            /* ★ 判读（对照 libwebrtc PacingController）：
             *   burst_peak ≈ burst_ms × rate     ⇒ 整形正常
             *   burst_peak ≈ 一整帧              ⇒ 突发失控
             *   debt           ∈ [0, rate×500ms] ⇒ 模型健康
             *   adj_rate > target                ⇒ 触发了 drain_large_queues
             *   exp_ms 是队列排空预计时间，应 < queue-time-limit */
            CAM_LOG("[wrtc] session %u PACER: in=%llu out=%llu"
                    " ticks=%llu | queue=%lluB (peak %lluB)"
                    " burst_peak=%lluB | debt=%lluB"
                    " rate=%u/%ubps exp_queue=%ums boosts=%llu",
                    (unsigned)pst_sess->u32_id,
                    (unsigned long long)u64_in,
                    (unsigned long long)u64_out,
                    (unsigned long long)u64_ticks,
                    (unsigned long long)u64_qb,
                    (unsigned long long)u64_qbmax,
                    (unsigned long long)u64_burstmax,
                    (unsigned long long)u64_debt,
                    (unsigned)u32_adj,
                    (unsigned)pst_sess->u32_pace_bps,
                    (unsigned)u32_exp_ms,
                    (unsigned long long)u64_boost);

            /* ---------------- 帧级实测：一帧被拆成几批发、总共多久 ----------------
             *
             * @code
             *   rounds  一帧跨了几个发送批次（>1 = 被 burst 上限切开）
             *   span    从首包 push 到末包 push 的跨度（us）
             *   bytes   该帧 RTP 总字节（含每包 ~50B 开销）
             * @endcode
             *
             * @par 判据（30fps ⇒ 帧间隔 33333us）
             * @code
             *   rounds=1, span<2000us     ⇒ 一次发完，健康 ✓
             *   rounds=2, span≈15000us    ⇒ 被 kMaxBurstSize 切开
             *   span > 33333us            ⇒ 必然导致接收端丢帧
             * @endcode
             *
             * ★ 只在真有过帧时才打印，避免无会话时刷屏。*/
            if (0u != u64_f_cnt)
            {
                CAM_LOG("[wrtc] session %u FRAME: n=%llu"
                        " | LAST %uB/%u pkts => rounds=%llu"
                        " span=%.2fms | MAX %uB/%u pkts"
                        " => rounds=%llu span=%.2fms",
                        (unsigned)pst_sess->u32_id,
                        (unsigned long long)u64_f_cnt,
                        (unsigned)u32_fl_bytes,
                        (unsigned)u32_fl_pkts,
                        (unsigned long long)u64_fl_rounds,
                        (double)u64_fl_span_us / 1000.0,
                        (unsigned)u32_f_bytes,
                        (unsigned)u32_f_pkts,
                        (unsigned long long)u64_f_rounds,
                        (double)u64_f_span_us / 1000.0);
            }

            /* ---------------- I 帧（大帧）专项：分几批发、共用多久 ----------------
             *
             * @par 为什么必须单独一行
             * 30fps 下每秒 1 个 I 帧 + 29 个 P 帧。上一行的「LAST」有 97%
             * 概率抓到 P 帧（`rounds=1 span=0.4ms`），看起来一切正常；
             * 而真正卡住的是那个 148KB 的 I 帧。
             *
             * @par 判据（一帧间隔 = 33.3ms @30fps）
             * @code
             *   span < 33ms   ⇒ 能在一帧内发完，健康
             *   span > 100ms  ⇒ 超出常见 jitter buffer，必然丢帧
             * @endcode
             *
             * @par 与 pacer 参数的关系
             * @code
             *   每批字节 = min(40ms, 63KB/rate) × rate/8
             *            = min(40ms×rate, 63KB)
             *   批数     = S_frame / 每批字节
             *   跨度     = S_frame × 8 / rate      ← 批间隔恰好约掉
             * @endcode
             * ★ 注意 `63KB` 只在 `rate ≥ 12.6Mbps` 时才成为约束，
             *   低于此值时**40ms 窗口**才是真正的限制（也就决定了 gap_max）。
             *
             * ⚠️ 原注释里的实测数据表（理论 vs 实测，S_I ≈ 105KB）已移出
             *    代码 —— 那是 2026-11 的参数快照，留下来必然过期。
             *    结论保留在上面：span = S_I × 8 / rate，只与 rate 有关。
             */
            if (0u != u64_big_cnt)
            {
                CAM_LOG("[wrtc] session %u IFRAME: n=%llu"
                        " | LAST %uB => rounds=%llu"
                        " span=%.2fms gap_max=%.2fms"
                        " | MAX rounds=%llu span=%.2fms"
                        " gap=%.2fms | rate=%ubps => batch=%uB",
                        (unsigned)pst_sess->u32_id,
                        (unsigned long long)u64_big_cnt,
                        (unsigned)u32_big_bytes,
                        (unsigned long long)u64_big_rounds,
                        (double)u64_big_span_us / 1000.0,
                        (double)u64_big_gap_us / 1000.0,
                        (unsigned long long)u64_big_rounds_max,
                        (double)u64_big_span_max_us / 1000.0,
                        (double)u64_big_gap_max_us / 1000.0,
                        (unsigned)pst_sess->u32_pace_bps,
                        (unsigned)((0u == pst_sess->u32_pace_bps)
                            ? 0u
                            : (((pst_sess->u32_pace_bps / 8000u) * 40u > 63000u)
                               ? 63000u
                               : ((pst_sess->u32_pace_bps / 8000u) * 40u))));
            }
        }

        if (0u != pst_sess->st_pace.u64_pkts)
        {
            u64_avg_us = pst_sess->st_pace.u64_sleep_total_us /
                         pst_sess->st_pace.u64_pkts;
            u64_avg_sz = pst_sess->u64_pace_bytes /
                         pst_sess->st_pace.u64_pkts;
        }

        /* ★ `avg_wait` 对不对，取决于包大小：
         *     期望 avg_wait = avg_pkt * 8 / bps
         *   两个一起打才知道整形是否真的有量级。*/
        CAM_LOG("[wrtc] session %u pacing: target=%ubps |"
                " pkts=%llu avg_pkt=%lluB avg_wait=%lluus"
                " (expect %lluus) %s |"
                " max_wait=%lluus overload=%llu |"
                " probe_raw=%llu probe_ok=%llu rtp_lag=%lldms",
                (unsigned)pst_sess->u32_id,
                (unsigned)pst_sess->u32_pace_bps,
                (unsigned long long)pst_sess->st_pace.u64_pkts,
                (unsigned long long)u64_avg_sz,
                (unsigned long long)u64_avg_us,
                /* 由平均包大小反推的期望等待时长 */
                (unsigned long long)((u64_avg_sz * 8u * 1000000u) /
                                     (uint64_t)pst_sess->u32_pace_bps),
                (0u == u64_avg_us) ? "* NOT-EFFECTIVE (avg_wait=0)" : "",
                (unsigned long long)pst_sess->st_pace.u64_sleep_max_us,
                (unsigned long long)pst_sess->st_pace.u64_overload_cnt,
                (unsigned long long)pst_sess->u64_diag_probe_raw,
                (unsigned long long)pst_sess->u64_diag_rtp_count,
                (long long)pst_sess->s64_diag_rtp_lag_ms);
    }

    /* ============================================================
     * ③ GCC 拥塞控制诊断（仅 `WRTC_CC=1` 时输出）
     *
     * @par 这一组要回答的问题
     * 「估计值到底在动吗？它根据什么在动？」
     * 只看 `CC -> N bps` 那行不够 —— 它只在**变化超过 10%** 时才打，
     * 稳定时完全静默。10 秒一次的这组能看到连续趋势。
     *
     * @par 四个量一起看才有意义
     *   est      —— 控制律输出（要喂给编码器的值）
     *   eff      —— 对端**实测**收到多少（GCC 里最硬的观测量）
     *   usage    —— Normal/Over/Under（延迟控制器状态）
     *   th       —— 自适应阈值（越窄说明网络越稳定）
     *
     * ★ `est` 远大于 `eff` 是正常的（编码器还在按原码率产，
     *   eff 反映的是真实吞吐）。若 `est` 长期 < `eff`，
     *   说明编码器没接受回调（看有没有 "no encoder callback" 日志）。
     * ============================================================ */
    if ((0 != pst_sess->b_cc_enabled) && (0u != pst_sess->st_gcc.u64_feedbacks))
    {
        static const char *apsz_usage[] = {"Normal", "Over", "Under"};
        int32_t s32_usage = (int32_t)wrtc_gcc_get_usage(&pst_sess->st_gcc);

        CAM_LOG("[wrtc] session %u CC: est=%ubps eff=%ubps"
                " usage=%s th=%.1fms | events=%llu pkts=%llu"
                " changes=%llu applied=%ubps%s",
                (unsigned)pst_sess->u32_id,
                (unsigned)pst_sess->u32_gcc_bps,
                (unsigned)wrtc_gcc_get_effective_bitrate(&pst_sess->st_gcc),
                ((s32_usage >= 0) && (s32_usage <= 2))
                    ? apsz_usage[s32_usage] : "?",
                wrtc_gcc_get_threshold_ms(&pst_sess->st_gcc),
                (unsigned long long)pst_sess->st_gcc.u64_feedbacks,
                (unsigned long long)pst_sess->st_gcc.u64_packets,
                (unsigned long long)pst_sess->st_gcc.u64_bitrate_changes,
                (unsigned)pst_sess->u32_gcc_applied_bps,
                (0u == pst_sess->u32_gcc_applied_bps)
                    ? " (NOT applied - no encoder callback)" : "");

        /* ★★ 第二行：解释「为什么降/为什么不降」
         *
         * @par 四个量的关系
         *   est   × min(num_deltas,60) ≈ amplified
         *   amplified > threshold  ⇒ Over ⇒ 降码率
         * 所以只要看 amplified 与 threshold 的差距就知道
         * 延迟检测器有没有在工作。
         *
         * @par 三种典型形态
         * ① amplified ≈ threshold（差 10% 内）
         *    ⇒ 检测器**健康**，只是在阈值边缘震荡
         * ② amplified << threshold（差好几倍）
         *    ⇒ 延迟**根本不敏感**：要么估计太小，
         *      要么阈值被噪声抬高了
         * ③ over=0（一直没判过 Over）
         *    ⇒ 全靠丢包控制器在干活 ⇒ **会真的丢包**，
         *      表现为画面周期性花屏/卡顿
         *
         * ★ loss 是**未平滑**的瞬时值（见 wrtc_gcc.h 的说明），
         *   所以它会剧烈跳动，属正常。*/
        CAM_LOG("[wrtc] session %u CC-detail:"
                " est_us=%.1f amp_us=%.1f th_us=%.1f"
                " deltas=%lld loss=%.3f | over=%llu under=%llu",
                (unsigned)pst_sess->u32_id,
                wrtc_gcc_get_estimate_us(&pst_sess->st_gcc),
                wrtc_gcc_get_amplified_us(&pst_sess->st_gcc),
                wrtc_gcc_get_threshold_ms(&pst_sess->st_gcc) * 1000.0,
                (long long)wrtc_gcc_get_num_deltas(&pst_sess->st_gcc),
                wrtc_gcc_get_loss_ratio(&pst_sess->st_gcc),
                (unsigned long long)pst_sess->st_gcc.u64_over_cnt,
                (unsigned long long)pst_sess->st_gcc.u64_under_cnt);
    }

    /* ============================================================
     * ④ 到达侧实测（OWD / 到达间隔）—— 「包到底有没有晚到」
     *
     * @par 为什么必须单独一组，而不能只看 CC 的 est_us
     * `est_us` 是**卡尔曼滤波后**的标量，它把长尾振荡抹平了：
     * 一次 97ms 的到达尖峰可能被滤成 +10ms，而恰恰是那一次尖峰
     * 让接收端 jitter buffer 丢了帧。要看真相必须看**原始统计**
     * （min/max/空档次数），不能用滤波结果代替。
     *
     * @par 逐项怎么读
     * @code
     *   drift = (owd_max - owd_min)      ← 排队幅度，时钟偏差已抵消
     *   arr   = 相邻到达间隔最大值        ← > 100ms 直接对应丢帧
     *   dep   = 相邻发送间隔最大值        ← 对照项（pacer 侧）
     *   grad  = 延迟梯度 min/max          ← d(i) 的原始极值
     *   stall = 到达空档 >100ms 的次数    ← 与 arr 呼应
     * @endcode
     *
     * @par 判读（本项目实测基准）
     * @code
     *   drift < 10ms 且 arr < 60ms   ⇒ 链路干净，「晚到」假设不成立
     *                                      ⇒ 丢帧原因在别处（解码/渲染）
     *   drift > 50ms 或 arr > 100ms  ⇒ 确有排队/长尾
     *                                      ⇒ pacing 或链路 bufferbloat
     * @endcode
     *
     * ⚠️ 统计窗口 = 两个日志点之间（打印后清零）。
     *    清零与探针线程之间没有锁 —— 最坏情况丢一两个样本，
     *    对诊断结论无影响，加锁反而会拖慢 streaming 线程。
     * ============================================================ */
    if ((0u != pst_sess->u64_owd_n) || (0u != pst_sess->u64_arr_stall_cnt))
    {
        int64_t s64_drift = pst_sess->s64_owd_max_ns - pst_sess->s64_owd_min_ns;

        /* ★★ owd 的**绝对值必须减去首样本**才能打印。
         *
         * @par 为什么
         * 原始输出曾出现 `min 1078093402.0 max 1078093427.9` ——
         * 10 亿毫秒 ≈ 12.5 天。这不是 bug，而是
         * `remote-ts`（浏览器单调钟）与 `local-ts`（板子单调钟）
         * **基准完全不同**导致的恒定偏移。原始值一点信息量都没有。
         *
         * 只有**差值**有意义：
         *   `cur - first`  ⇒ 这一窗口内 owd 漂了多少（正=在变慢）
         *   `max - min`    ⇒ 排队幅度（drift）
         * 两者都不含基准偏移，可以直接读毫秒数。*/
        CAM_LOG("[wrtc] session %u OWD: n=%llu drift=%.1fms"
                " (now %+.1fms vs win-start) |"
                " arr_gap_max=%.1fms dep_gap_max=%.1fms |"
                " grad min=%.1f max=%.1f | stalls=%llu |"
                " frame_max=%uB (%u pkts @1320B, all-time %uB)",
                (unsigned)pst_sess->u32_id,
                (unsigned long long)pst_sess->u64_owd_n,
                (double)s64_drift / 1000000.0,
                (double)(pst_sess->s64_owd_cur_ns - pst_sess->s64_owd_first_ns)
                    / 1000000.0,
                (double)pst_sess->s64_arr_gap_max_ns / 1000000.0,
                (double)pst_sess->s64_dep_gap_max_ns / 1000000.0,
                (double)pst_sess->s64_grad_min_ns / 1000000.0,
                (double)pst_sess->s64_grad_max_ns / 1000000.0,
                (unsigned long long)pst_sess->u64_arr_stall_cnt,
                (unsigned)pst_sess->u32_diag_frame_max,
                (unsigned)((pst_sess->u32_diag_frame_max + 1319u) / 1320u),
                (unsigned)pst_sess->u32_diag_frame_all_max);

        /* 窗口重置：min/max 无法用差值，只能清零重来 */
        pst_sess->u64_owd_win_n      = pst_sess->u64_owd_n;
        pst_sess->u64_owd_n          = 0u;
        pst_sess->s64_owd_first_ns   = 0;
        pst_sess->s64_owd_min_ns     = 0;
        pst_sess->s64_owd_max_ns     = 0;
        pst_sess->s64_arr_gap_max_ns = 0;
        pst_sess->s64_dep_gap_max_ns = 0;
        pst_sess->s64_grad_max_ns    = 0;
        pst_sess->s64_grad_min_ns    = 0;
        pst_sess->u64_arr_stall_cnt  = 0u;
        pst_sess->u32_diag_frame_max = 0u;
    }

    pst_sess->u64_diag_last_log_ms = u64_now;
}

/* ============================ 喂帧线程 ============================ */

/**
 * @brief 视频喂帧线程主循环
 *
 * @param p_arg `wrtc_session_t *`
 * @return 恒返回 NULL
 *
 * @par 循环体只做 5 件事（其余细节都在子函数里）
 *   ① 对端活性轮询（即使没帧也要跑）
 *   ② 响应 PLI/FIR
 *   ③ 取帧（200ms 超时，让循环能检查退出标志）
 *   ④ 建 buffer + push
 *   ⑤ 推进序号 + 释放帧
 *
 * @warning 走出 ④ 后**无论结果如何**都必须 ⑤：
 *          跳过一帧不等于可以停住，否则下一帧永远取不到。
 */
void *wrtc_video_feed_thread(void *p_arg)
{
    wrtc_session_t *pst_sess   = (wrtc_session_t *)p_arg;
    wrtc_bridge_t  *pst_bridge = (wrtc_bridge_t *)pst_sess->p_bridge;
    uint32_t        u32_fps    = pst_bridge->st_cfg.u32_fps;

    if (0u == u32_fps)
    {
        u32_fps = 30u;
    }

    CAM_LOG("[wrtc] session %u feed thread started", (unsigned)pst_sess->u32_id);

    feed_align_first_frame(pst_sess, pst_bridge);

    while (0 != pst_sess->s32_feed_run)
    {
        stream_frame_t *pst_frame;
        int32_t         s32_push;

        /* ★★ 对端活性轮询（问题 #25）—— 放在循环**开头**：
         *   即使视频队列空着（下面 stream_queue_get 返回 NULL）
         *   也要继续跑，否则"对端走了"期间反而停止检测。
         *   ⚠️ 内部有节流，实际每 WRTC_PEER_POLL_MS 才真发一次请求。*/
        wrtc_stats_poll(pst_sess);

        feed_handle_keyframe_req(pst_sess, pst_bridge);

        /* ★ 用自己的序列号 —— stream_queue 是"广播语义 + 各自进度"，
         *   与 RTSP 消费者互不干扰（见 stream_queue.h 的说明）。*/
        pst_frame = stream_queue_get(pst_bridge->st_cfg.pst_stream_queue,
                                     pst_sess->u64_seq, FEED_QUEUE_WAIT_MS);
        if (NULL == pst_frame)
        {
            continue;       /* 超时无帧是正常路径，不打日志（编码规范 §五）*/
        }

        feed_track_frame_age(pst_sess, pst_frame);
        feed_set_pts_base(pst_sess, pst_frame);

        s32_push = feed_build_and_push(pst_sess, pst_frame, u32_fps);

        if (FEED_PUSH_ABORT == s32_push)
        {
            /* 管道正在拆 —— 先还帧再退出 */
            stream_queue_release(pst_bridge->st_cfg.pst_stream_queue, pst_frame);
            break;
        }

        if (FEED_PUSH_OK == s32_push)
        {
            feed_dump_diag(pst_sess, pst_bridge);
        }

        pst_sess->u64_seq = pst_frame->sequence + 1u;
        stream_queue_release(pst_bridge->st_cfg.pst_stream_queue, pst_frame);
    }

    CAM_LOG("[wrtc] session %u feed thread exited (%llu frames pushed)",
            (unsigned)pst_sess->u32_id,
            (unsigned long long)pst_sess->u64_frames_pushed);

    return NULL;
}
