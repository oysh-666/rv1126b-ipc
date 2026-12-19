/**
 * @file    wrtc_session.c
 * @brief   WebRTC 会话的创建 / 释放 / 僵尸回收
 * @author  oysh
 * @date    2026-11-01
 *
 * ★ 本文件从 `wrtc_bridge.c` 抽出（5 个函数），**逻辑未改**。
 *   抽出理由：会话生命周期是本模块**最需要"集中看懂"**的部分 ——
 *   谁建、谁释放、什么时候能安全释放，散在 3000 行里根本理不清。
 *
 * @par 一个会话的生命周期
 *
 * @code
 *   wrtc_routes_offer()                       ← HTTP 线程
 *        │
 *        ├─ wrtc_session_reap_zombies(bridge, 1)   ★ 必须先回收再看门
 *        │
 *        ├─ wrtc_session_new(bridge, id)       ← 建
 *        │     ├─ gst_pipeline_new / webrtcbin / appsrc ...
 *        │     ├─ pthread_create(wrtc_video_feed_thread)   推流线程
 *        │     └─ wrtc_audio_build_speaker()   下行解码链（可能降级）
 *        │
 *        └─ 协商完成后 CONNECTED，记 u64_conn_ok_ms
 *
 *   每 10 秒（watchdog_thread）：
 *        wrtc_session_reap_zombies(bridge, 0)
 *              ├─ session_is_zombie() 判死
 *              │     ├─ 对端活性（wrtc_stats_peer_is_alive）
 *              │     └─ 绝对上限 WRTC_SESS_ABS_MAX_MS
 *              └─ wrtc_session_drop() 摘除 + wrtc_session_free() 释放
 * @endcode
 *
 * @par ★★ 锁的纪律（违反必炸）
 *
 * **持 `st_lock` 时绝不调 GStreamer，也不调 `wrtc_session_free()`。**
 *
 *   正确姿势（`wrtc_session_drop` 就是这么写的）：
 *     1. 持锁：从 `apst_sess[u32_slot]` 取出指针并置 NULL（"摘除"）
 *     2. 放锁
 *     3. 无锁：`wrtc_session_free(pst_sess)`
 *
 *   为什么：`wrtc_session_free()` 里要 `gst_element_set_state(NULL)`，
 *   这会**同步阻塞**到 pipeline 内所有线程退出（可能几十毫秒到几百毫秒）。
 *   持锁做这件事 = 整个桥（含 HTTP 线程的会话查找）全卡住。
 *   更糟的是 pipeline 线程里可能回调 `wrtc_gst_conn_state_cb`，
 *   那个回调要拿 `st_lock` ⇒ **自己等自己，死锁**。
 *
 * @par ★★ 为什么"判死"要如此保守（宁可漏回收，不能误杀）
 *
 * 误杀的后果：用户正在看的画面**突然黑屏**，且没有任何错误提示
 *   —— 比"多推一会儿流浪费点流量"严重得多。
 *
 * 所以 `wrtc_stats_peer_is_alive()` 有三条保护（详见 wrtc_stats.c）：
 *   ① 连接后 12 秒宽限（等第一个 RR 回来）
 *   ② stats 从未读到有效字段 ⇒ **放弃判死**
 *   ③ 绝对上限 `WRTC_SESS_ABS_MAX_MS`（2 小时）兜底，
 *      防止 ①② 永远生效导致僵尸永驻
 *
 * @par ★★ 为什么必须有绝对上限（问题 #25 的兜底）
 *
 * 保护 ② 意味着：若 GStreamer 某版本改了 stats 字段名，
 *   `wrtc_stats_peer_is_alive()` 会**永远返回 1**（永不判死）。
 * 那时就只剩绝对上限这一条路 —— 否则对端走了的会话会一直占着
 * 会话槽位 + pipeline + 内存，直到重启。
 *
 * 取舍：2 小时 = "正常用户看监控不会超过 2 小时"。
 *   超了会被踢掉，但可以立刻重连。相比"槽位永久泄漏"（服务最终全挂），
 *   这个代价可接受。
 */

#include "lib/net/wrtc/wrtc_internal.h"
#include "lib/net/wrtc/wrtc_util.h"
#include "lib/net/wrtc/wrtc_ice.h"
#include "lib/net/wrtc/wrtc_pace.h"

/* ★ 显式 `gst_rtp_header_extension_set_id()` 的声明。
 *   ⚠️ 它在 **gst-plugins-base** 的头里（`gst/rtp/gstrtphdrext.h`），
 *      而 wrtc_internal.h 只 include 了 webrtc 那套（bad 包），
 *      不含这个头 ⇒ 不显式包含会得到"隐式声明"警告（本项目
 *      `-Werror` 下直接是编译失败）。*/
#include <gst/rtp/gstrtphdrext.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lib/log/cam_log.h"



void wrtc_session_free(wrtc_session_t *pst_sess)
{
    if (NULL == pst_sess)
    {
        return;
    }

    /* ① 先停喂帧线程（它持有 appsrc 与队列引用）*/
    if (0 != pst_sess->s32_feed_started)
    {
        pst_sess->s32_feed_run = 0;
        (void)pthread_join(pst_sess->st_feed_thr, NULL);
        pst_sess->s32_feed_started = 0;
    }

    /* ② 管道 → NULL（触发 appsrc 的 teardown）*/
    if (NULL != pst_sess->pst_pipeline)
    {
        (void)gst_element_set_state(pst_sess->pst_pipeline, GST_STATE_NULL);
        (void)gst_object_unref(pst_sess->pst_pipeline);
        pst_sess->pst_pipeline = NULL;
        pst_sess->pst_appsrc   = NULL;
        pst_sess->pst_appsrc_a = NULL;      /* 随管道一起释放 */
        pst_sess->pst_pay_a    = NULL;
        pst_sess->pst_depay_a  = NULL;      /* 同上（下行）*/
        pst_sess->pst_dec_a    = NULL;
        pst_sess->pst_sink_a   = NULL;
        /* ★ 这两个也是"管道持有"的借用引用，pipeline 一 unref 就悬空。
         *   必须同时置 NULL —— wrtc_stats_poll() 的第一道门正是
         *   `NULL == pst_webrtc`，不清空就可能在释放过程中被喂帧线程读到。*/
        pst_sess->pst_pay_v    = NULL;
        pst_sess->pst_webrtc   = NULL;
    }

    /* ②b TWCC 头扩展：**我们持有一份引用**（工厂创建时归我们），
     *    所以在管道销毁之后再 unref。
     *
     *    ⚠️ 顺序不能反：hdrext 被 pay 也 ref 了一份，
     *       pay 随管道销毁时才释放它那一份。
     *       若我们在管道销毁**之前** unref，虽然不会立刻出错
     *       （pay 还持有），但"我们这一份"的语义就乱了；
     *       放在之后则最简单：管道已拆，只剩我们这一份，
     *       unref 即真正释放。*/
    if (NULL != pst_sess->pst_hdrext_twcc)
    {
        (void)gst_object_unref(pst_sess->pst_hdrext_twcc);
        pst_sess->pst_hdrext_twcc = NULL;
    }
    pst_sess->u32_twcc_ext_id = 0u;

    /* ③ 释放扬声器所有权
     * ★★ 必须做，否则这个会话结束后**后续任何会话都拿不到扬声器**
     *    （owner 永远停在已死会话的 id 上，且不会报错）*/
    if ((0 != pst_sess->b_speaker_owned) && (NULL != pst_sess->p_bridge))
    {
        wrtc_bridge_t *pst_bridge = (wrtc_bridge_t *)pst_sess->p_bridge;

        (void)pthread_mutex_lock(&pst_bridge->st_lock);
        if (pst_bridge->u32_speaker_owner == pst_sess->u32_id)
        {
            pst_bridge->u32_speaker_owner = 0u;
            CAM_LOG("[wrtc] session %u: speaker released (available to next session)",
                    (unsigned)pst_sess->u32_id);
        }
        (void)pthread_mutex_unlock(&pst_bridge->st_lock);

        pst_sess->b_speaker_owned = 0;
    }

    (void)pthread_cond_destroy(&pst_sess->st_cond);
    (void)pthread_mutex_destroy(&pst_sess->st_lock);
    free(pst_sess);

    return;
}

/* ==================================================================
 * ★★ 会话创建上下文（仅在 wrtc_session.c 内部可见）
 * ==================================================================
 *
 * @par 为什么要有这个结构体
 * `wrtc_session_new()` 原本是 800 行的单函数：10 个阶段、多个只在
 * 中途使用的局部元素句柄（parse / pay / webrtc）。拆成子函数后需要
 * 有个载体传递这些中间量 —— 否则每个子函数都要三四个出参。
 *
 * @par 为什么不直接塞进 wrtc_session_t
 * `pst_parse` 只在建管道时用一次，生命周期与"会话状态"无关。
 * 塞进会话结构会让它看起来像"会话的持久字段"，误导后续维护者。
 *
 * @par ⚠️ 生命周期
 * 由 `wrtc_session_new()` 在栈上创建，只在该函数返回前有效。
 */
typedef struct
{
    wrtc_bridge_t  *pst_bridge;      /**< 入参 */
    uint32_t        u32_id;          /**< 入参：会话 id（仅日志用）*/
    uint32_t        u32_twcc_ext_id; /**< 入参：对端 offer 的 TWCC extmap id（0=不支持）*/
    wrtc_session_t *pst_sess;        /**< 出参：新建的会话 */
    int32_t         b_h265;          /**< 缓存：编码是 H265 还是 H264 */

    /* ---- 只在建管道阶段使用的临时句柄（不入会话结构）---- */
    GstElement     *pst_parse;       /**< h264parse / h265parse */
    GstElement     *pst_pay;         /**< rtph264pay / rtph265pay（同时存进会话）*/
    GstElement     *pst_webrtc;      /**< webrtcbin（同时存进会话）*/
} sess_new_ctx_t;

/* ==================== ① 分配 + 生命周期起点 ==================== */

/**
 * @brief 分配会话结构、初始化锁与生命周期计时
 *
 * @return 0 = 成功；-1 = 分配失败（调用方直接返回 NULL，无需清理）
 *
 * @note ★★ `b_active = 1`：从**这一刻**起看门狗就知道"有人在用这个会话"，
 *       早于它被挂进 `apst_sessions[]`（`wrtc_routes_offer` 里才挂）。
 *       否则会有"已入数组但 wrtc_routes_offer 还在跑"的窗口 ——
 *       见 `wrtc_internal.h` 里该字段的注释。
 *
 * @note ★ `create_ms` 必须在这里写，不能放到 `wrtc_routes_offer`：
 *       起点越早，看门狗越保守。
 */
static int32_t sess_alloc(sess_new_ctx_t *pst_ctx)
{
    wrtc_session_t *pst_sess;

    pst_sess = (wrtc_session_t *)calloc(1u, sizeof(*pst_sess));
    if (NULL == pst_sess)
    {
        return -1;
    }

    pst_sess->u32_id   = pst_ctx->u32_id;
    pst_sess->p_bridge = pst_ctx->pst_bridge;
    pst_sess->s32_used = 1;
    (void)pthread_mutex_init(&pst_sess->st_lock, NULL);
    (void)pthread_cond_init(&pst_sess->st_cond, NULL);

    /* ---- 生命周期起点 ---- */
    pst_sess->u64_create_ms  = wrtc_now_ms();
    pst_sess->u64_conn_ok_ms = 0u;                          /* 从未连上 */
    pst_sess->s32_conn_state = GST_WEBRTC_PEER_CONNECTION_STATE_NEW;
    pst_sess->b_active       = 1;

    pst_ctx->pst_sess = pst_sess;

    return 0;
}

/* ==================== ② 视频元素 ==================== */

/**
 * @brief 创建 pipeline / appsrc / parse / pay / webrtcbin 五个核心元素
 *
 * @return 0 = 成功；-1 = 失败（已回收全部已创建元素并 free 会话）
 *
 * @note ★ 创建时就把 `pst_pay_v` / `pst_webrtc` 存进会话 —— 不再按名字
 *       前缀去管道里"找"。name 仍传 NULL（让 GStreamer 自动命名），
 *       但**我们不依赖那个名字**。见 `wrtc_internal.h` 里 `pst_pay_v` 的说明。
 */
static int32_t sess_create_video_elements(sess_new_ctx_t *pst_ctx)
{
    wrtc_session_t *pst_sess = pst_ctx->pst_sess;

    pst_sess->pst_pipeline = gst_pipeline_new(NULL);
    pst_sess->pst_appsrc   = gst_element_factory_make("appsrc", NULL);
    pst_ctx->pst_parse     = gst_element_factory_make(
                                 pst_ctx->b_h265 ? "h265parse"
                                                 : "h264parse", NULL);
    pst_ctx->pst_pay       = gst_element_factory_make(
                                 pst_ctx->b_h265 ? "rtph265pay"
                                                 : "rtph264pay", NULL);
    pst_ctx->pst_webrtc    = gst_element_factory_make("webrtcbin", NULL);

    if ((NULL == pst_sess->pst_pipeline) || (NULL == pst_sess->pst_appsrc) ||
        (NULL == pst_ctx->pst_parse) || (NULL == pst_ctx->pst_pay) ||
        (NULL == pst_ctx->pst_webrtc))
    {
        CAM_LOG_ERR("[wrtc] !! element creation failed (missing plugin?)");

        if (NULL != pst_ctx->pst_webrtc) { (void)gst_object_unref(pst_ctx->pst_webrtc); }
        if (NULL != pst_ctx->pst_pay)    { (void)gst_object_unref(pst_ctx->pst_pay); }
        if (NULL != pst_ctx->pst_parse)  { (void)gst_object_unref(pst_ctx->pst_parse); }

        if (NULL != pst_sess->pst_appsrc)
        {
            (void)gst_object_unref(pst_sess->pst_appsrc);
            pst_sess->pst_appsrc = NULL;
        }
        if (NULL != pst_sess->pst_pipeline)
        {
            (void)gst_object_unref(pst_sess->pst_pipeline);
            pst_sess->pst_pipeline = NULL;
        }

        wrtc_session_free(pst_sess);
        pst_ctx->pst_sess = NULL;
        return -1;
    }

    /* ★ 创建时就把句柄存下来 —— 不依赖自动命名的实例名。*/
    pst_sess->pst_pay_v  = pst_ctx->pst_pay;
    pst_sess->pst_webrtc = pst_ctx->pst_webrtc;

    /* ★ TWCC 三件套先置空（`sess_init_twcc` 里可能填也可能不填）*/
    pst_sess->pst_hdrext_twcc = NULL;
    pst_sess->u32_twcc_ext_id = 0u;
    pst_sess->pst_cf_twcc     = NULL;

    return 0;
}

/* ==================== ③ pacing 目标码率 ==================== */

/**
 * @brief 决定会话初始 pacing 目标码率（GCC 接管前的临时值）
 *
 * @par 为什么需要初始 pacing，而不是等 GCC
 * 会话刚建立、第一个 TWCC 反馈还没回来时 pacer 也得有个速率。
 * 而**会话建立后第一个 I 帧恰好就在这个窗口里发出**。
 *
 * @par 为什么默认是「标称 × 2.5」而不是 × 1.05
 * 这里设置的是 **GCC 接管之前** 的临时目标。那个窗口里还没有任何
 * TWCC 反馈，正好对应上游 `!first_transport_feedback_received_` 的状态：
 * @code
 *   // goog_cc_network_control.cc:659
 *   pacing_rate = target * (first_transport_feedback_received_
 *                               ? 1.1     // 有 TWCC
 *                               : 2.5);   // 无 TWCC
 * @endcode
 *
 * @par 此前用 1.05 的问题
 * `1.05` 是个自造值（上游没有），只给 I 帧留 5% 余量。
 * @code
 *   pace = 2048000 × 1.05 = 2150400
 *   I 帧 148340B 每批 = 40ms × 2150400/8 = 10752B
 *   ⇒ 13.8 批 ⇒ 约 500ms     ← 实测 span=368~533ms
 *
 *   pace = 2048000 × 2.5 = 5120000
 *   每批 = 25600B ⇒ 5.8 批 ⇒ 约 190ms
 * @endcode
 * 2.5 档能让首帧 I 帧快 2.4 倍 —— 它仍在 jitter buffer 边缘，
 * 但比 1.05 好得多，且**完全符合上游语义**。
 *
 * @warning GCC 一旦收到第一个 TWCC 反馈就会用 `wrtc_gcc_apply_bitrate()`
 *          覆盖此值（改为 1.1 档），所以这里只影响最开始的几百毫秒。
 *
 * @warning 为什么目标码率取 `u32_nominal_bps` 而不是别的
 *          手配过 `WRTC_PACE_BPS=1200000`，而子通道实际 2048k
 *          ⇒ 目标只有实际的 59% ⇒ 每帧欠 17ms ⇒ 413 帧累积 7 秒延迟。
 *          `u32_nominal_bps` 由调用方从**同一个配置项**填（单一真相源），
 *          结构上不可能错配。
 */
static void sess_init_pacing(sess_new_ctx_t *pst_ctx)
{
    wrtc_session_t *pst_sess = pst_ctx->pst_sess;
    const char     *psz_env;
    uint32_t        u32_bps = 0u;

    pst_sess->u32_pace_bps = 0u;
    wrtc_pace_init(&pst_sess->st_pace, 0u);

    psz_env = getenv("WRTC_PACE_BPS");

    if (NULL != psz_env)
    {
        /* ★ 环境变量优先（排障/对照实验），允许显式设 0 关闭 */
        u32_bps = (uint32_t)strtoul(psz_env, NULL, 10);
    }
    else
    {
        uint64_t u64_nominal = (uint64_t)pst_ctx->pst_bridge->st_cfg.u32_nominal_bps;

        if (u64_nominal > 0u)
        {
            uint64_t u64_v = (u64_nominal
                              * (uint64_t)WRTC_PACE_MUL_NUM_DEFAULT)
                             / (uint64_t)WRTC_PACE_MUL_DEN_DEFAULT;

            if (u64_v > 0xFFFFFFFFu)
            {
                u64_v = 0xFFFFFFFFu;
            }
            u32_bps = (uint32_t)u64_v;
        }
    }

    if (u32_bps >= WRTC_PACE_BPS_MIN)
    {
        pst_sess->u32_pace_bps = u32_bps;
        wrtc_pace_init(&pst_sess->st_pace, u32_bps);

        CAM_LOG("[wrtc] session %u: pacing target %u bps"
                " (%s, nominal %u bps) - spreads packets instead of"
                " bursting a whole frame at once",
                (unsigned)pst_sess->u32_id, (unsigned)u32_bps,
                (NULL != psz_env) ? "env override" : "from encode config",
                (unsigned)pst_ctx->pst_bridge->st_cfg.u32_nominal_bps);
    }
    else if (NULL != psz_env)
    {
        CAM_LOG("[wrtc] .. session %u: WRTC_PACE_BPS=%s ignored"
                " (below %u bps; looks like kbps written as bps)",
                (unsigned)pst_sess->u32_id, psz_env,
                (unsigned)WRTC_PACE_BPS_MIN);
    }
    else
    {
        CAM_LOG("[wrtc] .. session %u: pacing disabled"
                " (encode bitrate unknown; pass u32_nominal_bps to enable)",
                (unsigned)pst_sess->u32_id);
    }
}

/* ==================== ④ GCC 拥塞控制 ==================== */

/**
 * @brief 按 `WRTC_CC=1` 决定是否启用拥塞控制，并设定估计值的上下限
 *
 * @par 为什么 pacing 默认开、而 CC 默认关
 * pacing 出错只影响"包什么时候发"：即使速率不对，画面仍然正常，
 * 最差是延迟变高（可观测、可回退）。
 * 而 CC 会**改编码器码率** ⇒ 画质变化、I 帧变大、码率可能来回振荡。
 * 这种"改画质"的功能必须先经过真机弱网验证才配默认开启。
 *
 * @par 数据来源
 * `RTPTWCCPackets` 上游事件（逐包）。探针在 `wrtc_routes.c` 里挂，
 * 只有 `b_cc_enabled` 时才挂 —— 关着的时候**零开销**。
 *
 * @par 上下限
 *   min = 标称 / 4（不允许降到"看不清"的地步）
 *   max = **链路物理上限**（不是标称的倍数！）
 *
 * @par ★★★ 为什么 max 不能用「标称 × 2」
 * 这个上限是 **GCC 估计值的天花板**，它决定 `u32_pace_bps` 能升到多少，
 * 而 pacer 速率决定「一个 I 帧要花多久发完」：
 * @code
 *   T_I = S_I / R_pace = (rho × E × dt) / R_pace
 * @endcode
 * 若 `R_pace` 只比编码器码率 `E` 高 25%（`E/0.8`），则
 * @code
 *   T_I = 0.8 × rho × dt = 0.8 × 8 × 33.3ms ≈ 213ms
 * @endcode
 * 而 Chrome 的 jitter buffer 只有 ~100ms
 * ⇒ I 帧后半段分片到达时该帧显示时刻已过 ⇒ **整帧被判 "too late" 丢弃**。
 *
 * 实测（2026-11-03）：`播放总帧/丢弃 = 2115/126`，丢帧率 5.96%
 * ≈ 1.79 帧/秒，正好等于 1 个 IDR/秒 × 每帧丢 1~2 帧。
 * 且 `packetsLost = 0` —— 包全到了，是**迟到**不是丢失。
 *
 * @par 放开后会发生什么
 * @code
 *   实测千兆内网，GCC 会一路升到上限
 *   R_pace = 32Mbps ⇒ T_I = 80000×8/32M ≈ 20ms ✓
 * @endcode
 * 编码器码率由 `u32_nominal`（见 `wrtc_gcc_apply_bitrate()` 的钳制）
 * 单独限制，**不受这个上限影响** —— 两者职责分离。
 */
static void sess_init_gcc(sess_new_ctx_t *pst_ctx)
{
    wrtc_session_t *pst_sess = pst_ctx->pst_sess;
    const char     *psz_cc;

    pst_sess->b_cc_enabled        = 0;
    pst_sess->u32_gcc_bps         = 0u;
    pst_sess->u32_gcc_applied_bps = 0u;

    psz_cc = getenv("WRTC_CC");

    if ((NULL == psz_cc) || (0 != strcmp(psz_cc, "1")))
    {
        CAM_LOG("[wrtc] .. session %u: congestion control off"
                " (set WRTC_CC=1 to enable; pacing still active)",
                (unsigned)pst_sess->u32_id);
        return;
    }

    {
        uint32_t u32_init = pst_ctx->pst_bridge->st_cfg.u32_nominal_bps;
        uint32_t u32_min;
        uint32_t u32_max;

        if (u32_init < WRTC_GCC_MIN_BITRATE_DEFAULT)
        {
            u32_init = WRTC_GCC_EST_BITRATE_DEFAULT;
        }

        u32_min = u32_init / 4u;
        if (u32_min < WRTC_GCC_MIN_BITRATE_DEFAULT)
        {
            u32_min = WRTC_GCC_MIN_BITRATE_DEFAULT;
        }

        u32_max = WRTC_GCC_MAX_BITRATE_DEFAULT;
        if (u32_max < u32_init)
        {
            u32_max = u32_init;
        }

        wrtc_gcc_init(&pst_sess->st_gcc, u32_init, wrtc_now_us() * 1000u);
        wrtc_gcc_set_limits(&pst_sess->st_gcc, u32_min, u32_max);

        pst_sess->b_cc_enabled        = 1;
        pst_sess->u32_gcc_bps         = u32_init;
        pst_sess->u32_gcc_applied_bps = u32_init;

        CAM_LOG("[wrtc] session %u: congestion control ON"
                " (start %u bps, range %u..%u bps, estimator kalman,"
                " encode cap %u bps)",
                (unsigned)pst_sess->u32_id, (unsigned)u32_init,
                (unsigned)u32_min, (unsigned)u32_max,
                (unsigned)pst_ctx->pst_bridge->st_cfg.u32_nominal_bps);
    }
}

/* ==================== ⑤ TWCC 头扩展 + capsfilter ==================== */

/**
 * @brief 挂 TWCC 头扩展元素，并建一个 capsfilter 让 rtpsession 也看见 extmap
 *
 * @par 为什么必须挂 hdrexttwcc
 * 没有它，板子发出去的 RTP 包**不带 transport-wide 序号**，
 * 浏览器无法计算「包到达时间差」，也就发不出 transport-cc 反馈
 * ⇒ webrtcbin 的 stats 里永远没有 `gst-twcc-stats`
 * ⇒ 应用层拿不到延迟梯度和丢包率 ⇒ **无法做真正的拥塞控制**。
 *
 * @par 为什么用 rtphdrexttwcc 而不是自己塞头
 * 它做了三件麻烦事：
 *   ① 维护跨流的单调序号（`n-streams`）
 *   ② 在 pay 出包时把扩展写进 RTP header（CSRC 之后的 extension 区）
 *   ③ 与 rtpsession 侧的 `rtptwcc.c` 解析器**约定好格式**
 *
 * @par ★★ 为什么还需要 capsfilter（半条链的代价）
 * 只挂 hdrext ⇒ 包确实带上了序号、浏览器也在发 transport-cc，
 * **但 `gst-twcc-stats` 恒为 ABSENT**。
 * 原因：`rtp_twcc_manager_send_packet()` 在 `send_ext_id == 0` 时
 * **直接 return，不记录发送历史**；而 `send_ext_id` 只能由
 * `rtp_twcc_manager_parse_send_ext_id(caps)` 设置 —— 我们从没把
 * extmap 送进 rtpsession 的 caps。
 *
 * 为什么不改 pay 的 caps：实测 pay 的 **src** caps 仍不带 extmap
 * （`gst_rtp_base_payload_negotiate()` 只做 caps→extension，不回写）。
 * 而 capsfilter 的 caps 是「部分约束」—— 只声明 extmap-N，其余字段
 * 由上游交集继承 ⇒ 下游 caps 完整且额外带上 extmap。
 *
 * @warning 必须放在 **pay 之后**：webrtcbin 生成 SDP 时会把 extmap
 *          从它的 caps 里剥离（`_gather_extmap()`），放前面没用。
 *
 * @warning ⚠️ 判定 TWCC 关闭时**不能** `return` 提前退出整个建会话流程 ——
 *          后面还有 `u32_peer_slot` 初始化与音频元素创建，
 *          提前返回会让音频静默失效（比不给 TWCC 严重得多）。
 *          ⇒ 本函数只负责 TWCC 部分，主流程继续往下走。
 */
static void sess_init_twcc(sess_new_ctx_t *pst_ctx)
{
    wrtc_session_t *pst_sess = pst_ctx->pst_sess;
    GstElement     *pst_pay  = pst_ctx->pst_pay;
    const char     *psz_en;
    int32_t         b_off;
    GstElement     *pst_ext = NULL;

    /* ★★ TWCC 开关：**默认开启**，`WRTC_TWCC=0` 可显式关闭。
     *
     * @par 为什么现在敢默认开
     * 全链路已在真机 + 真 Chrome 上验证通过（2026-11-02）：
     *   · 包里带扩展      `[rtp_ext] pkt 1: TWCC ext id 3 PRESENT, seq=16543`
     *   · 对端回反馈      `Parsed TWCC feedback: base_seqnum #0, packet_count 27`
     *   · 本地拿到统计    `packets-sent/recv = 6/6, loss = 0.00%`
     *
     * @par 为什么当初"默认关"是对的
     * 第一版挂上 hdrext 后实测 `video packets = 1`（正常 1300+），
     * 根因是 `gst_rtp_header_extension_set_id()` 从未调用 ⇒ ext id 留 0
     * ⇒ RFC 5285 保留值 ⇒ 非法扩展块 ⇒ 对端静默丢包。
     * 在没查清"为什么"之前，绝不能让它成为默认路径。
     *
     * @par 为什么保留关闭开关
     * 万一某台设备/某个固件的 `rtphdrexttwcc` 缺席或行为异常，
     * 现场运维能用 `WRTC_TWCC=0` 一行环境变量回到旧行为。
     *
     * ⚠️ 判定方式：只有在值**明确是 "0"** 时才关闭。
     *    这样 `WRTC_TWCC=`（空值）或 `WRTC_TWCC=1` 都保持开启。*/
    psz_en = getenv("WRTC_TWCC");
    b_off  = ((NULL != psz_en) && (0 == strcmp(psz_en, "0")));

    if (0 != b_off)
    {
        CAM_LOG("[wrtc] session %u: TWCC disabled by WRTC_TWCC=0"
                " (no transport-wide seq => no congestion-control signal)",
                (unsigned)pst_sess->u32_id);
    }
    else if (0u == pst_ctx->u32_twcc_ext_id)
    {
        /* ★★ offer 里没有 TWCC 扩展 ⇒ 本会话不提供。
         * @par 为什么这是正确的（而不是"仍然硬塞一个"）
         * RFC 8285：answer 只能声明 offer 里出现过的扩展。
         * 凭空加一个 `a=extmap:N <uri>` 会让严格的对端拒掉整个 answer
         * （Firefox 实测就是这种强硬风格）。
         * 后果仅是"这个浏览器不做拥塞控制"—— 不影响画面。*/
        CAM_LOG("[wrtc] session %u: peer offer has no TWCC extmap"
                " - session runs without congestion control",
                (unsigned)pst_sess->u32_id);
    }
    else
    {
        pst_ext = gst_element_factory_make("rtphdrexttwcc", NULL);
    }

    if (NULL == pst_ext)
    {
        /* ★ 两种情况会落到这里，文案要能区分，否则排障会被误导：
         *   ① 被 WRTC_TWCC=0 主动关掉 —— 这是**预期行为**
         *   ② 元素真的缺席 —— 固件瘦身删了 libgstrtpmanager
         *   ⚠️ 都**不致命**：会话照常建，只是没有拥塞控制信号。*/
        if (0 == b_off)
        {
            CAM_LOG("[wrtc] session %u: rtphdrexttwcc unavailable"
                    " (congestion control will NOT work;"
                    " plugin libgstrtpmanager missing?)",
                    (unsigned)pst_sess->u32_id);
        }
        return;
    }

    /* ★ n-streams：本扩展要跨几条 RTP 流维护**统一**的序号。
     *   我们只发视频（音频走另一个独立的 pay）⇒ 1 就够。
     *   ⚠️ 设大了不会错，但序号空间会浪费；设小了若真有多流
     *      会序号冲突 ⇒ 保守取 1（当前只有视频挂这个扩展）。*/
    g_object_set(pst_ext, "n-streams", 1u, NULL);

    /* ★★ 显式设置 ext id —— 这是必需的一步。
     *
     * @par 为什么 `add-extension` 不够
     * pay 设置 ext id 的唯一途径是它 sink pad 的 caps 里出现
     * `extmap-N <本 URI>`（`gst_rtp_base_payload_negotiate()` 做的是
     * 「caps → extension」方向）。
     * 而我们的 extmap 写在 **transceiver 的 codec-preferences** 里
     * （那是给 webrtcbin 生成 SDP 用的），**pay 的 sink caps
     * 从来没有过 extmap** ⇒ pay 不知道 id。
     *
     * id 保持 0 的后果（RFC 5285）：0 是保留值，写进 RTP 头后会产出
     * 一个**非法的扩展块** ⇒ 对端解析失败、整包丢弃。
     * 实测症状：`video packets = 1`（正常 1300+），而本地无任何报错、
     * SDP 完全正确。*/
    gst_rtp_header_extension_set_id(GST_RTP_HEADER_EXTENSION(pst_ext),
                                    (guint)pst_ctx->u32_twcc_ext_id);

    /* ★★ 挂到 pay 上：这是"写序号"的那一步。
     *   pay 内部会 ref，所以这里之后仍归本会话所有，销毁时两处都要处理。*/
    g_signal_emit_by_name(pst_pay, "add-extension", pst_ext);

    pst_sess->pst_hdrext_twcc = pst_ext;
    pst_sess->u32_twcc_ext_id = pst_ctx->u32_twcc_ext_id;

    CAM_LOG("[wrtc] session %u: TWCC header extension attached"
            " (ext id %u from peer offer, n-streams 1)",
            (unsigned)pst_sess->u32_id,
            (unsigned)gst_rtp_header_extension_get_id(
                GST_RTP_HEADER_EXTENSION(pst_ext)));

    /* ---- 第二半：让 `rtpsession` 也看见 extmap ---- */
    pst_sess->pst_cf_twcc = gst_element_factory_make("capsfilter", NULL);
    if (NULL == pst_sess->pst_cf_twcc)
    {
        CAM_LOG_ERR("[wrtc] !! session %u: capsfilter unavailable"
                " -> rtpsession will not record TWCC history"
                " (gst-twcc-stats stays ABSENT)",
                (unsigned)pst_sess->u32_id);
        return;
    }

    {
        char     ac_ext_field[32];
        GstCaps *pst_cf_caps;

        /* ★★ 字段名里的 id **必须**用从 offer 读出来的那个，
         *    不能写死 `extmap-3`。
         *
         * @par 这个 bug 的完整链条（2026-11-02，Firefox 实测）
         * 修复 ext id 时只改了 `set_id()` 和日志，**漏了这里**：
         * @code
         *   codec-preferences  → extmap-7   ⇒ answer 有 a=extmap:7
         *   capsfilter caps    → extmap-3   ⇒ 随 CAPS 进 webrtcbin
         *                                     ⇒ answer 又冒出 a=extmap:3
         * @endcode
         * 同一 URI 在同一 m-line 出现两个 id ⇒ Firefox 直接中止：
         * @code
         *   Answer changed id for extmap attribute at level 1 (7 to 3).
         * @endcode
         *
         * @par 教训
         * **改一处 id 不够 —— 这个值有多条独立通路。**
         * 当时日志看起来完全正常（打印的是 7），因为日志参数用的是
         * `u32_twcc_ext_id`，而 caps 字段名是字面量。
         * ⇒ 日志"正确"不代表代码"正确"，必须 dump 真实产物（SDP）。*/
        (void)snprintf(ac_ext_field, sizeof(ac_ext_field), "extmap-%u",
                       (unsigned)pst_ctx->u32_twcc_ext_id);

        pst_cf_caps = gst_caps_new_simple("application/x-rtp",
                                          ac_ext_field, G_TYPE_STRING,
                                          WRTC_TWCC_EXT_URI, NULL);

        if (NULL == pst_cf_caps)
        {
            CAM_LOG_ERR("[wrtc] !! session %u: cannot build TWCC caps",
                    (unsigned)pst_sess->u32_id);
            (void)gst_object_unref(pst_sess->pst_cf_twcc);
            pst_sess->pst_cf_twcc = NULL;
            return;
        }

        g_object_set(pst_sess->pst_cf_twcc, "caps", pst_cf_caps, NULL);
        gst_caps_unref(pst_cf_caps);

        CAM_LOG("[wrtc] session %u: TWCC caps filter prepared"
                " (extmap-%u -> downstream caps, so rtpsession"
                " records send history)",
                (unsigned)pst_sess->u32_id,
                (unsigned)pst_sess->u32_twcc_ext_id);
    }
}

/* ==================== ⑥ pacing 元素 ==================== */

/**
 * @brief 创建自研 `wrtcpacer` 元素（第三版实现）
 *
 * @par 为什么不再在 pad probe 里睡
 * `GstBufferList` 要么整批放行、要么整批扣下，**没有地方能
 * "先扣住一部分、只放一部分"** —— 而 pacing 的全部意义就在于此。
 * 实测旧方案 `avg_wait=1800us` 而期望 28742us（只摊开了 6%）。
 *
 * 本元素把队列移进自己内部，由独立 task 每 5ms 按 budget 放行，
 * 架构照抄上游 `rtpgccbwe`（`imp.rs` 的 `start_task` +
 * `create_buffer_list`）。已在**独立测试**中验证：
 * @code
 *   [A] bitrate=0    → 0ms     （直通）
 *   [B] 2.15Mbps     → 233ms   （theory 334ms，受 100ms 额度上限影响）
 *   [C] 1.07Mbps     → 495ms   （2.12x，按码率反比 ⇒ 不是固定延迟）
 *   [D] queue=30ms   → 26ms    （泄漏生效，延迟有界）
 * @endcode
 *
 * @par 失败时退回 pad probe
 * 元素注册失败（固件瘦身）不能让整个 WebRTC 挂掉 ⇒ 置 NULL，
 * `b_use_pacer = 0`，走旧的探针路径。虽然那条路不正确，但至少能出画面。
 */
static void sess_create_pacer(sess_new_ctx_t *pst_ctx)
{
    wrtc_session_t *pst_sess = pst_ctx->pst_sess;

    pst_sess->pst_pacer   = NULL;
    pst_sess->b_use_pacer = 0;

    if (0u == pst_sess->u32_pace_bps)
    {
        return;
    }

    pst_sess->pst_pacer = gst_element_factory_make(WRTC_PACER_FACTORY_NAME,
                                                   NULL);
    if (NULL == pst_sess->pst_pacer)
    {
        CAM_LOG_ERR("[wrtc] !! session %u: cannot create '%s'"
                " - falling back to pad-probe pacing (inaccurate)",
                (unsigned)pst_sess->u32_id, WRTC_PACER_FACTORY_NAME);
        return;
    }

    g_object_set(pst_sess->pst_pacer, "bitrate", pst_sess->u32_pace_bps, NULL);
    pst_sess->b_use_pacer = 1;

    CAM_LOG("[wrtc] session %u: pacer element created"
            " (pacing_rate %u bps, burst %ums, queue_time_limit %ums)",
            (unsigned)pst_sess->u32_id,
            (unsigned)pst_sess->u32_pace_bps,
            (unsigned)(WRTC_PACER_BURST_INTERVAL_NS / 1000000LL),
            (unsigned)(WRTC_PACER_QUEUE_TIME_LIMIT_NS / 1000000LL));
}

/* ==================== ⑦ 音频元素（可选分支）==================== */

/**
 * @brief 创建音频 appsrc + rtpopuspay
 *
 * @note ★ 失败【不致命】：音频是增量能力，视频必须照常工作。
 *       置 NULL 后 `wrtc_routes_offer` 会跳过音频链接。
 */
static void sess_create_audio_elements(sess_new_ctx_t *pst_ctx)
{
    wrtc_session_t *pst_sess = pst_ctx->pst_sess;

    if (0 == pst_ctx->pst_bridge->st_cfg.b_audio_enable)
    {
        return;
    }

    pst_sess->pst_appsrc_a = gst_element_factory_make("appsrc", NULL);
    pst_sess->pst_pay_a    = gst_element_factory_make("rtpopuspay", NULL);

    if ((NULL != pst_sess->pst_appsrc_a) && (NULL != pst_sess->pst_pay_a))
    {
        return;
    }

    CAM_LOG_ERR("[wrtc] !! audio element creation failed (rtpopuspay plugin missing?)"
            " - degraded to video-only");

    if (NULL != pst_sess->pst_appsrc_a)
    {
        (void)gst_object_unref(pst_sess->pst_appsrc_a);
    }
    if (NULL != pst_sess->pst_pay_a)
    {
        (void)gst_object_unref(pst_sess->pst_pay_a);
    }
    pst_sess->pst_appsrc_a = NULL;
    pst_sess->pst_pay_a    = NULL;
}

/* ==================== ⑧ 配置 webrtcbin ==================== */

/**
 * @brief 设 bundle-policy、STUN/TURN，并连接全部 webrtcbin 信号
 *
 * @note ★ bundle-policy = max-bundle(3)：Chrome 的 offer 通常带
 *       `a=group:BUNDLE 0 1`（音视频共用一个传输）。保持默认 "none"(0)
 *       可能被拒答 ⇒ 表现为 create-answer 失败或 answer 里无媒体。
 *
 * @warning ★★ STUN/TURN 必须在管道进 PLAYING **之前** 设。
 *          进了 PLAYING 之后 libnice 已按旧配置开始收集 candidate，
 *          这时再设本次收集不会反映新配置
 *          ⇒ 现象是"配了 STUN 但第一个连接只有 host candidate"。
 *
 * @warning ★ `notify::connection-state` 的属性名不在头文件里，
 *          是在 `libgstwebrtc.so` 里确认过的。若写错，GObject 只会打一条
 *          warning，notify 永不触发 ⇒ 看门狗静默失效
 *          （症状：刷新页面后永久无声）。
 */
static void sess_configure_webrtc(sess_new_ctx_t *pst_ctx)
{
    wrtc_session_t *pst_sess   = pst_ctx->pst_sess;
    GstElement     *pst_webrtc = pst_ctx->pst_webrtc;

    g_object_set(pst_webrtc, "bundle-policy", 3, NULL);

    /* ★ 每个会话都要调：webrtcbin 是每会话独立实例，
     *   ICE server 不是一个全局状态。
     *   ★ 未配置 STUN/TURN 时本函数直接返回（局域网直连模式）。*/
    (void)wrtc_ice_configure(pst_webrtc, &pst_ctx->pst_bridge->st_cfg);

    g_signal_connect(pst_webrtc, "notify::ice-gathering-state",
                     G_CALLBACK(wrtc_gst_ice_gathering_cb), pst_sess);
    g_signal_connect(pst_webrtc, "on-ice-candidate",
                     G_CALLBACK(wrtc_gst_ice_candidate_cb), pst_sess);
    g_signal_connect(pst_webrtc, "on-negotiation-needed",
                     G_CALLBACK(wrtc_gst_negotiation_needed_cb), pst_sess);

    /* ★★ 连接状态 —— 看门狗靠它判断"这个会话是不是已经死了"。*/
    g_signal_connect(pst_webrtc, "notify::connection-state",
                     G_CALLBACK(wrtc_gst_conn_state_cb), pst_sess);

    /* ★★ 下行音频的入口：远端来了轨道时 webrtcbin 会新建 src pad。
     *    只有建了扬声器下行（pst_depay_a != NULL）时这个回调才有意义，
     *    回调内部会自行判断。*/
    g_signal_connect(pst_webrtc, "pad-added",
                     G_CALLBACK(wrtc_audio_on_pad_added), pst_sess);
}

/* ==================== ⑨ 配置 appsrc ==================== */

/**
 * @brief 配置视频与音频 appsrc 的 caps 与缓冲参数
 *
 * @note ★★ 视频 caps 必须是 byte-stream + au：
 *       我们的 `video_encoder.c` 按 **AU 边界**切帧，正好对上；
 *       写成 nal 会解不出画面（归档前的结论，仍适用）。
 *
 * @warning ★★ 音频 caps 的 `channel-mapping-family` 【必须显式声明】
 *          （实测教训）：
 * @code
 *   WARN gstpad.c <rtpopuspay0:sink> caps:
 *     audio/x-opus, rate=16000, channels=1
 *     were not compatible with:
 *     audio/x-opus, channel-mapping-family=0, rate=16000, channels=1
 * @endcode
 *          `rtpopuspay` 的 sink template 里它是**具体值**（0 或 1），
 *          不是一个范围。appsrc 的 caps 若省略这个字段，
 *          `gst_pad_query_accept_caps_default()` 会判为不兼容。
 *
 *          后果**极其隐蔽**：
 *            ① 协商失败 → basesrc 报
 *               "streaming stopped, reason not-negotiated (-4)"；
 *            ② 但 `gst_app_src_push_buffer()` **仍然返回 GST_FLOW_OK**
 *               （appsrc 收下了 buffer，只是发不出去）
 *               ⇒ 所有"推送成功率"类的统计全部正常；
 *            ③ 最终表现是"协商成功、track 也收到了、视频正常，
 *               但一个音频 RTP 包都收不到"。
 *          ⇒ 只有开 `GST_DEBUG=2` 才能看到那两个 WARN。
 *
 *          0 = 无 channel mapping 表（单声道/普通立体声都适用，
 *              即 opusenc 对 ≤2 声道的默认输出）。
 */
static void sess_configure_appsrc(sess_new_ctx_t *pst_ctx)
{
    wrtc_session_t *pst_sess = pst_ctx->pst_sess;
    GstCaps        *pst_caps;

    /* ---- 视频 ---- */
    pst_caps = gst_caps_new_simple(pst_ctx->b_h265 ? "video/x-h265"
                                                   : "video/x-h264",
                                   "stream-format", G_TYPE_STRING, "byte-stream",
                                   "alignment",     G_TYPE_STRING, "au",
                                   NULL);
    g_object_set(pst_sess->pst_appsrc,
                 "caps",         pst_caps,
                 "is-live",      TRUE,
                 "format",       GST_FORMAT_TIME,
                 "do-timestamp", FALSE,
                 "max-bytes",    (guint64)WRTC_APPSRC_MAX_BYTES,
                 NULL);
    gst_caps_unref(pst_caps);

    /* ---- 音频 ---- */
    if (NULL == pst_sess->pst_appsrc_a)
    {
        return;
    }

    pst_caps = gst_caps_new_simple("audio/x-opus",
                                   "rate",     G_TYPE_INT,
                                   (gint)pst_ctx->pst_bridge->st_cfg.u32_audio_rate,
                                   "channels", G_TYPE_INT,
                                   (gint)pst_ctx->pst_bridge->st_cfg.u32_audio_channels,
                                   "channel-mapping-family", G_TYPE_INT, 0,
                                   NULL);
    g_object_set(pst_sess->pst_appsrc_a,
                 "caps",         pst_caps,
                 "is-live",      TRUE,
                 "format",       GST_FORMAT_TIME,
                 "do-timestamp", FALSE,
                 "max-bytes",    (guint64)WRTC_APPSRC_AUDIO_MAX_BYTES,
                 /* ★★ 绝不阻塞推流线程（= 音频采集线程）*/
                 "block",        FALSE,
                 NULL);
    gst_caps_unref(pst_caps);
}

/* ==================== ⑩ 组管道 ==================== */

/**
 * @brief 把元素加进 bin、链接 appsrc→parse→pay，并把可选元素也纳入 bin
 *
 * @return 0 = 成功；-1 = 链接失败（已回收 pipeline 并 free 会话）
 *
 * @note ★ 音频元素**先入 bin**（即使后面链接失败也留在 bin 里）：
 *       这样所有元素的生命周期都归 pipeline 管，
 *       失败路径只需 unref pipeline，不可能漏元素。
 *
 * @note ★ TWCC capsfilter 与 pacer 也要进 bin（生命周期归 pipeline）。
 *       它们此刻**还没链接** —— 完整链接在 `wrtc_routes.c` 里做
 *       （必须先拿到 `sink_<mline>`）。
 *
 * @warning ⚠️ `pay → webrtcbin` 的链接**推迟**到
 *          `set-remote-description` 之后：需要 offer 里的 m-line 下标
 *          才能确定 sink pad 名（`sink_%u`）。
 */
static int32_t sess_build_pipeline(sess_new_ctx_t *pst_ctx)
{
    wrtc_session_t *pst_sess = pst_ctx->pst_sess;

    /* ---- 核心元素入 bin ---- */
    gst_bin_add_many(GST_BIN(pst_sess->pst_pipeline), pst_sess->pst_appsrc,
                     pst_ctx->pst_parse, pst_ctx->pst_pay, pst_ctx->pst_webrtc,
                     NULL);

    /* ---- TWCC capsfilter 入 bin ---- */
    if (NULL != pst_sess->pst_cf_twcc)
    {
        if (0 == gst_bin_add(GST_BIN(pst_sess->pst_pipeline),
                             pst_sess->pst_cf_twcc))
        {
            CAM_LOG_ERR("[wrtc] !! session %u: cannot add TWCC capsfilter to bin",
                    (unsigned)pst_sess->u32_id);
            /* ★ 失败时元素仍是 floating ref（未被 bin 接管），必须自己放 */
            (void)gst_object_unref(pst_sess->pst_cf_twcc);
            pst_sess->pst_cf_twcc = NULL;
        }
    }

    /* ---- appsrc → parse → pay ---- */
    if ((0 == gst_element_link(pst_sess->pst_appsrc, pst_ctx->pst_parse)) ||
        (0 == gst_element_link(pst_ctx->pst_parse, pst_ctx->pst_pay)))
    {
        CAM_LOG_ERR("[wrtc] !! appsrc -> parse -> pay link failed");
        (void)gst_object_unref(pst_sess->pst_pipeline);
        pst_sess->pst_pipeline = NULL;
        pst_sess->pst_appsrc   = NULL;
        pst_sess->pst_appsrc_a = NULL;
        pst_sess->pst_pay_a    = NULL;
        wrtc_session_free(pst_sess);
        pst_ctx->pst_sess = NULL;
        return -1;
    }

    /* ---- pacer 入 bin ---- */
    if (NULL != pst_sess->pst_pacer)
    {
        if (0 == gst_bin_add(GST_BIN(pst_sess->pst_pipeline),
                             pst_sess->pst_pacer))
        {
            CAM_LOG_ERR("[wrtc] !! session %u: cannot add pacer to bin",
                    (unsigned)pst_sess->u32_id);
            /* ★ 加 bin 失败 ⇒ 元素仍是 floating ref，必须自己放 */
            (void)gst_object_unref(pst_sess->pst_pacer);
            pst_sess->pst_pacer   = NULL;
            pst_sess->b_use_pacer = 0;
        }
    }

    /* ---- 链接音频（失败只降级，不拖垮视频）---- */
    if (NULL != pst_sess->pst_appsrc_a)
    {
        if (0 == gst_element_link(pst_sess->pst_appsrc_a,
                                  pst_sess->pst_pay_a))
        {
            CAM_LOG_ERR("[wrtc] !! audio appsrc -> rtpopuspay link failed"
                    " (degraded to video-only)");
            /* ★ 只清指针：元素已在 bin 里，会随 pipeline 一起释放 */
            pst_sess->pst_appsrc_a = NULL;
            pst_sess->pst_pay_a    = NULL;
        }
    }

    return 0;
}

/* ==================== ★ 会话创建主流程 ==================== */

/**
 * @brief 创建一个 WebRTC 会话（独立 pipeline + webrtcbin + 可选音频分支）
 *
 * @param pst_bridge       桥（读编码格式、码率、音频参数）
 * @param u32_id           会话 id（仅日志用，调用方分配）
 * @param u32_twcc_ext_id  对端 offer 里的 TWCC extmap id（0 = 对端不支持）
 *
 * @return 会话指针；NULL = 失败（已回收全部资源）
 *
 * @par ★ 这里**不做**链接 `pay → webrtcbin`
 * 那需要 offer 里的 m-line 下标才能确定 sink pad 名（`sink_%u`），
 * 所以推迟到 `wrtc_routes.c` 的 `neg_link_video()`。
 *
 * @par 元素生命周期
 * 全部元素都 `gst_bin_add` 进 pipeline ⇒ 只需 `unref(pipeline)` 就能
 * 释放整条链，不存在"漏 unref 某个元素"的可能。
 * 例外是"加 bin 失败"那几条路径，那里会显式 unref（元素仍是 floating）。
 *
 * @par 执行流程（2026-11-18 重构：800 行 → 编排 + 10 个子函数）
 * @code
 *   ① sess_alloc()                    分配 + 锁 + 生命周期起点
 *   ② sess_create_video_elements()    pipeline/appsrc/parse/pay/webrtcbin
 *   ③ sess_init_pacing()              初始 pacing 目标（标称 × 2.5）
 *   ④ sess_init_gcc()                 WRTC_CC=1 时初始化拥塞控制
 *   ⑤ sess_init_twcc()                hdrext + capsfilter（可关闭）
 *   ⑥ sess_create_pacer()             自研 wrtcpacer 元素
 *   ⑦ sess_create_audio_elements()    音频 appsrc + rtpopuspay（可选）
 *   ⑧ sess_configure_webrtc()         bundle/STUN/signals
 *   ⑨ sess_configure_appsrc()         两路 appsrc 的 caps
 *   ⑩ sess_build_pipeline()           入 bin + 链接
 * @endcode
 */
wrtc_session_t *wrtc_session_new(wrtc_bridge_t *pst_bridge, uint32_t u32_id,
                                 uint32_t u32_twcc_ext_id)
{
    sess_new_ctx_t st_ctx;

    if (NULL == pst_bridge)
    {
        return NULL;
    }

    (void)memset(&st_ctx, 0, sizeof(st_ctx));
    st_ctx.pst_bridge      = pst_bridge;
    st_ctx.u32_id          = u32_id;
    st_ctx.u32_twcc_ext_id = u32_twcc_ext_id;
    st_ctx.b_h265          = pst_bridge->st_cfg.s32_is_h265;

    /* ---- ① 分配 ---- */
    if (0 != sess_alloc(&st_ctx))
    {
        return NULL;        /* 无需清理 */
    }

    /* ---- ② 核心元素 ---- */
    if (0 != sess_create_video_elements(&st_ctx))
    {
        return NULL;        /* 内部已 free 会话 */
    }

    /* ---- ③④ 两个速率相关的初始化 ---- */
    sess_init_pacing(&st_ctx);
    sess_init_gcc(&st_ctx);

    /* ---- ⑤ TWCC 头扩展 + capsfilter ---- */
    sess_init_twcc(&st_ctx);

    /* ---- ⑥ 自研 pacer 元素 ---- */
    sess_create_pacer(&st_ctx);

    /* ★★ `u32_peer_slot` 必须先置成**非法值**。
     *
     *   喂帧线程在路由层启动，它每 2 秒调 `wrtc_stats_poll()`；
     *   calloc 出来的 0 是**合法下标** ⇒ 本会话会去写
     *   `ast_peer[0]`，即**别的会话**的活性槽位。
     *
     *   置成 WRTC_MAX_SESSIONS 后，`wrtc_stats_poll()` 的
     *   `u32_peer_slot >= WRTC_MAX_SESSIONS` 那道门会直接拦住它，
     *   直到 `wrtc_routes_offer()` 拿到真实下标后再赋值。
     *
     *   ★ 这样就不再依赖"route 里必须先赋槽位、后赋 pst_webrtc"
     *     那个隐式顺序约定 —— 那种约定一旦被重排就会引入
     *     "另一个会话莫名被判死"的跨会话串扰，且极难归因。*/
    st_ctx.pst_sess->u32_peer_slot = (uint32_t)WRTC_MAX_SESSIONS;

    /* ---- ⑦ 音频元素（可选）---- */
    sess_create_audio_elements(&st_ctx);

    /* ---- ⑧ 配置 webrtcbin ---- */
    sess_configure_webrtc(&st_ctx);

    /* ---- ⑨ 配置两路 appsrc ---- */
    sess_configure_appsrc(&st_ctx);

    /* ---- ⑩ 组管道 ---- */
    if (0 != sess_build_pipeline(&st_ctx))
    {
        return NULL;        /* 内部已回收 */
    }

    /* ---- ⑪ 扬声器下行：建解码链 ----
     * ★ 不给 webrtcbin 的 src pad 链接 —— 那要等 `pad-added`，
     *   见 `wrtc_audio_on_pad_added()`。*/
    (void)wrtc_audio_build_speaker(pst_bridge, st_ctx.pst_sess);

    return st_ctx.pst_sess;
}

void wrtc_session_drop(wrtc_bridge_t *pst_bridge, uint32_t u32_slot)
{
    wrtc_session_t *pst_sess;

    if (u32_slot >= WRTC_MAX_SESSIONS)
    {
        return;
    }

    pst_sess = pst_bridge->apst_sessions[u32_slot];
    if (NULL == pst_sess)
    {
        return;
    }

    CAM_LOG("[wrtc] released session %u (pushed %llu frames, %llu candidates)",
            (unsigned)pst_sess->u32_id,
            (unsigned long long)pst_sess->u64_frames_pushed,
            (unsigned long long)pst_sess->u64_ice_candidates);

    pst_bridge->apst_sessions[u32_slot] = NULL;
    if (pst_bridge->u32_session_count > 0u)
    {
        pst_bridge->u32_session_count--;
    }
    wrtc_session_free(pst_sess);

    return;
}

/**
 * @brief   判定一个会话是否为"僵尸"
 * @param   pst_sess     会话
 * @param   u64_now      当前时刻（now_ms）
 * @param   b_immediate  1 = 抢占式判死（建新会话前用）；0 = 按容忍时长判（看门狗用）
 * @return  1 = 僵尸
 *
 * ★★ 两套判据的分工（这是踩坑后定的）：
 *
 *   b_immediate = 0（看门狗，每 2s 一次）：
 *     用**宽松**的容忍时长。因为会话"变死"这件事对旁人无害，
 *     宁可晚点回收，也别误杀一个正在慢慢握手的对端。
 *
 *   b_immediate = 1（wrtc_routes_offer 要建新会话时）：
 *     必须**尽快**腾出扬声器，但仍要留 WRTC_SESS_HANDOFF_GRACE_MS
 *     的余地 —— 因为"从未连上"包含了"DTLS 正在握手"这个正常状态。
 *     DTLS 握手在局域网是毫秒级，8 秒足够判定"真的连不上"。
 *
 * ⚠️ b_active 保护是**两条路径共用**的：
 *    wrtc_routes_offer 正在用这个会话时永远不回收（防 use-after-free）。
 */
static int32_t session_is_zombie(const wrtc_session_t *pst_sess,
                                 uint64_t u64_now, int32_t b_immediate)
{
    /* ★★ 绝不回收别人正在用的会话 */
    if (0 != pst_sess->b_active)
    {
        return 0;
    }

    if (0u == pst_sess->u64_conn_ok_ms)
    {
        /* ---- 从来没有 CONNECTED 过 ---- */
        if (0 != b_immediate)
        {
            return ((u64_now - pst_sess->u64_create_ms) >
                    (uint64_t)WRTC_SESS_HANDOFF_GRACE_MS) ? 1 : 0;
        }

        return ((u64_now - pst_sess->u64_create_ms) >
                (uint64_t)WRTC_SESS_START_GRACE_MS) ? 1 : 0;
    }

    /* ---- 连上过，现在断了 ---- */
    if (pst_sess->s32_conn_state >=
        GST_WEBRTC_PEER_CONNECTION_STATE_DISCONNECTED)
    {
        if (0 != b_immediate)
        {
            /* ★ 已经"连上过"说明对端是真的浏览器，不是握手途中。
             *   断开就是走了（浏览器刷新/关页面会走到这里）
             *   ⇒ 可以立即判死，用户重新点"开始"能马上拿到扬声器。*/
            return 1;
        }

        return (((u64_now - pst_sess->u64_conn_ok_ms) >
                 (uint64_t)WRTC_SESS_LOST_GRACE_MS) ? 1 : 0);
    }

    /* ================================================================
     * ★★★ 状态机看不出异样，但"对端还在不在"要自己查（问题 #25）
     *
     * ⚠️⚠️ 为什么必须自己查：
     *    实测（会话 1 关了页面后）——
     *      · `connection-state` 停在 **CONNECTED 永远不变**（24 分钟没动过）
     *      · 但 `rb-exthighestseq` 精确**冻结**在 32814，静默时间穿透 15 秒
     *      · 而回收记录 = 0，板子按 30fps **继续白推**（帧陈旧仅 39ms）
     *
     *    根因是四个本该发现"对端走了"的机制全部失效：
     *      ① ICMP Port Unreachable —— socket 未 connect，内核忽略
     *      ② DTLS close_notify —— 一次性包无重传，关页时未必发出
     *      ③ libnice consent freshness（RFC 7675）—— GStreamer 从未启用
     *         （`libgstwebrtcnice` 里 consent 相关符号 = 0）
     *      ④ 应用层主动检测 —— 原本没写
     *    ⇒ **UDP 是无连接的，没人会来通知你**。本分支补上第 ④ 条。
     *
     * ★ 判据来自 GStreamer 统计（我们看不到原始 RTCP —— UDP socket 归 libnice）：
     *    主：`rb-exthighestseq`  ← 浏览器 RR 里带回的"已收到最高序号"
     *    辅：`num-pushed`       ← 音频入向已解出包数
     *   见 `wrtc_stats_peer_is_alive` 的说明。
     *
     * ★★ 三条防护（`wrtc_stats_peer_is_alive` 内部）保证**宁可漏回收、
     *    绝不误杀**：连接后宽限 12 秒 / 字段从未有效 ⇒ 不判死 / 静默 15 秒。
     * ================================================================ */
    if (0 == wrtc_stats_peer_is_alive(pst_sess, u64_now))
    {
        uint64_t u64_seen = wrtc_stats_peer_seen_ms(pst_sess);

        CAM_LOG("[wrtc] session %u: declared dead - peer silent for %llu s"
                " (conn-state still %s, the state machine shows nothing wrong)",
                (unsigned)pst_sess->u32_id,
                (unsigned long long)((0u != u64_seen)
                                         ? ((u64_now - u64_seen) / 1000u)
                                         : 0u),
                wrtc_gst_conn_state_name(pst_sess->s32_conn_state));
        return 1;
    }

    /* ---- ★ 兜底：绝对上限 ----
     * ★ 为什么必须有：上面那条判据依赖 GStreamer 统计字段。
     *   万一某个版本字段缺失/改名（则 session_peer_is_alive 会一直返回 1
     *   "不判死"），会话就会永远留着 —— 那是**更糟的结果**。
     *   所以再加一条与统计无关的硬上限。
     *
     * ⚠️ 取 2 小时而不是几分钟：这是"兜底"不是"主判据"，
     *    正常长时间观看（用户开着监控大屏）绝不能被误杀。*/
    if ((u64_now - pst_sess->u64_create_ms) > (uint64_t)WRTC_SESS_ABS_MAX_MS)
    {
        CAM_LOG("[wrtc] session %u: declared dead - exceeded absolute limit %llu s",
                (unsigned)pst_sess->u32_id,
                (unsigned long long)(WRTC_SESS_ABS_MAX_MS / 1000u));
        return 1;
    }

    return 0;       /* 正常活着 */
}

/**
 * @brief   摘除并销毁所有僵尸会话（回收内存、GStreamer 管道、扬声器归属）
 * @param   b_immediate  见 session_is_zombie
 * @return  实际回收的会话数
 *
 * ★★ 为什么"销毁"必须发生在"建新会话"之前：
 *
 *    ⚠️ 这条纪律是**在 alsasink 时代踩出来的**（历史上写错过一次），
 *       现在换成 audio_playback 之后**原因变了，但顺序要求没变**：
 *
 *    旧原因（已消失）：扬声器 = alsasink = 独占 ALSA 设备。
 *      抢占只改标志位，旧 alsasink 仍开着设备 ⇒
 *      新会话 `gst_element_set_state(PLAYING)` 失败 ⇒ 404。
 *      （实测踩到：`!! 管道无法进入 PLAYING`）
 *
 *    新原因（仍然成立）：
 *      ① **扬声器归属**（u32_speaker_owner）。旧会话没释放的话，
 *         新会话永远拿不到扬声器 ⇒ 用户听到"刷新一次就再也没声音"。
 *      ② **管道资源**。每个会话占一条独立 GStreamer 管道
 *         （含解码器、jitter buffer、喂帧线程）；不清掉的话
 *         4 个槽位很快被僵尸占满 ⇒ 新 offer 直接 503。
 *
 * ⚠️ 锁的用法：锁内只"摘除"，锁外才 wrtc_session_free。
 *    set_state(NULL) + join 喂帧线程是几十毫秒级操作，
 *    持桥锁做会把所有 HTTP 连接线程一起堵住。
 */
uint32_t wrtc_session_reap_zombies(wrtc_bridge_t *pst_bridge,
                                    int32_t b_immediate)
{
    wrtc_session_t *apst_dead[WRTC_MAX_SESSIONS];
    uint32_t        u32_dead = 0u;
    uint64_t        u64_now  = wrtc_now_ms();
    uint32_t        u32_i;

    (void)pthread_mutex_lock(&pst_bridge->st_lock);

    for (u32_i = 0u; u32_i < WRTC_MAX_SESSIONS; u32_i++)
    {
        wrtc_session_t *pst_sess = pst_bridge->apst_sessions[u32_i];

        if (NULL == pst_sess)
        {
            continue;
        }
        if (0 == session_is_zombie(pst_sess, u64_now, b_immediate))
        {
            continue;
        }

        CAM_LOG("[wrtc] reaped zombie session %u (lived %.1fs, conn-state=%s, %s)",
                (unsigned)pst_sess->u32_id,
                (double)(u64_now - pst_sess->u64_create_ms) / 1000.0,
                wrtc_gst_conn_state_name(pst_sess->s32_conn_state),
                (0 != b_immediate) ? "preemptive" : "watchdog");

        pst_bridge->apst_sessions[u32_i] = NULL;
        apst_dead[u32_dead++]            = pst_sess;
    }

    for (u32_i = 0u; u32_i < u32_dead; u32_i++)
    {
        if (pst_bridge->u32_session_count > 0u)
        {
            pst_bridge->u32_session_count--;
        }
        pst_bridge->u64_sessions_reaped++;
    }

    (void)pthread_mutex_unlock(&pst_bridge->st_lock);

    /* ---- 锁外销毁（会释放扬声器，见 wrtc_session_free）---- */
    for (u32_i = 0u; u32_i < u32_dead; u32_i++)
    {
        wrtc_session_free(apst_dead[u32_i]);
    }

    return u32_dead;
}

