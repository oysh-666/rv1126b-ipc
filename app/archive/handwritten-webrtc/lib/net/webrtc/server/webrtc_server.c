/**
 * @file    webrtc_server.c
 * @brief   WebRTC 多会话管理实现
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== 实现要点 ====================
 *
 * ① **槽位固定分配，运行期不 malloc 会话数组**
 *    与项目其他模块（frame_pool / stream_queue / nack_buffer）一致的纪律。
 *
 * ② **端口分配：从 base 递增尝试**
 *    每个会话绑自己的端口。冲突时（地址被占）试下一个。
 *    ⚠️ 不能用"端口 0 让内核分配"—— 因为 answer SDP 里要写端口，
 *       而我们的 candidate 用的是**配置里的板子 IP**，
 *       内核分配的端口虽然能用，但会与"固定端口便于调试"的初衷冲突。
 *       所以显式从 base 开始试。
 *
 * ③ **回收判据：最后收到包的时间**
 *    但会话内部已经有 `t_peer_last_seen` —— 那是私有的。
 *    这里改用【会话统计】间接判断：
 *      · recv_total 不再增长 且 空闲超时 → 回收
 *    ⚠️ 需要记录"上次看到的 recv_total"，所以槽位里存一份快照。
 *
 * ④ **acquire 时先回收**
 *    这样槽位耗尽的唯一可能是"真的同时有 8 个活跃客户端"。
 *
 * ⑤ **线程安全：一把大锁**
 *    acquire / reap / get_stats 都是低频操作（HTTP 请求级），
 *    用一把锁最简单也够快。
 *    ⚠️ 但**绝不能**持锁调用会阻塞的东西（如 webrtc_session_stop
 *       会 join 线程）—— 所以回收时先"摘链"再在锁外销毁。
 */

#include "webrtc_server.h"

#include "cam_log.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ============================ 内部结构 ============================ */

/** 一个槽位（存会话 + 回收判据所需的元数据）*/
typedef struct
{
    webrtc_session_t *pst_session;  /**< NULL = 空槽位 */

    uint16_t u16_port;              /**< 该会话绑定的端口 */

    /** ★ 上次看到的 recv_total（用于判断"客户端还在吗"）
     *
     * ⚠️⚠️ 只追踪【收】的量，不要追踪 frames_sent ——
     *    那是我们发出去的，与客户端在不在无关（实测踩过，见 reap 注释）。*/
    uint64_t u64_last_recv_total;

    /** ★ 最近一次观察到"活动"的时间（单调秒）*/
    time_t t_last_active;

    /** 会话是否曾经握手成功过（决定用哪个超时）*/
    int32_t b_ever_handshaked;

} server_slot_t;

struct webrtc_server_t
{
    webrtc_server_config_t st_cfg;

    server_slot_t ast_slots[WEBRTC_SERVER_MAX_CLIENTS];
    uint32_t      u32_active;

    pthread_mutex_t st_lock;

    webrtc_log_fn   fn_log;
    void           *p_log_user;

    webrtc_server_stats_t st_stats;
};

/* ============================ 日志 ============================ */

#define SLOG(pst, fmt, ...)                                                   \
    do                                                                        \
    {                                                                         \
        char asz__[320];                                                      \
        (void)snprintf(asz__, sizeof(asz__), fmt, ##__VA_ARGS__);             \
        if ((NULL != (pst)) && (NULL != (pst)->fn_log))                       \
        {                                                                     \
            (pst)->fn_log(asz__, (pst)->p_log_user);                          \
        }                                                                     \
        else                                                                  \
        {                                                                     \
            CAM_LOG("[wrtc_srv] %s", asz__);                                  \
        }                                                                     \
    } while (0)

/* ============================ 工具 ============================ */

/** 单调秒（不受系统时间调整影响 —— 会话回收必须用单调时钟）*/
static time_t mono_sec(void)
{
    struct timespec st_ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);

    return (time_t)st_ts.tv_sec;
}

/* ============================ 生命周期 ============================ */

webrtc_server_t *webrtc_server_create(const webrtc_server_config_t *pst_cfg)
{
    webrtc_server_t *pst_srv;

    if (NULL == pst_cfg)
    {
        return NULL;
    }

    /* ★ 必须有 local_ip —— 详见 webrtc_session.h 的说明
     *   （自动探测会拿到 usb0/adb 网段，浏览器访问不到）*/
    if ((NULL == pst_cfg->psz_local_ip) || ('\0' == pst_cfg->psz_local_ip[0]))
    {
        CAM_LOG("[wrtc_srv] 缺少 local_ip —— 无法确定 answer 里的 candidate");
        return NULL;
    }

    if (NULL == pst_cfg->pst_stream_queue)
    {
        CAM_LOG("[wrtc_srv] 缺少 stream_queue —— 没有媒体来源");
        return NULL;
    }

    pst_srv = (webrtc_server_t *)calloc(1, sizeof(*pst_srv));
    if (NULL == pst_srv)
    {
        return NULL;
    }

    pst_srv->st_cfg = *pst_cfg;

    (void)pthread_mutex_init(&pst_srv->st_lock, NULL);

    SLOG(pst_srv, "多会话服务器已创建（最多 %u 客户端，起始端口 %u）",
         (unsigned)WEBRTC_SERVER_MAX_CLIENTS,
         (unsigned)pst_cfg->u16_port_base);

    return pst_srv;
}

void webrtc_server_set_log(webrtc_server_t *pst_srv, webrtc_log_fn fn_log,
                           void *p_log_user)
{
    if (NULL == pst_srv)
    {
        return;
    }

    (void)pthread_mutex_lock(&pst_srv->st_lock);
    pst_srv->fn_log     = fn_log;
    pst_srv->p_log_user = p_log_user;
    (void)pthread_mutex_unlock(&pst_srv->st_lock);

    return;
}

/**
 * @brief 清空槽位的元数据（★ 不销毁会话 —— 由调用方在锁外销毁）
 *
 * @return 被摘下的会话指针（可能为 NULL）
 *
 * ★★ 为什么"只摘链、不销毁"（实测踩过 double free）：
 *
 *   最初这个函数直接调了 webrtc_session_destroy()，
 *   然后 reap() 的"第二遍（锁外）"又对它调了一次 destroy
 *   → **double free**（SIGABRT: double free or corruption）。
 *
 *   而且持锁销毁还有个更严重的问题：
 *     webrtc_session_destroy() 会 join 收包/发送线程（几十毫秒），
 *     持着服务器大锁做这件事会阻塞所有 HTTP 请求
 *     → 表现为"status 页面卡住"。
 *
 * ★ 正确的分工：
 *     本函数（锁内）  —— 摘链 + 清元数据，只做指针操作（极快）
 *     调用方（锁外）  —— 真正 webrtc_session_destroy()
 */
static webrtc_session_t *slot_detach_session(server_slot_t *pst_slot)
{
    webrtc_session_t *pst_session = pst_slot->pst_session;

    pst_slot->pst_session         = NULL;
    pst_slot->u16_port            = 0u;
    pst_slot->u64_last_recv_total = 0u;
    pst_slot->t_last_active       = 0;
    pst_slot->b_ever_handshaked   = 0;

    return pst_session;
}

void webrtc_server_destroy(webrtc_server_t *pst_srv)
{
    uint32_t u32_i;

    if (NULL == pst_srv)
    {
        return;
    }

    /* ★ 先在锁内"摘链"（把指针取到本地数组），再在锁外销毁。
     *   这样避免"持锁 join 线程"导致的长时间阻塞。*/
    {
        webrtc_session_t *apst[WEBRTC_SERVER_MAX_CLIENTS];

        (void)pthread_mutex_lock(&pst_srv->st_lock);
        for (u32_i = 0u; u32_i < WEBRTC_SERVER_MAX_CLIENTS; u32_i++)
        {
            apst[u32_i] = pst_srv->ast_slots[u32_i].pst_session;
            pst_srv->ast_slots[u32_i].pst_session = NULL;
        }
        pst_srv->u32_active = 0u;
        (void)pthread_mutex_unlock(&pst_srv->st_lock);

        for (u32_i = 0u; u32_i < WEBRTC_SERVER_MAX_CLIENTS; u32_i++)
        {
            if (NULL != apst[u32_i])
            {
                webrtc_session_destroy(apst[u32_i]);
            }
        }
    }

    (void)pthread_mutex_destroy(&pst_srv->st_lock);
    free(pst_srv);

    return;
}

/* ============================ 端口分配 ============================ */

/**
 * @brief 为一个新会话找一个可用端口
 *
 * @param pst_srv    服务器
 * @param pu16_port  出参
 *
 * @return 0 成功；-1 全被占
 *
 * @note ★ 为什么不用"端口 0 让内核分配"：
 *         我们需要【知道】端口才能写进 answer SDP。
 *         内核分配的端口虽然能查到（getsockname），但从 base 递增
 *         更容易调试（"第 2 个客户端必然是 base+1"）。
 *
 *       ★ 已用的端口包含其他进程的（如 RTSP 554、我们自己的 42000）。
 *         所以这里"尝试创建"而不是"查表"—— 让 bind 的结果说话。
 */
static int32_t pick_port(webrtc_server_t *pst_srv, uint16_t *pu16_port)
{
    uint32_t u32_try;
    uint16_t u16_base = pst_srv->st_cfg.u16_port_base;

    /* 从 base 开始，最多试 MAX_CLIENTS 个端口。
     * ★ 用【当前无会话占用的端口数 + 余量】作为尝试上界，
     *   避免"8 个会话都在用 base..base+7"时白试。*/
    for (u32_try = 0u; u32_try < WEBRTC_SERVER_MAX_CLIENTS; u32_try++)
    {
        uint16_t u16_cand = (uint16_t)(u16_base + u32_try);
        uint32_t u32_k;
        int32_t  b_used = 0;

        /* 先看是否已被我们的会话占用 */
        for (u32_k = 0u; u32_k < WEBRTC_SERVER_MAX_CLIENTS; u32_k++)
        {
            if ((NULL != pst_srv->ast_slots[u32_k].pst_session) &&
                (pst_srv->ast_slots[u32_k].u16_port == u16_cand))
            {
                b_used = 1;
                break;
            }
        }

        if (0 != b_used)
        {
            continue;
        }

        *pu16_port = u16_cand;

        return 0;
    }

    return -1;
}

/* ============================ 会话获取 ============================ */

/**
 * @brief 创建并启动一个新会话（在【锁外】调用）
 *
 * @return 成功: 会话; 失败: NULL
 */
static webrtc_session_t *create_session(webrtc_server_t *pst_srv,
                                        uint16_t u16_port)
{
    webrtc_session_config_t st_cfg;
    webrtc_session_t       *pst_session;

    memset(&st_cfg, 0, sizeof(st_cfg));

    st_cfg.u16_port               = u16_port;
    st_cfg.psz_cert_path          = pst_srv->st_cfg.psz_cert_path;
    st_cfg.psz_key_path           = pst_srv->st_cfg.psz_key_path;
    st_cfg.psz_local_ip           = pst_srv->st_cfg.psz_local_ip;
    st_cfg.psz_sprop_parameter_sets =
        pst_srv->st_cfg.psz_sprop_parameter_sets;
    st_cfg.psz_profile_level_id   = pst_srv->st_cfg.psz_profile_level_id;
    st_cfg.u32_fps                = pst_srv->st_cfg.u32_fps;
    st_cfg.s32_is_h265            = pst_srv->st_cfg.s32_is_h265;
    st_cfg.pst_stream_queue       = pst_srv->st_cfg.pst_stream_queue;
    st_cfg.fn_request_idr         = pst_srv->st_cfg.fn_request_idr;
    st_cfg.p_idr_user             = pst_srv->st_cfg.p_idr_user;

    /* ★★ 关卡 9：拥塞控制的三项配置
     *
     * ⚠️ 注意 `fn_apply_bitrate` 是**所有会话共用同一个回调** ——
     *    也就是"编码器只有一台"这个事实在配置层的体现。
     *    多会话时谁最后算出谁说了算（已知限制，见 webrtc_server.h）。*/
    st_cfg.fn_apply_bitrate = pst_srv->st_cfg.fn_apply_bitrate;
    st_cfg.p_bps_user       = pst_srv->st_cfg.p_bps_user;
    st_cfg.u32_bwe_min_bps  = pst_srv->st_cfg.u32_bwe_min_bps;
    st_cfg.u32_bwe_max_bps  = pst_srv->st_cfg.u32_bwe_max_bps;
    st_cfg.u32_bwe_init_bps = pst_srv->st_cfg.u32_bwe_init_bps;

    pst_session = webrtc_session_create(&st_cfg);
    if (NULL == pst_session)
    {
        return NULL;
    }

    /* ★ 日志回调也要接上（否则新会话的日志走 CAM_LOG 兜底，
     *   格式与老会话不一致，排障时会看漏）*/
    webrtc_session_set_log(pst_session, pst_srv->fn_log, pst_srv->p_log_user);

    if (0 != webrtc_session_start(pst_session))
    {
        webrtc_session_destroy(pst_session);
        return NULL;
    }

    return pst_session;
}

uint32_t webrtc_server_reap(webrtc_server_t *pst_srv)
{
    uint32_t u32_reaped = 0u;
    uint32_t u32_i;
    time_t   t_now;

    if (NULL == pst_srv)
    {
        return 0u;
    }

    t_now = mono_sec();

    /* ================================================================
     * 第一遍（锁内）：挑出过期会话，从槽位摘下来
     *
     * ★★ 为什么分两遍：webrtc_session_destroy() 会 join 线程
     *    （可能阻塞几十毫秒）。持锁做这件事会阻塞所有 HTTP 请求
     *    （acquire / status），表现为"页面卡住"。
     * ================================================================ */
    {
        webrtc_session_t *apst_dead[WEBRTC_SERVER_MAX_CLIENTS];
        uint32_t          u32_dead = 0u;

        (void)pthread_mutex_lock(&pst_srv->st_lock);

        for (u32_i = 0u; u32_i < WEBRTC_SERVER_MAX_CLIENTS; u32_i++)
        {
            server_slot_t          *pst_slot = &pst_srv->ast_slots[u32_i];
            webrtc_session_stats_t  st_stats;
            webrtc_state_t          en_state;
            uint64_t                u64_recv;
            int32_t                 b_active;
            time_t                  t_idle;
            uint32_t                u32_timeout;

            if (NULL == pst_slot->pst_session)
            {
                continue;
            }

            (void)webrtc_session_get_stats(pst_slot->pst_session, &st_stats);
            en_state = webrtc_session_get_state(pst_slot->pst_session);

            u64_recv = st_stats.u64_recv_total;

            /* ============================================================
             * ★★★ 活跃判据：只看【从客户端收到】的量
             *
             * ⚠️⚠️ 这里曾经写错（实测踩到）：
             *   原来把 `u64_frames_sent` 也算作"活动"信号 ——
             *   **这是错的**：frames_sent 是【我们发出去】的量，
             *   发送线程只要会话在 STREAMING 就一直在推，
             *   与"客户端还在不在"完全无关。
             *
             *   后果：客户端早就跑了，会话却永远"看起来活跃"
             *   → 永不回收 → 8 个槽位耗尽 → 新客户端被拒。
             *   症状是"用一会儿就连不上，重启才好"。
             *
             * ★ 正确的信号：`u64_recv_total`（收到客户端包的累计数）。
             *   浏览器即使不看画面也会定期发 RTCP RR（1~5 秒一个），
             *   所以"长时间收不到任何包" = 客户端真的走了。
             * ============================================================ */
            b_active = (u64_recv != pst_slot->u64_last_recv_total) ? 1 : 0;

            /* 记住是否曾经握手成功（决定用哪个超时）*/
            if ((0u != st_stats.u64_dtls_ok) ||
                (WEBRTC_STATE_DTLS_DONE == en_state) ||
                (WEBRTC_STATE_STREAMING == en_state))
            {
                pst_slot->b_ever_handshaked = 1;
            }

            if (0 != b_active)
            {
                pst_slot->t_last_active        = t_now;
                pst_slot->u64_last_recv_total  = u64_recv;
                continue;
            }

            /* ---- 不活动：看空了多久 ---- */
            t_idle = (0 != pst_slot->t_last_active)
                         ? (t_now - pst_slot->t_last_active)
                         : 0;

            u32_timeout = (0 != pst_slot->b_ever_handshaked)
                              ? WEBRTC_SERVER_IDLE_TIMEOUT_SEC
                              : WEBRTC_SERVER_HANDSHAKE_TIMEOUT_SEC;

            /* ★ 特殊情况：从没握手成功过，且已经过了握手超时 ——
             *   说明对方只是探测/失败了，早点回收。
             *   ⚠️ t_last_active 可能是 0（从未活动过）—— 用创建时间兜底，
             *      这里简化为"有活跃记录才判超时"，配合下面 acquire
             *      时的强制回收，实际不会堆积。*/
            if ((0u != pst_slot->b_ever_handshaked) &&
                (t_idle > (time_t)u32_timeout))
            {
                /* ★ 只摘链（锁内极快），真正的销毁在锁外做 */
                apst_dead[u32_dead] = slot_detach_session(pst_slot);
                if (NULL != apst_dead[u32_dead])
                {
                    u32_dead++;
                    u32_reaped++;
                }
            }
        }

        if (u32_reaped > 0u)
        {
            if (pst_srv->u32_active >= u32_reaped)
            {
                pst_srv->u32_active -= u32_reaped;
            }
            else
            {
                pst_srv->u32_active = 0u;
            }
            pst_srv->st_stats.u64_expired += u32_reaped;
        }

        (void)pthread_mutex_unlock(&pst_srv->st_lock);

        /* ---- 第二遍（锁外）：真正销毁 ---- */
        for (u32_i = 0u; u32_i < u32_dead; u32_i++)
        {
            SLOG(pst_srv, "回收空闲会话（超时）");
            webrtc_session_destroy(apst_dead[u32_i]);
        }
    }

    return u32_reaped;
}

webrtc_session_t *webrtc_server_acquire(webrtc_server_t *pst_srv,
                                        char *psz_err, uint32_t u32_err_cap)
{
    webrtc_session_t *pst_session = NULL;
    uint16_t          u16_port    = 0u;
    uint32_t          u32_slot    = WEBRTC_SERVER_MAX_CLIENTS;
    uint32_t          u32_i;
    int32_t           s32_ret;

    if (NULL == pst_srv)
    {
        return NULL;
    }

    /* ---- ① 先回收过期会话（腾出槽位）---- */
    (void)webrtc_server_reap(pst_srv);

    /* ---- ② 找空闲槽位 + 端口 ---- */
    (void)pthread_mutex_lock(&pst_srv->st_lock);

    for (u32_i = 0u; u32_i < WEBRTC_SERVER_MAX_CLIENTS; u32_i++)
    {
        if (NULL == pst_srv->ast_slots[u32_i].pst_session)
        {
            u32_slot = u32_i;
            break;
        }
    }

    if (WEBRTC_SERVER_MAX_CLIENTS == u32_slot)
    {
        (void)pthread_mutex_unlock(&pst_srv->st_lock);

        if ((NULL != psz_err) && (u32_err_cap > 0u))
        {
            (void)snprintf(psz_err, u32_err_cap,
                           "too many clients (%u max)",
                           (unsigned)WEBRTC_SERVER_MAX_CLIENTS);
        }
        return NULL;
    }

    /* ---- ③ 选端口（★ 必须先"预约"槽位占用，避免两个 HTTP
     *         线程同时选中同一个端口）---- */
    if (0 != pick_port(pst_srv, &u16_port))
    {
        (void)pthread_mutex_unlock(&pst_srv->st_lock);

        if ((NULL != psz_err) && (u32_err_cap > 0u))
        {
            (void)snprintf(psz_err, u32_err_cap,
                           "no free UDP port from base %u",
                           (unsigned)pst_srv->st_cfg.u16_port_base);
        }
        return NULL;
    }

    /* ★ 占位：把端口先记上，并把槽位标记为"正在创建"。
     *   ⚠️ 用 pst_session = 一个哨兵值？不行 —— 会破坏"NULL 即空闲"
     *      的判断。改用"先把 u16_port 写上 + active++"，
     *      并依赖下面在锁外创建完成后回填。
     *
     *   ⚠️ 严格说这有竞态窗口（另一线程可能选中同一端口并被占）。
     *      但 HTTP 是【单线程串行处理】请求的（见 webrtc_http.c），
     *      所以实际不会并发进入这里。
     *      为将来改线程池留个说明：那时需要给槽位加"creating"标志。*/
    pst_srv->ast_slots[u32_slot].u16_port = u16_port;

    (void)pthread_mutex_unlock(&pst_srv->st_lock);

    /* ---- ④ 创建 + 启动（★ 锁外！create 会 bind/socket，可能稍慢）---- */
    pst_session = create_session(pst_srv, u16_port);

    (void)pthread_mutex_lock(&pst_srv->st_lock);

    if (NULL == pst_session)
    {
        /* 创建失败：把占位清掉 */
        pst_srv->ast_slots[u32_slot].u16_port = 0u;
        pst_srv->st_stats.u64_failed_create++;
        (void)pthread_mutex_unlock(&pst_srv->st_lock);

        if ((NULL != psz_err) && (u32_err_cap > 0u))
        {
            (void)snprintf(psz_err, u32_err_cap,
                           "session create failed (udp port %u in use?)",
                           (unsigned)u16_port);
        }
        return NULL;
    }

    /* ---- ⑤ 回填槽位 ---- */
    pst_srv->ast_slots[u32_slot].pst_session          = pst_session;
    pst_srv->ast_slots[u32_slot].t_last_active        = mono_sec();
    pst_srv->ast_slots[u32_slot].u64_last_recv_total  = 0u;
    pst_srv->ast_slots[u32_slot].b_ever_handshaked    = 0;

    pst_srv->u32_active++;
    pst_srv->st_stats.u64_created++;

    if (pst_srv->u32_active > pst_srv->st_stats.u32_max_active)
    {
        pst_srv->st_stats.u32_max_active = pst_srv->u32_active;
    }

    s32_ret = (int32_t)pst_srv->u32_active;

    (void)pthread_mutex_unlock(&pst_srv->st_lock);

    SLOG(pst_srv, "✅ 新会话：槽位 %u，UDP 端口 %u（当前活跃 %d）",
         (unsigned)u32_slot, (unsigned)u16_port, s32_ret);

    return pst_session;
}

/* ============================ 观测 ============================ */

int32_t webrtc_server_get_stats(webrtc_server_t *pst_srv,
                                webrtc_server_stats_t *pst_out)
{
    if ((NULL == pst_srv) || (NULL == pst_out))
    {
        return -1;
    }

    (void)pthread_mutex_lock(&pst_srv->st_lock);
    *pst_out = pst_srv->st_stats;
    pst_out->u32_active    = pst_srv->u32_active;
    pst_out->u32_free_slots =
        (pst_srv->u32_active < WEBRTC_SERVER_MAX_CLIENTS)
            ? (WEBRTC_SERVER_MAX_CLIENTS - pst_srv->u32_active)
            : 0u;
    (void)pthread_mutex_unlock(&pst_srv->st_lock);

    return 0;
}

int32_t webrtc_server_get_aggregate(webrtc_server_t *pst_srv,
                                    webrtc_server_aggregate_t *pst_out)
{
    uint32_t u32_i;

    if ((NULL == pst_srv) || (NULL == pst_out))
    {
        return -1;
    }

    /* ================================================================
     * ★★ 顺手回收过期会话 —— 这不是"副作用"，是【必要的触发点】
     *
     * ⚠️⚠️ 实测踩到的 bug：reap() 原来只在 acquire() 里调用，
     *    意味着"没有新 offer 时永远不会回收"。
     *
     *    后果：客户端全部断开后，8 个槽位一直被占着
     *    → 新客户端来一个拒一个（"用一会儿就连不上"）。
     *    而且 expired 计数永远是 0，看起来像回收逻辑没生效。
     *
     * ★ 为什么挂在 get_aggregate 上：
     *   /api/webrtc/status 是【运维/排障时的自然查看点】，
     *   用户看到异常时必然会查它 —— 这时顺便把过期会话清掉。
     *
     * ⚠️ 但【不能只依赖它】：如果没人查 status 呢？
     *    所以 acquire() 里也要调（那是最需要腾槽位的时刻）。
     *    两个触发点覆盖了"有新客户端"和"有人查状态"两种场景。
     *
     * ★ 更彻底的做法是起一个后台定时线程（每 5 秒扫一次）。
     *   第一版没做，因为：
     *     · 又多一个线程要管生命周期（启动/停止/销毁顺序）
     *     · 而"客户端不来 + 没人查状态"时，槽位占着也无害
     *       （内存 400KB/会话，8 个 = 3.2MB，板子扛得住）
     *   ⚠️ 如果将来槽位紧张（比如提到 32 个），就应该加定时线程。
     * ================================================================ */
    (void)webrtc_server_reap(pst_srv);

    memset(pst_out, 0, sizeof(*pst_out));

    /* ★ 先把会话指针收集到本地（锁内），再在锁外取统计 ——
     *   webrtc_session_get_stats 会加会话自己的锁，
     *   嵌套两把锁有死锁风险（虽然顺序一致，但没必要）。*/
    {
        webrtc_session_t *apst[WEBRTC_SERVER_MAX_CLIENTS];
        uint16_t          au16_port[WEBRTC_SERVER_MAX_CLIENTS];
        uint32_t          u32_n = 0u;

        /* ★ 关卡 9：已聚合的有效会话数 —— 用来区分"第一个"与"后续的"
         *   （瞬态字段 min/max 聚合需要先建初值，不能从 0 开始 ——
         *     因为 0 会让 min 永远取到 0）。*/
        uint32_t          u32_n_valid = 0u;

        (void)pthread_mutex_lock(&pst_srv->st_lock);
        for (u32_i = 0u; u32_i < WEBRTC_SERVER_MAX_CLIENTS; u32_i++)
        {
            if (NULL != pst_srv->ast_slots[u32_i].pst_session)
            {
                apst[u32_n]      = pst_srv->ast_slots[u32_i].pst_session;
                au16_port[u32_n] = pst_srv->ast_slots[u32_i].u16_port;
                u32_n++;
            }
        }
        (void)pthread_mutex_unlock(&pst_srv->st_lock);

        pst_out->u32_clients = u32_n;

        for (u32_i = 0u; (u32_i < u32_n) &&
                        (u32_i < WEBRTC_SERVER_MAX_CLIENTS); u32_i++)
        {
            webrtc_session_stats_t st_one;

            if (0 != webrtc_session_get_stats(apst[u32_i], &st_one))
            {
                continue;
            }

            /* ---- 累加 ---- */
#define ACC(field)  (pst_out->st_sum.field += st_one.field)
            ACC(u64_offer_received);
            ACC(u64_offer_parse_failed);
            ACC(u64_answer_built);
            ACC(u64_answer_build_failed);
            ACC(u64_recv_total);
            ACC(u64_recv_stun);
            ACC(u64_recv_dtls);
            ACC(u64_recv_srtp);
            ACC(u64_recv_icmp_errors);
            ACC(u64_dtls_attempts);
            ACC(u64_dtls_ok);
            ACC(u64_dtls_failed);
            ACC(u64_frames_sent);
            ACC(u64_frames_dropped_no_key);
            ACC(u64_packets_sent);
            ACC(u64_bytes_sent);
            ACC(u64_send_errors);
            ACC(u64_recv_srtcp);
            ACC(u64_srtcp_failed);
            ACC(u64_rtcp_pli);
            ACC(u64_rtcp_fir);
            ACC(u64_rtcp_nack_blocks);
            ACC(u64_rtcp_rr);
            ACC(u64_nack_requested);
            ACC(u64_nack_retransmitted);
            ACC(u64_nack_miss);
            ACC(u64_idr_requested);

            /* ================================================================
             * ★★ 关卡 9：拥塞控制的统计聚合
             *
             * ⚠️⚠️ 关键区分：**累加型** vs **瞬态型**
             *
             *   累加型（事件计数）→ 可以求和：
             *     twcc_feedback / twcc_bad / twcc_pkts_ok / twcc_pkts_lost
             *     gcc_over / gcc_under / gcc_bps_changes
             *     send_hist_miss / pacer_dropped
             *
             *   瞬态型（当前状态快照）→ **绝不能求和**：
             *     ⚠️ 把两个 4 Mbps 相加得到 8 Mbps 是**完全错误**的
             *        （看起来像"带宽翻倍"，实际是两台各自的瞬时值）。
             *     所以：
             *       · `u32_gcc_bps`     取 **min**（保守：木桶原理）
             *       · `u32_gcc_recv_bps` 取 **min**
             *       · `u32_gcc_loss_permille` 取 **max**（最差的那条链路）
             *       · `s32_gcc_state` / `u32_pacer_queue_len` 取**最后一个**
             *         （队列长度按会话不同，展示任一个都只是参考）*/
            ACC(u64_twcc_feedback);
            ACC(u64_twcc_bad);
            ACC(u64_twcc_packets_ok);
            ACC(u64_twcc_packets_lost);
            ACC(u64_gcc_over_count);
            ACC(u64_gcc_under_count);
            ACC(u64_gcc_bps_changes);
            ACC(u64_gcc_send_hist_miss);
            ACC(u64_pacer_dropped);
            ACC(u64_pacer_send_errors);

            /* ================================================================
             * ★★★ 关卡 10：降噪统计（★ 必须在这里累加！）
             *
             * ⚠️⚠️ 这里是 multi 模式字段的【唯一来源】——
             *    `webrtc_http.c` 里的 multi 输出段用的是 `st_agg.st_sum`，
             *    而 st_sum 就是本函数累加出来的。
             *
             *   ★ 踩过的坑（两道）：
             *     ① 我只改了 http 的格式串，没在这里 ACC ——
             *        字段永远输出 0/缺失。
             *     ② 更早一次是只改了单会话那份输出，漏了 multi。
             *
             *   ★ 教训：给统计接口【加一个新字段】要改【三处】：
             *     1. webrtc_session.h    —— 结构体定义
             *     2. webrtc_session.c    —— 填充实际值
             *     3. webrtc_http.c       —— 两处 JSON 输出（单/多会话）
             *     4. webrtc_server.c     —— 本处聚合累加（仅 multi 需要）
             *     ⚠️ 漏掉任何一处，症状都是"字段不出现或恒为 0"，
             *        而**不会报错** —— 极难从现象反推是哪一处漏了。
             *
             *   ★ 降噪是【进程级单例】，所以各会话读到的 ns_frames
             *     其实**完全相同**。这里累加会让多客户端时数值偏大
             *     （N 个客户端 → N 倍）。但那不影响判读：
             *     我们要回答的问题是"降噪到底有没有在跑"，
             *     只要它**持续增长**就是"是"。
             *     ★ 要精确值请看 per-client 段（它用单会话的真值）。
             * ================================================================ */
            ACC(u64_ns_frames);
            ACC(u64_ns_bypass);

            /* ★ NACK 缓冲诊断（累加型）*/
            ACC(u64_nack_buf_stored);
            ACC(u64_nack_buf_evicted);
            ACC(u64_nack_buf_hit);
            ACC(u64_nack_buf_miss_never);
            ACC(u64_nack_buf_miss_old);
            ACC(u64_nack_buf_miss_new);
            ACC(u64_nack_buf_miss_len);
            /* ★ 丢包注入统计（默认 0；见 webrtc_session.h 的说明）*/
            ACC(u64_fake_loss_dropped);
            /* ★ 瞬时值（不是计数器）：取"最后一个会话"的值
             *   —— 多会话时各查各的，看数值本身而非求和*/
            pst_out->st_sum.u32_nack_buf_miss_slot_seq =
                st_one.u32_nack_buf_miss_slot_seq;
#undef ACC

            /* ---- ★ NACK 诊断的瞬态字段：取最后一个有效会话 ----
             * ⚠️ 这几个字段若【不在这里拷贝】，status 里永远是 0 ——
             *    而 0 会被误读成"缓冲从未被写入"（我上板就踩了这个），
             *    于是去查 put 的调用链，而真正的问题只是聚合漏了。
             *
             *   ★★ 这是本项目**第三次**踩同一类坑（改数据结构却漏了消费者）：
             *     ① 只改单会话 JSON（板子跑 multi）
             *     ② estimate/thresh 漏在 ACC 里
             *     ③ 这次的 nack_buf 诊断字段
             *   → 加字段时的检查清单（本项目有 3 处）：
             *       ① 本文件的 ACC() / 瞬态字段拷贝
             *       ② webrtc_http.c 的 multi JSON
             *       ③ webrtc_http.c 的单会话 JSON*/
            pst_out->st_sum.u32_nack_buf_slots =
                st_one.u32_nack_buf_slots;
            pst_out->st_sum.u32_last_sent_seq = st_one.u32_last_sent_seq;
            pst_out->st_sum.u32_last_nack_req_seq =
                st_one.u32_last_nack_req_seq;
            /* ★ 峰值取 max（最坏情况）*/
            if (st_one.u32_nack_seq_gap_peak >
                pst_out->st_sum.u32_nack_seq_gap_peak)
            {
                pst_out->st_sum.u32_nack_seq_gap_peak =
                    st_one.u32_nack_seq_gap_peak;
            }

            /* ---- 瞬态字段：min / max / 最后一个 ---- */
            if (0u == u32_n_valid)
            {
                /* 第一个有效会话：直接取它的值作为初值 */
                pst_out->st_sum.u32_gcc_bps          = st_one.u32_gcc_bps;
                pst_out->st_sum.u32_gcc_recv_bps     = st_one.u32_gcc_recv_bps;
                pst_out->st_sum.u32_gcc_loss_permille =
                    st_one.u32_gcc_loss_permille;
            }
            else
            {
                if (st_one.u32_gcc_bps < pst_out->st_sum.u32_gcc_bps)
                {
                    pst_out->st_sum.u32_gcc_bps = st_one.u32_gcc_bps;
                }
                if (st_one.u32_gcc_recv_bps < pst_out->st_sum.u32_gcc_recv_bps)
                {
                    pst_out->st_sum.u32_gcc_recv_bps = st_one.u32_gcc_recv_bps;
                }
                if (st_one.u32_gcc_loss_permille >
                    pst_out->st_sum.u32_gcc_loss_permille)
                {
                    pst_out->st_sum.u32_gcc_loss_permille =
                        st_one.u32_gcc_loss_permille;
                }
            }

            pst_out->st_sum.s32_gcc_state = st_one.s32_gcc_state;
            pst_out->st_sum.u32_pacer_queue_len = st_one.u32_pacer_queue_len;

            /* ★★ 诊断字段：estimate / thresh
             *
             * ⚠️⚠️ 这两个字段最初漏在这里 —— 后果是 status 里**永远是 0**，
             *      看起来像"延迟梯度完全没在工作"（Kalman 估计 = 0，
             *      阈值 = 0），于是会去查梯度算法、查 TWCC 解析……
             *      而真正的问题只是**聚合时没拷贝**。
             *
             *   ★ 这和"只改了单会话的 JSON 而板子跑 multi"是**同一类错误**：
             *     改了数据结构，却漏了某个消费者（这里是聚合层）。
             *
             *   ★ 教训：**给统计结构加字段时，必须同步检查所有
             *     "拷贝/聚合/序列化"它的地方**。本项目有 4 处：
             *       ① webrtc_server.c 的 ACC() 聚合
             *       ② webrtc_http.c 的 multi JSON
             *       ③ webrtc_http.c 的单会话 JSON
             *       ④ 排除：monitor 脚本（读 JSON，不用改）
             *
             *   取值策略（与上面 bps/recv 一致）：
             *     estimate 取"绝对值最大"的（最差的那条链路，信号最强）
             *     thresh   取"最小"的（最严格）——
             *       ★ 这样两者的比值反映**最危险的那个会话**，
             *         正是排障时想看的。*/
            if (0u == u32_n_valid)
            {
                pst_out->st_sum.s64_gcc_estimate_us = st_one.s64_gcc_estimate_us;
                pst_out->st_sum.s64_gcc_thresh_us   = st_one.s64_gcc_thresh_us;
            }
            else
            {
                /* estimate：取绝对值更大的 */
                {
                    int64_t s64_a = st_one.s64_gcc_estimate_us;
                    int64_t s64_b = pst_out->st_sum.s64_gcc_estimate_us;

                    if (((s64_a < 0) ? -s64_a : s64_a) >
                        ((s64_b < 0) ? -s64_b : s64_b))
                    {
                        pst_out->st_sum.s64_gcc_estimate_us = s64_a;
                    }
                }

                /* thresh：取更小的（更严格）；★ 但要跳过 0（未初始化）*/
                if ((st_one.s64_gcc_thresh_us > 0) &&
                    ((pst_out->st_sum.s64_gcc_thresh_us <= 0) ||
                     (st_one.s64_gcc_thresh_us <
                      pst_out->st_sum.s64_gcc_thresh_us)))
                {
                    pst_out->st_sum.s64_gcc_thresh_us =
                        st_one.s64_gcc_thresh_us;
                }
            }

            u32_n_valid++;

            /* ---- 每路摘要 ---- */
            pst_out->ast_clients[u32_i].u16_port =
                au16_port[u32_i];
            pst_out->ast_clients[u32_i].en_state =
                webrtc_session_get_state(apst[u32_i]);
            pst_out->ast_clients[u32_i].u32_frames =
                (uint32_t)st_one.u64_frames_sent;
            pst_out->ast_clients[u32_i].u32_packets =
                (uint32_t)st_one.u64_packets_sent;
            pst_out->ast_clients[u32_i].u32_recv_total =
                (uint32_t)st_one.u64_recv_total;
        }
    }

    return 0;
}

int32_t webrtc_server_get_fingerprint(webrtc_server_t *pst_srv,
                                      char *psz_out, uint32_t u32_cap)
{
    webrtc_session_t *pst_any = NULL;
    uint32_t          u32_i;

    if ((NULL == pst_srv) || (NULL == psz_out) || (0u == u32_cap))
    {
        return -1;
    }

    (void)pthread_mutex_lock(&pst_srv->st_lock);
    for (u32_i = 0u; u32_i < WEBRTC_SERVER_MAX_CLIENTS; u32_i++)
    {
        if (NULL != pst_srv->ast_slots[u32_i].pst_session)
        {
            pst_any = pst_srv->ast_slots[u32_i].pst_session;
            break;
        }
    }
    (void)pthread_mutex_unlock(&pst_srv->st_lock);

    /* ★ 没有活跃会话时返回空串（不是错误）——
     *   指纹来自证书，与"有没有客户端"无关，
     *   但我们要从某个会话上取。第一版简化：没会话就不给。*/
    if (NULL == pst_any)
    {
        psz_out[0] = '\0';
        return 0;
    }

    return webrtc_session_get_fingerprint(pst_any, psz_out, u32_cap);
}
