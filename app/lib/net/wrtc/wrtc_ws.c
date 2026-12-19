/**
 * @file    wrtc_ws.c
 * @brief   WebSocket 信令客户端实现
 * @author  oysh
 * @date    2026-11-01
 *
 * 设计动机与已知限制见 wrtc_ws.h。
 *
 * @par 本文件用到的 libcurl WebSocket API（curl >= 7.86）
 *
 * @code
 *   curl_easy_setopt(c, CURLOPT_CONNECT_ONLY, 2L);   // 2 = WebSocket
 *   curl_easy_perform(c);                            // 完成握手（101）
 *   curl_easy_getinfo(c, CURLINFO_ACTIVESOCKET, &fd);// 拿底层 socket
 *   curl_ws_send(c, buf, len, &sent, 0, CURLWS_TEXT);
 *   curl_ws_recv(c, buf, cap, &n, &meta);            // 无数据返回 CURLE_AGAIN
 * @endcode
 *
 * ★ `curl_ws_*` 已经帮我们处理了帧头、掩码、分片、控制帧 ——
 *   手写这些是最容易出隐蔽 bug 的部分（掩码方向写反 = 服务端直接断开，
 *   且抓包看不出所以然）。
 */

#define _GNU_SOURCE

#include "lib/net/wrtc/wrtc_ws.h"

#include "lib/net/wrtc/wrtc_internal.h"
#include "lib/net/wrtc/wrtc_json.h"
#include "lib/net/wrtc/wrtc_util.h"

#include <curl/curl.h>

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/log/cam_log.h"

/* ============================ 常量 ============================ */

/** 收消息缓冲
 *
 * ★ 为什么给 128 KB：
 *   浏览器 offer 约 8 KB SDP，服务器用 JSON 包装后（SDP 里的 `\r\n`
 *   变成 `\\r\\n`，约 2 倍膨胀）≈ 16 KB。
 *   留足余量给将来的字段扩展，同时不至于浪费太多内存
 *   （板子只有 1 GB，但这只是一次性分配）。
 * ⚠️ 必须与服务端 `MAX_MSG_BYTES`(128 KB) 相当 —— 太小会截断。*/
#define WS_RECV_BUF         (128u * 1024u)

/** 发送缓冲（answer 约 8 KB，JSON 膨胀后 ~16 KB）*/
#define WS_SEND_BUF         (96u * 1024u)

/** 握手超时（秒）*/
#define WS_CONNECT_TIMEOUT_S    (10)

/** 单次 poll 的最长等待（毫秒）
 *
 * ★ 这个值决定了"停止线程"和"心跳检查"的响应粒度。
 *   100 ms 意味着 stop() 最迟 100 ms 退出，心跳检查也每 100 ms 一次。
 *   再长会让 stop 变慢，再短会空转烧 CPU。*/
#define WS_POLL_MS              (100)

/** 多久收不到任何消息就判定连接已死（毫秒）
 *
 * ★★ 为什么必须自己判：
 *   TCP"看着还在、其实已死"是最常见的故障。服务器每 20 秒发 ping，
 *   所以正常情况 20 秒内必有消息。给 60 秒（3 倍）留足余量。
 * ⚠️ 不能只靠 `curl_ws_recv` 的返回值 —— 死连接上它一直返回
 *   CURLE_AGAIN（"没数据"），永远不会报错。*/
#define WS_DEAD_MS              (60000u)

/** 未配置时的默认退避（毫秒）*/
#define WS_RETRY_MIN_DEFAULT    (1000u)
#define WS_RETRY_MAX_DEFAULT    (30000u)

/** 由 HTTP 头传 token 时的头名
 *  ★ 与服务端 `_ws_header(ws, "X-Device-Token")` 必须一致。*/
#define WS_TOKEN_HEADER         "X-Device-Token: "

/* ============================ 结构 ============================ */

struct wrtc_ws_t
{
    char            ac_url[256];
    char            ac_ca_file[256];        /**< 空串 = 不指定 CA */
    char            ac_token[128];
    char            ac_device_id[64];

    wrtc_bridge_t  *pst_bridge;

    uint32_t        u32_retry_min_ms;
    uint32_t        u32_retry_max_ms;

    pthread_t       st_thread;
    volatile int32_t s32_run;       /**< 1 = 线程应继续运行 */
    int32_t         s32_started;

    /* ---- 统计（只增不减，供日志/排障）----*/
    volatile uint64_t u64_connects;
    volatile uint64_t u64_offers;
    volatile uint64_t u64_answers;
    volatile uint64_t u64_failures;
};

/* ============================ 小工具 ============================ */

/**
 * @brief 可中断的睡眠（毫秒）
 *
 * ★ 不能用 `usleep()`：那样 `wrtc_ws_stop()` 必须等完整个退避
 *   （最长 30 秒）才能退出线程，关机会卡住。
 *   这里按 100ms 粒度检查 run 标志。
 */
static void ws_sleep_ms(wrtc_ws_t *pst_ws, uint32_t u32_ms)
{
    uint64_t u64_deadline = wrtc_now_ms() + (uint64_t)u32_ms;

    while (0 != pst_ws->s32_run)
    {
        uint64_t u64_now = wrtc_now_ms();

        if (u64_now >= u64_deadline)
        {
            break;
        }
        if ((u64_deadline - u64_now) > (uint64_t)WS_POLL_MS)
        {
            (void)poll(NULL, 0, WS_POLL_MS);
        }
        else
        {
            (void)poll(NULL, 0, (int32_t)(u64_deadline - u64_now));
        }
    }
}

/**
 * @brief 把 token 打码后放进日志
 *
 * ★★ 日志会被人整份贴出来排查（本项目 docs/问题排查记录.md 就是
 *   靠贴日志工作的）。token 一旦进日志就等于泄漏，
 *   而攻击者用它就能冒充设备连上信令服务器。
 */
static const char *ws_mask(const char *psz_in, char *psz_out, uint32_t u32_cap)
{
    size_t sz_len;

    if ((NULL == psz_in) || ('\0' == psz_in[0]))
    {
        (void)snprintf(psz_out, u32_cap, "<empty>");
        return psz_out;
    }

    sz_len = strlen(psz_in);
    if (sz_len <= 6u)
    {
        (void)snprintf(psz_out, u32_cap, "***");
    }
    else
    {
        (void)snprintf(psz_out, u32_cap, "%.3s***%s",
                       psz_in, psz_in + sz_len - 2u);
    }
    return psz_out;
}

/* ============================ 发送 ============================ */

/**
 * @brief 发一个文本帧
 *
 * @param psz_data  数据
 * @param sz_len    长度
 * @return 0 = 成功；-1 = 失败（调用方应断开重连）
 *
 * ★★ `fragsize = 0` 表示"这是一个完整消息"，不主动分片。
 *   传非 0 会进入分片模式，必须自己保证最后一片 fragsize 一致 ——
 *   写错的话服务端会一直等后续分片，表现为"消息发出去了但对方没反应"。
 */
static int32_t ws_send_raw(CURL *pst_curl, const char *psz_data, size_t sz_len)
{
    size_t   sz_sent = 0u;
    CURLcode e_rc;

    e_rc = curl_ws_send(pst_curl, psz_data, sz_len, &sz_sent, 0,
                        CURLWS_TEXT);
    if (CURLE_OK != e_rc)
    {
        CAM_LOG_ERR("[wrtc_ws] !! ws_send failed: %s", curl_easy_strerror(e_rc));
        return -1;
    }

    /* ★ 必须校验 sz_sent：curl 可能只发了一部分（缓冲区满）。
     *   不检查就会**静默丢消息**，而现象是"服务器说没收到"。*/
    if (sz_sent != sz_len)
    {
        CAM_LOG_ERR("[wrtc_ws] !! ws_send partial: %zu / %zu", sz_sent, sz_len);
        return -1;
    }

    return 0;
}

/**
 * @brief 发 `{"type":"pong","ts":<ms>}`
 */
static int32_t ws_send_pong(CURL *pst_curl, uint64_t u64_ts)
{
    char ac_buf[96];
    int32_t s32_n;

    s32_n = snprintf(ac_buf, sizeof(ac_buf),
                     "{\"type\":\"pong\",\"ts\":%llu}",
                     (unsigned long long)u64_ts);
    if (s32_n <= 0)
    {
        return -1;
    }
    return ws_send_raw(pst_curl, ac_buf, (size_t)s32_n);
}

/**
 * @brief 发 hello（连接后必须立即发）
 *
 * ★ 服务端在设备断开时会清掉注册。重连后不重新 hello，
 *   服务端就认为这个连接"身份不明"，后续 offer 不会被路由过来 ——
 *   表现是"连上了，但永远收不到 offer"。
 */
static int32_t ws_send_hello(CURL *pst_curl, const char *psz_device_id)
{
    char    ac_buf[256];
    int32_t s32_n;

    s32_n = snprintf(ac_buf, sizeof(ac_buf),
                     "{\"type\":\"hello\",\"id\":\"%s\",\"version\":\"1.0\"}",
                     psz_device_id);
    if ((s32_n <= 0) || ((size_t)s32_n >= sizeof(ac_buf)))
    {
        return -1;
    }
    return ws_send_raw(pst_curl, ac_buf, (size_t)s32_n);
}

/**
 * @brief 发 answer 或 error
 *
 * @param b_ok      1 = answer；0 = error
 * @param psz_sdp   成功时的 SDP 原文（会被 JSON 转义）
 * @param s32_status 失败时的状态码
 * @param psz_reason 失败原因
 */
static int32_t ws_send_answer(CURL *pst_curl, const char *psz_session,
                              int32_t b_ok, const char *psz_sdp,
                              int32_t s32_status, const char *psz_reason)
{
    char  *psz_buf;
    char  *psz_esc;
    int32_t s32_n;
    int32_t s32_rc;

    if (0 == b_ok)
    {
        /* error 消息很小，不需要转义 SDP */
        psz_buf = (char *)malloc(512u);
        if (NULL == psz_buf)
        {
            return -1;
        }
        s32_n = snprintf(psz_buf, 512u,
                         "{\"type\":\"error\",\"session\":\"%s\","
                         "\"status\":%d,\"reason\":\"%s\"}",
                         psz_session, (int)s32_status,
                         (NULL != psz_reason) ? psz_reason : "");
        if ((s32_n <= 0) || (s32_n >= 512))
        {
            free(psz_buf);
            return -1;
        }
        s32_rc = ws_send_raw(pst_curl, psz_buf, (size_t)s32_n);
        free(psz_buf);
        return s32_rc;
    }

    /* ---- answer：SDP 必须转义 ---- */
    if (NULL == psz_sdp)
    {
        return -1;
    }

    /* 转义后最大约为原文 2 倍（`\r\n` → `\\r\\n`） */
    psz_esc = (char *)malloc((size_t)WRTC_SDP_MAX * 2u + 8u);
    if (NULL == psz_esc)
    {
        return -1;
    }
    if (0 != wrtc_json_escape(psz_sdp, psz_esc,
                              (uint32_t)((size_t)WRTC_SDP_MAX * 2u + 8u)))
    {
        CAM_LOG_ERR("[wrtc_ws] !! answer SDP too large to escape");
        free(psz_esc);
        return -1;
    }

    psz_buf = (char *)malloc(WS_SEND_BUF);
    if (NULL == psz_buf)
    {
        free(psz_esc);
        return -1;
    }
    s32_n = snprintf(psz_buf, WS_SEND_BUF,
                     "{\"type\":\"answer\",\"session\":\"%s\","
                     "\"status\":200,\"sdp\":\"%s\"}",
                     psz_session, psz_esc);
    free(psz_esc);

    if ((s32_n <= 0) || ((size_t)s32_n >= WS_SEND_BUF))
    {
        CAM_LOG_ERR("[wrtc_ws] !! answer message too large");
        free(psz_buf);
        return -1;
    }

    s32_rc = ws_send_raw(pst_curl, psz_buf, (size_t)s32_n);
    free(psz_buf);

    return s32_rc;
}

/* ============================ 收消息处理 ============================ */

/**
 * @brief 处理一条完整的文本消息
 *
 * @return 0 = 正常；-1 = 应断开连接
 */
static int32_t ws_handle_message(wrtc_ws_t *pst_ws, CURL *pst_curl,
                                 const char *psz_msg)
{
    wrtc_json_t *pst_json;
    char         ac_type[32]    = { 0 };
    char         ac_session[64] = { 0 };
    int32_t      s32_err = WRTC_JSON_OK;

    pst_json = wrtc_json_parse(psz_msg, &s32_err);
    if (NULL == pst_json)
    {
        /* ★ 不因为一条坏消息就断开：可能是协议演进中的新消息，
         *   也可能是我们自己的解析问题。断开重连只会放大问题。*/
        CAM_LOG_ERR("[wrtc_ws] !! bad JSON from server (err=%d, %u bytes)",
                (int)s32_err, (unsigned)strlen(psz_msg));
        return 0;
    }

    if (WRTC_JSON_OK != wrtc_json_get_string(pst_json, "type", ac_type,
                                             sizeof(ac_type)))
    {
        wrtc_json_free(pst_json);
        return 0;
    }

    /* ---- welcome ---- */
    if (0 == strcmp(ac_type, "welcome"))
    {
        CAM_LOG("[wrtc_ws] <- welcome (server accepted us)");
    }
    /* ---- ping ---- */
    else if (0 == strcmp(ac_type, "ping"))
    {
        /* ★ 必须回 pong：服务端靠它判断我们还在。
         *   libcurl 在某些版本会自动回 pong，但显式回一次是零成本保险
         *   （多一个 pong 服务端也只会刷新一次存活时间）。*/
        if (0 != ws_send_pong(pst_curl, wrtc_now_ms()))
        {
            wrtc_json_free(pst_json);
            return -1;
        }
    }
    /* ---- offer：★ 核心路径 ---- */
    else if (0 == strcmp(ac_type, "offer"))
    {
        char  *psz_sdp = NULL;
        char  *psz_answer = NULL;
        int32_t s32_status = 500;
        const char *psz_reason = "internal error";
        int32_t s32_rc;

        if (WRTC_JSON_OK != wrtc_json_get_string(pst_json, "session",
                                                 ac_session,
                                                 sizeof(ac_session)))
        {
            CAM_LOG_ERR("[wrtc_ws] !! offer without session, dropped");
            wrtc_json_free(pst_json);
            return 0;
        }

        /* SDP 可能到 16 KB，必须堆分配 */
        psz_sdp = (char *)malloc((size_t)WRTC_SDP_MAX);
        if (NULL == psz_sdp)
        {
            wrtc_json_free(pst_json);
            return 0;
        }
        if (WRTC_JSON_OK != wrtc_json_get_string(pst_json, "sdp", psz_sdp,
                                                 (uint32_t)WRTC_SDP_MAX))
        {
            CAM_LOG_ERR("[wrtc_ws] !! offer without usable sdp (session %s)",
                    ac_session);
            free(psz_sdp);
            wrtc_json_free(pst_json);
            return 0;
        }

        /* ★ 先放掉 JSON —— 协商可能阻塞几秒，没必要一直占着它 */
        wrtc_json_free(pst_json);
        pst_json = NULL;

        pst_ws->u64_offers++;

        CAM_LOG("[wrtc_ws] <- offer session=%s (sdp %u bytes)",
                ac_session, (unsigned)strlen(psz_sdp));

        psz_answer = (char *)malloc((size_t)WRTC_SDP_MAX);
        if (NULL == psz_answer)
        {
            free(psz_sdp);
            return 0;
        }

        /* ★★ 与局域网 HTTP 路径**共用同一个**协商函数：
         *    只会有**一份**协商代码 ⇒ 修 bug 一定同时修好两条路。
         *    见 wrtc_internal.h 里 wrtc_negotiate() 的说明。*/
        s32_rc = wrtc_negotiate(pst_ws->pst_bridge, psz_sdp,
                                (uint32_t)strlen(psz_sdp),
                                psz_answer, (uint32_t)WRTC_SDP_MAX,
                                &s32_status, &psz_reason);
        free(psz_sdp);

        if (0 == s32_rc)
        {
            pst_ws->u64_answers++;
            if (0 != ws_send_answer(pst_curl, ac_session, 1, psz_answer,
                                    s32_status, psz_reason))
            {
                free(psz_answer);
                return -1;
            }
            CAM_LOG("[wrtc_ws] -> answer session=%s (sdp %u bytes)",
                    ac_session, (unsigned)strlen(psz_answer));
        }
        else
        {
            pst_ws->u64_failures++;
            /* ★ 必须把失败原因回给浏览器：否则前端只看到"没有 answer"，
             *   完全不知道是格式错、会话满、还是 GStreamer 挂了。*/
            (void)ws_send_answer(pst_curl, ac_session, 0, NULL,
                                 s32_status, psz_reason);
            CAM_LOG_ERR("[wrtc_ws] !! negotiation failed (session %s, status %d): %s",
                    ac_session, (int)s32_status,
                    (NULL != psz_reason) ? psz_reason : "?");
        }

        free(psz_answer);
        return 0;
    }
    /* ---- bye：浏览器离开 ---- */
    else if (0 == strcmp(ac_type, "bye"))
    {
        (void)wrtc_json_get_string(pst_json, "session", ac_session,
                                   sizeof(ac_session));
        /* ★ 现在只记日志，不回收会话。
         *   TODO: 按 session 结束对应会话（释放扬声器）。
         *   不做的话，僵尸会话要靠 15 秒活性检测兜底 ——
         *   期间扬声器一直被占（"刷新页面后没声音"的老问题）。*/
        CAM_LOG("[wrtc_ws] <- bye session=%s (viewer left)", ac_session);
    }
    else
    {
        /* ★★ 未知类型只记日志，**不断开**。
         *    协议演进时新旧版本必须能共存；一遇未知就断开，
         *    将来加个字段就会让老固件全部掉线。*/
        CAM_LOG("[wrtc_ws] <- unknown type '%s', ignored", ac_type);
    }

    if (NULL != pst_json)
    {
        wrtc_json_free(pst_json);
    }

    return 0;
}

/* ============================ 单次会话 ============================ */

/**
 * @brief 跑一次完整会话：连接 → 收发 → 断开
 *
 * @return 0 = 正常结束（收到 stop）；-1 = 连接/传输失败（应重连）
 */
static int32_t ws_session(wrtc_ws_t *pst_ws)
{
    CURL           *pst_curl;
    struct curl_slist *pst_hdrs = NULL;
    char            ac_hdr[256];
    char            ac_url[512];            /**< 拼了 role/id 的完整 URL */
    char            ac_errbuf[CURL_ERROR_SIZE];
    char            ac_masked[64];
    CURLcode        e_rc;
    long            l_code = 0;
    curl_socket_t   sock   = CURL_SOCKET_BAD;
    int32_t         s32_rc = -1;
    uint64_t        u64_last_rx;
    char           *psz_acc = NULL;         /**< 分片累积缓冲 */
    size_t          sz_acc  = 0u;

    pst_curl = curl_easy_init();
    if (NULL == pst_curl)
    {
        CAM_LOG_ERR("[wrtc_ws] !! curl_easy_init failed");
        return -1;
    }

    /* ★★ 错误详情缓冲。
     *
     * 只打 `curl_easy_strerror()` 是不够的 —— 它给的是**类别**，
     * 比如 "SSL peer certificate or SSH remote key was not OK"。
     * 这句话背后至少对应三种完全不同的原因：
     *   ① unable to get local issuer certificate  → 没有可信根/CA 路径错
     *   ② certificate subject name does not match  → 证书 SAN 不含该 host
     *   ③ self-signed certificate in chain          → 只给了叶证书
     * 排查方向完全不同，必须让 curl 自己说。
     */
    ac_errbuf[0] = '\0';
    (void)curl_easy_setopt(pst_curl, CURLOPT_ERRORBUFFER, ac_errbuf);

    /* ---- 拼 role/id query ----
     *
     * ★★ 服务端用 **URL query 的 role** 分流设备/观看者
     *    （见 signaling_server.py: dispatch()，默认 role=viewer）。
     *    只发 hello 消息是不够的：角色在 HTTP 升级请求阶段就定了，
     *    服务端不会等应用层消息再切换 —— 漏了这两个参数会表现为
     *    "连上了、握手 101 成功、然后永远收不到 welcome"，
     *    日志里服务器显示 `viewer connected ... wants device=''`。
     */
    {
        const char *psz_sep = (NULL != strchr(pst_ws->ac_url, '?')) ? "&" : "?";
        char       *psz_esc = curl_easy_escape(NULL, pst_ws->ac_device_id, 0);

        if ((int32_t)snprintf(ac_url, sizeof(ac_url), "%s%srole=device&id=%s",
                              pst_ws->ac_url, psz_sep,
                              (NULL != psz_esc) ? psz_esc : "") >=
            (int32_t)sizeof(ac_url))
        {
            CAM_LOG_ERR("[wrtc_ws] !! signaling URL too long (max %u)",
                    (unsigned)sizeof(ac_url));
            curl_free(psz_esc);
            curl_easy_cleanup(pst_curl);
            return -1;
        }
        curl_free(psz_esc);         /* ★ escape 的结果必须 curl_free，
                                     *   不是 free —— 混用会破坏堆。*/
    }

    (void)curl_easy_setopt(pst_curl, CURLOPT_URL, ac_url);
    /* ★★ CONNECT_ONLY = 2 是 WebSocket 专用值。
     *    填 1（普通 TCP 直连）会让握手根本不发生，
     *    之后 curl_ws_* 全部报错 —— 且错误信息不指向这里。*/
    (void)curl_easy_setopt(pst_curl, CURLOPT_CONNECT_ONLY, 2L);
    (void)curl_easy_setopt(pst_curl, CURLOPT_CONNECTTIMEOUT,
                           (long)WS_CONNECT_TIMEOUT_S);
    /* ★ NOSIGNAL：多线程程序里不能让 curl 用 SIGALRM 做超时
     *   （信号会投给任意线程 ⇒ 随机崩溃）。*/
    (void)curl_easy_setopt(pst_curl, CURLOPT_NOSIGNAL, 1L);
    (void)curl_easy_setopt(pst_curl, CURLOPT_USERAGENT,
                           "rv1126b-wrtc-signal/1.0");

    /* ---- TLS（仅 wss:// 需要）----
     *
     * ★ 本板 rootfs 没有 ca-certificates 包（实测：连
     *   /etc/ssl/certs/ 目录都不存在），curl 默认**没有任何信任根**。
     *   所以 wss 场景下必须显式给 CURLOPT_CAINFO，指向推上板子的
     *   服务端自签证书；否则必然
     *   `CURLE_PEER_FAILED_VERIFICATION: unable to get local issuer certificate`。
     *
     * ★ 只在 wss:// 时设。ws:// 下让 curl 保持默认配置，
     *   避免指向一个不存在的文件时 curl 报错（虽然 ws 不触发 TLS，
     *   但 curl 会在 setopt 阶段就校验路径）。
     */
    if (0 == strncmp(ac_url, "wss://", 6u))
    {
        if ('\0' != pst_ws->ac_ca_file[0])
        {
            (void)curl_easy_setopt(pst_curl, CURLOPT_CAINFO,
                                   pst_ws->ac_ca_file);
            /* ★ 显式打开校验（curl 默认就是 1，这里写出来是为了
             *   防止将来有人"为了方便"改成 0 —— 那等于把 wss 降级成
             *   只加密不认证，中间人可劫持信令里的访问码与 SDP）。*/
            (void)curl_easy_setopt(pst_curl, CURLOPT_SSL_VERIFYPEER, 1L);
            (void)curl_easy_setopt(pst_curl, CURLOPT_SSL_VERIFYHOST, 2L);
        }
    }

    if ('\0' != pst_ws->ac_token[0])
    {
        (void)snprintf(ac_hdr, sizeof(ac_hdr), "%s%s",
                       WS_TOKEN_HEADER, pst_ws->ac_token);
        pst_hdrs = curl_slist_append(pst_hdrs, ac_hdr);
        if (NULL == pst_hdrs)
        {
            curl_easy_cleanup(pst_curl);
            return -1;
        }
        (void)curl_easy_setopt(pst_curl, CURLOPT_HTTPHEADER, pst_hdrs);
    }

    CAM_LOG("[wrtc_ws] connecting to %s (device_id=%s, token=%s)",
            ac_url, pst_ws->ac_device_id,
            ws_mask(pst_ws->ac_token, ac_masked, sizeof(ac_masked)));

    /* ---- 握手（阻塞，但有 CONNECTTIMEOUT 兜底）---- */
    e_rc = curl_easy_perform(pst_curl);
    if (CURLE_OK != e_rc)
    {
        CAM_LOG_ERR("[wrtc_ws] !! connect failed: %s",
                curl_easy_strerror(e_rc));
        if ('\0' != ac_errbuf[0])
        {
            CAM_LOG("[wrtc_ws]    detail: %s", ac_errbuf);
        }
        if ((CURLE_PEER_FAILED_VERIFICATION == e_rc) ||
            (CURLE_SSL_CACERT_BADFILE == e_rc))
        {
            CAM_LOG("[wrtc_ws]    TLS: ca=%s url=%s",
                    ('\0' != pst_ws->ac_ca_file[0])
                        ? pst_ws->ac_ca_file : "(none)",
                    ac_url);
        }
        goto cleanup;
    }

    (void)curl_easy_getinfo(pst_curl, CURLINFO_RESPONSE_CODE, &l_code);
    if (101 != l_code)
    {
        /* ★ 不是 101 说明服务端**没接受**升级请求。
         *   常见原因：路径错了（返回 404）、token 被拒（403/401）。
         *   ⚠️ 这两个的排查方向完全不同，所以要把状态码打出来。*/
        CAM_LOG_ERR("[wrtc_ws] !! handshake rejected: HTTP %ld "
                "(expected 101; 404=wrong path, 401/403=bad token)", l_code);
        goto cleanup;
    }

    (void)curl_easy_getinfo(pst_curl, CURLINFO_ACTIVESOCKET, &sock);

    pst_ws->u64_connects++;
    CAM_LOG("[wrtc_ws] connected (#%llu), sending hello",
            (unsigned long long)pst_ws->u64_connects);

    if (0 != ws_send_hello(pst_curl, pst_ws->ac_device_id))
    {
        goto cleanup;
    }

    /* ---- 消息循环 ---- */
    u64_last_rx = wrtc_now_ms();
    s32_rc = 0;                     /* 从这里开始，失败也走正常清理 */

    psz_acc = (char *)malloc(WS_RECV_BUF);
    if (NULL == psz_acc)
    {
        CAM_LOG_ERR("[wrtc_ws] !! out of memory for recv buffer");
        goto cleanup;
    }

    while (0 != pst_ws->s32_run)
    {
        uint8_t        au8_buf[8192];
        size_t         sz_got = 0u;
        const struct curl_ws_frame *pst_meta = NULL;

        /* ---- 尝试收数据（可能一次收到多个帧）---- */
        for (;;)
        {
            e_rc = curl_ws_recv(pst_curl, au8_buf, sizeof(au8_buf),
                                &sz_got, &pst_meta);

            if (CURLE_AGAIN == e_rc)
            {
                break;              /* 没数据了，去 poll */
            }
            if (CURLE_OK != e_rc)
            {
                CAM_LOG_ERR("[wrtc_ws] !! ws_recv failed: %s",
                        curl_easy_strerror(e_rc));
                goto session_end;
            }

            u64_last_rx = wrtc_now_ms();

            /* ---- 控制帧 ---- */
            if (NULL != pst_meta)
            {
                if (0 != (pst_meta->flags & CURLWS_CLOSE))
                {
                    CAM_LOG("[wrtc_ws] server sent CLOSE, will reconnect");
                    goto session_end;
                }
                if (0 != (pst_meta->flags & CURLWS_PING))
                {
                    /* 显式回 pong（见 ws_handle_message 的说明）
                     * ★ 把 ping 的 payload 原样带回：RFC 6455 §5.5.3 允许
                     *   但不要求；带回的好处是链路两端能配对验证。*/
                    size_t   sz_sent = 0u;
                    CURLcode e2 = curl_ws_send(pst_curl, au8_buf,
                                               sz_got, &sz_sent, 0,
                                               CURLWS_PONG);
                    if (CURLE_OK != e2)
                    {
                        CAM_LOG_ERR("[wrtc_ws] !! pong failed: %s",
                                curl_easy_strerror(e2));
                        goto session_end;
                    }
                    continue;
                }
                if (0 != (pst_meta->flags & CURLWS_PONG))
                {
                    continue;       /* 我们自己不发 ping，忽略即可 */
                }
            }

            if (0u == sz_got)
            {
                continue;
            }

            /* ---- 累积分片 ----
             * ★ WebSocket 消息可能分多帧到达。必须攒够再解析，
             *   否则 JSON 被截断 ⇒ 解析失败 ⇒ 表现为"offer 收不到"。
             * ★ `bytesleft == 0` 表示这是最后一片。*/
            if ((sz_acc + sz_got + 1u) > (size_t)WS_RECV_BUF)
            {
                CAM_LOG_ERR("[wrtc_ws] !! message too large (%zu + %zu), dropped",
                        sz_acc, sz_got);
                sz_acc = 0u;
                continue;
            }
            (void)memcpy(psz_acc + sz_acc, au8_buf, sz_got);
            sz_acc += sz_got;

            if ((NULL != pst_meta) && (0 != pst_meta->bytesleft))
            {
                continue;           /* 还有后续分片 */
            }

            psz_acc[sz_acc] = '\0';

            /* ★ 只处理文本消息（二进制帧我们没有定义用途）*/
            if (!((NULL != pst_meta) && (0 != (pst_meta->flags & CURLWS_TEXT))))
            {
                CAM_LOG("[wrtc_ws] <- non-text frame (%zu bytes), ignored",
                        sz_acc);
            }
            else if (0 != ws_handle_message(pst_ws, pst_curl, psz_acc))
            {
                goto session_end;
            }

            sz_acc = 0u;
        }

        /* ---- 死连接检测 ---- */
        if ((wrtc_now_ms() - u64_last_rx) > (uint64_t)WS_DEAD_MS)
        {
            CAM_LOG_ERR("[wrtc_ws] !! no data for %llu ms, assuming dead",
                    (unsigned long long)(wrtc_now_ms() - u64_last_rx));
            goto session_end;
        }

        /* ---- 等待可读 ---- */
        if (CURL_SOCKET_BAD != sock)
        {
            struct pollfd st_pfd;

            st_pfd.fd      = (int)sock;
            st_pfd.events  = POLLIN;
            st_pfd.revents = 0;
            (void)poll(&st_pfd, 1, WS_POLL_MS);
        }
        else
        {
            (void)poll(NULL, 0, WS_POLL_MS);
        }
    }

session_end:
    /* 尽力给服务器发一个 close（失败无所谓）*/
    if (CURL_SOCKET_BAD != sock)
    {
        size_t   sz_sent = 0u;
        (void)curl_ws_send(pst_curl, "", 0u, &sz_sent, 0, CURLWS_CLOSE);
    }

cleanup:
    free(psz_acc);
    if (NULL != pst_hdrs)
    {
        curl_slist_free_all(pst_hdrs);
    }
    curl_easy_cleanup(pst_curl);

    return s32_rc;
}

/* ============================ 线程 ============================ */

static void *ws_thread(void *p_arg)
{
    wrtc_ws_t *pst_ws = (wrtc_ws_t *)p_arg;
    uint32_t   u32_backoff = pst_ws->u32_retry_min_ms;
    uint32_t   u32_attempt = 0u;

    CAM_LOG("[wrtc_ws] thread started (retry %u..%u ms)",
            (unsigned)pst_ws->u32_retry_min_ms,
            (unsigned)pst_ws->u32_retry_max_ms);

    while (0 != pst_ws->s32_run)
    {
        (void)ws_session(pst_ws);

        if (0 == pst_ws->s32_run)
        {
            break;
        }

        u32_attempt++;

        /* ★★ 指数退避，但**有上限**。
         *    无上限的话，断网一小时后要等几分钟才能重连 ——
         *    而用户只会觉得"设备坏了"。上限 30 秒是经验值。*/
        CAM_LOG("[wrtc_ws] disconnected; reconnecting in %u ms (attempt %u)",
                (unsigned)u32_backoff, (unsigned)u32_attempt);

        ws_sleep_ms(pst_ws, u32_backoff);

        if (u32_backoff < pst_ws->u32_retry_max_ms)
        {
            u32_backoff *= 2u;
            if (u32_backoff > pst_ws->u32_retry_max_ms)
            {
                u32_backoff = pst_ws->u32_retry_max_ms;
            }
        }
    }

    CAM_LOG("[wrtc_ws] thread exited (connects=%llu offers=%llu "
            "answers=%llu failures=%llu)",
            (unsigned long long)pst_ws->u64_connects,
            (unsigned long long)pst_ws->u64_offers,
            (unsigned long long)pst_ws->u64_answers,
            (unsigned long long)pst_ws->u64_failures);

    return NULL;
}

/* ============================ 对外接口 ============================ */

wrtc_ws_t *wrtc_ws_create(const wrtc_ws_cfg_t *pst_cfg)
{
    wrtc_ws_t *pst_ws;
    size_t     sz_url;
    size_t     sz_ca;
    size_t     sz_tok;
    size_t     sz_id;

    if ((NULL == pst_cfg) || (NULL == pst_cfg->psz_url) ||
        ('\0' == pst_cfg->psz_url[0]) || (NULL == pst_cfg->pst_bridge))
    {
        return NULL;
    }

    sz_url = strlen(pst_cfg->psz_url);
    sz_ca  = (NULL != pst_cfg->psz_ca_file) ? strlen(pst_cfg->psz_ca_file) : 0u;
    sz_tok = (NULL != pst_cfg->psz_token) ? strlen(pst_cfg->psz_token) : 0u;
    sz_id  = (NULL != pst_cfg->psz_device_id)
                 ? strlen(pst_cfg->psz_device_id) : 0u;

    if ((sz_url >= sizeof(((wrtc_ws_t *)0)->ac_url)) ||
        (sz_ca  >= sizeof(((wrtc_ws_t *)0)->ac_ca_file)) ||
        (sz_tok >= sizeof(((wrtc_ws_t *)0)->ac_token)) ||
        (sz_id  >= sizeof(((wrtc_ws_t *)0)->ac_device_id)))
    {
        CAM_LOG_ERR("[wrtc_ws] !! config string too long");
        return NULL;
    }

    if (0u == sz_id)
    {
        CAM_LOG_ERR("[wrtc_ws] !! device id is required");
        return NULL;
    }

    /* ---- 配置合理性前置检查 ----
     *
     * ★ 这两条都在**创建时**报，而不是等握手失败再猜。
     *   踩过的坑：wss 忘了给 CA，日志里只有一行
     *   `connect failed: SSL peer certificate or SSH remote key was not OK`，
     *   看起来像"服务端证书坏了"，实际是板子端没有信任根。
     */
    if (0 == strncmp(pst_cfg->psz_url, "wss://", 6u))
    {
        if (0u == sz_ca)
        {
            CAM_LOG_ERR("[wrtc_ws] !! URL is wss:// but no CA file configured");
            CAM_LOG("[wrtc_ws]    this board has NO /etc/ssl/certs bundle,");
            CAM_LOG("[wrtc_ws]    so curl has zero trust anchors => handshake "
                    "will fail with CURLE_PEER_FAILED_VERIFICATION");
            CAM_LOG("[wrtc_ws]    fix: push the server's srv.crt to the board "
                    "and set --webrtc-ws-ca / WRTC_WS_CA");
        }
        else if (0 != access(pst_cfg->psz_ca_file, R_OK))
        {
            /* ★ 存在性在这里查，不要等握手：curl 报的是
             *   `problem with the SSL CA cert (path? access rights?)`，
             *   而它会把这归到 CONNECT 失败，日志看起来像网络不通。*/
            CAM_LOG_ERR("[wrtc_ws] !! CA file not readable: %s (errno=%d)",
                    pst_cfg->psz_ca_file, errno);
        }
    }
    else if (0u != sz_ca)
    {
        CAM_LOG("[wrtc_ws] .. CA file configured but URL is not wss:// "
                "(ignored)");
    }

    pst_ws = (wrtc_ws_t *)calloc(1u, sizeof(*pst_ws));
    if (NULL == pst_ws)
    {
        return NULL;
    }

    (void)memcpy(pst_ws->ac_url, pst_cfg->psz_url, sz_url + 1u);
    if (0u != sz_ca)
    {
        (void)memcpy(pst_ws->ac_ca_file, pst_cfg->psz_ca_file, sz_ca + 1u);
    }
    if (0u != sz_tok)
    {
        (void)memcpy(pst_ws->ac_token, pst_cfg->psz_token, sz_tok + 1u);
    }
    (void)memcpy(pst_ws->ac_device_id, pst_cfg->psz_device_id, sz_id + 1u);

    pst_ws->pst_bridge         = pst_cfg->pst_bridge;
    pst_ws->u32_retry_min_ms   = (0u != pst_cfg->u32_retry_min_ms)
                                     ? pst_cfg->u32_retry_min_ms
                                     : WS_RETRY_MIN_DEFAULT;
    pst_ws->u32_retry_max_ms   = (0u != pst_cfg->u32_retry_max_ms)
                                     ? pst_cfg->u32_retry_max_ms
                                     : WS_RETRY_MAX_DEFAULT;
    if (pst_ws->u32_retry_max_ms < pst_ws->u32_retry_min_ms)
    {
        pst_ws->u32_retry_max_ms = pst_ws->u32_retry_min_ms;
    }

    /* ★ 先做一次 curl 全局初始化（幂等）。
     *   ⚠️ 不初始化就用 curl_easy_* 会得到莫名其妙的行为，
     *      而错误码指向不明确。*/
    (void)curl_global_init(CURL_GLOBAL_DEFAULT);

    return pst_ws;
}

int32_t wrtc_ws_start(wrtc_ws_t *pst_ws)
{
    if ((NULL == pst_ws) || (0 != pst_ws->s32_started))
    {
        return -1;
    }

    pst_ws->s32_run = 1;

    if (0 != pthread_create(&pst_ws->st_thread, NULL, ws_thread, pst_ws))
    {
        CAM_LOG_ERR("[wrtc_ws] !! thread creation failed");
        pst_ws->s32_run = 0;
        return -1;
    }
    pst_ws->s32_started = 1;

    return 0;
}

void wrtc_ws_stop(wrtc_ws_t *pst_ws)
{
    if (NULL == pst_ws)
    {
        return;
    }

    pst_ws->s32_run = 0;

    if (0 != pst_ws->s32_started)
    {
        (void)pthread_join(pst_ws->st_thread, NULL);
        pst_ws->s32_started = 0;
    }
}

void wrtc_ws_destroy(wrtc_ws_t *pst_ws)
{
    if (NULL == pst_ws)
    {
        return;
    }

    wrtc_ws_stop(pst_ws);
    free(pst_ws);
}
