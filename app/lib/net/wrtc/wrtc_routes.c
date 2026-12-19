/**
 * @file    wrtc_routes.c
 * @brief   WebRTC 的 HTTP 路由处理 —— offer 协商 + 证书下载
 * @author  oysh
 * @date    2026-11-01
 *
 * ★ 本文件从 `wrtc_bridge.c` 抽出（共 738 行），**逻辑未改**。
 *   抽出理由：它是**纯 HTTP 处理层**（收请求 → 解析 → 驱动 GStreamer →
 *   回响应），与"会话怎么活、帧怎么喂"是不同关注点，混在 3000 行里看不出来。
 *
 * @par 两个路由
 *
 * | 路由                | 方法 | 处理函数              |
 * |---------------------|------|-----------------------|
 * | `/api/offer`        | POST | `wrtc_routes_offer()` |
 * | `/srv.crt`          | GET  | `wrtc_routes_cert()`  |
 *
 * ⚠️ 路径是 **`/api/offer`**（不是 `/wrtc/offer`）。注册点见
 *   `wrtc_bridge.c` 的 `http_server_add_route(..., "POST", "/api/offer", ...)`，
 *   调用方是 `tools/net/wrtc/static/index.html` 里的 `fetch('/api/offer')`。
 *   ★ 这条注释本身就是教训：拆分时我按文件名想当然写成 `/wrtc/offer`，
 *     用 curl 打过去得到 404，差点误判成"错误码回归"。
 *     **路径要以注册点为准，不能按目录名猜。**
 *
 * @par handle_offer 的会话流程（问题排查时看这里）
 *
 * @code
 *   POST /api/offer   { "sdp": "v=0\\r\\no=- ...", "type": "offer" }
 *        ↓ ① wrtc_json_parse()          解析 JSON
 *        ↓ ② wrtc_sdp_find_media()      校验 SDP 里有 video m-line
 *        ↓ ③ wrtc_session_reap_zombies()  ⚠️ 必须在 session_new 之前
 *        ↓ ④ wrtc_session_new()         建 pipeline、启喂帧线程
 *        ↓ ⑤ gst_sdp_message_parse_buffer() → set-remote-description
 *        ↓ ⑥ emit_and_wait("create-answer")  ★ 3 秒超时（wrtc_wait_t）
 *        ↓ ⑦ set-local-description + ICE gathering 等待
 *        ↓ ⑧ 回 200 { "sdp": "...", "type": "answer" }
 * @endcode
 *
 * @par ★★ 为什么 ③ 必须在 ④ 之前（实测踩过）
 *
 * 僵尸会话仍持着 pipeline 和 speaker（`speaker_owner`）。
 * 若先建新会话，`session_build_speaker()` 会因 speaker 被占而直接降级为
 * **「只发不收」** —— 表现为"新会话能看不能听"，且日志里毫无错误
 * （降级是设计内的正常路径）。
 * ⇒ **先回收再看门**，否则新会话静默失去麦克风。
 *
 * @par ★★ 错误响应的语义（问题 #3）
 *
 * 旧实现所有错误分支都 `return -1`，而 `http_server` 收到 -1 会**落到静态文件
 * 处理**，最终回 **404**。
 * 404 的含义是"这个接口不存在" ⇒ 把排查方向引向"是不是路由没注册"，
 * **完全误导**。
 *
 * 现在统一走 `rt_reply_error()`，回真实状态码：
 *   · 不是 JSON / 没有 sdp / 没有 video m-line  → **400**
 *   · 会话表满                                  → **503**
 *   · create-answer 超时 / 内部失败             → **500**
 *   · 路由真的不存在                            → **404**（由 http_server 出）
 *
 * ⚠️ `rt_reply_error()` 必须 `return 0`（= "我处理了"），
 *    `return -1` 会被当成"没处理"，又变回 404。
 *
 * @par ★★ create-answer 为什么要超时
 *
 * `gst_promise_new_with_change_func()` 的回调**不保证被调用**
 * （webrtcbin 若内部出错，promise 可能永远不解析）。
 * HTTP 线程会被这个 promise 永久占住 ⇒ 几个这样的请求就把
 * 连接池打满，整个服务假死。
 * ⇒ 用 `wrtc_wait_finish()` 带 3 秒上限（`WRTC_PROMISE_TIMEOUT_MS`）。
 *
 * ⚠️⚠️ 这个超时曾经**完全失效**（问题 #30）：`wrtc_wait_finish()` 把
 *   `CLOCK_MONOTONIC`（开机秒数，如 7200）加到 `CLOCK_REALTIME` 上，
 *   而且 deadline 在循环内重算 ⇒ 实际超时 = "2 小时 + 3 秒"。
 *   **保护存在但已损坏，比不存在更糟** —— 看代码的人看到"有超时"就不再追了。
 *   修复与验证见 `wrtc_util.c` 的注释 + `test_wrtc_util.c` 的对照组。
 *
 * @par handle_cert
 *
 * `GET /srv.crt` —— 把自签证书原文吐出来，供手机下载安装。
 * 手机访问 `https://<ip>:8000/` 时会因为自签证书报警，
 * 提供这个路由让用户"先下载安装再访问"，避免每次手动点"继续"。
 */

#include "lib/net/wrtc/wrtc_internal.h"
#include "lib/net/wrtc/wrtc_util.h"
#include "lib/net/wrtc/wrtc_json.h"
#include "lib/net/wrtc/wrtc_sdp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lib/log/cam_log.h"

/* ============================ 信令：处理 offer ============================ */

static GstWebRTCSessionDescription *sdp_parse(GstWebRTCSDPType e_type,
                                              const char *psz_sdp)
{
    GstSDPMessage               *pst_sdp = NULL;
    GstWebRTCSessionDescription *pst_desc;

    if (GST_SDP_OK != gst_sdp_message_new(&pst_sdp))
    {
        return NULL;
    }

    if (GST_SDP_OK != gst_sdp_message_parse_buffer(
                          (const guint8 *)psz_sdp, (guint)strlen(psz_sdp),
                          pst_sdp))
    {
        (void)gst_sdp_message_free(pst_sdp);
        return NULL;
    }

    /*webrtcbin 中用于创建一个 GstWebRTCSessionDescription 对象的构造函数, 返回一个新建的 GstWebRTCSessionDescription 对象 */
    pst_desc = gst_webrtc_session_description_new(e_type, pst_sdp);
    if (NULL == pst_desc)
    {
        (void)gst_sdp_message_free(pst_sdp);
        return NULL;
    }

    return pst_desc;
}

/** 等待 promise 的公共小函数（减少重复）
 * 这里用异步接口是为了实现带超时的阻塞等待，虽然gst提供gst_promise_new()用于阻塞
 * 请求，但是其不具备超时功能，只能死等
*/
static int32_t emit_and_wait(GstElement *pst_webrtc, const char *psz_signal,
                             gpointer p_arg1, gpointer p_arg2)
{
    wrtc_wait_t *pst_wait = (wrtc_wait_t *)p_arg2;
    GstPromise  *pst_promise;
    int32_t      s32_ret;

    /*GstPromise 就是 GStreamer 里的「异步回执凭证」，用来做多线程异步请求：
    我发一个请求出去，结果暂时还没有，等别的线程做完了，再把结果填回到这个 Promise 里通知我 
    另有阻塞调用的方法：gst_promise_new()
    创建后，调用 gst_promise_wait(promise)，当前线程卡住，直到生产者给结果。简单，但会卡线程，主线程慎用。
    这里的gst_promise_new_with_change_func属于异步，SDP准备好了就调用wrtc_gst_promise_done_cb*/
    pst_promise = gst_promise_new_with_change_func(wrtc_gst_promise_done_cb, pst_wait,
                                                   NULL);
    /* 触发 webrtcbin 的 action signal（比如 create-offer / create-answer / set-remote-description）*/
    g_signal_emit_by_name(pst_webrtc, psz_signal, p_arg1, pst_promise);

    s32_ret = wrtc_wait_finish(pst_wait, WRTC_PROMISE_TIMEOUT_MS);
    gst_promise_unref(pst_promise);

    return s32_ret;
}


/**
 * @brief   填一个纯文本错误响应，并返回 0（= 已处理）
 *
 * @param   pst_resp   要填的响应
 * @param   s32_status HTTP 状态码
 * @param   psz_msg    响应正文（**必须是字符串字面量或静态存储** ——
 *                     本函数不拷贝、不释放，`b_own_body` 保持 0）
 *
 * @return  固定 0（让 `http_router_match` 认为"已处理"）
 *
 * @par 为什么需要这个函数（不只是为了少写几行）
 *
 * `handle_offer()` 以前所有失败路径都 `return -1`，而
 * `http_server` 对 `-1` 的处理是"继续找静态文件，最后回 **404**"。
 *
 * 于是现场看到的是：
 *
 *     POST /api/offer   body = "not a json"    ->  404 Not Found
 *
 * 而 404 的语义是"**这个接口不存在**"。客户端/测试工程师拿到它，
 * 第一反应是"URL 写错了"或"固件版本不对"，根本不会去想
 * "body 格式不对"。**排查方向被日志误导了**。
 *
 * 正确语义：
 *   · 请求体/参数不对  → **400 Bad Request**（改客户端）
 *   · 服务端没资源     → **503**（等一会儿重试）
 *   · 服务端内部失败   → **500**（改固件 / 看日志）
 *   · 路由真的不存在   → 404（那才是 http_server 的默认行为）
 *
 * @note    ★ 返回 0 是关键。`http_router_match` 的约定是：
 *            handler 返回 0 → 用 handler 填的 resp 发出去；
 *            返回非 0 → "没处理"，继续下一个路由。
 */
static int32_t rt_reply_error(http_resp_t *pst_resp, int32_t s32_status,
                              const char *psz_msg)
{
    pst_resp->s32_status       = s32_status;
    pst_resp->psz_content_type = "text/plain";
    pst_resp->pu8_body         = (const uint8_t *)psz_msg;
    pst_resp->u32_body_len     = (uint32_t)strlen(psz_msg);
    pst_resp->b_own_body       = 0;     /* 静态存储，库不要 free */

    return 0;
}

/* ==================================================================
 * ★★ 协商上下文（仅在 wrtc_routes.c 内部可见）
 * ==================================================================
 *
 * @par 为什么要有这个结构体
 * `wrtc_negotiate()` 原本是 1089 行的单函数：12 个步骤、20 多个局部变量、
 * 一个共享的 `on_fail` 标签。拆成子函数后必须有个载体传递中间状态 ——
 * 否则每个子函数都要 10 个以上出参。
 *
 * @par ⚠️ 生命周期
 * 由 `wrtc_negotiate()` 在栈上 `memset(0)` 后创建，只在该函数返回前有效。
 * **不要**把它挂到会话上或跨线程传递。
 */
typedef struct
{
    /* ---- 入参（调用方提供）---- */
    wrtc_bridge_t *pst_bridge;
    const char    *psz_offer;       /**< offer SDP 原文 */
    uint32_t       u32_offer_len;   /**< 仅日志用 */
    char          *psz_answer_out;  /**< 出参：answer SDP 原文 */
    uint32_t       u32_answer_cap;  /**< 出参容量 */
    int32_t       *ps32_status;     /**< 出参：失败时的建议状态码 */
    const char   **ppsz_err;        /**< 出参：失败原因（静态串）*/

    /* ---- 协商途中产生的状态 ---- */
    const char                  *psz_enc;      /**< "H264" / "H265" */
    uint32_t                     u32_mline;    /**< video 的 m-line 下标 */
    uint32_t                     u32_pt;       /**< video 的 payload type */
    uint32_t                     u32_twcc_id;  /**< 对端 offer 的 TWCC extmap id（0=不支持）*/
    uint32_t                     u32_slot;     /**< 会话槽位（WRTC_MAX_SESSIONS = 无效）*/
    wrtc_session_t              *pst_sess;     /**< 新建的会话 */
    GstElement                  *pst_webrtc;   /**< 会话里的 webrtcbin */
    GstWebRTCSessionDescription *pst_offer_desc;
    GstWebRTCSessionDescription *pst_answer;
    GstWebRTCSessionDescription *pst_local;
} wrtc_neg_t;

/**
 * @brief 记下失败原因并返回 -1（子函数统一用它）
 *
 * @note 之所以做成函数：原来 12 处都是两行 `if (NULL != ps32_status) {...}`
 *       + 两行 `if (NULL != ppsz_err) {...}`，重复 48 行。
 */
static int32_t neg_fail(wrtc_neg_t *pst_neg, int32_t s32_status,
                        const char *psz_err)
{
    if (NULL != pst_neg->ps32_status) { *pst_neg->ps32_status = s32_status; }
    if (NULL != pst_neg->ppsz_err)    { *pst_neg->ppsz_err = psz_err; }
    return -1;
}

/* ==================== ① SDP 诊断 dump ==================== */

/**
 * @brief 按行过滤打印 SDP（仅 `WRTC_DUMP_SDP=1` 时被调用）
 *
 * @param psz_tag  日志前缀，`"OFFER"` / `"answer sdp"`
 * @param psz_sdp  SDP 原文
 * @param b_offer  1 = offer（多打 rid/simulcast/msid/ssrc）；0 = answer
 *
 * @note 只打关键行，ICE candidate 与 ICE 参数全跳过，不刷屏。
 * @note 为什么要看这些行：`"Answer had no codecs in common"` 这类问题
 *       只能靠 m= / rtpmap / fmtp / extmap 判断是我们选错了还是生成错了。
 */
static void neg_dump_sdp(const char *psz_tag, const char *psz_sdp,
                         int32_t b_offer)
{
    static const char *apsz_offer_only[] = {
        "a=rid:", "a=simulcast:", "a=msid:", "a=ssrc"
    };
    const char *p_line;
    uint32_t    u32_i;

    if ((NULL == psz_tag) || (NULL == psz_sdp))
    {
        return;
    }

    p_line = psz_sdp;
    while ('\0' != *p_line)
    {
        const char *p_eol = strstr(p_line, "\n");
        size_t      st_len;
        int32_t     b_hit = 0;

        if (NULL == p_eol)
        {
            p_eol = p_line + strlen(p_line);
        }
        st_len = (size_t)(p_eol - p_line);

        /* 两类 SDP 都关心的行 */
        if ((0 == strncmp(p_line, "m=", 2u)) ||
            (0 == strncmp(p_line, "a=rtpmap:", 9u)) ||
            (0 == strncmp(p_line, "a=fmtp:", 7u)) ||
            (0 == strncmp(p_line, "a=extmap:", 9u)) ||
            (0 == strncmp(p_line, "a=rtcp-fb:", 10u)))
        {
            b_hit = 1;
        }

        /* 只有 offer 才需要看的行 */
        if ((0 == b_hit) && (0 != b_offer))
        {
            for (u32_i = 0u; u32_i < (uint32_t)(sizeof(apsz_offer_only)
                                                / sizeof(apsz_offer_only[0]));
                 u32_i++)
            {
                size_t st_pre = strlen(apsz_offer_only[u32_i]);

                if (0 == strncmp(p_line, apsz_offer_only[u32_i], st_pre))
                {
                    b_hit = 1;
                    break;
                }
            }
        }

        if (0 != b_hit)
        {
            CAM_LOG("[wrtc] %s | %.*s", psz_tag, (int)st_len, p_line);
        }

        p_line = (NULL != p_eol) ? (p_eol + 1) : p_line + st_len;
    }
}

/* ==================== ② 解析 video m-line / PT / TWCC id ==================== */

/**
 * @brief 从 offer 里找出 video 的 m-line 下标、payload type、TWCC extmap id
 *
 * @return 0 = 成功；-1 = 没有可用 video m-line（已写 ps32_status = 400）
 *
 * @par 为什么 PT 和 extmap id 都不能写死
 * · PT：Chrome 的 offer 里有 10 个 H264 rtpmap，取哪个由 offer 决定。
 * · extmap id（RFC 8285 硬性要求）：answer 里同一 URI 的 id 必须与 offer
 *   **完全一致**，answerer 无权挑号。
 *
 * @par 实测踩过（2026-11-02，Firefox）
 * @code
 *   Firefox offer:  a=extmap:7 http://...transport-wide-cc-extensions-01
 *   我们写死的 :  a=extmap:3 http://...transport-wide-cc-extensions-01
 *   → "Answer changed id for extmap attribute at level 1 (7 to 3)"
 *     ⇒ 整个会话中止
 * @endcode
 * Chrome 宽容（按 answer 的 id 来）⇒ **不能因为"Chrome 能跑"就认为 SDP 对**。
 *
 * @par 没找到 TWCC 时怎么办
 * `u32_twcc_id` 保持 0 ⇒ 本会话不建 hdrext、不注入 extmap。
 * 这是正确行为：对方没声明就不该在 answer 里凭空添加。
 */
static int32_t neg_parse_video(wrtc_neg_t *pst_neg)
{
    uint32_t u32_found = 0u;

    pst_neg->psz_enc = (0 != pst_neg->pst_bridge->st_cfg.s32_is_h265)
                       ? "H265" : "H264";

    if (0 != wrtc_sdp_find_media(pst_neg->psz_offer, "video", pst_neg->psz_enc,
                                 &pst_neg->u32_mline, &pst_neg->u32_pt))
    {
        CAM_LOG_ERR("[wrtc] !! no %s video m-line in offer"
                " (browser does not support it?)", pst_neg->psz_enc);
        return neg_fail(pst_neg, 400,
                        "offer has no supported video m-line\n");
    }

    CAM_LOG("[wrtc] offer: video m-line=%u, %s payload type=%u",
            (unsigned)pst_neg->u32_mline, pst_neg->psz_enc,
            (unsigned)pst_neg->u32_pt);

    if (0 == wrtc_sdp_find_extmap_id(pst_neg->psz_offer, pst_neg->u32_mline,
                                     WRTC_TWCC_EXT_URI, &u32_found))
    {
        pst_neg->u32_twcc_id = u32_found;
        CAM_LOG("[wrtc] offer: TWCC extmap id = %u (taken from peer offer)",
                (unsigned)pst_neg->u32_twcc_id);
    }
    else
    {
        CAM_LOG("[wrtc] offer: no TWCC extmap"
                " (peer does not offer transport-cc;"
                " congestion control will be off for this session)");
    }

    return 0;
}

/* ==================== ③④ 建会话并起播 ==================== */

/**
 * @brief 回收僵尸 → 找空槽 → 建会话 → 绑定活性槽 → 管道 PLAYING
 *
 * @return 0 = 成功
 *         -1 = 失败，且 **`pst_sess` 仍为 NULL**（调用方直接返回，无需清理）
 *         -2 = 失败，但 **`pst_sess` 已创建**（调用方必须走 on_fail 回收）
 *
 * @par ★★ 为什么回收僵尸必须在建会话【之前】
 * 旧会话没被回收的话，**扬声器归属**（`u32_speaker_owner`）还在它手里
 * ⇒ 新会话 `session_build_speaker` 直接 `return -2`
 * （"该会话仍在线 —— 本会话只发不收"）。
 * 用户的感受就是"刷新一次页面，就再也听不到声音了"。
 *
 * @warning 这条纪律在 alsasink 时代就立下了（那时是"两个 alsasink 抢 ALSA
 *          设备 ⇒ set_state 失败 ⇒ 404"），换到 audio_playback 后
 *          **原因变了、顺序要求没变**。
 */
static int32_t neg_open_session(wrtc_neg_t *pst_neg)
{
    uint32_t u32_i;

    /* ---- ③ 先回收僵尸会话（腾出扬声器！）---- */
    {
        uint32_t u32_reaped = wrtc_session_reap_zombies(pst_neg->pst_bridge, 1);

        if (0u != u32_reaped)
        {
            CAM_LOG("[wrtc] reaped %u zombie session(s) before creating"
                    " new session", (unsigned)u32_reaped);
        }
    }

    /* ---- ④ 找空槽位 ---- */
    (void)pthread_mutex_lock(&pst_neg->pst_bridge->st_lock);
    for (u32_i = 0u; u32_i < WRTC_MAX_SESSIONS; u32_i++)
    {
        if (NULL == pst_neg->pst_bridge->apst_sessions[u32_i])
        {
            pst_neg->u32_slot = u32_i;
            break;
        }
    }
    pst_neg->pst_bridge->u64_offers++;
    (void)pthread_mutex_unlock(&pst_neg->pst_bridge->st_lock);

    if (pst_neg->u32_slot >= WRTC_MAX_SESSIONS)
    {
        CAM_LOG_ERR("[wrtc] !! session table full (%u) - rejected new offer",
                (unsigned)WRTC_MAX_SESSIONS);
        /* ★ 503 而不是 404：现在真的没空位（不是路由错了）*/
        return neg_fail(pst_neg, 503, "too many sessions\n");
    }

    pst_neg->pst_sess = wrtc_session_new(pst_neg->pst_bridge,
                                         pst_neg->pst_bridge->u32_next_id++,
                                         pst_neg->u32_twcc_id);
    if (NULL == pst_neg->pst_sess)
    {
        return neg_fail(pst_neg, 500, "session allocation failed\n");
    }

    (void)pthread_mutex_lock(&pst_neg->pst_bridge->st_lock);
    pst_neg->pst_bridge->apst_sessions[pst_neg->u32_slot] = pst_neg->pst_sess;
    pst_neg->pst_bridge->u32_session_count++;
    (void)pthread_mutex_unlock(&pst_neg->pst_bridge->st_lock);

    /* ★ 直接用结构体里的句柄（`wrtc_session_new` 创建时就存了）。
     *
     *   旧实现是 `wrtc_gst_find_element_by_prefix(pipeline, "webrtcbin")`
     *   —— 靠 GStreamer 的**自动命名约定**（webrtcbin0）去管道里找。
     *   那是内部约定：上游改名就可能静默返回 NULL → 这里报 500，
     *   而日志只说 "element not found"，看不出是命名变了。*/
    pst_neg->pst_webrtc = pst_neg->pst_sess->pst_webrtc;
    if (NULL == pst_neg->pst_webrtc)
    {
        CAM_LOG_ERR("[wrtc] !! session %u has no webrtcbin",
                (unsigned)pst_neg->pst_sess->u32_id);
        return -2;
    }

    /* ---- ★★ 绑定对端活性槽位（问题 #25）----
     *
     * ★ 历史上这里有个"顺序陷阱"，现在已经被**类型层面**消掉了：
     *
     *   旧实现：`u32_peer_slot` 是 calloc 出来的 **0**，而 0 是**合法下标**。
     *   喂帧线程在 `wrtc_session_new` 末尾就启动了、每 2 秒调
     *   `wrtc_stats_poll` ⇒ 若 pst_webrtc 先赋值，本会话会去写
     *   `ast_peer[0]`，也就是**别的会话**的活性槽位。
     *
     *   现在：`wrtc_session_new()` 把 `u32_peer_slot` 显式置成
     *   `WRTC_MAX_SESSIONS`（**非法下标**），轮询函数自己会拒绝。
     *   ⇒ 下面两步谁先谁后都不会出错。
     *
     * ⚠️ 但**次序仍然有意义**：必须先把槽位清零，再标成 used，
     *    否则新会话会"继承"旧会话的 u64_seen_ms / s32_valid，
     *    表现为"刚接上就被判死"或"僵尸一直不死"。*/
    memset(&pst_neg->pst_bridge->ast_peer[pst_neg->u32_slot], 0,
           sizeof(pst_neg->pst_bridge->ast_peer[pst_neg->u32_slot]));

    pst_neg->pst_bridge->ast_peer[pst_neg->u32_slot].s32_used = 1;
    pst_neg->pst_sess->u32_peer_slot = pst_neg->u32_slot;

    /* ---- ④b 管道 → PLAYING ---- */
    if (GST_STATE_CHANGE_FAILURE ==
        gst_element_set_state(pst_neg->pst_sess->pst_pipeline,
                              GST_STATE_PLAYING))
    {
        CAM_LOG_ERR("[wrtc] !! pipeline failed to reach PLAYING");
        return -2;
    }

    return 0;
}

/* ==================== ⑤ set-remote-description ==================== */

/**
 * @brief 把对端 offer 交给 webrtcbin
 *
 * @note 从这一刻起 webrtcbin 才知道对端的 m-line / codec / ICE 凭据 / DTLS 指纹。
 */
static int32_t neg_set_remote(wrtc_neg_t *pst_neg)
{
    wrtc_wait_t st_wait;

    pst_neg->pst_offer_desc = sdp_parse(GST_WEBRTC_SDP_TYPE_OFFER,
                                       pst_neg->psz_offer);
    if (NULL == pst_neg->pst_offer_desc)
    {
        CAM_LOG_ERR("[wrtc] !! offer SDP parse failed");
        return -1;
    }

    wrtc_wait_init(&st_wait);
    if (0 != emit_and_wait(pst_neg->pst_webrtc, "set-remote-description",
                           pst_neg->pst_offer_desc, &st_wait))
    {
        CAM_LOG_ERR("[wrtc] !! set-remote-description timed out");
        wrtc_wait_deinit(&st_wait);
        return -1;
    }
    wrtc_wait_deinit(&st_wait);

    CAM_LOG("[wrtc] session %u: remote description set",
            (unsigned)pst_neg->pst_sess->u32_id);

    return 0;
}

/* ==================== ⑥ 视频发送链 ==================== */

/**
 * @brief 请求 `sink_<mline>` 并链接 `pay → [capsfilter] → [pacer] → webrtcbin`
 *
 * @return 0 = 成功（或已降级）；-1 = 失败
 *
 * @par 两个可选元素各自解决一个独立问题
 * · **capsfilter**：把 `extmap-N` 注入下游 caps。
 *   没有它，`rtpsession` 的 `send_ext_id` 保持 0
 *   ⇒ `rtp_twcc_manager_send_packet()` 直接 return
 *   ⇒ 不记录发送历史 ⇒ `gst-twcc-stats` 恒为 NULL。
 *
 * · **pacer**：按目标码率把包摊开。
 *   没有它，一帧的 4 个 RTP 包在几微秒内连喷（实测 `rtp_lag = -805ms`
 *   恒定、`appsrc_backlog` 仅 8KB），TWCC 测出的延迟梯度反映的是
 *   **我们自己的发包模型**而不是网络。
 *
 * @par ★★ 链接顺序：**从下游往上游链**（先接 `… → webrtcbin`）
 *
 * @par 为什么不能上游优先
 * `pay → capsfilter` 一旦接好，上游立刻就能推数据（喂帧线程从会话创建起
 * 就一直在灌 appsrc）。若此刻下游还没接上，第一次 `gst_pad_push` 返回
 * `GST_FLOW_NOT_LINKED`，整条上游就此停摆 —— 而日志里**没有任何报错**
 * （那是正常流返回码）。实测症状：`appsrc` 积压到 MB 级、画面完全出不来。
 *
 * @code
 *   pay.src → cf.sink   cf.src → pacer.sink   pacer.src → webrtc.sink_N
 *      (③)                (②)                     (①)
 * @endcode
 *
 * @par 为什么 pacer 放在 capsfilter **之后**（更靠下游）
 * 延迟的每一个包都是**已经定型的最终 RTP 包**，不需要关心上游还做了什么
 * （RED/FEC/加密）。capsfilter 负责给 caps 打 extmap 标记，越靠近 pay 越直观。
 */
static int32_t neg_link_video(wrtc_neg_t *pst_neg)
{
    wrtc_session_t *pst_sess = pst_neg->pst_sess;
    GstElement     *pst_pay  = NULL;
    GstPad         *pst_sink_pad = NULL;
    GstPad         *pst_pay_pad  = NULL;
    char            asz_pad[32];
    int32_t         s32_rc = -1;

    (void)snprintf(asz_pad, sizeof(asz_pad), "sink_%u",
                   (unsigned)pst_neg->u32_mline);

    /*向webrtcbin动态申请一个 request pad，用来接入一路媒体（音频 / 视频）
    webrtcbin 内部会同步创建一个 transceiver */
    pst_sink_pad = gst_element_request_pad_simple(pst_neg->pst_webrtc, asz_pad);
    if (NULL == pst_sink_pad)
    {
        /* 某些版本在 transceiver 建立后 sink pad 已存在（静态可取）*/
        pst_sink_pad = gst_element_get_static_pad(pst_neg->pst_webrtc,
                                                  asz_pad);
    }
    if (NULL == pst_sink_pad)
    {
        CAM_LOG_ERR("[wrtc] !! cannot get %s (m-line index mismatch?)", asz_pad);
        return -1;
    }

    /* ★ 用创建时存下的句柄，不按 "rtph26" 前缀猜。*/
    pst_pay = pst_sess->pst_pay_v;
    if (NULL == pst_pay)
    {
        CAM_LOG_ERR("[wrtc] !! session %u has no video payloader",
                (unsigned)pst_sess->u32_id);
        (void)gst_object_unref(pst_sink_pad);
        return -1;
    }

    /* ★ 把 offer 里的 PT 设给 payloader（不硬编码 —— 见 wrtc_sdp.h）*/
    g_object_set(pst_pay, "pt", (guint)pst_neg->u32_pt, NULL);

    pst_pay_pad = gst_element_get_static_pad(pst_pay, "src");
    if (NULL == pst_pay_pad)
    {
        CAM_LOG_ERR("[wrtc] !! pay has no src pad");
        (void)gst_object_unref(pst_sink_pad);
        return -1;
    }

    /* ---- 逐段链接（顺序即上面注释里的 ①②③）---- */
    {
        GstPad *pst_cf_sink = NULL;
        GstPad *pst_cf_src  = NULL;
        GstPad *pst_pc_sink = NULL;     /**< pacer 的 sink */
        GstPad *pst_pc_src  = NULL;     /**< pacer 的 src  */
        int32_t b_ok        = 1;

        if (NULL != pst_sess->pst_cf_twcc)
        {
            pst_cf_sink = gst_element_get_static_pad(pst_sess->pst_cf_twcc,
                                                     "sink");
            pst_cf_src  = gst_element_get_static_pad(pst_sess->pst_cf_twcc,
                                                     "src");
            if ((NULL == pst_cf_sink) || (NULL == pst_cf_src))
            {
                b_ok = 0;
            }
        }

        if ((0 != b_ok) && (0 != pst_sess->b_use_pacer))
        {
            pst_pc_sink = gst_element_get_static_pad(pst_sess->pst_pacer,
                                                     "sink");
            pst_pc_src  = gst_element_get_static_pad(pst_sess->pst_pacer,
                                                     "src");
            if ((NULL == pst_pc_sink) || (NULL == pst_pc_src))
            {
                /* ★ 拿不到 pad 就降级为探针模式，**不要**因此让会话失败 */
                CAM_LOG_ERR("[wrtc] !! session %u: pacer has no pads"
                        " - falling back to pad-probe pacing",
                        (unsigned)pst_sess->u32_id);
                pst_sess->b_use_pacer = 0;
                if (NULL != pst_pc_sink) { (void)gst_object_unref(pst_pc_sink); }
                if (NULL != pst_pc_src)  { (void)gst_object_unref(pst_pc_src);  }
                pst_pc_sink = NULL;
                pst_pc_src  = NULL;
            }
        }

        /* ---- ① 最下游那一段：最后一个 src → webrtcbin.sink_N ---- */
        if (0 != b_ok)
        {
            GstPad *pst_last_src;

            if (NULL != pst_pc_src)
            {
                pst_last_src = pst_pc_src;
            }
            else if (NULL != pst_cf_src)
            {
                pst_last_src = pst_cf_src;
            }
            else
            {
                pst_last_src = pst_pay_pad;
            }

            if (GST_PAD_LINK_OK != gst_pad_link(pst_last_src, pst_sink_pad))
            {
                CAM_LOG_ERR("[wrtc] !! -> webrtc(%s) link failed", asz_pad);
                b_ok = 0;
            }
        }

        /* ---- ② capsfilter.src → pacer.sink（若有 pacer）---- */
        if ((0 != b_ok) && (NULL != pst_pc_sink) && (NULL != pst_cf_src))
        {
            if (GST_PAD_LINK_OK != gst_pad_link(pst_cf_src, pst_pc_sink))
            {
                CAM_LOG_ERR("[wrtc] !! capsfilter -> pacer link failed");
                b_ok = 0;
            }
        }

        /* ---- ③ pay.src → capsfilter.sink（若有）或 → pacer.sink ---- */
        if (0 != b_ok)
        {
            GstPad *pst_next_sink;

            if (NULL != pst_cf_sink)
            {
                pst_next_sink = pst_cf_sink;
            }
            else
            {
                pst_next_sink = pst_pc_sink;    /* 可能为 NULL ⇒ 直连已完成 */
            }

            if (NULL != pst_next_sink)
            {
                if (GST_PAD_LINK_OK != gst_pad_link(pst_pay_pad,
                                                    pst_next_sink))
                {
                    CAM_LOG_ERR("[wrtc] !! pay -> downstream link failed");
                    b_ok = 0;
                }
            }
        }

        if (NULL != pst_cf_sink) { (void)gst_object_unref(pst_cf_sink); }
        if (NULL != pst_cf_src)  { (void)gst_object_unref(pst_cf_src); }
        if (NULL != pst_pc_sink) { (void)gst_object_unref(pst_pc_sink); }
        if (NULL != pst_pc_src)  { (void)gst_object_unref(pst_pc_src); }

        if (0 == b_ok)
        {
            goto done;
        }
    }

    CAM_LOG("[wrtc] session %u: pay ->%s webrtc(%s) linked",
            (unsigned)pst_sess->u32_id,
            (NULL != pst_sess->pst_cf_twcc) ? " capsfilter(TWCC) ->" : "",
            asz_pad);

    s32_rc = 0;

done:
    (void)gst_object_unref(pst_sink_pad);
    (void)gst_object_unref(pst_pay_pad);

    return s32_rc;
}

/* ==================== ⑥a 探针 ==================== */

/**
 * @brief 在 `pay.src` 上挂两个探针（RTP 出口统计 + TWCC 事件入口）
 *
 * @par 探针① RTP 出口（`BUFFER | BUFFER_LIST`）
 * 必须同时挂 BUFFER **和** BUFFER_LIST：`rtph264pay` 在大帧时用
 * `gst_pad_push_list()` 一次推出整帧切好的多个 RTP 包，而 BUFFER 探针
 * **不会**在 push_list 上触发 ⇒ 只挂 BUFFER 会漏掉占流量 99% 的批量推送。
 * 实测（2026-10-02）：只挂 BUFFER 时探针 10 秒仅被调用 46 次，
 * 而 RTP seq 显示同期实际发了 200+ 个包。
 *
 * @par 探针② TWCC 事件（`EVENT_UPSTREAM`）—— GCC 的唯一数据来源
 * `rtpsession` 解析完 transport-cc 反馈后会构造 `RTPTWCCPackets`
 * （`GST_EVENT_CUSTOM_UPSTREAM`）推给上游，内含每包的
 * `seqnum / local-ts / remote-ts / size / lost`。
 *
 * @warning 必须挂 `EVENT_UPSTREAM`。挂 `EVENT_DOWNSTREAM` **永远不会触发**，
 *          而且**不会有任何报错** —— 典型的静默失效。
 *
 * @note 为什么挂在 `pay.src`：webrtcbin 的 sink pad 收到后走
 *       `gst_pad_event_default()`，它会 `gst_pad_forward()` 给 **peer**，
 *       也就是 `capsfilter.src`（没有 capsfilter 时直接是 `pay.src`）。
 *       两者最终都汇聚到 `pay.src` ⇒ 这是**两种拓扑下都成立**的挂载点。
 *
 * @warning 只在 `b_cc_enabled` 时挂探针②：关着的时候连探针都不存在，
 *          保证"关掉就是真的零开销"。
 */
static void neg_attach_probes(wrtc_neg_t *pst_neg)
{
    wrtc_session_t *pst_sess = pst_neg->pst_sess;
    GstElement     *pst_pay  = pst_sess->pst_pay_v;

    if (NULL == pst_pay)
    {
        return;
    }

    /* ---- ① RTP 出口探针 ----
     * ⚠️ 必须挂 **src** pad：挂 sink pad 量到的是"喂进来"的时刻，
     *    不是"发出去"的时刻，就区分不出 pace 了。
     * ⚠️ 必须在 link **之后**挂：link 前 pad 还没激活，
     *    探针虽能挂上但可能错过开头几个 buffer。*/
    {
        GstPad *pst_out_pad = gst_element_get_static_pad(pst_pay, "src");

        if (NULL != pst_out_pad)
        {
            (void)gst_pad_add_probe(pst_out_pad,
                                    GST_PAD_PROBE_TYPE_BUFFER |
                                    GST_PAD_PROBE_TYPE_BUFFER_LIST,
                                    wrtc_video_on_rtp_out_buffer, pst_sess,
                                    NULL);
            (void)gst_object_unref(pst_out_pad);
            CAM_LOG("[wrtc] session %u: RTP egress probe attached"
                    " (buffer + buffer-list, to detect pacing)",
                    (unsigned)pst_sess->u32_id);
        }
        else
        {
            CAM_LOG_ERR("[wrtc] !! pay has no src pad (RTP probe not attached)");
        }
    }

    /* ---- ② GCC 数据入口探针 ----
     * ⚠️ 为什么还要额外取一次 pad：上面那个作用域已经 unref 了。
     *    一个 pad 可以挂多个探针，按类型过滤互不干扰。*/
    if (0 != pst_sess->b_cc_enabled)
    {
        GstPad *pst_cc_pad = gst_element_get_static_pad(pst_pay, "src");

        if (NULL != pst_cc_pad)
        {
            (void)gst_pad_add_probe(pst_cc_pad,
                                    GST_PAD_PROBE_TYPE_EVENT_UPSTREAM,
                                    wrtc_video_on_twcc_event, pst_sess, NULL);
            (void)gst_object_unref(pst_cc_pad);
            CAM_LOG("[wrtc] session %u: GCC twcc-event probe attached"
                    " (upstream RTPTWCCPackets on pay.src)",
                    (unsigned)pst_sess->u32_id);
        }
        else
        {
            CAM_LOG_ERR("[wrtc] !! session %u: cannot attach GCC probe"
                    " (pay has no src pad)", (unsigned)pst_sess->u32_id);
        }
    }

    /* ---- ③ 内部链路 TWCC 扩展探针（诊断）----
     *
     * ⚠️ **不能在这里挂**（实测 `hooked 0 probe(s)`）。
     *   webrtcbin 的内部链路是在 `_connect_input_stream()` 里动态创建的，
     *   而那个函数由 **sink pad 的 CAPS 事件**触发；sink pad 上的探针
     *   在 create-answer 完成前是 block 状态（`pad->block_id`），
     *   ⇒ 此刻 `rtpredenc` / `rtpfunnel` 还不存在，遍历找不到。
     *   ⇒ 已挪到 set-local-description 之后（见 neg_attach_internal_probes）。*/
}

/* ==================== ⑥b 音频发送链 ==================== */

/**
 * @brief 解析音频 m-line/PT 并链接 `rtpopuspay → webrtcbin`
 *
 * @return 0 = 成功或合法跳过（视频-only 会话）；-1 = 链接失败（不致命）
 *
 * @note ★ 与视频完全同源的做法：下标和 PT 都从 offer 解析，绝不硬编码。
 * @note ★ offer 里没有 audio（例如网页只 addTransceiver('video')）
 *       只打一行日志 —— 这是合法场景，纯视频监控，不是错误。
 * @warning ⚠️ 必须插在 create-answer【之前】：webrtcbin 生成 answer 时
 *          要依据"哪个 m-line 已经接了发送元素"来决定 direction，
 *          晚链会得到 direction=inactive 的 answer。
 */
static int32_t neg_link_audio(wrtc_neg_t *pst_neg)
{
    wrtc_session_t *pst_sess = pst_neg->pst_sess;
    uint32_t        u32_ml_a = 0u;
    uint32_t        u32_pt_a = 0u;
    GstPad         *pst_pad_a = NULL;
    GstPad         *pst_src_a = NULL;
    char            asz_pad[32];

    if (NULL == pst_sess->pst_appsrc_a)
    {
        return 0;       /* 本会话没建音频分支 */
    }

    if (0 != wrtc_sdp_find_media(pst_neg->psz_offer, "audio", "opus",
                                 &u32_ml_a, &u32_pt_a))
    {
        CAM_LOG("[wrtc] session %u: no Opus audio in offer"
                " - video-only session", (unsigned)pst_sess->u32_id);
        return 0;
    }

    (void)snprintf(asz_pad, sizeof(asz_pad), "sink_%u", (unsigned)u32_ml_a);

    pst_pad_a = gst_element_request_pad_simple(pst_neg->pst_webrtc, asz_pad);
    if (NULL == pst_pad_a)
    {
        pst_pad_a = gst_element_get_static_pad(pst_neg->pst_webrtc, asz_pad);
    }
    if (NULL == pst_pad_a)
    {
        CAM_LOG_ERR("[wrtc] !! audio: cannot get %s"
                " (audio m-line index mismatch?)", asz_pad);
        return -1;
    }

    g_object_set(pst_sess->pst_pay_a, "pt", (guint)u32_pt_a, NULL);
    pst_src_a = gst_element_get_static_pad(pst_sess->pst_pay_a, "src");

    if ((NULL == pst_src_a) ||
        (GST_PAD_LINK_OK != gst_pad_link(pst_src_a, pst_pad_a)))
    {
        CAM_LOG_ERR("[wrtc] !! audio rtpopuspay -> webrtc(%s) link failed",
                asz_pad);
    }
    else
    {
        pst_sess->b_has_audio  = 1;
        pst_sess->u32_ml_audio = u32_ml_a;
        pst_sess->u32_pt_audio = u32_pt_a;
        CAM_LOG("[wrtc] session %u: rtpopuspay -> webrtc(%s) linked"
                " (pt=%u, %uch@%uHz, RTP clock %uHz)",
                (unsigned)pst_sess->u32_id, asz_pad, (unsigned)u32_pt_a,
                (unsigned)pst_neg->pst_bridge->st_cfg.u32_audio_channels,
                (unsigned)pst_neg->pst_bridge->st_cfg.u32_audio_rate,
                (unsigned)WRTC_AUDIO_RTP_CLOCK);
    }

    if (NULL != pst_src_a) { (void)gst_object_unref(pst_src_a); }
    (void)gst_object_unref(pst_pad_a);

    /* ★★ 把 audio transceiver 显式改成 SENDRECV
     *
     * @par 为什么必须显式设而不能指望 webrtcbin 自动推断
     * webrtcbin 生成 answer 时，判断"这条 m-line 是发还是收"的依据是
     * **本地有没有 pad 被链接**。
     * 我们的接收侧（rtpopusdepay）要等 `pad-added` 回调才能链接到
     * webrtcbin 的 src pad，而那个回调**跑在 GMainLoop 线程里、相对
     * HTTP 线程是异步的** —— 很可能在我们 create-answer 时还没执行。
     * 结果：answer 被写成 `a=sendonly`，浏览器据此**根本不会发送麦克风**
     * （表现为：本地麦克风采集正常，但板子一个包都收不到）。
     *
     * ★ 只要扬声器下行建好了，就声明我们既发也收。
     *   即使此刻 src pad 还没接上，晚一点 pad-added 再补链接也来得及。*/
    if (0 != pst_sess->b_speaker_owned)
    {
        GstWebRTCRTPTransceiver *pst_tc = NULL;

        g_signal_emit_by_name(pst_neg->pst_webrtc, "get-transceiver",
                              (guint)u32_ml_a, &pst_tc);
        if (NULL != pst_tc)
        {
            g_object_set(pst_tc, "direction",
                         GST_WEBRTC_RTP_TRANSCEIVER_DIRECTION_SENDRECV, NULL);
            (void)gst_object_unref(pst_tc);
            CAM_LOG("[wrtc] session %u: audio transceiver(mline=%u)"
                    " -> SENDRECV (device will receive mic)",
                    (unsigned)pst_sess->u32_id, (unsigned)u32_ml_a);
        }
        else
        {
            CAM_LOG_ERR("[wrtc] !! session %u: cannot get audio transceiver"
                    " (mline=%u) - browser may never send mic",
                    (unsigned)pst_sess->u32_id, (unsigned)u32_ml_a);
        }
    }

    return 0;
}

/* ==================== ⑦ create-answer（含 TWCC extmap 注入）==================== */

/**
 * @brief 生成 answer；必要时注入 TWCC extmap 后**重新**生成
 *
 * @return 0 = 成功（`pst_neg->pst_answer` 已填）；-1 = 失败
 *
 * @par TWCC 注入链路（缺任何一环都静默失效，且全程无报错）
 * @code
 *   rtphdrexttwcc 挂到 pay                 ← wrtc_session.c（能写序号）
 *   extmap-N 进 transceiver 的 caps         ← 本函数
 *   webrtcbin 收集 extmap → answer 带 a=extmap:N
 *   浏览器据此算到达时间差 → 回 transport-cc 反馈
 *   rtpsession 解析 → 逐包事件 → wrtc_gcc_on_packets()
 * @endcode
 *
 * @par ⚠️⚠️ 为什么必须"先生成一次 answer，再重来"
 * 视频 transceiver **在 create-answer 之前不存在**。
 * 实测：`get-transceivers` 那时只返回 1 个（mline=0 的音频），
 * 视频那条要等 create-answer 走完才被创建。
 * 所以在链接视频链之后、create-answer 之前设 `codec-preferences` 必然拿不到对象。
 *
 * 多花一次 create-answer（实测 <30ms）换"确定能设上"是值得的 ——
 * 而且第二次的 answer 才是我们真正发出去的那份。
 *
 * @par ⚠️ 为什么不用 `gst_pad_set_caps(pay_src, caps)`（试过，必然失败）
 * 它对 src pad 的实现是「往下游 push CAPS 事件」。此刻管道还在 READY，
 * 事件被拒 ⇒ 永远返回 FALSE。
 *
 * @par ⚠️ 为什么也不用 `gst_pad_query_caps(pay_src)`
 * link 之后该查询会往**下游传播**，返回 webrtcbin 的意见
 * （`media=video, payload=[0,127]`），**丢了 encoding-name=H264** ⇒ pay 不认。
 * 而且 pay 的 `getcaps` 只返回模板 caps，它**不会**因为 `add-extension`
 * 就自动往 caps 里加 extmap。
 *
 * @par ★ 唯一正确入口：transceiver 的 `codec-preferences`
 * webrtcbin 生成 SDP 走 `sdp_media_from_transceiver()`
 * → `_find_codec_preferences()`，而它**第一优先**读 `trans->codec_preferences`。
 */
static int32_t neg_create_answer(wrtc_neg_t *pst_neg)
{
    wrtc_session_t *pst_sess = pst_neg->pst_sess;
    GstElement     *pst_webrtc = pst_neg->pst_webrtc;
    wrtc_answer_ctx_t st_ans;

    /* ---- 第一次 create-answer ---- */
    (void)memset(&st_ans, 0, sizeof(st_ans));
    wrtc_wait_init(&st_ans.st_wait);
    {
        GstPromise *pst_promise = gst_promise_new_with_change_func(
                                      wrtc_gst_answer_created_cb, &st_ans, NULL);

        g_signal_emit_by_name(pst_webrtc, "create-answer", NULL, pst_promise);
        if (0 != wrtc_wait_finish(&st_ans.st_wait, WRTC_PROMISE_TIMEOUT_MS))
        {
            CAM_LOG_ERR("[wrtc] !! create-answer timed out");
            gst_promise_unref(pst_promise);
            wrtc_wait_deinit(&st_ans.st_wait);
            return -1;
        }
        gst_promise_unref(pst_promise);
    }
    wrtc_wait_deinit(&st_ans.st_wait);

    pst_neg->pst_answer = st_ans.pst_answer;
    if (NULL == pst_neg->pst_answer)
    {
        CAM_LOG_ERR("[wrtc] !! create-answer returned no answer (offer rejected?)");
        return -1;
    }
    CAM_LOG("[wrtc] session %u: answer created", (unsigned)pst_sess->u32_id);

    /* ---- 无 TWCC ⇒ 到此为止，第一份 answer 就是最终结果 ---- */
    if ((0u == pst_sess->u32_twcc_ext_id) ||
        (NULL == pst_sess->pst_hdrext_twcc))
    {
        return 0;
    }

    /* ---- 注入 extmap 并重新生成 ---- */
    {
        GstWebRTCRTPTransceiver *pst_tr_v = NULL;
        GArray                  *pst_arr  = NULL;
        GstCaps                 *pst_c    = NULL;
        char                     ac_field[32];
        const char              *psz_enc_name =
            (NULL != pst_neg->psz_enc) ? pst_neg->psz_enc : "H264";
        int32_t                  s32_rc = -1;

        (void)snprintf(ac_field, sizeof(ac_field), "extmap-%u",
                       (unsigned)pst_sess->u32_twcc_ext_id);

        pst_c = gst_caps_new_simple("application/x-rtp",
                                    "media",         G_TYPE_STRING, "video",
                                    "payload",       G_TYPE_INT,
                                                     (gint)pst_neg->u32_pt,
                                    "clock-rate",    G_TYPE_INT, 90000,
                                    "encoding-name", G_TYPE_STRING,
                                                     psz_enc_name,
                                    ac_field,        G_TYPE_STRING,
                                                     WRTC_TWCC_EXT_URI,
                                    NULL);

        g_signal_emit_by_name(pst_webrtc, "get-transceivers", &pst_arr);
        if (NULL != pst_arr)
        {
            guint u32_ti;

            CAM_LOG("[wrtc] session %u: %u transceiver(s), looking for"
                    " the video one (mline=%u)",
                    (unsigned)pst_sess->u32_id, (unsigned)pst_arr->len,
                    (unsigned)pst_neg->u32_mline);

            for (u32_ti = 0u; u32_ti < pst_arr->len; u32_ti++)
            {
                GstWebRTCRTPTransceiver *pst_one =
                    g_array_index(pst_arr, GstWebRTCRTPTransceiver *, u32_ti);
                gint s32_ml   = -1;
                gint s32_kind = (gint)GST_WEBRTC_KIND_UNKNOWN;

                if (NULL == pst_one)
                {
                    continue;
                }

                /* ★★ 用 `kind` 定位，不用 `mline`。
                 *
                 * 实测：create-answer 之后 `mline` 属性**仍然是 -1**
                 * （它要等 `set-local-description` 才被赋值）。
                 * 第一次按 mline 匹配时两个 transceiver 都是 -1，
                 * 永远匹配不上，日志只有一句"no video transceiver"。
                 *
                 * `kind` 是 `GstWebRTCKind` **枚举**（不是字符串！）：
                 *   UNKNOWN=0 / AUDIO=1 / VIDEO=2
                 * ⚠️ 按 `gchar*` 读 kind 会拿到 NULL —— 也踩过。*/
                g_object_get(pst_one, "mline", &s32_ml, NULL);
                g_object_get(pst_one, "kind", &s32_kind, NULL);

                CAM_LOG("[wrtc] session %u: transceiver[%u] mline=%d kind=%d%s",
                        (unsigned)pst_sess->u32_id, (unsigned)u32_ti,
                        (int)s32_ml, (int)s32_kind,
                        ((gint)GST_WEBRTC_KIND_VIDEO == s32_kind)
                            ? "  <== video" : "");

                if (((gint)GST_WEBRTC_KIND_VIDEO == s32_kind) &&
                    (NULL == pst_tr_v))
                {
                    pst_tr_v = (GstWebRTCRTPTransceiver *)gst_object_ref(pst_one);
                }

                (void)gst_object_unref(pst_one);
            }
            g_array_free(pst_arr, TRUE);
        }
        else
        {
            CAM_LOG_ERR("[wrtc] !! session %u: get-transceivers returned NULL",
                    (unsigned)pst_sess->u32_id);
        }

        if (NULL == pst_tr_v)
        {
            CAM_LOG_ERR("[wrtc] !! session %u: no video transceiver for mline=%u"
                    " (congestion control unavailable)",
                    (unsigned)pst_sess->u32_id, (unsigned)pst_neg->u32_mline);
            /* ★ 拿不到 transceiver 不算致命：退化成"不带 TWCC 的会话" */
            gst_caps_unref(pst_c);
            return 0;
        }

        g_object_set(pst_tr_v, "codec-preferences", pst_c, NULL);
        (void)gst_object_unref(pst_tr_v);

        /* ★ 丢掉第一份 answer，重新生成 —— 第二份才带 extmap。*/
        gst_mini_object_unref(GST_MINI_OBJECT(pst_neg->pst_answer));
        pst_neg->pst_answer = NULL;

        (void)memset(&st_ans, 0, sizeof(st_ans));
        wrtc_wait_init(&st_ans.st_wait);
        {
            GstPromise *pst_p2 = gst_promise_new_with_change_func(
                                     wrtc_gst_answer_created_cb, &st_ans, NULL);

            g_signal_emit_by_name(pst_webrtc, "create-answer", NULL, pst_p2);
            if (0 != wrtc_wait_finish(&st_ans.st_wait, WRTC_PROMISE_TIMEOUT_MS))
            {
                CAM_LOG_ERR("[wrtc] !! create-answer (2nd, with extmap) timed out");
                gst_promise_unref(pst_p2);
                wrtc_wait_deinit(&st_ans.st_wait);
                gst_caps_unref(pst_c);
                return -1;
            }
            gst_promise_unref(pst_p2);
        }
        wrtc_wait_deinit(&st_ans.st_wait);

        pst_neg->pst_answer = st_ans.pst_answer;
        if (NULL == pst_neg->pst_answer)
        {
            CAM_LOG_ERR("[wrtc] !! 2nd create-answer returned no answer");
            gst_caps_unref(pst_c);
            return -1;
        }

        CAM_LOG("[wrtc] session %u: answer regenerated with extmap-%u"
                " (%s transport-wide-cc)",
                (unsigned)pst_sess->u32_id,
                (unsigned)pst_sess->u32_twcc_ext_id, psz_enc_name);

        gst_caps_unref(pst_c);
        s32_rc = 0;
        return s32_rc;
    }
}

/* ==================== ⑧⑨⑩ set-local + 等 ICE + 读 local ==================== */

/**
 * @brief 回填本地描述 → 等 ICE 收集 → 读回含全部候选的 local-description
 *
 * @return 0 = 成功（`pst_neg->pst_local` 已填）；-1 = 失败
 *
 * @note ★★ ICE 收集在 `set-local-description` **之后**才开始 ——
 *       这也是为什么 STUN/TURN 必须在管道进 PLAYING 之前设好：
 *       进了 PLAYING 后 libnice 已按旧配置开始收集，
 *       此时再设本次收集不会反映新配置。
 *
 * @note ★ 超时后**仍然继续**（返回当前已收集到的 SDP）：
 *       局域网场景几十毫秒就收集完，超时通常意味着某个候选源慢，
 *       没有必要因为一个慢候选让整个协商失败。
 */
static int32_t neg_set_local_and_gather(wrtc_neg_t *pst_neg)
{
    wrtc_wait_t st_wait;

    /* ---- ⑧ set-local-description(answer) ---- */
    wrtc_wait_init(&st_wait);
    if (0 != emit_and_wait(pst_neg->pst_webrtc, "set-local-description",
                           pst_neg->pst_answer, &st_wait))
    {
        CAM_LOG_ERR("[wrtc] !! set-local-description timed out");
        wrtc_wait_deinit(&st_wait);
        return -1;
    }
    wrtc_wait_deinit(&st_wait);

    /* ---- ⑨ 等 ICE 收集完成（非 trickle 的关键）---- */
    {
        struct timespec st_deadline;
        int32_t         b_done;

        (void)clock_gettime(CLOCK_REALTIME, &st_deadline);
        st_deadline.tv_sec += WRTC_GATHER_TIMEOUT_MS / 1000;

        (void)pthread_mutex_lock(&pst_neg->pst_sess->st_lock);
        while (0 == pst_neg->pst_sess->s32_gather_done)
        {
            if (0 != pthread_cond_timedwait(&pst_neg->pst_sess->st_cond,
                                            &pst_neg->pst_sess->st_lock,
                                            &st_deadline))
            {
                break;      /* 超时：仍然继续（见上面 @note）*/
            }
        }
        b_done = pst_neg->pst_sess->s32_gather_done;
        (void)pthread_mutex_unlock(&pst_neg->pst_sess->st_lock);

        CAM_LOG("[wrtc] session %u: ICE gathering %s (%llu candidates)",
                (unsigned)pst_neg->pst_sess->u32_id,
                (0 != b_done) ? "done"
                              : "timed out (returning current SDP anyway)",
                (unsigned long long)pst_neg->pst_sess->u64_ice_candidates);
    }

    /* ---- ⑩ 读 local-description（此时已含全部 candidate）---- */
    g_object_get(pst_neg->pst_webrtc, "local-description", &pst_neg->pst_local,
                 NULL);
    if (NULL == pst_neg->pst_local)
    {
        CAM_LOG_ERR("[wrtc] !! local-description is empty");
        return -1;
    }

    return 0;
}

/* ==================== ⑩b 内部链路探针（仅诊断）==================== */

/**
 * @brief 在 webrtcbin 内部的 `rtpredenc` / `rtpfunnel` 上挂 TWCC 扩展探针
 *
 * @warning 必须在 `set-local-description` **之后**调用。
 *          webrtcbin 的发送链路是 `_connect_input_stream()` **动态创建**的：
 * @code
 *   sink_1 → clocksync → rtpulpfecenc → rtpredenc
 *          → rtpfunnel → rtpbin.send_rtp_sink_0 → DTLS/SRTP
 * @endcode
 *          而它由 **sink pad 的 CAPS 事件**触发，该 pad 在 create-answer
 *          完成前处于 block 状态。实测：在链接阶段挂探针 →
 *          `hooked 0 probe(s)`（元素还不存在）。
 *
 * @par 要区分什么
 * 已在 pay 的 src pad 上证明扩展写进去了
 * （`[rtp_ext] pkt 1: TWCC ext id 3 PRESENT, seq=20513`）。
 * 但下游两个元素会**改写 RTP 头**（读源码确认）：
 * · `rtpredenc`：`_alloc_red_packet_and_fill_headers()` 里写着
 *   `GST_FIXME_OBJECT ("Ignoring RTP extension")` —— 重建头，只拷
 *   seq/timestamp/ssrc/csrc
 * · `rtpfunnel`：`gst_rtp_funnel_set_twcc_seqnum()` **自己**维护一份
 *   transport-wide 序号并覆盖写入
 * 若其中任一环把扩展丢掉，对端就永远不回 transport-cc，
 * 而 `gst-twcc-stats` 恒为 NULL、本地**零报错**。
 */
static void neg_attach_internal_probes(wrtc_neg_t *pst_neg)
{
    if ((0u == pst_neg->pst_sess->u32_twcc_ext_id) ||
        (NULL == getenv("WRTC_DUMP_RTP_EXT")))
    {
        return;
    }

    (void)wrtc_diag_probe_internal_ext(pst_neg->pst_sess, "rtpredenc",
                                       "rtpredenc.src");
    (void)wrtc_diag_probe_internal_ext(pst_neg->pst_sess, "rtpfunnel",
                                       "rtpfunnel.src");
}

/* ==================== ⑪ 起喂帧线程 ==================== */

/**
 * @brief 拉起媒体面唯一的主动驱动线程
 *
 * @note ★★ 这一步在「输出 answer」**之前** —— 所以 answer 交到调用者手上时，
 *       喂帧线程已经在往 appsrc 灌帧了。answer 不是启动开关，只是回执。
 */
static int32_t neg_start_feed(wrtc_neg_t *pst_neg)
{
    pst_neg->pst_sess->s32_feed_run = 1;
    if (0 != pthread_create(&pst_neg->pst_sess->st_feed_thr, NULL,
                            wrtc_video_feed_thread, pst_neg->pst_sess))
    {
        CAM_LOG_ERR("[wrtc] !! feed thread creation failed");
        pst_neg->pst_sess->s32_feed_run = 0;
        return neg_fail(pst_neg, 500, "feed thread failed\n");
    }
    pst_neg->pst_sess->s32_feed_started = 1;

    return 0;
}

/* ==================== ⑫ 序列化 answer ==================== */

/**
 * @brief 把 local-description 序列化成文本，剔除 IPv6 候选，写入出参
 *
 * @return 0 = 成功；-1 = 失败
 *
 * @warning 顺序是**硬要求**：必须在释放 `pst_local` 之前做。
 *          （曾经把清理放前面，于是 `pst_local->sdp` 变成 use-after-free
 *           —— 编译不报、运行时才随机崩。）
 *
 * @note 这里**只做拷贝，不做 JSON 转义**：转义规则属于传输层
 *       （HTTP 回 JSON、WS 也回 JSON 但封装可能不同），放进协商函数
 *       会让它无法被非 JSON 场景复用。
 *
 * @par ★★ 为什么要删掉 IPv6 ICE 候选
 * 板子在移动宽带上有一个**全局 IPv6**，手机 4G 也有 ⇒ ICE 会优先选
 * IPv6 直连，而那条路径在本环境里是**单向**的：
 * @code
 *   视频下行通（画面能出来）
 *   但 RTCP 回程全丢 ⇒ 15 秒后被看门狗判"对端已走"并回收
 *   同时对讲上行也是丢的
 * @endcode
 * 实测对照（同板子/同信令/同代码）：
 * @code
 *   IPv4 观看端: have_rb=1, seq 递增     → 一直活着
 *   手机走 IPv6: have_rb=0, seq 恒 0     → 15s 被回收
 * @endcode
 * 我们是 answerer，这些 IPv6 候选是**我们自己写进去的**，删掉后浏览器
 * 不知道板子的 v6 地址，ICE 自然退回 IPv4。
 * relay 候选（IPv4）不动 ⇒ 纯 v6 网络下仍有 TURN 兜底。
 */
static int32_t neg_build_answer_text(wrtc_neg_t *pst_neg)
{
    gchar  *psz_txt = gst_sdp_message_as_text(pst_neg->pst_local->sdp);
    int32_t s32_n;

    if (NULL == psz_txt)
    {
        CAM_LOG_ERR("[wrtc] !! SDP serialization failed");
        return neg_fail(pst_neg, 500, "sdp serialization failed\n");
    }

    s32_n = wrtc_sdp_strip_ipv6_candidates(psz_txt, pst_neg->psz_answer_out,
                                           pst_neg->u32_answer_cap);
    g_free(psz_txt);

    if (s32_n < 0)
    {
        CAM_LOG_ERR("[wrtc] !! answer SDP too large for output buffer");
        return neg_fail(pst_neg, 500, "answer sdp too large\n");
    }

    if (NULL != getenv("WRTC_DUMP_SDP"))
    {
        neg_dump_sdp("answer sdp", pst_neg->psz_answer_out, 0);
    }

    return 0;
}

/* ==================== 清理 ==================== */

/**
 * @brief 释放协商过程中持有的 SDP 对象（成功/失败两条路都要调）
 */
static void neg_release_sdp(wrtc_neg_t *pst_neg)
{
    if (NULL != pst_neg->pst_offer_desc)
    {
        gst_webrtc_session_description_free(pst_neg->pst_offer_desc);
        pst_neg->pst_offer_desc = NULL;
    }
    if (NULL != pst_neg->pst_answer)
    {
        gst_webrtc_session_description_free(pst_neg->pst_answer);
        pst_neg->pst_answer = NULL;
    }
    if (NULL != pst_neg->pst_local)
    {
        gst_webrtc_session_description_free(pst_neg->pst_local);
        pst_neg->pst_local = NULL;
    }
}

/**
 * @brief 回收半成品会话并释放槽位（仅失败路径）
 *
 * @warning 锁内只摘除，锁外才 `wrtc_session_free` ——
 *          销毁一条管道要 `set_state(NULL)` + join 喂帧线程（几十 ms），
 *          持桥锁做会把所有 HTTP 连接线程一起堵死。
 */
static void neg_drop_session(wrtc_neg_t *pst_neg)
{
    if (NULL == pst_neg->pst_sess)
    {
        return;
    }

    if (pst_neg->u32_slot < WRTC_MAX_SESSIONS)
    {
        (void)pthread_mutex_lock(&pst_neg->pst_bridge->st_lock);
        {
            pst_neg->pst_bridge->apst_sessions[pst_neg->u32_slot] = NULL;
            if (pst_neg->pst_bridge->u32_session_count > 0u)
            {
                pst_neg->pst_bridge->u32_session_count--;
            }
        }
        (void)pthread_mutex_unlock(&pst_neg->pst_bridge->st_lock);
    }

    wrtc_session_free(pst_neg->pst_sess);
    pst_neg->pst_sess = NULL;
}

/* ==================== ★ 协商主流程 ==================== */

/**
 * @brief   ★★ 纯协商：吃一个 offer SDP，吐一个 answer SDP
 *
 * @param pst_bridge       桥（要读 stream_queue / 编码格式）
 * @param psz_offer        对端 offer 的 **SDP 原文**（不是 JSON）
 * @param u32_offer_len    offer 长度（仅日志用）
 * @param psz_answer_out   出参：answer 的 **SDP 原文**（不做 JSON 转义）
 * @param u32_answer_cap   出参容量（必须 >= WRTC_SDP_MAX）
 * @param ps32_status      出参：失败时的建议状态码（400/500/503）
 * @param ppsz_err         出参：失败原因（静态字符串，可直接回给客户端）
 *
 * @return 0 = 成功（psz_answer_out 已填）；-1 = 失败（看 ps32_status）
 *
 * @par ★★ 为什么它是独立函数（而不是留在 HTTP 处理里）
 * 信令有**两条路**：
 *   ① 局域网：浏览器 HTTP POST /api/offer（板子是 server）
 *   ② 公网  ：WebSocket 转发（板子是 client，见 wrtc_ws.c）
 *
 * 两条路的**协商过程完全一样**，只是"消息怎么来、怎么回"不同。
 * 抽成一个纯函数后：
 *   · 只会有**一份**协商代码 ⇒ 修 bug 一定同时修好两条路
 *   · 可以脱离网络直接测（喂一段 SDP 进去看 answer）
 *
 * ⚠️ 这个函数**不碰 HTTP 也不碰 JSON**：JSON 转义/解析是各调用方自己的事。
 *
 * @par 会话生命周期
 * 成功时会在桥里**新建一个会话**并启动喂帧线程。
 * 失败时保证已创建的会话被回收、槽位被释放（见 neg_drop_session）。
 *
 * @par 执行流程（2026-11-18 重构：1089 行 → 编排 + 12 个子函数）
 * @code
 *   ① neg_parse_video()            找 video m-line / PT / TWCC id
 *   ② neg_open_session()           回收僵尸 → 找槽 → 建会话 → PLAYING
 *   ③ neg_set_remote()             set-remote-description(offer)
 *   ④ neg_link_video()             pay → [cf] → [pacer] → webrtcbin
 *   ⑤ neg_attach_probes()          RTP 出口探针 + TWCC 事件探针
 *   ⑥ neg_link_audio()             rtpopuspay → webrtcbin（不致命）
 *   ⑦ neg_create_answer()          create-answer（必要时重生成以带 extmap）
 *   ⑧ neg_set_local_and_gather()   set-local + 等 ICE + 读 local
 *   ⑨ neg_attach_internal_probes() 内部链路诊断探针
 *   ⑩ neg_start_feed()             拉起喂帧线程
 *   ⑪ neg_build_answer_text()      序列化 + 剔 IPv6 + 写入出参
 * @endcode
 */
int32_t wrtc_negotiate(wrtc_bridge_t *pst_bridge,
                       const char *psz_offer, uint32_t u32_offer_len,
                       char *psz_answer_out, uint32_t u32_answer_cap,
                       int32_t *ps32_status, const char **ppsz_err)
{
    wrtc_neg_t st_neg;
    int32_t    s32_rc;

    (void)memset(&st_neg, 0, sizeof(st_neg));
    st_neg.pst_bridge     = pst_bridge;
    st_neg.psz_offer      = psz_offer;
    st_neg.u32_offer_len  = u32_offer_len;
    st_neg.psz_answer_out = psz_answer_out;
    st_neg.u32_answer_cap = u32_answer_cap;
    st_neg.ps32_status    = ps32_status;
    st_neg.ppsz_err       = ppsz_err;
    st_neg.u32_slot       = WRTC_MAX_SESSIONS;   /* 无效值 = 尚未分配 */

    /* ---- 参数检查 ---- */
    if ((NULL == pst_bridge) || (NULL == psz_offer) ||
        (NULL == psz_answer_out) || (u32_answer_cap < (uint32_t)WRTC_SDP_MAX))
    {
        return neg_fail(&st_neg, 500, "internal: bad arguments\n");
    }

    if (NULL == pst_bridge->st_cfg.pst_stream_queue)
    {
        return neg_fail(&st_neg, 500, "stream queue not initialised\n");
    }

    CAM_LOG("[wrtc] negotiating offer (SDP %u bytes)", (unsigned)u32_offer_len);

    if (NULL != getenv("WRTC_DUMP_SDP"))
    {
        neg_dump_sdp("OFFER", psz_offer, 1);
    }

    /* ---- ① 解析 video m-line / PT / TWCC id ---- */
    if (0 != neg_parse_video(&st_neg))
    {
        return -1;      /* 会话还没建，无需清理 */
    }

    /* ---- ② 建会话 → PLAYING ---- */
    s32_rc = neg_open_session(&st_neg);
    if (0 != s32_rc)
    {
        /* ⚠️ 两种失败要区分：会话没建就直接返回，建了就必须回收 */
        if (NULL == st_neg.pst_sess)
        {
            return -1;
        }
        goto on_fail;
    }

    /* ---- ③ set-remote-description ---- */
    if (0 != neg_set_remote(&st_neg))       { goto on_fail; }

    /* ---- ④ 视频发送链 ---- */
    if (0 != neg_link_video(&st_neg))       { goto on_fail; }

    /* ---- ⑤ 探针（失败不致命，内部只打日志）---- */
    neg_attach_probes(&st_neg);

    /* ---- ⑥ 音频发送链（失败只降级为纯视频，不让会话失败）---- */
    (void)neg_link_audio(&st_neg);

    /* ---- ⑦ create-answer（含 TWCC extmap 注入）---- */
    if (0 != neg_create_answer(&st_neg))    { goto on_fail; }

    /* ---- ⑧⑨⑩ set-local + 等 ICE + 读 local-description ---- */
    if (0 != neg_set_local_and_gather(&st_neg)) { goto on_fail; }

    /* ---- ⑩b 内部链路诊断探针（仅 WRTC_DUMP_RTP_EXT=1）---- */
    neg_attach_internal_probes(&st_neg);

    /* ---- ⑪ 起喂帧线程 ---- */
    if (0 != neg_start_feed(&st_neg))       { goto on_fail; }

    /* ---- ⑫ 序列化 answer ---- */
    if (0 != neg_build_answer_text(&st_neg)) { goto on_fail; }

    CAM_LOG("[wrtc] session %u ready (answer %u bytes, waiting for peer)",
            (unsigned)st_neg.pst_sess->u32_id,
            (unsigned)strlen(psz_answer_out));

    /* ★★ 交还给看门狗看管（见 wrtc_bridge.h 的 WRTC_SESS_START_GRACE_MS）：
     *    从这里开始，本函数不再碰 pst_sess，
     *    "从未连上"的计时才可以开始生效。*/
    st_neg.pst_sess->b_active = 0;

    neg_release_sdp(&st_neg);

    return 0;

on_fail:
    neg_release_sdp(&st_neg);
    neg_drop_session(&st_neg);

    /* ★ 500 而不是 404：路由命中且请求合法，失败在服务端（GStreamer）。
     *   客户端重试是合理的，而 404 会让人去改 URL。*/
    if (NULL != ps32_status) { *ps32_status = 500; }
    if (NULL != ppsz_err)    { *ppsz_err = "failed to set up media session\n"; }
    return -1;
}

/**
 * @brief   POST /api/offer —— 局域网信令（板子当 server）
 *
 * @note    公网信令走 WebSocket，见 `wrtc_ws.c`；两者共用
 *          `wrtc_negotiate()`，所以协商行为完全一致。
 *
 * @par ★ 这一层只做三件"传输相关"的事
 *   ① 从 HTTP body 里解出 JSON → 取 `sdp` 字段
 *   ② 把 answer SDP 做 JSON 转义 + 组装响应
 *   ③ 把 `wrtc_negotiate()` 的状态码翻译成 HTTP 状态
 *
 * @par ★★ 错误必须回 400/500/503，不能回 404
 *   `http_server` 收到 `return -1` 会继续走"静态文件 → 404"，
 *   而 404 的含义是"这个接口不存在"，会把排查引向"路由没注册"。
 *   详见本文件头部说明。
 */
int32_t wrtc_routes_offer(void *p_user, const http_req_t *pst_req,
                          http_resp_t *pst_resp)
{
    wrtc_bridge_t *pst_bridge = (wrtc_bridge_t *)p_user;
    const uint8_t *pu8_body   = pst_req->pu8_body;
    uint32_t       u32_body_len = pst_req->u32_body_len;
    char           asz_sdp[WRTC_SDP_MAX];
    char           asz_answer[WRTC_SDP_MAX];
    char           asz_esc[WRTC_SDP_MAX];
    char          *psz_json = NULL;
    int32_t        s32_status = 500;
    const char    *psz_err = "internal error\n";
    int32_t        s32_n;

    if (NULL == pst_bridge->st_cfg.pst_stream_queue)
    {
        return rt_reply_error(pst_resp, HTTP_STATUS_INTERNAL_ERROR,
                              "stream queue not initialised\n");
    }

    /* ---- ① 解 JSON 取 sdp ---- */
    {
        wrtc_json_t *pst_json;
        int32_t      s32_json_err = WRTC_JSON_OK;

        pst_json = wrtc_json_parse((const char *)pu8_body, &s32_json_err);
        if (NULL == pst_json)
        {
            CAM_LOG_ERR("[wrtc] !! offer body is not a JSON object"
                    " (body %u bytes, err=%d)",
                    (unsigned)u32_body_len, (int)s32_json_err);
            return rt_reply_error(pst_resp, HTTP_STATUS_BAD_REQUEST,
                                  "offer body is not a JSON object\n");
        }

        s32_n = wrtc_json_get_string(pst_json, "sdp", asz_sdp,
                                     sizeof(asz_sdp));
        wrtc_json_free(pst_json);

        if (WRTC_JSON_OK != s32_n)
        {
            CAM_LOG_ERR("[wrtc] !! cannot read \"sdp\" from offer"
                    " (body %u bytes, err=%d%s)",
                    (unsigned)u32_body_len, (int)s32_n,
                    (WRTC_JSON_ERR_TOO_LONG == s32_n)
                        ? " - SDP exceeds WRTC_SDP_MAX" : "");
            return rt_reply_error(pst_resp, HTTP_STATUS_BAD_REQUEST,
                                  "offer has no usable \"sdp\" string\n");
        }
    }

    CAM_LOG("[wrtc] received offer (body %u bytes -> SDP %u bytes)",
            (unsigned)u32_body_len, (unsigned)strlen(asz_sdp));

    /* ---- ② 协商（与公网 WebSocket 路径共用）---- */
    if (0 != wrtc_negotiate(pst_bridge, asz_sdp, (uint32_t)strlen(asz_sdp),
                            asz_answer, sizeof(asz_answer),
                            &s32_status, &psz_err))
    {
        return rt_reply_error(pst_resp, s32_status, psz_err);
    }

    /* ---- ③ 组装 JSON 响应 ---- */
    if (0 != wrtc_json_escape(asz_answer, asz_esc, sizeof(asz_esc)))
    {
        CAM_LOG_ERR("[wrtc] !! answer SDP too large to escape");
        return rt_reply_error(pst_resp, HTTP_STATUS_INTERNAL_ERROR,
                              "answer too large\n");
    }

    psz_json = (char *)malloc(WRTC_SDP_MAX + 512u);
    if (NULL == psz_json)
    {
        return rt_reply_error(pst_resp, HTTP_STATUS_INTERNAL_ERROR,
                              "out of memory\n");
    }
    s32_n = snprintf(psz_json, WRTC_SDP_MAX + 512u,
                     "{\"sdp\":\"%s\",\"type\":\"answer\"}", asz_esc);
    if ((s32_n <= 0) || ((size_t)s32_n >= (WRTC_SDP_MAX + 512u)))
    {
        CAM_LOG_ERR("[wrtc] !! response JSON assembly failed");
        free(psz_json);
        return rt_reply_error(pst_resp, HTTP_STATUS_INTERNAL_ERROR,
                              "answer too large\n");
    }

    /* ★★ `b_own_body = 1` 把 psz_json 的所有权交给 http_server。
     *    忘了设 ⇒ 每个 offer 泄漏 8 KB ⇒ 跑几小时 OOM。*/
    pst_resp->s32_status       = HTTP_STATUS_OK;
    pst_resp->psz_content_type = "application/json";
    pst_resp->pu8_body         = (const uint8_t *)psz_json;
    pst_resp->u32_body_len     = (uint32_t)strlen(psz_json);
    pst_resp->b_own_body       = 1;

    return 0;
}



/* ============================ 证书下载（HTTPS）============================ */
/* ============================ 证书下载（HTTPS）============================ */

/**
 * @brief   GET /srv.crt —— 把自签证书原文吐出来，供手机下载安装
 *
 * ★★ 为什么必须有这个路由（不是"顺手加的便利功能"）：
 *     iPhone 用自签证书时，**装成受信任根证书**是唯一可靠做法
 *     （iOS Safari 对自签证书比桌面 Chrome 严格得多，
 *      可能连"继续访问"的警告页都不给，直接拒绝）。
 *
 *     而"装证书"必须能**下载到证书文件** —— 只生成在内存里的话，
 *     用户在手机上无从下手。这就是本路由存在的全部理由。
 *
 * ★ 完整流程（iOS）：
 *     ① Safari 打开 https://<板子IP>:8000/srv.crt（会提示不安全，继续）
 *     ② 设置 → 通用 → VPN与设备管理 → 安装该描述文件
 *     ③ ★ 设置 → 通用 → 关于本机 → 证书信任设置 → 打开它
 *        （第 ③ 步最容易漏；只装不信任是没用的）
 *     ④ 之后 https://<板子IP>:8000/ 就能正常开麦
 *
 * ⚠️ 本路由在**没有 HTTPS 时也注册**（无害）——
 *    这样用户可以先从 http 下载证书，再去配 HTTPS。但正常情况下
 *    证书与 HTTPS 是一起出现的。
 */
int32_t wrtc_routes_cert(void *p_user, const http_req_t *pst_req,
                           http_resp_t *pst_resp)
{
    const char *psz_cert = (const char *)p_user;
    FILE       *pst_f;
    long        l_size;
    char       *psz_buf;

    (void)pst_req;

    if (NULL == psz_cert)
    {
        return -1;      /* 没启用 HTTPS → 交给 404 */
    }

    pst_f = fopen(psz_cert, "rb");
    if (NULL == pst_f)
    {
        CAM_LOG_ERR("[wrtc] !! cannot open certificate file %s", psz_cert);
        return -1;
    }

    if ((0 != fseek(pst_f, 0, SEEK_END)) || ((l_size = ftell(pst_f)) <= 0) ||
        (0 != fseek(pst_f, 0, SEEK_SET)))
    {
        (void)fclose(pst_f);
        return -1;
    }

    psz_buf = (char *)malloc((size_t)l_size + 1u);
    if (NULL == psz_buf)
    {
        (void)fclose(pst_f);
        return -1;
    }

    if (fread(psz_buf, 1u, (size_t)l_size, pst_f) != (size_t)l_size)
    {
        (void)fclose(pst_f);
        free(psz_buf);
        return -1;
    }
    (void)fclose(pst_f);

    psz_buf[l_size] = '\0';

    /* ★ 用 x-x509-ca-cert 而不是 text/plain：
     *   iOS Safari 会**据此直接走"安装描述文件"流程**，
     *   而 text/plain 只会显示一堆文本，用户还得自己存文件。*/
    pst_resp->s32_status       = HTTP_STATUS_OK;
    pst_resp->psz_content_type = "application/x-x509-ca-cert";
    pst_resp->pu8_body         = (const uint8_t *)psz_buf;
    pst_resp->u32_body_len     = (uint32_t)l_size;
    pst_resp->b_own_body       = 1;       /* 堆分配：所有权交给发送方 */

    CAM_LOG("[wrtc] served certificate (%ld bytes) - for installing as trusted root",
            l_size);

    return 0;
}
