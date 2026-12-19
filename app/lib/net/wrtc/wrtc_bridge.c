/**
 * @file    wrtc_bridge.c
 * @brief   GStreamer webrtcbin 桥接（实现）
 * @author  oysh
 * @date    2026-10-09
 *
 * 设计决策与理由见 wrtc_bridge.h 的文件头说明。
 */

#define _GNU_SOURCE

#include "lib/net/wrtc/wrtc_bridge.h"
#include "lib/net/http/http_server.h"
#include "lib/net/http/http_tls.h"
#include "lib/net/wrtc/wrtc_sdp.h"
#include "lib/net/wrtc/wrtc_json.h"
#include "lib/log/cam_log.h"

/* ★★ 必须定义 GST_USE_UNSTABLE_API 才能用 webrtc 库。
 *
 *  ⚠️ gst/webrtc/webrtc_fwd.h 里有两条：
 *        #warning "The WebRTC library from gst-plugins-bad is unstable API..."
 *        #warning "You can define GST_USE_UNSTABLE_API to avoid this warning."
 *     而本项目用 `-Werror` ⇒ **警告直接变成编译错误**。
 *     定义这个宏后，头文件就不会再发警告。
 *
 *  ★ 好消息：`webrtcbin` 元素本身（运行时）是稳定的 ——
 *    这个警告只针对 **C 库 API**（GstWebRTCICE / Transceiver 等）。
 *    而我们的实现本来就用 GObject 信号而不是 C API（见头文件说明），
 *    所以依赖面很小。*/
#define GST_USE_UNSTABLE_API

#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include <gst/app/gstappsink.h>
#include <gst/sdp/sdp.h>
#include <gst/rtp/gstrtpbuffer.h>
#include <gst/webrtc/webrtc.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ================================================================
 * 类型与常量已外移到 wrtc_internal.h
 *
 * ★ 为什么搬：本文件一度 3880 行，前 420 行全是“模块有哪些状态”，
 *   后 3460 行才是“怎么做事”。而每个要拆出去的子模块
 *   （session / video / audio / stats / routes）都需要看到
 *   wrtc_session_t 的字段 —— 不先把类型外移，就一步也拆不动。
 *
 * ⚠️ 本文件从这里开始只剩**实现**。若在下面找不到某个类型，
 *   去 wrtc_internal.h。
 * ================================================================ */
#include "lib/net/wrtc/wrtc_internal.h"
#include "lib/net/wrtc/wrtc_util.h"
#include "lib/net/wrtc/wrtc_ice.h"


/* ============================ 小工具 ============================
 *
 * ★ 已迁到 lib/net/wrtc/wrtc_util.c（有单测）。
 *
 * 搬迁理由：now_ms / wait_* 是**每个子模块都要用**的
 *   （stats 算静默时长、session 算存活、video 算 RTP lag、
 *     routes 等 create-answer、audio 做日志节流）。
 *   它们原本是 static，拆分前必须先非 static 化并集中一处，
 *   否则每个子模块都要复制一份然后各自漂移。
 *
 * ★★ 搬迁时修掉了一个灾难性 bug（详见 wrtc_util.c 的说明）：
 *   原 wrtc_wait_finish() 把「开机以来的毫秒数」当成相对时长
 *   加到当前墙钟上 ⇒ 3 秒超时在开机 2 小时的板子上变成"等 2 小时"。
 *   而那正是注释里声称要防的「永久占住 HTTP 连接线程」。
 *   现在有单测守着（test_wrtc_util.c 用例 [②]）。
 */

/* ============================ GStreamer 回调 ============================ */

/** 通用 promise 回调：只唤醒等待者 */
void wrtc_gst_promise_done_cb(GstPromise *pst_promise, gpointer p_user)
{
    wrtc_wait_t *pst_wait = (wrtc_wait_t *)p_user;

    (void)pst_promise;

    wrtc_wait_signal(pst_wait);

    return;
}

/** create-answer 的回调：从 reply 里取出 answer description */
void wrtc_gst_answer_created_cb(GstPromise *pst_promise, gpointer p_user)
{
    wrtc_answer_ctx_t  *pst_ctx   = (wrtc_answer_ctx_t *)p_user;
    const GstStructure *pst_reply = gst_promise_get_reply(pst_promise);

    if (NULL != pst_reply)
    {
        (void)gst_structure_get(pst_reply, "answer",
                                GST_TYPE_WEBRTC_SESSION_DESCRIPTION,
                                &pst_ctx->pst_answer, NULL);
    }

    wrtc_wait_signal(&pst_ctx->st_wait);

    return;
}

/** notify::ice-gathering-state —— 收集完成时唤醒等待者 */
void wrtc_gst_ice_gathering_cb(GObject *pst_obj, GParamSpec *pst_spec,
                                    gpointer p_user)
{
    wrtc_session_t             *pst_sess = (wrtc_session_t *)p_user;
    GstWebRTCICEGatheringState  e_state  = GST_WEBRTC_ICE_GATHERING_STATE_NEW;

    (void)pst_spec;

    g_object_get(pst_obj, "ice-gathering-state", &e_state, NULL);

    (void)pthread_mutex_lock(&pst_sess->st_lock);
    pst_sess->s32_ice_state = (int32_t)e_state;
    if (WRTC_ICE_GATHERING_COMPLETE == (int32_t)e_state)
    {
        pst_sess->s32_gather_done = 1;
        (void)pthread_cond_broadcast(&pst_sess->st_cond);
    }
    (void)pthread_mutex_unlock(&pst_sess->st_lock);

    CAM_LOG("[wrtc] session %u ICE gathering state = %d",
            (unsigned)pst_sess->u32_id, (int)(int32_t)e_state);

    return;
}

/**
 * @brief   on-ice-candidate
 * @note    ★ 非 trickle 模式下 candidate 已在 SDP 里 ⇒ 这里只统计。
 *          ⚠️ 但**必须连着**这个信号：否则 webrtcbin 可能认为
 *             没人关心 candidate 而优化掉（行为依版本而异）。
 */
void wrtc_gst_ice_candidate_cb(GstElement *pst_webrtc, guint u32_mline,
                             gchar *psz_cand, gpointer p_user)
{
    wrtc_session_t *pst_sess = (wrtc_session_t *)p_user;

    (void)pst_webrtc;

    pst_sess->u64_ice_candidates++;

    /* ★ 只打前 2 条：candidate 很长，全打会淹掉日志；
     *   而"有没有 candidate"这个信息前 2 条就够。*/
    if (pst_sess->u64_ice_candidates <= 2u)
    {
        CAM_LOG("[wrtc] session %u candidate[mline=%u]: %.70s",
                (unsigned)pst_sess->u32_id, (unsigned)u32_mline,
                (NULL != psz_cand) ? psz_cand : "(null)");
    }

    return;
}

void wrtc_gst_negotiation_needed_cb(GstElement *pst_webrtc, gpointer p_user)
{
    wrtc_session_t *pst_sess = (wrtc_session_t *)p_user;

    (void)pst_webrtc;

    /* ★ 应答方（我们）不主动 create-offer —— 记录一下即可。
     *   若这里被**频繁**触发，说明协商方向可能不对（值得查）。*/
    CAM_LOG("[wrtc] session %u: on-negotiation-needed (ignored as answerer)",
            (unsigned)pst_sess->u32_id);

    return;
}

/** 连接状态的人类可读名（日志用）*/
const char *wrtc_gst_conn_state_name(int32_t s32_state)
{
    switch (s32_state)
    {
        case GST_WEBRTC_PEER_CONNECTION_STATE_NEW:          return "NEW";
        case GST_WEBRTC_PEER_CONNECTION_STATE_CONNECTING:   return "CONNECTING";
        case GST_WEBRTC_PEER_CONNECTION_STATE_CONNECTED:    return "CONNECTED";
        case GST_WEBRTC_PEER_CONNECTION_STATE_DISCONNECTED: return "DISCONNECTED";
        case GST_WEBRTC_PEER_CONNECTION_STATE_FAILED:       return "FAILED";
        case GST_WEBRTC_PEER_CONNECTION_STATE_CLOSED:       return "CLOSED";
        default:                                            return "?";
    }
}

/**
 * @brief   notify::connection-state —— 记录会话的"死活"
 *
 * ★★ 为什么用 `connection-state` 而不是 `ice-connection-state`：
 *    webrtcbin 的 `connection-state` 是 `GstWebRTCPeerConnectionState`，
 *    由它内部的 `_collate_peer_connection_states()` 把
 *    **ICE 状态 + DTLS 状态**两个维度聚合成一个 —— 与浏览器的
 *    RTCPeerConnection.connectionState 语义一致。
 *    ICE 通了但 DTLS 没通（证书/指纹不匹配）时，
 *    ice-connection-state 已经是 CONNECTED，而 connection-state 仍是
 *    CONNECTING。我们的"对端还活着吗"判断要的是后者。
 *
 * ⚠️ 这个属性只在 GStreamer 的 webrtcbin 插件里（libgstwebrtc.so），
 *    头文件不列属性名 —— 靠 `strings libgstwebrtc.so | grep state` 确认过。
 *
 * ⚠️ 本回调跑在 **GMainLoop 线程**（见 loop_thread）里，只做无锁标量写。
 */
void wrtc_gst_conn_state_cb(GObject *pst_obj, GParamSpec *pst_spec,
                                 gpointer p_user)
{
    wrtc_session_t             *pst_sess = (wrtc_session_t *)p_user;
    GstWebRTCPeerConnectionState e_state = GST_WEBRTC_PEER_CONNECTION_STATE_NEW;

    (void)pst_spec;

    g_object_get(pst_obj, "connection-state", &e_state, NULL);

    pst_sess->s32_conn_state = (int32_t)e_state;

    /* ★ 每次进入 CONNECTED 都刷新 —— 既表示"曾经连上过"（非 0），
     *   也表示"最近一次活着"的时刻（供掉线容忍计时用）。
     *   重连会自然刷新，所以不需要额外的字段。*/
    if (GST_WEBRTC_PEER_CONNECTION_STATE_CONNECTED == e_state)
    {
        pst_sess->u64_conn_ok_ms = wrtc_now_ms();
    }

    CAM_LOG("[wrtc] session %u connection-state = %s (%d)",
            (unsigned)pst_sess->u32_id, wrtc_gst_conn_state_name((int32_t)e_state),
            (int)(int32_t)e_state);

    return;
}

/* ============================ 元素查找 ============================
 *
 * ★ 已删除 `wrtc_gst_find_element_by_prefix()`（待办 #30）。
 *
 * 它靠 `g_str_has_prefix(GST_ELEMENT_NAME(el), "webrtcbin")` 去管道里找元素
 * —— 因为创建时 name 传 NULL，GStreamer 会自动命名成 webrtcbin0 / rtph264pay0。
 *
 * 问题：**那是 GStreamer 的内部命名约定**。上游改名、或我们同时支持
 *   H.264/H.265（rtph264pay0 / rtph265pay0）时，前缀匹配就可能命中错的元素
 *   或直接返回 NULL —— 而症状只是 offer 报 500 + 日志 "element not found"，
 *   查不出是命名变了。
 *
 * 现在：`wrtc_session_new()` 创建元素时**直接把指针存进 wrtc_session_t**
 *   （`pst_pay_v` / `pst_webrtc`），调用方用结构体字段，零查找。
 *   名字仍然是 NULL（谁也不需要它），但**代码不再依赖它**。
 */


/**
 * @brief   RTP 出口探针 —— 判断 GStreamer 有没有按 PTS 时间轴 pace
 *
 * ★★ 它回答的问题（详见会话结构里 u64_diag_rtp_t0_us 的说明）：
 *      时间轴说“该什么时候发” vs “真的什么时候发”，差多少？
 *
 * ★ 挂在 `rtph264pay` 的 **src pad**（紧邻 webrtcbin 的入口）：
 *    · 挂在这里 = 已经出 RTP 包，包含 pay 的处理时间 ✓
 *    · 再往下就是 webrtcbin 内部（DTLS/SRTP/ICE），那里挂不上探针
 *
 * ⚠️ 本回调跑在 streaming 线程：只做算术，不分配、不加锁、不阻塞。
 */
GstPadProbeReturn wrtc_video_on_rtp_out_buffer(GstPad *pst_pad,
                                           GstPadProbeInfo *pst_info,
                                           gpointer p_user)
{
    wrtc_session_t *pst_sess = (wrtc_session_t *)p_user;
    GstBuffer      *pst_buf  = NULL;     /**< 代表性 buffer（诊断用，取第一个）*/
    GstBufferList  *pst_list = NULL;     /**< 非 NULL 表示这是一次批量推送 */
    uint32_t        u32_size = 0u;       /**< 本次推送的**总**字节数（整形用）*/
    uint64_t        u64_now;
    GstClockTime    u64_pts;

    (void)pst_pad;

    /* ★★ 原始计数必须在**任何 return 之前**自增。
     *   与 `u64_diag_rtp_count`（PTS 检查之后）对比，
     *   才能区分"探针没被调用"和"被调用但被 PTS 检查挡掉"。*/
    if (NULL != pst_sess)
    {
        pst_sess->u64_diag_probe_raw++;
    }

    if (NULL == pst_sess)
    {
        return GST_PAD_PROBE_OK;
    }

    /* ================================================================
     * ★★ 同时支持 GstBuffer 与 GstBufferList —— 这是定位"漏包"的关键
     *
     * @par 踩过的坑（2026-11-02）
     * 只挂 `GST_PAD_PROBE_TYPE_BUFFER` 时，探针在 10 秒里只被调用 **46 次**，
     * 平均包大小 191B，而同期 RTP seq 从 20062 直接跳到 20265
     * —— 中间 203 个包**确实发出去了，但探针没看到**。
     *
     * 根因：`rtph264pay` 在大帧时会用 `gst_pad_push_list()`
     * 一次推出整帧切好的多个 RTP 包（`GstBufferList`）。
     * 而 `GST_PAD_PROBE_TYPE_BUFFER` **不会**在 `push_list` 上触发，
     * 必须显式加 `GST_PAD_PROBE_TYPE_BUFFER_LIST`。
     *
     * @par 后果如果不修
     * pacing 只对"零散的小包"生效，占流量 99% 的批量推送完全不受控
     * ⇒ 整形等同于没做，`avg_wait` 与 `expect` 对不上
     *    （实测 65us vs 1273us）。
     * ================================================================ */
    if (0 != (GST_PAD_PROBE_INFO_TYPE(pst_info) & GST_PAD_PROBE_TYPE_BUFFER_LIST))
    {
        guint u32_i;
        guint u32_n;

        pst_list = GST_PAD_PROBE_INFO_BUFFER_LIST(pst_info);
        if (NULL == pst_list)
        {
            return GST_PAD_PROBE_OK;
        }

        u32_n = gst_buffer_list_length(pst_list);
        for (u32_i = 0u; u32_i < u32_n; u32_i++)
        {
            GstBuffer *pst_one = gst_buffer_list_get(pst_list, u32_i);

            if (NULL != pst_one)
            {
                u32_size += (uint32_t)gst_buffer_get_size(pst_one);
                if (NULL == pst_buf)
                {
                    pst_buf = pst_one;      /* 第一个用于诊断 */
                }
            }
        }
    }
    else
    {
        pst_buf = GST_PAD_PROBE_INFO_BUFFER(pst_info);
        if (NULL != pst_buf)
        {
            u32_size = (uint32_t)gst_buffer_get_size(pst_buf);
        }
    }

    if ((NULL == pst_buf) || (0u == u32_size))
    {
        return GST_PAD_PROBE_OK;
    }

    /* ================================================================
     * ★★ 帧大小统计：`u32_size` 就是**一次 push 的总字节数**
     *
     * @par 为什么它等于「帧大小」
     * `rtph264pay` 把一整帧切好的所有 RTP 包用 `gst_pad_push_list()`
     * 一次性推下去（本项目实测 `avg_pkt=7720B` 对应一帧）。
     * 所以这里的 `u32_size` 就是一个编码帧的 RTP 总字节数
     * （含每包 ~50B 的 RTP/SRTP/UDP/IP 开销）。
     *
     * @par 为什么必须区分「单帧大小」和「pacer 单批放行量」
     * pacer 单批最多 `kMaxBurstSize=63KB`。一帧超过 63KB 就会被切成
     * **多批**放行，批与批之间要等债务排空：
     * @code
     *   T_frame = (ceil(S_frame / 63KB) - 1) × S_burst / R_pace + 线速时间
     * @endcode
     * 这是判断「I 帧是否来得及在帧间隔内播完」的唯一依据。
     * ================================================================ */
    if (u32_size > pst_sess->u32_diag_frame_max)
    {
        pst_sess->u32_diag_frame_max = u32_size;
    }

    /* ⚠️ `all_max` 独立维护：窗口最大值每个日志周期清零，
     *    而 `all_max` 要留住整个会话的峰值 —— 两者不能共用一次比较。*/
    if (u32_size > pst_sess->u32_diag_frame_all_max)
    {
        pst_sess->u32_diag_frame_all_max = u32_size;
    }

    u64_pts = GST_BUFFER_PTS(pst_buf);
    if (!GST_CLOCK_TIME_IS_VALID(u64_pts))
    {
        return GST_PAD_PROBE_OK;
    }

    u64_now = wrtc_now_us();

    /* ★ 首个 buffer 通过时记基准时刻 —— 此时 PTS 也应该是 0
     *   （feed_thread 用首帧 pts_us 作基准），两者自然对齐。*/
    if (0u == pst_sess->u64_diag_rtp_t0_us)
    {
        pst_sess->u64_diag_rtp_t0_us = u64_now;
    }

    {
        int64_t s64_expect_ms = (int64_t)(u64_pts / 1000000u);
        int64_t s64_actual_ms = (int64_t)((u64_now -
                                           pst_sess->u64_diag_rtp_t0_us)
                                          / 1000u);
        int64_t s64_lag_ms    = s64_actual_ms - s64_expect_ms;

        pst_sess->s64_diag_rtp_lag_ms = s64_lag_ms;

        if (0u == pst_sess->u64_diag_rtp_count)
        {
            pst_sess->s64_diag_rtp_lag_min = s64_lag_ms;
        }
        else if (s64_lag_ms < pst_sess->s64_diag_rtp_lag_min)
        {
            pst_sess->s64_diag_rtp_lag_min = s64_lag_ms;
        }
    }

    pst_sess->u64_diag_rtp_count++;

    /* ★ 前 5 个包打完整信息（**仅 `WRTC_DUMP_RTP_OUT=1` 时**）。
     *
     * 用途：确认"探针到底看到了什么"—— pad 名、包大小、PT、seq。
     * 本项目靠它发现了两个真实问题：
     *   ① 只挂 `BUFFER` 探针会漏掉 `push_list()` 的整帧批量推送
     *      （seq 从 20062 跳到 20265，中间 203 个包看不到）
     *   ② 包大小 47~107 字节 ⇒ 确认那是零散小包而非视频主数据
     * ⚠️ 默认关闭：正常运行时这行没有价值，只会刷日志。*/
    if (pst_sess->u64_diag_rtp_count <= 5u)
    {
        static const char *psz_dump = NULL;
        static int32_t     s32_init = 0;

        if (0 == s32_init)
        {
            psz_dump = getenv("WRTC_DUMP_RTP_OUT");
            s32_init = 1;
        }

        if (NULL != psz_dump)
        {
            GstRTPBuffer st_dbg = GST_RTP_BUFFER_INIT;
            guint        u32_seq = 0u;
            guint        u32_pt  = 0u;

            if (gst_rtp_buffer_map(pst_buf, GST_MAP_READ, &st_dbg))
            {
                u32_seq = gst_rtp_buffer_get_seq(&st_dbg);
                u32_pt  = gst_rtp_buffer_get_payload_type(&st_dbg);
                gst_rtp_buffer_unmap(&st_dbg);
            }

            CAM_LOG("[rtp_out] pkt#%llu: pad=%s size=%u pt=%u seq=%u%s",
                    (unsigned long long)pst_sess->u64_diag_rtp_count,
                    GST_PAD_NAME(pst_pad), (unsigned)u32_size,
                    (unsigned)u32_pt, (unsigned)u32_seq,
                    (NULL != pst_list) ? " (buffer-list)" : "");
        }
    }

    /* ================================================================
     * ★★ 发送速率整形（pacing）
     *
     * @par 两条互斥的路径
     * | 条件 | 路径 | 说明 |
     * |---|---|---|
     * | `b_use_pacer=1` | **不做任何事** | 由 `wrtcpacer` 元素负责（正确实现）|
     * | `b_use_pacer=0` | 在这里睡 | 降级路径，**已知不正确**，仅保证能出画面 |
     *
     * @par 为什么必须互斥
     * 双重整形会让实际速率变成两者中更严的那个，且度量全乱
     * （`u64_pace_bytes` 统计的是一份，实际发的是另一份）。
     *
     * @par 降级路径为什么"已知不正确"（保留只为不把画面搞没）
     * `GstBufferList` 要么整批放行、要么整批扣下，**没有地方能
     * "先扣住一部分、只放一部分"** —— 而 pacing 的全部意义就在于此。
     * 实测（2026-11-02，`tbf` 3Mbit 排队型限速）：
     * @code
     *   pacing: avg_wait=1800us (expect 28742us)   ← 只摊开了 6%
     *   tbf:    overlimits 19058                    ← 几乎每包都触发限速
     *   rtp_lag=-777ms                              ← 恒定负值，从未真正排队
     * @endcode
     * 根因：帧间隔(33ms) > 单帧发送时长(28.7ms) ⇒ `next` 永远追不上 `now`
     * ⇒ 每帧 `sleep` 恒为 0。
     * ================================================================ */
    if ((0u != pst_sess->u32_pace_bps) && (0 == pst_sess->b_use_pacer))
    {
        wrtc_pace_plan_t st_plan;

        /* ★ 用 `u32_size`（buffer-list 时为**整批**总字节数）：
         *   list 里的包是同时到齐的，对整批规划一次 = 为这些字节
         *   预留对应时长，比逐个规划更贴合真实链路。*/
        wrtc_pace_plan(&pst_sess->st_pace, u64_now, u32_size, &st_plan);

        pst_sess->u64_pace_bytes += (uint64_t)u32_size;

        if (0u != st_plan.u32_sleep_us)
        {
            g_usleep((gulong)st_plan.u32_sleep_us);
        }
    }

    /* ================================================================
     * ★★ TWCC 出口包验证：包里到底有没有 transport-wide 序号？
     *
     * @par 要回答的问题
     * `gst-twcc-stats` 恒为 NULL 有两种完全不同的原因：
     *   (a) 包**没带** ext id —— 浏览器不会回 transport-cc
     *   (b) 包带了，但反馈没到 / 本地没记录
     * 只看 stats 分不出来；直接解包一看就清楚。
     *
     * @par 为什么不能只信「我们 set_id(3) 了」
     * 从 pay 到线上，包要经过：
     *   rtph264pay → capsfilter → clocksync → rtpulpfecenc → rtpredenc
     *   → rtpfunnel → rtpbin → dtlssrtpenc
     * 其中 `rtpredenc` 会**重建** RTP 头（只拷 seq/timestamp/ssrc/csrc，
     * 扩展自己另写）；`rtpfunnel` 更是**自己维护一份 TWCC 序号**并覆盖写入
     * （`gst_rtp_funnel_set_twcc_seqnum()`）。任何一层处理不当，
     * 出去的包就没有扩展 —— 而本地不会有任何报错。
     *
     * @par 为什么挂在 pay 的 src pad 就有意义
     * 这里已经是 RTP 包，且已经过 pay 的扩展写入。
     * 下游 `rtpredenc`/`rtpfunnel` 的改写看不到，所以本探针**只能证明
     * 「到这一层为止还在」**；若这里就没有，后面的排查不必做了。
     *
     * ⚠️ 只在 `WRTC_DUMP_RTP_EXT=1` 时探测，且最多 8 个包
     *    （探针跑在 streaming 线程，map/unmap 有成本）。*/
    if ((0u != pst_sess->u32_twcc_ext_id) &&
        (pst_sess->u64_diag_rtp_ext_probed < 8u))
    {
        static const char *psz_on = NULL;

        if (NULL == psz_on)
        {
            psz_on = getenv("WRTC_DUMP_RTP_EXT");
        }

        if (NULL != psz_on)
        {
            GstRTPBuffer st_rtp = GST_RTP_BUFFER_INIT;

            pst_sess->u64_diag_rtp_ext_probed++;

            if (gst_rtp_buffer_map(pst_buf, GST_MAP_READ, &st_rtp))
            {
                gpointer p_data  = NULL;
                guint    u32_esz = 0u;
                gboolean b_have;

                b_have = gst_rtp_buffer_get_extension_onebyte_header(
                             &st_rtp, (guint8)pst_sess->u32_twcc_ext_id, 0u,
                             &p_data, &u32_esz);
                if ((0 != b_have) && (u32_esz >= 2u))
                {
                    pst_sess->u64_diag_rtp_ext_found++;
                    CAM_LOG("[rtp_ext] pkt %llu: TWCC ext id %u PRESENT,"
                            " seq=%u (size %u)",
                            (unsigned long long)pst_sess->u64_diag_rtp_ext_probed,
                            (unsigned)pst_sess->u32_twcc_ext_id,
                            (unsigned)GST_READ_UINT16_BE(p_data),
                            (unsigned)u32_esz);
                }
                else
                {
                    CAM_LOG("[rtp_ext] pkt %llu: TWCC ext id %u ABSENT"
                            " (have=%d size=%u) -> browser will NOT send"
                            " transport-cc feedback",
                            (unsigned long long)pst_sess->u64_diag_rtp_ext_probed,
                            (unsigned)pst_sess->u32_twcc_ext_id,
                            (int)b_have, (unsigned)u32_esz);
                }

                gst_rtp_buffer_unmap(&st_rtp);
            }
            else
            {
                CAM_LOG("[rtp_ext] pkt %llu: cannot map RTP buffer",
                        (unsigned long long)pst_sess->u64_diag_rtp_ext_probed);
            }
        }
    }

    return GST_PAD_PROBE_OK;
}

/* ================================================================
 * ★★ 内部链路探针（仅诊断用，`WRTC_DUMP_RTP_EXT=1` 才挂）
 * ================================================================
 *
 * @par 为什么需要它
 * TWCC 的包要穿过 webrtcbin **内部**的一串元素才真正发出去：
 *
 * @code
 *   webrtcbin.sink_1 → clocksync → rtpulpfecenc → rtpredenc
 *                    → rtpfunnel → rtpbin.send_rtp_sink_0
 *                    → transport_send（DTLS/SRTP）→ ICE
 * @endcode
 *
 * 其中两个元素会**改写 RTP 头**（读源码确认）：
 *   · `rtpredenc`：`_alloc_red_packet_and_fill_headers()` 里明确写着
 *     `GST_FIXME_OBJECT ("Ignoring RTP extension")` —— 它重建头，
 *     只拷 seq/timestamp/ssrc/csrc
 *   · `rtpfunnel`：`gst_rtp_funnel_set_twcc_seqnum()` **自己**维护一份
 *     transport-wide 序号并覆盖写入
 *
 * 我们在 `rtph264pay` 的 src pad 上验证过扩展存在，但那是在**这串元素之前**。
 * 只要其中任何一环把扩展丢掉，对端就永远不会回 transport-cc，
 * 而本地**零报错** —— 症状恰好是 `gst-twcc-stats` 恒为 NULL。
 *
 * @par 为什么按 factory name 找元素（而不是 instance name）
 * 实例名是 GStreamer 自动编号（`rtpfunnel0`），我们控制不了；
 * factory name（`rtpfunnel` / `rtpredenc`）是元素类型的稳定标识。
 * ⇒ 这里遍历 webrtcbin 的**递归子元素**，按 factory name 匹配。
 *   这与被删掉的 `find_element_by_prefix()` 不同：那个依赖的是
 *   "自动编号后的实例名"，这个是 GObject 类型信息。
 *
 * @par 找 pad 的方式
 *   · `rtpfunnel`：src 是 **always pad**（静态）
 *   · `rtpredenc`：src 是 **always pad**（静态）
 * ⇒ 都用 `gst_element_get_static_pad(el, "src")`。
 *
 * ⚠️ 探针跑在 streaming 线程，只 map/unmap 做只读检查，且最多 8 个包。
 */

/** 探针在哪个元素上跑（用于日志区分层）*/
typedef struct
{
    wrtc_session_t *pst_sess;
    const char     *psz_stage;      /**< "rtpredenc.src" / "rtpfunnel.src" */
} wrtc_ext_stage_t;

/**
 * @brief 通用 TWCC 扩展探针（按 stage 打日志）
 *
 * ★ 复用 session 上的计数器会混淆两个 stage，所以这里用 static 计数
 *   —— 仅诊断用途，多会话场景下数字会串，但足以回答"这一层还带不带"。
 */
static GstPadProbeReturn wrtc_on_ext_stage_buffer(GstPad *pst_pad,
                                                  GstPadProbeInfo *pst_info,
                                                  gpointer p_user)
{
    wrtc_ext_stage_t *pst_stage = (wrtc_ext_stage_t *)p_user;
    GstBuffer         *pst_buf;
    GstRTPBuffer       st_rtp = GST_RTP_BUFFER_INIT;

    (void)pst_pad;

    if ((NULL == pst_stage) || (NULL == pst_stage->pst_sess))
    {
        return GST_PAD_PROBE_OK;
    }

    pst_buf = GST_PAD_PROBE_INFO_BUFFER(pst_info);
    if (NULL == pst_buf)
    {
        return GST_PAD_PROBE_OK;
    }

    if (pst_stage->pst_sess->u64_diag_rtp_ext_probed >= 8u)
    {
        return GST_PAD_PROBE_OK;
    }

    if (!gst_rtp_buffer_map(pst_buf, GST_MAP_READ, &st_rtp))
    {
        return GST_PAD_PROBE_OK;
    }

    {
        gpointer p_data  = NULL;
        guint    u32_size = 0u;
        gint     s32_media = 0;
        gboolean b_have;

        b_have = gst_rtp_buffer_get_extension_onebyte_header(
                     &st_rtp, (guint8)pst_stage->pst_sess->u32_twcc_ext_id, 0u,
                     &p_data, &u32_size);

        /* ★ 用 media(视频/音频) 区分，因为 funnel 上两路都会过 */
        s32_media = (gint)gst_rtp_buffer_get_payload_type(&st_rtp);

        CAM_LOG("[rtp_ext] %s: pt=%d TWCC %s (have=%d size=%u)",
                pst_stage->psz_stage, s32_media,
                ((0 != b_have) && (u32_size >= 2u)) ? "PRESENT" : "ABSENT",
                (int)b_have, (unsigned)u32_size);
    }

    gst_rtp_buffer_unmap(&st_rtp);

    return GST_PAD_PROBE_OK;
}

/* ==================================================================
 * ★★ GCC 拥塞控制：数据入口 + 输出落地
 * ================================================================== */

/**
 * @brief   从 `RTPTWCCPacket` 结构里取一个包
 *
 * 字段名来源（**不能猜**）：`rtpstats.c` 的
 * `rtp_twcc_stats_get_packets_structure()`：
 * @code
 *   "seqnum"       G_TYPE_UINT
 *   "local-ts"     G_TYPE_UINT64   我们的发出时刻（GstClockTime）
 *   "remote-ts"    G_TYPE_UINT64   对端到达时刻（GstClockTime）
 *   "payload-type" G_TYPE_UCHAR
 *   "size"         G_TYPE_UINT
 *   "lost"         G_TYPE_BOOLEAN
 * @endcode
 *
 * @return 1 = 解析成功；0 = 缺字段（上游 `Packet::from_structure()` 会
 *         **丢弃**这种包，本函数行为相同）
 */
static int32_t gcc_parse_one_packet(const GstStructure *pst_s,
                                    wrtc_gcc_packet_t *pst_out)
{
    guint64 u64_local  = 0u;
    guint64 u64_remote = 0u;
    guint   u32_seq    = 0u;
    guint   u32_size   = 0u;
    gboolean b_lost    = FALSE;

    /* ★ 上游对缺 `local-ts` 的包直接 return None（打 fixme 日志）：
     *   没有发出时刻就无法归组、无法算 inter-departure ⇒ 整个包不可用。*/
    if (!gst_structure_get_uint64(pst_s, "local-ts", &u64_local))
    {
        return 0;
    }

    if (!gst_structure_get_uint(pst_s, "seqnum", &u32_seq))
    {
        return 0;
    }

    if (!gst_structure_get_uint(pst_s, "size", &u32_size))
    {
        return 0;
    }

    (void)gst_structure_get_boolean(pst_s, "lost", &b_lost);

    pst_out->u64_departure_ns = (int64_t)u64_local;
    pst_out->u64_seqnum       = (uint64_t)u32_seq;
    pst_out->u32_size         = (uint32_t)u32_size;

    if (0 != b_lost)
    {
        /* ★ `arrival == 0` 是"丢失"的哨兵 —— 与 `wrtc_gcc.c` 里的
         *   `if (0 == pkt->u64_arrival_ns) lost += 1` 对应。*/
        pst_out->u64_arrival_ns = 0;
        return 1;
    }

    if (!gst_structure_get_uint64(pst_s, "remote-ts", &u64_remote))
    {
        return 0;
    }

    pst_out->u64_arrival_ns = (int64_t)u64_remote;
    return 1;
}

/**
 * @brief   到达侧实测：用 TWCC 反馈统计 OWD 漂移 / 到达间隔 / 延迟梯度
 *
 * @par 为什么这段代码是整个「丢包」问题的**唯一判据**
 * 发送侧（pacer / appsrc / 编码器）所有数字都是自证的 ——
 * 它们只能说明「我们按 X 速率发出去了」，**说明不了对端何时收到**。
 * 只有 TWCC 反馈里的 `remote-ts` 是对端实测的到达时刻。
 *
 * @par 三个量怎么算、怎么读
 * @code
 *   owd  = arrival - departure            含时钟偏差，#绝对值不可用#
 *   漂移 = owd_max - owd_min              时钟偏差被抵消 ⇒ 真实排队幅度
 *   grad = Δarrival - Δdeparture          趋势线估计器的输入 d(i)
 *   gap  = 相邻包 arrival 之差            与 jitter buffer 深度直接对抗
 * @endcode
 *
 * @par 为什么 grad 用「本次事件内相邻」而不是全局相邻
 * TWCC 一次反馈里的包通常已按 seq 升序，事件之间会有空档
 * （反馈间隔 100ms，一帧只有 33ms）。跨事件求 Δ 会把「反馈间隔」
 * 当成「到达间隔」，得出荒谬的梯度。**只在事件内求差**才对。
 *
 * ⚠️ 丢包的 `arrival_ns == 0` 是哨兵值，必须跳过，否则会把
 *    `0 - departure` 当成一个巨大的负 owd，把 min 拉到 -1e18。
 *
 * @param apkt  本事件的包数组（`arrival_ns == 0` 表示丢失）
 * @param u32_n 包数
 */
static void owd_diag_update(wrtc_session_t *pst_sess,
                            const wrtc_gcc_packet_t *apkt,
                            uint32_t u32_n)
{
    uint32_t u32_i;
    int32_t  b_prev = 0;
    int64_t  s64_prev_arr = 0;
    int64_t  s64_prev_dep = 0;

    for (u32_i = 0u; u32_i < u32_n; u32_i++)
    {
        int64_t s64_owd;

        if (0 == apkt[u32_i].u64_arrival_ns)
        {
            /* 丢失：不计样本，也**不更新 prev**
             * ⇒ 下一个存活包与「上一个存活包」比，正确跳过缺口 */
            continue;
        }

        s64_owd = (int64_t)apkt[u32_i].u64_arrival_ns
                  - (int64_t)apkt[u32_i].u64_departure_ns;

        if (0u == pst_sess->u64_owd_n)
        {
            pst_sess->s64_owd_first_ns = s64_owd;
            pst_sess->s64_owd_min_ns   = s64_owd;
            pst_sess->s64_owd_max_ns   = s64_owd;
        }
        else
        {
            if (s64_owd < pst_sess->s64_owd_min_ns)
            {
                pst_sess->s64_owd_min_ns = s64_owd;
            }

            if (s64_owd > pst_sess->s64_owd_max_ns)
            {
                pst_sess->s64_owd_max_ns = s64_owd;
            }
        }

        pst_sess->s64_owd_cur_ns = s64_owd;
        pst_sess->u64_owd_n++;

        if (0 != b_prev)
        {
            int64_t s64_d_arr = (int64_t)apkt[u32_i].u64_arrival_ns - s64_prev_arr;
            int64_t s64_d_dep = (int64_t)apkt[u32_i].u64_departure_ns
                                - s64_prev_dep;
            int64_t s64_grad  = s64_d_arr - s64_d_dep;

            if (s64_d_arr > pst_sess->s64_arr_gap_max_ns)
            {
                pst_sess->s64_arr_gap_max_ns = s64_d_arr;
            }

            if (s64_d_dep > pst_sess->s64_dep_gap_max_ns)
            {
                pst_sess->s64_dep_gap_max_ns = s64_d_dep;
            }

            if (s64_grad > pst_sess->s64_grad_max_ns)
            {
                pst_sess->s64_grad_max_ns = s64_grad;
            }

            if (s64_grad < pst_sess->s64_grad_min_ns)
            {
                pst_sess->s64_grad_min_ns = s64_grad;
            }

            if (s64_d_arr > (int64_t)WRTC_OWD_STALL_NS)
            {
                pst_sess->u64_arr_stall_cnt++;
            }
        }

        s64_prev_arr = (int64_t)apkt[u32_i].u64_arrival_ns;
        s64_prev_dep = (int64_t)apkt[u32_i].u64_departure_ns;
        b_prev       = 1;
    }
}

/**
 * @brief   ★★ `RTPTWCCPackets` 上游事件探针 —— GCC 的唯一数据来源
 *
 * @par 为什么必须是"逐包"而不是 `get-stats` 的平均值
 * 看 `wrtc_gcc.c` 里 `detector_effective_bitrate()` 的实现就清楚了：
 * 它要 `Σ size × 8 / (最新到达时刻 - 最老到达时刻)`。
 * `gst-twcc-stats` 只有一个**平均过的** `avg-delta-of-delta`，
 * 拿不到每包的时刻与大小 ⇒ 这个值根本算不出来。
 *
 * @par 这个事件不用去"申请"，它是白给的
 * `rtpsession` 解析完反馈后**无条件**向上游推（`gstrtpsession.c`
 * 第 3001 行 `gst_pad_push_event(send_rtp_sink, event)`），
 * 只要 TWCC 是通的就一定有。我们之前一直只读 stats，等于把
 * 最原始的数据丢掉了。
 *
 * ⚠️ 本函数**必须返回 OK**，不能 `DROP`/`HANDLED`：
 *    这是 rtpsession 发出来的通用事件，下游（appsrc 侧）虽然没人用，
 *    但吞掉它会让 GStreamer 的事件链行为与上游实现不一致。
 */
GstPadProbeReturn wrtc_video_on_twcc_event(GstPad *pst_pad,
                                           GstPadProbeInfo *pst_info,
                                           gpointer p_user)
{
    wrtc_session_t  *pst_sess = (wrtc_session_t *)p_user;
    GstEvent        *pst_ev;
    const GstStructure *pst_st;
    const GValue    *pst_v;
    GValueArray     *pst_arr;
    guint            u32_i;
    guint            u32_n;
    guint            u32_used = 0u;
    uint64_t         u64_now_ns;
    int32_t          b_changed;

    (void)pst_pad;

    if (NULL == pst_sess)
    {
        return GST_PAD_PROBE_OK;
    }

    pst_ev = GST_PAD_PROBE_INFO_EVENT(pst_info);
    if (NULL == pst_ev)
    {
        return GST_PAD_PROBE_OK;
    }

    pst_st = gst_event_get_structure(pst_ev);
    if (NULL == pst_st)
    {
        return GST_PAD_PROBE_OK;
    }

    if (0 != g_strcmp0(gst_structure_get_name(pst_st), "RTPTWCCPackets"))
    {
        return GST_PAD_PROBE_OK;
    }

    pst_sess->u64_gcc_events++;

    /* ---- 取 "packets" 字段：G_TYPE_VALUE_ARRAY of GST_TYPE_STRUCTURE ---- */
    pst_v = gst_structure_get_value(pst_st, "packets");
    if (NULL == pst_v)
    {
        return GST_PAD_PROBE_OK;
    }

    pst_arr = (GValueArray *)g_value_get_boxed(pst_v);
    if (NULL == pst_arr)
    {
        return GST_PAD_PROBE_OK;
    }

    u32_n = pst_arr->n_values;

    for (u32_i = 0u; u32_i < u32_n; u32_i++)
    {
        /* ★ 直接访问结构体字段，**不用** `g_value_array_get_nth()`：
         *   那个函数从 GLib 2.32 起标记 deprecated，在 `-Werror` 下会
         *   直接编译失败。而 `struct _GValueArray` 本身**没有** deprecated
         *   属性（被废弃的只有函数与 `G_TYPE_VALUE_ARRAY` 宏），
         *   所以读字段是合法且无警告的。
         *   上游 `rtpstats.c` 写这个结构时也是直接操作 GValueArray。*/
        const GValue       *pst_item = &pst_arr->values[u32_i];
        const GstStructure *pst_one;

        if (NULL == pst_item)
        {
            continue;
        }

        pst_one = (const GstStructure *)g_value_get_boxed(pst_item);
        if (NULL == pst_one)
        {
            continue;
        }

        if (u32_used >= WRTC_GCC_MAX_PKT_PER_EVENT)
        {
            /* ★ 截断并计数，而不是丢弃整个事件：
             *   少几个样本只让这一轮估计略偏，不会失效。*/
            pst_sess->u64_gcc_dropped += (uint64_t)(u32_n - u32_i);
            break;
        }

        if (0 != gcc_parse_one_packet(pst_one,
                                      &pst_sess->ast_gcc_pkt[u32_used]))
        {
            u32_used++;
        }
    }

    if (0u == u32_used)
    {
        return GST_PAD_PROBE_OK;
    }

    pst_sess->u64_gcc_pkts += (uint64_t)u32_used;

    /* ★ 到达侧实测（必须在 `wrtc_gcc_on_packets()` **之前**做：
     *   那个函数会就地改写 `u64_seqnum`（展开成 64 位），
     *   虽然本统计不读 seqnum，但保持「先观测后处理」的顺序更安全，
     *   避免以后有人改成依赖 seqnum 时踩坑。）*/
    owd_diag_update(pst_sess, pst_sess->ast_gcc_pkt, u32_used);

    u64_now_ns = wrtc_now_us() * 1000u;

    b_changed = wrtc_gcc_on_packets(&pst_sess->st_gcc,
                                    pst_sess->ast_gcc_pkt, u32_used,
                                    u64_now_ns);
    if (0 != b_changed)
    {
        uint32_t u32_new = wrtc_gcc_get_bitrate(&pst_sess->st_gcc);

        pst_sess->u32_gcc_bps = u32_new;
        wrtc_gcc_apply_bitrate(pst_sess, u32_new);
    }
    else if (0u == pst_sess->u32_gcc_bps)
    {
        /* ★ 首次赋值：即使控制律还没决定改（前两次 `num_deltas < 2`
         *   必然返回 Normal），也要把初始估计暴露出来，
         *   否则诊断日志里会一直显示 0（看起来像"没工作"）。*/
        pst_sess->u32_gcc_bps = wrtc_gcc_get_bitrate(&pst_sess->st_gcc);
    }

    return GST_PAD_PROBE_OK;
}

/**
 * @brief   GCC 输出的落地：改 pacing 目标 + 通知编码器
 *
 * @par 两个动作的语义不同，缺一不可
 * @code
 *   u32_pace_bps  = GCC 估计值        ⇒ 立刻生效，把包摊开在时间轴上
 *   编码器码率     = GCC × 80%        ⇒ 有延迟（下一帧起），但才真正减少产出
 * @endcode
 *
 * @par 为什么编码器要比 pacer 低一档（本项目当前策略）
 * GCC 估的是**传输层总带宽**（含音频、RTP/SRTP/IP 头、RTCP、TURN 封装），
 * 而编码器产出的是**视频裸流**。两者直接相等意味着长期超发，
 * 表现为 pacer 队列单调增长、`rtp_lag` 回不去。
 * 我们的音频走独立 sink、不经过 pacer，也没接 BitrateAllocator，
 * 逐项扣减缺输入 ⇒ 先用固定 20% 头寸覆盖全部非视频开销。
 * 详见 `WRTC_ENC_BPS_PCT` 的注释。
 *
 * ⚠️ `R_pace > R_encode` 是本方案成立的前提：
 *    视频产出低于 pacer 上限时，pacer 永远不积压，只做**初始平滑**。
 *
 * @par 为什么编码器那条要节流（`u32_gcc_applied_bps`）
 * 估计值每 100ms 可能变一次，而 `RK_MPI_VENC_SetChnAttr` 会让编码器
 * 重算 RC 状态（可能有 1~2 帧的画质抖动）。若每个反馈都下发，
 * 在轻微抖动时会把码率来回拉，画质反而更差。
 * ⇒ 只有相对变化超过 10% 才下发。
 *
 * @par 为什么不在这里直接调 VENC
 * `lib/net/wrtc/` 不应该依赖 `lib/codec/` —— 那是分层倒置。
 * 真正的下发由 `wrtc_bridge.h` 暴露的回调完成（`wrtc_bridge_cfg_t`），
 * 这样 WebRTC 模块仍然只依赖它自己的配置结构，编解码层可以换。
 */
void wrtc_gcc_apply_bitrate(wrtc_session_t *pst_sess, uint32_t u32_bps)
{
    uint32_t u32_old_applied;
    uint32_t u32_diff;
    uint32_t u32_enc_bps;
    uint32_t u32_pace_bps = 0u;

    if ((NULL == pst_sess) || (0u == u32_bps))
    {
        return;
    }

    /* ---- ① pacing：立刻跟随 ----
     *
     * ★★★ 这里**不是** `pace = u32_bps`，而是 `pace = u32_bps × 1.1`
     *
     * @par 上游依据（`goog_cc_network_control.cc:654`）
     * @code
     *   pacing_rate = target_rate * kDefaultPaceMultiplierWithSendSideBwe;  // 1.1
     * @endcode
     * 我们之前直接 `u32_pace_bps = u32_bps`，等于把倍数当 1.0 —— 抄漏了。
     *
     * @par 为什么这一处必须对上
     * pacer 每批字节 = `min(40ms, 63KB/R) × R`。R 大 10%，每批就大 10%，
     * 148KB 的 I 帧批数随之减少。实测 `rate=4096000 => batch=20480B`，
     * 乘 1.1 后 `rate=4505600 => batch=22528B`。
     * 单看这一次差别不大，但它是「照抄」的一部分，不该省。
     *
     * ⚠️ 编码器目标**不乘**这个系数 —— 它是传输层的余量，
     *    与「产出多少码率」无关（见下面 ② 的钳制）。*/
    {
        /* ============================================================
         * ★★ 两档倍数：TWCC 未通 → 2.5，已通 → 1.1
         *
         * @par 上游原文（`goog_cc_network_control.cc:659`）
         * @code
         *   pacing_factor_.value_or(first_transport_feedback_received_
         *                               ? kDefaultPaceMultiplierWithSendSideBwe  // 1.1
         *                               : kDefaultPaceMultiplier);               // 2.5
         * @endcode
         * 而 `first_transport_feedback_received_` 的设置点
         * （`goog_cc_network_control.cc:414`）注释写得很直白：
         * @code
         *   if (!first_transport_feedback_received_) {
         *     // Send side BWE is used.
         *     first_transport_feedback_received_ = true;
         *   }
         * @endcode
         * ⇒ 它判的是「**对端是否已经回过 TWCC 反馈**」。
         *
         * @par 为什么两档差这么多
         * @code
         *   无 TWCC: 只有 RTCP RR，反馈周期 秒级
         *            ⇒ 拥塞要几秒后才知道 ⇒ pacer 必须留 150% 余量兜住突发
         *   有 TWCC: 每包到达时刻，反馈周期 ~100ms
         *            ⇒ 几十毫秒就能看到坡道变陡 ⇒ 1.1 足够
         * @endcode
         *
         * @par 本项目什么时候走 2.5
         * 会话刚建立、第一个 TWCC 反馈还没回来的那几百毫秒 ——
         * 而**第一个 I 帧恰好就在那个窗口里发出**。
         * 按 2.5 算，每批字节从 `40ms×R` 变成 `40ms×R×2.5`，
         * 首发 I 帧能少拆好几批。这不是小事，是那个窗口唯一能救它的手段。
         *
         * ⚠️ `u64_feedbacks` 是本会话累计收到的 TWCC 事件数，
         *    为 0 就等价于上游的 `!first_transport_feedback_received_`。
         * ============================================================ */
        uint64_t u64_num;
        uint64_t u64_den;

        if (0u == pst_sess->st_gcc.u64_feedbacks)
        {
            u64_num = (uint64_t)WRTC_PACE_MUL_NUM_DEFAULT;
            u64_den = (uint64_t)WRTC_PACE_MUL_DEN_DEFAULT;
        }
        else
        {
            u64_num = (uint64_t)WRTC_PACE_MUL_NUM_SEND_SIDE;
            u64_den = (uint64_t)WRTC_PACE_MUL_DEN_SEND_SIDE;
        }

        {
            uint64_t u64_pace = ((uint64_t)u32_bps * u64_num) / u64_den;

            if (u64_pace > 0xFFFFFFFFu)
            {
                u64_pace = 0xFFFFFFFFu;
            }

            u32_pace_bps = (uint32_t)u64_pace;
        }
    }

    if (u32_pace_bps >= WRTC_PACE_BPS_MIN)
    {
        pst_sess->u32_pace_bps = u32_pace_bps;
        wrtc_pace_set_bps(&pst_sess->st_pace, u32_pace_bps);

        /* ★★ 必须同步到 `wrtcpacer` 元素的 `bitrate` 属性
         *
         * @par 不同步会发生什么（实测 2026-11-02 线上事故）
         * @code
         *   GCC 判 Over，est 2.16M → 941k
         *   编码器被设成 941k ✅（applied 已下发）
         *   但 pacer 元素仍是 2.15M ✗
         *      ↓ pacer 按老速率放行，队列涨到 3.4MB
         *      ↓ 端到端延迟 12 秒 ⇒ jitter buffer 全部超时
         *      ↓ NACK 381 / PLI 27，帧率掉到 0
         * @endcode
         * `st_pace`（旧 pad-probe 结构）在 `b_use_pacer=1` 时已经是死字段，
         * 真正起作用的是元素的 `bitrate` 属性 —— 只更新前者等于没更新。
         *
         * ⚠️ 改属性**不动** `media_debt_`/`last_process_time_`
         *    （`set_property` 里已保证），所以不会引起突发。*/
        if ((0 != pst_sess->b_use_pacer) && (NULL != pst_sess->pst_pacer))
        {
            g_object_set(pst_sess->pst_pacer, "bitrate", u32_pace_bps, NULL);
        }
    }

    /* ---- ② 编码器：GCC × WRTC_ENC_BPS_PCT%，变化超过 10% 才下发 ---- */
    u32_enc_bps = (uint32_t)(((uint64_t)u32_bps * (uint64_t)WRTC_ENC_BPS_PCT)
                             / 100u);

    /* ================================================================
     * ★★ 硬上限：编码器目标不得超过配置的标称码率
     *
     * @par 为什么必须有（实测 2026-11-03 踩到）
     * `u32_max` 曾经是 `nominal × 2 = 4096000`，GCC 一路升到天花板后：
     * @code
     *   CC: est=4096000bps → 编码器 = 4096000 × 80% = 3276800
     *   实测 enc_cost[enc_sub] bps=3158k      ← 配置是 2048k，超了 54%
     * @endcode
     *
     * @par 为什么 `enc_worker` 拦不住
     * `enc_worker_request_bps()`（lib/media/stream/enc_worker.c）
     * **只有下限检查**（`u32_bps_min`），没有上限检查 ——
     * 它假设调用方不会越界。这个假设在我们这里不成立：
     * GCC 的上限是「链路容量」语义，与「编码器能力/产品契约」是两个量。
     *
     * @par 为什么不能靠改 GCC 上限来解决
     * 两者语义不同，不能用一个数同时表达：
     * @code
     *   GCC 上限 = 链路能跑多快      → 决定 pacer 速率、T_I
     *   编码上限 = 画面该有多少码率  → 决定 I 帧大小、画质、录像一致性
     * @endcode
     * pacer 需要放开（否则 T_I 太长 ⇒ 丢帧）；
     * 编码器不能放开（否则画质/带宽契约被破坏）。
     * ⇒ **在唯一的下发点做钳制**，让两个量各归各位。
     * ================================================================ */
    {
        wrtc_bridge_t *pst_br = (wrtc_bridge_t *)pst_sess->p_bridge;

        if ((NULL != pst_br) && (0u != pst_br->st_cfg.u32_nominal_bps)
            && (u32_enc_bps > pst_br->st_cfg.u32_nominal_bps))
        {
            u32_enc_bps = pst_br->st_cfg.u32_nominal_bps;
        }
    }

    u32_old_applied = pst_sess->u32_gcc_applied_bps;

    if (0u == u32_old_applied)
    {
        u32_diff = 100u;    /* 首次：直接下发 */
    }
    else if (u32_enc_bps > u32_old_applied)
    {
        u32_diff = ((u32_enc_bps - u32_old_applied) * 100u) / u32_old_applied;
    }
    else
    {
        u32_diff = ((u32_old_applied - u32_enc_bps) * 100u) / u32_old_applied;
    }

    if (u32_diff < 10u)
    {
        return;
    }

    pst_sess->u32_gcc_applied_bps = u32_enc_bps;

    {
        wrtc_bridge_t *pst_bridge = (wrtc_bridge_t *)pst_sess->p_bridge;

        CAM_LOG("[wrtc] session %u: CC est %u -> pace %u / encode %u bps"
                " (%u%%, effective %u bps, usage %d, threshold %.1fms)",
                (unsigned)pst_sess->u32_id, (unsigned)u32_bps,
                (unsigned)u32_bps, (unsigned)u32_enc_bps,
                (unsigned)WRTC_ENC_BPS_PCT,
                (unsigned)wrtc_gcc_get_effective_bitrate(&pst_sess->st_gcc),
                (int)wrtc_gcc_get_usage(&pst_sess->st_gcc),
                wrtc_gcc_get_threshold_ms(&pst_sess->st_gcc));

        if (NULL == pst_bridge)
        {
            return;
        }

        if (NULL != pst_bridge->st_cfg.pfn_set_encode_bps)
        {
            pst_bridge->st_cfg.pfn_set_encode_bps(
                pst_bridge->st_cfg.p_encode_bps_user, u32_enc_bps);
        }
        else
        {
            /* ★ 闭环没合上必须**明确说出来** —— 否则只看到码率数字在变，
             *   却不知道编码器根本没跟着动（画质不会变好，延迟也不会降）。*/
            CAM_LOG("[wrtc] .. session %u: CC encode target %u bps but no"
                    " encoder callback (pacing only; encode bitrate unchanged)",
                    (unsigned)pst_sess->u32_id, (unsigned)u32_enc_bps);
        }
    }
}

/**
 * @brief 在 webrtcbin 内部的指定 factory 上挂 TWCC 扩展探针
 *
 * @param factory_name  "rtpfunnel" / "rtpredenc"（不提供 NULL）
 * @param psz_stage     日志里的层名
 *
 * @return 挂上的探针数（0 = 没找到或已挂过）
 *
 * ⚠️ 只在 `WRTC_DUMP_RTP_EXT=1` 时调用（由调用方判断）。
 */
uint32_t wrtc_diag_probe_internal_ext(wrtc_session_t *pst_sess,
                                      const char *factory_name,
                                      const char *psz_stage)
{
    GstIterator   *pst_it;
    GValue         st_val = G_VALUE_INIT;
    uint32_t       u32_hooked = 0u;
    gboolean       b_done = FALSE;

    if ((NULL == pst_sess) || (NULL == pst_sess->pst_webrtc) ||
        (NULL == factory_name))
    {
        return 0u;
    }

    pst_it = gst_bin_iterate_recurse(GST_BIN(pst_sess->pst_webrtc));

    while (0 == b_done)
    {
        switch (gst_iterator_next(pst_it, &st_val))
        {
            case GST_ITERATOR_OK:
            {
                GstElement *pst_el = GST_ELEMENT(g_value_get_object(&st_val));
                GstElementFactory *pst_fac = gst_element_get_factory(pst_el);

                if ((NULL != pst_fac) &&
                    (0 == g_strcmp0(
                              gst_plugin_feature_get_name(
                                  GST_PLUGIN_FEATURE(pst_fac)),
                              factory_name)))
                {
                    GstPad *pst_src = gst_element_get_static_pad(pst_el, "src");

                    if (NULL != pst_src)
                    {
                        /* ★ 每次挂探针对应一个独立 stage 描述，必须常驻内存
                         *   （探针回调在 streaming 线程里读它）。
                         *   诊断用途，最多几十字节，不做回收。*/
                        wrtc_ext_stage_t *pst_stage =
                            (wrtc_ext_stage_t *)calloc(1u, sizeof(*pst_stage));

                        if (NULL != pst_stage)
                        {
                            pst_stage->psz_stage = psz_stage;
                            (void)gst_pad_add_probe(pst_src,
                                GST_PAD_PROBE_TYPE_BUFFER,
                                wrtc_on_ext_stage_buffer, pst_stage, NULL);
                            u32_hooked++;
                        }

                        (void)gst_object_unref(pst_src);
                    }
                }

                g_value_unset(&st_val);
                break;
            }
            case GST_ITERATOR_RESYNC:
                gst_iterator_resync(pst_it);
                break;
            case GST_ITERATOR_DONE:
                b_done = TRUE;
                break;
            default:
                b_done = TRUE;
                break;
        }
    }

    gst_iterator_free(pst_it);

    CAM_LOG("[rtp_ext] %s: hooked %u probe(s) inside webrtcbin",
            psz_stage, (unsigned)u32_hooked);

    return u32_hooked;
}

/* ================================================================
 * ★ 本文件现在只管什么（其余已拆出去，见下表）
 * ================================================================
 *
 *   段                    行           职责
 *   --------------------  -----------  ------------------------------
 *   GStreamer 回调        ~60-230      ICE / answer / connection-state
 *                                      回调（webrtcbin 内部线程）
 *   元素查找              ~235-300     wrtc_gst_find_element_by_prefix()
 *   RTP 出口探针          ~305-360     wrtc_video_on_rtp_out_buffer()
 *   会话看门狗            ~426-490     每 10s 判死回收
 *   GMainLoop 线程        ~490-505     webrtcbin 的事件循环
 *   对外接口              ~505-end     create/start/stop/destroy/getters
 *
 * ================================================================
 * ★ 拆分后的模块地图（问题排查时按"我在哪一层"来跳文件）
 * ================================================================
 *
 *   wrtc_util.c      (203 行)  时钟 + 可超时等待 —— 最底层，无业务依赖
 *         ↓
 *   wrtc_json.c      (274 行)  cJSON 封装（解析 offer 的 JSON）
 *   wrtc_sdp.c       (140 行)  SDP 媒体行查找
 *         ↓
 *   wrtc_stats.c     (402 行)  对端活性检测（读 GStreamer stats 判活）
 *   wrtc_video.c     (317 行)  喂帧线程（stream_queue → appsrc）
 *   wrtc_audio.c     (785 行)  扬声器下行链 + 音频推包
 *   wrtc_session.c   (594 行)  会话创建/释放/僵尸回收 ← **锁纪律看这里**
 *   wrtc_routes.c    (826 行)  HTTP 路由：offer 协商 + 证书下载
 *         ↓
 *   wrtc_bridge.c    (本文件)  对外 API + webrtcbin 信号回调 + 线程编排
 *
 *   wrtc_internal.h  —— 所有模块**只**依赖它，彼此之间不直接 include
 *                       ⇒ 结构上不可能出现头文件循环依赖
 *
 * ================================================================
 * ★ 迁出记录（每次拆分都在这里留一行，方便 blame 时回头看）
 * ================================================================
 *
 *   util     ← 时钟/等待     发现并修复了 wait_finish() 超时完全失效（问题 #30）
 *   json     ← cJSON 封装    旧手写 json_get_string 有越界读（问题 #4）
 *   stats    ← 活性检测      纯逻辑，356 行
 *   video    ← 喂帧线程      首帧对齐（延迟 1 秒的修复点）
 *   routes   ← HTTP 处理     654+84 行；错误码从 404 改回 400/500/503（问题 #3）
 *   session  ← 会话生命周期  锁纪律：**绝不持 st_lock 调 gst 或 free**
 *   audio    ← 音频上下行    扬声器抢占导致"能看不能听"
 *
 * ⚠️ 迁出时**逻辑一律未改**。所以：
 *    · 迁出后行为若变化，一定是搬家搬错了（不是"顺手修好"）
 *    · git blame 查不到原始作者时，用 `git log --follow archive/refactor-2026-11-01/`
 */


/* ============================ 会话看门狗 ============================ */

/**
 * @brief   看门狗线程 —— 回收"静默消失"的会话
 *
 * ★★ 存在的理由（见 wrtc_bridge.h）：
 *    会话只增不减，且顺带占着扬声器。而会话消失的方式绝大多数是
 *    **静默的**（浏览器刷新/切后台被 GC、手机锁屏、WiFi 掉线）——
 *    没有任何客户端通知。没有回收 ⇒ 用户刷新一次就永久失声。
 *
 * ★ 判据（每个会话两条独立计时）：
 *    ① 从未连上 CONNECTED：按 WRTC_SESS_START_GRACE_MS 判
 *       —— 放宽了，因为 iPhone 的 getUserMedia 授权弹窗可能挂很久
 *    ② 连上过又断开：按 WRTC_SESS_LOST_GRACE_MS 判
 *       —— 收紧，已经连上过说明对端是活的，断了就是真的走了
 *
 * ⚠️ 锁的用法：锁内只从数组里"摘除"，锁外才 wrtc_session_free。
 *    销毁一条管道要 set_state(NULL) + join 喂帧线程（几十 ms），
 *    持桥锁做会把所有 HTTP 连接线程一起堵死。
 */
static void *watchdog_thread(void *p_arg)
{
    wrtc_bridge_t *pst_bridge = (wrtc_bridge_t *)p_arg;

    CAM_LOG("[wrtc] watchdog started (period %ums, never-connected grace %us,"
            " lost grace %us)",
            (unsigned)WRTC_WATCHDOG_PERIOD_MS,
            (unsigned)(WRTC_SESS_START_GRACE_MS / 1000u),
            (unsigned)(WRTC_SESS_LOST_GRACE_MS / 1000u));

    while (0 != pst_bridge->s32_watchdog_run)
    {
        /* ---- 分段睡：stop 时不用等满一个周期 ---- */
        {
            uint32_t u32_slept = 0u;

            while ((0 != pst_bridge->s32_watchdog_run) &&
                   (u32_slept < WRTC_WATCHDOG_PERIOD_MS))
            {
                struct timespec st_req;

                st_req.tv_sec  = 0;
                st_req.tv_nsec = 100000000L;    /* 100ms */

                (void)nanosleep(&st_req, NULL);
                u32_slept += 100u;
            }
        }
        if (0 == pst_bridge->s32_watchdog_run)
        {
            break;
        }

        /* ★ 判据与回收细节全在 wrtc_session_reap_zombies 里
         *   （b_immediate = 0 ⇒ 用宽松的容忍时长）。*/
        (void)wrtc_session_reap_zombies(pst_bridge, 0);
    }

    CAM_LOG("[wrtc] watchdog exited (%llu sessions reaped in total)",
            (unsigned long long)pst_bridge->u64_sessions_reaped);

    return NULL;
}

/* ============================ GMainLoop 线程 ============================ */

static void *loop_thread(void *p_arg)
{
    wrtc_bridge_t *pst_bridge = (wrtc_bridge_t *)p_arg;

    CAM_LOG("[wrtc] GMainLoop thread started");
    g_main_loop_run(pst_bridge->pst_loop);
    CAM_LOG("[wrtc] GMainLoop thread exited");

    return NULL;
}

/* ============================ 对外接口 ============================ */


/* ============================ 证书下载（HTTPS）============================
 *
 * ★ 已迁到 lib/net/wrtc/wrtc_routes.c（84 行，逻辑未改）。
 * ★ 导出：wrtc_routes_cert()  —— 见 wrtc_internal.h
 */

wrtc_bridge_t *wrtc_bridge_create(const wrtc_bridge_cfg_t *pst_cfg)
{
    wrtc_bridge_t *pst_bridge;

    if ((NULL == pst_cfg) || (NULL == pst_cfg->pst_stream_queue))
    {
        return NULL;
    }

    /* ★ gst_init 幂等：保证无论调用方是否初始化过都能用 */
    gst_init(NULL, NULL);

    /* ★★ 注册 pacing 元素（幂等）
     *
     * @par 为什么要在这里注册
     * `wrtc_pacer_register()` 内部用 `gst_element_register(NULL, ...)`，
     * 注册到**进程默认 registry**，之后 `gst_element_factory_make("wrtcpacer")`
     * 就能创建。放在 bridge 创建时是为了保证"只要 WebRTC 开了，
     * 元素就一定可用"，不依赖调用方记得先调。
     *
     * ⚠️ 注册失败**不阻断** —— 退化为不整形（行为与改造前一致），
     *    但要打日志说明，否则"为什么 pacing 没生效"会变成悬案。*/
    if (0 == wrtc_pacer_register())
    {
        CAM_LOG_ERR("[wrtc] !! cannot register '%s' element"
                " - pacing will fall back to pad-probe mode",
                WRTC_PACER_FACTORY_NAME);
    }


    pst_bridge = (wrtc_bridge_t *)calloc(1u, sizeof(*pst_bridge));
    if (NULL == pst_bridge)
    {
        return NULL;
    }

    pst_bridge->st_cfg      = *pst_cfg;
    pst_bridge->u32_next_id = 1u;
    (void)pthread_mutex_init(&pst_bridge->st_lock, NULL);

    /* ---- ★★ STUN/TURN 配置自检（公网访问的前提）----
     *
     * ★ 为什么在 create 时检查而不是等第一个 offer：
     *   这些错误（URL 格式错、用了域名但板子没 DNS、relay-only 但没 TURN）
     *   都会导致**公网连不上，而局域网一切正常** ——
     *   等到现场才发现，排查成本极高。
     *   启动时打一行日志，成本几乎为零。
     *
     * ⚠️ 检查失败**不阻断启动**：局域网功能仍然可用，
     *   不能因为公网配置写错就连本地监控也起不来。*/
    (void)wrtc_ice_check_cfg(&pst_bridge->st_cfg);

    /* ---- 音频参数归一化 + 校验 ----
     * ★ 采样率写错的**唯一症状**是浏览器端"有人声但变调/像外星人"
     *   （Opus 包内自带采样率信息，但 rtpopuspay 用 caps 里的 rate
     *    生成 SDP 的 sprop/时钟描述），且不会有任何报错。
     *   ⇒ 这里在启动时就把不一致喊出来，别等到听声音才发现。*/
    if (0u == pst_bridge->st_cfg.u32_audio_rate)
    {
        pst_bridge->st_cfg.u32_audio_rate = WRTC_AUDIO_RATE_DEFAULT;
    }
    if (0u == pst_bridge->st_cfg.u32_audio_channels)
    {
        pst_bridge->st_cfg.u32_audio_channels = WRTC_AUDIO_CHANNELS_DEFAULT;
    }
    if ((16000u != pst_bridge->st_cfg.u32_audio_rate) &&
        (8000u  != pst_bridge->st_cfg.u32_audio_rate) &&
        (12000u != pst_bridge->st_cfg.u32_audio_rate) &&
        (24000u != pst_bridge->st_cfg.u32_audio_rate) &&
        (48000u != pst_bridge->st_cfg.u32_audio_rate))
    {
        CAM_LOG_ERR("[wrtc] !! audio rate %u is not a valid Opus value"
                " (8000/12000/16000/24000/48000 only) - audio branch disabled",
                (unsigned)pst_bridge->st_cfg.u32_audio_rate);
        pst_bridge->st_cfg.b_audio_enable = 0;
    }
    CAM_LOG("[wrtc] audio: %s (%uch @ %uHz)",
            (0 != pst_bridge->st_cfg.b_audio_enable) ? "enabled" : "disabled",
            (unsigned)pst_bridge->st_cfg.u32_audio_channels,
            (unsigned)pst_bridge->st_cfg.u32_audio_rate);

    /* ---- HTTP 服务 ----
     * ★ 旧接口是 `wrtc_http_create(port, static_dir)` 一把梭；
     *   新接口用配置结构体 —— 以后加一项（比如 bind 地址）不用改签名。*/
    {
        http_server_cfg_t st_http_cfg;

        (void)memset(&st_http_cfg, 0, sizeof(st_http_cfg));
        st_http_cfg.u16_port       = pst_cfg->u16_http_port;
        st_http_cfg.psz_static_dir = pst_cfg->psz_static_dir;

        pst_bridge->pst_http = http_server_create(&st_http_cfg);
    }
    if (NULL == pst_bridge->pst_http)
    {
        free(pst_bridge);
        return NULL;
    }

    if (0 != http_server_add_route(pst_bridge->pst_http, "POST", "/api/offer",
                                   wrtc_routes_offer, pst_bridge))
    {
        CAM_LOG_ERR("[wrtc] !! failed to register POST /api/offer");
        http_server_destroy(pst_bridge->pst_http);
        free(pst_bridge);
        return NULL;
    }

    /* ---- HTTPS（可选）----
     * ★★ 顺序：必须在 http_server_start 之前启用 —— 否则先按明文接了
     *    连接，再开 TLS 会让"已建立连接明文、新连接 TLS"并存。
     * ⚠️ 失败只告警：HTTPS 是"手机开麦"的必要条件，
     *    但视频监控（http 访问）仍然是核心职责，不能被它拖垮。
     *
     * ★ 与旧接口的关键差别：TLS 上下文的**生命周期归 bridge 持有**，
     *   不再藏在 HTTP 对象内部。
     *   好处：`wrtc_routes_cert` 可以直接拿 `http_tls_get_cert_path(pst_tls)`，
     *   而不用反过来问 HTTP 对象"你的证书在哪"（旧写法很别扭）。*/
    if (0 != pst_cfg->b_tls_enable)
    {
        pst_bridge->pst_tls = http_tls_create(pst_cfg->psz_tls_dir,
                                              pst_cfg->psz_tls_san);
        if (NULL == pst_bridge->pst_tls)
        {
            CAM_LOG_ERR("[wrtc] !! HTTPS enable failed (TLS context creation failed) -"
                    " still serving over http."
                    " Mobile browsers will NOT get microphone access"
                    " (insecure context)");
        }
        else if (0 != http_server_enable_tls(pst_bridge->pst_http,
                                             http_tls_accept_ctx,
                                             pst_bridge->pst_tls,
                                             http_tls_default_io()))
        {
            CAM_LOG_ERR("[wrtc] !! HTTPS enable failed (http_server refused) -"
                    " still serving over http."
                    " Mobile browsers will NOT get microphone access"
                    " (insecure context)");
            http_tls_destroy(pst_bridge->pst_tls);
            pst_bridge->pst_tls = NULL;
        }
        else
        {
            /* ★ 注册证书下载路由（iPhone 装受信任根证书必需）。
             *   ⚠️ p_user 传的是**证书路径字符串** ——
             *   它存在 `http_tls_t` 内部，生命周期与 pst_tls 一致，
             *   比 pst_tls 先销毁的话就是悬垂指针。
             *   ⇒ 见 destroy 里的顺序要求。*/
            if (0 != http_server_add_route(pst_bridge->pst_http, "GET",
                                           "/srv.crt", wrtc_routes_cert,
                                           (void *)http_tls_get_cert_path(
                                               pst_bridge->pst_tls)))
            {
                CAM_LOG_WARN("[wrtc] ! failed to register /srv.crt -"
                        " phones cannot download the certificate");
            }

            CAM_LOG_NOTICE("[wrtc] * HTTPS enabled - open https://%s:%u/",
                    (NULL != pst_cfg->psz_tls_san) ? pst_cfg->psz_tls_san
                                                   : "<board-ip>",
                    (unsigned)pst_cfg->u16_http_port);
            CAM_LOG("[wrtc]    install cert on phone: open https://%s:%u/srv.crt",
                    (NULL != pst_cfg->psz_tls_san) ? pst_cfg->psz_tls_san
                                                   : "<board-ip>",
                    (unsigned)pst_cfg->u16_http_port);
        }
    }

    /* ★★ 主循环用**全局默认 context**（g_main_loop_new(NULL, ...)）：
     *   —— 这样从任意线程创建的 GstPromise 都会在这里被 resolve。
     *   ⚠️ 若传私有 context，HTTP 线程里创建的 promise 会绑到
     *      HTTP 线程的默认 context（没有 loop 在跑）
     *      ⇒ **永远等不到回调**，表现为每次协商都超时。*/
    pst_bridge->pst_loop = g_main_loop_new(NULL, FALSE);
    if (NULL == pst_bridge->pst_loop)
    {
        CAM_LOG_ERR("[wrtc] !! g_main_loop_new failed");
        http_server_destroy(pst_bridge->pst_http);
        http_tls_destroy(pst_bridge->pst_tls);
        free(pst_bridge);
        return NULL;
    }

    CAM_LOG("[wrtc] bridge created (http :%u, %ux%u@%ufps, %s)",
            (unsigned)pst_cfg->u16_http_port,
            pst_cfg->u32_width, pst_cfg->u32_height, pst_cfg->u32_fps,
            (0 != pst_cfg->s32_is_h265) ? "H265" : "H264");

    return pst_bridge;
}

int32_t wrtc_bridge_start(wrtc_bridge_t *pst_bridge)
{
    if (NULL == pst_bridge)
    {
        return -1;
    }

    /* ① 先起主循环（信令依赖它 resolve promise）*/
    if (0 == pst_bridge->s32_loop_started)
    {
        if (0 != pthread_create(&pst_bridge->st_loop_thr, NULL, loop_thread,
                                pst_bridge))
        {
            CAM_LOG_ERR("[wrtc] !! GMainLoop thread creation failed");
            return -1;
        }
        pst_bridge->s32_loop_started = 1;
    }

    /* ② 再起 HTTP（客户端一来就要能协商）*/
    if (0 != http_server_start(pst_bridge->pst_http))
    {
        CAM_LOG_ERR("[wrtc] !! HTTP start failed (port already in use?)");
        return -1;
    }

    /* ③ 看门狗：回收静默消失的会话（否则扬声器会被僵尸会话永久占住）*/
    if (0 == pst_bridge->s32_watchdog_started)
    {
        pst_bridge->s32_watchdog_run = 1;
        if (0 != pthread_create(&pst_bridge->st_watchdog_thr, NULL,
                                watchdog_thread, pst_bridge))
        {
            CAM_LOG_ERR("[wrtc] !! watchdog thread creation failed"
                    " (zombie sessions will not be reaped,"
                    " speaker may stay locked)");
            pst_bridge->s32_watchdog_run = 0;
        }
        else
        {
            pst_bridge->s32_watchdog_started = 1;
        }
    }

    CAM_LOG("[wrtc] started: open http://<board-ip>:%u/",
            (unsigned)pst_bridge->st_cfg.u16_http_port);

    return 0;
}

int32_t wrtc_bridge_stop(wrtc_bridge_t *pst_bridge)
{
    uint32_t u32_i;

    if (NULL == pst_bridge)
    {
        return -1;
    }

    /* ⓪ 最先停看门狗 —— 它会在别的线程里回收会话，
     *    必须确保下面 ② 的批量回收没有并发者。*/
    if (0 != pst_bridge->s32_watchdog_started)
    {
        pst_bridge->s32_watchdog_run = 0;
        (void)pthread_join(pst_bridge->st_watchdog_thr, NULL);
        pst_bridge->s32_watchdog_started = 0;
    }

    /* ① 先停 HTTP：不再接受新 offer */
    (void)http_server_stop(pst_bridge->pst_http);

    /* ② 停所有会话（逆序，与创建相反）*/
    for (u32_i = WRTC_MAX_SESSIONS; u32_i > 0u; u32_i--)
    {
        wrtc_session_drop(pst_bridge, u32_i - 1u);
    }

    /* ③ 最后停主循环 */
    if (0 != pst_bridge->s32_loop_started)
    {
        g_main_loop_quit(pst_bridge->pst_loop);
        (void)pthread_join(pst_bridge->st_loop_thr, NULL);
        pst_bridge->s32_loop_started = 0;
    }

    CAM_LOG("[wrtc] stopped (%llu offers in total)",
            (unsigned long long)pst_bridge->u64_offers);

    return 0;
}

void wrtc_bridge_destroy(wrtc_bridge_t *pst_bridge)
{
    if (NULL == pst_bridge)
    {
        return;
    }

    (void)wrtc_bridge_stop(pst_bridge);

    if (NULL != pst_bridge->pst_loop)
    {
        g_main_loop_unref(pst_bridge->pst_loop);
        pst_bridge->pst_loop = NULL;
    }

    /* ⚠️⚠️ 顺序是硬要求：**先销毁 HTTP，再销毁 TLS**。
     *
     *  `/srv.crt` 路由的 `p_user` 是 `http_tls_get_cert_path()` 返回的
     *  字符串指针 —— 它存在 `http_tls_t` 内部。
     *  若先 free 了 TLS，而此刻还有连接线程在处理 `/srv.crt`，
     *  它就会读已释放内存（use-after-free）。
     *
     *  `http_server_destroy()` 会 stop（不再接新连接），
     *  已有连接线程是 detached 的、会自行超时退出 —— 所以这个窗口
     *  已经很窄，但**顺序上必须把 TLS 放在后面**。*/
    if (NULL != pst_bridge->pst_http)
    {
        http_server_destroy(pst_bridge->pst_http);
        pst_bridge->pst_http = NULL;
    }
    if (NULL != pst_bridge->pst_tls)
    {
        http_tls_destroy(pst_bridge->pst_tls);
        pst_bridge->pst_tls = NULL;
    }

    (void)pthread_mutex_destroy(&pst_bridge->st_lock);
    free(pst_bridge);

    return;
}

uint32_t wrtc_bridge_get_session_count(const wrtc_bridge_t *pst_bridge)
{
    return (NULL != pst_bridge) ? pst_bridge->u32_session_count : 0u;
}

uint64_t wrtc_bridge_get_offer_count(const wrtc_bridge_t *pst_bridge)
{
    return (NULL != pst_bridge) ? pst_bridge->u64_offers : 0u;
}

uint64_t wrtc_bridge_get_audio_packets(const wrtc_bridge_t *pst_bridge)
{
    return (NULL != pst_bridge) ? pst_bridge->u64_audio_packets : 0u;
}

const char *wrtc_bridge_get_cert_path(const wrtc_bridge_t *pst_bridge)
{
    if (NULL == pst_bridge)
    {
        return NULL;
    }

    /* ★ 直接问 TLS 对象，不再“透过 HTTP 对象问它的证书在哪”。
     *  `http_tls_get_cert_path()` 在未启用 TLS 时返回 NULL。*/
    return http_tls_get_cert_path(pst_bridge->pst_tls);
}

void wrtc_bridge_set_ref_sink(wrtc_bridge_t *pst_bridge,
                              wrtc_ref_cb_t fn_cb, void *p_user)
{
    if (NULL == pst_bridge)
    {
        return;
    }

    /* ★★ 用**原子读写**而不是互斥锁：
     *    读取方是 GStreamer **streaming 线程**（每 20ms 一次），
     *    在实时路径上拿锁有优先级反转风险（同样的理由见 audio_aec.h 的线程模型）。
     *    这里的写入只发生在启动期一次，用 release/acquire 配对足够。*/
    __atomic_store_n(&pst_bridge->fn_ref_cb,  fn_cb,  __ATOMIC_RELEASE);
    __atomic_store_n(&pst_bridge->p_ref_user, p_user, __ATOMIC_RELEASE);

    CAM_LOG("[wrtc] downlink reference receiver %s (%s)",
            (NULL != fn_cb) ? "registered" : "unregistered",
            (NULL != fn_cb) ? "usually the AEC reference input"
                            : "no longer producing reference signal");

    return;
}

/* ============================ 音频推包 ============================
 *
 * ★ 已迁到 lib/net/wrtc/wrtc_audio.c（逻辑未改）。
 * ★ 对外接口名不变：wrtc_bridge_push_audio()（见 wrtc_bridge.h）
 */

