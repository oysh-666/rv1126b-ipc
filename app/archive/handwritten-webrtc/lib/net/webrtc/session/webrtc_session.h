/**
 * @file    webrtc_session.h
 * @brief   WebRTC 会话（关卡 6 ⭐ 里程碑）—— 把前 5 关全部串起来
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== 这个模块在全景里的位置 ====================
 *
 *   V4L2 → frame_pool → 编码线程 → stream_queue ─┬→ RTSP server（已有，不动）
 *                                                └→ webrtc_session（本模块）
 *                                                     │
 *        ┌────────────────────────────────────────────┘
 *        │
 *        │  ① 收 UDP 包（与 STUN 共端口）           ← 关卡 2
 *        │     ├─ STUN Binding Request → 回响应
 *        │     ├─ DTLS 握手包          → DTLS 状态机 ← 关卡 3
 *        │     └─ SRTP 媒体包          → 解密（第一版不做双向）
 *        │
 *        │  ② DTLS 握手完成
 *        │     → dtls_srtp_pair_create_from_dtls()  ← 关卡 4
 *        │       （拿到收发两套 SRTP 密钥）
 *        │
 *        │  ③ 取帧 → RTP 打包 → SRTP 加密 → sendto  ← 关卡 1 + 6
 *        │
 *        └─── ④ SDP 交换（HTTP 信令）              ← 关卡 5
 *
 * ==================== ⚠️⚠️ 本模块最容易错的三个点 ====================
 *
 * 【① DTLS 与 SRTP 必须共用同一个 UDP socket】
 *
 *   浏览器只往一个候选地址发包（ICE 硬性要求）。所以：
 *     · DTLS 用的 socket  ===  SRTP 用的 socket  ===  收 STUN 的 socket
 *   如果在 webrtc_session_create 里给 DTLS 另开一个 socket，
 *   会表现为"DTLS 握手永远超时"（包发到了另一个端口）。
 *
 *   → 所以本模块自己持有 socket，把 fd 交给 dtls_session_handshake()。
 *     而 dtls_session 内部会用 BIO_new_dgram(fd, BIO_NOCLOSE) 包装它，
 *     且【不会】关闭它（BIO_NOCLOSE）—— 生命周期归本模块管。
 *
 * 【② 发送方向用 server_key，接收方向用 client_key】
 *
 *   dtls_srtp_pair 已经封装好了（内部建了两个 srtp_session_t）。
 *   但要知道：本模块是 DTLS server（SDP 里写 setup:passive）。
 *   详见 dtls_srtp.h 的说明。
 *
 * 【③ 关键帧同步：没拿到 IDR 前必须丢弃 P 帧】
 *
 *   与 RTSP 完全一样的逻辑（rtsp_sender.c 里的 waiting_keyframe）。
 *   从 P 帧起播 → 解码器无法建立参考 → **永久黑屏**。
 *   这是"连上了但黑屏"最常见的原因之一。
 */

#ifndef WEBRTC_SESSION_H_
#define WEBRTC_SESSION_H_

#include <stdint.h>

#include "sdp_builder.h"
#include "stream_queue.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 常量 ============================ */

/** 默认监听端口。
 *  ⚠️ 不能与 RTSP 的 554 冲突。WebRTC 用随机高位端口更规范，
 *     这里给固定值便于调试（进程重启后端口不变，浏览器缓存友好）。 */
#define WEBRTC_DEFAULT_PORT         (42000u)

/** ICE 凭据长度（关卡 5 生成，这里只是缓冲上限）*/
#define WEBRTC_UFRAG_MAX            (64u)
#define WEBRTC_PWD_MAX              (64u)

/** DTLS 握手超时（秒）。★ 给足时间：ICE 检查可能先跑一会儿 */
#define WEBRTC_DTLS_TIMEOUT_SEC     (30u)

/** 发送线程的取帧超时（毫秒）。小于帧间隔，保证能及时响应停止 */
#define WEBRTC_FETCH_TIMEOUT_MS     (200u)

/** 对端 candidate 上限（与 sdp_builder.h 的 SDP_MAX_CANDIDATES 一致）*/
#define WEBRTC_MAX_REMOTE_CANDS     (16u)

/* ============================ 状态 ============================ */

typedef enum
{
    WEBRTC_STATE_IDLE = 0,      /**< 刚创建，还没收到 offer */
    WEBRTC_STATE_ANSWERED,      /**< 已回 answer，等浏览器开始 DTLS */
    WEBRTC_STATE_DTLS_DONE,     /**< DTLS 握手完成，密钥已导出 */
    WEBRTC_STATE_STREAMING,     /**< 正在推媒体 */
    WEBRTC_STATE_FAILED         /**< 出错（看 stats 里的错误计数）*/

} webrtc_state_t;

/* ============================ 统计 ============================ */

typedef struct
{
    /* ---- 信令 ---- */
    uint64_t u64_offer_received;
    uint64_t u64_offer_parse_failed;
    uint64_t u64_answer_built;
    uint64_t u64_answer_build_failed;

    /* ---- 网络收包 ---- */
    uint64_t u64_recv_total;
    uint64_t u64_recv_stun;         /**< 其中 STUN（已回响应）*/
    uint64_t u64_recv_dtls;         /**< DTLS 握手包 */
    uint64_t u64_recv_srtp;         /**< SRTP 媒体包（第一版只计数不解密）*/

    /** ★ ICMP 错误计数（ECONNREFUSED/EHOSTUNREACH 等）。
     *
     *  为什么单列：客户端关闭时内核会为已 connect 的 UDP socket
     *  排队 ICMP Port Unreachable，下一次 recv 返回 ECONNREFUSED。
     *  这不是故障 —— 但如果处理不当（break 退出线程）会让整个
     *  服务端永久失聪。
     *  ★ 排障判据：这个值 > 0 且 suddenly 增大 = 客户端刚断开。
     *    但 dtls_ok 仍能在新客户端连上时增长（说明修复生效）。*/
    uint64_t u64_recv_icmp_errors;

    /* ---- DTLS ---- */
    uint64_t u64_dtls_attempts;
    uint64_t u64_dtls_ok;
    uint64_t u64_dtls_failed;

    /* ---- 发送 ---- */
    uint64_t u64_frames_sent;
    uint64_t u64_frames_dropped_no_key;  /**< 因"还没等到关键帧"丢弃的 */
    uint64_t u64_packets_sent;
    uint64_t u64_bytes_sent;
    uint64_t u64_send_errors;

    /* ---- SRTCP / RTCP 反馈（关卡 7）---- */
    uint64_t u64_recv_srtcp;        /**< 收到的 SRTCP 包数（已解密）*/
    uint64_t u64_srtcp_failed;      /**< SRTCP 解密失败数（auth/replay 之外）*/
    uint64_t u64_rtcp_pli;          /**< 收到的 PLI 数（浏览器请求关键帧）*/
    uint64_t u64_rtcp_fir;          /**< 收到的 FIR 数 */
    uint64_t u64_rtcp_nack_blocks;  /**< 收到的 NACK FCI 块数 */
    uint64_t u64_rtcp_rr;           /**< 收到的 RR 数 */

    /* ---- NACK 重传（关卡 7）---- */
    uint64_t u64_nack_requested;    /**< NACK 请求的包总数（展开后）*/
    uint64_t u64_nack_retransmitted;/**< 成功重传的包数 */
    uint64_t u64_nack_miss;         /**< 未命中（太旧/从未发过）*/
    uint64_t u64_idr_requested;     /**< 因 PLI/FIR 请求 IDR 的次数 */

    /* ---- ★ 关卡 9：拥塞控制（GCC）---- */
    uint64_t u64_twcc_feedback;     /**< 收到的 TWCC 反馈包数 */
    uint64_t u64_twcc_bad;          /**< TWCC 解析失败的次数 */
    uint64_t u64_twcc_packets_ok;   /**< TWCC 里确认收到的包总数 */
    uint64_t u64_twcc_packets_lost; /**< TWCC 里未收到的包总数 */
    uint64_t u64_gcc_over_count;    /**< 判定过载的次数（降码率）*/
    uint64_t u64_gcc_under_count;   /**< 判定低载的次数 */
    uint64_t u64_gcc_bps_changes;   /**< 码率变化次数（实际应用给编码器）*/
    uint64_t u64_gcc_send_hist_miss;/**< 发送记录表未命中数（表太小/反馈太慢）*/

    /* ---- ★ NACK 缓冲的诊断（关卡 7 遗留问题的排查用）---- */
    uint64_t u64_nack_buf_stored;   /**< 存入缓冲的包总数 */
    uint64_t u64_nack_buf_evicted;  /**< 被新包覆盖（淘汰）的旧包数 */
    uint64_t u64_nack_buf_hit;      /**< 缓冲命中的次数（与 nack_retransmitted 应一致）*/
    uint32_t u32_nack_buf_slots;    /**< 缓冲槽位数 */

    /* ================================================================
     * ★★★ NACK 未命中的【原因分解】（关卡 9 排障）
     *
     * 为什么必须分类：
     *   "未命中 100%" 这个数字【无法指导修复】。三种原因的修法完全不同：
     *
     *   | 字段                  | 含义                      | 修法 |
     *   |---|---|---|
     *   | u64_nack_buf_miss_never | 槽位为空（从未存过）        | put 没走到 / 序号空间不一致 |
     *   | u64_nack_buf_miss_old   | 请求的太旧，已被覆盖        | ★ 扩容量有效 |
     *   | u64_nack_buf_miss_new   | 请求的比存过的还新（没发过）| ★ 问题在打包侧，扩容量【无用】|
     *   | u64_nack_buf_miss_len   | 序号对上但长度超输出缓冲    | 缓冲常量不一致 |
     *
     *   ⚠️⚠️ 教训：我一开始只看总未命中率，就断定"容量不够"，
     *      把 256 扩到 2048 —— 结果 `hit` 仍然是 0。
     *      没有分类就只能靠猜，而猜错的代价是白改一轮 + 白上板一轮。
     * ================================================================ */
    uint64_t u64_nack_buf_miss_never;   /**< 未命中：槽位为空 */
    uint64_t u64_nack_buf_miss_old;     /**< 未命中：请求的太旧（已覆盖）*/
    uint64_t u64_nack_buf_miss_new;     /**< 未命中：请求的比存过的还新 */
    uint64_t u64_nack_buf_miss_len;     /**< 未命中：长度超输出缓冲 */

    /** ★ 最后一次未命中时，槽位里实际躺着的序号（与请求的 seq 对照看）*/
    uint32_t u32_nack_buf_miss_slot_seq;

    /* ================================================================
     * ★ 丢包注入统计（排障用，见 webrtc_session.c 里 s32_fake_loss_pct）
     *
     * 只在设置了 `CAM_FAKE_LOSS_PCT` 时才会增长。
     * ★ 存在的意义：**证明注入真的生效了**。
     *   否则"没看到 NACK"永远有两种解释 ——
     *   ① 注入没生效（包其实都发出去了）② 重传逻辑有问题，
     *   而这两种解释需要完全相反的修法。有了这个计数就能区分。
     * ================================================================ */
    uint64_t u64_fake_loss_dropped;
    uint32_t u32_last_nack_req_seq; /**< 最近一次请求重传的 seq（排障）*/
    uint32_t u32_last_sent_seq;     /**< 最近已发送的 seq（排障）*/
    /** ★★ NACK 请求的 seq 与"当时最新已发 seq"的**峰值**间距。
     *
     *  ⚠️⚠️ 为什么用**峰值**而不是"最后一刻的瞬时值"：
     *
     *    我最初只记 "最后一次请求的 seq"，然后在 get_stats 里
     *    与"当前最新 seq"相减 —— 但**两个时刻不同**：
     *      最后一次 NACK 发生在很久以前（浏览器会集中爆发后长时间不发）
     *      而当前最新 seq 还在涨
     *    → 算出的间距虚高（实测报 16363，而爆发当时只有 512！）
     *
     *  ★ 真正有意义的是"**请求发生时**落后的包数"——
     *    它决定了缓冲该开多大。用峰值即可反映最坏情况。
     *
     *  ⚠️ 且必须**命中与未命中都记录**（见 retransmit_one 的说明）：
     *     只在失败路径采集，会导致"修好之后失去预警能力"。
     *  ★ 本值应该与 `NACK_BUFFER_DEFAULT_SLOTS` 比较：
     *    若峰值接近或超过槽位数 → 缓冲又该扩了。*/
    uint32_t u32_nack_seq_gap_peak;

    /* ================================================================
     * ★★ 关卡 10：降噪诊断（从外部验证降噪是否真在工作）
     *
     * ⚠️⚠️ 为什么必须暴露这两个字段 —— 实测踩过的坑：
     *
     *   调用方 `webrtc_session.c` 用 `memset(&st_cap_cfg, 0, ...)`
     *   初始化配置，然后只填了 pga/volume/alc/auto_gain ——
     *   **漏填 `s32_denoise_on`**，于是它保持 0。
     *
     *   而 `audio_capture` 只把**负数**当"用默认值"：
     *       if (st_cfg.s32_denoise_on < 0) { ... = 1; }
     *   ⇒ 0 被当成"显式关闭" ⇒ 降噪器建了、日志打了"已就绪"、
     *     但 `audio_ns_process()` 走直通分支，**一帧都没处理**。
     *
     *   用户反馈"跟之前基本没区别"，而**日志毫无提示**。
     *
     *   ★ 教训：初始化日志必须能区分"建好了"和"真的在工作"。
     *     所以这里加帧计数，并在 /api/webrtc/status 暴露：
     *       · ns_frames 持续增长 ⇒ 降噪真的在处理 ✅
     *       · ns_frames 停在 0    ⇒ 降噪未启用 ❌
     * ================================================================ */
    uint64_t u64_ns_frames;         /**< 实际降噪处理过的帧数 */
    uint64_t u64_ns_bypass;         /**< 直通（未降噪）的帧数 */

    /* ---- ★ 关卡 9：pacer（令牌桶）---- */
    uint64_t u64_pacer_dropped;     /**< 因队列满被丢弃的包数 */
    uint64_t u64_pacer_send_errors; /**< pacer 发送失败数 */
    uint32_t u32_pacer_queue_len;   /**< pacer 队列当前长度（瞬时值）*/
    uint32_t u32_gcc_bps;           /**< GCC 当前算出的目标码率（bps）*/
    uint32_t u32_gcc_recv_bps;      /**< GCC 测到的接收码率（bps）*/

    /* ★★ 关卡 9 诊断：延迟梯度的两个关键量
     *
     *  ⚠️ 这两个是判断"OVER 是真过载还是误报"的**唯一直接证据**：
     *
     *    · estimate —— Kalman 滤波后的延迟梯度（微秒）
     *        物理含义："排队延迟的变化趋势"
     *          ≈ 0  → 无排队（畅通）
     *          > 0  → 队列在堆积
     *    · thresh   —— 当前自适应阈值（微秒）
     *
     *  ★ 判据：**estimate 应该明显小于 thresh**（局域网下）。
     *     若 estimate 经常接近甚至超过 thresh（比如 8000 vs 6000）
     *     而链路明明是空闲的 → **OVER 是误报** →
     *     根因多半在延迟梯度计算（时钟、序号配对、到达时刻解析）。
     *
     *  ⚠️ 没有这两个值就只能看到"over 计数在涨"，
     *     无法区分"真过载"与"误报" —— 那样的排障是盲的。*/
    int64_t  s64_gcc_estimate_us;   /**< Kalman 滤波后的延迟梯度 */
    int64_t  s64_gcc_thresh_us;     /**< 当前自适应阈值 */
    uint32_t u32_gcc_loss_permille; /**< 平滑丢包率（千分之）*/
    int32_t  s32_gcc_state;         /**< GCC 状态机（0=inc 1=dec 2=hold）*/

} webrtc_session_stats_t;

/* ============================ 配置 ============================ */

/**
 * @brief 会话配置
 *
 * @note  ★ 所有 psz_* 字符串的生命周期须覆盖整个会话 ——
 *          本模块只存指针，不拷贝（这些值来自 media_config，本来就长期存在）。
 */
typedef struct
{
    uint16_t    u16_port;           /**< UDP 监听端口（DTLS/SRTP/STUN 共用）*/

    /** 证书与私钥文件路径。
     *  ★ 生产必须给固定文件 —— 自动生成的证书每次启动都变，
     *    指纹会跟着变，浏览器缓存的 SDP 就失效了。
     *    传 NULL 则自动生成（仅调试）。*/
    const char *psz_cert_path;
    const char *psz_key_path;

    /** 媒体参数 */
    uint32_t    u32_fps;            /**< 帧率（合成 RTP 时间戳用）*/
    int32_t     s32_is_h265;        /**< 0 = H.264（第一版只支持 H.264）*/

    /** 我们报给浏览器的候选地址（板子 IP）。
     *  ★ 必须填【浏览器能访问到的那个 IP】。
     *    板子有 eth0(192.168.0.158) + usb0(adb 网段)，
     *    填错了浏览器连不上 —— 而且报错在浏览器侧，本地看不到。*/
    const char *psz_local_ip;

    /** 参数集（Base64 的 "SPS,PPS"），可为 NULL。
     *  ★ 正式实现要从 video_encoder 的缓存取（见文档 §2.6 的坑）。
     *    第一版可以先给死值，或留 NULL（靠带内参数集兜底）。*/
    const char *psz_sprop_parameter_sets;

    /** 声明给浏览器的 profile-level-id。
     *  ★ 策略 A：填真实值 "640028"（推荐）
     *    策略 B：NULL（默认 "42e01f"，与 Chrome offer 一致）*/
    const char *psz_profile_level_id;

    /** 媒体来源（与 RTSP 共用同一个队列，零拷贝）*/
    stream_queue_t *pst_stream_queue;

    /* ================================================================
     * 关卡 7：RTCP 反馈的响应钩子
     * ================================================================ */

    /**
     * @brief 请求编码器立刻产生一个 IDR（关键帧）
     *
     * @param p_user  调用方上下文（就是下面 p_idr_user）
     * @return 0 成功；负值失败（忽略即可，不影响链路）
     *
     * @note  ★ 为什么用【回调】而不是直接依赖 video_encoder：
     *          本模块要能在开发机上独立测试（webrtc_probe 没有编码器）。
     *          回调让依赖反转 —— 与 cam_log 的设计理由一致。
     *
     *        ★ 触发时机（PLI / FIR）：
     *          · 浏览器解码器发现预测链断裂 → 发 PLI
     *          · 我们的编码器收到 PLI 应【立刻】插一个 IDR，
     *            而不是等 GOP 到期（GOP=30@30fps → 最长等 1 秒）
     *
     *        ⚠️ 实现要【非阻塞】（它在收包线程里被调用）——
     *           video_encoder_request_idr() 只是设标志，符合要求。
     *
     *        ★ 可以为 NULL（则忽略 PLI/FIR，退化为关卡 6 的行为）。
     */
    int32_t (*fn_request_idr)(void *p_user);
    void     *p_idr_user;

    /* ================================================================
     * 关卡 9：拥塞控制（GCC）的码率应用钩子
     * ================================================================ */

    /**
     * @brief 把 GCC 算出的新目标码率应用到编码器
     *
     * @param p_user     调用方上下文（就是下面 p_bps_user）
     * @param u32_bps    新的目标码率（bps）
     * @return 0 成功；负值失败（忽略即可，下一轮会重试）
     *
     * @note  ★ 为什么也用回调（同 `fn_request_idr` 的理由）：
     *          本模块要能在开发机上独立测试（webrtc_probe 没有编码器），
     *          而且避免 `lib/net` 反向依赖 `lib/codec`。
     *
     *        ★★ 调用【不在】收包线程里，而是在**发送线程**里：
     *           `video_encoder_set_bps()` 是重操作（重建码率控制、
     *           可能触发 IDR）。在收包线程里做会阻塞收包
     *           → 反馈处理变慢 → 反过来加剧拥塞。
     *           所以 BWE 只把"码率变了"这个事实报出来，
     *           由发送线程在取帧的间隙里顺手应用。
     *           → 详见 webrtc_session.c 里 s32_bps_dirty 的说明。
     *
     *        ⚠️ 实现要注意幂等：同一个码率重复调用不应该造成副作用
     *          （我们己经在内部做了一次去重，见 u32_applied_bps）。
     *
     *        ★ 可以为 NULL（则算出的码率只记录在统计里，不改编码器）。
     */
    int32_t (*fn_apply_bitrate)(void *p_user, uint32_t u32_bps);
    void     *p_bps_user;

    /** GCC 码率上下限（bps）。★ 传 0 用默认（100k / 8M）
     *
     *  ⚠️ 上限很关键：如果设得比链路实际带宽还高很多，
     *      码率会一直涨到上限然后被 OVER 打回来 —— 反复横跳。
     *      应设成"你知道链路一定撑不住"的值（8M 对 1080p 足够）。*/
    uint32_t u32_bwe_min_bps;
    uint32_t u32_bwe_max_bps;

    /** GCC 的初始码率（bps）。★ 传 0 用项目默认（4 Mbps，对齐 video_encoder）
     *
     *  ★ 为什么需要显式给：BWE 在**收到第一个反馈之前**就得给编码器一个值，
     *    而那个值决定了"开头几帧的质量"。
     *    起太高 → 一上来就冲垮链路 → 开头卡；起太低 → 开头糊。*/
    uint32_t u32_bwe_init_bps;

} webrtc_session_config_t;

/* ============================ 句柄 ============================ */

typedef struct webrtc_session_t webrtc_session_t;

/* ============================ 生命周期 ============================ */

/**
 * @brief   创建会话（绑定端口，但不启动线程）
 * @return  成功: 句柄; 失败: NULL
 * @note    非阻塞。绑定的 socket 会被 DTLS / SRTP / STUN 三方共用。
 */
webrtc_session_t *webrtc_session_create(const webrtc_session_config_t *pst_cfg);

/**
 * @brief   销毁（自动 stop）
 */
void webrtc_session_destroy(webrtc_session_t *pst_session);

/**
 * @brief   启动收包线程 + 发送线程
 * @return  0: 成功; -1: 失败
 */
int32_t webrtc_session_start(webrtc_session_t *pst_session);

/**
 * @brief   停止（等线程退出）
 * @return  0: 成功; -1: 失败
 */
int32_t webrtc_session_stop(webrtc_session_t *pst_session);

/**
 * @brief   设置日志回调（须在 start 之前）
 */
typedef void (*webrtc_log_fn)(const char *psz_line, void *p_user);

void webrtc_session_set_log(webrtc_session_t *pst_session,
                            webrtc_log_fn fn_log, void *p_log_user);

/* ============================ 信令 API（HTTP 层调用）============================ */

/**
 * @brief   处理浏览器发来的 offer，生成 answer
 *
 * @param   pst_session 会话
 * @param   psz_offer   offer SDP 文本
 * @param   psz_answer  输出缓冲
 * @param   u32_cap     psz_answer 容量（建议 SDP_ANSWER_BUF_BYTES）
 *
 * @return  0: 成功; 负值: 错误码（见下面的 WEBRTC_ERR_*）
 *
 * @note    ★ 线程安全（内部加锁）—— HTTP 层在别的线程调用。
 *          ★ 这是唯一会改变会话状态的对外接口：
 *            IDLE → ANSWERED，同时启动 DTLS 等待。
 *          ★ 收到新的 offer 会重置会话（重新握手）——
 *            允许浏览器刷新页面后重连。
 */
int32_t webrtc_session_handle_offer(webrtc_session_t *pst_session,
                                    const char *psz_offer, char *psz_answer,
                                    uint32_t u32_cap);

/**
 * @brief   取当前状态
 */
webrtc_state_t webrtc_session_get_state(const webrtc_session_t *pst_session);

/**
 * @brief   取状态的可读字符串
 */
const char *webrtc_session_state_str(webrtc_state_t en_state);

/**
 * @brief   读统计
 */
int32_t webrtc_session_get_stats(const webrtc_session_t *pst_session,
                                 webrtc_session_stats_t *pst_out);

/**
 * @brief   取证书指纹（要写进 SDP，也可给运维核对）
 */
int32_t webrtc_session_get_fingerprint(const webrtc_session_t *pst_session,
                                       char *psz_out, uint32_t u32_cap);

/** 错误码 */
#define WEBRTC_ERR_PARAM        (-1)
#define WEBRTC_ERR_SDP_PARSE    (-2)    /**< offer 解析失败 */
#define WEBRTC_ERR_SDP_BUILD    (-3)    /**< answer 生成失败 */
#define WEBRTC_ERR_STATE        (-4)    /**< 状态不对（比如还没 init）*/
#define WEBRTC_ERR_INTERNAL     (-5)

#ifdef __cplusplus
}
#endif

#endif /* WEBRTC_SESSION_H_ */
