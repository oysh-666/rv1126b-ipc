/**
 * @file    rtsp_internal.h
 * @brief   RTSP 服务端内部共享类型与接口（不对外暴露）
 * @author  oysh
 * @date    2026-09-18
 *
 * ================================================================
 * 为什么有这个文件
 * ================================================================
 *
 * rtsp_server.c 曾是一个 1919 行 / 27 函数的文件，混了 6 种职责：
 * 协议解析、响应构造、会话管理、TCP 交织传输、参数集缓存、epoll 编排。
 * 现按职责拆成四个实现文件，本头文件是它们之间的【唯一】契约面。
 *
 *   rtsp_protocol.c  纯协议：解析请求 / 构造响应 / SDP / base64
 *                    —— 无 socket、无锁、无状态，可单测
 *   rtsp_session.c   会话：客户端表 / session id / 参数集缓存
 *   rtsp_sender.c    发送：非阻塞输出队列 / RTP 打包 / 媒体泵
 *   rtsp_server.c    编排：epoll 事件循环 / 方法分发 / 生命周期 / 统计
 *
 * ★ 拆分原则：按【职责】而非按【数据结构】。所以 rtsp_client_t 与
 *   rtsp_server_t 留在本文件（它们是多方共用的状态），
 *   而操作它们的函数按"谁主要负责"归到各自文件。
 *
 * ★ 跨文件调用一律通过本头文件声明的函数，不允许新增全局变量 ——
 *   全局状态是拆文件后最容易产生的隐性耦合。
 *
 * ================================================================
 * ★★ 线程模型：本模块只有【一个】线程
 * ================================================================
 *
 * 全部工作 —— accept、收请求、发响应、从码流队列取帧、RTP 打包、
 * socket 写 —— 都在 rtsp_server.c 的 epoll 线程上完成。
 *
 * 因此本文件里 rtsp_client_t 的字段【一律没有锁】：没有任何两个
 * 执行流会同时碰它们。这在改造前是不成立的 ——
 * 那时有"epoll 线程 + 每客户端一个发送线程"，两者并发写同一条
 * TCP 连接，于是有了 send_lock（还得是递归锁）与 pb_lock。
 * 合并线程后那一类问题（锁序、临界区大小、递归锁、use-after-free）
 * 整类消失。
 *
 * ★ 唯一的例外是 rtsp_server_t 上的两把锁（client_lock / stats_lock）——
 *   它们是给【模块外部】的读取者用的
 *   （rtsp_server_get_stats() 会被 media_main 线程每秒调用一次），
 *   与推流无关。
 * ★ 参数集缓存（sps_data / pps_data）不加锁：唯一的写入者是
 *   rtsp_session_cache_parameter_set()，它只从 scan_queue_for_parameter_set()
 *   被调用；后者只从 rtsp_protocol_build_sdp() 被调用，而 build_sdp 只从
 *   handle_describe 进来 —— 读写两侧都在 epoll 线程上。
 */

#ifndef RTSP_INTERNAL_H_
#define RTSP_INTERNAL_H_

#include "lib/net/rtsp/rtsp_server.h"
#include "lib/net/rtp/rtp_h264.h"

#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 * 1. 常量
 * ================================================================ */

#define RTSP_MAX_EVENTS                 (16)
#define RTSP_RECV_BUFFER_BYTES          (8192u)
#define RTSP_SESSION_ID_BYTES           (24u)
#define RTSP_METHOD_NAME_BYTES          (16u)

/** 视频轨编号（SDP 的 a=control:trackN）*/
#define RTSP_TRACK_VIDEO                (1u)

/**
 * TCP 交织帧魔数（RFC 2326 §10.12）—— '$'。
 *
 * ★ 客户端反向发来的 RTCP 走这条通道，格式是：
 *     '$' <channel:1> <length_hi:1> <length_lo:1> <payload:length>
 *   它是纯二进制，结尾【没有】\r\n\r\n，必须靠 length 字段切分。
 *   若当成文本请求解析，会被误判为 unknown method，并且因为找不到
 *   终止符而永久堆积在接收缓冲里，最终把后续真正的 RTSP 请求一起吞掉。
 */
#define RTSP_INTERLEAVED_MAGIC          (0x24u)
#define RTSP_INTERLEAVED_HEADER_BYTES   (4u)

/** RTP 包上限（含 RTP 头）。打包器按 MTU 分片，单包不会超过 1500 */
#define RTSP_MAX_RTP_PACKET_BYTES       (2048u)

/** 媒体会话中 RTP 时钟频率（视频固定 90kHz）*/
#define RTSP_RTP_CLOCK_HZ               (90000u)

/** SPS/PPS 缓存上限 */
#define RTSP_PARAMETER_SET_BYTES        (128u)

/**
 * 响应缓冲上限（一行的整体容量：状态行 + CSeq + Session + 附加头）。
 *
 * ★ 必须够放下最大的那条 —— DESCRIBE 的响应里带整个 SDP
 *   （含 base64 的 sprop-parameter-sets），比普通响应大一个量级。
 */
#define RTSP_REPLY_BYTES_MAX            (8192u)

/** 附加头格式化缓冲（不含信封）。必须够放下 SDP */
#define RTSP_EXTRA_BYTES_MAX            (6144u)

/* ---------------- 单线程事件循环的时间参数 ---------------- */

/**
 * 空闲时的 epoll 等待上限（毫秒）。
 *
 * ★ 没有任何会话在推流时用它。唯一目的是让循环周期性醒来检查
 *   should_stop —— 否则 rtsp_server_stop() 会一直阻塞在 epoll_wait 上。
 */
#define RTSP_EPOLL_IDLE_MS              (200)

/**
 * 直播会话的轮询节拍（毫秒）。
 *
 * ★★ 为什么直播要"轮询"而不是"被唤醒"：
 *    编码线程把帧放进 stream_queue 时【不通知】 RTSP —— 队列是
 *    "广播语义 + 各消费者自持进度"（见 stream_queue.h），它并不知道
 *    有几个消费者、各自读到哪。要做成事件驱动就得往 stream_queue
 *    加 eventfd/回调，那会污染一个已被录像、WebRTC、单测共用的模块。
 *
 * ★ 代价：最多给端到端延迟加一个节拍（编码本身就有 ~33ms 的帧间隔）。
 *    10ms 意味着每客户端每秒 100 次非阻塞取帧（一次互斥量操作），
 *    在 A53 上可忽略。
 */
#define RTSP_LIVE_TICK_MS               (10)

/**
 * epoll_wait 的最小等待（毫秒）。
 *
 * ★ 不能取 0：那会退化成忙等 —— 出现"本轮该推但队列里暂时没帧"时
 *   循环会空转烧满一个核。取 1ms 表示"尽快回来"。
 */
#define RTSP_EPOLL_MIN_MS               (1)

/* ---------------- 每客户端输出队列 ---------------- */

/**
 * 输出队列容量（字节）。
 *
 * ★★ 为什么必须有它：改造前每个客户端有自己的【阻塞】发送线程 ——
 *    socket 缓冲满时只有那一个线程阻塞，不牵连别人。
 *    改成单线程事件循环后 socket 写绝不能阻塞，否则一个慢客户端
 *    会把整个 epoll 线程（＝全站的信令与推流）钉死。
 *    所以"写不出去的部分"必须先存进这个队列，等 EPOLLOUT 再冲。
 *
 * ★ 为什么正常路径下它几乎恒为空：先试一次非阻塞 send，发不完的才入队 ——
 *    而内核的 TCP 发送缓冲（自动调优，可达数 MB）会先吸收掉绝大部分突发。
 *    所以本队列是"内核缓冲也满了"之后的第二道缓冲。
 *
 * ★★ 为什么是 256KB 而不是更小：
 *    推流是【一帧一帧】入队的，而一帧可能很大 —— 1080p 的 IDR
 *    实测可达 160KB（会被分片成上百个 RTP 包）。
 *    如果容量装不下"高水位 + 一个整帧"，正常的帧也会触发溢出而断连。
 *    8 个客户端全速推流时最多 8 x 256KB = 2MB，对 1GB 内存的板子约 0.2%。
 *
 * ★ 溢出怎么办：丢客户端（见 rtsp_sender.c 的说明）。TCP 交织流对
 *    字节序敏感，从中间丢一段等于整条流报废 —— 明确断开让客户端
 *    重连，比"看着还连着但画面全花"好定位得多。
 */
#define RTSP_TX_BUFFER_BYTES            (262144u)

/**
 * 输出队列高水位（字节）。
 *
 * ★ 超过它就【暂停推新帧】，等 EPOLLOUT 把积压冲掉一部分。
 *   回放是"文件能读多快就发多快"，不设水位就会一头撞上容量上限
 *   而被断开。
 *
 * ★★ 为什么取容量的 1/4 而不是 1/2：
 *    触发限流时手上可能正拿着一个待推的大帧（1080p IDR 约 160KB）。
 *    留出 3/4 的容量（192KB）才能把它完整放下；
 *    若高水位取 1/2（128KB），128 + 160 > 256 就会溢出 ——
 *    变成"越限流越容易被断开"的反效果。
 */
#define RTSP_TX_HIGH_WATER_BYTES        (RTSP_TX_BUFFER_BYTES / 4u)

/* ================================================================
 * 通用工具
 * ================================================================ */

/**
 * @brief   单调时钟纳秒（CLOCK_MONOTONIC）
 *
 * @note    ★ 用 MONOTONIC 而不是 REALTIME：推流节拍不该被系统时间
 *            调整（NTP 校时、用户改表）影响 —— 那会让限速瞬间失效
 *            或卡住一大段。
 *          ★ 放成 inline 供 rtsp_sender.c 与 rtsp_server.c 共用。
 */
static inline uint64_t rtsp_now_ns(void)
{
    struct timespec st_ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);

    return ((uint64_t)st_ts.tv_sec * 1000000000ULL) + (uint64_t)st_ts.tv_nsec;
}

/**
 * @brief   统计计数 +1（内部持 stats_lock）
 *
 * @note    ★ 为什么不用原子量：rtsp_server_get_stats() 是【整体拷贝】
 *            （一次拷贝整个 stats 结构体），与逐字段原子读不等价 ——
 *            改成原子量反而会在"统计快照"上引入不一致。
 *          ★ 开销可忽略：这些计数都在控制路径（每次 SETUP/PLAY 一次），
 *            不在每帧路径上。
 */
static inline void rtsp_stats_inc(pthread_mutex_t *pst_lock,
                                  uint64_t *pu64_counter)
{
    (void)pthread_mutex_lock(pst_lock);
    (*pu64_counter)++;
    (void)pthread_mutex_unlock(pst_lock);
}

/* ================================================================
 * 2. 内部类型
 * ================================================================ */

/**
 * @brief   RTSP 方法
 * @note    ★ 新增方法一律【追加到末尾】，不扰动前面枚举的取值 ——
 *            否则日志里的旧方法名会对应错。
 */
typedef enum
{
    RTSP_METHOD_UNKNOWN = 0,
    RTSP_METHOD_OPTIONS,
    RTSP_METHOD_DESCRIBE,
    RTSP_METHOD_SETUP,
    RTSP_METHOD_PLAY,
    RTSP_METHOD_PAUSE,
    RTSP_METHOD_TEARDOWN,
    RTSP_METHOD_GET_PARAMETER,
    RTSP_METHOD_SET_PARAMETER
} rtsp_method_e;

/**
 * @brief   已解析的 RTSP 请求
 * @note    由 rtsp_protocol_parse_request() 填充。
 *          所有字段都是【值语义】，调用方无需管理内存。
 */
typedef struct
{
    rtsp_method_e method;
    char          method_name[RTSP_METHOD_NAME_BYTES];  /**< 仅用于日志定位 */
    char          url[RTSP_MAX_PATH_BYTES];
    int32_t       cseq;
    char          session_id[RTSP_SESSION_ID_BYTES];

    /* SETUP 的 Transport 头：仅支持 TCP 交织，解析 interleaved=N */
    int32_t       interleaved_rtp_channel;
    int32_t       interleaved_has_channel;

    /* ================================================================
     * PLAY 的 Range 头（时间回放）
     * ================================================================
     * RFC 2326 §12.29：Range: npt=start-end
     *   npt=30-      → 从 30 秒播到"末尾"（直播场景即"播到最新")
     *   npt=30-60    → 播 30~60 秒
     *   npt=0-       → 从头播
     *
     * ★ 用 double 秒而不是 int64 微秒：
     *   npt 的语法允许小数（`npt=12.345-`），而且 RTSP 客户端
     *   （VLC/ffplay）发出来的就是小数秒。用整型会静默丢精度，
     *   表现为"拖到 12.345 秒，实际从 12 秒开始"。
     *
     * ★ 用 -1 表示"未指定"而不是用 0：
     *   0 是合法值（npt=0- 就是从头发），无法与"没有 Range 头"区分。*/
    double        range_start_sec;
    double        range_end_sec;
    int32_t       has_range;
} rtsp_request_t;

struct rtsp_server_t;

/**
 * @brief   单个客户端连接
 * @note    ★ 生命周期由 rtsp_session.c 的 client_add / client_destroy 管理。
 */
typedef struct rtsp_client_t
{
    int32_t             socket_fd;
    struct sockaddr_in  peer_address;

    /** 回指服务端。
     *  ★ 输出队列注册/注销 EPOLLOUT 需要 epoll_fd，而 RTP 打包回调
     *    （on_rtp_packet）只拿得到客户端指针 —— 有这条回指就不必把
     *    server 一级级往下传。
     *  ★ accept 时赋值一次，此后不变。 */
    struct rtsp_server_t *pst_server;

    /* 接收缓冲：处理半包 / 粘包 */
    char                receive_buffer[RTSP_RECV_BUFFER_BYTES];
    uint32_t            receive_used;

    /* 会话状态 */
    int32_t             is_setup;
    int32_t             is_playing;

    /**
     * 本会话是否已经历过【首次 PLAY】—— 决定 RTP 时间轴是否要复位。
     *
     * ★★ 为什么必须与 is_playing 分开（这是一个实测踩到的缺陷）：
     *    原先用 `if (0 == is_playing)` 判断"是否首次 PLAY"，
     *    而 PAUSE 会把 is_playing 清 0 —— 于是"PAUSE 后再 PLAY"
     *    看起来和"首次 PLAY"一模一样，每次都把 packetizer 的
     *    seq/timestamp 拨回 0。
     *    客户端的表现：恢复播放后收到 seq 从 109 跳回 0，
     *    判定为严重丢包/乱序，画面停顿或花屏。
     *
     * ★ 生命周期：SETUP（新会话）时清 0，首次 PLAY 后置 1。
     *    PAUSE / GET_PARAMETER 都不影响它。
     */
    int32_t             play_started;

    char                session_id[RTSP_SESSION_ID_BYTES];
    int32_t             interleaved_rtp_channel;
    int32_t             interleaved_rtcp_channel;

    /* ================================================================
     * 非阻塞输出队列
     * ================================================================
     * ★★ 这些字段【只由 epoll 线程访问】，所以一把锁都没有。
     *    改造前这里是 send_lock + 一个发送线程：epoll 线程回响应、
     *    发送线程推 RTP，两者并发写同一条 TCP 连接，必须互斥。
     *    合并成单线程后"顺序"由队列的 FIFO 天然保证 ——
     *    锁、递归锁、锁序、临界区大小这些问题【整类消失】。
     * ================================================================ */
    uint8_t            *pu8_tx_buf;     /**< 队列存储（首次写入时分配）*/
    uint32_t            u32_tx_cap;     /**< 容量（RTSP_TX_BUFFER_BYTES）*/
    uint32_t            u32_tx_len;     /**< 有效数据的末尾下标 */
    uint32_t            u32_tx_off;     /**< 已写出数据的前缀长度 */
    int32_t             s32_tx_want_write;  /**< 当前是否已注册 EPOLLOUT */

    /** 下一次允许推帧的时刻（CLOCK_MONOTONIC 纳秒）；0 = 立即可推。
     *
     * ★★ 这是单线程模型取代"阻塞等待"的核心手段。改造前：
     *      直播 → stream_queue_get(..., 200)  阻塞在取帧上
     *      回放 → poll(NULL, 0, 33)           阻塞在限速上
     *    两者都会把整个 epoll 线程钉住若干毫秒。现在改成：
     *      每推完一帧（或发现本轮无帧）就把本值设为 now + tick，
     *      由 epoll_wait 的 timeout 精确等到那一刻（见 rtsp_server.c
     *      的 compute_wait_ms）。
     *    两者的算法完全统一，差别只在 tick 长度：
     *      直播 tick = RTSP_LIVE_TICK_MS（10ms，轮询新帧）
     *      回放 tick = 1000/fps（33ms，限速到实时）
     *    见 rtsp_sender.c 的 sender_tick_ns()。*/
    uint64_t            u64_next_tx_ns;

    /* RTP 打包（每客户端独立 seq/timestamp，RFC 3550 要求）*/
    rtp_packetizer_t    packetizer;
    int32_t             packetizer_ready;

    /* 码流队列读游标 */
    uint64_t            next_sequence;
    int32_t             waiting_keyframe;

    /* ★ RTP 时间戳的基线值没有任何规定（RFC 3550 建议初值随机，
     *   以免被反推出流时长）。减去"首帧基准"只换来一个常数偏移，
     *   对播放速度、jitter、丢帧后的增量全无影响。
     *   所以现在直接把采集 PTS 交给 set_timestamp，
     *   不再维护任何"相对首帧"的状态（见 src_live_before_packetize）。*/

    /* 以下为删除前的原文，仅存档，勿参考
     * （当时误以为"首帧必须为 0 才能与 RTP-Info 对齐"，
     *   而 RTP-Info 其实是动态读 packetizer.timestamp 的）：
     *     pts 是"开机至今的绝对微秒数"（实测 ~1.8e8 us），直接换算
     *    得到的时间戳起点巨大，与 PLAY 响应里 RTP-Info 声明的
     *    rtptime 对不上，客户端建立不出 NPT↔RTP 映射。
     *    所以要减一个【本会话首帧】的基准，使首帧时间戳恰好为 0。
     *
     * ★★ 为什么基准取"首帧"而不是"PLAY 那一刻"：
     *    PLAY 之后还要等 IDR（waiting_keyframe），首帧可能晚 1~2 秒
     *    才到。若以 PLAY 时刻为基准，首帧时间戳就不是 0，
     *    却又必须与响应里已经发出去的 rtptime=0 一致 —— 只能取首帧。
     *
     * ★★ 为什么用"逐帧累加 delta"而不是 pts - 基准：
     *    采集重启/换分辨率会让 PTS 基准重置而【倒退】。直接相减是
     *    uint64 下溢，得到一个巨大的值；RTP 时间戳会猛跳到未来，
     *    客户端 jitter buffer 判定为时间轴重建，画面黑屏。
     *    累加 delta 并"倒退时按 0 计"可以保证单调，且与
     *    rtp_packetizer_set_timestamp() 内部的单调性保护策略一致。 */

    /* ================================================================
     * 回放（时间回放 /cam/playback）
     * ================================================================
     * ★★ 设计：不是"另开一条代码路径"，而是把【帧来源】抽出来。
     *
     *   实时推流：帧来自 server->pst_stream_queue（滑动窗口 + 读游标）
     *   回放：    帧来自 playback_session（顺序读文件）
     *
     *   两者的共同点：都能"取下一帧（含 pts / is_key / 数据）"。
     *   所以媒体泵只需按 p_pb_session 是否为空选一个取帧函数，
     *   其余（打包 / 交织发送 / 统计）完全共用 —— 这样回放自动
     *   继承了已验证的 FU-A 分片、seq/timestamp 管理、TCP 交织。
     *
     *   ★ 若改成一整套独立的回放发送路径，等于把 300 行 RTP 打包
     *     逻辑抄一遍 —— 那套逻辑踩过 5 个 RFC 细节坑（见 rtsp mini
     *     的排查记录），抄一遍必然漏掉一两个。
     * ================================================================ */
    int32_t             is_playback;        /**< 1 = 本会话是回放 */
    void               *p_pb_session;       /**< playback_session_t* */

    /** ★★ 这里改造前有 pb_lock + 一块"帧私有副本"（pu8_pb_copy），
     *  两个都已删除。它们为什么存在、又为什么不再需要：
     *
     *  · 旧模型是两个线程 —— 发送线程读会话的帧缓冲，而 epoll 线程
     *    可能正因客户端拖进度条去 open/close 会话并 free 那块缓冲，
     *    并发就是 use-after-free → 间歇性段错误。
     *    所以要么加锁，要么把帧拷出来。
     *  · "拷出来"是为了把锁持有时间从"一次 socket 写"压到"一次 memcpy"
     *    （否则对端慢时 send 会阻塞 epoll 线程数百毫秒）。
     *
     *  ★ 单线程模型下两条理由同时消失：读一帧 → 立刻打包 → 立刻入
     *    输出队列，全程没有第二个执行流能插进来。所以
     *    rtsp_playback_next_frame() 直接返回会话内部缓冲的指针即可
     *    （playback.h 对该缓冲的约定是"只在下一次 read/seek 之前有效"，
     *      而我们正好在两者之间把它用完）。
     *    顺带省掉每帧一次 memcpy（1080p IDR 约 160KB）。*/

    /** 回放时间轴：把"录像绝对时间"映射成 RTP 的相对时间。
     *  ★ 客户端看到的 RTP 时间戳应从 0 起（或 PLAY 那一刻起），
     *    而不是"录像录制的绝对时刻" —— 后者数值巨大且与墙钟无关，
     *    会让客户端的时间轴/进度条显示成 1970 年。*/
    uint64_t            pb_start_us;        /**< 本会话第一帧的绝对时间 */

    /** Range 结束时刻（绝对微秒）；0 = 播到末尾 */
    uint64_t            pb_end_us;

    /** 已播完的日志只打一次（避免每轮 tick 都刷一行）*/
    int32_t             pb_eof_reported;

    /** 回放已播到的位置（微秒，相对回放起点）。
     *  ★ 由媒体泵更新、PAUSE 时读 —— 用来算 NPT 位置上报给客户端。
     *    两个动作都在 epoll 线程上，所以是普通变量，不需要原子量。
     *  ★★ 单位是【微秒】而不是 90kHz：下游 rtp_packetizer_set_timestamp
     *      接受的就是微秒（它自己换算 90kHz）。字段用同一单位可以
     *      少一道换算，也就少一个"算错单位"的机会。*/
    uint64_t            pb_last_pos_us;

    uint64_t            frames_sent;
    uint64_t            bytes_sent;

    /** 帧源的临时状态（★ 只由 epoll 线程的媒体泵访问，无需加锁）。
     *
     *  为什么需要：实时帧源在 next() 里取到 stream_frame_t*，但
     *  "归还"必须等打包发送【之后】才能做 —— 取帧与归还跨越了
     *  rtp_packetize_frame() 调用，无法用局部变量在两者间传递。
     *  回放帧源不用它（playback 内部自行管理缓冲）。
     *
     *  ★ 单线程访问：只有 epoll 线程的媒体泵会读写它。 */
    void               *p_src_pending;

    /* 收到的客户端 RTCP 交织包数。
     * ★ 这是正常路径，不打日志，只计数（避免刷屏）。
     * ★ 它是"客户端还在按 RFC 送保活"的直接证据 ——
     *   由 rtsp_server_get_stats() 汇总为 total_rtcp_received 对外暴露
     *   （客户端异常断开前往往先停发 RTCP，所以"这个数停止增长"
     *    比"TCP 断开"更早预警）。*/
    uint64_t            rtcp_packets_received;

    struct rtsp_client_t *pst_next;     /**< 客户端链表 */
} rtsp_client_t;

/**
 * @brief   服务端实例（完整定义，跨文件共用）
 */
struct rtsp_server_t
{
    uint16_t             u16_port;
    int32_t              listen_fd;
    int32_t              epoll_fd;
    int32_t              is_running;

    char                 stream_path[RTSP_MAX_PATH_BYTES];
    stream_queue_t      *pst_stream_queue;
    int32_t              is_h265;
    uint32_t             u32_fps;       /**< 合成 RTP 时间戳用，见 config 注释 */

    /* ================================================================
     * 回放支持
     * ================================================================
     * ★ 为什么把 playback 实例放在服务端而不是每个客户端一份：
     *   索引（扫目录 + 解析文件名 + 排序）是【只读且昂贵】的操作。
     *   多个客户端同时回放同一目录时，各建一份索引会重复扫盘。
     *   playback 的设计正是"实例共享、会话独立"（见 playback.h），
     *   所以这里持有实例，每客户端 open 一个会话。
     *
     * ★ 为什么可以为 NULL：回放是可选能力（未配置录像目录时就没有），
     *   而实时推流是核心职责。NULL 时 /cam/playback 的 DESCRIBE
     *   返回 404，实时路径完全不受影响。*/
    void                *p_playback;        /**< playback_t*；NULL = 不支持回放 */
    char                 playback_path[RTSP_MAX_PATH_BYTES];

    /* 参数集：DESCRIBE 时下发到 SDP。从码流里扫出来。
     * ★ 不加锁：读写两侧都在 epoll 线程（理由见文件头注释）。 */
    uint8_t              sps_data[RTSP_PARAMETER_SET_BYTES];
    uint32_t             sps_size;
    uint8_t              pps_data[RTSP_PARAMETER_SET_BYTES];
    uint32_t             pps_size;

    /* 客户端链表 */
    rtsp_client_t       *pst_client_list;
    uint32_t             client_count;
    pthread_mutex_t      client_lock;

    pthread_t            epoll_thread;
    int32_t              epoll_thread_created;
    atomic_int           should_stop;

    rtsp_server_stats_t  stats;
    pthread_mutex_t      stats_lock;
};

/* ================================================================
 * 3. rtsp_protocol.c —— 纯协议（无 I/O、无锁、无状态）
 * ================================================================ */

/**
 * @brief   base64 编码（SDP 的 sprop-parameter-sets 需要）
 * @return  0: 成功; -1: 参数错误或输出缓冲不足
 */
int32_t rtsp_base64_encode(const uint8_t *pu8_input, uint32_t u32_input_size,
                           char *str_output, uint32_t u32_output_capacity);

/**
 * @brief   解析一条 RTSP 请求
 * @param   str_request  以 '\0' 结尾的请求文本（含头，不含 body）
 * @param   pst_out      输出，不可为 NULL
 * @return  0:  成功
 *          -1:  参数错误
 *          -2:  不是合法的 RTSP 请求行（调用方应回 400 或丢弃）
 * @note    ★ 纯函数：不碰 socket、不碰锁、不读全局状态，可单测。
 *          ★ 解析失败时不修改 pst_out（调用方可在失败后复用旧内容）。
 */
int32_t rtsp_protocol_parse_request(const char *str_request,
                                    rtsp_request_t *pst_out);

/**
 * @brief   从码流中提取 SPS / PPS
 * @param   pu8_data      Annex-B 码流
 * @param   u32_size      字节数
 * @param   pu8_sps       输出 SPS（含 NAL 头）
 * @param   pu32_sps_size 输入输出参数：容量 → 实际长度
 * @param   pu8_pps       输出 PPS（含 NAL 头）
 * @param   pu32_pps_size 输入输出参数：容量 → 实际长度
 * @return  1: 提取到; 0: 本帧不含参数集; -1: 参数错误
 */
int32_t rtsp_protocol_extract_parameter_set(const uint8_t *pu8_data,
                                            uint32_t u32_size,
                                            uint8_t *pu8_sps,
                                            uint32_t *pu32_sps_size,
                                            uint8_t *pu8_pps,
                                            uint32_t *pu32_pps_size);

/**
 * @brief   构造 SDP 文本
 * @return  0: 成功; -1: 参数错误或缓冲不足
 * @note    ★ 参数集为空时仍会输出合法 SDP（只是缺 sprop-parameter-sets），
 *            客户端会连上但解不出画面 —— 这是有意的，便于定位。
 */
int32_t rtsp_protocol_build_sdp(const rtsp_server_t *pst_server,
                                const rtsp_client_t *pst_client,
                                char *str_sdp, uint32_t u32_capacity);

/**
 * @brief   构造一条完整 RTSP 响应（★ 纯函数：不碰 socket、不取锁、可单测）
 *
 * @param   str_buf         输出缓冲
 * @param   st_cap          缓冲容量
 * @param   str_session_id  会话 ID；NULL 或空串 → 不带 Session 头
 * @param   s32_cseq        请求的 CSeq（响应必须回显）
 * @param   s32_code        状态码（200 / 404 / 455 / 461 / 501）
 * @param   str_reason      原因短语（"OK" / "Not Found" / ...）
 * @param   str_extra       附加头，须是已格式化的完整头文本（可为 NULL）
 * @param   str_body        正文（可为 NULL）。非 NULL 时会在头与正文之间
 *                          插入空行（RFC 2326：头区以空行结束）
 * @return  >=0: 写入的字节数; -1: 参数错误或缓冲不足
 *
 * @note    ★ 信封固定为下列顺序（协议约定，不要改）：
 *              状态行 → CSeq: → [Session:] → 附加头 → 空行 → [正文]
 *          ★★ str_body 必须与 str_extra 分开传，【不能】把正文拼进
 *              str_extra —— 那样头区与正文之间就没有空行，
 *              客户端按 Content-Length 等正文会一直等到超时。
 *              （这正是重构中踩到的真实回归，见 test_rtsp_protocol.c
 *                的 body 用例。）
 *          ★ 缓冲不足时返回 -1 而【不截断】—— 截断的响应（如少了
 *            Content-Length）会让客户端解析错位，比明确失败难查得多。
 *          ★ 末尾的空行不能省：缺了它客户端会一直等"响应结束"。
 */
int32_t rtsp_reply_build(char *str_buf, size_t st_cap,
                         const char *str_session_id, int32_t s32_cseq,
                         int32_t s32_code, const char *str_reason,
                         const char *str_extra, const char *str_body);

/**
 * @brief   接收缓冲里一帧的类型
 */
typedef enum
{
    RTSP_FRAME_NONE = 0,        /**< 半包：数据不够，等下次 recv */
    RTSP_FRAME_TEXT,            /**< 普通 RTSP 请求（以 \r\n\r\n 结尾）*/
    RTSP_FRAME_INTERLEAVED      /**< 客户端反向发来的 RTCP 交织帧 */
} rtsp_frame_kind_e;

/**
 * @brief   从接收缓冲头部解析出一帧的边界（★ 纯函数，可单测）
 *
 * @param   pu8_buf          缓冲起点
 * @param   u32_available    可读字节数
 * @param   pu32_frame_bytes 输出：本帧总字节数（返回 NONE 时无意义）
 * @param   pu32_channel     输出：交织帧的 channel（仅 INTERLEAVED 有效）
 * @return  帧类型
 *
 * @note    ★★ 为什么把它抽成独立函数：粘包 / 半包 / 交织帧混排是本模块
 *            最容易出错的地方（原实现踩过"二进制垃圾与文本请求混在一起
 *            导致解析全面错位"），而它原先埋在 recv 与 dispatch 之间，
 *            【无法单测】。抽成纯函数后可以在宿主机上穷举边界。
 *          ★ 不依赖字符串终止符（不用 strstr）：按长度扫描，
 *            因此缓冲里出现 0x00 也不会误判。
 *          ★ 空载荷的交织帧也会返回 INTERLEAVED（frame_bytes = 4）——
 *            必须如此，否则调用方不推进游标会死循环。
 */
rtsp_frame_kind_e rtsp_frame_extract(const uint8_t *pu8_buf,
                                     uint32_t u32_available,
                                     uint32_t *pu32_frame_bytes,
                                     uint32_t *pu32_channel);

/* ================================================================
 * 4. rtsp_sender.c —— 非阻塞输出与 RTP 发送
 *
 * ★★ 本模块的全部函数都运行在【epoll 线程】上，内部【不使用任何锁】。
 *    改造前这里是"每客户端一个阻塞发送线程 + send_lock"。
 *
 * 所有字节（文本响应与 RTP 交织包）都走【同一条】输出路径：
 *   先尝试一次非阻塞 send；没写完的尾部进每客户端输出队列，
 *   注册 EPOLLOUT，等可写时再冲（rtsp_tx_flush）。
 *
 * ★ 这样做的两个好处：
 *   ① "对端慢"只积压它自己那 64KB，不会阻塞事件循环、不牵连别人；
 *   ② 响应与 RTP 包共用一条 FIFO 队列 ⇒ 字节顺序天然正确，
 *      不再需要锁来防交错。
 * ================================================================ */

/**
 * @brief   PLAY 时的发送准备（分配输出队列 + 清零节拍）
 * @return  0: 成功; -1: 内存不足
 *
 * @note    ★★ 提前分配是刻意的：让"内存不足"在 PLAY 时就暴露成
 *            PLAY 失败，而不是推流推到一半才断（那时客户端只会
 *            看到画面卡住，无从下手）。
 *          ★★ 【不】清空队列内容 —— 里面可能还压着上一条响应
 *            （例如 PAUSE 的 200 OK 还没冲刷完）。清空会把那条
 *            响应吞掉，客户端会一直等它。只把"最早可推时刻"清零，
 *            让本轮立即开始推。
 */
int32_t rtsp_sender_begin(rtsp_client_t *pst_client);

/**
 * @brief   媒体泵：给一个客户端推一帧（若节拍已到且有帧可推）
 * @return  0: 正常（包括"本轮没发"）; -1: 故障，调用方应断开该客户端
 *
 * @note    ★ 由 rtsp_server.c 的 epoll 循环在【每轮事件处理完之后】
 *            对每个客户端调一次。这是取代"每客户端发送线程"的那个泵。
 *          ★ 单次最多推一帧：让 K 个客户端平分一轮，
 *            而不是让第一个客户端把整轮的帧全吃掉。
 *          ★ 内部不做任何等待（无 poll / 无阻塞 send）——
 *            "什么时候再回来推"由 u64_next_tx_ns + epoll_wait 超时表达。
 */
int32_t rtsp_sender_pump(rtsp_server_t *pst_server, rtsp_client_t *pst_client);

/**
 * @brief   冲刷输出队列（EPOLLOUT 可写时调用）
 * @return  0: 成功（可能仍有积压，等下次 EPOLLOUT）; -1: 连接已断
 * @note    ★ 队列冲空后会自动注销 EPOLLOUT。
 */
int32_t rtsp_tx_flush(rtsp_client_t *pst_client);

/**
 * @brief   释放输出队列（仅在销毁客户端时调用）
 * @note    ★ 幂等。
 */
void rtsp_sender_release(rtsp_client_t *pst_client);

/* ---------------- 统一响应层 ----------------
 *
 * ★★ 所有 RTSP 响应都必须走这四个函数，【不要】再手写 snprintf + 发送。
 *
 * 为什么（这是重构里修掉的一类真实缺陷）：
 *   原实现在十几处各自 snprintf 再调一个发送函数，而那个函数
 *   【不持 send_lock】—— 于是 epoll 线程发的 PAUSE / GET_PARAMETER
 *   响应会和发送线程的 RTP 交织包并发写同一条 TCP 连接，
 *   在字节级别交错：
 *       期望 [200 OK][$ 交织头 + RTP]
 *       实际 [$ \x00\x00][200 OK ...][...]
 *   客户端从 "$ \x00\x00" 处开始解析 → 报 unsupported method /
 *   channel 乱码。所以"顺序正确"这件事必须由接口保证，
 *   不能靠调用方记得。
 *
 * ★ 单线程化之后，"顺序"由输出队列的 FIFO 保证（见本节开头），
 *   但【收敛成单一出口】的价值依旧 —— 响应报文的格式规则
 *   （空行、Content-Length、Session 头）只能在一个地方实现。
 */

/**
 * @brief   构造并发送一条响应（入输出队列，可能尚未真正写出）
 * @param   str_session_id  会话 ID；NULL 或空串 → 不带 Session 头
 * @param   str_extra       附加头（已格式化，可为 NULL）
 * @param   str_body        正文（可为 NULL）
 * @return  0: 成功入队; -1: 构造失败或连接已断/队列溢出
 */
int32_t rtsp_reply_send(rtsp_client_t *pst_client, int32_t s32_cseq,
                        int32_t s32_code, const char *str_reason,
                        const char *str_session_id, const char *str_extra,
                        const char *str_body);

/**
 * @brief   200 OK + 可选附加头（printf 风格，自动带 Session）
 * @param   str_extra_fmt  附加头格式串；NULL 表示无附加头
 * @return  0: 成功; -1: 失败（附加头过长或连接已断）
 * @note    ★ 附加头超长时明确失败而【不截断】，理由见 rtsp_reply_build。
 */
int32_t rtsp_reply_ok_extra(rtsp_client_t *pst_client, int32_t s32_cseq,
                            const char *str_extra_fmt, ...);

/**
 * @brief   200 OK + 正文（自动补 Content-Type 与 Content-Length）
 * @param   str_content_type  如 "application/sdp"
 * @param   str_body          正文字符串（不可为 NULL）
 * @return  0: 成功; -1: 失败
 * @note    ★★ 专为 DESCRIBE 的 SDP 而设。
 *            把正文与附加头分开，是因为头区必须以【空行】结束 ——
 *            若把 SDP 拼进附加头，就变成
 *                Content-Length: 227\r\nv=0\r\n...
 *            正文被并进头区，而头的终止空行跑到整个响应末尾，
 *            客户端按 Content-Length 等正文会一直等到超时。
 *          ★ Content-Length 由本函数自动算，调用方不要自己写 ——
 *            写错一个字就会让客户端等满超时。
 */
int32_t rtsp_reply_ok_body(rtsp_client_t *pst_client, int32_t s32_cseq,
                           const char *str_content_type,
                           const char *str_body);

/** 最简 200 OK（带 Session，无附加头）—— 保活/PAUSE/TEARDOWN 用 */
int32_t rtsp_reply_ok(rtsp_client_t *pst_client, int32_t s32_cseq);

/**
 * @brief   错误响应（★ 刻意不带 Session 头）
 * @note    ★ 455/404/461/501 都发生在"会话尚未成立"或"与会话无关"
 *            的场景，Session 头无意义 —— 与原有行为一致。
 */
int32_t rtsp_reply_error(rtsp_client_t *pst_client, int32_t s32_cseq,
                         int32_t s32_code, const char *str_reason);

/* ================================================================
 * 5. rtsp_session.c —— 客户端表与参数集缓存
 * ================================================================ */

/** 生成会话 ID（随机十六进制串）*/
void rtsp_session_generate_id(char *str_output, size_t st_capacity,
                              int32_t socket_fd);

/**
 * @brief   把客户端挂入链表
 * @return  0: 成功; -1: 已达 RTSP_MAX_CLIENTS（调用方应拒绝该连接）
 * @note    ★ 上限检查在锁内完成 —— 否则两个连接可能同时通过检查、
 *            同时挂链，实际客户端数超过上限。
 */
int32_t rtsp_session_add(rtsp_server_t *pst_server, rtsp_client_t *pst_client);

/**
 * @brief   回收客户端（停线程 → 关 fd → 摘链表 → 释放内存）
 * @note    ★ 调用方不得持有 client_lock。
 *          ★ 本函数返回后 pst_client 即失效。
 */
void rtsp_session_destroy(rtsp_server_t *pst_server, rtsp_client_t *pst_client);

/**
 * @brief   从码流缓存参数集（首次写入生效，后续调用为 no-op）
 * @return  1: 本次成功写入; 0: 本帧不含参数集; -1: 参数错误
 */
int32_t rtsp_session_cache_parameter_set(rtsp_server_t *pst_server,
                                         const uint8_t *pu8_data,
                                         uint32_t u32_size);

/**
 * @brief   扫队列找参数集（供 DESCRIBE 时补齐 SDP）
 * @return  1: 找到并已缓存; 0: 队列中暂无关键帧
 * @note    ★ 用非阻塞取帧：绝不能因为找参数集而卡住 DESCRIBE。
 */
int32_t rtsp_session_scan_queue_for_parameter_set(rtsp_server_t *pst_server);

/* ================================================================
 * 6. rtsp_playback.c —— 时间回放（/cam/playback）
 * ================================================================ */

/**
 * @brief   解析 Range 头（npt=start[-end]）
 * @param   str_value  头值，如 "npt=30.5-90" / "npt=30-" / "npt=0-"
 * @param   pst_request 输出（只写 range_* 与 has_range）
 * @return  1: 解析成功; 0: 语法不认识（忽略，按直播处理）; -1: 参数错误
 * @note    ★ 返回 0 而不是 -1 是刻意的：未知的 Range 语法【不该导致
 *            请求失败】，按"没有 Range"处理即可（RFC 允许服务器忽略
 *            不支持的 Range 单位，如 clock=）。
 */
int32_t rtsp_playback_parse_range(const char *str_value,
                                  rtsp_request_t *pst_request);

/**
 * @brief   某个 URL 是否为回放路径
 * @return  1: 是回放; 0: 不是
 * @note    ★ 用【前缀】匹配而不是全等：客户端可能带查询串
 *            （/cam/playback?start=...），全等会漏掉。
 *          ★ 但也不能用 strstr 无脑搜 —— 那会把
 *            /cam/playbackfoo 也判成回放。用"前缀 + 后接
 *            '/' 或 '?' 或结束"判定。
 */
int32_t rtsp_playback_url_match(const rtsp_server_t *pst_server,
                                const char *str_url);

/**
 * @brief   为客户端建立回放会话（PLAY 时调用）
 * @param   u64_start_us  起播的【录像绝对时间】（微秒）
 * @param   u64_end_us    结束时间（微秒）；0 = 播到末尾
 * @return  0: 成功; -1: 参数错误或服务端不支持回放; -2: 打开失败
 * @note    ★ 会先关掉该客户端已有的回放会话（支持重复 PLAY 改时间）。
 *          ★ 起播时间由上层从 Range 换算而来（需知道"最新录像时刻"
 *            才能把 npt 的相对秒转成绝对时间）。
 */
int32_t rtsp_playback_open(rtsp_server_t *pst_server, rtsp_client_t *pst_client,
                           uint64_t u64_start_us, uint64_t u64_end_us);

/**
 * @brief   关闭客户端的回放会话
 * @note    ★ 幂等（无会话时直接返回）。客户端断开 / TEARDOWN 都应调。
 */
void rtsp_playback_close(rtsp_client_t *pst_client);

/**
 * @brief   从回放会话取下一帧（供媒体泵用）
 * @param   pst_client   客户端（须已有回放会话）
 * @param   ppu8_data    输出：Annex-B 帧数据指针
 * @param   pu32_size    输出：帧长度
 * @param   pu64_pts_us  输出：帧的显示时刻（微秒，已按会话起点归零）
 * @param   ps32_is_key  输出：1 = 关键帧
 * @return  1:  取到帧
 *          0:  回放已结束（播完 / 到达 Range 终点）—— 媒体泵应停发
 *          -1:  参数错误或没有回放会话
 *
 * @note    ★ 与 rtsp_sender.c 从 stream_queue 取帧【语义对齐】：
 *            同一个媒体泵用同一段打包/发送代码，只换取帧来源。
 *          ★★ 单位是微秒（不是 90kHz）：调用方会把它直接交给
 *            rtp_packetizer_set_timestamp()，那个接口的入参就是微秒。
 *            两边用同一单位，就不会出现"先转 90kHz 再被二次换算"
 *            这类错误（历史上真的发生过：时间轴缩水 11 倍）。
 *          ★★ ppu8_data 指向回放会话的【内部】缓冲（见 playback.h），
 *            只在下一次 read/seek 之前有效。调用方必须在同一次调用链
 *            里把它用完（打包+入队），不能跨轮补全。
 *            单线程模型下这是天然成立的；改造前靠"拷一份到客户端私有
 *            缓冲"来满足，现已删除那份拷贝。
 */
int32_t rtsp_playback_next_frame(rtsp_client_t *pst_client,
                                 const uint8_t **ppu8_data,
                                 uint32_t *pu32_size,
                                 uint64_t *pu64_pts_us, int32_t *ps32_is_key);

/**
 * @brief   取回放当前 NPT 位置（毫秒）
 * @param   pst_client  客户端（须有回放会话）
 * @return  >=0: 当前 NPT 毫秒数; -1: 参数错或不处于回放
 * @note    ★ 单位选毫秒而不是秒：调用方上报 RTSP Range 时需要小数秒，
 *            用毫秒做整数中间量可避免 float 拼接的精度问题。
 *          ★ 位置来自【最后一帧的显示时刻】而不是文件读位置：
 *            后者会因为"读快于发"而提前（预读的帧还没发出去）。
 *            客户端看到的是已经收到的位置，两者必须一致，
 *            否则暂停后进度条会跳到用户还没看到的地方。
 *          ★ 位置来自【最后一帧的 RTP 时间戳】而不是文件读位置：
 *            后者会因为"读快于发"而提前（预读的帧还没发出去）。
 *            客户端看到的是已经收到的位置，两者必须一致，
 *            否则暂停后进度条会跳到用户还没看到的地方。
 */
int32_t rtsp_playback_current_npt(const rtsp_client_t *pst_client);

#ifdef __cplusplus
}
#endif

#endif /* RTSP_INTERNAL_H_ */
