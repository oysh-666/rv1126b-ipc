/**
 * @file    webrtc_session.c
 * @brief   WebRTC 会话实现（关卡 6 ⭐ 里程碑）
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== 线程模型（★ 先看懂这个）====================
 *
 *   线程 A（recv）：poll(socket) → 分流 STUN / DTLS / SRTP
 *   线程 B（send）：stream_queue_get → RTP 打包 → SRTP 加密 → sendto
 *   线程 C（HTTP，外部）：webrtc_session_handle_offer → 改状态
 *
 *   ⚠️ 关键约束：**socket 是共享资源**
 *     · 线程 A 在读，线程 B 在写 —— UDP socket 的读写是独立的，安全
 *     · 但 DTLS 握手期间，SSL 对象只能有一个线程碰（我们让它走线程 A）
 *
 *   ⚠️ 状态机跨线程：用互斥锁保护，粒度尽量小（只在改状态时持锁）。
 *
 * ==================== 分流逻辑（本模块的核心）====================
 *
 *   UDP 包到达
 *      │
 *      ├─ 前 4 字节 == 0x2112A442 ?  → STUN（交给 stun_server_handle_packet）
 *      │                                ↑ 这是 RFC 5389 的 Magic Cookie
 *      │
 *      ├─ 首字节 20~63 ?            → DTLS（ContentType: 20=CCS 21=Alert
 *      │                                22=Handshake 23=AppData）
 *      │                                23 在 DTLS 里用于 SCTP，SRTP 不走这
 *      │
 *      └─ 其他                       → SRTP 媒体（第一版只计数）
 *
 *   ★ 为什么 STUN 用 Magic Cookie 而不是端口区分：
 *     ICE 要求所有东西共用一个端口（RFC 8445 §7），所以只能靠内容判断。
 *
 * ==================== 与 RTSP 的关系 ====================
 *
 *   RTSP：一个 TCP 连接 = 一个 rtsp_client（每客户端一套 seq/timestamp）
 *   WebRTC：一个 UDP 会话 = 一个 webrtc_session（第一版只支持单客户端）
 *
 *   ⚠️ 第一版【只支持一个浏览器】。多客户端需要：
 *     · 每个客户端一套 SDP + DTLS + SRTP（ICE 本来就是这样）
 *     · socket 要能区分"这个包属于哪个客户端"（靠源地址）
 *   这在关卡 7/8 之后再说 —— 先把单路跑通。
 */

#define _GNU_SOURCE

#include "webrtc_session.h"

#include "cam_log.h"
#include "dtls_session.h"
#include "dtls_srtp.h"
#include "rtcp_nack_buffer.h"   /* ★ 关卡 7：NACK 重传缓冲 */
#include "rtcp_packet.h"        /* ★ 关卡 7：RTCP 解析 */
#include "rtp_h264.h"
#include "sdp_builder.h"
#include "stun_message.h"   /* ★ STUN_OK —— stun_server.h 只在注释里提到它，
                             *   实际定义在 stun_message.h。漏了会报
                             *   "STUN_OK undeclared"。*/
#include "stun_server.h"

/* ★★★ 关卡 10：双向音频（采集 → Opus 编码 → Opus RTP 打包）*/
#include "audio_capture.h"      /* ALSA 麦克风采集（含增益固化）*/
#include "audio_ring.h"         /* 环形缓冲（采集侧抖动吸收）*/
#include "opus_encoder.h"       /* Opus 编码器封装 */
#include "rtp_opus.h"           /* Opus 的 RTP 打包（时钟 48kHz）*/
#include "rtp_twcc_counter.h"   /* ★ 线程安全的 twcc 序号分配器 */

/* ★★ 关卡 9：拥塞控制（GCC）+ 令牌桶 pacing */
#include "gcc_delay.h"          /* 延迟梯度 + Kalman + 过载检测 */
#include "gcc_pacer.h"          /* 令牌桶匀速发送 */
#include "gcc_rate.h"           /* 码率控制（AIMD + 状态机）*/
#include "gcc_send_history.h"   /* 发送侧记录表（seq → 出发时刻+字节）*/
#include "twcc_feedback.h"      /* TWCC 反馈解析（★ FMT=15）*/

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* ============================ 内部常量 ============================ */

/** poll 超时（毫秒）。★ 要够短，否则 stop 时不响应 */
#define POLL_TIMEOUT_MS         (200)

/** 收包缓冲。★ 必须 >= DTLS 的 MTU(1200) + 余量；
 *  也 >= SRTP 最大包（1556）。取 2048 覆盖两者。 */
#define RECV_BUF_BYTES          (2048u)

/** 对端地址的过期时间（秒）。超过则认为客户端走了，允许新客户端接入 */
#define PEER_TIMEOUT_SEC        (60)

/** 握手失败后的退避上限（秒）。★ 防止对端持续重传时反复进入阻塞握手 */
#define DTLS_RETRY_BACKOFF_MAX  (5u)

/** 重试握手时用的超时（秒）。比首次短 —— 首次要给 ICE 留时间，
 *  重试说明对端已经在了，等太久只会拖住收包线程。*/
#define DTLS_RETRY_TIMEOUT_SEC  (8u)

/** 一次排空最多丢弃多少个包（防御：极端情况下别在这里耗太久）*/
#define DRAIN_MAX_PACKETS       (64)

/** ★ PLI/FIR 触发 IDR 的最小间隔（毫秒）。
 *
 *  为什么必须节流（★ 实测教训）：
 *    浏览器画面严重损坏时会【高频】发 PLI（可能每几毫秒一个）。
 *    每个 PLI 都请求 IDR 的后果：
 *      · IDR 是普通帧的 5~10 倍大小（1080p 约 130KB vs 15KB）
 *      · 连续产生 IDR → 瞬时码率暴涨 → 网络更堵 → 丢包更严重
 *        → 画面更坏 → 浏览器发更多 PLI
 *      → 这是"死亡螺旋"，会把整条链路锁死
 *
 *  ★ 200ms 的依据：
 *      IDR 从"请求"到"编码完成并发出"本身就要 30~100ms
 *      （取决于当前帧的编码进度）。200ms 让上一个大 IDR
 *      有时间传完，同时比 GOP(1000ms) 快 5 倍 —— 用户感知仍是"立刻恢复"。*/
#define NACK_IDR_MIN_INTERVAL_MS    (200u)

/** 硬性最小间隔：任何两个 IDR 请求之间至少这个时间（毫秒）。
 *  用于兜住 FIR 这种"语义更强"的请求 —— 它也不该绕过节流。*/
#define NACK_IDR_HARD_FLOOR_MS      (100u)

/** 连续可恢复错误的上限。超过才认为 socket 真坏了。
 *  ★ 为什么需要：UDP 的错误（如 ICMP Port Unreachable）是【瞬态】的，
 *    对端恢复后 socket 依然可用。但如果错误持续不断（socket 被关闭、
 *    网络接口消失），我们也不该永远空转 —— 所以给个上限。*/
#define RECV_MAX_CONSEC_ERRORS  (1000)

/* ============================ 日志 ============================ */

/* ============================================================================
 * ★★★ 关卡 10：音频采集的【进程级单例】
 * ============================================================================
 *
 * ⚠️⚠️ 为什么必须是单例（这是一个实测撞上的架构问题，不是优化）：
 *
 *   **麦克风是硬件资源，全局唯一。**
 *   本服务器是多会话的（最多 8 客户端），若每个会话各建一个
 *   ALSA 采集实例，第二个会话就会：
 *
 *       snd_pcm_open(hw:0,0) 失败: Device or resource busy
 *
 *   ★ 实测日志（两个会话相隔 10 秒）：
 *       13:22:12  会话A: 音频采集已就绪 + 采集线程已启动
 *       13:22:22  会话B: snd_pcm_open 失败 Device or resource busy
 *                 ⚠️ ALSA 采集创建失败 —— 视频不受影响，但无声音
 *
 *   ⚠️ 症状极具迷惑性：**第一个客户端有声音，后面的全没声音**。
 *      很容易误判为"多会话 bug"或"SRTP 密钥问题"。
 *
 * ★ 正确的模型：
 *     采集（ALSA）+ 编码（Opus）  → **进程级一份**（麦克风只有一个）
 *     RTP 打包 + SRTP + sendto   → **每会话一份**（各自密钥/序号）
 *
 *   ★ 这样做还有两个附带好处：
 *     ① CPU 占用与客户端数无关（编码是这里最贵的部分，A7 上约 2~5%）
 *     ② 所有客户端听到的音频**完全同步**（同一个 PCM 帧）
 *
 * ⚠️ 代价：需要维护"有哪些会话在发音频"的链表，
 *    并在回调里遍历发送。因为回调在【采集线程】里，
 *    而会话可能被 HTTP 线程销毁 —— 所以要有锁 + 引用计数语义。
 *
 * ★ 生命周期规则（关键，否则会 use-after-free）：
 *     · 第一个需要音频的会话 → 创建单例
 *     · 最后一个需要音频的会话（或 destroy）→ 销毁单例
 *     · 用 `s32_refs` 计数；归零时停采集线程
 * ============================================================================ */

typedef struct
{
    audio_capture_t *pst_cap;      /**< ALSA 采集（含 Opus 编码在回调里）*/
    audio_opus_t    *pst_enc;      /**< Opus 编码器（采集线程里用）*/

    /** ★ 正在使用音频的会话链表（回调里遍历，逐会话打包发送）
     *
     *  ⚠️ 用链表而不是固定数组：会话数动态（最多 8），
     *     而链表插入/删除在会话建立/销毁时各一次（低频）。*/
    struct webrtc_session_t *pst_head;

    /** ★ 链表锁（保护 pst_head 与各节点的 next_audio 指针）
     *
     *  ⚠️ 采集线程要遍历链表，而 HTTP 线程可能同时增删 —— 必须锁。
     *  ⚠️ 持锁期间**不做**阻塞操作（sendto/加密），
     *     否则会把采集线程拖住 → 丢音。
     *     ★ 做法：持锁只做"取一个节点的引用"，实际发送在解锁后。*/
    pthread_mutex_t  st_lock;

    int32_t          s32_refs;     /**< 使用计数（归零则销毁）*/

    /* ---- 统计 ---- */
    uint64_t         u64_frames_out;   /**< 累计编码并送出的帧数 */
    uint64_t         u64_enc_errors;   /**< 编码错误数 */
    uint64_t         u64_no_session;   /**< "有帧但无会话可发"的次数 */

    /** ===[新增] 降噪统计（★ 从外部验证降噪是否真的在工作）
     *
     * ⚠️ 为什么需要这两个字段：
     *   实测踩过 —— 配置结构被 memset 清零，导致降噪被**静默关闭**：
     *   初始化日志照打（"已就绪"），但一帧都没处理。
     *   只看日志根本无法区分"降噪在工作"与"降噪被跳过"。
     *
     *   ★ 所以加两个**帧计数**，通过 /api/webrtc/status 暴露：
     *     · u64_ns_frames 在【真正降噪】时 +1
     *     · u64_ns_bypass 在【直通】时 +1（含启动期跳帧）
     *   只要看 ns_frames 是否在增长，就能**从外部**确认降噪真的在跑。*/
    uint64_t         u64_ns_frames;    /**< 实际降噪处理过的帧数 */
    uint64_t         u64_ns_bypass;    /**< 直通（未降噪）的帧数 */

} audio_shared_t;

/** ★ 进程级唯一实例 */
static audio_shared_t g_st_audio;

/** ★ 单例的初始化标志（用 pthread_once 保证只初始化一次）*/
static pthread_once_t g_st_audio_once = PTHREAD_ONCE_INIT;
static void audio_shared_init_once(void)
{
    (void)memset(&g_st_audio, 0, sizeof(g_st_audio));
    (void)pthread_mutex_init(&g_st_audio.st_lock, NULL);
}

/* ★ 用宏而不是函数：需要把 __FILE__ 之类的也带进去调试时才方便，
 *   但更重要的是让 cam_log 的调用点统一（本项目惯例）。*/
#define WLOG(pst, fmt, ...)                                                    \
    do                                                                         \
    {                                                                          \
        webrtc_log(pst, fmt, ##__VA_ARGS__);                                   \
    } while (0)

/* ============================ 内部结构 ============================ */

struct webrtc_session_t
{
    /* ---- 配置（指针，生命周期由调用方保证）---- */
    webrtc_session_config_t st_cfg;

    /* ================================================================
     * ★★★ 丢包注入（**排障专用，默认 0 = 关闭**）
     *
     * 为什么要这个东西（不是偷懒，是被环境逼的）：
     *   局域网下 1080p@30 **一个包都不丢**（实测 nack_requested = 0）
     *   → NACK / 重传 / 重传缓冲这条链路**永远不会被执行** → **无法验证**。
     *
     *   而标准工具全不可用：
     *     · 板子：无 `tc`、无 `iptables`、装不了模块、内核无 netem
     *     · 开发容器：无 NET_ADMIN（`tc qdisc` → Operation not permitted）
     *
     *   ★ 由环境变量 `CAM_FAKE_LOSS_PCT` 控制，取值 0~90；
     *     未设置 / 越界 → 0（关闭）。生产环境必须保持关闭。
     *   ⚠️ 注入点在 `pacer_send_cb()`（模拟"链路丢包"而非"未发出"），
     *      详细理由见那里的长注释。
     * ================================================================ */
    int32_t s32_fake_loss_pct;

    /* ---- socket（★ DTLS/SRTP/STUN 共用这一个）---- */
    int32_t  s32_fd;
    uint16_t u16_port;

    /* ---- 状态机 ---- */
    pthread_mutex_t   st_lock;
    webrtc_state_t    en_state;

    /* ---- SDP 协商结果（从 offer 解析出来）---- */
    sdp_offer_t                 st_offer;
    int32_t                     b_has_offer;
    char                        asz_our_ufrag[WEBRTC_UFRAG_MAX];
    char                        asz_our_pwd[WEBRTC_PWD_MAX];

    /* ---- DTLS（关卡 3）---- */
    dtls_session_t             *pst_dtls;
    char                        asz_fingerprint[DTLS_FINGERPRINT_STR_MAX];

    /* ---- DTLS↔SRTP 会话对（关卡 4）---- */
    dtls_srtp_pair_t           *pst_pair;

    /* ================================================================
     * ★★★ 关卡 10：音频专用的 SRTP 会话对
     *
     * ⚠️⚠️ 为什么音频必须**另建一个 pair**，不能复用 pst_pair：
     *
     *   `srtp_session_create()` 建的是 **ssrc_specific** 策略的会话
     *   （见 srtp_session.h：SSRC 参与密钥流计算 → **必须匹配**）。
     *   一个 srtp_session_t **只认一个 SSRC**。
     *
     *   → 音视频要用不同 SSRC（这是 RFC 3550 的要求，也是浏览器的
     *     预期），就必须有**两个** srtp_session_t。
     *
     * ★ 为什么用完整的 pair（4 个 session）而不是只建发送那一个：
     *    · `dtls_srtp_pair_create_from_dtls()` 的密钥拆分逻辑
     *      （RFC 5764 §4.2 那个"按类型分组"的坑）已经验证过
     *    · 手工只建 send 就得自己调 `dtls_session_export_srtp_key()`
     *      再手工切 30 字节 → **重复实现已验证的逻辑，风险更高**
     *    · 多建 2 个 RTCP session 的开销可忽略（几百字节）
     *
     * ★★ 密钥来源：**同一个 DTLS 会话，第二次调用导出**
     *
     *   `dtls_session_export_srtp_key()` 内部是
     *   `SSL_export_keying_material()` —— 它是**无状态**的：
     *   从主密钥派生，**多次调用返回完全相同的值**。
     *   → 所以两个 pair 的密钥天然相同（这正是 RFC 5764 要求的：
     *      BUNDLE 组内所有媒体共用一套 DTLS 密钥），
     *      只是 SSRC 策略不同。
     *
     *   ★ 这也解释了为什么不担心"音频和视频密钥不同"——
     *     它们本来就该相同（同一个 DTLS 传输）。
     *
     * ⚠️ 生命周期与 pst_pair **完全同步**：
     *    一起创建、一起销毁、一起在 handle_offer 里换掉。
     *    两处不同步会导致"视频能看但没声音"或反过来的诡异现象。
     * ================================================================ */
    dtls_srtp_pair_t           *pst_pair_audio;

    /** ★ 音频的发送 SSRC（★ 必须与视频的 u32_ssrc **不同**）*/
    uint32_t                    u32_ssrc_audio;

    /** ★ pst_pair / b_has_peer 的专用锁。
     *
     *  为什么需要（实测踩过的 use-after-free 风险）：
     *    pst_pair 被【三个线程】碰：
     *      · HTTP 线程   —— handle_offer 里销毁旧 pair
     *      · 收包线程    —— 握手成功后创建新 pair
     *      · 发送线程    —— on_rtp_packet 里读 pair->pst_send
     *    只用 st_lock（状态机锁）不够，因为发送线程每发一个包都要读，
     *    持 st_lock 会与状态查询打架。所以单独一把细粒度锁。
     *
     *  ⚠️ 持锁期间【不做】阻塞 I/O（sendto 放锁外）—— 否则网络卡顿
     *     会连带卡住 handle_offer。*/
    pthread_mutex_t             st_pair_lock;

    /* ---- DTLS 重试退避 ---- */
    time_t                      t_dtls_retry_after; /**< 早于此刻不再尝试握手 */
    uint32_t                    u32_dtls_backoff;   /**< 当前退避秒数（指数增长）*/

    /** ★ 会话世代号。每次收到新 offer 自增。
     *
     *  用途：收包线程在【阻塞握手】前后对比世代号，
     *  若期间来了新 offer（世代变了），就丢弃这次握手的结果 ——
     *  否则会把旧客户端的 SRTP 密钥装到新会话上。*/
    uint32_t                    u32_generation;

    /** ★ "需要复位 DTLS 会话" 标志（由 HTTP 线程置位，收包线程消费）。
     *
     *  ⚠️⚠️ 为什么是标志而不是直接调 dtls_session_reset()：
     *    reset 会 SSL_free()。而收包线程可能【正在握手】用着这个 SSL 对象，
     *    在 HTTP 线程里 free 它 = use-after-free（随机崩溃）。
     *
     *    SSL 对象的【所有者】是收包线程（只有它碰 dtls_session），
     *    所以复位必须由它执行。HTTP 线程只表达意图。*/
    int32_t                     b_need_dtls_reset;

    /* ---- DTLS 握手串行化（防止收包线程与未来可能的其它调用者并发进握手）---- */
    pthread_mutex_t             st_dtls_lock;

    /** ★ 连续收包错误计数（成功收一包就清零）。
     *
     *  用途：区分"瞬态 ICMP 错误"（处理一次就好）与"socket 真坏了"
     *  （错误永无止境）。只有后者才允许退出收包线程。*/
    uint32_t                    u32_consec_recv_errors;

    /* ---- 对端地址（浏览器）---- */
    struct sockaddr_in          st_peer;
    int32_t                     b_has_peer;
    time_t                      t_peer_last_seen;

    /* ---- STUN（关卡 2）—— 复用已有的纯逻辑，但不用它的 socket ---- */
    stun_server_t              *pst_stun;

    /* ---- RTP 打包器（关卡 1 + 6）---- */
    rtp_packetizer_t            st_packetizer;
    uint32_t                    u32_ssrc;

    /* ================================================================
     * ★★★ 关卡 10：音频链路
     * ================================================================ */

    /** ★★★ 共享的 twcc 序号【分配器】（音视频共用一个序号空间）
     *
     *  ⚠️⚠️ 为什么必须共享（不是优化，是**正确性**要求）：
     *     `transport-cc` 是 **per-transport**（BUNDLE 组）的概念。
     *     浏览器要靠**同一个序号空间**给"这个传输上收到的所有包"
     *     统一排序，才能正确测量排队延迟。
     *
     *     → 音视频各自独立计数 = 两组序号交错冲突
     *       → 浏览器算出的到达间隔全是错的
     *       → GCC 基于错误输入做决策（**比不做拥塞控制更糟**）
     *
     *  ★★ 为什么是「分配器对象」而不是「uint16 + 一把锁」：
     *
     *    ⚠️ 两个独立字段（计数器 + 锁）会**引诱出错误用法**：
     *        读计数器 → 填包头 → 发包 → 加锁递增
     *      这个顺序在并发下**必然出错**（见 rtp_twcc_counter.h）——
     *      因为读和递增之间有发包窗口，两个线程会拿到同一个号。
     *
     *    ★ `rtp_twcc_counter_t` 把"读+递增"封装成一个原子动作
     *      （`rtp_twcc_counter_alloc()`），从**类型上**排除了
     *      那种错误用法 —— 想填包头就只能调 alloc，
     *      拿到的号天然唯一。
     *
     *  ★ 本字段是**唯一真相源** —— 视频打包器
     *    (`st_packetizer.pst_twcc_counter`) 和音频打包器
     *    (`st_opus.pst_twcc_counter`) 都指向它。
     *
     *  ⚠️ 溢出语义：16 位回绕（65536 个包 ≈ 140 秒 @ 468pps）。
     *     TWCC 反馈周期远小于此，所以无歧义 —— 但**前提是**
     *     分配必须真的串行化，否则回绕点可能被跳过。*/
    rtp_twcc_counter_t          st_twcc;

    /** ★ 音频 RTP 打包器（Opus）*/
    rtp_opus_t                  st_opus;

    /** ★★★ 音频是否已启用（offer 里有 audio 且握手完成）
     *
     *  ⚠️⚠️ 关卡 10 起，**采集与编码是进程级单例**（见 audio_shared_t）——
     *     因为它们占用的 ALSA 设备是**全局唯一的硬件资源**。
     *
     *     实测教训：每个会话各建一个采集实例 →
     *       第二个会话 `snd_pcm_open(hw:0,0)` 报
     *       **Device or resource busy** → **第一个客户端有声音，后面的没声音**。
     *
     *  ★ 本会话只负责：RTP 打包 + SRTP + sendto（各自密钥与序号）
     *  ★ 采集回调（在采集线程里）会遍历全局会话链表，逐个发送。
     *
     *  所以这里**没有** pst_audio_cap / pst_audio_enc / th_audio 了。*/
    int32_t                     b_audio_enabled;

    /** ★★★ 音频会话链表指针（把本会话挂进全局单例的链表）
     *
     *  ⚠️ 由 `st_lock`（全局那个）保护。
     *  ⚠️ 必须在 `pst_next_audio` 与链表里**同时**体现"已挂/已摘"
     *     —— 摘链时先把指针置 NULL 再解锁，避免回调拿到半成品。*/
    struct webrtc_session_t    *pst_next_audio;

    /** ★ 音频发送统计（与视频分开，便于定位"是音还是视的问题"）*/
    uint64_t                    u64_audio_packets;
    uint64_t                    u64_audio_bytes;
    uint64_t                    u64_audio_send_errors;
    uint64_t                    u64_audio_frames_dropped;

    /* ---- 线程 ---- */
    pthread_t                   th_recv;
    pthread_t                   th_send;
    atomic_int                  s32_recv_live;
    atomic_int                  s32_send_live;
    atomic_int                  s32_running;

    /* ---- 发送线程的取帧进度 ---- */
    uint64_t                    u64_next_sequence;
    int32_t                     b_waiting_keyframe;

    /* ---- ★ 关卡 7：NACK 重传缓冲 ---- */
    nack_buffer_t              *pst_nack_buf;

    /** ★ IDR 请求的节流时间戳。
     *
     *  为什么需要节流：
     *    浏览器在画面严重损坏时可能【每几毫秒】发一个 PLI。
     *    如果每个 PLI 都立刻请求 IDR，编码器会被 IDR 请求刷爆 ——
     *    而 IDR 帧是普通帧的 5~10 倍大小，连续产生会造成
     *    "码率暴涨 → 更严重丢包 → 更多 PLI"的死亡螺旋。
     *
     *  节流策略：距上次请求不足 NACK_IDR_MIN_INTERVAL_MS 就忽略。*/
    struct timespec             st_last_idr_req;

    /* ---- ★ 关卡 7：RTCP 解析统计 ---- */
    rtcp_parse_stats_t          st_rtcp_stats;

    /* ================================================================
     * ★★★ 关卡 9：拥塞控制（GCC）+ 令牌桶 pacing
     * ================================================================ */

    /** ★★ SRTP 发送串行化锁。
     *
     *  ⚠️ 为什么要这把锁（关卡 9 补的历史缺陷）：
     *
     *    `srtp_session_protect()` 是【有状态】的 ——
     *    内部包计数器参与生成 IV（关卡 7 已详述）。
     *    但调用它的有【两个线程】：
     *      · 发送线程（正常推流）→ 关卡 6 就有
     *      · 收包线程（NACK 重传）→ 关卡 7 引入
     *
     *    ⚠️ 也就是说：**这个竞态从关卡 7 就存在了**，
     *       只是那时两侧共用一个发送循环，交错的概率低，没暴露。
     *
     *    加 pacer 后第三个线程（pacer 线程）也发，碰撞概率上升，
     *    所以必须补上。
     *
     *   ★ 锁的边界必须是"只包住 encrypt，不包住 sendto"：
     *      `sendto` 可能阻塞（网卡队列满、UDP 缓冲满）。
     *      持锁做 sendto 会把另一个线程也卡住 ——
     *      对 pacer 而言更严重：会把 `enqueue` 也卡住
     *      （发送线程在 enqueue 里等同一把锁？不，是等 st_lock；
     *       但 pacer 线程卡在 sendto 会导致队列积压 → 丢帧）。
     *
     *   ★ 顺序约定（避免死锁）：
     *      `st_srtp_send_lock` 是【叶锁】—— 持它的时候不拿任何其它锁。*/
    pthread_mutex_t             st_srtp_send_lock;

    /** 令牌桶 pacer（★ 堆分配，约 400KB —— 所以不嵌在这个结构里）*/
    gcc_pacer_t                *pst_pacer;

    /** GCC 码率控制器（延迟路 + 丢包路）*/
    gcc_rate_t                  st_rate;

    /** 延迟梯度计算器（★ 逐包驱动，见 gcc_delay.h）*/
    gcc_delay_gradient_t        st_gradient;

    /** ★★★ 到达分组器（P0）—— 把逐包 Δd 降噪成"组级趋势"。
     *
     *  ⚠️⚠️ 为什么必须有它（上板实测的根因）：
     *    逐包算 Δd 时，TWCC 的 250µs 量化噪声经 ×60 放大后达 ±15ms，
     *    超过初始阈值 12.5ms → **光靠噪声就持续触发 OVER/UNDER**
     *    → 码率锅齿（实测 1.7M~3.4M）。
     *   详见 gcc_delay.h 里 gcc_group_t 的长注释。*/
    gcc_group_t                 st_group;

    /** ★ Kalman 滤波器（一维，估计延迟梯度的真实趋势）。
     *
     *  ⚠️ 它是【独立】于 `st_overuse` 的状态，不是它的成员 ——
     *     因为"滤波"和"判定"是两个可分别测试的单元
     *     （见 gcc_delay.h 的设计）。
     *     写错成 `st_overuse.st_kalman` 会报 "no member named"。*/
    gcc_kalman_t                st_kalman;

    /** 过载检测器（含自适应阈值）*/
    gcc_overuse_t               st_overuse;

    /** ★ 最近一次的 usage 判定（GCC_USAGE_NORMAL / OVER / UNDER）
     *
     *  为什么缓存它：`gcc_overuse_detect` 是【逐包】调用的（每产生一个
     *  Δd 就判一次），而码率控制器是【每次反馈】调用一次 ——
     *  所以要把"这一批反馈里最后一次的判定"带过去。*/
    int32_t                     s32_last_usage;

    /** ★ 最近一次算出的 GCC 码率（用于去重，避免重复通知编码器）*/
    uint32_t                    u32_last_gcc_bps;

    /** ★★ 发送侧记录表（twcc seq → 出发时刻 + 字节数）。
     *
     *  为什么必须有：TWCC 反馈里**只有到达时刻，没有包大小** ——
     *  而码率控制（减码率）**直接用接收码率作基准**，
     *  接收码率 = 窗口内收到的字节 / 时间。
     *  没有包大小就算不出字节数 → 减码率失去基准（详见 gcc_rate.h）。*/
    gcc_send_history_t          st_send_history;

    /** 浏览器 offer 里给的 transport-cc 扩展 ID（0 = 未声明，关闭 BWE）*/
    uint8_t                     u8_twcc_ext_id;

    /** ★ BWE 是否已启用（无 transport-cc 时不该启动 GCC，
     *  否则会无端降码率 —— 因为收不到任何反馈）*/
    int32_t                     b_bwe_enabled;

    /** ★★ 最近一次从 BWE 得到的码率变化（1 = 变了）。
     *
     *  ⚠️ 为什么要"跨线程传递"而不是直接调编码器：
     *     BWE 的输入来自【收包线程】（TWCC 反馈解析），
     *     而调整编码器码率需要调用 `video_encoder_set_bps()` ——
     *     那是个可能阻塞的重操作（重建码率控制、可能触发 IDR）。
     *     在收包线程里做会阻塞收包 → 反过来加剧拥塞。
     *     所以用原子标志传给发送线程，由它去"顺手"应用。*/
    atomic_int                  s32_bps_dirty;

    /** 上一次已应用给编码器的码率（避免重复调用）*/
    uint32_t                    u32_applied_bps;

    /** ★ 回调：把新码率应用给编码器（依赖反转，见 webrtc_session.h）*/
    void                       *p_bps_user;

    /* ---- 统计 ---- */
    webrtc_session_stats_t      st_stats;

    /* ---- 日志 ---- */
    webrtc_log_fn               fn_log;
    void                       *p_log_user;
};

/* ============================ 前置声明 ============================ */

/**
 * ★★ 关卡 9 抽出的两个发送辅助函数。
 *
 * ⚠️ 为什么要前置声明（而不是把定义往上挪）：
 *   它们的实现依赖 `pair_acquire()` / `WLOG` 等已经定义的东西，
 *   而 `retransmit_one()`（第 532 行）也要用它们 ——
 *   定义在后面、使用在前面，所以必须声明。
 *
 *   ★ 另一条路是把定义挪到 `retransmit_one` 之前，但那样
 *     会把"发送路径"的三个函数（重传 / 加密 / 发送）拆散在两处，
 *     反而不利于阅读（它们是同一套机制，本该放一起）。
 */
static int32_t srtp_encrypt_packet(webrtc_session_t *pst_session,
                                   uint8_t *pu8_buf, uint32_t *pu32_len,
                                   uint32_t u32_cap);

static int32_t sendto_encrypted(webrtc_session_t *pst_session,
                                const uint8_t *pu8_buf, uint32_t u32_len);

static int32_t pacer_send_cb(void *p_user, const uint8_t *pu8_data,
                             uint32_t u32_len, int32_t s32_marker);

/* ================================================================
 * ★★ 关卡 10：音频链路的三个生命周期函数（前置声明）
 *
 * ⚠️ 为什么要前置声明（而不是把定义往上挪）：
 *    · `audio_start()` / `audio_stop()` 在 `do_dtls_handshake()`
 *      里被调用（第 ~2830 行）
 *    · `audio_destroy()` 在 `webrtc_session_destroy()` 里被调用
 *    · 但它们的**定义**在文件后半部分（与 `send_thread` 放一起）
 *
 *   ★ 那条路是"把定义挪到前面"，但那样会把
 *     "音频发送路径"（加密 / 发送 / 回调 / 生命周期）拆散在两处 ——
 *     它们是同一套机制，本该放一起（和关卡 9 抽出两个发送辅助函数
 *     时是同样的取舍，见上面的说明）。
 * ================================================================ */
static int32_t audio_start(webrtc_session_t *pst_session);
static void    audio_stop(webrtc_session_t *pst_session);
static void    audio_destroy(webrtc_session_t *pst_session);

/* ============================ 日志实现 ============================ */

static void webrtc_log(webrtc_session_t *pst_session, const char *psz_fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void webrtc_log(webrtc_session_t *pst_session, const char *psz_fmt, ...)
{
    char    asz_line[320];
    va_list st_ap;

    va_start(st_ap, psz_fmt);
    (void)vsnprintf(asz_line, sizeof(asz_line), psz_fmt, st_ap);
    va_end(st_ap);

    /* ★ 有回调走回调，没有就 fallback 到 CAM_LOG
     *   （与 dtls_session.c 同样的理由：创建阶段的错误必须可见）*/
    if ((NULL != pst_session) && (NULL != pst_session->fn_log))
    {
        pst_session->fn_log(asz_line, pst_session->p_log_user);
    }
    else
    {
        CAM_LOG("[webrtc] %s", asz_line);
    }
}

/* ============================ pst_pair 安全访问 ============================ */

/**
 * @brief 读 pst_pair（可能为 NULL）
 *
 * ★ 必须用这个而不是直接解引用 —— pst_pair 会被 HTTP 线程销毁。
 */
static dtls_srtp_pair_t *pair_acquire(webrtc_session_t *pst_session)
{
    dtls_srtp_pair_t *pst_pair;

    (void)pthread_mutex_lock(&pst_session->st_pair_lock);
    pst_pair = pst_session->pst_pair;
    (void)pthread_mutex_unlock(&pst_session->st_pair_lock);

    return pst_pair;
}

/**
 * @brief 装/卸 pst_pair
 *
 * @param pst_session 会话
 * @param pst_new     新的 pair（可为 NULL 表示只卸载）
 *
 * @return 被替换下来的旧 pair，调用方负责销毁（可能为 NULL）
 *
 * ★★ 为什么不在这里直接销毁旧的：
 *   发送线程可能正握着旧 pair 的指针在做 SRTP 加密。
 *   如果在持锁期间 free 掉，发送线程就 use-after-free。
 *
 *   所以采用"摘链 + 自行销毁"：先把指针换掉（持锁，极短），
 *   再在锁外销毁。发送线程要么在换之前已经拿到旧指针（但那时
 *   它已经完成了 protect 调用……严格说仍有窗口），要么拿到新指针。
 *
 *   ⚠️ 严格的无锁方案需要引用计数。第一版单客户端下，
 *      为了把复杂度压住，采用"卸载 + 短暂等待"的务实做法：
 *      见 pair_swap_and_destroy()。
 */
static dtls_srtp_pair_t *pair_swap(webrtc_session_t *pst_session,
                                   dtls_srtp_pair_t *pst_new)
{
    dtls_srtp_pair_t *pst_old;

    (void)pthread_mutex_lock(&pst_session->st_pair_lock);
    pst_old = pst_session->pst_pair;
    pst_session->pst_pair = pst_new;
    (void)pthread_mutex_unlock(&pst_session->st_pair_lock);

    return pst_old;
}

/**
 * @brief 卸下并销毁 pst_pair（★ 供 handle_offer / destroy 用）
 *
 * @note 销毁前的等待是为了避开"发送线程刚拿到指针正准备用"的窗口。
 *       发送线程每次用 pair 的时长是【一次 SRTP 加密 + 一次 sendto】
 *       （微秒级），所以 50ms 足够。这不是学术意义上的严格安全，
 *       但把窗口从"永久"缩小到"理论上的微秒级重叠"。
 *       ⚠️ 引入多客户端时必须换成引用计数。
 */
static void pair_swap_and_destroy(webrtc_session_t *pst_session)
{
    dtls_srtp_pair_t *pst_old       = pair_swap(pst_session, NULL);
    dtls_srtp_pair_t *pst_audio_old;

    /* ★★ 关卡 10：音频的 pair 必须**同时**卸掉 ——
     *
     * ⚠️ 只卸视频不卸音频的后果：
     *    音频线程还在用**旧密钥**加密（旧 pair），新客户端收到后
     *    解密失败 → 表现为"新客户端连上后一直没声音"，
     *    而日志上音频"发送成功"（sendto 确实成功了）。
     *    ★ 更糟的是旧 pair 指向的 DTLS 会话可能已被 reset，
     *      use-after-free 风险。
     *
     * ★ 注意这里用 pair_swap 的同一把锁分别换 ——
     *   两个 pair 各自独立换，不需要在一个临界区里（它们无关联）。*/
    (void)pthread_mutex_lock(&pst_session->st_pair_lock);
    pst_audio_old = pst_session->pst_pair_audio;
    pst_session->pst_pair_audio = NULL;
    (void)pthread_mutex_unlock(&pst_session->st_pair_lock);

    if ((NULL == pst_old) && (NULL == pst_audio_old))
    {
        return;
    }

    /* 给发送线程/音频线程留出"用完手上的指针"的时间 */
    (void)poll(NULL, 0u, 50);

    if (NULL != pst_old)
    {
        dtls_srtp_pair_destroy(pst_old);
    }

    if (NULL != pst_audio_old)
    {
        dtls_srtp_pair_destroy(pst_audio_old);
    }
}

/* ============================ 关卡 7：RTCP 处理 ============================ */

/** 取当前单调时钟（毫秒）。★ 用 CLOCK_MONOTONIC —— 壁钟会被 NTP 调整 */
static int64_t mono_ms(void)
{
    struct timespec st_ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);

    return ((int64_t)st_ts.tv_sec * 1000) + (int64_t)(st_ts.tv_nsec / 1000000);
}

/**
 * @brief 请求编码器产生 IDR（带节流）
 *
 * @return 1 = 真的请求了; 0 = 被节流跳过
 *
 * ★★ 为什么必须节流 —— 见 NACK_IDR_MIN_INTERVAL_MS 的注释。
 *    简单说：不加节流会形成"IDR 风暴 → 码率暴涨 → 更严重丢包"
 *    的死亡螺旋，把链路彻底锁死。这是弱网测试中必然踩到的坑。
 */
static int32_t request_idr_throttled(webrtc_session_t *pst_session,
                                     const char *psz_reason)
{
    static int64_t s64_last_ms = 0;     /* 进程级即可，无需每会话 */
    int64_t        s64_now;
    int64_t        s64_delta;

    if (NULL == pst_session->st_cfg.fn_request_idr)
    {
        /* 没接编码器（开发机探针）—— 计数但不真请求 */
        pst_session->st_stats.u64_idr_requested++;
        return 0;
    }

    s64_now   = mono_ms();
    s64_delta = s64_now - s64_last_ms;

    if ((s64_last_ms > 0) && (s64_delta < (int64_t)NACK_IDR_MIN_INTERVAL_MS))
    {
        /* ★ 节流中 —— 静默跳过（不要刷日志！PLI 可能高频到达）*/
        return 0;
    }

    s64_last_ms = s64_now;

    (void)pst_session->st_cfg.fn_request_idr(pst_session->st_cfg.p_idr_user);

    pst_session->st_stats.u64_idr_requested++;

    /* ★ 这里的日志也要限流：弱网下 PLI 会很频繁 */
    if (0u == (pst_session->st_stats.u64_idr_requested % 10u))
    {
        WLOG(pst_session, "请求 IDR（%s），累计第 %llu 次",
             psz_reason,
             (unsigned long long)pst_session->st_stats.u64_idr_requested);
    }

    return 1;
}

/**
 * @brief 重传一个包（NACK 的响应）
 *
 * @param u16_seq 要重传的序号
 *
 * @note ★★ 重传路径的四个关键点：
 *
 *   ① 从缓冲取【明文】包 —— 缓冲里存的就是加密前的（见 nack_buffer.h）
 *   ② 重新走一遍 srtp_session_protect() ——
 *      因为 libsrtp 的加密是【有状态】的（包计数器参与生成 IV），
 *      密文不能直接重发。这要求创建 SRTP 会话时
 *      allow_repeat_tx=1（否则同 SEQ 加密会被拒）。
 *   ③ seq/timestamp 用【原值】—— 不能改！
 *      改了就变成"新包"，对端 jitter buffer 无法与丢的那个对上。
 *   ④ 未命中（-2）是【常态】—— 静默忽略，不刷日志。
 *      丢包严重时可能每次 NACK 都未命中，刷日志会拖慢恢复。
 */
static void retransmit_one(webrtc_session_t *pst_session, uint16_t u16_seq)
{
    uint8_t  au8_buf[RTP_MAX_PACKET_BYTES];
    uint32_t u32_len  = 0u;
    uint32_t u32_send = 0u;

    pst_session->st_stats.u64_nack_requested++;

    if (NULL == pst_session->pst_nack_buf)
    {
        return;
    }

    /* ================================================================
     * ★★★ 【无论命中与否】都记录"落后量"并取峰值 ——
     *
     * ⚠️⚠️ 我第一版只在【未命中】分支里记这个峰值，这是错的：
     *   它的用途是"判断缓冲是否该扩容"，属于**长期监控/预警**。
     *   一旦修复生效（全部命中），它就再也不会被更新 →
     *   **恰恰在工作正常时失去预警能力**，等再次 miss 才知道，
     *   而那时已经晚了。
     *
     * ★ 原则：**监控指标必须覆盖"正常路径"，不能只在失败路径里采集**。
     *   （同类教训：上板 5 个 bug 里的"只在批次末尾喂 usage"、
     *     "只在变化时置 dirty" 都是同一个病根。）
     * ================================================================ */
    {
        uint32_t u32_gap = (uint32_t)(uint16_t)(
            (uint16_t)pst_session->st_stats.u32_last_sent_seq - u16_seq);

        if (u32_gap > pst_session->st_stats.u32_nack_seq_gap_peak)
        {
            pst_session->st_stats.u32_nack_seq_gap_peak = u32_gap;
        }
    }

    /* ---- ① 从缓冲取明文包 ---- */
    if (0 != nack_buffer_get(pst_session->pst_nack_buf, u16_seq, au8_buf,
                             sizeof(au8_buf), &u32_len))
    {
        /* ★ 未命中：太旧或从未发过。
         *
         * ⚠️⚠️ 关卡 9 上板实测：未命中率 **100%**（123/123）。
         *   而容量计算表明 256 槽能覆盖 421ms，应该够 ——
         *   所以【必须实测】看具体请求的 seq 与最新 seq 的关系，
         *   否则无从判断是"表太小"还是"序号空间不对"。
         *
         *   这里记录两个关键量（供 /status 读）：
         *     · 请求的 seq
         *     · 当前最新的 seq（= 打包器的下一个 seq - 1）
         *   ★ 两者的差值能直接区分三种情形：
         *     · 差值 0~几百   → 正常的"晚了一点"，扩容量能解决
         *     · 差值 几千~几万 → 请求的是很久以前的 → 客户端延迟大
         *     · 差值【负数/巨大乱数】→ ★ 序号空间不一致（更严重）*/
        pst_session->st_stats.u64_nack_miss++;
        pst_session->st_stats.u32_last_nack_req_seq = (uint32_t)u16_seq;

        /* ★ 限流日志：只在每 20 次 miss 打一条，避免刷屏 */
        if (0u == (pst_session->st_stats.u64_nack_miss % 20u))
        {
            WLOG(pst_session, "⚠️ NACK 未命中 seq=%u（第 %llu 次，"
                              "最新已发 seq=%u，间距=%d）",
                 (unsigned)u16_seq,
                 (unsigned long long)pst_session->st_stats.u64_nack_miss,
                 (unsigned)pst_session->st_stats.u32_last_sent_seq,
                 (int32_t)((int16_t)(pst_session->st_stats.u32_last_sent_seq -
                                     (uint32_t)u16_seq)));
        }

        return;
    }

    /* ---- ② 重新加密（★ 不能直接重发上次的密文）----
     *   ⚠️ 走 `srtp_encrypt_packet()`（关卡 9 抽出）——
     *      内部持 `st_srtp_send_lock`，与 pacer 线程 / 发送线程串行化。
     *      见该函数的说明（并发调用 protect 会让包计数器错乱）。*/
    u32_send = u32_len;
    if (0 != srtp_encrypt_packet(pst_session, au8_buf, &u32_send,
                                sizeof(au8_buf)))
    {
        /* 常见原因：创建会话时 allow_repeat_tx=0（同 SEQ 被拒）*/
        return;     /* 已计 send_errors */
    }

    /* ================================================================
     * ★★★ 重传必须【更新发送记录表的出发时刻】（关卡 9 注入测试抓出的真 bug）
     *
     * ⚠️⚠️ 这个 bug 只在"有丢包+重传成功"时才暴露，而局域网**不丢包**
     *   → 正常环境下永远看不到（我上板测了 N 轮都是 0 丢包）。
     *   是靠**故障注入**（CAM_FAKE_LOSS_PCT）才把它逼出来的。
     *
     * ---- 故障现象（3% 注入下的实测）----
     *   · `gcc_estimate_us` 系统性 **+1040µs**（正常应 ≈ 0）
     *   · `gcc_over` 持续增长（53+），`gcc_under` = 0
     *   · `gcc_thresh_us` 虚涨到 **96424µs**（正常 6000）
     *   · ★ `gcc_bps` 一路崩到 **104kbps**（= 下限），画面糊掉
     *   而 `twcc_pkts_lost` 只有 2、`nack_miss` = 0 —— 重传**工作正常**。
     *
     * ---- 根因 ----
     *   重传用的是**原始的 twcc 序号**（包字节原样重发，序号不变）。
     *   而 `st_send_history` 里该序号记的是【首次发出】的时刻。
     *
     *   浏览器 TWCC 报告的到达时间是【重传到达】的时刻
     *   （原包丢了，它观测到的"第一次到达"就是重传那次）。
     *   于是：Δd = 到达(重传) − 出发(首次) = **巨大的正值**
     *   → 被当成"包在路上排了很久队" → **假的严重拥塞**。
     *
     *   ⚠️ 它是**系统性**偏置而非噪声（每个成功重传都产生一次），
     *      所以 Kalman 滤不掉，只会把阈值越推越高、码率越压越低 ——
     *      形成"越是弱网越降码率"的恶性循环。
     *
     * ---- 修法 ----
     *   ★ 用【重传的时刻】覆盖该 seq 的出发记录。
     *     这样查表拿到的就是"最后一次发出"的时刻，
     *     与浏览器观测到的"到达"配对 → Δd 重新变得有意义（≈0）。
     *
     *   ★ 为什么不用"给重传分配新 twcc 序号"（libwebrtc 的做法）：
     *     那需要改写包内的扩展字段，改动面更大；
     *     而**覆盖时刻**同样能修正配对关系，且只动一行。
     *     ⚠️ 取舍已记录：若将来发现"重传突发"本身需要单独的拥塞信号，
     *        再改成分配新序号（见 rtp_h264.h 是否需要 set 接口）。
     * ================================================================ */
    {
        uint16_t u16_re_twcc = rtp_packet_extract_twcc_seq(au8_buf, u32_send);

        if (0xFFFFu != u16_re_twcc)
        {
            gcc_send_history_add(&pst_session->st_send_history, u16_re_twcc,
                                 gcc_now_us(), u32_send);
        }
    }

    /* ---- ③ 直接发出（★ 不经过 pacer —— 见 sendto_encrypted 的说明）---- */
    if (0 != sendto_encrypted(pst_session, au8_buf, u32_send))
    {
        return;     /* 已计 send_errors */
    }

    pst_session->st_stats.u64_nack_retransmitted++;

    /* ★ 限流日志（重传在弱网下会很多）*/
    if (0u == (pst_session->st_stats.u64_nack_retransmitted % 50u))
    {
        WLOG(pst_session, "已重传 %llu 个包（本次 seq=%u）",
             (unsigned long long)pst_session->st_stats.u64_nack_retransmitted,
             (unsigned)u16_seq);
    }
}

/* ---- RTCP 回调：NACK ---- */
static void on_rtcp_nack(void *p_user, const rtcp_fb_header_t *pst_hdr,
                         const rtcp_nack_block_t *pst_block)
{
    webrtc_session_t *pst_session = (webrtc_session_t *)p_user;
    uint16_t          au16_seqs[RTCP_MAX_NACK_SEQS];
    uint32_t          u32_n;
    uint32_t          u32_i;

    (void)pst_hdr;

    pst_session->st_stats.u64_rtcp_nack_blocks++;

    /* ★ 展开 BLP（位序见 rtcp_packet.h —— 最低位 = PID+1）*/
    u32_n = rtcp_nack_expand(pst_block, au16_seqs, RTCP_MAX_NACK_SEQS);

    for (u32_i = 0u; u32_i < u32_n; u32_i++)
    {
        retransmit_one(pst_session, au16_seqs[u32_i]);
    }
}

/* ---- RTCP 回调：PLI ---- */
static void on_rtcp_pli(void *p_user, const rtcp_fb_header_t *pst_hdr)
{
    webrtc_session_t *pst_session = (webrtc_session_t *)p_user;

    (void)pst_hdr;

    pst_session->st_stats.u64_rtcp_pli++;

    /* ★ PLI 直接触发 IDR —— 这是"弱网快速恢复"的核心机制：
     *   丢包导致预测链断裂时，靠下一个 IDR 才能恢复画面，
     *   而 GOP=30@30fps 意味着最长要等 1 秒。
     *   响应 PLI 能把恢复时间压到 200ms 内。*/
    (void)request_idr_throttled(pst_session, "PLI");
}

/* ---- RTCP 回调：FIR ---- */
static void on_rtcp_fir(void *p_user, const rtcp_fb_header_t *pst_hdr,
                        const rtcp_fir_block_t *pst_block)
{
    webrtc_session_t *pst_session = (webrtc_session_t *)p_user;

    (void)pst_hdr;
    (void)pst_block;

    pst_session->st_stats.u64_rtcp_fir++;

    /* ★ FIR 语义比 PLI 更强（"换解码器/重来"），但响应动作一样：
     *   产生 IDR。同样要节流 —— 不能让它绕过节流机制。*/
    (void)request_idr_throttled(pst_session, "FIR");
}

/* ---- RTCP 回调：RR ---- */
static void on_rtcp_rr(void *p_user, uint32_t u32_sender_ssrc,
                       const rtcp_rr_block_t *past_blocks, uint32_t u32_count)
{
    webrtc_session_t *pst_session = (webrtc_session_t *)p_user;
    uint32_t          u32_i;

    (void)u32_sender_ssrc;

    pst_session->st_stats.u64_rtcp_rr++;

    /* ★ 关卡 7 只【记录】RR，不做码率调整 ——— 那是关卡 8（拥塞控制）的活。
     *   现在记录是为了：① 证明通道打通 ② 为关卡 8 攒基线数据。*/
    for (u32_i = 0u; u32_i < u32_count; u32_i++)
    {
        /* ★ 丢包率只在【有丢包】时打日志 —— 正常情况不该刷屏。
         *   fraction_lost 是 8 位定点数，值 = 百分比 × 2.56。*/
        if (past_blocks[u32_i].u8_fraction_lost > 0u)
        {
            WLOG(pst_session,
                 "RR: 对端报告丢包 %u/256（≈%u%%），累计丢 %u，jitter=%u",
                 (unsigned)past_blocks[u32_i].u8_fraction_lost,
                 (unsigned)((past_blocks[u32_i].u8_fraction_lost * 100u) / 256u),
                 (unsigned)past_blocks[u32_i].u32_cum_lost,
                 (unsigned)past_blocks[u32_i].u32_jitter);
        }
    }
}

/**
 * @brief 处理一个 TWCC 反馈包（★★ 拥塞控制的核心输入）
 *
 * @param pu8_data  ★ 完整的 RTCP 包（含 4 字节头）—— twcc_feedback_parse
 *                    要自己校验版本/PT/FMT
 * @param u32_len   字节数
 *
 * @note ★★ 数据流（本函数是中间枢纽）：
 *
 *   ```
 *   浏览器 ──TWCC(FMT=15)──► 本函数
 *                              │
 *                              ├─► ① 查发送记录表 → 得到每个包的
 *                              │      (出发时刻, 包大小)
 *                              │      ★ 反馈里没有这两个东西！
 *                              │
 *                              ├─► ② 喂接收码率（gcc_rate）
 *                              │      → 窗口内字节/时间 → 减码率的基准
 *                              │
 *                              ├─► ③ 算延迟梯度（gcc_gradient）
 *                              │      Δd = Δ到达 - Δ出发
 *                              │      → Kalman 滤波 → 过载检测（usage）
 *                              │
 *                              ├─► ④ 喂码率控制器（gcc_rate）
 *                              │      usage → 状态机 → 目标码率
 *                              │
 *                              └─► ⑤ 算丢包率 → 丢包路（第二条约束）
 *   ```
 *
 * @note ★ 执行线程：**收包线程**。所以：
 *         · 不能做阻塞操作（BWE 计算是纯算术，符合要求）
 *         · 不能直接调编码器（重操作）→ 只置 `s32_bps_dirty` 标志
 *
 * @note ⚠️ 时间基准问题（★ 一个容易搞混的地方）：
 *
 *   反馈里的"到达时刻"是**浏览器侧**的时钟（相对 reference time），
 *   而发送记录表里的"出发时刻"是**我们本地**的单调时钟。
 *   两者**没有共同原点**（浏览器的 reference time 是它自己选的基准）。
 *
 *   ★ 但**不影响**！因为延迟梯度用的是**差值**：
 *     Δd = (arr_i - arr_{i-1}) - (send_i - send_{i-1})
 *   两个差值各自消掉了常量偏移（见 gcc_delay.h 的核心洞察）。
 *
 *   ⚠️ 但**接收码率**不能用同一个理由 —— 它需要"窗口内的绝对跨度"。
 *      不过跨度也是差值（newest - oldest），所以同样成立。
 *
 *   ⚠️ 真正**不成立**的是 `gcc_rate` 里的 RTT 计算（`arrive - departure`）——
 *      那个需要共同原点。所以 RTT 我们**不用这里的数据**，
 *      而是从 RTCP RR 里的 delay-since-last-SR 取（后续步骤）。
 *      当前 RTT = 0 会让加性增的 α 偏保守（无害）。
 */
static void handle_twcc(webrtc_session_t *pst_session, const uint8_t *pu8_data,
                        uint32_t u32_len)
{
    twcc_feedback_t st_fb;
    int64_t         as64_arrive_us[TWCC_MAX_PACKETS];
    uint16_t        au16_seqs[TWCC_MAX_PACKETS];
    uint32_t        u32_n;
    uint32_t        u32_i;
    uint32_t        u32_hit = 0u;
    int32_t         s32_bps_changed;
    /* ★ 本轮反馈里是否有任何一次码率变更（逐样本喂的累积结果）*/
    int32_t         b_bps_changed_any = 0;

    if (0 == pst_session->b_bwe_enabled)
    {
        /* ★ 没协商 transport-cc 就别处理 —— 处理了也没意义
         *   （没有 twcc 扩展 ID，包上没打标记）。*/
        return;
    }

    if (0 != twcc_feedback_parse(pu8_data, u32_len, &st_fb))
    {
        pst_session->st_stats.u64_twcc_bad++;
        return;
    }

    pst_session->st_stats.u64_twcc_feedback++;
    pst_session->st_stats.u64_twcc_packets_ok += st_fb.u32_recv_count;
    pst_session->st_stats.u64_twcc_packets_lost += st_fb.u32_lost_count;

    /* ---- ① 展开"收到的包"的时刻序列 ---- */
    u32_n = twcc_feedback_collect_arrivals(&st_fb, as64_arrive_us, au16_seqs,
                                           TWCC_MAX_PACKETS);

    if (0u == u32_n)
    {
        return;     /* 全丢了，没有可用信息 */
    }

    /* ================================================================
     * ②③ 逐包：查表 → 喂接收码率 → 算梯度 → Kalman 滤波 → 过载检测
     *
     * ★★ 为什么这三步必须【在最内层同一个循环里】完成 ——
     *    这是一个走了弯路后确认的设计：
     *
     *    ⚠️ 我最初写成"两轮循环"（第一轮喂接收码率，第二轮做滤波和检测），
     *       理由是"分层更清晰"。但那是错的：
     *
     *      · `gcc_gradient_accumulate()` 会**推进内部状态**
     *        （记录 last_arrival/last_send/last_seq）
     *      · 所以第二轮**拿不到**第一轮算出的 Δd（它们是局部变量）
     *      · 只能重新调用 accumulate 去"重算" ——
     *        但状态已经推进了，重算会返回 0（序号不再连续）
     *      · 于是滤波和过载检测**完全收不到数据** → usage 恒为 NORMAL
     *        → 码率永远只涨不降 → **拥塞控制静默失效**
     *
     *    ★ 教训：**凡是"函数带内部可变状态"的地方，就不能为了"看着清晰"
     *      拆成多轮循环** —— 状态机的每一步必须在一轮里走完。
     *      这与关卡 8 的"回收判据用错维度"同类：
     *      看起来是代码组织问题，实际是正确性问题。
     *
     * ★ 每一对相邻包都会产生一个 Δd，也都会跑一次滤波+检测 ——
     *   这是必须的：`gcc_overuse_detect()` 内部累积"超阈值的持续时间"
     *   和"连续次数"，跳过中间样本会让持续时长算错（偏小）→
     *   该判过载时不判 → 码率不降 → 队列持续堆积。
     * ================================================================ */
    {
        /* ★ 前一个成功配对的包（用于建立"到达-出发"偏移基线）
         *   ⚠️ 基线只用来看"同一次反馈内是否自洽"，
         *      不用于绝对时刻判断（见函数头的时间基准说明）。*/
        for (u32_i = 0u; u32_i < u32_n; u32_i++)
        {
            int64_t  s64_departure_us = 0;
            uint32_t u32_size = 0u;
            int64_t  s64_delta_us = 0;
            int64_t  s64_estimate;
            /* ★ 分组产出的"上一组"的两个时刻（P0）*/
            int64_t  s64_dep_dep = 0;
            int64_t  s64_dep_arr = 0;

            /* ---- 查发送记录表（拿包大小和出发时刻）---- */
            if (0 == gcc_send_history_lookup(&pst_session->st_send_history,
                                             au16_seqs[u32_i], &s64_departure_us,
                                             &u32_size))
            {
                /* 查不到 → 跳过（★ 三种返回 0 的情形见 gcc_send_history.h）*/
                pst_session->st_stats.u64_gcc_send_hist_miss++;
                continue;
            }

            u32_hit++;

            /* ---- a) 喂接收码率（★ 减码率的基准数据）---- */
            gcc_rate_on_packet_acked(&pst_session->st_rate,
                                     as64_arrive_us[u32_i], u32_size);

            /* ================================================================
             * b) ★★★ 到达分组（P0）—— 而不是逐包算 Δd
             *
             * ⚠️⚠️ 为什么换成"按组"（上板实测的根因）：
             *
             *   逐包算 Δd 时，TWCC 的 250µs 量化噪声经 ×60 放大后达
             *   ±15ms，**超过初始阈值 12.5ms** → 光靠噪声就持续触发
             *   OVER/UNDER → 码率锯齿（实测 1.7M~3.4M）。
             *
             *   ★ 实测证据（28 次采样）：`estimate` 的取值**只有 4 个**：
             *       {-250, 0, +250, +500} µs —— 被完全量化了。
             *
             *   分组后：参与做差的是【组首包】，组间隔 ≈ 5~33ms，
             *   相对误差从 250µs/2ms = 12.5% 降到 250µs/33ms = 0.76%。
             *   ★ 而且去掉了"帧内突发效应"（那才是更大的噪声源）。
             *
             *   详见 gcc_delay.h 里 `gcc_group_t` 的长注释。
             * ================================================================ */
            if (0 != gcc_group_feed(&pst_session->st_group, s64_departure_us,
                                    as64_arrive_us[u32_i], &s64_dep_dep,
                                    &s64_dep_arr))
            {
                /* 产出了一个组 → 用它算 Δd（而不是用单包）*/
                if (0 == gcc_group_to_gradient(&pst_session->st_group,
                                               &pst_session->st_gradient,
                                               s64_dep_dep, s64_dep_arr,
                                               &s64_delta_us))
                {
                    continue;   /* 第一组 / 时钟回退 / 跨度过大 → 跳过 */
                }

                /* ---- c) Kalman 滤波 ---- */
                s64_estimate = gcc_kalman_update(&pst_session->st_kalman,
                                                 s64_delta_us);

                /* ---- d) 过载检测（累积持续时间 + 计数）---- */
                pst_session->s32_last_usage = (int32_t)gcc_overuse_detect(
                    &pst_session->st_overuse, s64_estimate, gcc_now_us());

                /* ---- e) 逐样本喂给码率控制器（见下方长注释）---- */
                if (0 != gcc_rate_on_delay_usage(
                             &pst_session->st_rate, pst_session->s32_last_usage,
                             gcc_now_us()))
                {
                    b_bps_changed_any = 1;
                }
            }
        }
    }

    if (0u == u32_hit)
    {
        return;     /* 一个都没配上（表太小 / 反馈太慢）—— 本轮无有效信息 */
    }

    /* ---- 统计 ---- */
    pst_session->st_stats.u64_gcc_over_count =
        (uint64_t)pst_session->st_overuse.u32_over_count;
    pst_session->st_stats.u64_gcc_under_count =
        (uint64_t)pst_session->st_overuse.u32_under_count;

    /* ================================================================
     * ④ 丢弃路（第二条约束，取 min 合并）
     *
     * ★ 延迟路（usage → 状态机）已在上面【逐样本】喂完了，
     *   这里只补丢包路。
     * ================================================================ */
    s32_bps_changed = b_bps_changed_any;

    if ((st_fb.u32_recv_count + st_fb.u32_lost_count) > 0u)
    {
        if (0 != gcc_rate_on_loss(&pst_session->st_rate,
                                  st_fb.u32_lost_count,
                                  st_fb.u32_recv_count + st_fb.u32_lost_count,
                                  gcc_now_us()))
        {
            s32_bps_changed = 1;
        }
    }

    /* ================================================================
     * ⑥ 码率变了 → 通知 pacer + 标记"需要应用到编码器"
     *
     * ⚠️⚠️ 上板实测抓出的逻辑 bug（第二处）：
     *
     *   我最初写的是：
     *       if (新值 != 上次记录的值) {
     *           更新记录;
     *           if (本轮有变化)  置脏标志;     ← ★ 这里是错的
     *       }
     *
     *   ⚠️ 两个条件混淆了**两个不同的时间尺度**：
     *
     *     · `s32_bps_changed`  —— "在**这一轮反馈**里码率变过吗"
     *     · `新值 != 记录值`   —— "**跨轮**看码率变过吗"
     *
     *   嵌套起来的结果：只要"本轮的最后一次喂入没有改变码率"
     *   就**不置标记** —— 而这在稳态下几乎总是成立
     *   （状态机在 increase/hold 之间来回，值经常没变）。
     *
     *   ★ 实测症状：`gcc_bps` 在 3.4M~4.6M 之间动态浮动（说明
     *     **码率控制器工作正常**），但 `gcc_bps_changes = 0`
     *     —— 也就是**一次都没应用给编码器**。
     *     码率算得再准，不落到编码器上等于没有拥塞控制。
     *
     *   ★ 正确逻辑：**跨轮的值变化**才是"需要应用"的判据。
     *     `s32_bps_changed` 只是"本轮内部变过"的提示，
     *     它保证不了"和已应用的值不同"（可能变了又变回来）。
     *
     *   ⚠️ 教训：**"本轮是否变化"和"与已生效值是否不同"是两件事**。
     *     前者用于日志/统计，后者才是"要不要通知下游"的判据。
     *     把它们嵌套起来会静默失效（因为内层条件在稳态下几乎恒假）。
     * ================================================================ */
    {
        uint32_t u32_new_bps = gcc_rate_get_bps(&pst_session->st_rate);

        if (NULL != pst_session->pst_pacer)
        {
            gcc_pacer_set_target_bps(pst_session->pst_pacer, u32_new_bps);
        }

        /* ★ 判据只看"与上次记录的值是否不同"——
         *   不用 `s32_bps_changed` 做门控（见上面的说明）。*/
        if (u32_new_bps != pst_session->u32_last_gcc_bps)
        {
            pst_session->u32_last_gcc_bps = u32_new_bps;

            /* ★★ 只置标志 —— 实际应用在【发送线程】里做。
             *   理由：`video_encoder_set_bps()` 是重操作，
             *   在收包线程里做会阻塞收包 → 反馈处理变慢 →
             *   反过来加剧拥塞（恶性循环）。
             *   → 详见结构体里 s32_bps_dirty 的说明。*/
            atomic_store(&pst_session->s32_bps_dirty, 1);
        }
    }

    /* ★ `s32_bps_changed` 只用于诊断（本轮内部是否变过）——
     *   加个 (void) 防止编译器报未使用。*/
    (void)s32_bps_changed;

    return;
}

static void handle_rtcp(webrtc_session_t *pst_session, const uint8_t *pu8_data,
                        uint32_t u32_len)
{
    rtcp_visitor_t     st_visitor;
    rtcp_parse_stats_t st_local;

    /* ================================================================
     * ★★★ 关卡 9：先检查是不是 TWCC（拥塞控制反馈）
     *
     * ⚠️ 为什么要在 rtcp_parse 之前单独检查：
     *
     *   TWCC 用的是 **RTPFB + FMT=15**（draft 版，见 twcc_feedback.h）。
     *   而 `rtcp_parse()` 的 handle_fb 只认 FMT=1（NACK）——
     *   FMT=15 会落进 "handle_fb 的 else 分支"被当成未知 FB。
     *
     *   两条路都可行（改 rtcp_packet.c 加回调，或在这里前置拦截）。
     *   我们选前置拦截，理由：
     *     · `twcc_feedback.c` 已经能完整自校验（版本/FMT/长度），
     *       这里只需判断"是不是 TWCC"，不需要解析
     *     · 不改动关卡 7 已验证的 rtcp_packet.c（零回归风险）
     *     · TWCC 的处理路径（BWE 计算）与 NACK/PLI 差异很大，
     *       分开更清晰
     *
     * ★ 判据：PT == 205 且 FMT == 15。两个都要判 ——
     *   只看 FMT 会把别的 PT 的 FMT=15 也误判（虽然目前没有）。
     * ================================================================ */
    if (u32_len >= RTCP_HEADER_BYTES)
    {
        uint8_t u8_pt  = pu8_data[1];
        uint8_t u8_fmt = (uint8_t)(pu8_data[0] & 0x1Fu);

        if ((RTCP_PT_RTPFB == u8_pt) && (TWCC_RTCP_FMT == u8_fmt))
        {
            handle_twcc(pst_session, pu8_data, u32_len);
            return;
        }
    }

    memset(&st_visitor, 0, sizeof(st_visitor));
    st_visitor.fn_on_nack = on_rtcp_nack;
    st_visitor.fn_on_pli  = on_rtcp_pli;
    st_visitor.fn_on_fir  = on_rtcp_fir;
    st_visitor.fn_on_rr   = on_rtcp_rr;
    st_visitor.p_user     = pst_session;

    memset(&st_local, 0, sizeof(st_local));

    if (0 != rtcp_parse(pu8_data, u32_len, &st_visitor, &st_local))
    {
        /* 极少数情况：缓冲区连一个最小 RTCP 头都装不下 */
        pst_session->st_stats.u64_srtcp_failed++;
        return;
    }

    /* ---- 累加到会话统计 ---- */
    pst_session->st_rtcp_stats.u32_packets     += st_local.u32_packets;
    pst_session->st_rtcp_stats.u32_nack_blocks += st_local.u32_nack_blocks;
    pst_session->st_rtcp_stats.u32_pli         += st_local.u32_pli;
    pst_session->st_rtcp_stats.u32_fir         += st_local.u32_fir;
    pst_session->st_rtcp_stats.u32_rr          += st_local.u32_rr;
    pst_session->st_rtcp_stats.u32_rr_blocks   += st_local.u32_rr_blocks;
    pst_session->st_rtcp_stats.u32_unknown     += st_local.u32_unknown;
    pst_session->st_rtcp_stats.u32_bad         += st_local.u32_bad;
}

/* ============================ 关卡 9：SRTP 加密 + 发送 ============================ */

/**
 * @brief 对明文 RTP 包做 SRTP 加密（★ 线程安全，原地修改）
 *
 * @param pst_session  会话
 * @param pu8_buf      [in,out] 缓冲：进=明文，出=密文
 * @param pu32_len     [in,out] 进=明文长度，出=密文长度
 * @param u32_cap      缓冲容量
 *
 * @return 0 成功；-1 失败（并且已计 send_errors）
 *
 * @note ★★★ 这把锁是关卡 9 补的 **历史缺陷**：
 *
 *   `srtp_session_protect()` 是**有状态**的（内部包计数器参与 IV 生成），
 *   所以**不能并发调用**。但我们的调用者有**三个**：
 *     · 发送线程（正常推流）—— 关卡 6
 *     · 收包线程（NACK 重传）—— 关卡 7
 *     · pacer 线程（令牌桶匀速发出）—— 关卡 9
 *
 *   ⚠️ 也就是说这个竞态**从关卡 7 就存在了**，只是当时
 *      两侧的调用点间隔较大（发送循环里每包之间还有 stream_queue
 *      的加锁操作，天然错开），碰撞概率低，一直没暴露出来。
 *
 *   ★ 加了 pacer 之后，pacer 线程是**紧凑循环**连续发包，
 *     与重传线程碰撞概率显著上升 → 必须补锁。
 *
 *   ⚠️ 后果（如果没锁）：两个线程同时进 protect()
 *     → 内部包计数器被并发递增 → 两个包可能拿到**同一个**序号
 *     → 接收端看第二个包是"重放攻击"→ 丢弃
 *     （libsrtp 的 replay 保护）→ 画面出现莫名缺块，
 *     而 NACK 重传也补不上（重传的包序号更乱）。
 *     症状极具迷惑性："偶尔卡一下，看不出规律"。
 *
 *   ★ 锁的边界：**只包住 encrypt，不包住 sendto** ——
 *     sendto 可能阻塞（网卡队列满），持锁做会让另外两个线程一起卡。
 */
static int32_t srtp_encrypt_packet(webrtc_session_t *pst_session,
                                   uint8_t *pu8_buf, uint32_t *pu32_len,
                                   uint32_t u32_cap)
{
    dtls_srtp_pair_t *pst_pair;
    int32_t           s32_ret;

    pst_pair = pair_acquire(pst_session);
    if (NULL == pst_pair)
    {
        return -1;      /* 还没握手完 */
    }

    (void)pthread_mutex_lock(&pst_session->st_srtp_send_lock);

    s32_ret = srtp_session_protect(pst_pair->pst_send, pu8_buf, pu32_len,
                                   u32_cap);

    (void)pthread_mutex_unlock(&pst_session->st_srtp_send_lock);

    if (0 != s32_ret)
    {
        /* ⚠️ -2 = 认证失败 / -3 = 重放失败，理论上不会出现在发送侧。
         *    -1 通常是容量不足或 SSRC 不匹配。*/
        WLOG(pst_session, "SRTP 加密失败：%s (%d)",
             srtp_session_strerror(s32_ret), s32_ret);
        pst_session->st_stats.u64_send_errors++;
        return -1;
    }

    return 0;
}

/**
 * @brief 发送一个**已加密**的包到对端（UDP sendto）
 *
 * @return 0 成功（或无害的跳过）；-1 = 真的发送失败
 *
 * @note ★★ 从 `on_rtp_packet` 里抽出来，因为现在有**两个**调用方：
 *         · pacer（正常路径——入队后由 pacer 线程发）
 *         · 重传路径（NACK 重传**不走** pacer —— 重传要尽快，见下）
 *
 * @note ★★ 重传为什么不走 pacer：
 *         pacer 的语义是"把**新**媒体包摊平"，而重传是**补洞** ——
 *         补洞越早越好（晚到的重传对解码器无用，帧已经丢过了）。
 *         把重传也塞进 pacer 队列会让它排在几十个新包后面，
 *         到手时早就超过一帧的时间了 —— **完全没有意义**。
 *         ★ 这也解释了为什么 `pst_nack_buf` 存的是明文而非密文
 *           （见 on_rtp_packet 的说明）：重传要自己走一遍加密。
 */
static int32_t sendto_encrypted(webrtc_session_t *pst_session,
                                const uint8_t *pu8_buf, uint32_t u32_len)
{
    ssize_t ssize_sent;

    if (0 == pst_session->b_has_peer)
    {
        return 0;       /* 还不知道往哪发 —— 无害 */
    }

    ssize_sent = sendto(pst_session->s32_fd, pu8_buf, u32_len, 0,
                        (struct sockaddr *)&pst_session->st_peer,
                        (socklen_t)sizeof(pst_session->st_peer));

    if (ssize_sent < 0)
    {
        /* ★ UDP 的 sendto 失败通常是 ENETUNREACH / EHOSTUNREACH
         *   （对端没了）。不要因此退出线程 —— 等下一个包重试。
         *
         * ★★ 但要对"对端已死"做收敛：
         *   如果对端已经不在（ECONNREFUSED = 收到过 ICMP Port Unreachable），
         *   继续往它发只是白白产生 ICMP 错误 → 可能形成错误风暴。
         *   这里直接把 peer 摘掉，让收包线程的 ICMP 处理去重建。*/
        if ((ECONNREFUSED == errno) || (EHOSTUNREACH == errno) ||
            (ENETUNREACH == errno))
        {
            pst_session->b_has_peer = 0;
        }

        if (0u == (pst_session->st_stats.u64_send_errors % 50u))
        {
            WLOG(pst_session, "sendto 失败：%s", strerror(errno));
        }
        pst_session->st_stats.u64_send_errors++;
        return -1;
    }

    pst_session->st_stats.u64_packets_sent++;
    pst_session->st_stats.u64_bytes_sent += (uint64_t)u32_len;

    return 0;
}

/**
 * @brief pacer 的发送回调（★★ 在 pacer 线程里执行）
 *
 * @note ★ 与 `on_rtp_packet` 的关系：
 *         `on_rtp_packet` 负责「打包 → 加密 → **入队**」，
 *         本回调负责「**出队** → 发送」。
 *         所以这里【不再加密】—— 包在入队前就已经加密好了。
 *
 * @note ⚠️ 统计口径：
 *         正常的 `u64_packets_sent / u64_bytes_sent` 在
 *         `sendto_encrypted()` 里累加（因为重传也走它）。
 *         pacer 只额外记录"从队列里取出并发出"的数量，
 *         用于排障（`u64_pacer_dropped` 之类）。
 */
static int32_t pacer_send_cb(void *p_user, const uint8_t *pu8_data,
                             uint32_t u32_len, int32_t s32_marker)
{
    webrtc_session_t *pst_session = (webrtc_session_t *)p_user;
    uint16_t          u16_twcc_seq;

    /* ★ marker 位不需要重新设置 —— 它在打包时已经写进 RTP 头了
     *   （`rtp_packetize_frame` 的 emit_packet 负责），
     *   包字节是完整的、可直接发送的。*/
    (void)s32_marker;

    /* ================================================================
     * ★★★ 在这里记录 departure（**真正的发送时刻**）
     *
     * ⚠️⚠️ 这是上板实测抓出的一个 bug，务必理解：
     *
     *   我们最初的记录点在 `on_rtp_packet()` 里 —— 那是包
     *   **入 pacer 队列**的时刻，**不是**它被真正 sendto 的时刻！
     *
     *   时序：
     *     打包线程：  ... 包A 入队(记 t1) ... 包B 入队(记 t2) ...
     *     pacer线程：     ... 包A 出队 sendto ... 包B 出队 sendto ...
     *
     *   ⚠️ 入队间隔 ≠ 发送间隔！pacer 队列的深度波动（0~一个 tick，
     *      即 0~5ms）会让 t2-t1 忽大忽小。
     *      而 TWCC 的到达时刻反映的是**真实发送间隔**。
     *      => Δd = 到达间隔 - 出发间隔 出现【系统性偏差】。
     *
     *   ★ 实测症状：`estimate` 系统性偏负（-250 ~ -814µs，
     *     几乎从不为正）。物理上不可能 —— 局域网里 Δd 应该 ≈ 0。
     *     这会造成"虚假的低载信号"，把码率往上推。
     *
     *   ★★ 修法：在**真正 sendto 的地方**记录，也就是本回调。
     *      此时手上只有包字节（没有序号变量）——
     *      所以从包里【反解】出 twcc 序号。
     *      ★ 这比传变量更可靠：不存在"传错/错位一格"的风险。
     * ================================================================ */
    u16_twcc_seq = rtp_packet_extract_twcc_seq(pu8_data, u32_len);

    if (0xFFFFu != u16_twcc_seq)
    {
        gcc_send_history_add(&pst_session->st_send_history, u16_twcc_seq,
                             gcc_now_us(), u32_len);
    }

    /* ================================================================
     * ★★★ 丢包注入（默认关闭，仅排障用）—— 环境变量 CAM_FAKE_LOSS_PCT
     *
     * ⚠️ 为什么需要这么一个"不优雅"的东西：
     *
     *   1080p@30 在局域网上 **一个包都不丢**（实测 `nack_requested = 0`）
     *   → NACK / 重传 / 重传缓冲这条链路**在正常环境下永远不会被执行**
     *   → 也就是说，它**无法被验证**（既无法证明对，也无法证明错）。
     *
     *   而标准的限速/丢包工具在这套环境里**全都不可用**：
     *     · 板子：没有 `tc`、没有 `iptables`、不能装模块、
     *             内核没编 netem → 无法限速
     *     · 开发容器：没有 NET_ADMIN → `tc qdisc` 报 Operation not permitted
     *
     *   ★ 所以只能**在应用层注入**：按百分比随机丢弃"已经加密好、
     *     正准备 sendto"的包。这样对端会真的收不到 → 真的发 NACK。
     *
     *   ★ 为什么放在这一个点：
     *     在 `pacer_send_cb` 里丢 = **模拟链路丢包**（包在网络上丢了）。
     *     此时 NACK 缓冲里【有】这个包（它在入队时就登记了）
     *     → 正好能检验"重传能命中"。
     *     ⚠️ 若改在 `on_rtp_packet` 入队前丢，则是"我们压根没发"，
     *        那测的是另一条路径（`miss_never`），不要混淆。
     *
     *   ⚠️ 注意：被丢的包【不会】进 TWCC 的"已发送"统计之外的东西 ——
     *      它会出现在发送侧记录表里但没有到达时间，
     *      TWCC 反馈会把它报成"未收到"→ 走正常的丢包检测路径。
     *      ★ 这正好也顺带验证了"丢包路"的码率控制。
     *
     *   ★ 用法：CAM_FAKE_LOSS_PCT=3 sh run_webrtc.sh   （丢 3%）
     *   ★ 生产环境绝不要设置这个变量 —— 不设置时下面整段是死代码。
     * ================================================================ */
    if (pst_session->s32_fake_loss_pct > 0)
    {
        if ((rand() % 100) < pst_session->s32_fake_loss_pct)
        {
            pst_session->st_stats.u64_fake_loss_dropped++;
            return 0;   /* ★ 假装发成功（与真丢包在"发送方"看来一样）*/
        }
    }

    return sendto_encrypted(pst_session, pu8_data, u32_len);
}

/* ============================ 包类型判断 ============================ */

/** STUN Magic Cookie（RFC 5389 §6）*/
#define STUN_MAGIC_COOKIE_BE    (0x2112A442u)

/**
 * @brief 判断是否 STUN 包
 *
 * ★ 为什么看 Magic Cookie 而不是看端口：
 *   ICE 要求 STUN / DTLS / SRTP 共用一个端口，只能靠内容判断。
 *   前 2 位必须是 00（Message Type 的高 2 位固定为 0），
 *   然后第 4~7 字节必须是 Magic Cookie。
 */
static int32_t is_stun_packet(const uint8_t *pu8_data, uint32_t u32_len)
{
    uint32_t u32_cookie;

    if (u32_len < 20u)
    {
        return 0;
    }

    /* 高 2 位必须为 0 */
    if (0 != (pu8_data[0] & 0xC0u))
    {
        return 0;
    }

    u32_cookie = ((uint32_t)pu8_data[4] << 24) | ((uint32_t)pu8_data[5] << 16) |
                 ((uint32_t)pu8_data[6] << 8) | (uint32_t)pu8_data[7];

    return (STUN_MAGIC_COOKIE_BE == u32_cookie) ? 1 : 0;
}

/**
 * @brief 判断是否 DTLS 包
 *
 * DTLS 记录层（RFC 6347 §4.1）：
 *   第 0 字节 = ContentType
 *     20 = ChangeCipherSpec
 *     21 = Alert
 *     22 = Handshake
 *     23 = ApplicationData（DTLS 里用于 SCTP，SRTP 不经此路）
 *   第 1~2 字节 = 版本（DTLS 1.2 = 0xFEFD）
 *
 * ★ 用 (ContentType, Version) 双条件判断，比只看 ContentType 可靠：
 *   20~23 落在 SRTP 包第一个字节的取值范围内是可能的
 *   （RTP 头第 0 字节 = V(2) + P + X + CC，V=2 时是 0x80~0x8F…），
 *   但 DTLS 版本号是高字节 0xFE —— RTP 里不会出现。
 */
static int32_t is_dtls_packet(const uint8_t *pu8_data, uint32_t u32_len)
{
    uint8_t u8_type;

    if (u32_len < 13u)      /* DTLS 记录头 13 字节 */
    {
        return 0;
    }

    u8_type = pu8_data[0];

    if ((u8_type < 20u) || (u8_type > 23u))
    {
        return 0;
    }

    /* 版本：DTLS 1.0 = 0xFEFF, DTLS 1.2 = 0xFEFD
     * ★ 高字节固定 0xFE —— 这是最强的判据 */
    return (0xFEu == pu8_data[1]) ? 1 : 0;
}

/* ============================ 生命周期 ============================ */

webrtc_session_t *webrtc_session_create(const webrtc_session_config_t *pst_cfg)
{
    webrtc_session_t   *pst_session;
    struct sockaddr_in  st_addr;
    int32_t             s32_on = 1;
    char                asz_ufrag[WEBRTC_UFRAG_MAX];
    char                asz_pwd[WEBRTC_PWD_MAX];

    if (NULL == pst_cfg)
    {
        return NULL;
    }

    pst_session = (webrtc_session_t *)calloc(1, sizeof(*pst_session));
    if (NULL == pst_session)
    {
        return NULL;
    }

    pst_session->st_cfg      = *pst_cfg;
    pst_session->s32_fd      = -1;
    pst_session->en_state    = WEBRTC_STATE_IDLE;
    pst_session->b_has_offer = 0;
    pst_session->b_has_peer  = 0;

    (void)pthread_mutex_init(&pst_session->st_lock, NULL);
    (void)pthread_mutex_init(&pst_session->st_pair_lock, NULL);
    (void)pthread_mutex_init(&pst_session->st_dtls_lock, NULL);

    /* ★★ 关卡 9：SRTP 发送串行化锁。
     *   ⚠️ 这是补【关卡 7 就存在】的缺陷 —— 见结构体里的说明。*/
    (void)pthread_mutex_init(&pst_session->st_srtp_send_lock, NULL);

    /* ★★★ 关卡 10：twcc 序号分配器（含内部的分配锁）。
     *
     * ⚠️ 为什么必须有锁（关卡 10 引入的新并发风险）：
     *   关卡 9 之前只有【视频发送线程】碰 twcc 序号，天然串行。
     *   关卡 10 加了音频后，【音频采集线程】也碰它 →
     *   两个线程竞争同一个序号空间。
     *
     *   ★ 用 `rtp_twcc_counter_t`（而不是裸 uint16 + 一把锁）——
     *     它把"取号"做成**原子分配**，从类型上排除了
     *     "先读、发包、再递增"这种在并发下必然出错的用法。
     *     详见 rtp_twcc_counter.h 的文件头。
     *
     * ⚠️ 起始值用真熵（RFC 3550 要求序号空间随机起点）——
     *    与 RTP seq 同样的理由：固定的起点会让"同一流重启"
     *    在老会话的接收窗口里被误判。*/
    (void)rtp_twcc_counter_init(
        &pst_session->st_twcc,
        (uint16_t)(rtp_twcc_counter_random_seed() & 0xFFFFu));

    /* ★ 关卡 10：音频字段初始化 */
    pst_session->pst_pair_audio   = NULL;
    pst_session->u32_ssrc_audio   = 0u;
    pst_session->b_audio_enabled  = 0;

    /* ================================================================
     * ★ 关卡 9：拥塞控制 + pacing 的初始化
     *
     * ⚠️ 顺序要求：`gcc_rate_init` 必须在 `gcc_pacer_create` **之前**，
     *   因为 pacer 的初始速率取自码率控制器的初始值
     *   （保证"编码器目标码率"与"pacer 速率"从一开始就一致）。
     * ================================================================ */
    atomic_init(&pst_session->s32_bps_dirty, 0);

    /* ★ 丢包注入（排障用，默认关闭）—— 见 pacer_send_cb 的说明 */
    {
        const char *psz_env = getenv("CAM_FAKE_LOSS_PCT");
        int32_t     s32_pct = 0;

        if (NULL != psz_env)
        {
            s32_pct = (int32_t)atoi(psz_env);
            if ((s32_pct < 0) || (s32_pct > 90))
            {
                s32_pct = 0;    /* ★ 越界值一律视为关闭（防误配把流打死）*/
            }
        }

        pst_session->s32_fake_loss_pct = s32_pct;

        if (s32_pct > 0)
        {
            CAM_LOG("[webrtc] ⚠️⚠️ 丢包注入已开启：%d%% "
                    "（CAM_FAKE_LOSS_PCT，仅排障用！）", (int)s32_pct);
        }
    }

    pst_session->u8_twcc_ext_id = RTP_EXT_ID_NONE;
    pst_session->b_bwe_enabled  = 0;
    pst_session->s32_last_usage = GCC_USAGE_NORMAL;
    pst_session->u32_last_gcc_bps =
        (0u != pst_cfg->u32_bwe_init_bps) ? pst_cfg->u32_bwe_init_bps
                                          : GCC_RATE_DEFAULT_INIT_BPS;
    pst_session->u32_applied_bps = pst_session->u32_last_gcc_bps;

    gcc_rate_init(&pst_session->st_rate, pst_session->u32_last_gcc_bps,
                  pst_cfg->u32_bwe_min_bps, pst_cfg->u32_bwe_max_bps);

    gcc_gradient_init(&pst_session->st_gradient);
    gcc_group_init(&pst_session->st_group);
    gcc_kalman_init(&pst_session->st_kalman);
    gcc_overuse_init(&pst_session->st_overuse);
    gcc_send_history_init(&pst_session->st_send_history);

    /* ================================================================
     * ① socket —— ★ 这一个是 DTLS / SRTP / STUN 三方共用的
     *
     * 为什么不各自开一个：
     *   浏览器的 ICE 只会往【一个】候选地址发包（RFC 8445 §7）。
     *   开两个 socket 的后果是"DTLS 握手永远超时"——
     *   因为包都进了那个没人读的端口。
     * ================================================================ */
    pst_session->s32_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (pst_session->s32_fd < 0)
    {
        WLOG(pst_session, "socket() 失败：%s", strerror(errno));
        goto fail;
    }

    (void)setsockopt(pst_session->s32_fd, SOL_SOCKET, SO_REUSEADDR, &s32_on,
                     (socklen_t)sizeof(s32_on));

    memset(&st_addr, 0, sizeof(st_addr));
    st_addr.sin_family      = AF_INET;
    st_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    st_addr.sin_port        = htons(pst_cfg->u16_port);

    if (0 != bind(pst_session->s32_fd, (struct sockaddr *)&st_addr,
                  (socklen_t)sizeof(st_addr)))
    {
        WLOG(pst_session, "bind :%u 失败：%s（端口被占？需要 root？）",
             (unsigned)pst_cfg->u16_port, strerror(errno));
        goto fail;
    }

    /* 查实际端口（传 0 时内核分配）*/
    {
        struct sockaddr_in st_actual;
        socklen_t          sz_len = (socklen_t)sizeof(st_actual);

        memset(&st_actual, 0, sizeof(st_actual));
        if (0 == getsockname(pst_session->s32_fd, (struct sockaddr *)&st_actual,
                             &sz_len))
        {
            pst_session->u16_port = ntohs(st_actual.sin_port);
        }
        else
        {
            pst_session->u16_port = pst_cfg->u16_port;
        }
    }

    /* ================================================================
     * ② ICE 凭据（我方的）
     *
     * ★ 这两个值要同时用于两处，必须一致：
     *     · answer SDP 的 a=ice-ufrag / a=ice-pwd（告诉浏览器）
     *     · STUN 服务器的 MI 校验密钥（用 pwd）
     *   不一致 → 浏览器发的 STUN 检查 MI 校验失败 → 被静默丢弃
     *   → ICE 永远连不上 → 表现为"answer 收到了但一直卡在 connecting"
     * ================================================================ */
    if (SDP_OK != sdp_gen_ice_cred(asz_ufrag, sizeof(asz_ufrag), 0))
    {
        WLOG(pst_session, "生成 ufrag 失败");
        goto fail;
    }
    if (SDP_OK != sdp_gen_ice_cred(asz_pwd, sizeof(asz_pwd), 1))
    {
        WLOG(pst_session, "生成 pwd 失败");
        goto fail;
    }
    (void)snprintf(pst_session->asz_our_ufrag,
                   sizeof(pst_session->asz_our_ufrag), "%s", asz_ufrag);
    (void)snprintf(pst_session->asz_our_pwd, sizeof(pst_session->asz_our_pwd),
                   "%s", asz_pwd);

    /* ================================================================
     * ③ DTLS 会话（关卡 3）
     *
     * ★ 注意：这里只是创建（加载证书、算指纹），【不】握手。
     *   握手要等收到 offer 且与浏览器建立 peer 关系后才做。
     * ================================================================ */
    pst_session->pst_dtls = dtls_session_create(pst_cfg->psz_cert_path,
                                               pst_cfg->psz_key_path, NULL);
    if (NULL == pst_session->pst_dtls)
    {
        WLOG(pst_session, "创建 DTLS 会话失败（证书加载不出来？）");
        goto fail;
    }

    if (DTLS_OK != dtls_session_get_fingerprint(pst_session->pst_dtls,
                                                pst_session->asz_fingerprint,
                                                sizeof(pst_session->asz_fingerprint)))
    {
        WLOG(pst_session, "取证书指纹失败");
        goto fail;
    }

    /* 把 DTLS 的日志也接到同一处 —— 否则握手问题看不到细节 */
    dtls_session_set_log(pst_session->pst_dtls,
                         (dtls_log_fn)NULL, NULL);  /* 保持默认（stderr）*/

    /* ================================================================
     * ④ RTP 打包器（关卡 1 的发送侧）
     *
     * ★ PT 先填默认 96，等解析完 offer 再用真实 PT 覆盖（set_payload_type）。
     *   这个顺序是必须的 —— PT 要等 offer 才知道。
     * ================================================================ */
    pst_session->u32_ssrc = sdp_gen_ssrc();

    if (0 != rtp_packetizer_init(&pst_session->st_packetizer,
                                 pst_session->u32_ssrc, pst_cfg->s32_is_h265))
    {
        WLOG(pst_session, "RTP 打包器初始化失败");
        goto fail;
    }

    if (0u != pst_cfg->u32_fps)
    {
        (void)rtp_packetizer_set_fps(&pst_session->st_packetizer,
                                     pst_cfg->u32_fps);
    }

    pst_session->b_waiting_keyframe = 1;
    pst_session->u64_next_sequence  = 0u;

    /* ================================================================
     * ★★★ 关卡 10：把 twcc 序号计数器改成【会话级共享】
     *
     * ⚠️⚠️ 为什么必须共享（不是优化，是**正确性**要求）：
     *
     *   `transport-cc` 是 **per-transport**（BUNDLE 组）的概念，
     *   不是 per-SSRC。浏览器要靠**同一个序号空间**给
     *   "这个传输上收到的所有包"统一排序，才能正确测量排队延迟。
     *
     *   → 音视频各自独立计数 = 两组序号交错冲突
     *     → 浏览器算出的到达间隔全是错的
     *     → GCC 基于错误输入做决策（**比不做拥塞控制更糟**，
     *       因为会无端降码率）
     *
     * ★ 实现：视频打包器与音频打包器都指向 `u16_twcc_shared`
     *   —— session 里的这个字段是**唯一真相源**。
     *
     * ⚠️ 必须在**开始发送之前**接好（中途切换会让序号空间重叠/断层，
     *    浏览器侧表现为"大量丢包"，因为它断言不出顺序）。
     * ================================================================ */
    (void)rtp_packetizer_set_twcc_counter(&pst_session->st_packetizer,
                                          &pst_session->st_twcc);

    /* ================================================================
     * ★ 关卡 7：NACK 重传缓冲
     *
     * 一次性分配 slots × 1556 字节（256 槽 ≈ 400KB）。
     *
     * ⚠️ 分配失败【不算致命】—— 只是失去"精确重传"能力，
     *    退化为关卡 6 的行为（靠下一个 IDR 恢复），链路仍可用。
     *    这样设计是有意的：板子内存不宽裕，不该因 400KB 分配失败
     *    就拒绝提供服务（RTSP 路径也还在跑）。*/
    pst_session->pst_nack_buf = nack_buffer_create(NACK_BUFFER_DEFAULT_SLOTS);
    if (NULL == pst_session->pst_nack_buf)
    {
        WLOG(pst_session, "⚠️ NACK 重传缓冲创建失败（%u 槽 × %u 字节）—— "
                          "NACK 重传不可用，将退化为等待下一个 IDR",
             (unsigned)NACK_BUFFER_DEFAULT_SLOTS,
             (unsigned)NACK_BUFFER_MAX_PACKET);
    }

    /* ================================================================
     * ★★ 关卡 9：令牌桶 pacer
     *
     * ⚠️ 分配失败【不算致命】—— 退化为"立即发送"（= 关卡 6/7 的行为）：
     *    链路仍可用，只是没有 pacing。
     *    这样设计是有意的：pacer 要 calloc 约 400KB
     *    （256 槽 × 1556 字节），板子内存不宽裕时不莻拒绝服务。
     *
     * ★ 但要注意：**没有 pacer 就没有摊平**，而 GCC 的延迟梯度
     *   在突发下会被污染（见 gcc_pacer.h 的核心说明）→
     *   所以这种情况下我们**不启用 BWE**（只用固定码率）——
     *   否则会"误判拥塞 → 降到最低 → 画面糊"。
     *   下面的 b_bwe_enabled 会在 handle_offer 里再确认一次。
     * ================================================================ */
    pst_session->pst_pacer = gcc_pacer_create(
        pst_session->u32_last_gcc_bps, pacer_send_cb, pst_session);
    if (NULL == pst_session->pst_pacer)
    {
        WLOG(pst_session, "⚠️ pacer 创建失败（需约 400KB）—— "
                          "退化为立即发送，且【禁用拥塞控制】"
                          "（无 pacing 时延迟梯度会被突发污染，会误判拥塞）");
    }

    WLOG(pst_session, "会话已创建 ✅");
    WLOG(pst_session, "  UDP 端口     : %u（DTLS/SRTP/STUN 共用）",
         (unsigned)pst_session->u16_port);
    WLOG(pst_session, "  我方 ICE     : ufrag=%s pwd=%s", asz_ufrag, asz_pwd);
    WLOG(pst_session, "  证书指纹     : %s", pst_session->asz_fingerprint);
    WLOG(pst_session, "  SSRC         : %u", pst_session->u32_ssrc);
    /* ⚠️ 不要在这里硬编码槽位数 ——
     *    我原本写的字符串是 "已就绪（256 槽）"，而常量早已改成 2048
     *    → **日志说谎**：排查时看到 256 会去查为什么没扩容，
     *      而实际上扩了。这一条与 NACK_BUFFER_MAX_PACKET 的手抄副本
     *      是同一个病根：**能从常量拿到的东西，不要写第二遍**。*/
    WLOG(pst_session, "  NACK 重传缓冲: %s（%u 槽）",
         (NULL != pst_session->pst_nack_buf) ? "已就绪" : "不可用",
         (unsigned)NACK_BUFFER_DEFAULT_SLOTS);
    WLOG(pst_session, "  pacer        : %s（初始码率 %u kbps）",
         (NULL != pst_session->pst_pacer) ? "已就绪" : "不可用",
         (unsigned)(pst_session->u32_last_gcc_bps / 1000u));
    WLOG(pst_session, "  ⚠️ 指纹必须与 answer SDP 里声明的一致");

    return pst_session;

fail:
    /* ---- 失败路径：已建的资源全部回收 ---- */
    if (NULL != pst_session->pst_pacer)
    {
        gcc_pacer_destroy(pst_session->pst_pacer);
    }
    if (NULL != pst_session->pst_nack_buf)
    {
        nack_buffer_destroy(pst_session->pst_nack_buf);
    }
    if (NULL != pst_session->pst_dtls)
    {
        dtls_session_destroy(pst_session->pst_dtls);
    }
    if (pst_session->s32_fd >= 0)
    {
        (void)close(pst_session->s32_fd);
    }
    rtp_twcc_counter_destroy(&pst_session->st_twcc);
    (void)pthread_mutex_destroy(&pst_session->st_srtp_send_lock);
    (void)pthread_mutex_destroy(&pst_session->st_dtls_lock);
    (void)pthread_mutex_destroy(&pst_session->st_pair_lock);
    (void)pthread_mutex_destroy(&pst_session->st_lock);
    free(pst_session);
    return NULL;
}

void webrtc_session_destroy(webrtc_session_t *pst_session)
{
    if (NULL == pst_session)
    {
        return;
    }

    (void)webrtc_session_stop(pst_session);

    /* ================================================================
     * ★★★ 关卡 10：释放音频链路 —— **必须最先**
     *
     * ⚠️⚠️ 顺序理由（这是本函数里最要紧的一条）：
     *
     *   `audio_destroy()` 会 `audio_capture_stop()` → join 采集线程。
     *   而采集线程的回调 `on_audio_pcm_frame()` 内部会调用
     *   `srtp_encrypt_audio_packet()` → 读 `pst_pair_audio`。
     *
     *   → 如果先 `pair_swap_and_destroy()`（释放 pair）再停音频线程，
     *     采集线程可能正拿着**已释放的 pair 指针**做加密
     *     → **use-after-free**（随机崩溃，且崩溃点与根因相距很远）
     *
     *   ★ 所以：**先停线程，再释放它依赖的资源**。
     *     这是资源生命周期管理的通用原则 ——
     *     `webrtc_session_stop()` 里也是同样的顺序（先 join 线程再停 pacer）。
     * ================================================================ */
    audio_destroy(pst_session);

    /* ★ 释放顺序有讲究（与创建相反）：
     *   SRTP 会话对 → DTLS → STUN → socket
     *   因为 dtls_srtp_pair 是从 dtls_session 派生的，
     *   而 socket 是所有东西的底座。*/
    pair_swap_and_destroy(pst_session);

    /* ★ 关卡 7：释放重传缓冲（放在 pair 之后 —— 它不依赖 SSL）*/
    if (NULL != pst_session->pst_nack_buf)
    {
        nack_buffer_destroy(pst_session->pst_nack_buf);
        pst_session->pst_nack_buf = NULL;
    }

    /* ★★ 关卡 9：释放 pacer。
     *   ⚠️ 必须在 `webrtc_session_stop()`（上面已调）之后 ——
     *      pacer 线程可能在回调里往 socket 发包，
     *      而 socket 在下面几步就被 close 了。
     *      `gcc_pacer_destroy()` 内部会先 stop（join 线程）再 free，
     *      所以顺序是安全的。*/
    if (NULL != pst_session->pst_pacer)
    {
        gcc_pacer_destroy(pst_session->pst_pacer);
        pst_session->pst_pacer = NULL;
    }

    if (NULL != pst_session->pst_stun)
    {
        stun_server_destroy(pst_session->pst_stun);
        pst_session->pst_stun = NULL;
    }

    if (NULL != pst_session->pst_dtls)
    {
        dtls_session_destroy(pst_session->pst_dtls);
        pst_session->pst_dtls = NULL;
    }

    if (pst_session->s32_fd >= 0)
    {
        (void)close(pst_session->s32_fd);
        pst_session->s32_fd = -1;
    }

    rtp_twcc_counter_destroy(&pst_session->st_twcc);
    (void)pthread_mutex_destroy(&pst_session->st_srtp_send_lock);
    (void)pthread_mutex_destroy(&pst_session->st_dtls_lock);
    (void)pthread_mutex_destroy(&pst_session->st_pair_lock);
    (void)pthread_mutex_destroy(&pst_session->st_lock);
    free(pst_session);

    return;
}

void webrtc_session_set_log(webrtc_session_t *pst_session,
                            webrtc_log_fn fn_log, void *p_log_user)
{
    if (NULL == pst_session)
    {
        return;
    }

    pst_session->fn_log     = fn_log;
    pst_session->p_log_user = p_log_user;

    return;
}

/* ============================ 状态查询 ============================ */

webrtc_state_t webrtc_session_get_state(const webrtc_session_t *pst_session)
{
    webrtc_state_t en_state;

    if (NULL == pst_session)
    {
        return WEBRTC_STATE_IDLE;
    }

    /* 这里要转换掉 const —— 因为要加锁。锁本身不改数据，安全。*/
    (void)pthread_mutex_lock((pthread_mutex_t *)&pst_session->st_lock);
    en_state = pst_session->en_state;
    (void)pthread_mutex_unlock((pthread_mutex_t *)&pst_session->st_lock);

    return en_state;
}

const char *webrtc_session_state_str(webrtc_state_t en_state)
{
    switch (en_state)
    {
    case WEBRTC_STATE_IDLE:
        return "IDLE（还没收到 offer）";
    case WEBRTC_STATE_ANSWERED:
        return "ANSWERED（已回 answer，等 DTLS）";
    case WEBRTC_STATE_DTLS_DONE:
        return "DTLS_DONE（握手完成，密钥已导出）";
    case WEBRTC_STATE_STREAMING:
        return "STREAMING（正在推媒体）";
    case WEBRTC_STATE_FAILED:
        return "FAILED";
    default:
        return "unknown";
    }
}

int32_t webrtc_session_get_stats(const webrtc_session_t *pst_session,
                                 webrtc_session_stats_t *pst_out)
{
    if ((NULL == pst_session) || (NULL == pst_out))
    {
        return WEBRTC_ERR_PARAM;
    }

    *pst_out = pst_session->st_stats;

    /* ================================================================
     * ★★ 关卡 9：把动态数值补进快照
     *
     * ⚠️ 为什么不直接在推流时更新 `st_stats`：
     *   这些值来自**其它模块**（pacer / 码率控制器），
     *   在每次推包时都去同步它们会给热路径加锁。
     *   而它们只用于**排障观察**（`/status` 接口），
     *   所以在读取时现取一次即可 —— 零热路径开销。
     * ================================================================ */
    if (NULL != pst_session->pst_pacer)
    {
        gcc_pacer_stats_t st_pacer;

        gcc_pacer_get_stats(pst_session->pst_pacer, &st_pacer);

        pst_out->u64_pacer_dropped     = st_pacer.u64_dropped_queue_full;
        pst_out->u64_pacer_send_errors = st_pacer.u64_send_errors;
        pst_out->u32_pacer_queue_len   = st_pacer.u32_queue_len;
    }

    pst_out->u32_gcc_bps = gcc_rate_get_bps(
        (gcc_rate_t *)&pst_session->st_rate);   /* ⚠️ get_bps 会夹取丢包路 */
    pst_out->u32_gcc_recv_bps = gcc_rate_get_recv_bps(&pst_session->st_rate);

    /* ★ 延迟梯度的两个关键量 —— 判断 OVER 真伪的直接证据 */
    pst_out->s64_gcc_estimate_us =
        gcc_kalman_get_estimate_us(&pst_session->st_kalman);
    pst_out->s64_gcc_thresh_us = gcc_threshold_get_us(&pst_session->st_overuse);
    pst_out->u32_gcc_loss_permille =
        (uint32_t)(gcc_rate_get_loss(&pst_session->st_rate) * 1000.0);
    pst_out->s32_gcc_state = (int32_t)pst_session->st_rate.e32_state;

    pst_out->u64_gcc_send_hist_miss =
        (uint64_t)pst_session->st_send_history.u32_miss +
        (uint64_t)pst_session->st_send_history.u32_stale;

    /* ================================================================
     * ★★ NACK 缓冲诊断（关卡 7 遗留的 100% 未命中问题的排查用）
     *
     * ⚠️ 这些值来自 nack_buffer 自己的统计（它一直在维护，
     *   只是以前没暴露）。判据：
     *
     *   · `u64_nack_buf_evicted` 很大 → 缓冲【被覆盖得太快】
     *       → 需要扩容量（或发得太快）
     *   · `evicted` 很小但 `miss` 很大 → ★ **不是容量问题**，
     *       而是请求的 seq 【从来没存进去过】
     *       （序号空间不一致 / put 没被调到）
     *   · `u64_nack_buf_hit` 应等于 `u64_nack_retransmitted`
     *       （不等说明中间有别的失败点）
     * ================================================================ */
    if (NULL != pst_session->pst_nack_buf)
    {
        nack_buffer_stats_t st_nb;

        if (0 == nack_buffer_get_stats(pst_session->pst_nack_buf, &st_nb))
        {
            pst_out->u64_nack_buf_stored  = st_nb.u64_stored;
            pst_out->u64_nack_buf_evicted = st_nb.u64_evicted;
            pst_out->u64_nack_buf_hit     = st_nb.u64_hit;

            /* ★ 未命中原因分解（排障关键，见头文件说明）*/
            pst_out->u64_nack_buf_miss_never = st_nb.u64_miss_never;
            pst_out->u64_nack_buf_miss_old   = st_nb.u64_miss_old;
            pst_out->u64_nack_buf_miss_new   = st_nb.u64_miss_new;
            pst_out->u64_nack_buf_miss_len   = st_nb.u64_miss_len;
            pst_out->u32_nack_buf_miss_slot_seq =
                (uint32_t)st_nb.u16_last_miss_slot_seq;
        }

        pst_out->u32_nack_buf_slots = NACK_BUFFER_DEFAULT_SLOTS;
    }

    /* ================================================================
     * ★★ 关卡 10：降噪诊断（从外部验证降噪是否真在工作）
     *
     * ⚠️ 降噪句柄在【进程级单例】里（g_st_audio.pst_cap 的内部），
     *    而不是本会话的。所以这里读的是全局值 ——
     *    多个会话读到的是同一份（这是对的：采集本来就是单例）。
     * ================================================================ */
    {
        audio_ns_stats_t st_ns;

        if ((NULL != g_st_audio.pst_cap) &&
            (0 == audio_capture_get_ns_stats(g_st_audio.pst_cap, &st_ns)))
        {
            pst_out->u64_ns_frames = st_ns.u64_frames;

            /* ★ bypass 由"总帧数 - 降噪帧数"推算：
             *   不额外维护一个计数器（少一处可能忘记 +1 的地方）。
             *   ⚠️ 用采集的 frames_out 而不是音频共享的 ——
             *      前者是"进入采集回调的总帧数"，正是我们要的分母。*/
            {
                audio_capture_stats_t st_cap;

                audio_capture_get_stats(g_st_audio.pst_cap, &st_cap);
                pst_out->u64_ns_bypass =
                    (st_cap.u64_frames_out >= st_ns.u64_frames)
                    ? (st_cap.u64_frames_out - st_ns.u64_frames)
                    : 0u;
            }
        }
        else
        {
            /* 降噪器不存在 —— 明确记 0，不要伪装成"在工作" */
            pst_out->u64_ns_frames = 0u;
            pst_out->u64_ns_bypass = 0u;
        }
    }

    return 0;
}

int32_t webrtc_session_get_fingerprint(const webrtc_session_t *pst_session,
                                       char *psz_out, uint32_t u32_cap)
{
    if ((NULL == pst_session) || (NULL == psz_out) || (0u == u32_cap))
    {
        return WEBRTC_ERR_PARAM;
    }

    if (strlen(pst_session->asz_fingerprint) >= (size_t)u32_cap)
    {
        return WEBRTC_ERR_PARAM;
    }

    (void)snprintf(psz_out, u32_cap, "%s", pst_session->asz_fingerprint);
    return 0;
}

/* ============================ 信令：处理 offer ============================ */

int32_t webrtc_session_handle_offer(webrtc_session_t *pst_session,
                                    const char *psz_offer, char *psz_answer,
                                    uint32_t u32_cap)
{
    sdp_answer_params_t st_params;
    int32_t             s32_ret;

    if ((NULL == pst_session) || (NULL == psz_offer) || (NULL == psz_answer))
    {
        return WEBRTC_ERR_PARAM;
    }

    pst_session->st_stats.u64_offer_received++;

    /* ================================================================
     * ① 解析 offer（关卡 5）
     * ================================================================ */
    s32_ret = sdp_parse_offer(psz_offer, &pst_session->st_offer);
    if (SDP_OK != s32_ret)
    {
        WLOG(pst_session, "❌ offer 解析失败：%s", sdp_strerror(s32_ret));
        pst_session->st_stats.u64_offer_parse_failed++;
        return WEBRTC_ERR_SDP_PARSE;
    }

    sdp_dump_offer(&pst_session->st_offer);     /* 打到日志便于排障 */

    /* ---- ★ 用 offer 里的 PT 覆盖打包器的默认 96 ---- */
    if (0 != rtp_packetizer_set_payload_type(&pst_session->st_packetizer,
                                             pst_session->st_offer.u8_payload_type))
    {
        WLOG(pst_session, "设置 PT 失败");
        return WEBRTC_ERR_INTERNAL;
    }

    /* ================================================================
     * ★★★ 关卡 9：把 transport-cc 扩展 ID 写给打包器
     *
     * ⚠️⚠️ 这一步是拥塞控制的**前提里最关键的一步**：
     *
     *   打包器需要它才能在**每个 RTP 包的头部**插入：
     *     · 扩展头标识 `0xBEDE`（RFC 8285 单字节扩展）
     *     · 元素头 `(ext_id << 4) | (len-1)`
     *     · 2 字节大端 twcc 序号
     *
     *   ★ 浏览器就是靠这个序号来回 TWCC 反馈的 ——
     *     序号缺了/写错位置，反馈内容就是无意义的，
     *     而 GCC 会基于垃圾数据做出错误决策。
     *
     * ⚠️ 顺序要求：必须在 `rtp_packetizer_init` 之后、
     *    **任何 `rtp_packetize_frame` 之前**。
     *    这里正好在 offer 处理里，而推流要等 DTLS 握手完，
     *    所以时序上是安全的。
     *
     * ★ 传 0 是合法的（= 关闭扩展）—— 表示"没协商成功"，
     *   此时包上不打标记（RTSP 路径就是这样，零回归）。
     * ================================================================ */
    if (0 != pst_session->st_offer.u8_twcc_ext_id)
    {
        if (0 != rtp_packetizer_set_twcc_ext_id(
                     &pst_session->st_packetizer,
                     pst_session->st_offer.u8_twcc_ext_id))
        {
            WLOG(pst_session, "⚠️ 设置 transport-cc 扩展 id=%u 失败（关闭 BWE）",
                 (unsigned)pst_session->st_offer.u8_twcc_ext_id);
            pst_session->st_offer.u8_twcc_ext_id = 0;
        }
    }
    else
    {
        /* ★ 显式关闭 —— 新 offer 可能不再声明 transport-cc，
         *   这时必须把上一轮的 ID 清掉（否则会继续往包上打无效标记）。*/
        (void)rtp_packetizer_set_twcc_ext_id(&pst_session->st_packetizer,
                                             RTP_EXT_ID_NONE);
    }

    /* ================================================================
     * ★★ 关卡 9：重置拥塞控制状态（★ 新客户端 = 全新网络环境）
     *
     * ⚠️ 不重置的后果（与关卡 6 的"状态未复位"完全同一类问题）：
     *   · `st_gradient` 会拿新客户端的第一个包去减旧客户端的
     *     最后一个包的时刻 → 产出一个巨大的假梯度
     *     → 立刻误判"严重拥塞" → 码率被砸到最低 → **新客户端一上来就糊**
     *   · `st_rate` 会沿用旧客户端的目标码率（可能已经很低）
     *   · `st_send_history` 里残留旧客户端的 twcc 序号
     *     → 新客户端的反馈可能查中**错误**的记录（虽然序号校验能拦住，
     *       但重置更干净）
     *   · pacer 队列里还排着旧客户端的包 → 会把旧客户端的画面
     *     发给新客户端（虽然 SRTP 密钥不同会解密失败，但白白浪费带宽）
     * ================================================================ */
    gcc_gradient_init(&pst_session->st_gradient);
    gcc_group_init(&pst_session->st_group);
    gcc_kalman_init(&pst_session->st_kalman);
    gcc_overuse_init(&pst_session->st_overuse);
    gcc_send_history_init(&pst_session->st_send_history);
    gcc_rate_reset(&pst_session->st_rate);

    pst_session->s32_last_usage = GCC_USAGE_NORMAL;
    pst_session->u32_last_gcc_bps = gcc_rate_get_bps(&pst_session->st_rate);
    atomic_store(&pst_session->s32_bps_dirty, 0);

    if (NULL != pst_session->pst_pacer)
    {
        /* ★ flush 会清队列并把 pacing 时间基准重置 ——
         *   否则新客户端第一个 tick 的 Δt 可能很大（见 gcc_pacer.c）。*/
        gcc_pacer_flush(pst_session->pst_pacer);
        gcc_pacer_set_target_bps(pst_session->pst_pacer,
                                 pst_session->u32_last_gcc_bps);
    }

    /* ---- ★ 用 offer 里的对端 SSRC 建【接收】SRTP 会话 ----
     *   （关卡 4 留下的 gap —— 那时拿不到这个值）*/

    /* ================================================================
     * ★★★ 收到新 offer → 完整重置会话（本关最关键的修复）
     *
     * 为什么必须"完整"重置（实测踩过的严重 bug）：
     *
     *   旧代码只销毁了 pst_pair，【没动 pst_dtls】。
     *   于是 pst_dtls->pst_ssl 还挂着上次握手的 SSL 对象，
     *   而 dtls_session_handshake() 开头就是：
     *       if (NULL != pst_ssl) return DTLS_ERR_BUSY;
     *   → 之后每次握手都【立刻失败、一个字节都不读】
     *   → 收包线程反复 peek 同一个包 → poll 永远可读 → 死循环
     *   → 日志 4.5 万行/秒刷爆，发送线程饿死，画面永久卡住。
     *
     *   触发条件：浏览器刷新页面 / 换手机连（任何第二次 offer）。
     *   症状极具迷惑性：第一次打开【完全正常】，之后再也出不来画面。
     * ================================================================ */

    /* ---- ① 提升世代号：让【进行中】的握手结果作废 ---- */
    (void)pthread_mutex_lock(&pst_session->st_lock);
    pst_session->u32_generation++;
    pst_session->b_has_offer = 1;
    pst_session->en_state    = WEBRTC_STATE_ANSWERED;
    (void)pthread_mutex_unlock(&pst_session->st_lock);

    /* ---- ② 卸掉旧的 SRTP 会话对（密钥是新的，旧的不能用）---- */
    pair_swap_and_destroy(pst_session);

    /* ---- ★ 关卡 7：清空 NACK 重传缓冲 ----
     *
     * ⚠️ 必须清空！否则新客户端请求某个序号时，会取到
     *    上一个会话的旧包（**SSRC 不同、密钥也不同**）——
     *    发过去对端解不开（认证失败），还会污染重传统计。
     *
     *    症状：新客户端连上后一直花屏/黑屏，日志上
     *    "重传成功"却在涨 —— 看起来像"重传机制坏了"。*/
    if (NULL != pst_session->pst_nack_buf)
    {
        nack_buffer_reset(pst_session->pst_nack_buf);
    }

    /* ---- ③ ★★ DTLS 复位【不在这里做】----
     *
     *  ⚠️⚠️ 关键：dtls_session_reset() 会 SSL_free()。
     *     而收包线程此刻可能【正在 dtls_session_handshake() 里使用该 SSL 对象】
     *     —— 在 HTTP 线程里 free 它 = use-after-free（会随机崩溃）。
     *
     *  ★ 正确做法：只设置标志，由 DTLS 的【所有者】（收包线程）
     *    在进入下一次握手之前自己复位。
     *    收包线程是唯一碰 SSL 对象的地方，所以那里复位是安全的。*/
    pst_session->b_need_dtls_reset = 1;

    /* ---- ④ ★ 断开 socket 的对端绑定 ----
     *
     *  dtls_session_handshake() 内部会对 socket 做 connect()（关卡 3 坑 #10）。
     *  一旦 connect：
     *    · 内核【丢弃】所有来自其它源地址的包（新客户端被彻底挡在门外）
     *    · 我们也没法用 recvfrom 拿到新客户端的地址
     *
     *  用 AF_UNSPEC 重新 connect 可解除绑定（Linux 的惯用法）。
     *  ★ 必须做，否则"换手机连接"永远失败。
     *
     *  ★ 这里不涉及内存安全 —— connect 只是个内核操作，
     *    期间正在 recv 的收包线程会收到 EINVAL/ENOTCONN 而后重试。*/
    {
        struct sockaddr_in st_any;

        memset(&st_any, 0, sizeof(st_any));
        st_any.sin_family = AF_UNSPEC;      /* ★ 解除绑定，不是绑到 0.0.0.0 */

        if (0 != connect(pst_session->s32_fd, (struct sockaddr *)&st_any,
                         (socklen_t)sizeof(st_any)))
        {
            /* ENOTCONN/EAFNOSUPPORT 都正常（本来就没连）—— 不报警 */
            if ((ENOTCONN != errno) && (EAFNOSUPPORT != errno) &&
                (EINVAL != errno))
            {
                WLOG(pst_session, "⚠️ 解除 UDP connect 失败：%s",
                     strerror(errno));
            }
        }
    }

    /* ---- ⑤ 清掉对端记录，等新客户端的第一包来重建 ---- */
    pst_session->b_has_peer         = 0;
    memset(&pst_session->st_peer, 0, sizeof(pst_session->st_peer));
    pst_session->t_peer_last_seen   = 0;

    /* ---- ⑥ 清掉退避状态（新客户端应立刻可握手）---- */
    pst_session->t_dtls_retry_after = 0;
    pst_session->u32_dtls_backoff   = 0;

    /* ---- ⑦ 重置媒体进度：等下一个关键帧 ----
     *  ★ 必须重置 u64_next_sequence —— 新浏览器要从头开始取帧。
     *    不重置的话它会去要一个早已被覆盖的旧序列号
     *    （stream_queue_get 会自动跳到最旧可用帧，但那可能是个 P 帧）。*/
    pst_session->b_waiting_keyframe = 1;
    pst_session->u64_next_sequence  = 0u;

    pst_session->st_stats.u64_answer_built++;

    /* ================================================================
     * ② 生成 answer（关卡 5）
     * ================================================================ */
    memset(&st_params, 0, sizeof(st_params));

    /* ★ 用【我方】的 ICE 凭据（不是 offer 里的！）
     *   offer 里的是浏览器的凭据，用来校验它发给我们的 STUN 检查。
     *   我们发给它的 STUN 检查要用我们的 pwd 签名。*/
    st_params.psz_ice_ufrag   = pst_session->asz_our_ufrag;
    st_params.psz_ice_pwd     = pst_session->asz_our_pwd;

    /* ★ 指纹必须与 dtls_session 用的证书一致
     *   不一致 → 浏览器的 SDP 校验失败，而本地什么都看不到 */
    st_params.psz_fingerprint = pst_session->asz_fingerprint;

    /* ★ PT 必须用 offer 里的（实测 108，不是 96）*/
    st_params.u8_payload_type = pst_session->st_offer.u8_payload_type;

    /* profile-level-id：策略 A 如实声明（640028），或退回 offer 的值 */
    st_params.psz_profile_level_id = pst_session->st_cfg.psz_profile_level_id;

    st_params.psz_sprop_parameter_sets =
        pst_session->st_cfg.psz_sprop_parameter_sets;

    st_params.u32_ssrc = pst_session->u32_ssrc;
    st_params.psz_cname = "rv1126b-ipc";

    /* ★ 候选地址用【配置里的板子 IP】
     *   强烈建议不要用 getsockname 自动取 —— 板子有 eth0 + usb0，
     *   自动取到的可能是 adb 网段（浏览器访问不到）。*/
    st_params.psz_candidate_ip   = pst_session->st_cfg.psz_local_ip;
    st_params.u16_candidate_port = pst_session->u16_port;

    st_params.psz_msid = "cam0";

    /* ================================================================
     * ★★★ 关卡 10：音频段的 answer 参数
     *
     * ⚠️⚠️ 条件与取值都要小心（三处容易错）：
     *
     *   ① **只在 offer 里有 audio 段时才启用**
     *      offer 没有而我们答有 → Chrome 认为协商失败。
     *      （`b_has_audio` 已经过解析器的自检：没有 opus 时会清零。）
     *
     *   ② **mid 必须用 offer 里的值**（不能写死 "0"）
     *      answer 的 `a=mid` 与 `a=group:BUNDLE` 必须与 offer
     *      的对应段一致，否则 Chrome 报 "BUNDLE has no matching mid"。
     *
     *      ⚠️ 真实 Chrome 给 audio=0 / video=1，
     *         但**不能假设** —— 所以从解析结果取。
     *         若 offer 里没给 mid（老式 offer），退回默认 "0"。
     *
     *   ③ **MID 顺序必须与 m= 行顺序一致**
     *      本项目 answer 固定 audio 段在前 → BUNDLE 列表
     *      `BUNDLE <audio_mid> <video_mid>`（见 sdp_builder.c）。
     *      ⚠️ 所以这里传参的顺序也要对应上，
     *         不能因为"video 更重要"就先传 video。
     * ================================================================ */
    if (0 != pst_session->st_offer.b_has_audio)
    {
        st_params.b_enable_audio = 1;
        st_params.u8_audio_payload_type = pst_session->st_offer.u8_audio_payload_type;

        /* ★ 音频 SSRC：用【会话里已生成】的那个
         *   （`audio_start()` 会再确认一次，两边必须一致 ——
         *     不一致会让浏览器收到两个不同 SSRC 的音频流）。
         *
         *   ⚠️ 但此刻 `audio_start()` 还没跑（它在 DTLS 成功后），
         *      所以这里要**先生成**，并保证 `audio_start()` 用的是同一个。
         *      ★ 实现方式：在这里生成并存进会话字段，
         *        `audio_start()` 检查"已有值就复用"。*/
        if (0u == pst_session->u32_ssrc_audio)
        {
            pst_session->u32_ssrc_audio = sdp_gen_ssrc();
        }
        st_params.u32_audio_ssrc = pst_session->u32_ssrc_audio;

        /* ---- mid：从 offer 取，缺省 "0" ---- */
        if ('\0' != pst_session->st_offer.asz_audio_mid[0])
        {
            st_params.psz_audio_mid = pst_session->st_offer.asz_audio_mid;
        }
        else
        {
            st_params.psz_audio_mid = "0";
        }

        if ('\0' != pst_session->st_offer.asz_video_mid[0])
        {
            st_params.psz_video_mid = pst_session->st_offer.asz_video_mid;
        }
        else
        {
            st_params.psz_video_mid = "0";
        }

        WLOG(pst_session,
             "📻 音频已协商：mid=%s/%s PT=%u 我方SSRC=%u 对端SSRC=%u "
             "clock=%u",
             st_params.psz_audio_mid, st_params.psz_video_mid,
             (unsigned)pst_session->st_offer.u8_audio_payload_type,
             pst_session->u32_ssrc_audio,
             pst_session->st_offer.u32_audio_ssrc,
             (unsigned)pst_session->st_offer.u32_audio_clock_rate);

        /* ⚠️ 时钟率自检提醒（解析器已强制成 48000）——
         *    这里再核一次，因为它是 RTP 时间戳增量（960）的前提。*/
        if (48000u != pst_session->st_offer.u32_audio_clock_rate)
        {
            WLOG(pst_session, "⚠️ 音频时钟率不是 48000（%u）—— "
                              "时间戳增量会与实际不符",
                 (unsigned)pst_session->st_offer.u32_audio_clock_rate);
        }

        /* ⚠️ 对端音频 SSRC 为 0 的提醒：
         *    建接收 SRTP 会话时它会被当成 wildcard（接受任意 SSRC），
         *    功能上没问题，但说明 offer 解析没拿到值 —— 值得知道。*/
        if (0u == pst_session->st_offer.u32_audio_ssrc)
        {
            WLOG(pst_session, "⚠️ offer 里没解析到音频 SSRC —— "
                              "接收会话将用 wildcard 策略");
        }
    }
    else
    {
        st_params.b_enable_audio = 0;
        WLOG(pst_session, "📻 offer 里没有可用的音频段 —— 只发视频");
    }

    /* ================================================================
     * ★★ 关卡 9：transport-cc 协商
     *
     * ⚠️⚠️ 两个条件都满足才启用拥塞控制：
     *   ① offer 里声明了 `a=rtcp-fb:<pt> transport-cc`（愿意发反馈）
     *   ② offer 里给了 `a=extmap:<id> <transport-wide-cc uri>`（知道怎么标）
     *
     *   ★ 缺任何一个都**不能**启用 —— 因为我们收不到有效的 TWCC，
     *     而 GCC 在"收不到反馈"时的行为是：接收码率 = 0
     *     → 一旦判定 OVER 就降到下限（100 kbps）→ **画面糊成马赛克**，
     *     而且**没有任何报错**。比不做拥塞控制糟得多。
     *
     * ⚠️ 还需要 pacer 存在（没有 pacing 时突发会污染延迟梯度，
     *    同样会误判拥塞 —— 见 gcc_pacer.h 的核心说明）。
     * ================================================================ */
    if ((0 != pst_session->st_offer.b_rtcp_fb_twcc) &&
        (0 != pst_session->st_offer.u8_twcc_ext_id) &&
        (NULL != pst_session->pst_pacer))
    {
        st_params.b_enable_twcc  = 1;
        st_params.u8_twcc_ext_id = pst_session->st_offer.u8_twcc_ext_id;
        st_params.psz_twcc_uri   = pst_session->st_offer.asz_twcc_uri;

        pst_session->u8_twcc_ext_id = pst_session->st_offer.u8_twcc_ext_id;
        pst_session->b_bwe_enabled  = 1;

        WLOG(pst_session,
             "✅ transport-cc 已协商（ext id=%u）—— 拥塞控制已启用",
             (unsigned)pst_session->u8_twcc_ext_id);
        WLOG(pst_session, "   URI: %s", pst_session->st_offer.asz_twcc_uri);
    }
    else
    {
        pst_session->b_bwe_enabled = 0;

        /* ★ 把"为什么没启用"说清楚 —— 否则将来追查
         *   "为什么码率不动"时会浪费时间。*/
        WLOG(pst_session,
             "⚠️ transport-cc 未启用（拥塞控制关闭）。原因：%s%s%s",
             (0 == pst_session->st_offer.b_rtcp_fb_twcc)
                 ? "offer 缺 a=rtcp-fb:transport-cc; "
                 : "",
             (0 == pst_session->st_offer.u8_twcc_ext_id)
                 ? "offer 缺 a=extmap(transport-wide-cc); "
                 : "",
             (NULL == pst_session->pst_pacer) ? "pacer 不可用; " : "");
    }

    s32_ret = sdp_build_answer(&st_params, psz_answer, u32_cap);
    if (SDP_OK != s32_ret)
    {
        WLOG(pst_session, "❌ answer 生成失败：%s", sdp_strerror(s32_ret));
        pst_session->st_stats.u64_answer_build_failed++;
        return WEBRTC_ERR_SDP_BUILD;
    }

    WLOG(pst_session, "✅ answer 已生成（%u 字节）", (unsigned)strlen(psz_answer));
    WLOG(pst_session, "   PT=%u  对端SSRC=%u  对端candidate %u 个",
         (unsigned)pst_session->st_offer.u8_payload_type,
         pst_session->st_offer.u32_ssrc,
         (unsigned)pst_session->st_offer.u32_candidate_count);
    WLOG(pst_session, "   ⚠️ 现在等浏览器发 DTLS ClientHello 到 :%u",
         (unsigned)pst_session->u16_port);

    return 0;
}

/* ============================ 收包线程 ============================ */

/**
 * @brief 非阻塞排空 socket 里的待收包（最多 u32_max 个）
 *
 * @return 实际丢弃的包数
 *
 * ★★ 这是【修复死循环的关键辅助函数】，必须理解它为什么存在：
 *
 *   死循环的成因是"peek 看了包，但握手失败时一个字节都没读走"：
 *
 *     poll 立刻返回 → peek 看到 DTLS → 握手立刻 BUSY 失败
 *     （因为 dtls_session_handshake 开头就 return，没碰 socket）
 *     → 包还在 → poll 又立刻返回 → 无限循环
 *
 *   表现：recv_dtls 以 4.5 万/秒增长，日志刷爆，媒体线程被饿死。
 *
 *   修复分两层：
 *     ① dtls_session 失败时复位（让握手不再是"一次性"的）← 治本
 *     ② 本函数：失败后把残留的包丢干净，保证 poll 不会再立刻返回 ← 兜底
 *
 *   ★ 为什么用 MSG_DONTWAIT：万一在排空过程中有新包到达，
 *     我们不想阻塞（阻塞了就拖住收包线程）。
 */
static int32_t udp_drain(webrtc_session_t *pst_session, int32_t s32_max)
{
    uint8_t au8_buf[RECV_BUF_BYTES];
    int32_t s32_count = 0;

    while (s32_count < s32_max)
    {
        ssize_t ssize_r = recvfrom(pst_session->s32_fd, au8_buf,
                                   sizeof(au8_buf), MSG_DONTWAIT, NULL, NULL);

        if (ssize_r <= 0)
        {
            break;      /* EAGAIN：已经排空了 */
        }

        s32_count++;
    }

    return s32_count;
}

/**
 * @brief 执行 DTLS 握手（★ 在收包线程内联调用，且必须在握手前把已 peek 的包留在 socket 里）
 *
 * @return 0 成功；负值失败
 *
 * ★★ 为什么这是本模块最脆弱的一处：
 *
 *   `DTLSv1_listen()` 需要【自己从 socket 读 ClientHello】。
 *   如果我们先用 recvfrom 把它消费了，握手就等到死也没数据。
 *   所以收包线程用 MSG_PEEK 只【看】不取，确认是 DTLS 才进这里。
 *
 *   ★ 还有一个副作用要提前知道：
 *     dtls_session_handshake() 内部会对 fd 做 connect()（关卡 3 的坑 #10）。
 *     connect 后 socket 只接受来自该对端的包 —— 对单客户端来说正好，
 *     但意味着【一旦握手完成就不能再接其他地址的包】。
 *     第一版单客户端，这个限制可以接受。
 *
 *   ★ 为什么不让它单独一个线程：
 *     它内部有自己的 poll 循环读同一个 socket，
 *     与收包线程的 poll 并存会【抢包】。
 *     内联执行相当于“把 socket 临时交给 DTLS” ——
 *     期间 STUN 不被响应（但 ICE 早就做完了，实际无影响）。
 */
static int32_t do_dtls_handshake(webrtc_session_t *pst_session)
{
    int32_t  s32_ret;
    char     asz_ip[INET_ADDRSTRLEN];
    uint32_t u32_gen_before;
    uint32_t u32_timeout;

    (void)inet_ntop(AF_INET, &pst_session->st_peer.sin_addr, asz_ip,
                    sizeof(asz_ip));

    /* ★ 记住握手前的世代号 —— 握手是阻塞的（可能几秒），
     *   期间若来了新 offer，本次结果必须作废。*/
    u32_gen_before = pst_session->u32_generation;

    /* ---- 超时选择：首次给足时间（ICE 可能还在跑），重试用短超时 ---- */
    if (0u != pst_session->u32_dtls_backoff)
    {
        u32_timeout = DTLS_RETRY_TIMEOUT_SEC;
    }
    else
    {
        u32_timeout = WEBRTC_DTLS_TIMEOUT_SEC;
    }

    (void)pthread_mutex_lock(&pst_session->st_dtls_lock);

    /* ================================================================
     * ★★ 消费"需要复位"标志（★ 必须在持 st_dtls_lock 时做）
     *
     * 为什么在这里复位（而不在 handle_offer 里）：
     *   本函数运行在【收包线程】—— 也就是 DTLS SSL 对象的唯一所有者。
     *   handle_offer 在 HTTP 线程，它若直接 SSL_free，
     *   而我们此刻正在用这个 SSL 对象，就是 use-after-free。
     *
     *   st_dtls_lock 保证"复位"与"握手"不会同时发生。
     * ================================================================ */
    if (0 != pst_session->b_need_dtls_reset)
    {
        pst_session->b_need_dtls_reset = 0;
        dtls_session_reset(pst_session->pst_dtls);

        /* 复位后对端地址也失效了（上次 connect 已解除），
         * 让新客户端的第一包来重建 peer。*/
        pst_session->b_has_peer = 0;
    }

    /* 双检：可能在我们等锁时已经有别的路径握完了 */
    if (NULL != pair_acquire(pst_session))
    {
        (void)pthread_mutex_unlock(&pst_session->st_dtls_lock);
        return 0;
    }

    pst_session->st_stats.u64_dtls_attempts++;

    WLOG(pst_session, "开始 DTLS 握手（对端 %s:%u，超时 %us）…", asz_ip,
         (unsigned)ntohs(pst_session->st_peer.sin_port), (unsigned)u32_timeout);

    s32_ret = dtls_session_handshake(pst_session->pst_dtls,
                                     pst_session->s32_fd,
                                     u32_timeout);

    if (DTLS_OK != s32_ret)
    {
        WLOG(pst_session, "❌ DTLS 握手失败：%s",
             dtls_session_strerror(s32_ret));
        pst_session->st_stats.u64_dtls_failed++;

        /* ★★★ 排空 socket —— 修复死循环的兜底措施
         *
         *   握手失败时它可能一个包都没读走（比如 DTLS_ERR_BUSY）。
         *   不排空的话，poll 会【立刻】再次报告可读，于是我们
         *   反复处理同一个包 → 死循环烧 CPU + 刷爆日志（实测
         *   4.5 万行/秒、5 分钟刷掉 10MB）。
         *
         *   ⚠️ 这是兜底 —— 治本靠 dtls_session 的失败复位。
         *     两层都做，任何一层失效都不会打成死循环。*/
        (void)udp_drain(pst_session, DRAIN_MAX_PACKETS);

        /* ---- 设置退避（指数增长，上限 DTLS_RETRY_BACKOFF_MAX）---- */
        if (0u == pst_session->u32_dtls_backoff)
        {
            pst_session->u32_dtls_backoff = 1u;
        }
        else if (pst_session->u32_dtls_backoff < DTLS_RETRY_BACKOFF_MAX)
        {
            pst_session->u32_dtls_backoff *= 2u;
            if (pst_session->u32_dtls_backoff > DTLS_RETRY_BACKOFF_MAX)
            {
                pst_session->u32_dtls_backoff = DTLS_RETRY_BACKOFF_MAX;
            }
        }

        pst_session->t_dtls_retry_after =
            time(NULL) + (time_t)pst_session->u32_dtls_backoff;

        (void)pthread_mutex_unlock(&pst_session->st_dtls_lock);
        return -1;
    }

    /* ---- 成功：清掉退避 ---- */
    pst_session->u32_dtls_backoff   = 0;
    pst_session->t_dtls_retry_after = 0;

    pst_session->st_stats.u64_dtls_ok++;
    WLOG(pst_session, "✅ DTLS 握手完成（SRTP profile=%s）",
         dtls_session_get_negotiated_srtp(pst_session->pst_dtls));

    /* ================================================================
     * ★★ 关卡 4 与关卡 6 的接缝：从真实 DTLS 会话建 SRTP 会话对
     *
     * 这一步完成后才能发送加密媒体。
     * ★ 注意：【发送】用 server_* 密钥（我们是 DTLS server），
     *   【接收】用 client_* —— dtls_srtp 内部已处理好这个映射。
     *
     * ★ 用 offer 里的对端 SSRC 建接收会话 —— 这就是关卡 4
     *   留下的 gap（那时拿不到这个值）。
     * ================================================================ */
    {
        dtls_srtp_pair_t *pst_new;

        pst_new = dtls_srtp_pair_create_from_dtls(
            pst_session->pst_dtls, DTLS_SRTP_ROLE_SERVER,
            /*u32_ssrc=*/pst_session->u32_ssrc,
            /*u32_ssrc_remote=*/pst_session->st_offer.u32_ssrc,
            /*b_allow_repeat_tx=*/1);    /* ★ 关卡 7：NACK 重传必需 */

        if (NULL == pst_new)
        {
            WLOG(pst_session, "❌ 从 DTLS 会话建 SRTP 会话对失败");
            (void)udp_drain(pst_session, DRAIN_MAX_PACKETS);
            (void)pthread_mutex_unlock(&pst_session->st_dtls_lock);
            return -1;
        }

        /* ================================================================
         * ★★★ 关卡 10：再建一个【音频专用】的 SRTP 会话对
         *
         * ⚠️⚠️ 为什么必须第二个 pair（而不是复用 pst_new）：
         *
         *   `srtp_session_create()` 建的是 **ssrc_specific** 策略的会话 ——
         *   SSRC 参与密钥流计算（进 IV），libsrtp 会**校验**
         *   包的 SSRC 是否匹配。一个 session 只认一个 SSRC。
         *
         *   → 音频 SSRC ≠ 视频 SSRC，必须有两个 session，
         *     否则音频包加密会直接失败（而日志只会刷"加密失败"，
         *     不会告诉你是 SSRC 不匹配）。
         *
         * ★★ 密钥来源：**同一个 DTLS 会话再导出一次**
         *
         *   `dtls_session_export_srtp_key()` 内部是
         *   `SSL_export_keying_material()` —— **无状态**：
         *   从主密钥派生，多次调用返回**完全相同**的 60 字节。
         *
         *   ★ 这正是 RFC 5764 的要求（BUNDLE 组内所有媒体
         *     共用同一套 DTLS 密钥），只是 SSRC 策略不同。
         *
         * ⚠️ 失败**不致命**：视频链路照常工作，只是没声音。
         *    这样设计是有意的 —— 不该因为音频问题让监控不可用。
         * ================================================================ */
        {
            dtls_srtp_pair_t *pst_audio_new;

            pst_audio_new = dtls_srtp_pair_create_from_dtls(
                pst_session->pst_dtls, DTLS_SRTP_ROLE_SERVER,
                /*u32_ssrc=*/pst_session->u32_ssrc_audio,
                /*u32_ssrc_remote=*/pst_session->st_offer.u32_audio_ssrc,
                /*b_allow_repeat_tx=*/0);    /* ★ 音频无 NACK 重传 → 填 0 */

            if (NULL == pst_audio_new)
            {
                /* ⚠️ 常见原因：SSRC 为 0（offer 里没解析到音频 SSRC）。
                 *    `dtls_srtp_pair_create_from_dtls` 会对 0 做
                 *    wildcard 处理（见它的说明），所以这里失败
                 *    更可能是内存或参数问题。*/
                WLOG(pst_session, "⚠️ 音频 SRTP 会话创建失败"
                                  "（视频不受影响，但无声音）");
            }
            else
            {
                dtls_srtp_pair_t *pst_audio_old;

                (void)pthread_mutex_lock(&pst_session->st_pair_lock);
                pst_audio_old = pst_session->pst_pair_audio;
                pst_session->pst_pair_audio = pst_audio_new;
                (void)pthread_mutex_unlock(&pst_session->st_pair_lock);

                if (NULL != pst_audio_old)
                {
                    (void)poll(NULL, 0u, 50);
                    dtls_srtp_pair_destroy(pst_audio_old);
                }

                WLOG(pst_session, "✅ 音频 SRTP 会话已就绪（音频 SSRC=%u）",
                     pst_session->u32_ssrc_audio);
            }
        }

        /* ---- ★ 世代检查：握手期间来了新 offer 就作废本次结果 ----
         *   否则会把【旧客户端】的 SRTP 密钥装到【新会话】上，
         *   表现为"新浏览器连上了但媒体全解不开"。*/
        if (u32_gen_before != pst_session->u32_generation)
        {
            WLOG(pst_session, "⚠️ 握手期间收到新 offer，丢弃本次结果");
            dtls_srtp_pair_destroy(pst_new);
            (void)pthread_mutex_unlock(&pst_session->st_dtls_lock);
            return -1;
        }

        {
            dtls_srtp_pair_t *pst_old = pair_swap(pst_session, pst_new);

            if (NULL != pst_old)
            {
                poll(NULL, 0, 50);
                dtls_srtp_pair_destroy(pst_old);
            }
        }
    }

    WLOG(pst_session, "✅ SRTP 密钥已就绪（对端 SSRC=%u）",
         pst_session->st_offer.u32_ssrc);

    (void)pthread_mutex_lock(&pst_session->st_lock);
    /* ★ 同样检查世代 —— 状态也要属于最新那次协商 */
    if (u32_gen_before == pst_session->u32_generation)
    {
        pst_session->en_state = WEBRTC_STATE_DTLS_DONE;
    }
    (void)pthread_mutex_unlock(&pst_session->st_lock);

    /* ★ 重置等待关键帧的标志：媒体即将开始，要等下一个 IDR
     *   （否则浏览器从中间帧起播 → 永久黑屏）*/
    pst_session->b_waiting_keyframe = 1;

    (void)pthread_mutex_unlock(&pst_session->st_dtls_lock);

    /* ================================================================
     * ★★★ 关卡 10：启动音频链路（采集 → 编码 → 打包 → SRTP → sendto）
     *
     * ⚠️ 放在这里（DTLS 成功之后）而不是 handle_offer 里：
     *    · SRTP 密钥此时才就绪（audio_start 会用 `pair_acquire()`）
     *    · 早启动只会白烧 CPU（编码了也发不出去）
     *
     * ★ 就在 `pthread_mutex_unlock(&st_dtls_lock)` **之后**：
     *    `audio_start()` 会调用 `audio_capture_start()`（创建线程），
     *    在持 st_dtls_lock 时做是不必要的（那个锁保护的是 SSL 对象，
     *    与音频无关）。持锁期间做重活会拖住握手路径。
     *
     * ⚠️ 失败不致命 —— 视频照常工作，只是没声音。
     *    这是有意的设计（不该因为音频问题让监控不可用）。
     *
     * ⚠️ 幂等：`audio_start()` 内部会先停掉旧实例 ——
     *    这正是"浏览器刷新页面"场景需要的（新会话要重建音频）。
     * ================================================================ */
    if (0 != pst_session->st_offer.b_has_audio)
    {
        (void)audio_start(pst_session);
    }
    else
    {
        /* ★ offer 里没有 audio 段 —— 确保旧实例被停掉
         *   （可能是从"有音频"变成"没音频"的新 offer）。*/
        audio_stop(pst_session);
    }

    return 0;
}

static void *recv_thread(void *p_arg)
{
    webrtc_session_t   *pst_session = (webrtc_session_t *)p_arg;
    uint8_t             au8_buf[RECV_BUF_BYTES];
    uint8_t             au8_out[512];
    struct sockaddr_in  st_src;
    socklen_t           sz_src_len;
    char                asz_thread_name[16];

    (void)snprintf(asz_thread_name, sizeof(asz_thread_name), "wrtc_rx");
    (void)pthread_setname_np(pthread_self(), asz_thread_name);

    WLOG(pst_session, "收包线程已启动（监听 :%u）", (unsigned)pst_session->u16_port);

    while (0 != atomic_load(&pst_session->s32_recv_live))
    {
        struct pollfd st_pfd;
        int32_t       s32_poll_ret;
        ssize_t       ssize_recv;

        st_pfd.fd      = pst_session->s32_fd;
        st_pfd.events  = POLLIN;
        st_pfd.revents = 0;

        s32_poll_ret = poll(&st_pfd, 1u, POLL_TIMEOUT_MS);

        if (s32_poll_ret < 0)
        {
            if (EINTR == errno)
            {
                continue;
            }
            WLOG(pst_session, "poll 出错：%s", strerror(errno));
            break;
        }

        if (0 == s32_poll_ret)
        {
            continue;       /* 超时：检查停止标志 */
        }

        /* ================================================================
         * ★ poll 报了 POLLERR / POLLHUP 时，也要照常进 recvfrom 走一遍
         *
         *  为什么（★ 这是 UDP 的一个大坑）：
         *    UDP socket 上收到 ICMP 错误时，poll 返回的是
         *    POLLERR（不是 POLLIN！）。如果代码只看 POLLIN，
         *    这个分支就永远进不去 → 错误被"困"在内核队列里
         *    → 每次 poll 都立刻返回 POLLERR → 【忙等烧 CPU】。
         *
         *  正确做法：POLLERR/POLLHUP 时也进去 recvfrom ——
         *    那一次 recvfrom 会返回 ECONNREFUSED，于是我们
         *    在错误分支里清理状态（解 connect、摘 peer），
         *    内核清掉待决错误，poll 恢复正常。
         * ================================================================ */

        /* ================================================================
         * ★★ 第一级分流：用 MSG_PEEK 【只看不取】
         *
         * 为什么必须 peek 而不是直接 recvfrom：
         *   DTLS 的 DTLSv1_listen() 需要【自己从 socket 读 ClientHello】。
         *   如果这里先把它消费了，握手会一直等不到数据而超时。
         *
         *   所以流程是：
         *     ① peek 看这是什么包
         *     ② 是 STUN → 真读走，自己处理并回响应
         *     ③ 是 DTLS → 【不读】，直接调 dtls_session_handshake()
         *                 让它自己读（它内部有完整的 poll 循环）
         *     ④ 其他   → 真读走，当 SRTP 媒体计数
         * ================================================================ */
        memset(&st_src, 0, sizeof(st_src));
        sz_src_len = (socklen_t)sizeof(st_src);

        ssize_recv = recvfrom(pst_session->s32_fd, au8_buf, sizeof(au8_buf),
                              MSG_PEEK, (struct sockaddr *)&st_src,
                              &sz_src_len);
        if (ssize_recv <= 0)
        {
            if ((EAGAIN == errno) || (EWOULDBLOCK == errno) || (EINTR == errno))
            {
                continue;
            }

            /* ================================================================
             * ★★★ ICMP 错误不是致命错误 —— 绝不能 break 退出线程！
             *
             * 实测踩过的严重 bug（症状：所有浏览器同时失联，且再也连不上）：
             *
             *   一个客户端（手机）关闭/停止后，内核会收到 ICMP Port
             *   Unreachable。对于【已 connect 的 UDP socket】，Linux 会把这个
             *   错误【排队】到下一次 recv/send 上返回 —— 于是我们读到
             *   `ECONNREFUSED`。
             *
             *   旧代码遇到非 EAGAIN 的 errno 就 `break` → 收包线程【永久退出】
             *   → 服务端从此再也收不到任何包 → 所有客户端都黑屏，
             *      且"重新打开没反应"（线程已经死了，没人再 poll）。
             *
             *   ★ 关键认识：这是个【瞬态】错误，只说明"上一次往那个地址发的
             *     包没人收"。socket 本身完全健康，清理掉这个待决错误后
             *     继续用即可。
             *
             *   ★ 处理方式：
             *     ① 不退出线程
             *     ② 清掉"对端已死"的状态（下个包会重建 peer）
             *     ③ 复位 DTLS（那个对端的握手已经没意义了）
             *     ④ 继续循环
             * ================================================================ */
            if ((ECONNREFUSED == errno) || (EHOSTUNREACH == errno) ||
                (ENETUNREACH == errno) || (ECONNRESET == errno) ||
                (ENETDOWN == errno) || (EHOSTDOWN == errno))
            {
                /* ---- 统计 + 限流日志（这类错误可能高频出现）---- */
                pst_session->st_stats.u64_recv_icmp_errors++;
                pst_session->u32_consec_recv_errors++;

                if (0u == (pst_session->st_stats.u64_recv_icmp_errors % 100u))
                {
                    WLOG(pst_session,
                         "收到 ICMP 错误（%s），第 %llu 次 —— "
                         "对端已不在，继续监听",
                         strerror(errno),
                         (unsigned long long)
                             pst_session->st_stats.u64_recv_icmp_errors);
                }

                /* ---- ★ 错误风暴保护 ----
                 *   正常情况下，处理一次就会：
                 *     · 解除 connect → 内核不再产生该对端的 ICMP
                 *     · 下个包重建 peer
                 *   所以连续错误应很快归零。
                 *
                 *   若连续上【千】次都还是错，说明 socket 本身已经坏了
                 *   （比如网卡被拔、socket 被外部关闭）——
                 *   这种情况下空转没意义，才退出。
                 *
                 *   ⚠️ 阈值必须够大：万一内核每轮都补一个待决错误，
                 *      小阈值会误杀正常工作中的线程。*/
                if (pst_session->u32_consec_recv_errors > RECV_MAX_CONSEC_ERRORS)
                {
                    WLOG(pst_session,
                         "❌ 连续 %u 次收包错误（%s）—— socket 可能已损坏，"
                         "收包线程退出",
                         (unsigned)pst_session->u32_consec_recv_errors,
                         strerror(errno));
                    break;
                }

                /* ---- ② 清掉"对端已死"的状态 ----
                 *   让下一个真正到达的包重建 peer（可能是新客户端）。
                 *   ★ 同时也把 pair 卸掉：旧密钥对应的对端已经走了。*/
                pst_session->b_has_peer       = 0;
                pst_session->t_peer_last_seen = 0;
                memset(&pst_session->st_peer, 0, sizeof(pst_session->st_peer));

                /* ★ 只卸 pair，不在这里做耗时操作（这是收包线程）*/
                {
                    dtls_srtp_pair_t *pst_old = pair_swap(pst_session, NULL);
                    dtls_srtp_pair_t *pst_audio_old;

                    /* ★★ 关卡 10：音频 pair 也必须一起卸 ——
                     *   否则音频线程继续用旧密钥往一个已经不在的
                     *   对端发加密包（浪费带宽 + 统计混乱）。*/
                    (void)pthread_mutex_lock(&pst_session->st_pair_lock);
                    pst_audio_old = pst_session->pst_pair_audio;
                    pst_session->pst_pair_audio = NULL;
                    (void)pthread_mutex_unlock(&pst_session->st_pair_lock);

                    if ((NULL != pst_old) || (NULL != pst_audio_old))
                    {
                        (void)poll(NULL, 0u, 50);
                    }

                    if (NULL != pst_old)
                    {
                        dtls_srtp_pair_destroy(pst_old);
                    }

                    if (NULL != pst_audio_old)
                    {
                        dtls_srtp_pair_destroy(pst_audio_old);
                    }
                }

                /* ---- ③ 标记需要复位 DTLS ----
                 *   由 do_dtls_handshake 在持 st_dtls_lock 时消费
                 *   （那里才是 SSL 对象的所有者）。*/
                pst_session->b_need_dtls_reset = 1;

                /* ---- ④ 解除 socket 的 connect（回到未绑定状态）----
                 *   ★ 必须做：connect 后内核会【持续】为这个死对端产生
                 *     ICMP 错误，形成错误风暴。解绑后才能干净地接新客户端。*/
                {
                    struct sockaddr_in st_any;

                    memset(&st_any, 0, sizeof(st_any));
                    st_any.sin_family = AF_UNSPEC;

                    (void)connect(pst_session->s32_fd,
                                  (struct sockaddr *)&st_any,
                                  (socklen_t)sizeof(st_any));
                }

                /* ⑤ 不退出！继续循环 */
                continue;
            }

            /* ---- 真正的致命错误（EBADF / ENOTSOCK 等）才退出 ---- */
            WLOG(pst_session, "recvfrom(peek) 致命错误：%s —— 收包线程退出",
                 strerror(errno));
            break;
        }

        /* ★ 成功收到数据 → 清零连错计数（用于区分瞬态错误与 socket 损坏）*/
        pst_session->u32_consec_recv_errors = 0;

        /* ★ 记录对端地址（DTLS / SRTP 的发送目标）
         *   第一版只支持一个客户端 —— 后到的地址会覆盖先到的。*/
        {
            int32_t b_new_peer =
                (!pst_session->b_has_peer) ||
                (st_src.sin_addr.s_addr != pst_session->st_peer.sin_addr.s_addr) ||
                (st_src.sin_port != pst_session->st_peer.sin_port);

            if (b_new_peer && (0 != pst_session->b_has_peer))
            {
                char asz_ip[INET_ADDRSTRLEN];

                (void)inet_ntop(AF_INET, &st_src.sin_addr, asz_ip,
                                sizeof(asz_ip));
                WLOG(pst_session,
                     "⚠️ 对端地址变化：新=%s:%u（第一版只支持单客户端）",
                     asz_ip, (unsigned)ntohs(st_src.sin_port));
            }

            pst_session->st_peer          = st_src;
            pst_session->b_has_peer       = 1;
            pst_session->t_peer_last_seen = time(NULL);
        }

        /* ================================================================
         * ② STUN：真读走 + 处理 + 回响应
         * ================================================================ */
        if (0 != is_stun_packet(au8_buf, (uint32_t)ssize_recv))
        {
            uint32_t u32_out_len = 0u;
            int32_t  s32_srv_ret;

            pst_session->st_stats.u64_recv_total++;
            pst_session->st_stats.u64_recv_stun++;

            /* 真读（把 peek 的那个包取走）*/
            ssize_recv = recvfrom(pst_session->s32_fd, au8_buf,
                                  sizeof(au8_buf), 0,
                                  NULL, NULL);
            if (ssize_recv <= 0)
            {
                continue;
            }

            /* ★ 复用关卡 2 的【纯逻辑】函数（不碰 socket）——
             *   因为 socket 是我们的，stun_server 只是借用它的逻辑。*/
            s32_srv_ret = stun_server_handle_packet(
                pst_session->pst_stun, au8_buf, (uint32_t)ssize_recv,
                (const uint8_t *)&st_src.sin_addr, ntohs(st_src.sin_port),
                au8_out, sizeof(au8_out), &u32_out_len);

            if ((STUN_OK == s32_srv_ret) && (u32_out_len > 0u))
            {
                (void)sendto(pst_session->s32_fd, au8_out, u32_out_len, 0,
                             (struct sockaddr *)&st_src,
                             (socklen_t)sizeof(st_src));
            }
            /* ★ 其他返回值（含 MI 失败）→ 静默丢弃，不响应
             *   （防反射放大，见关卡 2 的安全说明）*/
            continue;
        }

        /* ================================================================
         * ③ DTLS：★ 【不读】，让 dtls_session_handshake 自己读
         * ================================================================ */
        if (0 != is_dtls_packet(au8_buf, (uint32_t)ssize_recv))
        {
            pst_session->st_stats.u64_recv_total++;
            pst_session->st_stats.u64_recv_dtls++;

            /* ---- 已握手完成：后续 DTLS 包是重传/Alert/close_notify，
             *      真读走丢弃即可（不能留着，否则 poll 一直可读）。---- */
            if (NULL != pair_acquire(pst_session))
            {
                (void)recvfrom(pst_session->s32_fd, au8_buf, sizeof(au8_buf),
                               0, NULL, NULL);
                continue;
            }

            /* ============================================================
             * ★★★ 退避检查（防止死循环把 CPU 和日志烧光）
             *
             * 失败过一次就等一会儿再试，因为：
             *   · 失败时 udp_drain() 已经把包排空了，poll 暂时不会再触发
             *   · 但若对端持续快速重传，退避能避免我们把 CPU 全吃掉
             *
             * ★ 这不是"延迟握手"，而是"不要用忙等代替等待"。
             * ============================================================ */
            if (0 != pst_session->t_dtls_retry_after)
            {
                time_t t_now = time(NULL);

                if (t_now < pst_session->t_dtls_retry_after)
                {
                    /* 退避中 —— 把包丢掉（真要握手也得等退避结束）*/
                    udp_drain(pst_session, DRAIN_MAX_PACKETS);
                    continue;
                }
            }

            (void)do_dtls_handshake(pst_session);
            continue;
        }

        /* ================================================================
         * ④ 其余：RTP/RTCP 共端口，靠内容再分一次
         *
         * ★★ 为什么这里还要分（关卡 7 新增）：
         *     SDP 里有 a=rtcp-mux（WebRTC 强制）→ RTP 和 RTCP
         *     走【同一个 UDP 端口】。所以只能靠内容区分：
         *
         *       第 1 字节 ∈ [192, 223]  → RTCP（SRTCP）
         *       其他                     → RTP（SRTP 媒体）
         *
         *     判据原理（RFC 5761 §4）：RTP 的第 2 字节是
         *     M(1位)+PT(7位)，PT 只有 7 位 → 最大 127；
         *     而 RTCP 的第 2 字节是完整 8 位 PT，全在 192~223。
         *
         *   ⚠️⚠️ 顺序至关重要：必须【先解密再解析】。
         *       浏览器发来的 PLI/NACK/RR 全是 SRTCP 密文，
         *       直接当明文解析只会得到垃圾或失败 ——
         *       表现为"浏览器一直请求关键帧，设备毫无反应"，
         *       而 ICE/DTLS/SRTP 全绿，极难定位。
         * ================================================================ */
        if (0 != srtp_is_rtcp_packet(au8_buf, (uint32_t)ssize_recv))
        {
            dtls_srtp_pair_t *pst_pair;
            uint32_t          u32_rtcp_len;
            int32_t           s32_unprot;

            pst_session->st_stats.u64_recv_total++;
            pst_session->st_stats.u64_recv_srtcp++;

            /* ---- 真读走（把 peek 的包取出来）---- */
            ssize_recv = recvfrom(pst_session->s32_fd, au8_buf,
                                  sizeof(au8_buf), 0, NULL, NULL);
            if (ssize_recv <= 0)
            {
                continue;
            }

            /* ---- 没握手完就没有密钥，无法解密 → 丢弃 ---- */
            pst_pair = pair_acquire(pst_session);
            if ((NULL == pst_pair) || (NULL == pst_pair->pst_recv_rtcp))
            {
                /* ★ RTCP 会话可能建立失败（不致命）—— 丢包即可，
                 *   退化为"靠下一个 IDR 恢复"。*/
                pst_session->st_stats.u64_srtcp_failed++;
                continue;
            }

            /* ---- ★ SRTCP 解密（就地）----
             * ⚠️ 必须用 pst_recv_rtcp 而不是 pst_recv：
             *    libsrtp 处理 RTCP 时用【包自己的 sender SSRC】查找 stream，
             *    而媒体的接收会话是 ssrc_specific（=浏览器的媒体 SSRC）——
             *    与 RTCP 的 sender SSRC 不一定相同 → 会报 no_ctx(13)。
             *    详见 srtp_session_create_ex 的说明。*/
            u32_rtcp_len = (uint32_t)ssize_recv;
            s32_unprot   = srtp_session_unprotect_rtcp(pst_pair->pst_recv_rtcp,
                                                        au8_buf, &u32_rtcp_len,
                                                        sizeof(au8_buf));

            if (0 != s32_unprot)
            {
                /* ★ -3（重放）是【正常的】—— 浏览器会因丢包重发同一个 RR，
                 *   忽略即可，绝不能当攻击日志刷屏。
                 *   -2（认证失败）才是真问题（密钥不对/篡改）。*/
                if (-2 == s32_unprot)
                {
                    pst_session->st_stats.u64_srtcp_failed++;
                }

                continue;
            }

            /* ---- ★ 解析（此时已是明文）---- */
            handle_rtcp(pst_session, au8_buf, u32_rtcp_len);

            continue;
        }

        /* ================================================================
         * ⑤ 其他：SRTP 媒体（浏览器发的音频/视频）
         *
         * 第一版单向视频：浏览器不发媒体给我们，所以这里不会真的收到。
         * 关卡 9（双向音频）才需要真正 unprotect。
         * ================================================================ */
        pst_session->st_stats.u64_recv_total++;
        pst_session->st_stats.u64_recv_srtp++;

        (void)recvfrom(pst_session->s32_fd, au8_buf, sizeof(au8_buf), 0, NULL,
                       NULL);

        if (0u == (pst_session->st_stats.u64_recv_srtp % 100u))
        {
            WLOG(pst_session, "收到 %llu 个 SRTP 媒体包（第一版不解密）",
                 (unsigned long long)pst_session->st_stats.u64_recv_srtp);
        }
    }

    WLOG(pst_session, "收包线程退出");
    return NULL;
}

/* ============================ 发送线程 ============================ */

/**
 * @brief RTP 打包回调 —— ★ SRTP 加密就插在这里
 *
 * @param p_ctx       webrtc_session
 * @param pu8_packet  明文 RTP 包（含 12 字节头）
 * @param u32_size    长度
 * @param s32_marker  marker 位（本帧最后一包）
 *
 * @return 0 成功；非 0 让打包中止
 *
 * ★★ 这是关卡 4（DTLS↔SRTP）与关卡 6（串联）的接缝：
 *    加密封装是【原地】的（libsrtp 在包尾追加 10 字节认证标签），
 *    所以缓冲区必须够大 —— RTP_MAX_PACKET_BYTES 已经预留了 144 字节。
 */
static int32_t on_rtp_packet(void *p_ctx, const uint8_t *pu8_packet,
                             uint32_t u32_size, int32_t s32_marker)
{
    webrtc_session_t *pst_session = (webrtc_session_t *)p_ctx;
    uint8_t           au8_buf[RTP_MAX_PACKET_BYTES];
    uint32_t          u32_len = u32_size;
    uint16_t          u16_seq;
    int32_t           s32_ret;
    /* ★ 本包用的 twcc 序号（必须在回调内取，见下方长注释）*/
    uint16_t          u16_saved_twcc_seq = 0xFFFFu;

    /* ---- 边界检查（防御性：rtp_h264 保证不会超，但便宜）---- */
    if (u32_size > RTP_MAX_PACKET_BYTES)
    {
        WLOG(pst_session, "RTP 包超长：%u > %u", (unsigned)u32_size,
             (unsigned)RTP_MAX_PACKET_BYTES);
        pst_session->st_stats.u64_send_errors++;
        return -1;
    }

    /* ★ 还没握手完 —— 不发明文！
     *   发明文的话浏览器会当成垃圾包丢弃，而且暴露了媒体内容。
     *   这里直接丢弃，等 DTLS 完成。*/
    if (NULL == pair_acquire(pst_session))
    {
        return 0;
    }

    /* ---- 取序号（RTP 序列号在包头第 2~3 字节，大端）---- */
    u16_seq = (uint16_t)(((uint16_t)pu8_packet[2] << 8) |
                         (uint16_t)pu8_packet[3]);

    /* ★ NACK 排障：记录"最新已发 seq"，用于计算"请求 seq 落后多少"。
     *   ⚠️ 注意这里是【明文】包的 seq —— 与浏览器 NACK 里 PID 同一个空间
     *     （RTP 头不加密）。*/
    pst_session->st_stats.u32_last_sent_seq = (uint32_t)u16_seq;

    /* ★ 拷贝到本地缓冲 —— 因为 srtp_session_protect 是【原地】修改，
     *   不能改调用方（rtp_h264）的缓冲（那是栈上的复用缓冲）。*/
    memcpy(au8_buf, pu8_packet, u32_size);

    /* ================================================================
     * ★★ 关卡 9：先加密（加密后才是最终线路字节）
     *
     * ⚠️⚠️ 顺序说明（对比关卡 7）：
     *
     *   关卡 7 的顺序是「存明文进 NACK 缓冲 → 加密 → 立即发送」。
     *   关卡 9 变成「加密 → 入 pacer 队列」，
     *   而 NACK 缓冲**仍然存明文**（重传时自己重新加密）。
     *
     *   ★ 为什么 NACK 缓冲仍存明文（关卡 7 已详述，这里重申）：
     *     密文不能重发 —— 同 SEQ 加密两次 IV 不同。
     *
     *   ★ 为什么入 pacer 队列的是**密文**（而不是明文）：
     *     因为 pacer 是"延迟发送"，如果存明文，那么 pacer 出队时才加密，
     *     加密顺序（包计数器的消耗顺序）就与**发送顺序**不一致了 ——
     *     而 SRTP 的包计数器是按"加密调用顺序"递增的，
     *     它必须与线路上的 SEQ 顺序一致，否则接收端的
     *     重放窗口/ROC 推算会错乱。
     *     → **先加密再排队**，保证"加密顺序 == 发送顺序"。
     * ================================================================ */
    if (0 != srtp_encrypt_packet(pst_session, au8_buf, &u32_len,
                                sizeof(au8_buf)))
    {
        return -1;
    }

    /* ================================================================
     * ★★★ 关卡 9：把「twcc 序号 → 出发时刻 + 字节数」记进发送记录表
     *
     * ⚠️⚠️ 为什么必须在**回调内部**（也就是现在）取 twcc 序号：
     *
     *   `rtp_packetizer` 在**回调成功返回后**才递增 `u16_twcc_seq`。
     *   所以回调期间读到的就是"**本包**用的序号"。
     *   一旦出了回调，序号已经变成"下一个"了 → 记录全错位一格。
     *
     *   ⚠️ 错位一格的后果（极端隐蔽）：
     *     每个包的 (出发时刻, 字节数) 都挂在**后一个包的序号**上。
     *     而 TWCC 反馈里的到达时刻是对的（浏览器按真实序号报）——
     *     于是算梯度时 `出发` 与 `到达` 配错了对，
     *     Δd 里混入了"包大小/帧内位置"的差异 → **虚假的拥塞信号**
     *     → 码率被无端压低。而**没有任何报错**，
     *     统计上 `send_hist_miss` 也是 0（因为序号都在表里）。
     *     → 只能靠"码率表现不正常"来发现，极难定位。
     *
     * ★ 记录大小用 `u32_len`（**加密后**的长度，含 SRTP 认证标签 10 字节）
     *   而不是 `u32_size`（明文长度）。
     *   理由：接收码率统计的是"**链路真实承载**了多少字节"，
     *   而链路上跑的是加密后的包（RTP 头 + 载荷 + 10 字节标签）。
     *   用明文长度会系统性偏低约 0.8%（对 1200 字节包），
     *   虽小但没必要引入误差。
     * ================================================================ */
    u16_saved_twcc_seq =
        rtp_packetizer_get_last_twcc_seq(&pst_session->st_packetizer);

    /* ================================================================
     * ★★ 关卡 9：入 pacer 队列（若有 pacer），否则直接发
     *
     * ⚠️ 关键：入队【成功】之后才写 NACK 缓冲。
     *
     *   为什么顺序重要：
     *     如果先写 NACK 缓冲、再入队，而队列满了（丢包），
     *     那么 NACK 缓冲里就留下一条"发过但从未真正上线"的记录。
     *     后果：浏览器永远不会请求这个包（它从没出现过，不进接收窗口），
     *     但如果序号恰好被后续 NACK 的 BLP 覆盖到，
     *     我们会"重传"一个从未发过的包 —— 浪费带宽且统计混乱
     *     （`nack_retransmitted` 涨了但画面没变化）。
     *
     *   ★ 所以：**入队成功 = 真的会上线，此时才登记 NACK 缓冲**。
     * ================================================================ */
    if (NULL != pst_session->pst_pacer)
    {
        if (0 != gcc_pacer_enqueue(pst_session->pst_pacer, au8_buf, u32_len,
                                   s32_marker))
        {
            /* ★ 队列满被丢弃（返回 -1）或参数错（-2）——
             *   这个包【从未上线】，所以不登记 NACK 缓冲。*/
            pst_session->st_stats.u64_pacer_dropped++;
            return 0;       /* ★ 返回 0：不让打包中止（丢一个包比丢整帧好）*/
        }

        if (NULL != pst_session->pst_nack_buf)
        {
            (void)nack_buffer_put(pst_session->pst_nack_buf, u16_seq,
                                  pu8_packet, u32_size);
        }

        return 0;           /* ★ 实际 sendto 由 pacer 线程稍后做 */
    }

    /* ---- 没有 pacer（BWE 未启用）→ 保持关卡 6/7 的行为：立即发 ---- */
    if (NULL != pst_session->pst_nack_buf)
    {
        (void)nack_buffer_put(pst_session->pst_nack_buf, u16_seq, pu8_packet,
                              u32_size);
    }

    /* ★★★ 无 pacer 时，"入队" 与 "发送" 是同一个时刻 ——
     *   所以在这里记录 departure 是正确的（见 pacer_send_cb 的说明）。
     *   ⚠️ 这里只能记 twcc 序号，因为发送时刻就是现在。*/
    if (0xFFFFu != u16_saved_twcc_seq)
    {
        gcc_send_history_add(&pst_session->st_send_history, u16_saved_twcc_seq,
                             gcc_now_us(), u32_len);
    }

    s32_ret = sendto_encrypted(pst_session, au8_buf, u32_len);
    (void)s32_ret;      /* ★ 不为单包失败中止整帧（见 sendto_encrypted 说明）*/

    return 0;
}

/* ============================ 发送线程 ============================ */

/**
 * @brief 视频发送线程（取帧 → 打包 → 加密 → 入 pacer）
 *
 * @note ★ 关卡 10 起，**音频不走这个线程** ——
 *          音频由采集线程在 `on_audio_pcm_frame()` 里直接发送
 *          （见那里的说明：音频是 20ms 硬节拍，不能被视频取帧阻塞）。
 */
static void *send_thread(void *p_arg)
{
    webrtc_session_t *pst_session = (webrtc_session_t *)p_arg;
    char              asz_thread_name[16];

    (void)snprintf(asz_thread_name, sizeof(asz_thread_name), "wrtc_tx");
    (void)pthread_setname_np(pthread_self(), asz_thread_name);

    WLOG(pst_session, "发送线程已启动（等 DTLS 握手完成）");

    while (0 != atomic_load(&pst_session->s32_send_live))
    {
        stream_frame_t *pst_frame;
        int32_t         s32_pkt_count;

        /* ================================================================
         * ★★ 关卡 9：应用 GCC 算出的新码率（如果有变化）
         *
         * ★ 为什么在这里做（而不是在收包线程里直接调）：
         *     `video_encoder_set_bps()` 是**重操作** ——
         *     会重建码率控制状态，可能触发一次 IDR。
         *     在收包线程里做会阻塞收包 → TWCC 反馈处理变慢
         *     → BWE 的反应变慢 → **反过来加剧拥塞**（恶性循环）。
         *
         *   ★ 放在这个位置的额外好处：
         *     它在「取帧之前」，也就是两帧之间的空隙 ——
         *     改码率不会打断正在进行的打包（时间戳/序号不会错乱）。
         *
         *   ⚠️ 只在标志被置位时才查，不引入每轮开销。*/
        if (0 != atomic_exchange(&pst_session->s32_bps_dirty, 0))
        {
            uint32_t u32_new_bps = pst_session->u32_last_gcc_bps;

            if ((u32_new_bps != pst_session->u32_applied_bps) &&
                (NULL != pst_session->st_cfg.fn_apply_bitrate))
            {
                int32_t s32_ret = pst_session->st_cfg.fn_apply_bitrate(
                    pst_session->st_cfg.p_bps_user, u32_new_bps);

                if (0 == s32_ret)
                {
                    pst_session->u32_applied_bps = u32_new_bps;
                    pst_session->st_stats.u64_gcc_bps_changes++;

                    /* ★ 限流日志（码率变化在稳态下不该频繁）*/
                    if (0u == (pst_session->st_stats.u64_gcc_bps_changes % 5u))
                    {
                        WLOG(pst_session,
                             "GCC 码率 → %u kbps（收 %u kbps，丢包 %.1f%%，"
                             "状态 %s）",
                             (unsigned)(u32_new_bps / 1000u),
                             (unsigned)(gcc_rate_get_recv_bps(
                                            &pst_session->st_rate) /
                                        1000u),
                             gcc_rate_get_loss(&pst_session->st_rate) * 100.0,
                             gcc_rate_state_name(pst_session->st_rate.e32_state));
                    }
                }
                else
                {
                    /* ⚠️ 失败不重试（下一轮 BEW 变了会再置标志）——
                     *    但**不能更新 u32_applied_bps**，否则会误以为已生效
                     *    而不再重试同一个值。*/
                    WLOG(pst_session, "应用码率 %u kbps 失败（%d）",
                         (unsigned)(u32_new_bps / 1000u), s32_ret);
                }
            }
            else
            {
                /* 值没变（或没有回调）—— 直接记下，避免下一轮再查 */
                pst_session->u32_applied_bps = u32_new_bps;
            }
        }

        /* ---- 没握手完不发媒体 ---- */
        if (NULL == pair_acquire(pst_session))
        {
            (void)poll(NULL, 0u, 100);      /* 睡 100ms，别空转烧 CPU */
            continue;
        }

        /* ---- 取帧 ---- */
        pst_frame = stream_queue_get(pst_session->st_cfg.pst_stream_queue,
                                     pst_session->u64_next_sequence,
                                     WEBRTC_FETCH_TIMEOUT_MS);
        if (NULL == pst_frame)
        {
            continue;       /* 超时：没新帧 */
        }

        /* ================================================================
         * ★ 关键帧同步（与 rtsp_sender.c 完全一样的逻辑）
         *
         * 从 P 帧起播 → 解码器无法建立参考 → **永久黑屏**。
         * 这是"连上了但黑屏"最常见的原因之一。
         * ================================================================ */
        if (0 != pst_session->b_waiting_keyframe)
        {
            if (0 == pst_frame->is_key)
            {
                pst_session->u64_next_sequence = pst_frame->sequence + 1u;
                stream_queue_release(pst_session->st_cfg.pst_stream_queue,
                                     pst_frame);
                pst_session->st_stats.u64_frames_dropped_no_key++;
                continue;
            }

            pst_session->b_waiting_keyframe = 0;
            WLOG(pst_session, "✅ 等到关键帧（sequence=%llu），开始推流",
                 (unsigned long long)pst_frame->sequence);

            (void)pthread_mutex_lock(&pst_session->st_lock);
            pst_session->en_state = WEBRTC_STATE_STREAMING;
            (void)pthread_mutex_unlock(&pst_session->st_lock);
        }

        /* ---- 打包（内部会对每个包回调 on_rtp_packet → SRTP 加密 → 发送）---- */
        /* ================================================================
         * ★★★ 必须用【真实采集 PTS】设 RTP 时间戳，不能用合成时间戳
         *
         * ⚠️⚠️ 这里原来调的是 `rtp_packetizer_advance_timestamp()`，
         *   它按【固定 fps】合成时间戳：
         *
         *       frame_count++;
         *       timestamp = frame_count * 90000 / fps;    // fps 恒为 30
         *
         *   ★ 致命后果：时间戳的推进速度【与真实时间无关】，
         *     只与"发了多少帧"有关。一旦摄像头帧率变化，就出问题：
         *
         *       摄像头降到 7.1 fps（ISP 在暗光下自动延长曝光）
         *         → 真实过了 1/7.1 秒，而时间戳只走 1/30 秒
         *         → ★ 时间轴每秒落后 1 - 7.1/30 = 0.762 秒
         *
         *     ★ 而这个落后【只增不减】：fps 上限就是 30，
         *       一旦落后就永远追不回来。
         *
         *   ★★ 实测症状（本次排障追了很久）：
         *     Chrome 的 `jitterBufferTargetDelay` 涨到 **474 秒**，
         *     `framesDropped` 占 66%，而板子侧一切正常：
         *     30fps / 8Mbps / pacer 零丢弃 / 网络零丢包。
         *     ⚠️ 因为帧【都到位了】，只是时间轴偏了 474 秒。
         *
         *   ★ 为什么"刷新就好"：重建会话 → frame_count 归零 →
         *     时间轴偏移清零。但根因没除，下次帧率再变又会出现。
         *
         *   ★★ 修法：改用帧自带的 `pts_us` ——
         *     它来自 V4L2 驱动的 buffer 时间戳（真实采集时刻），
         *     所以【帧率怎么变都不影响时间轴的准确性】。
         *
         *   ⚠️ `set_timestamp()` 的语义是【绝对时间戳】（直接从 us 换算），
         *     不是增量 —— 而且它内部"仅在变化时更新"，
         *     天然保证同一帧的多个分片共用同一时间戳（否则解不出帧）。
         *
         *   ⚠️ 保留 `rtp_packetizer_advance_timestamp()` 不动 ——
         *     RTSP 路径（rtsp_sender.c）还在用它。
         *     它那边是否有同样问题需要单独评估（本次不扩大改动面）。
         * ================================================================ */
        (void)rtp_packetizer_set_timestamp(&pst_session->st_packetizer,
                                          pst_frame->pts_us);

        s32_pkt_count = rtp_packetize_frame(&pst_session->st_packetizer,
                                            pst_frame->data, pst_frame->size,
                                            on_rtp_packet, pst_session);
        if (s32_pkt_count < 0)
        {
            WLOG(pst_session, "打包失败（帧 %u 字节）", pst_frame->size);
            pst_session->st_stats.u64_send_errors++;
        }
        else
        {
            pst_session->st_stats.u64_frames_sent++;
        }

        pst_session->u64_next_sequence = pst_frame->sequence + 1u;
        stream_queue_release(pst_session->st_cfg.pst_stream_queue, pst_frame);
    }

    WLOG(pst_session, "发送线程退出（帧=%llu 包=%llu 字节=%llu）",
         (unsigned long long)pst_session->st_stats.u64_frames_sent,
         (unsigned long long)pst_session->st_stats.u64_packets_sent,
         (unsigned long long)pst_session->st_stats.u64_bytes_sent);

    return NULL;
}

/* ============================ 关卡 10：音频发送路径 ============================ */

/**
 * @brief 对明文音频 RTP 包做 SRTP 加密（★ 用**音频专用**的 SRTP 会话）
 *
 * @return 0 成功；-1 失败
 *
 * @note ★★ 与 `srtp_encrypt_packet()`（视频）的唯一区别：
 *         用 `pst_pair_audio->pst_send` 而不是 `pst_pair->pst_send`。
 *
 *       ⚠️⚠️ 为什么不能共用视频那个会话：
 *          `srtp_session_create()` 是 **ssrc_specific** 策略 ——
 *          SSRC 参与密钥流计算，libsrtp 会校验包里的 SSRC 是否匹配。
 *          音频包的 SSRC 与视频不同 → 用视频会话加密会**直接失败**
 *          （返回 -1，日志刷 "SRTP 加密失败"）。
 *
 *       ★ 但两者共用**同一把锁** `st_srtp_send_lock`：
 *         虽然它们是不同的 libsrtp 上下文（各自内部的包计数器独立），
 *         但共用锁能简化"加密顺序与线路顺序一致"的推理 ——
 *         代价是极小量的争用（音频才 50 包/秒）。
 *         ★ 更重要的理由：**避免锁顺序问题**。
 *           如果音频用另一把锁，就可能出现
 *           "A 持视频锁等音频锁 / B 持音频锁等视频锁" 的死锁场景
 *           （虽然当前代码路径不会，但引入第二把锁就埋下了隐患）。
 */
static int32_t srtp_encrypt_audio_packet(webrtc_session_t *pst_session,
                                         uint8_t *pu8_buf, uint32_t *pu32_len,
                                         uint32_t u32_cap)
{
    dtls_srtp_pair_t *pst_pair;
    int32_t           s32_ret;

    /* ★ 读 pst_pair_audio 也要在 st_pair_lock 下（与视频 pair 同一把锁）——
     *   它会被 HTTP 线程（handle_offer）换成 NULL / 新对象。*/
    (void)pthread_mutex_lock(&pst_session->st_pair_lock);
    pst_pair = pst_session->pst_pair_audio;
    (void)pthread_mutex_unlock(&pst_session->st_pair_lock);

    if (NULL == pst_pair)
    {
        return -1;      /* 还没握手完 / 音频未建会话 */
    }

    (void)pthread_mutex_lock(&pst_session->st_srtp_send_lock);
    s32_ret = srtp_session_protect(pst_pair->pst_send, pu8_buf, pu32_len,
                                   u32_cap);
    (void)pthread_mutex_unlock(&pst_session->st_srtp_send_lock);

    if (0 != s32_ret)
    {
        /* ⚠️ 常见原因：SSRC 不匹配（用了视频的会话/键）、容量不足。
         *    限流日志 —— 音频 50 包/秒，失败会刷得很快。*/
        if (0u == (pst_session->u64_audio_send_errors % 100u))
        {
            WLOG(pst_session, "音频 SRTP 加密失败：%s (%d)",
                 srtp_session_strerror(s32_ret), s32_ret);
        }
        pst_session->u64_audio_send_errors++;
        return -1;
    }

    return 0;
}

/**
 * @brief 发送一个【已加密】的音频包（直接 sendto，★ 不过 pacer）
 *
 * @note ★★ 为什么音频**不走 pacer**（与重传同样的理由）：
 *
 *   ① 音频码率极低（32 kbps vs 视频 4 Mbps）——
 *      对拥塞几乎没有贡献，不需要被"摊平"。
 *
 *   ② ★ 更关键：`gcc_pacer_t` 是**简单的令牌桶 FIFO，没有优先级**。
 *      音频包排进视频队列后，前面可能压着几十个视频包
 *      （一帧 IDR 就有 111 个分片）→ 音频要等几十毫秒才发出去
 *      → **直接毁掉"低延迟音频"这个核心价值**。
 *      20ms 一帧的音频延迟超过 40ms 就已经能听出来了。
 *
 *   ③ 音频本身是**天然均匀**的（每 20ms 一帧），
 *      不需要 pacer 帮它均匀 —— pacer 存在的意义是
 *      "把编码器吐出的突发摊平"，而采集（ALSA 定时读）本来就是匀速的。
 *
 *   ★ 所以直接 sendto。代价是音频包不进入 `st_send_history`
 *     （不发 twcc 标记）→ 浏览器的接收码率统计里会少掉音频那部分。
 *     ⚠️ 但这个偏差很小（32k/4000k = 0.8%），且是**系统性偏低**
 *        （GCC 会略微保守，安全方向）。
 *     ★ 若将来要精确，就给音频包也打 twcc 标记 + 记 send_history ——
 *       那时要注意 `st_send_history` 的加锁（现在它假定单线程访问）。
 */
static int32_t sendto_audio_encrypted(webrtc_session_t *pst_session,
                                      const uint8_t *pu8_buf, uint32_t u32_len)
{
    ssize_t ssize_sent;

    if (0 == pst_session->b_has_peer)
    {
        return 0;       /* 还不知道往哪发 —— 无害 */
    }

    ssize_sent = sendto(pst_session->s32_fd, pu8_buf, u32_len, 0,
                        (struct sockaddr *)&pst_session->st_peer,
                        (socklen_t)sizeof(pst_session->st_peer));

    if (ssize_sent < 0)
    {
        /* ★ 与视频路径同样的处理：不因单包失败退出线程。
         *   ⚠️ 也**不**在这里摘 peer —— 视频路径会做，
         *      音频跟着走即可（避免两条路径竞争修改同一状态）。*/
        pst_session->u64_audio_send_errors++;
        return -1;
    }

    pst_session->u64_audio_packets++;
    pst_session->u64_audio_bytes += (uint64_t)u32_len;

    return 0;
}

/**
 * @brief RTP 打包回调（音频）—— 加密就在这里
 *
 * @param p_ctx      webrtc_session
 * @param pu8_packet 明文 RTP 包（Opus 载荷）
 * @param u32_size   长度
 * @param s32_marker marker 位（音频恒 0，见 rtp_opus.h）
 *
 * @return 0 成功；非 0 让打包中止
 */
static int32_t on_rtp_audio_packet(void *p_ctx, const uint8_t *pu8_packet,
                                   uint32_t u32_size, int32_t s32_marker)
{
    webrtc_session_t *pst_session = (webrtc_session_t *)p_ctx;
    uint8_t           au8_buf[RTP_MAX_PACKET_BYTES];
    uint32_t          u32_len = u32_size;

    (void)s32_marker;

    /* ---- 边界检查 ---- */
    if (u32_size > RTP_MAX_PACKET_BYTES)
    {
        WLOG(pst_session, "音频 RTP 包超长：%u > %u", (unsigned)u32_size,
             (unsigned)RTP_MAX_PACKET_BYTES);
        pst_session->u64_audio_send_errors++;
        return -1;
    }

    /* ★ 还没握手完 —— 不发明文（与视频同样的理由：暴露媒体内容）。*/
    if (NULL == pair_acquire(pst_session))
    {
        return 0;
    }

    /* ★ 拷贝到本地缓冲 —— srtp_session_protect 是**原地**修改，
     *   不能改调用方（rtp_opus 用的是栈上复用缓冲）。*/
    (void)memcpy(au8_buf, pu8_packet, u32_size);

    if (0 != srtp_encrypt_audio_packet(pst_session, au8_buf, &u32_len,
                                      sizeof(au8_buf)))
    {
        return -1;
    }

    /* ================================================================
     * ⚠️ 音频**不**登记 send_history（方案 B）
     *
     * ★★ 这里曾经登记过 —— 当时音频包带 twcc 序号，
     *    不登记就会让 `send_hist_miss` 暴涨（实测 54736）。
     *    但那个修法治标：**真正的病根是"音频不该参与视频的 BWE"**。
     *
     * → 现在音频包不带 twcc 扩展（见 audio_start 里的长注释），
     *   所以这里**没有序号可登记**，也不需要登记。
     *
     * ★ 为什么不能在"音频不带 twcc"之后还留着这段：
     *     `rtp_packet_extract_twcc_seq()` 会返回 0xFFFF（没有扩展），
     *     判断会跳过 —— 功能上无害，但**留着它会误导读者**
     *     以为"音频参与 TWCC"。删掉比"留着一段永不执行的代码"清晰。
     * ================================================================ */

    if (0 != sendto_audio_encrypted(pst_session, au8_buf, u32_len))
    {
        pst_session->u64_audio_send_errors++;
        return -1;
    }

    pst_session->u64_audio_packets++;
    pst_session->u64_audio_bytes += (uint64_t)u32_len;

    return 0;
}

/**
 * @brief ★★★ 音频采集回调（在 audio_capture 的采集线程里执行）
 *
 * @param p_user       webrtc_session
 * @param pi16_pcm     PCM 数据（恰好 320 样本，mono int16）
 * @param u32_samples  样本数（恒为 320）
 * @param u64_pts_us   采集时刻（CLOCK_MONOTONIC 微秒）
 *
 * @note ★★★ 数据流（全部在本函数内完成）：
 *
 *   ```
 *   ALSA ──► 环形缓冲 ──► [本回调] ──► Opus 编码 ──► RTP 打包
 *                                        │              │
 *                                        │              └─► 回调加密+发送
 *                                        └─► 失败则丢帧（计数）
 *   ```
 *
 * @note ⚠️⚠️ 这是**实时线程**，必须尽快返回：
 *         ALSA 的硬件缓冲只有 80ms（4 × 20ms），
 *         本函数耗时超过 80ms 就会 overrun（丢音）。
 *         → 所以这里【不做】任何日志（除非错误）、不做内存分配、
 *           不做阻塞 IO。（Opus 编码 ~0.5ms + 加密 ~0.02ms，绰绰有余。）
 *
 * @note ★ 为什么要检查 `b_audio_enabled`：
 *         采集线程可能在"offer 收到但 DTLS 未完成"或
 *         "会话已被新 offer 重置"的状态下运行。
 *         这时不该编码（白烧 CPU），也不该发送（没密钥）。
 *         ⚠️ 但**仍然要读走 ALSA 数据**（不读会 overrun），
 *            所以只是跳过编码/发送，不 return 前忘了消费数据 ——
 *            实际上数据已经由框架读进来了，这里直接返回即可。
 */
/**
 * @brief ★★★ 采集回调（**进程级单例**，在采集线程里执行）
 *
 * @note ★★ 关卡 10 关键设计：**编码一次，广播给所有会话**
 *
 *   ⚠️ 为什么是这个结构（而不是"每会话一个采集"）：
 *      ALSA 设备是**全局唯一的硬件资源** —— 每个会话各开一个必然
 *      `Device or resource busy`（实测：第二个客户端开始就没声音了）。
 *
 *  ★ 流程：
 *      ① Opus 编码（**只做一次** —— 这是最贵的部分，A7 上约 2~5% CPU）
 *      ② 遍历会话链表，逐会话做 RTP 打包 + SRTP + sendto
 *
 *  ★ 附带好处：所有客户端听到的音频**完全同步**（同一个 PCM 帧、
 *    同一个编码结果），不会因为各自独立采集而出现相位差。
 *
 * @param p_user  ★ 未使用（单例不属于任何会话；保留参数是为了
 *                  与 audio_capture_cb_t 的签名兼容）
 */
static void on_audio_pcm_frame(void *p_user, const int16_t *pi16_pcm,
                               uint32_t u32_samples, uint64_t u64_pts_us)
{
    uint8_t  au8_opus[AUDIO_OPUS_MAX_PACKET_BYTES];
    uint32_t u32_opus_len = 0u;
    int32_t  s32_ret;
    webrtc_session_t *pst_cur;

    (void)p_user;       /* ★ 单例回调，不绑定任何会话 */
    (void)u64_pts_us;   /* ★ 音频不用 pts（见下方长注释）*/

    /* ---- 边界：帧长必须是 320（audio_capture 保证，防御性检查）---- */
    if (AUDIO_OPUS_FRAME_SAMPLES != u32_samples)
    {
        return;
    }

    /* ================================================================
     * ⓪ ===[新增] 降噪状态快照（★ 用于从外部验证降噪真的在跑）
     *
     * ⚠️ 为什么需要它 —— 实测踩过的坑：
     *   降噪曾被**静默关闭**（配置结构被 memset 清零 → enable=0），
     *   而初始化日志照打"已就绪"，从日志完全看不出来。
     *   用户反馈"跟之前基本没区别"，而日志毫无提示。
     *
     *   ★ 于是这里每帧记录降噪模块的真实计数，
     *     通过 /api/webrtc/status 暴露出去 ——
     *     只要 ns_frames 在涨，就是**硬证据**降噪真的在处理。
     * ================================================================ */
    {
        static uint64_t s_u64_last_ns = 0u;
        audio_ns_stats_t st_ns;

        if ((NULL != g_st_audio.pst_cap) &&
            (0 == audio_capture_get_ns_stats(g_st_audio.pst_cap, &st_ns)))
        {
            g_st_audio.u64_ns_frames = st_ns.u64_frames;
            s_u64_last_ns = st_ns.u64_frames;
        }
        else
        {
            /* 降噪器没建起来 —— 明确记 0，不要伪装成"在工作" */
            g_st_audio.u64_ns_frames = 0u;
        }
        (void)s_u64_last_ns;
    }

    /* ================================================================
     * ① Opus 编码（★ 只做一次，所有会话共用结果）
     * ================================================================ */
    s32_ret = audio_opus_encode(g_st_audio.pst_enc, pi16_pcm, au8_opus,
                                (uint32_t)sizeof(au8_opus), &u32_opus_len);
    if (AUDIO_OPUS_OK != s32_ret)
    {
        g_st_audio.u64_enc_errors++;
        return;
    }

    /* ================================================================
     * ② 遍历会话，逐会话打包 + 发送
     *
     * ⚠️⚠️ 锁的边界（★ 这里最容易写出性能问题或死锁）：
     *
     *   持 `st_lock` 期间**只做"取下一个节点的指针"** ——
     *   实际的 RTP 打包 / SRTP 加密 / sendto 都在**解锁之后**做。
     *
     *   ⚠️ 若持锁发送：
     *     · `sendto` 可能阻塞（网卡队列满）→ 采集线程被拖住
     *       → ALSA 硬件缓冲溢出 → **所有客户端一起卡顿**
     *     · `srtp_session_protect` 内部还有 `st_srtp_send_lock`，
     *       嵌套持锁有死锁风险（虽然顺序固定，但没必要冒险）
     *
     *   ★ 代价：遍历期间会话可能被销毁 ——
     *     所以这里用"取指针 → 解锁 → 用"的方式，
     *     并依赖 `b_audio_enabled` 标志在销毁时被清零（见 audio_destroy）。
     *     ⚠️ 严格说仍有理论窗口（与项目其它地方的务实取舍一致），
     *        彻底解决需要引用计数 —— 第一版不做。
     * ================================================================ */
    (void)pthread_mutex_lock(&g_st_audio.st_lock);

    for (pst_cur = g_st_audio.pst_head; NULL != pst_cur;
         pst_cur = pst_cur->pst_next_audio)
    {
        int32_t s32_pack_ret;

        /* ---- 该会话还没握手完 / 已禁用 → 跳过 ---- */
        if (0 == pst_cur->b_audio_enabled)
        {
            continue;
        }

        /* ================================================================
         * RTP 打包 + 加密 + 发送
         *
         * ★★★ 关于时间戳（★ 与视频的**关键差异**，务必理解）：
         *
         *   视频侧：用帧自带的 `pts_us`（真实采集时刻）设时间戳 ——
         *           因为**帧率会变**（ISP 自动曝光），
         *           按固定 fps 合成的时间戳会与真实时间脱节。
         *
         *   音频侧：**不用 pts_us**，而是让 `rtp_opus_pack_frame()`
         *           内部**按帧递增 960**。
         *
         *   ⚠️ 为什么两者不同（这不是"没学到视频的教训"）：
         *
         *     · 音频帧长**恒定 20ms** → 960/帧 就是精确的时间轴
         *     · 音频是**等时信号**，必须严格等距 ——
         *       反而**不能**跟着 wall clock 的调度抖动走
         *       （否则接收端抖动缓冲会误判为网络抖动）
         *     · 视频帧间隔本来就不等（帧率可变），所以必须用真实时刻
         *
         *   ★ 约束不同 → 正确答案不同。
         *     两者共同的**原则**是："时间戳必须反映真实的媒体时间轴"。
         *     对视频那是"采集时刻"，对音频那是"样本计数"。
         *
         *   ⚠️ 若将来启用 DTX（静音停发），这里必须改成
         *      "按实际跳过的帧数补时间戳" —— 否则静音一段后时间戳会落后。
         *      （`u64_pts_us` 参数就是为那时留的。）
         *
         * ⚠️ 注意 `st_opus` 是**每会话一个**（各自 seq/SSRC/timestamp）——
         *    这正是"打包每会话独立"的体现。
         *    ★ 但 twcc 序号是**全局共享**的（transport-cc 是 per-transport），
         *      那个分配器在 session 里，指向同一个 `st_twcc`。
         * ================================================================ */
        s32_pack_ret = rtp_opus_pack_frame(&pst_cur->st_opus, au8_opus,
                                           u32_opus_len,
                                           on_rtp_audio_packet, pst_cur);
        if (RTP_OPUS_OK != s32_pack_ret)
        {
            pst_cur->u64_audio_send_errors++;
        }
    }

    (void)pthread_mutex_unlock(&g_st_audio.st_lock);

    g_st_audio.u64_frames_out++;
}

/* ============================ 音频生命周期（单例） ============================ */

/**
 * @brief ★★★ 把本会话接入音频广播（首个会话时创建全局单例）
 *
 * @return 0 成功（或已经接入）；负数失败
 *
 * @note ★★ 设计要点（详见 audio_shared_t 的长注释）：
 *   · 采集 + 编码是**进程级单例**（ALSA 设备全局唯一）
 *   · 本函数只做"把会话挂进链表"，必要时才创建单例
 *
 * ⚠️ 幂等：重复调用安全（已在链表里就直接返回）。
 */
static int32_t audio_start(webrtc_session_t *pst_session)
{
    audio_capture_config_t st_cap_cfg;
    audio_opus_config_t    st_enc_cfg;
    int32_t                s32_need_create = 0;
    int32_t                s32_ret;
    webrtc_session_t      *pst_cur;

    if (NULL == pst_session)
    {
        return -1;
    }

    (void)pthread_once(&g_st_audio_once, audio_shared_init_once);

    (void)pthread_mutex_lock(&g_st_audio.st_lock);

    /* ---- ① 检查是否已经在链表里（幂等）---- */
    for (pst_cur = g_st_audio.pst_head; NULL != pst_cur;
         pst_cur = pst_cur->pst_next_audio)
    {
        if (pst_cur == pst_session)
        {
            /* ★ 已接入 —— 但要把标志置起（重新协商后可能被清过） */
            pst_session->b_audio_enabled = 1;
            (void)pthread_mutex_unlock(&g_st_audio.st_lock);
            return 0;
        }
    }

    /* ---- ② 需要创建单例吗？（第一个音频会话）---- */
    if (NULL == g_st_audio.pst_cap)
    {
        s32_need_create = 1;
    }

    /* ---- ③ 先挂链（★ 在创建采集之前挂，理由见下）----
     *
     * ⚠️ 顺序说明：如果在创建采集【之后】才挂链，
     *    那么采集线程可能在"已启动但未挂链"的窗口里回调 ——
     *    那时链表为空 → 采到的帧被静默丢弃（丢前几十毫秒音频）。
     *   先挂链则天然覆盖这个窗口。*/
    pst_session->pst_next_audio  = g_st_audio.pst_head;
    g_st_audio.pst_head         = pst_session;
    g_st_audio.s32_refs++;

    (void)pthread_mutex_unlock(&g_st_audio.st_lock);

    /* ================================================================
     * ④ 创建单例（若需要）—— ★ 在锁【外】做
     *
     * ⚠️ 为什么在锁外：`audio_capture_create()` 会打开 ALSA 设备
     *    （可能阻塞几十毫秒）+ 读 mixer。在持锁期间做会把
     *    采集线程（遍历链表）一起卡住 → 所有客户端音频卡顿。
     * ================================================================ */
    if (0 != s32_need_create)
    {
        audio_capture_t *pst_cap;
        audio_opus_t    *pst_enc;

        /* ---- 先建 Opus 编码器 ---- */
        (void)memset(&st_enc_cfg, 0, sizeof(st_enc_cfg));
        st_enc_cfg.u32_bitrate    = AUDIO_OPUS_DEFAULT_BITRATE;
        st_enc_cfg.s32_complexity = 5;      /* A7 上约 2~5% CPU */
        /* ★★ FEC 必须与 SDP 一致（SDP 里写了 useinbandfec=1）*/
        st_enc_cfg.s32_use_fec    = 1;
        st_enc_cfg.s32_use_dtx    = 0;

        pst_enc = audio_opus_create(&st_enc_cfg);
        if (NULL == pst_enc)
        {
            WLOG(pst_session, "⚠️ Opus 编码器创建失败 —— 无声音");
            goto fail_unlink;
        }

        /* ---- 再建 ALSA 采集 ---- *
         *
         * ⚠️ 传 NULL 作为回调的 user 参数 ——
         *    因为这是**单例**，不属于任何会话；
         *    回调里通过全局链表找到要发送的会话。*/
        (void)memset(&st_cap_cfg, 0, sizeof(st_cap_cfg));
        st_cap_cfg.s32_pga       = -1;      /* 默认 14（出厂 0 会几乎无声）*/
        st_cap_cfg.s32_volume    = -1;      /* 默认 255 */
        st_cap_cfg.s32_alc_on    = -1;      /* 默认关（开 ALC 会泵吸噪声）*/
        st_cap_cfg.s32_auto_gain = 1;

        /* ================================================================
         * ★★★ 录制增益：降 PGA 避免"录得太烫"
         *
         * ⚠️⚠️ 为什么改用【降 PGA】而不是软件衰减：
         *
         *   实测当前是 **PGA=14（模拟满档）+ 数字音量=255（满格）** 双满格：
         *       语音 p75 RMS = **-17.7 dBFS**
         *       绝对峰值     = **-5.6 dBFS**   ← 离 0dBFS 只剩 5.6dB
         *   而 VoIP 舒适区是 -26 ~ -20 dBFS ⇒ 偏烫 6~8 dB。
         *
         *   用户实测感受："电脑开到 30 音量就很吵"。
         *
         *   ★ 两种做法的**听感是等价的**（因为实测 PGA 与数字音量
         *     都让信号和底噪【同比例】变化 —— SNR 恒定，见 audio_ns.h）。
         *     但「降 PGA」有一个决定性优势：
         *
         *     ★★ **模拟余量（headroom）** ——
         *       软件衰减是在**已经录进来之后**降电平；
         *       若说话人嗓门大、信号在 ADC 处就**撞到满量程**，
         *       削波已经发生，**软件衰减救不回来**（信息已丢失）。
         *       降 PGA 是让 ADC **根本不削波** —— 这是根本治法。
         *
         *   ⚠️ 但 PGA 不能无脑降：它是**每档 3dB**（实测 0→-66dBFS、
         *      6→-56dB、10→-44dB、14→-32dB），降到太低会让
         *      有效位数变少（量化噪声相对变大）。
         *
         * ★ 默认值 **PGA=10** —— **用户实测选定**（2026-09-21）
         *
         *   试听过程（每档降 6dB，用户逐个听）：
         *     PGA=14（原始）→ "电脑开到 30 音量就很大声音，偏吵了"
         *     PGA=12        → 用户认为降 6dB 不够
         *     **PGA=10**    → **"10 我觉得已经很合理了"** ✅
         *
         *   ★ 注意 **PGA=10 比"按 VoIP 标准算出的 6dB"更激进**：
         *     我当时按"语音 p75 到 -24 dBFS"算出只需降 6dB（PGA=12），
         *     但用户要的是**实际听感舒适**，而不是符合某个标准。
         *     ⇒ 结论：**听感目标要由人定，公式只用于起步估算**；
         *       所以这个参数做成了环境变量（便于试），默认值取实测结果。
         *
         *   预期电平：语音 p75 ≈ -29.7 dBFS，峰值 ≈ -17.6 dBFS
         *     ⇒ 留 **17.6 dB** 削波余量（很充裕，嗓门大也不会削）
         *
         * ---- 环境变量（保留作调试/换环境用）----------------------
         *   CAM_PGA=N          PGA 档位（0~14），默认 **10**
         *                      每档约 3dB；试听可用 8（更安静）/ 12 / 14
         *   CAM_VOLUME=N       数字音量（0~255），默认 **255**
         *                      实测每 count ≈ 0.5dB，用于微调
         *
         * ★ 为什么"主音量交给 PGA、数字音量保持满格"：
         *   实测两者对信号和底噪是**同比例**的（SNR 恒定）⇒ 对音质等价。
         *   但 PGA 在 ADC **之前**，降它能让 ADC 不削波；
         *   数字音量在 ADC **之后**，降它救不回已削的波。
         *   ⇒ **优先降 PGA，保留数字音量做微调余量。**
         * ================================================================ */
        {
            const char *psz_env;
            int32_t     s32_pga_want = 10;     /* ★ 默认 10 —— 用户实测选定 */

            psz_env = getenv("CAM_PGA");
            if (NULL != psz_env)
            {
                int32_t s32_v = atoi(psz_env);

                if ((s32_v >= 0) && (s32_v <= 14))
                {
                    s32_pga_want = s32_v;
                    WLOG(pst_session, "音频: 环境变量 CAM_PGA=%d 生效",
                         (int)s32_v);
                }
                else
                {
                    WLOG(pst_session,
                         "音频: ⚠️ CAM_PGA=%d 超出范围[0,14] —— 忽略，用默认 %d",
                         (int)s32_v, (int)s32_pga_want);
                }
            }

            st_cap_cfg.s32_pga = s32_pga_want;

            /* 数字音量：默认满格（它的作用是"在 PGA 定好的基础上微调"，
             * 而不是主音量 —— 主音量交给 PGA，因为 PGA 有模拟余量优势）*/
            psz_env = getenv("CAM_VOLUME");
            if (NULL != psz_env)
            {
                int32_t s32_v = atoi(psz_env);

                if ((s32_v >= 0) && (s32_v <= 255))
                {
                    st_cap_cfg.s32_volume = s32_v;
                    WLOG(pst_session, "音频: 环境变量 CAM_VOLUME=%d 生效",
                         (int)s32_v);
                }
                else
                {
                    WLOG(pst_session,
                         "音频: ⚠️ CAM_VOLUME=%d 超出范围[0,255] —— 忽略",
                         (int)s32_v);
                }
            }
        }

        /* ===[新增] 降噪 —— ★ 必须显式填，否则会被【静默关闭】！
         *
         * ⚠️⚠️ 这个坑实测踩过（用户反馈"跟之前基本没区别"）：
         *
         *   上面 `memset(0)` 会把 s32_denoise_on 清成 **0**，
         *   而 audio_capture 里只把【负数】当"用默认值"：
         *       if (st_cfg.s32_denoise_on < 0) { ... = 1; }
         *   于是 0 被当成"显式关闭" ⇒ audio_ns_process 走直通
         *   ⇒ **降噪器建了、日志打了、但一帧都没处理**。
         *
         *   ★ 教训：给【零初始化】的配置结构加"0 也有意义"的字段
         *     是危险的 —— 新增字段必须在本处显式赋值，
         *     否则默认行为会随实现改变。
         *
         *   ★ 所以我们同时做了两件事：
         *     ① 本处显式给值（下面几行）
         *     ② 把日志改成会直白说出"启用/未启用"（见 audio_ns.c）
         *        这样日志无法再"看着成功实则没生效"。
         *
         * ---- 环境变量（便于 A/B 试听，不用重编）----------------------
         *
         *   CAM_DENOISE_DB    抑制量 dB（正负都行，内部取负）
         *                     默认 **-40**（用户要求从 -25 提到 -40）
         *                     ★ 实测 -10 ~ -40 的效果差异**没有想象中大**，
         *                       但 -40 在"安静段"压制更彻底；
         *                       代价是语音可能略微发闷 —— **以听感为准**
         *   CAM_DENOISE_OFF   填 1 则【关闭降噪】（用于对比开关效果）
         *
         * ★ 为什么做成环境变量（而不是编译期常量）：
         *   试听是**主观判断**，必须能快速来回切换。
         *   每次改参数都重编 + 推板（~1 分钟）会让试听变得很烦，
         *   而"懒得试听"就会让调参停留在拍脑袋。*/
        {
            const char *psz_env;

            st_cap_cfg.s32_denoise_on = 1;    /* 1 = 开降噪 */

            /* 默认 -40（比原 -25 更激进，用户要求）*/
            st_cap_cfg.s32_denoise_db = -40;

            psz_env = getenv("CAM_DENOISE_DB");
            if (NULL != psz_env)
            {
                int32_t s32_v = atoi(psz_env);

                /* ★ 只接受合理范围，防止手滑写成 0 或 -9999：
                 *   0 会让代码走"用默认值"分支（而这正是我们要调的量），
                 *   -9999 会把语音一起削没。*/
                if ((s32_v <= -5) && (s32_v >= -60))
                {
                    st_cap_cfg.s32_denoise_db = s32_v;
                    WLOG(pst_session, "降噪: 环境变量生效 抑制=%d dB", (int)s32_v);
                }
                else
                {
                    WLOG(pst_session,
                         "降噪: ⚠️ CAM_DENOISE_DB=%d 超出合理范围[-5,-60]"
                         " —— 忽略，用默认 %d",
                         (int)s32_v, (int)st_cap_cfg.s32_denoise_db);
                }
            }

            psz_env = getenv("CAM_DENOISE_OFF");
            if ((NULL != psz_env) && (atoi(psz_env) != 0))
            {
                st_cap_cfg.s32_denoise_on = 0;
                WLOG(pst_session,
                     "降噪: ⚠️ 环境变量要求【关闭降噪】（CAM_DENOISE_OFF=%s）",
                     psz_env);
            }
        }

        pst_cap = audio_capture_create(&st_cap_cfg, on_audio_pcm_frame, NULL);
        if (NULL == pst_cap)
        {
            WLOG(pst_session, "⚠️ ALSA 采集创建失败 —— 视频不受影响，但无声音");
            audio_opus_destroy(pst_enc);
            goto fail_unlink;
        }

        /* ---- 装进单例（★ 持锁写，因为回调线程会读）---- */
        (void)pthread_mutex_lock(&g_st_audio.st_lock);
        g_st_audio.pst_cap = pst_cap;
        g_st_audio.pst_enc = pst_enc;
        (void)pthread_mutex_unlock(&g_st_audio.st_lock);
        /* ---- 启动采集线程 ---- */
        s32_ret = audio_capture_start(pst_cap);
        if (AUDIO_CAP_OK != s32_ret)
        {
            WLOG(pst_session, "⚠️ 采集线程启动失败（%d）—— 无声音", s32_ret);

            (void)pthread_mutex_lock(&g_st_audio.st_lock);
            g_st_audio.pst_cap = NULL;
            g_st_audio.pst_enc = NULL;
            (void)pthread_mutex_unlock(&g_st_audio.st_lock);

            audio_capture_destroy(pst_cap);
            audio_opus_destroy(pst_enc);
            goto fail_unlink;
        }

        WLOG(pst_session,
             "✅ 音频单例已启动（★ 进程级共享）：16000Hz 20ms "
             "Opus %u bps FEC=on",
             (unsigned)AUDIO_OPUS_DEFAULT_BITRATE);
    }

    /* ---- ⑤ 置启用标志（★ 放最后，确保一切就绪）---- */
    pst_session->b_audio_enabled = 1;

    /* ================================================================
     * ★★★ 音频 RTP 打包器初始化（★ 每会话一份，与采集成对比）
     *
     * ⚠️⚠️ 这一步在重构中漏过一次，症状极具说明性 —— 记下来：
     *
     *   漏了 rtp_opus_init() → `st_opus.u32_max_payload` 保持为 0
     *   （calloc 出来的结构体）→ 打包时被判"载荷过大"：
     *
     *       音频RTP: 载荷过大 80 > 0        ← 实测日志，每 20ms 一条
     *
     *   ★ 后果：**所有音频包都被丢弃**，而视频完全正常。
     *     浏览器收到 audio track（SDP 协商成功）但一个音频包都没有
     *     → 页面上的音频统计全是 `—`，而"连接已建立"看起来一切正常。
     *
     *   ★ 为什么值得记：这类"忘了 init → 结构体字段是 0 → 静默拒绝"
     *     的错误，症状取决于那个字段的语义（这里是"载荷上限 0"），
     *     而报错信息（"载荷过大 80 > 0"）看起来像是"包太大"，
     *     第一反应会去查"Opus 帧为什么有 80 字节"——
     *     ⚠️ 而 80 字节是**完全正常**的（32kbps@20ms）。
     *
     * ★ 为什么放在这里（而不是 create）：
     *    它需要 `u32_ssrc_audio`（handle_offer 阶段才生成）与
     *    PT（offer 解析后才确定）。放在 audio_start 里天然满足时序。
     * ================================================================ */
    {
        int32_t s32_ret2;

        s32_ret2 = rtp_opus_init(&pst_session->st_opus,
                                 pst_session->u32_ssrc_audio,
                                 pst_session->st_offer.u8_audio_payload_type);
        if (RTP_OPUS_OK != s32_ret2)
        {
            WLOG(pst_session, "⚠️ 音频 RTP 打包器初始化失败（%d）—— 无声音",
                 s32_ret2);
            audio_stop(pst_session);
            return -1;
        }

        /* ★★ twcc 序号【共享】（transport-cc 是 per-transport，不是 per-SSRC）
         *
         * ⚠️ 音视频在**不同线程**分配同一个序号空间 ——
         *    所以必须用原子分配器（见 rtp_twcc_counter.h）。
         *    这里把音频打包器指向与视频同一个分配器。*/
        (void)rtp_opus_set_twcc_counter(&pst_session->st_opus,
                                        &pst_session->st_twcc);

        /* ================================================================
         * ★★★ 音频【不】携带 transport-cc 扩展（方案 B —— 实测决定）
         *
         * ⚠️⚠️ 这是一个**推翻了"设计上更正确"的方案**后的结论，务必读完：
         *
         * ---- 方案 A（曾经实施）：音频也带 twcc，共享序号空间 ----
         *
         *   论证（当时看起来无懈可击）：
         *     · transport-cc 是 **per-transport**（BUNDLE 组）的概念，
         *       不是 per-SSRC —— 所以音视频应共用一个序号空间
         *     · 共用才能让浏览器给"这个传输上的所有包"统一排序
         *     → 于是做了 `rtp_twcc_counter_t`（原子分配器）+
         *       音频段也声明 extmap + 音频侧也登记 send_history
         *
         *   ★ 实测结果：**视频码率从 6.98 Mbps 崩到 1.04 Mbps**
         *
         *   | 指标 | 仅视频 | 音频+视频 |
         *   |---|---|---|
         *   | 码率        | **6.98 Mbps** ✅ | 1.04 Mbps ❌ |
         *   | gcc_loss    | **0 permille**   | 36 permille (3.6%) |
         *   | twcc_lost 比率 | **1.5%**       | **35%** |
         *   | (ok+lost)/sent | **1.01** ✅   | 1.7 ❌ |
         *
         *   ⚠️ 两个**物理上不可能**的数字暴露了真相：
         *     · `twcc_pkts_lost (2988) > twcc_pkts_ok (5417)` 的比率达 35%
         *       —— 局域网上不可能丢这么多
         *     · `(ok+lost)/sent = 1.7` —— 浏览器"数到"的包比我们发出的多 70%
         *       （正常应该 ≈ 1.0）
         *
         * ---- 为什么 A 会坏 ----
         *
         *   ★ **浏览器的 TWCC 反馈是按 SSRC 分开报的**，
         *     而我们的 `handle_twcc()` **不区分 SSRC** ——
         *     把两条反馈（音频的 + 视频的）的序号混在一起，
         *     去查同一张 `gcc_send_history` 表、喂同一个 `gcc_rate`。
         *
         *   → 音频的那些序号落在视频的统计里成了"幽灵包"：
         *     它们查得到记录（所以 `send_hist_miss = 0`，
         *     这一度让我误以为"表没问题、是别的原因"），
         *     但浏览器从没把它们算作"视频的已收包"
         *     → `gcc_rate_on_loss()` 把音频的丢包算进视频的码率决策
         *     → **视频码率被压到 1/7**
         *
         *   ⚠️ 而 `send_hist_miss = 0` 是个**假线索**：
         *     它只证明"查表都查到了"，不证明"查到的配对是对的"。
         *     ★ 教训：**监控指标只能证伪、不能证明** ——
         *        miss=0 不能推出"记录正确"，正如 counters 全绿不能推出
         *        "功能正常"（本轮已第二次遇到这个模式）。
         *
         * ---- 修法（方案 B）：音频**完全不**带 twcc ----
         *
         *   代价（明确可接受）：
         *     · 接收码率少算音频的 ~0.4%（32kbps / 8Mbps）→
         *       系统性偏低 = GCC 略保守 = **安全方向**
         *     · 音频不参与 BWE 往返测量 —— 但对 32kbps 的音频流，
         *       这个信息本来就没有价值
         *
         *   收益：
         *     · 视频 BWE **完全不受音频影响**（这正是我们最在意的）
         *     · 音频走 Opus 带内 FEC 抗丢包（不需要 NACK 重传，
         *       因为 20ms 的重传到达时早过了播放时刻）
         *     · SDP 里音频段不需要声明 extmap（少一处协商点）
         *
         *   ★★ 更本质的认识：**"设计上更正确" 不等于 "实现上更安全"**。
         *      共用序号空间在规范层面是对的，但它要求**接收侧按 SSRC
         *      分流处理**（浏览器做到了，我们的 handle_twcc 没做）。
         *      当我们没法保证整条链路都遵守这个前提时，
         *      选择"让音频完全退出 TWCC"是更稳妥的工程判断。
         *      ⚠️ 若将来要做"音频也参与拥塞控制"，
         *        必须先让 `handle_twcc()` 按 SSRC 分流 ——
         *        这是那个改动的**前置条件**，不是可选项。
         * ================================================================ */
        (void)rtp_opus_set_twcc_ext_id(&pst_session->st_opus,
                                       RTP_EXT_ID_NONE);

        WLOG(pst_session,
             "✅ 音频 RTP 打包器已初始化：PT=%u SSRC=%u ts=%u"
             "（★ 每会话独立 seq/SSRC/时间戳；★ 不带 twcc）",
             (unsigned)pst_session->st_offer.u8_audio_payload_type,
             pst_session->u32_ssrc_audio, pst_session->st_opus.u32_timestamp);
    }

    {
        uint32_t u32_rate = 0, u32_period = 0, u32_buf = 0;
        int32_t  s32_refs = 0;

        (void)pthread_mutex_lock(&g_st_audio.st_lock);
        if (NULL != g_st_audio.pst_cap)
        {
            audio_capture_get_hw_params(g_st_audio.pst_cap, &u32_rate,
                                       &u32_period, &u32_buf);
        }
        s32_refs = g_st_audio.s32_refs;
        (void)pthread_mutex_unlock(&g_st_audio.st_lock);

        WLOG(pst_session,
             "📻 音频已接入广播（refs=%d）：rate=%u period=%u(%.1fms) "
             "buffer=%u | PT=%u SSRC=%u",
             s32_refs, u32_rate, u32_period,
             (0u != u32_rate)
                 ? ((double)u32_period * 1000.0 / (double)u32_rate) : 0.0,
             u32_buf, (unsigned)pst_session->st_opus.u8_payload_type,
             pst_session->u32_ssrc_audio);
    }

    return 0;

fail_unlink:
    /* ---- 创建失败：把自己从链表摘掉，别留半成品 ---- */
    (void)pthread_mutex_lock(&g_st_audio.st_lock);
    {
        webrtc_session_t **pp = &g_st_audio.pst_head;

        while (NULL != *pp)
        {
            if (*pp == pst_session)
            {
                *pp = pst_session->pst_next_audio;
                pst_session->pst_next_audio = NULL;
                g_st_audio.s32_refs--;
                break;
            }
            pp = &(*pp)->pst_next_audio;
        }
    }
    (void)pthread_mutex_unlock(&g_st_audio.st_lock);

    pst_session->b_audio_enabled = 0;
    return -1;
}

/**
 * @brief ★★★ 把本会话从音频广播里摘除（最后一个会话时销毁单例）
 *
 * @note ⚠️ 顺序关键（见下面注释）：**先摘链，再销毁单例**。
 */
static void audio_stop(webrtc_session_t *pst_session)
{
    audio_capture_t *pst_cap_to_free = NULL;
    audio_opus_t    *pst_enc_to_free = NULL;
    int32_t          s32_should_free = 0;

    if (NULL == pst_session)
    {
        return;
    }

    (void)pthread_once(&g_st_audio_once, audio_shared_init_once);

    /* ---- ① 先清标志：回调看到它就不再往本会话发包 ---- */
    pst_session->b_audio_enabled = 0;

    (void)pthread_mutex_lock(&g_st_audio.st_lock);

    /* ---- ② 从链表摘除 ---- */
    {
        webrtc_session_t **pp = &g_st_audio.pst_head;

        while (NULL != *pp)
        {
            if (*pp == pst_session)
            {
                *pp = pst_session->pst_next_audio;
                pst_session->pst_next_audio = NULL;
                g_st_audio.s32_refs--;
                break;
            }
            pp = &(*pp)->pst_next_audio;
        }
    }

    /* ---- ③ 是最后一个吗？---- */
    if ((NULL == g_st_audio.pst_head) && (NULL != g_st_audio.pst_cap))
    {
        /* ★ 把指针取出来、置空（在锁内做，确保回调不会再拿到），
         *   实际销毁在锁外（destroy 会 join 线程，是慢操作）。*/
        pst_cap_to_free = g_st_audio.pst_cap;
        pst_enc_to_free = g_st_audio.pst_enc;
        g_st_audio.pst_cap = NULL;
        g_st_audio.pst_enc = NULL;
        s32_should_free = 1;
    }

    (void)pthread_mutex_unlock(&g_st_audio.st_lock);

    /* ================================================================
     * ④ 销毁单例（★ 在锁外）
     *
     * ⚠️⚠️ 顺序为什么是"先摘链再销毁"（★ 否则死锁）：
     *    `audio_capture_destroy()` 会 `join` 采集线程。
     *    而采集线程此刻可能正卡在 `st_lock` 上（等遍历链表）——
     *    如果我们在**持锁**状态下 join，那它永远等不到锁 → **自锁死**。
     *
     *    ★ 所以：持锁只做"取指针 + 置 NULL"（微秒级），
     *      解锁后才 join。这与 `pair_swap_and_destroy()` 的做法一致。
     * ================================================================ */
    if (0 != s32_should_free)
    {
        WLOG(pst_session, "🔇 最后一个音频会话已退出 —— 停止采集（省 CPU）");

        if (NULL != pst_cap_to_free)
        {
            audio_capture_destroy(pst_cap_to_free);
        }
        if (NULL != pst_enc_to_free)
        {
            audio_opus_destroy(pst_enc_to_free);
        }
    }
}

/**
 * @brief 会话销毁时的音频清理（= audio_stop，语义更明确）
 *
 * @note ★ 为什么单独一个函数（而不是让调用方直接调 audio_stop）：
 *   ① 语义清晰：调用点看到 `audio_destroy` 就知道"会话要没了"
 *   ② 将来若需要额外清理（如通知对端 BYE）有地方放
 *   ③ 与项目其它模块（`pair_swap_and_destroy`）命名风格一致
 *
 * ⚠️ 实现直接委托 —— 重复写一遍必然会分叉。
 */
static void audio_destroy(webrtc_session_t *pst_session)
{
    audio_stop(pst_session);
}

/* ============================ 启动 / 停止 ============================ */

int32_t webrtc_session_start(webrtc_session_t *pst_session)
{
    if (NULL == pst_session)
    {
        return WEBRTC_ERR_PARAM;
    }

    if (0 != atomic_load(&pst_session->s32_running))
    {
        return WEBRTC_ERR_STATE;
    }

    /* ---- STUN 逻辑对象（★ 只为复用它的 handle_packet，不用它的 socket）----
     *
     * ⚠️ 这里创建 stun_server 会【再开一个 socket】—— 那是浪费。
     *    但因为 stun_server_handle_packet() 需要 stun_server_t 来存
     *    ice_pwd 和统计，所以只能这样。
     *
     *    替代方案（更干净但改动大）：把 stun_server_handle_packet 的
     *    参数从 stun_server_t* 改成 (ice_pwd, stats*)。留待重构。*/
    if (NULL == pst_session->pst_stun)
    {
        pst_session->pst_stun = stun_server_create(
            0u, "127.0.0.1", NULL, NULL);   /* 端口 0 = 内核随便给 */
        if (NULL == pst_session->pst_stun)
        {
            WLOG(pst_session, "创建 STUN 逻辑对象失败");
            return WEBRTC_ERR_INTERNAL;
        }

        /* ★ 用【我方】的 pwd —— 浏览器发来的 STUN 检查会用
         *   answer SDP 里我们声明的 pwd 签名。*/
        (void)stun_server_set_ice_pwd(pst_session->pst_stun,
                                      pst_session->asz_our_pwd);
    }

    atomic_store(&pst_session->s32_recv_live, 1);
    atomic_store(&pst_session->s32_send_live, 1);
    atomic_store(&pst_session->s32_running, 1);

    if (0 != pthread_create(&pst_session->th_recv, NULL, recv_thread,
                            pst_session))
    {
        WLOG(pst_session, "创建收包线程失败");
        atomic_store(&pst_session->s32_running, 0);
        return WEBRTC_ERR_INTERNAL;
    }

    if (0 != pthread_create(&pst_session->th_send, NULL, send_thread,
                            pst_session))
    {
        WLOG(pst_session, "创建发送线程失败");
        atomic_store(&pst_session->s32_recv_live, 0);
        atomic_store(&pst_session->s32_running, 0);
        (void)pthread_join(pst_session->th_recv, NULL);
        return WEBRTC_ERR_INTERNAL;
    }

    /* ================================================================
     * ★★ 关卡 9：启动 pacer 线程
     *
     * ⚠️ 放在【最后】启动：pacer 线程的回调会 sendto，
     *    而它依赖 `b_has_peer`（由收包线程设置）。
     *    先启 pacer 也能工作（b_has_peer=0 时直接跳过不发），
     *    但后启可以让"两个主线程先就位"，减少启动瞬间的无效轮询。
     *
     * ★ 启动失败不箻致命 —— 退化为"立即发送"（没有 pacing）。*/
    if (NULL != pst_session->pst_pacer)
    {
        if (0 != gcc_pacer_start(pst_session->pst_pacer))
        {
            WLOG(pst_session, "⚠️ pacer 线程启动失败 —— 无 pacing 发送");
        }
    }

    return 0;
}

int32_t webrtc_session_stop(webrtc_session_t *pst_session)
{
    if (NULL == pst_session)
    {
        return WEBRTC_ERR_PARAM;
    }

    if (0 == atomic_load(&pst_session->s32_running))
    {
        return 0;       /* 没启动过 */
    }

    atomic_store(&pst_session->s32_recv_live, 0);
    atomic_store(&pst_session->s32_send_live, 0);

    /* ★★ 关卡 9：先停 pacer（★ 必须在发送线程之前！）
     *
     *  ⚠️ 顺序理由：停止流程的最后会 `pair_swap_and_destroy()`
     *     释放 SRTP 会话。而 pacer 回调会用了 `pair_acquire()`
     *     去取 SRTP 会话（→ 加密 → sendto）。
     *     如果 pacer 还活着就释放会话 → use-after-free。
     *
     *  ★ 但 pacer 不能停得太早 —— 发送线程还在往队列里塞包。
     *    正确顺序：
     *      ① 清 recv/send_live（让两个线程开始退出）
     *      ② join 两个线程（此时不再有人 enqueue）
     *      ③ 停 pacer（队列不再增长，安全地排空/退出）
     *      ④ 上层（destroy）再释放 pair
     *
     *  ⚠️ 这里的顺序 ③ 在 ② 之后 —— 与"先停 pacer 再停发送线程"相反。
     *     两者都可以吗？不行：
     *       · 先停 pacer：发送线程仍会在 enqueue 时拿 st_lock，
     *         而 pacer 已经 stop（队列只涨不消）→ 队列满 → 丢包 → 无害
     *       · 先停发送线程：不再有人 enqueue → pacer 把队列发完自然空转 → 无害
     *     我们选后者（②③ 顺序），因为它能让**已经在队列里的包被发出去**
     *     （实时视频里这些包已经价值不大，但不丢总是好的）。*/
    (void)pthread_join(pst_session->th_recv, NULL);
    (void)pthread_join(pst_session->th_send, NULL);

    if (NULL != pst_session->pst_pacer)
    {
        (void)gcc_pacer_stop(pst_session->pst_pacer);
    }

    atomic_store(&pst_session->s32_running, 0);

    return 0;
}
