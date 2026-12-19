/**
 * @file    webrtc_server.h
 * @brief   WebRTC 多会话管理 —— 支持多个浏览器同时观看
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== 为什么需要这个模块 ====================
 *
 *   关卡 6/7 的 `webrtc_session` 是【单会话】的：自己开一个 UDP socket，
 *   自己完成 DTLS/SRTP/RTCP。第一版只够一个浏览器用。
 *
 *   实测暴露的限制（用户操作序列）：
 *     ① Windows 连上 → 画面正常
 *     ② 手机连上 → 也正常
 *     ③ ★ 但 Windows 的画面【断了】
 *
 * ==================== 根因：为什么单会话必然"顶掉" ====================
 *
 *   ```
 *   浏览器 A ──UDP──►  板子 socket :42000  ◄──UDP── 浏览器 B
 *                          ↑
 *                      只有一个 socket
 *   ```
 *
 *   ICE 要求 DTLS/SRTP/STUN 【共用一个端口】（RFC 8445 §7，关卡 6 的核心设计）。
 *   而 `dtls_session_handshake()` 会对这个 socket 做 `connect()`（关卡 3 坑 #10）。
 *   一旦 connect，**内核只接受该对端的包** —— 所以：
 *
 *     · 浏览器 B 的 ClientHello 根本进不来
 *     · 关卡 6 修的「完整重置」（connect(AF_UNSPEC) 解绑）让 B【能】握上手，
 *       但代价是【销毁 A 的会话】→ A 断流
 *
 *   ★ 这是架构层面的硬约束，不是 bug：
 *     **单 socket + 单会话 ⇒ 要么 A 要么 B，物理上不可能同时。**
 *
 * ==================== 解法：每个客户端一个独立 socket ====================
 *
 *   ```
 *   浏览器 A ──UDP──►  板子 socket :42000  → session #1
 *   浏览器 B ──UDP──►  板子 socket :42001  → session #2
 *   浏览器 C ──UDP──►  板子 socket :42002  → session #3
 *   ```
 *
 *   ★ 这正是 ICE 的【标准做法】—— 每个 peer 一个 candidate，
 *     所以 answer 里本来就可以回不同的端口。
 *     我们只是把这个能力用起来了（`u16_candidate_port` 取会话实际端口）。
 *
 *   ★ 每个会话完全独立：自己的 socket / 端口 / DTLS / SRTP / NACK 缓冲 /
 *     RTP 打包器（seq/timestamp 独立）。互不干扰。
 *
 * ==================== 媒体分发：零改动 ====================
 *
 *   `stream_queue` 本来就支持多消费者（每个消费者有自己的 sequence 进度，
 *   帧被引用计数保护）—— 所以 N 个会话直接共享同一个队列，**无需改动**。
 *
 *   ```
 *   V4L2 → 编码 → stream_queue ─┬→ session #1（浏览器 A）
 *                               ├→ session #2（浏览器 B）
 *                               └→ session #3（浏览器 C）
 *   ```
 *
 * ==================== 会话生命周期 ====================
 *
 *   ```
 *   ① HTTP 收到 offer
 *        ↓ webrtc_server_acquire()
 *   ② 分配一个空闲槽位，创建 session（绑定自己的端口）
 *        ↓
 *   ③ 会话运行（DTLS → SRTP → 推流）
 *        ↓
 *   ④ 回收（两种情况）：
 *        · 客户端断开 → 收到 ICMP → b_has_peer=0 → 空闲超时
 *        · 客户端没握手就跑了 → 一直 IDLE → 空闲超时
 *   ```
 *
 *   ⚠️ **为什么不用"收到新 offer 就销毁旧会话"**：
 *      HTTP 层【无法识别客户端身份】（无 cookie/session id）。
 *      "刷新页面"与"新客户端"在服务端看来完全一样。
 *      → 所以用【空闲超时】回收：谁不再发数据，谁就过期。
 *
 *   ★ 这也修复了单会话版的一个隐性问题：
 *     浏览器刷新时不会立刻顶掉自己的旧会话（旧会话自然超时消失）。
 */

#ifndef WEBRTC_SERVER_H_
#define WEBRTC_SERVER_H_

#include <stdint.h>

#include "webrtc_session.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 常量 ============================ */

/** 最大并发客户端数。
 *  ★ 为什么是 8：
 *    · 每会话约 400KB（NACK 缓冲）+ 少量 SSL 状态 ≈ 500KB
 *    · 8 个 ≈ 4MB，板子内存可接受
 *    · IPC 场景很少超过 8 个并发观看者 */
#define WEBRTC_SERVER_MAX_CLIENTS   (8u)

/** 空闲回收超时（秒）。
 *
 *  ★ 判据：距离【最后一次收到该客户端的包】超过这个时间 → 回收。
 *
 *  ⚠️ 为什么不能太短：
 *    浏览器在画面静止时仍会定期发 RR（通常 1~5 秒一个），
 *    但如果网络抖动导致 RR 晚到，短超时会把正常会话误杀。
 *
 *  ⚠️ 为什么不能太长：
 *    浏览器刷新后旧会话要等这么久才释放槽位。8 个槽位下，
 *    30 秒内刷新 8 次就会耗尽。
 *
 *  ★ 15 秒的取舍：浏览器 RR 间隔（1~5s）的 3 倍以上（容错），
 *    同时刷新场景下 15 秒内能回收（8 槽位足够周转）。*/
#define WEBRTC_SERVER_IDLE_TIMEOUT_SEC  (15u)

/** 从未握手成功的会话的超时（秒）。
 *  ★ 比上面短 —— 因为这种会话"什么都没建立"：
 *    可能只是探测端口、或者 DTLS 失败后浏览器放弃了。
 *    早点释放槽位。*/
#define WEBRTC_SERVER_HANDSHAKE_TIMEOUT_SEC (10u)

/* ============================ 统计 ============================ */

typedef struct
{
    uint32_t u32_active;        /**< 当前活跃会话数 */
    uint32_t u32_max_active;    /**< 历史最高并发（观察用）*/
    uint64_t u64_created;       /**< 累计创建的会话数 */
    uint64_t u64_expired;       /**< 因空闲超时回收的会话数 */
    uint64_t u64_failed_create; /**< 创建失败次数（端口耗尽？）*/
    uint32_t u32_free_slots;    /**< 当前空闲槽位 */
} webrtc_server_stats_t;

/* ============================ 配置 ============================ */

/**
 * @brief 服务器配置
 *
 * @note ★ 会话级的配置在这里给一次，之后每个新会话都用同一份
 *          （除了端口 —— 每个会话从 u16_port_base 递增分配）。
 */
typedef struct
{
    /** UDP 起始端口。
     *  第 N 个并发的会话用 u16_port_base + N。
     *  ★ 传 0 表示让内核分配（从 base 开始尝试）。*/
    uint16_t    u16_port_base;

    const char *psz_cert_path;
    const char *psz_key_path;
    const char *psz_local_ip;       /**< ★ 必需：浏览器能访问到的板子 IP */
    const char *psz_sprop_parameter_sets;
    const char *psz_profile_level_id;

    uint32_t    u32_fps;
    int32_t     s32_is_h265;

    /** 媒体来源（所有会话共享同一个队列 —— 零拷贝分发）*/
    stream_queue_t *pst_stream_queue;

    /** IDR 请求钩子（所有会话共用）*/
    int32_t (*fn_request_idr)(void *p_user);
    void     *p_idr_user;

    /* ================================================================
     * ★★ 关卡 9：拥塞控制（GCC）的码率应用钩子
     *
     * ⚠️ 多会话下的**语义问题（一个尚未解决的架构限制）**：
     *
     *   每个会话独立跑一套 BWE，各自算出自己的目标码率。
     *   但**编码器只有一台** —— 给它设的码率是全局的。
     *
     *   所以多客户端时，谁说了算？
     *
     *   我们当前的策略：**谁最后算出就谁说了算**（即"取最新的"）。
     *   ⚠️ 这**不是最优的** —— 理想应该是 `min(所有会话的目标码率)`
     *      （木桶效应：最差的那条链路决定编码器该发多快）。
     *
     *   ★ 为什么先这样做：
     *     局域网测试场景下各客户端带宽接近，取最新足够用。
     *     而且修正它需要跨会话聚合 —— 属于后续优化。
     *   ⚠️ 但必须**记录这个已知限制**，否则将来看到
     *      "两个客户端时码率抖动"会以为是无缘无故的 bug。
     *
     * ★ 单会话（`webrtc_session` 直接用时）没有这个问题。
     * ================================================================ */
    int32_t (*fn_apply_bitrate)(void *p_user, uint32_t u32_bps);
    void     *p_bps_user;

    /** GCC 码率上下限 / 初始值（bps）。★ 传 0 用项目默认（100k / 8M / 4M）*/
    uint32_t    u32_bwe_min_bps;
    uint32_t    u32_bwe_max_bps;
    uint32_t    u32_bwe_init_bps;

} webrtc_server_config_t;

/* ============================ 句柄 ============================ */

typedef struct webrtc_server_t webrtc_server_t;

/* ============================ 生命周期 ============================ */

/**
 * @brief   创建多会话服务器
 * @return  成功: 句柄; 失败: NULL
 * @note    非阻塞。不绑定任何端口 —— 端口在 acquire 时才分配。
 */
webrtc_server_t *webrtc_server_create(const webrtc_server_config_t *pst_cfg);

/** 销毁（会停止并释放所有会话）*/
void webrtc_server_destroy(webrtc_server_t *pst_srv);

/**
 * @brief   设置日志回调（透传给每个新建的会话）
 */
void webrtc_server_set_log(webrtc_server_t *pst_srv, webrtc_log_fn fn_log,
                           void *p_log_user);

/* ============================ 会话获取（HTTP 层调用）============================ */

/**
 * @brief   为一个新 offer 获取一个会话
 *
 * @param   pst_srv     服务器
 * @param   psz_err     出错时的原因（可为 NULL）
 * @param   u32_err_cap psz_err 容量
 *
 * @return  成功: 会话句柄（★ 不要销毁它 —— 归服务器管）;
 *          失败: NULL（已无空闲槽位 / 创建失败）
 *
 * @note    ★★ 线程安全（HTTP 线程调用）。
 *
 *          ★ 分配流程：
 *            ① 回收已过期的会话（顺便腾槽位）
 *            ② 找空闲槽位
 *            ③ 从 base 端口开始尝试绑定（跳过被占的）
 *            ④ 创建 + 启动会话
 *
 *          ⚠️ 返回的会话【不能】由调用方销毁 ——
 *             生命周期归服务器（超时自动回收）。
 *             这与单会话版 `webrtc_session_create` 的语义不同，
 *             不要混用。
 *
 *          ⚠️ 若返回 NULL，HTTP 层应回 503（服务不可用）而不是 400 ——
 *             这不是客户端的错。
 */
webrtc_session_t *webrtc_server_acquire(webrtc_server_t *pst_srv,
                                        char *psz_err, uint32_t u32_err_cap);

/**
 * @brief   主动回收过期会话（一般不需要手工调 —— acquire 会自动做）
 *
 * @return 本次回收的会话数
 *
 * @note    ★ 暴露出来是为了让 media_pipeline 的周期统计能顺带触发回收，
 *            这样"没有新 offer 时"也能及时释放资源。
 */
uint32_t webrtc_server_reap(webrtc_server_t *pst_srv);

/* ============================ 观测 ============================ */

/** 读统计 */
int32_t webrtc_server_get_stats(webrtc_server_t *pst_srv,
                                webrtc_server_stats_t *pst_out);

/**
 * @brief   汇总所有活跃会话的统计
 *
 * @note    ★ 用于 /api/webrtc/status —— 让排障时能看到"总共"的收发量，
 *            同时能看到每路的状态。
 */
typedef struct
{
    webrtc_session_stats_t st_sum;  /**< 所有活跃会话的累加 */

    uint32_t u32_clients;           /**< 活跃会话数 */

    /** 每个会话的摘要（便于看"哪一路在动"）*/
    struct
    {
        uint16_t       u16_port;
        webrtc_state_t en_state;
        uint32_t       u32_frames;
        uint32_t       u32_packets;
        uint32_t       u32_recv_total;
    } ast_clients[WEBRTC_SERVER_MAX_CLIENTS];

} webrtc_server_aggregate_t;

int32_t webrtc_server_get_aggregate(webrtc_server_t *pst_srv,
                                    webrtc_server_aggregate_t *pst_out);

/** 取第一个活跃会话的指纹（所有会话共用同一证书 → 指纹相同）*/
int32_t webrtc_server_get_fingerprint(webrtc_server_t *pst_srv,
                                      char *psz_out, uint32_t u32_cap);

#ifdef __cplusplus
}
#endif

#endif /* WEBRTC_SERVER_H_ */
