/**
 * @file    wrtc_pacer.c
 * @brief   pacing 元素 —— **逐行移植 libwebrtc `PacingController`**
 * @author  oysh
 * @date    2026-11-02
 *
 * ================================================================
 * 移植来源
 * ================================================================
 * @code
 *   /home/oysh/webrtc-src/modules/pacing/pacing_controller.cc    (m150_release)
 *   /home/oysh/webrtc-src/modules/pacing/pacing_controller.h
 *   /home/oysh/webrtc-src/modules/pacing/prioritized_packet_queue.cc
 * @endcode
 * 每个函数上方都标注了对应的 C++ 函数名，可直接对读。
 *
 * ================================================================
 * 为什么不再照抄 `rtpgccbwe`（那个 Rust 插件）
 * ================================================================
 * 它是**面向视频会议的简化实现**，与 libwebrtc 有两处根本差异：
 * @code
 *   ① 超出 30ms 队列的数据 → 一个 tick 内**全部喷出**（leak）
 *      libwebrtc 没有这条路 —— 它只会通过
 *      MaybeUpdateMediaRateDueToLongQueue() 临时提速，仍然均匀发。
 *
 *   ② budget 是"信用"，可累积到 537KB（无上限）
 *      libwebrtc 用 debt，且有 kMaxDebtInTime = 500ms 封顶。
 * @endcode
 * 实测后果：`burst_peak = 122755B`（一个 tick 喷出一整帧），
 * 下游 tbf/jitter buffer 全部超时 ⇒ 帧率抖动 + 持续丢帧。
 *
 * ================================================================
 * 线程模型
 * ================================================================
 * @code
 *   upstream streaming thread           元素自己的 task 线程
 *   ─────────────────────────           ──────────────────────
 *   sink chain:                          pace_task:
 *     取 mutex                             取 mutex
 *     queue_push(item)                     now = CurrentTime()
 *     seen_first_packet = TRUE             target = NextSendTime()
 *     释放 mutex                           若 now < target: 只还债，睡到 target
 *     return（**立刻返回**）                否则: ProcessPackets() 循环取包
 *                                          释放 mutex
 *                                          gst_pad_push（**不持锁**）
 *                                          g_usleep 到下一个 NextSendTime
 * @endcode
 *
 * ★ chain 必须立刻返回：libwebrtc 的 `EnqueuePacket()` 也只是入队。
 * ★ push 必须在锁外：`gst_pad_push()` 可能阻塞（下游队列满/DTLS/socket）。
 */

#include "lib/net/wrtc/wrtc_pacer.h"

#include <string.h>

/* ★ 帧级诊断需要显式的定宽整数类型（RTP 头解析）。
 *   虽然 gst 头文件间接触及了 stdint，但依赖间接包含会在
 *   不同 GStreamer 版本/编译选项下突然失效 —— 显式包含。*/
#include <stdint.h>

GST_DEBUG_CATEGORY_STATIC(gst_wrtc_pacer_debug);
#define GST_CAT_DEFAULT gst_wrtc_pacer_debug

/* ================================================================
 * 常量（对应 C++ 侧同名常量）
 * ================================================================ */

/** `kCircuitBreakerThreshold` 默认 `1 << 16`（`pacing_controller.cc:100`）*/
#define PACE_CIRCUIT_BREAKER (1 << 16)

/* ============================ 类型定义 ============================ */

typedef struct _GstWrtcPacer GstWrtcPacer;
typedef struct _GstWrtcPacerClass GstWrtcPacerClass;

/**
 * @brief 队列元素 —— 携带入队时刻
 *
 * @par `[偏离]` 说明
 * libwebrtc 的 `QueuedPacket` 里带 `enqueue_time`，用于
 * `PrioritizedPacketQueue::AverageQueueTime()`。
 * 这里用一个轻量结构承载同样信息。
 */
typedef struct
{
    GstBuffer   *pst_buf;
    GstClockTime u64_enqueue_ns;
} pace_item_t;

/* ================================================================
 * ★★ 帧级诊断：一帧被拆成几批发出、总共用了多久
 *
 * @par 为什么要单独做这件事
 * `burst_peak` 只说明「单次 ProcessPackets 发了多少」，而一帧可能跨多批。
 * 用户真正要回答的问题是：
 * @code
 *   I 帧（126KB）到底分几次发出去？从首包到末包用了多少 ms？
 * @endcode
 * 这两个数直接决定接收端 jitter buffer 够不够用。
 *
 * @par 怎么识别「帧」
 * RTP 头里有两个天然的帧边界（RFC 3550）：
 * @code
 *   offset 1, bit 7  : marker —— 一帧的**最后一个包**
 *   offset 4~7       : timestamp —— 同一帧的所有包**完全相同**
 * @endcode
 * ⚠️ 不能用「两次 push 的时间差」判帧 —— 那正是我们要测的量，循环论证。
 *
 * @par 为什么能这样解析
 * pacer 的 sink 是普通 chain（不是 chain_list），GStreamer 会把上游
 * `gst_pad_push_list()` 的 buffer list **逐个**回调过来，
 * 所以这里收到的每个 `GstBuffer` 正好是一个 RTP 包，payload 起始就是 RTP 头。
 */
#define PACE_RTP_HDR_MIN        (12u)
#define PACE_RTP_MARKER_OFF     (1u)
#define PACE_RTP_MARKER_BIT     (0x80u)
#define PACE_RTP_TS_OFF         (4u)

/** 从 RTP 包读出 (时间戳, marker)；返回 0 = 不是合法 RTP 包 */
static int32_t pace_rtp_parse(GstBuffer *pst_buf,
                              uint32_t *pu32_ts, int32_t *pb_marker)
{
    GstMapInfo st_map;

    if ((NULL == pst_buf) || (gst_buffer_get_size(pst_buf) < PACE_RTP_HDR_MIN))
    {
        return 0;
    }

    if (0 == gst_buffer_map(pst_buf, &st_map, GST_MAP_READ))
    {
        return 0;
    }

    {
        const guint8 *pu8 = st_map.data;

        /* 版本必须是 2（RTP），否则说明这个 pad 上不是 RTP */
        if (0x2u != (pu8[0] >> 6))
        {
            (void)gst_buffer_unmap(pst_buf, &st_map);
            return 0;
        }

        *pb_marker = (0 != (pu8[PACE_RTP_MARKER_OFF] & PACE_RTP_MARKER_BIT))
                     ? 1 : 0;
        *pu32_ts   = ((uint32_t)pu8[PACE_RTP_TS_OFF] << 24)
                     | ((uint32_t)pu8[PACE_RTP_TS_OFF + 1u] << 16)
                     | ((uint32_t)pu8[PACE_RTP_TS_OFF + 2u] << 8)
                     | ((uint32_t)pu8[PACE_RTP_TS_OFF + 3u]);
    }

    (void)gst_buffer_unmap(pst_buf, &st_map);
    return 1;
}

struct _GstWrtcPacer
{
    GstElement parent;

    GstPad *pst_sink;
    GstPad *pst_src;

    /* ---- 队列（chain 写入，task 读出）---- */
    GMutex          st_lock;
    GQueue         *pst_queue;          /**< pace_item_t*，head = 最老 */

    /**
     * @brief 入队唤醒 —— 对应 C++ `EnqueuePackets()` 里的 `MaybeProcessPackets()`
     *
     * @par 为什么必须有（实测 2026-11-02 踩到的坑）
     * 没有它：
     * @code
     *   task 队空 ⇒ 按 kPausedProcessInterval(500ms) 睡下
     *      ↓ 1ms 后 90 个包全部入队（90000B）
     *      ↓ 但 chain 什么都不做，task 睡足 500ms 才醒
     *   last_process_time 比 now 滞后 500ms
     *      ↓ drain_time 要 > 500ms 才会 break
     *   500ms × 2.15Mbps = 134 KB > 90000 B ⇒ **全部一次发完**
     *   实测 burst_peak = 90000B（正是总数据量）
     * @endcode
     * ⇒ 必须让入队能**立即唤醒** task。
     *
     * @par 为什么不用 "start_task 重新触发"
     * `gst_pad_start_task()` 对已在运行的 task 是空操作，无法用它唤醒。
     * 修 g_usleep 为 `GCond` 是最直接的等价物。
     */
    GCond           st_cond;
    gboolean        b_wakeup;           /**< chain 置位，task 消费 */

    /* ============================================================
     * 债务模型状态（对应 C++ 的成员变量）
     * ============================================================ */

    /** `pacing_rate_` —— 目标速率（bps）*/
    guint32         u32_pacing_rate;

    /** `adjusted_media_rate_` —— 实际使用速率（队列长时会被临时抬高）*/
    guint32         u32_adjusted_rate;

    /** `media_debt_` —— 欠债（**字节**，不是比特）∈ [0, rate×500ms] */
    gint64          s64_media_debt;

    /** `send_burst_interval_` —— 允许连续发多少 ns 的数据 */
    GstClockTime    u64_send_burst_interval;

    /** `queue_time_limit_` —— 队列应在多久内排空 */
    GstClockTime    u64_queue_time_limit;

    /** `last_process_time_` —— 上次处理时刻 */
    GstClockTime    u64_last_process_time;

    /** `last_send_time_` —— 上次发送时刻（keepalive 用）*/
    GstClockTime    u64_last_send_time;

    /** `last_timestamp_` —— 单调时钟保护（`CurrentTime()`）*/
    GstClockTime    u64_last_timestamp;

    /** `seen_first_packet_` —— 收到过包没有 */
    gboolean        b_seen_first_packet;

    /** `paused_` —— 暂停发送 */
    gboolean        b_paused;

    /** `congested_` —— 拥塞标记。本项目恒 FALSE（不接 SetCongested）*/
    gboolean        b_congested;

    /* ============================================================
     * 队列时间统计（`PrioritizedPacketQueue`）
     * ============================================================ */

    /** `queue_time_sum_` —— 所有在队包的非暂停停留时间之和 */
    GstClockTimeDiff s64_queue_time_sum;

    /** `last_update_time_` —— 上次更新队列统计的时刻 */
    GstClockTime    u64_queue_stat_update;

    /** `size_packets_` —— 队列包数（冗余保存，避免每次遍历）*/
    guint32         u32_queue_len;

    /* ============================================================
     * 元素框架状态
     * ============================================================ */

    /** 下游真实状态（对应 C++ 的 `flow_return`）*/
    GstFlowReturn   st_flow;

    gboolean        b_eos_pending;      /**< 收到 EOS，等队列排空再传 */
    gboolean        b_flushing;         /**< FLUSH 中，task 应停止 */

    /* ============================================================
     * 统计（诊断用，不影响算法）
     * ============================================================ */

    guint64         u64_pkts_in;
    guint64         u64_pkts_out;
    guint64         u64_bytes_out;      /**< 累计发出的字节数 */
    GstClockTime    u64_rate_t0;        /**< 速率统计起点 */
    guint64         u64_rate_bytes_t0;  /**< 起点时的 bytes_out */
    guint64         u64_ticks;
    guint64         u64_empty_ticks;
    guint64         u64_queue_max;      /**< 队列深度峰值（字节）*/
    guint64         u64_burst_max;      /**< 单次 ProcessPackets 发出字节峰值 */
    guint64         u64_drain_boost;    /**< 因队列过长而提速的次数 */

    /* ============================================================
     * ★★ 帧级诊断（不影响算法）
     *
     * @par 三个数回答同一个问题
     * @code
     *   frame_rounds_max  一帧最多被拆成几批发出
     *   frame_span_max_us 这批之间总共跨了多少微秒
     *   frame_bytes_max   该帧的 RTP 总字节数
     * @endcode
     * 判据：`span` 必须明显小于一帧的间隔（33.3ms @30fps），
     * 否则接收端 jitter buffer 必然吃不住 ⇒ 丢帧。
     * ============================================================ */

    /** 当前批次序号 —— 每次 `ProcessPackets` 真的发出包 +1 */
    guint64         u64_round_no;

    /* ---- 入队侧（chain）：按 RTP 时间戳归帧 ---- */
    uint32_t        u32_enq_ts;         /**< 当前正在入队的帧时间戳 */
    uint32_t        u32_enq_bytes;      /**< 该帧已入队字节数 */
    uint32_t        u32_enq_pkts;       /**< 该帧已入队包数 */
    int32_t         b_enq_valid;        /**< 是否已见过合法的 RTP 包 */

    /* ---- 发送侧（task）：同一帧的包落在哪些批次 ---- */
    uint32_t        u32_pus_ts;         /**< 当前正在发出的帧时间戳 */
    guint64         u64_pus_round_first;/**< 该帧首包所在的批次号 */
    guint64         u64_pus_round_last; /**< 该帧最新包所在的批次号 */
    GstClockTime    u64_pus_t_first;    /**< 该帧首包发出的时刻 */
    uint32_t        u32_pus_bytes;      /**< 该帧已发出的字节数（发送侧自累计）*/
    GstClockTime    u64_pus_t_last;     /**< 该帧上一包的 push 时刻（用于求包间隔）*/
    guint64         u64_pus_gap_max_us; /**< 该帧内相邻包**最大**间隔（关键！）*/
    int32_t         b_pus_valid;

    /* ---- 汇总（只保留最大值，供日志读取）---- */
    guint64         u64_frame_rounds_max;   /**< 一帧最多跨几批 */
    guint64         u64_frame_span_max_us;  /**< 一帧从首包到末包最长耗时 */
    guint32         u32_frame_bytes_max;    /**< 最大帧字节数 */
    guint32         u32_frame_pkts_max;     /**< 最大帧包数 */
    guint64         u64_frame_cnt;          /**< 统计到的完整帧数 */

    /* ---- 最近一帧（反映**当前**状态，不受历史最大值干扰）----
     *
     * @par 为什么必须有这一组，而不只看 max
     * `*_max` 是单调不减的，一旦启动爬坡期出现过 460ms，
     * 之后就永远显示 460ms —— 让人误判成"还没好转"。
     * 实测踩过：`burst_peak=128113B`（说明已一次发完），
     * 但 `span=460.50ms` 仍是启动瞬间的值。
     * ⇒ 必须同时看「最近一帧」才知道**现在**是否健康。*/
    guint64         u64_last_frame_rounds;
    guint64         u64_last_frame_span_us;
    guint32         u32_last_frame_bytes;
    guint32         u32_last_frame_pkts;

    /* ---- ★★ 大帧（I 帧）专项统计 ----
     *
     * @par 为什么必须单独统计大帧，而不是看「最近一帧」
     * 30fps 下每秒只有 1 个 I 帧、29 个 P 帧。日志每秒打印一次，
     * 「最近一帧」几乎必然抓到 P 帧（实测 `LAST 6460B/5pkts rounds=1`），
     * 而真正有问题的是那个 148KB 的 I 帧 —— 它 97% 的时间都不在"最近一帧"里。
     *
     * @par 阈值为什么是 50KB
     * 实测 P 帧 1.5~8KB，I 帧 121~148KB。50KB 能把两者干净分开。
     * @code
     *   P 帧: 1473B ~ 7584B
     *   I 帧: 121253B ~ 148340B
     * @endcode */
    guint64         u64_big_rounds_last;    /**< 最近一个大帧的批次跨度 */
    guint64         u64_big_span_last_us;   /**< 最近一个大帧的耗时 */
    guint64         u64_big_gap_last_us;    /**< ★ 最近大帧内相邻包最大间隔 */
    guint64         u64_big_rounds_max;     /**< 大帧批次跨度峰值 */
    guint64         u64_big_span_max_us;    /**< 大帧耗时峰值 */
    guint64         u64_big_gap_max_us;     /**< ★ 大帧内包间隔峰值 */
    guint32         u32_big_bytes_last;     /**< 最近大帧字节数 */
    guint32         u32_big_bytes_max;      /**< 最大帧字节数 */
    guint64         u64_big_cnt;            /**< 大帧个数 */
};

struct _GstWrtcPacerClass
{
    GstElementClass parent_class;
};

G_DEFINE_TYPE(GstWrtcPacer, gst_wrtc_pacer, GST_TYPE_ELEMENT)

/* ================================================================
 * 时间与速率运算辅助
 * ================================================================ */

/**
 * @brief   `PacingController::CurrentTime()`（含单调保护）
 *
 * @code
 *   Timestamp time = clock_->CurrentTime();
 *   if (time < last_timestamp_) { time = last_timestamp_; }
 *   last_timestamp_ = time;
 *   return time;
 * @endcode
 */
static GstClockTime pace_current_time(GstWrtcPacer *pst_self)
{
    GstClockTime u64_t = gst_util_get_timestamp();

    if (u64_t < pst_self->u64_last_timestamp)
    {
        GST_DEBUG_OBJECT(pst_self, "non-monotonic clock: %" GST_TIME_FORMAT
                         " -> %" GST_TIME_FORMAT,
                         GST_TIME_ARGS(pst_self->u64_last_timestamp),
                         GST_TIME_ARGS(u64_t));
        u64_t = pst_self->u64_last_timestamp;
    }

    pst_self->u64_last_timestamp = u64_t;
    return u64_t;
}

/**
 * @brief   `DataRate * TimeDelta` → 字节数
 *
 * @code
 *   adjusted_media_rate_ * delta    // DataRate × TimeDelta = DataSize
 * @endcode
 * 用**四舍五入**而非截断：libwebrtc 的 `DataSize` 是 double 语义的
 * 强类型，最后取整。截断会让每 tick 丢几十字节，长期就是速率偏差。
 *
 * @note 返回单位是**字节**（`DataSize`），不是比特。
 *
 * @par ★★ 单位陷阱（实测 2026-11-02 踩到）
 * `bps` 的单位是「比特/秒」，而 `media_debt_` 是**字节**。少除 8 会让：
 * @code
 *   40ms × 2.15Mbps ⇒ 算成 86000 字节（正确值 10752）
 *   ⇒ 债务封顶 ×8 ⇒ drain_time 全部失真 ⇒ 突发放大 8 倍
 *   ⇒ 实测 burst_peak 恰好等于 kMaxBurstSize(63000)，而不是 10752
 * @endcode
 */
static gint64 pace_rate_times(GstClockTime u64_ns, guint32 u32_bps)
{
    if (0u == u32_bps)
    {
        return 0;
    }

    /* bytes = ns × bps / 1e9 / 8 ；四舍五入 */
    return (gint64)(((gint64)u64_ns * (gint64)u32_bps
                     + (gint64)(GST_SECOND * 4)) / (gint64)(GST_SECOND * 8));
}

/**
 * @brief   字节数 / 速率 → 时长（ns）
 *
 * @code
 *   DataSize / DataRate = TimeDelta
 * @endcode
 *
 * @note `s64_bytes` 是**字节**，而 `u32_bps` 的单位是「比特/秒」—— 内部必须乘 8。
 *
 * @par ★★ 单位陷阱（与 `pace_rate_times()` 成对，必须同步）
 * 漏掉 `× 8` 会让 drain_time 算小 8 倍 ⇒ 断点推迟 8 倍 ⇒ 每次突发放大 8 倍。
 */
static GstClockTime pace_bytes_to_time(gint64 s64_bytes, guint32 u32_bps)
{
    if ((0u == u32_bps) || (s64_bytes <= 0))
    {
        return 0u;
    }

    /* ns = bytes × 8 × 1e9 / bps */
    return (GstClockTime)((s64_bytes * 8 * (gint64)GST_SECOND)
                          / (gint64)u32_bps);
}

/* ================================================================
 * 队列基本操作
 * ================================================================ */

/** 队列里所有 buffer 的总字节数（**调用方必须持锁**）*/
static guint64 queue_bytes_locked(GstWrtcPacer *pst_self)
{
    guint64 u64_total = 0u;
    GList  *pst_it;

    for (pst_it = pst_self->pst_queue->head; NULL != pst_it;
         pst_it = pst_it->next)
    {
        pace_item_t *pst_item = (pace_item_t *)pst_it->data;

        u64_total += (guint64)gst_buffer_get_size(pst_item->pst_buf);
    }

    return u64_total;
}

/** 释放一个队列元素（**调用方必须持锁**）*/
static void item_free(pace_item_t *pst_item)
{
    if (NULL == pst_item)
    {
        return;
    }

    if (NULL != pst_item->pst_buf)
    {
        (void)gst_buffer_unref(pst_item->pst_buf);
    }

    g_slice_free(pace_item_t, pst_item);
}

/** 清空队列（**调用方必须持锁**）*/
static void queue_clear_locked(GstWrtcPacer *pst_self)
{
    pace_item_t *pst_item;

    while (NULL != (pst_item = (pace_item_t *)g_queue_pop_head(
                        pst_self->pst_queue)))
    {
        item_free(pst_item);
    }

    pst_self->u32_queue_len      = 0u;
    pst_self->s64_queue_time_sum = 0;
}

/* ================================================================
 * 帧级诊断
 * ================================================================ */

/**
 * @brief 入队侧：按 RTP 时间戳归帧，记录该帧的字节数与包数
 *
 * @par 为什么不在这里测耗时
 * 入队是在**上游线程**（rtph264pay 的 streaming thread）里同步完成的，
 * 96 个包几乎在同一瞬间进队 —— 这个时刻不是「发出时刻」，
 * 拿它测时间毫无意义。
 * 真正的耗时在**发送侧**：从首包被 push 到末包被 push 之间的跨度。
 *
 * @param pst_self 元素
 * @param pst_buf  刚入队的 RTP 包
 */
static void frame_diag_on_enqueue(GstWrtcPacer *pst_self, GstBuffer *pst_buf)
{
    uint32_t u32_ts   = 0u;
    int32_t  b_marker = 0;

    if (0 == pace_rtp_parse(pst_buf, &u32_ts, &b_marker))
    {
        return;
    }

    if ((0 == pst_self->b_enq_valid) || (u32_ts != pst_self->u32_enq_ts))
    {
        /* 新的一帧开始：把上一帧的峰值结算掉 */
        if (0 != pst_self->b_enq_valid)
        {
            if (pst_self->u32_enq_bytes > pst_self->u32_frame_bytes_max)
            {
                pst_self->u32_frame_bytes_max = pst_self->u32_enq_bytes;
                pst_self->u32_frame_pkts_max  = pst_self->u32_enq_pkts;
            }

            /* ★ 最近一帧的字节数/包数在这里结算（此时本帧已完整入队）*/
            pst_self->u32_last_frame_bytes = pst_self->u32_enq_bytes;
            pst_self->u32_last_frame_pkts  = pst_self->u32_enq_pkts;
        }

        pst_self->u32_enq_ts    = u32_ts;
        pst_self->u32_enq_bytes = 0u;
        pst_self->u32_enq_pkts  = 0u;
        pst_self->b_enq_valid   = 1;
    }

    pst_self->u32_enq_bytes += (uint32_t)gst_buffer_get_size(pst_buf);
    pst_self->u32_enq_pkts++;

    /* marker=1 表示这是本帧最后一个包 ⇒ 立即结算 */
    if (0 != b_marker)
    {
        if (pst_self->u32_enq_bytes > pst_self->u32_frame_bytes_max)
        {
            pst_self->u32_frame_bytes_max = pst_self->u32_enq_bytes;
            pst_self->u32_frame_pkts_max  = pst_self->u32_enq_pkts;
        }
    }
}

/**
 * @brief 发送侧：记录一帧的包落在哪些批次、从首包到末包跨了多久
 *
 * @par 这是回答「I 帧分几次发出去、共用时多少」的唯一位置
 * @code
 *   批次（round） = 一次 gst_wrtc_pacer_task 里真正 push 了包的调用
 *   一帧跨的批次数 = round_last - round_first + 1
 *   span           = t(末包 push) - t(首包 push)
 * @endcode
 *
 * @par 判据
 * @code
 *   rounds == 1 且 span ≈ 0          ⇒ 一帧一次发完，健康
 *   rounds == 2 且 span ≈ 15.75ms    ⇒ 被 63KB 上限切开（就是我们怀疑的）
 *   span > 33.3ms                    ⇒ 必然丢帧（超过一帧间隔）
 * @endcode
 *
 * @param pst_self 元素
 * @param pst_buf  即将 push 的 RTP 包
 * @param u64_now  当前时刻
 */
static void frame_diag_on_push(GstWrtcPacer *pst_self, GstBuffer *pst_buf,
                               GstClockTime u64_now)
{
    uint32_t u32_ts   = 0u;
    int32_t  b_marker = 0;

    if (0 == pace_rtp_parse(pst_buf, &u32_ts, &b_marker))
    {
        return;
    }

    if ((0 == pst_self->b_pus_valid) || (u32_ts != pst_self->u32_pus_ts))
    {
        pst_self->u32_pus_ts        = u32_ts;
        pst_self->u64_pus_round_first = pst_self->u64_round_no;
        pst_self->u64_pus_round_last  = pst_self->u64_round_no;
        pst_self->u64_pus_t_first     = u64_now;
        pst_self->u64_pus_t_last      = u64_now;
        pst_self->u32_pus_bytes       = 0u;
        pst_self->u64_pus_gap_max_us  = 0u;
        pst_self->b_pus_valid         = 1;
    }
    else
    {
        pst_self->u64_pus_round_last = pst_self->u64_round_no;

        /* ★★ 帧内相邻包间隔 —— 这是判断「部分包晚到」的关键
         *
         * @par 为什么 `span`（首包→末包）不够
         * span=15ms 可能是「96 个包均匀分布」，也可能
         * 「前 63 个包在 0.5ms 内发完，然后停 14ms，最后 33 个包」。
         * 后者的 14ms 空洞就是用户说的「部分包超时」：
         * 接收端 jitter buffer 已经收到前 63 个包、等最后 33 个，
         * 若这个等待超过它的容忍度，整帧就被丢弃。
         *
         * @par 判据
         * @code
         *   gap_max < 2ms   ⇒ 包均匀，jitter buffer 压力小
         *   gap_max ≈ span  ⇒ 有一个大洞（多批之间的 debt 排空）
         *   gap_max > 20ms  ⇒ 会触发接收端丢帧
         * @endcode
         * ⚠️ 只在**同一批内**或**跨批**都会记录，所以它能直接
         *    暴露「批次边界」的位置和大小。*/
        {
            guint64 u64_gap_us = (guint64)((u64_now
                                            - pst_self->u64_pus_t_last)
                                           / 1000u);

            if (u64_gap_us > pst_self->u64_pus_gap_max_us)
            {
                pst_self->u64_pus_gap_max_us = u64_gap_us;
            }
        }

        pst_self->u64_pus_t_last = u64_now;
    }

    /* ★ 字节数在发送侧自己累计 —— 不能用入队侧的 `u32_last_frame_bytes`，
     *   那个在下一帧入队时就被覆盖了（pacer 是 FIFO，发第 N 帧时
     *   第 N+1 帧往往已经入队）。*/
    pst_self->u32_pus_bytes += (uint32_t)gst_buffer_get_size(pst_buf);

    /* marker=1 ⇒ 本帧最后一个包已发出，结算 */
    if (0 != b_marker)
    {
        guint64 u64_rounds = pst_self->u64_pus_round_last
                             - pst_self->u64_pus_round_first + 1u;
        guint64 u64_span_us = (guint64)((u64_now - pst_self->u64_pus_t_first)
                                        / 1000u);

        pst_self->u64_frame_cnt++;

        /* ★ 最近一帧：反映当前状态（max 会永远停在历史最差值）*/
        pst_self->u64_last_frame_rounds  = u64_rounds;
        pst_self->u64_last_frame_span_us = u64_span_us;

        /* ============================================================
         * ★★ 大帧（I 帧）专项结算
         *
         * @par 为什么用「入队时测得的字节数」而不是发送时累加
         * `frame_diag_on_push()` 只拿到单个 RTP 包，不知道整帧多大。
         * 而 `u32_last_frame_bytes` 是入队侧按 RTP 时间戳归帧算出来的
         * —— 它在**上一帧入队完成时**就已确定，与本帧的发送时刻一致。
         * ⚠️ 存在一个前提：入队必须先于发送（pacer 的固有顺序），
         *    所以结算本帧时 `u32_last_frame_bytes` 一定已经是本帧的值。
         * ============================================================ */
        if (pst_self->u32_pus_bytes >= WRTC_PACER_BIG_FRAME_BYTES)
        {
            pst_self->u64_big_cnt++;
            pst_self->u64_big_rounds_last  = u64_rounds;
            pst_self->u64_big_span_last_us = u64_span_us;
            pst_self->u64_big_gap_last_us  = pst_self->u64_pus_gap_max_us;
            pst_self->u32_big_bytes_last   = pst_self->u32_pus_bytes;

            if (u64_rounds > pst_self->u64_big_rounds_max)
            {
                pst_self->u64_big_rounds_max = u64_rounds;
            }

            if (u64_span_us > pst_self->u64_big_span_max_us)
            {
                pst_self->u64_big_span_max_us = u64_span_us;
            }

            if (pst_self->u64_pus_gap_max_us > pst_self->u64_big_gap_max_us)
            {
                pst_self->u64_big_gap_max_us = pst_self->u64_pus_gap_max_us;
            }

            if (pst_self->u32_pus_bytes > pst_self->u32_big_bytes_max)
            {
                pst_self->u32_big_bytes_max = pst_self->u32_pus_bytes;
            }
        }

        if (u64_rounds > pst_self->u64_frame_rounds_max)
        {
            pst_self->u64_frame_rounds_max = u64_rounds;
        }

        if (u64_span_us > pst_self->u64_frame_span_max_us)
        {
            pst_self->u64_frame_span_max_us = u64_span_us;
        }

        pst_self->b_pus_valid = 0;
    }
}

/**
 * @brief   `PrioritizedPacketQueue::UpdateAverageQueueTime(now)`
 *
 * @code
 *   TimeDelta delta = now - last_update_time_;
 *   if (paused_) { pause_time_sum_ += delta; }
 *   else         { queue_time_sum_ += delta * size_packets_; }
 *   last_update_time_ = now;
 * @endcode
 *
 * ★ 本项目从不 `paused_`，所以 `pause_time_sum_` 恒为 0，省掉。
 */
static void queue_update_average_time_locked(GstWrtcPacer *pst_self,
                                             GstClockTime u64_now)
{
    GstClockTimeDiff s64_delta;

    if (u64_now == pst_self->u64_queue_stat_update)
    {
        return;
    }

    if (u64_now < pst_self->u64_queue_stat_update)
    {
        /* 时钟倒退（理论上 CurrentTime 已保护，双保险）*/
        pst_self->u64_queue_stat_update = u64_now;
        return;
    }

    if (0u == pst_self->b_paused)
    {
        s64_delta = (GstClockTimeDiff)(u64_now
                                       - pst_self->u64_queue_stat_update);
        pst_self->s64_queue_time_sum +=
            s64_delta * (GstClockTimeDiff)pst_self->u32_queue_len;
    }

    pst_self->u64_queue_stat_update = u64_now;
}

/**
 * @brief   `PrioritizedPacketQueue::AverageQueueTime()`
 *
 * @code
 *   if (size_packets_ == 0) return TimeDelta::Zero();
 *   return queue_time_sum_ / size_packets_;
 * @endcode
 */
static GstClockTimeDiff queue_average_time_locked(GstWrtcPacer *pst_self)
{
    if (0u == pst_self->u32_queue_len)
    {
        return 0;
    }

    return pst_self->s64_queue_time_sum
           / (GstClockTimeDiff)pst_self->u32_queue_len;
}

/**
 * @brief   入队（对应 `PrioritizedPacketQueue::Push` + `EnqueuePacket`）
 *
 * ★ `[偏离]` libwebrtc 用 `PrioritizedPacketQueue`（按优先级+入队时刻排序），
 *   本项目是**单视频流、单一优先级**，FIFO 与它**完全等价**。
 */
static void queue_push_locked(GstWrtcPacer *pst_self, GstBuffer *pst_buf,
                              GstClockTime u64_now)
{
    pace_item_t *pst_item;

    /* ★ 必须先更新统计，再改 size_packets_ —— 否则历史包会被多计时间 */
    queue_update_average_time_locked(pst_self, u64_now);

    pst_item = g_slice_new(pace_item_t);
    pst_item->pst_buf        = pst_buf;
    /* ★ `[偏离]` libwebrtc 存的是 `enqueue_time - pause_time_sum_`，
     *   本项目 `pause_time_sum_` 恒 0 ⇒ 直接存入队时刻，等价。 */
    pst_item->u64_enqueue_ns = u64_now;

    (void)g_queue_push_tail(pst_self->pst_queue, pst_item);
    pst_self->u32_queue_len++;
}

/**
 * @brief   出队（对应 `PrioritizedPacketQueue::Pop` → `DequeuePacketInternal`）
 *
 * @code
 *   TimeDelta time_in_non_paused_state =
 *       last_update_time_ - packet.enqueue_time - pause_time_sum_;
 *   queue_time_sum_ -= time_in_non_paused_state;
 * @endcode
 *
 * @return 弹出的 buffer（调用方负责 push 或 unref）；NULL = 队列空
 */
static GstBuffer *queue_pop_locked(GstWrtcPacer *pst_self)
{
    pace_item_t *pst_item;
    GstBuffer   *pst_buf;
    GstClockTimeDiff s64_in_queue;

    pst_item = (pace_item_t *)g_queue_pop_head(pst_self->pst_queue);
    if (NULL == pst_item)
    {
        return NULL;
    }

    s64_in_queue = (GstClockTimeDiff)(pst_self->u64_queue_stat_update
                                      - pst_item->u64_enqueue_ns);
    if (s64_in_queue < 0)
    {
        s64_in_queue = 0;
    }

    pst_self->s64_queue_time_sum -= s64_in_queue;
    if (pst_self->s64_queue_time_sum < 0)
    {
        /* 浮点/取整误差兜底，避免负数累积 */
        pst_self->s64_queue_time_sum = 0;
    }

    if (0u != pst_self->u32_queue_len)
    {
        pst_self->u32_queue_len--;
    }

    pst_buf              = pst_item->pst_buf;
    pst_item->pst_buf    = NULL;      /* 所有权转移给调用方 */
    g_slice_free(pace_item_t, pst_item);

    return pst_buf;
}

/** `PrioritizedPacketQueue::UpdateAverageQueueTime(now)` —— 见下方实现 */
static void queue_update_average_time_locked(GstWrtcPacer *pst_self,
                                             GstClockTime u64_now);

/** `PacingController::UpdateTimeAndGetElapsed(now)` —— 声明见下方实现 */
static GstClockTimeDiff update_time_and_get_elapsed(GstWrtcPacer *pst_self,
                                                    GstClockTime u64_now);

/* ================================================================
 * 债务模型（对应 `UpdateBudget*`）
 * ================================================================ */

/**
 * @brief   `PacingController::UpdateBudgetWithElapsedTime(delta)`
 *
 * @code
 *   media_debt_ -= std::min(media_debt_, adjusted_media_rate_ * delta);
 *   padding_debt_ -= std::min(padding_debt_, padding_rate_ * delta);
 * @endcode
 *
 * ★ 关键：`-=` 用了 `min` ⇒ **债务不会降到 0 以下**。
 *   这与 `IntervalBudget` 的 `bytes_remaining_`（可为负）**本质不同**。
 *
 * ★ `[偏离]` `padding_rate_` 恒为 0（无 FEC/RTX/probe）⇒ `padding_debt_` 恒 0，
 *   省略该行不影响任何行为。
 */
static void budget_with_elapsed_time(GstWrtcPacer *pst_self,
                                     GstClockTimeDiff s64_delta_ns)
{
    gint64 s64_debit;

    if (s64_delta_ns <= 0)
    {
        return;
    }

    s64_debit = pace_rate_times((GstClockTime)s64_delta_ns,
                                pst_self->u32_adjusted_rate);

    if (pst_self->s64_media_debt < s64_debit)
    {
        /* min(media_debt_, ...) 就是 media_debt_ 本身 ⇒ 直接减到 0 */
        pst_self->s64_media_debt = 0;
    }
    else
    {
        pst_self->s64_media_debt -= s64_debit;
    }
}

/**
 * @brief   `PacingController::UpdateBudgetWithSentData(size)`
 *
 * @code
 *   media_debt_ += size;
 *   media_debt_  = std::min(media_debt_, adjusted_media_rate_ * kMaxDebtInTime);
 *   padding_debt_ += size;
 *   padding_debt_  = std::min(padding_debt_, padding_rate_ * kMaxDebtInTime);
 * @endcode
 *
 * ★ 封顶 `rate × 500ms` 就是「最多能欠多少」。低于 500ms 时债务正常增长，
 *   超过就钳住 —— 这样即使队列极长也不会算出荒谬的 drain_time。
 */
static void budget_with_sent_data(GstWrtcPacer *pst_self, guint64 u64_size)
{
    gint64 s64_cap = pace_rate_times((GstClockTime)WRTC_PACER_MAX_DEBT_NS,
                                     pst_self->u32_adjusted_rate);

    pst_self->s64_media_debt += (gint64)u64_size;

    if (pst_self->s64_media_debt > s64_cap)
    {
        pst_self->s64_media_debt = s64_cap;
    }
}

/* ================================================================
 * 调度决策（对应 `NextSendTime` / `GetPendingPacket`）
 * ================================================================ */

/**
 * @brief   `PacingController::NextUnpacedSendTime()`
 *
 * @code
 *   if (!pace_audio_) { ... audio ... }
 *   if (fast_retransmissions_) { ... retransmission ... }
 *   return Timestamp::MinusInfinity();
 * @endcode
 *
 * @return  TRUE = 「有不被 paced 的包」（即不是 MinusInfinity）
 *
 * @par `[偏离]` 说明
 * 本项目 `pace_audio_ = TRUE`（音频走独立 sink，不经过本元素），
 * `fast_retransmissions_ = FALSE`（未启 field trial）⇒ 恒返回 MinusInfinity
 * ⇒ 调用方那个 `if (NextUnpacedSendTime().IsInfinite())` 恒成立。
 * 保留函数形式是为了让对应关系一目了然。
 */
static gboolean pace_has_unpaced(GstWrtcPacer *pst_self)
{
    (void)pst_self;
    return FALSE;
}

/**
 * @brief   `PacingController::NextSendTime()`
 *
 * @code
 *   if (paused_) return last_send_time_ + kPausedProcessInterval;
 *   // probing / unpaced 分支省略（本项目不启用）
 *   if (congested_ || !seen_first_packet_)
 *       return last_send_time_ + kCongestedPacketInterval;
 *
 *   if (adjusted_media_rate_ > 0 && !queue.Empty()) {
 *       TimeDelta drain_time = media_debt_ / adjusted_media_rate_;
 *       TimeDelta send_burst_interval =
 *           std::min(send_burst_interval_,
 *                    kMaxBurstSize / adjusted_media_rate_);
 *       next = last_process_time_
 *              + ((send_burst_interval > drain_time) ? 0 : drain_time);
 *   } else { ... padding / nothing ... }
 *
 *   if (send_padding_if_silent_)
 *       next = min(next, last_send_time_ + kPausedProcessInterval);
 *   return next;
 * @endcode
 *
 * ★ 这就是「允许多大突发」的唯一来源：`send_burst_interval`（40ms）。
 *   欠债 ≤ 40ms 的数据量时 `next = last_process_time_`（≤ now）⇒ 可连发。
 */
static GstClockTime pace_next_send_time_locked(GstWrtcPacer *pst_self)
{
    GstClockTime u64_drain;
    GstClockTime u64_burst;

    if (0u != pst_self->b_paused)
    {
        return pst_self->u64_last_send_time + (GstClockTime)WRTC_PACER_PAUSED_NS;
    }

    /* probing 不启用、unpaced 不存在 ⇒ 跳过两个分支 */

    if ((0u != pst_self->b_congested) || (0u == pst_self->b_seen_first_packet))
    {
        return pst_self->u64_last_send_time
               + (GstClockTime)WRTC_PACER_PAUSED_NS;
    }

    if ((0u != pst_self->u32_adjusted_rate) &&
        (NULL != pst_self->pst_queue->head))
    {
        u64_drain = pace_bytes_to_time(pst_self->s64_media_debt,
                                       pst_self->u32_adjusted_rate);

        /* kMaxBurstSize / adjusted_media_rate_ */
        u64_burst = pace_bytes_to_time((gint64)WRTC_PACER_MAX_BURST_BYTES,
                                       pst_self->u32_adjusted_rate);

        if (u64_burst > pst_self->u64_send_burst_interval)
        {
            u64_burst = pst_self->u64_send_burst_interval;
        }

        return pst_self->u64_last_process_time
               + ((u64_burst > u64_drain) ? 0u : u64_drain);
    }

    /* padding_rate_ == 0 且队列空 ⇒ 落到 else 分支 */
    return pst_self->u64_last_process_time + (GstClockTime)WRTC_PACER_PAUSED_NS;
}

/**
 * @brief   `PacingController::GetPendingPacket(pacing_info, target, now)`
 *
 * @code
 *   if (packet_queue_.Empty()) return nullptr;
 *   if (NextUnpacedSendTime().IsInfinite() && !is_probe) {
 *       if (congested_) return nullptr;
 *       if (now <= target_send_time && send_burst_interval_.IsZero()) {
 *           TimeDelta flush_time = media_debt_ / adjusted_media_rate_;
 *           if (now + flush_time > target_send_time) return nullptr;
 *       }
 *   }
 *   return packet_queue_.Pop();
 * @endcode
 *
 * ★ `send_burst_interval_` = 40ms ≠ 0 ⇒ 内层那个 `flush_time` 检查
 *   **整段不会执行**（照抄，不删，保留对应关系）。
 *
 * @return 弹出的 buffer；NULL = 现在不能发
 */
static GstBuffer *pace_get_pending_packet_locked(GstWrtcPacer *pst_self,
                                                 GstClockTime u64_target,
                                                 GstClockTime u64_now)
{
    (void)u64_target;

    if (NULL == pst_self->pst_queue->head)
    {
        return NULL;
    }

    if (0 == pace_has_unpaced(pst_self))
    {
        if (0u != pst_self->b_congested)
        {
            return NULL;
        }

        if ((u64_now <= u64_target) &&
            (0u == pst_self->u64_send_burst_interval))
        {
            GstClockTime u64_flush =
                pace_bytes_to_time(pst_self->s64_media_debt,
                                   pst_self->u32_adjusted_rate);

            if ((u64_now + u64_flush) > u64_target)
            {
                return NULL;
            }
        }
    }

    return queue_pop_locked(pst_self);
}

/**
 * @brief   `PacingController::MaybeUpdateMediaRateDueToLongQueue(now)`
 *
 * @code
 *   adjusted_media_rate_ = pacing_rate_;
 *   if (!drain_large_queues_) return;
 *   queue_size_data = QueueSizeData();
 *   if (queue_size_data > 0) {
 *       packet_queue_.UpdateAverageQueueTime(now);
 *       avg_time_left = std::max(TimeDelta::Millis(1),
 *                                queue_time_limit_ - packet_queue_.AverageQueueTime());
 *       min_rate_needed = queue_size_data / avg_time_left;
 *       if (min_rate_needed > pacing_rate_) adjusted_media_rate_ = min_rate_needed;
 *   }
 * @endcode
 *
 * ★★ 这是 libwebrtc 处理「队列过长」的**唯一**手段：
 *    **临时提高发送速率**，让队列在 `queue_time_limit` 内排空。
 *    它**不会**把数据块整个推出去 —— 那正是旧实现（照抄 rtpgccbwe）的病根。
 *
 * @par 举例（实测场景）
 * @code
 *   队列 239KB，平均停留 900ms，queue_time_limit = 2000ms
 *   avg_time_left = 2000 - 900 = 1100ms
 *   min_rate_needed = 239000×8 / 1.1s = 1.74 Mbps
 *   若 pacing_rate_ = 2.15 Mbps ⇒ 不需要提速
 *   ⇒ 只是在正常速率下慢慢排，不会有任何突发
 * @endcode
 */
static void pace_maybe_update_rate_locked(GstWrtcPacer *pst_self,
                                          GstClockTime u64_now)
{
    guint64 u64_queue_bytes;
    GstClockTimeDiff s64_avg;
    GstClockTimeDiff s64_left;
    guint32 u32_need;

    pst_self->u32_adjusted_rate = pst_self->u32_pacing_rate;

    u64_queue_bytes = queue_bytes_locked(pst_self);
    if (0u == u64_queue_bytes)
    {
        return;
    }

    queue_update_average_time_locked(pst_self, u64_now);

    s64_avg  = queue_average_time_locked(pst_self);
    s64_left = (GstClockTimeDiff)pst_self->u64_queue_time_limit - s64_avg;

    if (s64_left < (GstClockTimeDiff)WRTC_PACER_MIN_SLEEP_NS)
    {
        s64_left = (GstClockTimeDiff)WRTC_PACER_MIN_SLEEP_NS;
    }

    /* min_rate_needed = queue_size_data / avg_time_left
     *
     * @par ★★ 必须用 64 位算（实测 2026-11-02 溢出）
     * @code
     *   queue = 3409607B, left = 1ms
     *   3409607 × 8 × 1e9 / 1e6 = 2.7e10
     *   guint32 上限 4.29e9 ⇒ **溢出截断** ⇒ 得到 941184
     * @endcode
     * 后果：`adjusted_rate` 反而**变小** ⇒ 债务还不清 ⇒ 输出停止
     * ⇒ 队列堆到 3.4MB。⇐ 这就是线上卡死的第二个原因。
     */
    {
        gint64 s64_need = ((gint64)u64_queue_bytes * 8
                           * (gint64)GST_SECOND) / s64_left;

        /* 上限 = 目标速率的 100 倍（防御异常队列，避免荒谬值）*/
        gint64 s64_ceil = (gint64)pst_self->u32_pacing_rate * 100;

        if (s64_need > s64_ceil)
        {
            s64_need = s64_ceil;
        }

        u32_need = (guint32)s64_need;
    }

    if (u32_need > pst_self->u32_pacing_rate)
    {
        pst_self->u32_adjusted_rate = u32_need;
        pst_self->u64_drain_boost++;
    }
}

/* ================================================================
 * 主循环（对应 `ProcessPackets`）
 * ================================================================ */

/**
 * @brief   `PacingController::ShouldSendKeepalive(now)`
 *
 * @code
 *   if (send_padding_if_silent_ || paused_ || congested_ || !seen_first_packet_) {
 *       if (now - last_send_time_ >= kCongestedPacketInterval) return true;
 *   }
 *   return false;
 * @endcode
 */
static gboolean pace_should_send_keepalive_locked(GstWrtcPacer *pst_self,
                                                  GstClockTime u64_now)
{
    if ((0u != pst_self->b_paused) ||
        (0u != pst_self->b_congested) ||
        (0u == pst_self->b_seen_first_packet))
    {
        if ((u64_now - pst_self->u64_last_send_time)
            >= (GstClockTime)WRTC_PACER_PAUSED_NS)
        {
            return TRUE;
        }
    }

    return FALSE;
}

/**
 * @brief   ★★ 主体：`PacingController::ProcessPackets()`
 *
 * @par 与 C++ 的对应（逐段）
 * @code
 *   now = CurrentTime()                                  ← pace_current_time()
 *   ShouldSendKeepalive(now) → OnPacketSent(kPadding…)   ← 本项目无 padding
 *   if (paused_) return
 *   target_send_time = NextSendTime()
 *   if (now < target_send_time) { UpdateBudgetWithElapsedTime(UpdateTimeAndGetElapsed(now)); return; }
 *   elapsed = UpdateTimeAndGetElapsed(target_send_time)
 *   if (elapsed > 0) UpdateBudgetWithElapsedTime(elapsed)
 *
 *   loop:
 *       packet = GetPendingPacket(...)
 *       if (packet == nullptr) break          ← PaddingToAdd()==0 ⇒ break
 *       SendPacket(packet)
 *       OnPacketSent(type, size, now)         ← last_send_time_ = now; debt += size
 *       target_send_time = NextSendTime()
 *       if (target_send_time > now) break
 *       UpdateBudgetWithElapsedTime(UpdateTimeAndGetElapsed(target_send_time))
 *
 *   MaybeUpdateMediaRateDueToLongQueue(CurrentTime())
 * @endcode
 *
 * @param ppst_out  出参：本次要 push 的 buffer 链表（**锁外 push**）
 * @param pu64_sleep_out 出参：下次唤醒前应睡多久
 * @param pb_eos_out 出参：TRUE = 队列已空且有待发 EOS
 * @param pb_again_out 出参：TRUE = 应立即再调一次（对应 libwebrtc 的
 *        `while (next_send_time <= now) ProcessPackets();` 追赶循环）
 * @return GST_FLOW_OK 或下游错误码
 */
static GstFlowReturn pace_process_packets_locked(GstWrtcPacer *pst_self,
                                                 GList **ppst_out,
                                                 GstClockTime *pu64_sleep_out,
                                                 gboolean *pb_eos_out,
                                                 gboolean *pb_again_out)
{
    GstClockTime u64_now;
    GstClockTime u64_target;
    GstClockTimeDiff s64_elapsed;
    guint64      u64_send_bytes = 0u;
    guint32      u32_iter;
    GstClockTime u64_next_sleep;

    *ppst_out       = NULL;
    *pb_eos_out     = FALSE;
    *pb_again_out   = FALSE;
    *pu64_sleep_out = (GstClockTime)WRTC_PACER_PAUSED_NS;

    u64_now = pace_current_time(pst_self);


    /* ================================================================
     * ★ `[偏离]` 直通分支（`pacing_rate == 0`）
     *
     * @par 为什么 libwebrtc 没有这一段
     * 它的 pacer 始终有非零 `pacing_rate_`（由 BWE 注入），
     * 不存在"关闭整形"的模式。本项目需要一个开关便于对比验证，
     * 所以显式处理：**不整形，全部立即放行**。
     *
     * @par 为什么不能用"rate=0 走正常流程"
     * `adjusted_media_rate_ == 0` ⇒ `NextSendTime()` 落到 else 分支，
     * 返回 `last_process_time + 500ms` ⇒ 变成**每 500ms 放一批**的怪异行为。
     * 实测：`[A] bitrate=0` 花了 781ms 才发完 90 个包。
     * ⇒ 必须单独短路。
     * ================================================================ */
    if (0u == pst_self->u32_pacing_rate)
    {
        GstBuffer *pst_b;

        while (NULL != (pst_b = queue_pop_locked(pst_self)))
        {
            *ppst_out = g_list_append(*ppst_out, pst_b);
            pst_self->u64_pkts_out++;
            u64_send_bytes += (guint64)gst_buffer_get_size(pst_b);
        }

        pst_self->u64_last_process_time = u64_now;
        pst_self->u64_last_send_time    = u64_now;

        if (u64_send_bytes > pst_self->u64_burst_max)
        {
            pst_self->u64_burst_max = u64_send_bytes;
        }

        if ((0 != pst_self->b_eos_pending) &&
            (NULL == pst_self->pst_queue->head))
        {
            *pb_eos_out             = TRUE;
            pst_self->b_eos_pending = FALSE;
        }

        *pu64_sleep_out = (GstClockTime)WRTC_PACER_PAUSED_NS;
        return GST_FLOW_OK;
    }

    /* ---- keepalive（本项目无 padding sender ⇒ 只更新 last_send_time_）---- */
    if (0 != pace_should_send_keepalive_locked(pst_self, u64_now))
    {
        /* C++: OnPacketSent(kPadding, keepalive_data_sent=0, now) */
        pst_self->u64_last_send_time = u64_now;
    }

    if (0u != pst_self->b_paused)
    {
        return GST_FLOW_OK;
    }

    /* ---- target_send_time = NextSendTime() ---- */
    u64_target = pace_next_send_time_locked(pst_self);

    if (u64_now < u64_target)
    {
        /* ============================================================
         * ★★ 对应 C++：
         * @code
         *   if (now + early_execute_margin < target_send_time) {
         *       UpdateBudgetWithElapsedTime(UpdateTimeAndGetElapsed(now));
         *       return;
         *   }
         * @endcode
         *
         * @par 漏了还债会死锁（实测 2026-11-02）
         * 之前只调了 `update_time_and_get_elapsed()` 却**丢掉了返回值**：
         * @code
         *   debt = 63743B（封顶值）
         *   task 每轮：now < target ⇒ 只更新 last_process_time，
         *              **debt 不减** ⇒ next = last_process + drain_time 永远很远
         *   ⇒ 一个包都发不出（out 冻结在 4150）
         *   ⇒ 队列涨到 3.4MB ⇒ jitter buffer 全部超时 ⇒ NACK 381 / PLI 27
         * @endcode
         * ⇒ **必须把 elapsed 喂给 `budget_with_elapsed_time()`**。
         * ============================================================ */
        GstClockTimeDiff s64_idle = update_time_and_get_elapsed(pst_self,
                                                               u64_now);

        if (s64_idle > 0)
        {
            budget_with_elapsed_time(pst_self, s64_idle);
        }

        /* ============================================================
         * ★★ 睡眠时长必须**基于推进后的状态重算**（2026-11-02 修正）
         *
         * @par 原先的写法（错误）
         * @code
         *   target = NextSendTime();          // 基于旧 last_process_time_
         *   if (now < target) {
         *       update_time_and_get_elapsed(now);  // last_process_ 已 = now
         *       sleep = target - now;              // ← 却按旧 target 睡
         *   }
         * @endcode
         * `last_process_time_` 推进到 `now` 之后，`NextSendTime()` 的结果
         * **已经变了**，此时再按旧 `target` 睡最多 500ms 就会造成：
         * @code
         *   醒来时 (now' - last_process_time_) = 500ms
         *   ⇒ 远超 send_burst_interval(40ms)
         *   ⇒ drain_time 判据失效，整帧被一次喷出（实测 burst 47~50KB）
         * @endcode
         *
         * @par 为什么要重算
         * libwebrtc 在 `ProcessPackets()` 返回后由 `MaybeProcessPackets()`
         * **立刻按新的 `NextSendTime()` 重新调度**，所以它不需要这段。
         * 我们的 task 自己算睡眠，必须自己做同样的事。
         *
         * @par 这不是"额外逻辑"，而是 libwebrtc 调度语义的等价实现
         * `sleep = NextSendTime() - now`，其中 `NextSendTime()` 在
         * `UpdateTimeAndGetElapsed()` **之后**求值。
         * ============================================================ */
        {
            GstClockTime u64_t_after = pace_next_send_time_locked(pst_self);
            GstClockTime u64_n_after = pace_current_time(pst_self);

            *pu64_sleep_out = (u64_t_after > u64_n_after)
                              ? (u64_t_after - u64_n_after)
                              : (GstClockTime)WRTC_PACER_MIN_SLEEP_NS;
        }

        return GST_FLOW_OK;
    }

    s64_elapsed = update_time_and_get_elapsed(pst_self, u64_target);

    if (s64_elapsed > 0)
    {
        budget_with_elapsed_time(pst_self, s64_elapsed);
    }

    /* ============ 发送循环 ============ */
    for (u32_iter = 0u; u32_iter < (guint32)PACE_CIRCUIT_BREAKER; u32_iter++)
    {
        GstBuffer *pst_buf;

        pst_buf = pace_get_pending_packet_locked(pst_self, u64_target, u64_now);

        if (NULL == pst_buf)
        {
            /* C++: PaddingToAdd() == 0 ⇒ break */
            break;
        }

        *ppst_out = g_list_append(*ppst_out, pst_buf);
        pst_self->u64_pkts_out++;

        u64_send_bytes += (guint64)gst_buffer_get_size(pst_buf);

        /* ---- OnPacketSent() ---- */
        pst_self->u64_last_send_time = u64_now;
        budget_with_sent_data(pst_self,
                              (guint64)gst_buffer_get_size(pst_buf));

        u64_target = pace_next_send_time_locked(pst_self);

        if (u64_target > u64_now)
        {
            break;
        }

        {
            GstClockTimeDiff s64_e2 = update_time_and_get_elapsed(pst_self,
                                                                 u64_target);

            if (s64_e2 > 0)
            {
                budget_with_elapsed_time(pst_self, s64_e2);
            }
        }
    }

    /* ---- circuit breaker ---- */
    if (u32_iter >= (guint32)PACE_CIRCUIT_BREAKER)
    {
        GST_ELEMENT_WARNING(pst_self, RESOURCE, SETTINGS,
                            ("pacing exceeded max iterations"), (NULL));
        pst_self->u64_last_send_time    = u64_now;
        pst_self->u64_last_process_time = u64_now;
    }

    if (0u != u64_send_bytes)
    {
        pst_self->u64_bytes_out += u64_send_bytes;

        if (u64_send_bytes > pst_self->u64_burst_max)
        {
            pst_self->u64_burst_max = u64_send_bytes;
        }
    }
    else
    {
        pst_self->u64_empty_ticks++;
    }

    /* ---- MaybeUpdateMediaRateDueToLongQueue(CurrentTime()) ---- */
    pace_maybe_update_rate_locked(pst_self, pace_current_time(pst_self));

    /* ---- EOS：队列空了才放行 ---- */
    if ((0 != pst_self->b_eos_pending) &&
        (NULL == pst_self->pst_queue->head))
    {
        *pb_eos_out             = TRUE;
        pst_self->b_eos_pending = FALSE;
    }

    /* ================================================================
     * ---- 计算下次唤醒间隔 / 是否需要立刻再跑一轮 ----
     *
     * @par ★★★ 这是 libwebrtc 的「追赶循环」（`task_queue_paced_sender.cc`）
     * @code
     *   while (next_send_time <= now + early_execute_margin) {
     *       pacing_controller_.ProcessPackets();
     *       next_send_time = pacing_controller_.NextSendTime();
     *   }
     * @endcode
     *
     * @par 为什么不能只调一次（实测 2026-11-02）
     * 单次调用里，发送循环的退出条件是 `NextSendTime() > now`。
     * 而 `NextSendTime()` 基于 `last_process_time_`，它每轮只被推进
     * 一点点（`drain_time`）。若 `last_process_time_` 落后 `now` 很多
     * （task 长睡后醒来），单次调用就要发完**整段落后时间对应**的数据：
     * @code
     *   last_process 落后 300ms ⇒ 单次调用发 300ms×rate ≈ 90KB
     *   实测 burst_peak = 50000~74000B（正是一个 I 帧的量）
     * @endcode
     * 而 libwebrtc 会**反复调用**，每次只发 `send_burst_interval` 的量，
     * 逐步把 `last_process_time_` 追到 `now`。
     *
     * @par 每轮的突发上限依然生效
     * 每轮循环内都有 `if (NextSendTime() > now) break;`，
     * 所以单轮最多发 `send_burst_interval × rate`。
     * 「追赶」= 多次「一个窗口」，而不是一次「所有积压」。
     * ================================================================ */
    {
        GstClockTime u64_t2 = pace_next_send_time_locked(pst_self);
        GstClockTime u64_tn = pace_current_time(pst_self);

        if (u64_t2 <= u64_tn)
        {
            /* 还落后 ⇒ 再跑一轮（对应 C++ 外层 while）*/
            *pb_again_out   = TRUE;
            *pu64_sleep_out = (GstClockTime)WRTC_PACER_MIN_SLEEP_NS;
        }
        else
        {
            *pb_again_out   = FALSE;
            *pu64_sleep_out = u64_t2 - u64_tn;

            if (*pu64_sleep_out < (GstClockTime)WRTC_PACER_MIN_SLEEP_NS)
            {
                *pu64_sleep_out = (GstClockTime)WRTC_PACER_MIN_SLEEP_NS;
            }
        }
    }

    (void)u64_next_sleep;

    return GST_FLOW_OK;
}

/**
 * @brief   `PacingController::UpdateTimeAndGetElapsed(now)`
 *
 * @code
 *   if (last_process_time_.IsMinusInfinity() || now < last_process_time_)
 *       return TimeDelta::Zero();
 *   TimeDelta elapsed_time = now - last_process_time_;
 *   last_process_time_ = now;
 *   if (elapsed_time > kMaxElapsedTime) elapsed_time = kMaxElapsedTime;
 *   return elapsed_time;
 * @endcode
 *
 * @par ★★ 坑：`GST_CLOCK_TIME_NONE` **不能**当 MinusInfinity 用
 * C++ 的 `Timestamp::MinusInfinity()` 参与加减时是 `-inf` 语义；
 * 但 `GST_CLOCK_TIME_NONE` 是 `0xFFFFFFFFFFFFFFFF` —— 一个**巨大的正数**。
 * @code
 *   last_process_time = NONE
 *   next = NONE + 40ms  ⇒ **无符号回绕** ⇒ 变成 ~40ms 的小值
 *   ⇒ now (真实时钟) > next ⇒ 永远认为「可以发」
 *   ⇒ 主循环 65536 次空转，且 elapsed 恒为 0（因为 NONE 被判为无效）
 *   ⇒ **死循环 / 一次性喷完整个队列**
 * @endcode
 * 实测就是卡死在这里（2026-11-02）。
 * ⇒ 初值必须是**真实当前时刻**，与 C++ 构造函数里的
 *   `last_process_time_(clock->CurrentTime())` 一致。
 *   保留 `NONE` 判断只为处理「时钟倒退」，正常情况下不会命中。
 */
static GstClockTimeDiff update_time_and_get_elapsed(GstWrtcPacer *pst_self,
                                                    GstClockTime u64_now)
{
    GstClockTimeDiff s64_elapsed;

    if ((!GST_CLOCK_TIME_IS_VALID(pst_self->u64_last_process_time)) ||
        (u64_now < pst_self->u64_last_process_time))
    {
        return 0;
    }

    s64_elapsed = (GstClockTimeDiff)(u64_now - pst_self->u64_last_process_time);
    pst_self->u64_last_process_time = u64_now;

    if (s64_elapsed > (GstClockTimeDiff)WRTC_PACER_MAX_ELAPSED_NS)
    {
        GST_LOG_OBJECT(pst_self, "elapsed %" GST_TIME_FORMAT
                       " > kMaxElapsedTime, clamping",
                       GST_TIME_ARGS((GstClockTime)s64_elapsed));
        s64_elapsed = (GstClockTimeDiff)WRTC_PACER_MAX_ELAPSED_NS;
    }

    return s64_elapsed;
}

/* ============================ task ============================ */

/**
 * @brief   src pad task —— 驱动 `ProcessPackets()`
 *
 * @par 为什么不是固定 5ms tick
 * C++ 侧是 `NextSendTime()` 计算出精确时刻，由 TaskQueue 定点唤醒。
 * 固定 tick 会引入量化误差（5ms 粒度在 2.2Mbps 下 = 1375 字节，
 * 大于一个 RTP 包 ⇒ 每 tick 只能发一个包，余数浪费）。
 * 这里照 libwebrtc 的做法：**按 NextSendTime 睡**，最短 1ms（kMinSleepTime）。
 */
static void gst_wrtc_pacer_task(gpointer p_user)
{
    GstWrtcPacer *pst_self = (GstWrtcPacer *)p_user;
    GstPad       *pst_pad  = pst_self->pst_src;
    GList        *pst_send = NULL;
    GstClockTime  u64_sleep = (GstClockTime)WRTC_PACER_PAUSED_NS;
    gboolean      b_eos = FALSE;
    gboolean      b_stop = FALSE;
    GstFlowReturn e_flow = GST_FLOW_OK;

    (void)g_mutex_lock(&pst_self->st_lock);

    pst_self->u64_ticks++;

    if (0u != pst_self->b_flushing)
    {
        /* ★ 用 cond 等而非 g_usleep —— 否则 stop_task 要等满 1ms 才退出，
         *   而且 flush 后的重新激活也无法立即生效。*/
        gint64 s64_dl = g_get_monotonic_time() + 1000;

        if (0 == pst_self->b_wakeup)
        {
            (void)g_cond_wait_until(&pst_self->st_cond, &pst_self->st_lock,
                                    s64_dl);
        }
        pst_self->b_wakeup = FALSE;

        (void)g_mutex_unlock(&pst_self->st_lock);
        return;
    }

    /* ================================================================
     * ★★★ libwebrtc 的「追赶循环」（`task_queue_paced_sender.cc`）
     *
     * @code
     *   while (next_send_time <= now + early_execute_margin) {
     *       pacing_controller_.ProcessPackets();
     *       next_send_time = pacing_controller_.NextSendTime();
     *   }
     * @endcode
     *
     * @par 为什么必须循环（实测 2026-11-02）
     * 单次调用里发送循环的退出条件是 `NextSendTime() > now`，
     * 而 `NextSendTime()` 依赖 `last_process_time_`，它每轮只推进
     * `drain_time`（很小）。所以若 `last_process_time_` 落后 `now`
     * （task 长睡后醒来），**单次调用会把落后时长的数据全部发完**：
     * @code
     *   last_process 落后 300ms ⇒ 一次发出 300ms×rate ≈ 90KB
     *   实测 burst_peak = 50000~74000B（恰好一个 I 帧）
     * @endcode
     * 循环调用则每轮只发 `send_burst_interval` 的量，逐步追平。
     * 「追赶」= 多次「一个窗口」，不是一次「全部积压」。
     *
     * ⚠️ 上限 `PACE_CIRCUIT_BREAKER` 次，防止极端情况死循环
     *    （C++ 侧同样有 `circuit_breaker_threshold_`）。
     * ================================================================ */
    {
        guint32 u32_round;

        for (u32_round = 0u; u32_round < (guint32)PACE_CIRCUIT_BREAKER;
             u32_round++)
        {
            GList    *pst_more = NULL;
            gboolean  b_again  = FALSE;

            e_flow = pace_process_packets_locked(pst_self, &pst_more,
                                                 &u64_sleep, &b_eos,
                                                 &b_again);

            /* 累积到发送链表（锁内只拼接指针，不 push）*/
            pst_send = g_list_concat(pst_send, pst_more);

            if ((GST_FLOW_OK != e_flow) || (0 == b_again))
            {
                break;
            }
        }

        if (u32_round >= (guint32)PACE_CIRCUIT_BREAKER)
        {
            GST_WARNING_OBJECT(pst_self,
                               "catch-up loop hit circuit breaker");
        }
    }

    (void)g_mutex_unlock(&pst_self->st_lock);

    if (GST_FLOW_OK != e_flow)
    {
        (void)g_list_free_full(pst_send, (GDestroyNotify)gst_buffer_unref);
        (void)gst_pad_pause_task(pst_pad);
        return;
    }

    /* ================================================================
     * ★★ 帧级诊断：本轮真的发出了包才算一个「批次」
     *
     * @par 为什么批次号在锁外递增
     * 它只被本 task 线程读写（`frame_diag_on_push()` 也在本函数里调），
     * 不需要锁。加锁反而会让 chain 侧多等一次。
     * @par 为什么空轮不算
     * `ProcessPackets` 可能因为「还没到发送时刻」而什么都不发，
     * 那种空转不该拆散一帧 —— 否则 I 帧会被误报成跨几十批。
     * ================================================================ */
    if (NULL != pst_send)
    {
        pst_self->u64_round_no++;
    }

    /* ================================================================
     * ★★ 锁外 push —— `gst_pad_push()` 会阻塞，持锁会让 chain 侧饿死
     * ================================================================ */
    while (NULL != pst_send)
    {
        GList        *pst_node = pst_send;
        GstBuffer    *pst_buf  = (GstBuffer *)pst_node->data;
        GstFlowReturn e_push;

        pst_send = g_list_delete_link(pst_send, pst_node);

        /* ★ 帧级诊断：必须在 push **之前**取时刻 ——
         *   push 可能阻塞，用它之后的时间会把下游阻塞算进 span。*/
        frame_diag_on_push(pst_self, pst_buf, gst_util_get_timestamp());

        e_push = gst_pad_push(pst_pad, pst_buf);

        if (GST_FLOW_OK != e_push)
        {
            GST_DEBUG_OBJECT(pst_self, "push returned %s, pausing task",
                             gst_flow_get_name(e_push));

            (void)g_mutex_lock(&pst_self->st_lock);
            pst_self->st_flow = e_push;
            (void)g_mutex_unlock(&pst_self->st_lock);

            (void)g_list_free_full(pst_send,
                                   (GDestroyNotify)gst_buffer_unref);
            pst_send = NULL;
            b_stop   = TRUE;

            if (GST_FLOW_FLUSHING != e_push)
            {
                GST_ELEMENT_ERROR(pst_self, RESOURCE, WRITE,
                                  ("pacing push failed: %s",
                                   gst_flow_get_name(e_push)), (NULL));
            }
        }
    }

    if (0 != b_stop)
    {
        (void)gst_pad_pause_task(pst_pad);
        return;
    }

    if (0 != b_eos)
    {
        GST_DEBUG_OBJECT(pst_self, "queue drained, forwarding EOS");
        (void)gst_pad_push_event(pst_pad, gst_event_new_eos());
        (void)gst_pad_pause_task(pst_pad);
        return;
    }

    /* ================================================================
     * 睡到下一个 NextSendTime，**但可被入队唤醒**
     *
     * @par 为什么不能裸 `g_usleep`
     * 队空时 `NextSendTime()` 返回 `last_process_time + 500ms`。
     * 若期间有数据入队而不唤醒，`last_process_time` 会滞后 500ms，
     * 而 `drain_time` 判据依赖它跟上 `now` ⇒ 一觉醒来把队列全部喷出。
     * 实测（2026-11-02）：`burst_peak = 90000B` = 总数据量。
     * ================================================================ */
    (void)g_mutex_lock(&pst_self->st_lock);

    if ((0 == pst_self->b_wakeup) && (0 == pst_self->b_flushing))
    {
        gint64 s64_deadline_us = g_get_monotonic_time()
                                 + (gint64)(u64_sleep / 1000);

        while ((0 == pst_self->b_wakeup) && (0 == pst_self->b_flushing))
        {
            if (0 == g_cond_wait_until(&pst_self->st_cond, &pst_self->st_lock,
                                       s64_deadline_us))
            {
                break;              /* 超时：该发下一批了 */
            }
        }
    }

    pst_self->b_wakeup = FALSE;

    (void)g_mutex_unlock(&pst_self->st_lock);
}

/* ============================ sink pad ============================ */

/**
 * @brief   sink chain —— **只入队，立刻返回**
 *
 * @par 对应 C++
 * @code
 *   .chain_function(|_pad, parent, buffer| {
 *       let mut state = this.state.lock().unwrap();
 *       state.buffers.push_front(buffer);
 *       state.flow_return
 *   })
 * @endcode
 * 以及 `PacingController::EnqueuePacket()` 里的
 * `packet_queue_.Push(now, ...); seen_first_packet_ = true;`
 *
 * @par 返回值
 * 返回 `st_flow`（对应 C++ 的 `flow_return`），**不是恒 OK**。
 * 否则 task 侧 push 失败后上游收不到通知 ⇒ 队列无界增长。
 */
static GstFlowReturn gst_wrtc_pacer_chain(GstPad *pst_pad,
                                          GstObject *pst_parent,
                                          GstBuffer *pst_buf)
{
    GstWrtcPacer *pst_self = (GstWrtcPacer *)pst_parent;
    GstFlowReturn e_flow;
    GstClockTime  u64_now;

    (void)pst_pad;

    (void)g_mutex_lock(&pst_self->st_lock);

    e_flow = pst_self->st_flow;

    if (GST_FLOW_OK == e_flow)
    {
        u64_now = pace_current_time(pst_self);

        /* ============================================================
         * ★★★ `PacingController::EnqueuePacket()` 的「快进」
         *
         * @par 原文（`pacing_controller.cc` 第 210~223 行）
         * @code
         *   const Timestamp now = CurrentTime();
         *   if (packet_queue_.Empty()) {
         *     // If queue is empty, we need to "fast-forward" the last process
         *     // time, so that we don't use passed time as budget for sending
         *     // the first new packet.
         *     Timestamp target_process_time = now;
         *     Timestamp next_send_time = NextSendTime();
         *     if (next_send_time.IsFinite()) {
         *       // There was already a valid planned send time, such as a
         *       // keep-alive. Use that as last process time only if it's
         *       // prior to now.
         *       target_process_time = std::min(now, next_send_time);
         *     }
         *     UpdateBudgetWithElapsedTime(
         *         UpdateTimeAndGetElapsed(target_process_time));
         *   }
         *   packet_queue_.Push(now, std::move(packet));
         *   seen_first_packet_ = true;
         *   MaybeUpdateMediaRateDueToLongQueue(now);
         * @endcode
         *
         * @par 这一段之前被完全漏掉（2026-11-02 才发现）
         * 没有它，队空期间的 `last_process_time_` 会一直停在旧值。
         * 首个包到达时：
         * @code
         *   last_process_time_ 落后 now 达 300ms~2s（ICE/DTLS 握手期）
         *   ⇒ target = last_process_time_ + drain_time 恒 < now
         *   ⇒ 发送循环的退出条件 `NextSendTime() > now` 永不满足
         *   ⇒ 一整个 I 帧被一次喷出（实测 burst_peak 50000~122755B）
         * @endcode
         * 这正是“空闲后突发失控”的**唯一正解**，我之前在
         * `ProcessPackets()` 里加的 rebase 是症状级别的绕过 —— 已删除。
         *
         * @par 注意三个顺序细节
         * ① 必须在 `queue_push_locked()` **之前**判断 `Empty()`
         * ② `target = min(now, NextSendTime())` —— 不能快进到未来
         * ③ 必须**同时还债**（`UpdateBudgetWithElapsedTime`），
         *    只推进时间不还债会导致 drain_time 恒大于窗口 ⇒ 发不出包
         * ============================================================ */
        if (NULL == pst_self->pst_queue->head)
        {
            GstClockTime u64_target_proc = u64_now;
            GstClockTime u64_next_send   = pace_next_send_time_locked(pst_self);

            if (GST_CLOCK_TIME_IS_VALID(u64_next_send))
            {
                u64_target_proc = (u64_now < u64_next_send)
                                  ? u64_now : u64_next_send;
            }

            {
                GstClockTimeDiff s64_ff =
                    update_time_and_get_elapsed(pst_self, u64_target_proc);

                if (s64_ff > 0)
                {
                    budget_with_elapsed_time(pst_self, s64_ff);
                }
            }
        }

        queue_push_locked(pst_self, pst_buf, u64_now);

        /* ★ 帧级诊断：按 RTP 时间戳归帧（入队侧只统计大小/包数）*/
        frame_diag_on_enqueue(pst_self, pst_buf);

        /* ★ `EnqueuePacket()`: seen_first_packet_ = true; */
        pst_self->b_seen_first_packet = TRUE;

        /* ★ 唤醒 task —— 对应 C++ `EnqueuePackets()` 里的
         *   `MaybeProcessPackets(Timestamp::MinusInfinity())`。
         *   没有这一步，task 要睡满 kPausedProcessInterval(500ms) 才醒。*/
        pst_self->b_wakeup = TRUE;
        g_cond_signal(&pst_self->st_cond);

        pst_self->u64_pkts_in++;

        {
            guint64 u64_bytes = queue_bytes_locked(pst_self);

            if (u64_bytes > pst_self->u64_queue_max)
            {
                pst_self->u64_queue_max = u64_bytes;
            }
        }

        /* ★ `EnqueuePacket()` 末尾：`MaybeUpdateMediaRateDueToLongQueue(now);`
         *
         * @par 为什么这里也要调用
         * 队列变长后 `adjusted_media_rate_` 需要重算。若只在
         * `ProcessPackets()` 末尾算，则在「task 正在睡」的窗口内新入队的
         * 数据不会被计入提速判断。C++ 两侧都调，本实现照抄。*/
        pace_maybe_update_rate_locked(pst_self, u64_now);
    }

    (void)g_mutex_unlock(&pst_self->st_lock);

    if (GST_FLOW_OK != e_flow)
    {
        (void)gst_buffer_unref(pst_buf);
    }

    return e_flow;
}

/**
 * @brief   sink event —— 转发 + EOS 扣留 + FLUSH 清队列
 *
 * @par 为什么 EOS 必须扣住
 * 队列里还有数据没发，先传 EOS 会让下游在收到数据前就认为流结束。
 */
static gboolean gst_wrtc_pacer_sink_event(GstPad *pst_pad,
                                          GstObject *pst_parent,
                                          GstEvent *pst_ev)
{
    GstWrtcPacer *pst_self = (GstWrtcPacer *)pst_parent;
    GstEventType  e_type   = GST_EVENT_TYPE(pst_ev);
    gboolean      b_handle = TRUE;

    switch (e_type)
    {
        case GST_EVENT_EOS:
            (void)g_mutex_lock(&pst_self->st_lock);
            pst_self->b_eos_pending = TRUE;
            (void)g_mutex_unlock(&pst_self->st_lock);

            GST_DEBUG_OBJECT(pst_self, "EOS deferred until queue drains");
            (void)gst_event_unref(pst_ev);
            break;

        case GST_EVENT_FLUSH_START:
            (void)g_mutex_lock(&pst_self->st_lock);
            pst_self->b_flushing = TRUE;
            pst_self->st_flow    = GST_FLOW_FLUSHING;
            queue_clear_locked(pst_self);
            g_cond_broadcast(&pst_self->st_cond);
            (void)g_mutex_unlock(&pst_self->st_lock);

            GST_DEBUG_OBJECT(pst_self, "flush start: queue cleared");
            b_handle = gst_pad_event_default(pst_pad, pst_parent, pst_ev);
            break;

        case GST_EVENT_FLUSH_STOP:
            (void)g_mutex_lock(&pst_self->st_lock);
            pst_self->b_flushing        = FALSE;
            pst_self->st_flow           = GST_FLOW_OK;
            pst_self->b_eos_pending     = FALSE;
            pst_self->s64_media_debt    = 0;
            pst_self->b_seen_first_packet = FALSE;
            pst_self->u64_queue_stat_update =
                pace_current_time(pst_self);
            (void)g_mutex_unlock(&pst_self->st_lock);

            GST_DEBUG_OBJECT(pst_self, "flush stop: state reset");
            b_handle = gst_pad_event_default(pst_pad, pst_parent, pst_ev);
            break;

        default:
            b_handle = gst_pad_event_default(pst_pad, pst_parent, pst_ev);
            break;
    }

    return b_handle;
}

/* ============================ src pad ============================ */

/**
 * @brief   src pad activatemode —— 在此启停自己的 task
 *
 * @par 对应 C++
 * @code
 *   fn src_activatemode(&self, _pad, bwe, mode, active) -> ... {
 *     if let gst::PadMode::Push = mode {
 *       if active {
 *         self.state.lock().unwrap().flow_return = Ok(FlowSuccess::Ok);
 *         self.start_task(bwe)?;
 *       } else {
 *         let mut state = self.state.lock().unwrap();
 *         state.flow_return = Err(FlowError::Flushing);
 *         drop(state);
 *         self.srcpad.stop_task()?;
 *       }
 *     }
 *   }
 * @endcode
 */
static gboolean gst_wrtc_pacer_activatemode(GstPad *pst_pad,
                                            GstObject *pst_parent,
                                            GstPadMode e_mode,
                                            gboolean b_active)
{
    GstWrtcPacer *pst_self = (GstWrtcPacer *)pst_parent;
    gboolean      b_ret    = TRUE;

    if (GST_PAD_MODE_PUSH != e_mode)
    {
        GST_ERROR_OBJECT(pst_self, "unsupported pad mode %d", (int)e_mode);
        return FALSE;
    }

    if (0 != b_active)
    {
        (void)g_mutex_lock(&pst_self->st_lock);
        pst_self->b_flushing            = FALSE;
        pst_self->st_flow               = GST_FLOW_OK;
        pst_self->s64_media_debt        = 0;
        pst_self->u64_last_timestamp    = gst_util_get_timestamp();
        /* ★★ 必须是真实时刻 —— `GST_CLOCK_TIME_NONE + 40ms` 会回绕成小值
         *   ⇒ target_send_time 永远 < now ⇒ 主循环死转。详见函数注释。*/
        pst_self->u64_last_process_time = pst_self->u64_last_timestamp;
        pst_self->u64_last_send_time    = pst_self->u64_last_timestamp;
        pst_self->u64_queue_stat_update = pst_self->u64_last_timestamp;
        pst_self->s64_queue_time_sum    = 0;
        (void)g_mutex_unlock(&pst_self->st_lock);

        GST_DEBUG_OBJECT(pst_self, "starting pacing task");

        b_ret = gst_pad_start_task(pst_pad, gst_wrtc_pacer_task, pst_self, NULL);
        if (0 == b_ret)
        {
            GST_ERROR_OBJECT(pst_self, "cannot start task");
        }
    }
    else
    {
        (void)g_mutex_lock(&pst_self->st_lock);
        pst_self->b_flushing = TRUE;
        pst_self->st_flow    = GST_FLOW_FLUSHING;
        /* ★ 广播唤醒可能在 cond 里睡的 task —— 否则 stop_task 要等满一个
         *   sleep 周期（队空时是 500ms），重连时会有明显卡顿。*/
        g_cond_broadcast(&pst_self->st_cond);
        (void)g_mutex_unlock(&pst_self->st_lock);

        GST_DEBUG_OBJECT(pst_self, "stopping pacing task");

        b_ret = gst_pad_stop_task(pst_pad);

        (void)g_mutex_lock(&pst_self->st_lock);
        queue_clear_locked(pst_self);
        pst_self->b_eos_pending = FALSE;
        (void)g_mutex_unlock(&pst_self->st_lock);
    }

    return b_ret;
}

/* ============================ 属性 ============================ */

enum
{
    PROP_0,
    PROP_BITRATE,
    PROP_BURST_INTERVAL_MS,
    PROP_QUEUE_TIME_LIMIT_MS,

    /* ---- 只读统计 ---- */
    PROP_STAT_PACKETS_IN,
    PROP_STAT_PACKETS_OUT,
    PROP_STAT_BYTES_OUT,
    PROP_STAT_ACTUAL_BPS,
    PROP_STAT_TICKS,
    PROP_STAT_QUEUE_BYTES,
    PROP_STAT_QUEUE_BYTES_MAX,
    PROP_STAT_BURST_BYTES_MAX,
    PROP_STAT_MEDIA_DEBT,
    PROP_STAT_ADJUSTED_RATE,
    PROP_STAT_EXPECTED_QUEUE_MS,
    PROP_STAT_DRAIN_BOOST,

    /* ---- 帧级诊断（回答「I 帧分几批、多久」）---- */
    PROP_STAT_FRAME_ROUNDS_MAX,
    PROP_STAT_FRAME_SPAN_MAX_US,
    PROP_STAT_FRAME_BYTES_MAX,
    PROP_STAT_FRAME_PKTS_MAX,
    PROP_STAT_FRAME_CNT,

    /* ---- 最近一帧（反映当前状态）---- */
    PROP_STAT_FRAME_ROUNDS_LAST,
    PROP_STAT_FRAME_SPAN_LAST_US,
    PROP_STAT_FRAME_BYTES_LAST,
    PROP_STAT_FRAME_PKTS_LAST,

    /* ---- 大帧（I 帧）专项 ---- */
    PROP_STAT_BIG_ROUNDS_LAST,
    PROP_STAT_BIG_SPAN_LAST_US,
    PROP_STAT_BIG_GAP_LAST_US,
    PROP_STAT_BIG_BYTES_LAST,
    PROP_STAT_BIG_ROUNDS_MAX,
    PROP_STAT_BIG_SPAN_MAX_US,
    PROP_STAT_BIG_GAP_MAX_US,
    PROP_STAT_BIG_CNT,

    N_PROPERTIES
};

static GParamSpec *g_apst_props[N_PROPERTIES] = {NULL};

static void gst_wrtc_pacer_set_property(GObject *pst_obj, guint u32_id,
                                        const GValue *pst_val,
                                        GParamSpec *pst_pspec);
static void gst_wrtc_pacer_get_property(GObject *pst_obj, guint u32_id,
                                        GValue *pst_val, GParamSpec *pst_pspec);
static void gst_wrtc_pacer_finalize(GObject *pst_obj);

static void gst_wrtc_pacer_class_init(GstWrtcPacerClass *pst_klass)
{
    GObjectClass    *pst_gobj  = G_OBJECT_CLASS(pst_klass);
    GstElementClass *pst_gelem = GST_ELEMENT_CLASS(pst_klass);
    GstCaps         *pst_caps;

    (void)gst_element_class_set_static_metadata(
        pst_gelem,
        "WebRTC pacer",
        "Filter/Network",
        "Paces RTP packets using the libwebrtc PacingController debt model "
        "(port of modules/pacing/pacing_controller.cc)",
        "oysh");

    pst_caps = gst_caps_from_string("application/x-rtp");
    (void)gst_element_class_add_pad_template(
        pst_gelem,
        gst_pad_template_new("sink", GST_PAD_SINK, GST_PAD_ALWAYS, pst_caps));
    (void)gst_element_class_add_pad_template(
        pst_gelem,
        gst_pad_template_new("src", GST_PAD_SRC, GST_PAD_ALWAYS, pst_caps));
    (void)gst_caps_unref(pst_caps);

    pst_gobj->set_property = gst_wrtc_pacer_set_property;
    pst_gobj->get_property = gst_wrtc_pacer_get_property;
    pst_gobj->finalize     = gst_wrtc_pacer_finalize;

    /** `pacing_rate_`（对应 C++ `SetPacerConfig().data_rate()`）*/
    g_apst_props[PROP_BITRATE] = g_param_spec_uint(
        "bitrate", "Bitrate",
        "Target pacing rate in bit/s (0 = disabled, pass through). "
        "Maps to PacingController::pacing_rate_",
        0u, G_MAXUINT, WRTC_PACER_BPS_DEFAULT,
        (GParamFlags)(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

    /** `send_burst_interval_`（对应 C++ `PacerConfig::time_window`）*/
    g_apst_props[PROP_BURST_INTERVAL_MS] = g_param_spec_uint(
        "burst-interval-ms", "Burst interval (ms)",
        "send_burst_interval_: how much data may be sent as one burst. "
        "libwebrtc default is 40ms (PacerConfig::kDefaultTimeInterval)",
        1u, 1000u, (guint)(WRTC_PACER_BURST_INTERVAL_NS / 1000000LL),
        (GParamFlags)(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

    /** `queue_time_limit_`（对应 C++ `kMaxExpectedQueueLength`）*/
    g_apst_props[PROP_QUEUE_TIME_LIMIT_MS] = g_param_spec_uint(
        "queue-time-limit-ms", "Queue time limit (ms)",
        "queue_time_limit_: drain_large_queues raises the send rate so the "
        "queue empties within this time. libwebrtc default is 2000ms",
        10u, 10000u, (guint)(WRTC_PACER_QUEUE_TIME_LIMIT_NS / 1000000LL),
        (GParamFlags)(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

    g_apst_props[PROP_STAT_PACKETS_IN] = g_param_spec_uint64(
        "packets-in", "Packets in", "Buffers received on sink pad",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_PACKETS_OUT] = g_param_spec_uint64(
        "packets-out", "Packets out", "Buffers pushed by the pacing task",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    /* ★★ 实际速率 —— 判断「pacer 是不是真的按 `rate` 在发」
     *
     * @par 为什么要这个（实测 2026-11-02）
     * 线上看到 `rate=3.1Mbps`，但用 `out` 增量算出来只有 **2.63Mbps**
     * （30 秒 8221 包 × 1200B）。差 15~20%。
     * 如果真实速率低于声明速率，队列必然缓慢积压 ——
     * 这与「漏还债」「溢出」是不同类型的 bug，必须单独可观测。
     *
     * @par 判读
     * @code
     *   actual_bps ∈ [0.95, 1.05] × rate  ⇒ 健康
     *   actual_bps < 0.9 × rate        ⇒ 发送节奏偏慢（唤醒/阻塞问题）
     *   actual_bps > 1.1 × rate        ⇒ 未受控（漏还债或 rebase 错误）
     * @endcode */
    g_apst_props[PROP_STAT_BYTES_OUT] = g_param_spec_uint64(
        "bytes-out", "Bytes out", "Total bytes pushed by the pacing task",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_ACTUAL_BPS] = g_param_spec_uint(
        "actual-bps", "Actual bitrate",
        "Measured send rate over the last stats window (bit/s)",
        0u, G_MAXUINT, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_TICKS] = g_param_spec_uint64(
        "ticks", "Ticks", "Number of ProcessPackets() invocations",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_QUEUE_BYTES] = g_param_spec_uint64(
        "queue-bytes", "Queue bytes", "Current queued bytes",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_QUEUE_BYTES_MAX] = g_param_spec_uint64(
        "queue-bytes-max", "Peak queue bytes", "Peak queued bytes since start",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_BURST_BYTES_MAX] = g_param_spec_uint64(
        "burst-bytes-max", "Peak burst bytes",
        "Peak bytes sent within a single ProcessPackets() call. "
        "Should approach burst-interval x rate, NOT one whole frame",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_MEDIA_DEBT] = g_param_spec_uint64(
        "media-debt", "Media debt", "PacingController::media_debt_ in bytes",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_ADJUSTED_RATE] = g_param_spec_uint(
        "adjusted-rate", "Adjusted rate",
        "PacingController::adjusted_media_rate_ in bit/s",
        0u, G_MAXUINT, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_EXPECTED_QUEUE_MS] = g_param_spec_uint(
        "expected-queue-ms", "Expected queue time (ms)",
        "PacingController::ExpectedQueueTime()",
        0u, G_MAXUINT, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_DRAIN_BOOST] = g_param_spec_uint64(
        "drain-boosts", "Drain boosts",
        "Times MaybeUpdateMediaRateDueToLongQueue() raised the send rate",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    /* ================================================================
     * 帧级诊断属性
     *
     * @par 这一组直接回答「I 帧分几次发出去、共用时多少」
     * @code
     *   frame-rounds-max   一帧最多跨了几个发送批次
     *   frame-span-max-us  该帧从首包 push 到末包 push 的跨度
     *   frame-bytes-max    最大帧的 RTP 总字节数（含包头开销）
     *   frame-pkts-max     最大帧的包数
     *   frame-cnt          已统计的完整帧数（用于确认在动）
     * @endcode
     *
     * ★ 读法：`frame-span-max-us` 必须明显小于一帧间隔
     *   （30fps ⇒ 33333us）。若接近或超过，接收端 jitter buffer
     *   必然吃不住 ⇒ 表现为 `droppedVideoFrames` 增长而 `packetsLost=0`。
     * ================================================================ */
    g_apst_props[PROP_STAT_FRAME_ROUNDS_MAX] = g_param_spec_uint64(
        "frame-rounds-max", "Max send rounds per frame",
        "How many separate send batches a single frame was split across",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_FRAME_SPAN_MAX_US] = g_param_spec_uint64(
        "frame-span-max-us", "Max frame span (us)",
        "Longest time from a frame's first packet push to its last",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_FRAME_BYTES_MAX] = g_param_spec_uint(
        "frame-bytes-max", "Max frame bytes",
        "Largest single frame in RTP bytes",
        0u, G_MAXUINT, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_FRAME_PKTS_MAX] = g_param_spec_uint(
        "frame-pkts-max", "Max frame packets",
        "Largest single frame in RTP packet count",
        0u, G_MAXUINT, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_FRAME_CNT] = g_param_spec_uint64(
        "frame-cnt", "Frames measured",
        "Completed frames observed by the frame-level diagnostics",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    /* ★ 「最近一帧」—— 判断**当前**是否健康，不受历史最差值干扰 */
    g_apst_props[PROP_STAT_FRAME_ROUNDS_LAST] = g_param_spec_uint64(
        "frame-rounds-last", "Last frame send rounds",
        "Send batches spanned by the most recently completed frame",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_FRAME_SPAN_LAST_US] = g_param_spec_uint64(
        "frame-span-last-us", "Last frame span (us)",
        "First-to-last packet push time of the most recent frame",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_FRAME_BYTES_LAST] = g_param_spec_uint(
        "frame-bytes-last", "Last frame bytes",
        "RTP byte count of the most recently enqueued frame",
        0u, G_MAXUINT, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_FRAME_PKTS_LAST] = g_param_spec_uint(
        "frame-pkts-last", "Last frame packets",
        "RTP packet count of the most recently enqueued frame",
        0u, G_MAXUINT, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    /* ================================================================
     * ★★ 大帧（I 帧）专项属性
     *
     * @par 为什么单独的
     * 30fps 下每秒 1 个 I 帧 + 29 个 P 帧，日志每秒打印一次，
     * 「最近一帧」有 97% 概率是 P 帧。而问题只出在 I 帧上：
     * @code
     *   P 帧: 1473B ~ 7584B   => rounds=1 span≈0.4ms
     *   I 帧: 121253B ~ 148340B  => rounds=13~21 span≈250~533ms
     * @endcode
     * 阈值 `WRTC_PACER_BIG_FRAME_BYTES`(50KB) 把两者分开。
     * ================================================================ */
    g_apst_props[PROP_STAT_BIG_ROUNDS_LAST] = g_param_spec_uint64(
        "big-rounds-last", "Last big frame rounds",
        "Send batches spanned by the most recent I-frame sized frame",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_BIG_SPAN_LAST_US] = g_param_spec_uint64(
        "big-span-last-us", "Last big frame span (us)",
        "First-to-last packet push time of the most recent big frame",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_BIG_GAP_LAST_US] = g_param_spec_uint64(
        "big-gap-last-us", "Last big frame max packet gap (us)",
        "Largest gap between two adjacent packets inside the most recent"
        " big frame - this is where 'late packets' show up",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_BIG_BYTES_LAST] = g_param_spec_uint(
        "big-bytes-last", "Last big frame bytes",
        "RTP byte count of the most recent big frame",
        0u, G_MAXUINT, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_BIG_ROUNDS_MAX] = g_param_spec_uint64(
        "big-rounds-max", "Peak big frame rounds",
        "Worst-case send batches for any big frame",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_BIG_SPAN_MAX_US] = g_param_spec_uint64(
        "big-span-max-us", "Peak big frame span (us)",
        "Worst-case first-to-last push time for any big frame",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_BIG_GAP_MAX_US] = g_param_spec_uint64(
        "big-gap-max-us", "Peak big frame packet gap (us)",
        "Worst-case gap between adjacent packets inside a big frame",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    g_apst_props[PROP_STAT_BIG_CNT] = g_param_spec_uint64(
        "big-cnt", "Big frames measured",
        "Number of I-frame sized frames observed",
        0u, G_MAXUINT64, 0u, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    (void)g_object_class_install_properties(pst_gobj, N_PROPERTIES,
                                            g_apst_props);

    GST_DEBUG_CATEGORY_INIT(gst_wrtc_pacer_debug, "wrtcpacer", 0,
                            "WebRTC pacer (libwebrtc PacingController port)");
}

static void gst_wrtc_pacer_init(GstWrtcPacer *pst_self)
{
    (void)g_mutex_init(&pst_self->st_lock);
    g_cond_init(&pst_self->st_cond);
    pst_self->pst_queue = g_queue_new();
    pst_self->b_wakeup  = FALSE;

    pst_self->u32_pacing_rate        = WRTC_PACER_BPS_DEFAULT;
    pst_self->u32_adjusted_rate      = WRTC_PACER_BPS_DEFAULT;
    pst_self->s64_media_debt         = 0;
    pst_self->u64_send_burst_interval =
        (GstClockTime)WRTC_PACER_BURST_INTERVAL_NS;
    pst_self->u64_queue_time_limit   =
        (GstClockTime)WRTC_PACER_QUEUE_TIME_LIMIT_NS;

    pst_self->u64_last_timestamp     = gst_util_get_timestamp();
    /* ★★ 必须是真实时刻，不能是 GST_CLOCK_TIME_NONE（会无符号回绕）*/
    pst_self->u64_last_process_time  = pst_self->u64_last_timestamp;    pst_self->u64_last_send_time     = pst_self->u64_last_timestamp;
    pst_self->u64_queue_stat_update  = pst_self->u64_last_timestamp;

    pst_self->b_seen_first_packet    = FALSE;
    pst_self->b_paused               = FALSE;
    pst_self->b_congested            = FALSE;

    pst_self->s64_queue_time_sum     = 0;
    pst_self->u32_queue_len          = 0u;

    /* ★ 初值 = FLUSHING（对应 C++ `flow_return: Err(FlowError::Flushing)`）*/
    pst_self->st_flow                = GST_FLOW_FLUSHING;

    pst_self->b_eos_pending          = FALSE;
    pst_self->b_flushing             = FALSE;

    /* ---- 帧级诊断初值 ---- */
    pst_self->u64_round_no          = 0u;
    pst_self->u32_enq_ts            = 0u;
    pst_self->u32_enq_bytes         = 0u;
    pst_self->u32_enq_pkts          = 0u;
    pst_self->b_enq_valid           = 0;
    pst_self->u32_pus_ts            = 0u;
    pst_self->u64_pus_round_first   = 0u;
    pst_self->u64_pus_round_last    = 0u;
    pst_self->u64_pus_t_first       = 0u;
    pst_self->b_pus_valid           = 0;
    pst_self->u64_frame_rounds_max  = 0u;
    pst_self->u64_frame_span_max_us = 0u;
    pst_self->u32_frame_bytes_max   = 0u;
    pst_self->u32_frame_pkts_max    = 0u;
    pst_self->u64_frame_cnt         = 0u;
    pst_self->u64_last_frame_rounds  = 0u;
    pst_self->u64_last_frame_span_us = 0u;
    pst_self->u32_last_frame_bytes   = 0u;
    pst_self->u32_last_frame_pkts    = 0u;
    pst_self->u32_pus_bytes          = 0u;
    pst_self->u64_pus_t_last         = 0u;
    pst_self->u64_pus_gap_max_us     = 0u;
    pst_self->u64_big_rounds_last    = 0u;
    pst_self->u64_big_span_last_us   = 0u;
    pst_self->u64_big_gap_last_us    = 0u;
    pst_self->u64_big_rounds_max     = 0u;
    pst_self->u64_big_span_max_us    = 0u;
    pst_self->u64_big_gap_max_us     = 0u;
    pst_self->u32_big_bytes_last     = 0u;
    pst_self->u32_big_bytes_max      = 0u;
    pst_self->u64_big_cnt            = 0u;

    /* ---- sink pad ---- */
    pst_self->pst_sink = gst_pad_new_from_template(
        gst_element_class_get_pad_template(
            GST_ELEMENT_CLASS(G_OBJECT_GET_CLASS(pst_self)), "sink"),
        "sink");
    (void)gst_pad_set_chain_function(pst_self->pst_sink,
                                     gst_wrtc_pacer_chain);
    (void)gst_pad_set_event_function(pst_self->pst_sink,
                                     gst_wrtc_pacer_sink_event);

    /* ★ PROXY_CAPS | PROXY_ALLOCATION —— 对应 C++ `with_class()` 里的
     *   `.flags(gst::PadFlags::PROXY_CAPS | gst::PadFlags::PROXY_ALLOCATION)`
     *   没有它，webrtcbin 向上游要 caps 时只能拿到模板 caps
     *   ⇒ `rtph264pay` 协商失败 ⇒ not-negotiated。*/
    GST_PAD_SET_PROXY_CAPS(pst_self->pst_sink);
    GST_PAD_SET_PROXY_ALLOCATION(pst_self->pst_sink);

    (void)gst_element_add_pad(GST_ELEMENT(pst_self), pst_self->pst_sink);

    /* ---- src pad ---- */
    pst_self->pst_src = gst_pad_new_from_template(
        gst_element_class_get_pad_template(
            GST_ELEMENT_CLASS(G_OBJECT_GET_CLASS(pst_self)), "src"),
        "src");
    (void)gst_pad_set_activatemode_function(pst_self->pst_src,
                                            gst_wrtc_pacer_activatemode);

    GST_PAD_SET_PROXY_CAPS(pst_self->pst_src);
    GST_PAD_SET_PROXY_ALLOCATION(pst_self->pst_src);

    (void)gst_element_add_pad(GST_ELEMENT(pst_self), pst_self->pst_src);
}

static void gst_wrtc_pacer_finalize(GObject *pst_obj)
{
    GstWrtcPacer *pst_self = (GstWrtcPacer *)pst_obj;

    if (NULL != pst_self->pst_queue)
    {
        (void)g_mutex_lock(&pst_self->st_lock);
        queue_clear_locked(pst_self);
        (void)g_mutex_unlock(&pst_self->st_lock);

        g_queue_free(pst_self->pst_queue);
        pst_self->pst_queue = NULL;
    }

    g_mutex_clear(&pst_self->st_lock);
    g_cond_clear(&pst_self->st_cond);

    G_OBJECT_CLASS(gst_wrtc_pacer_parent_class)->finalize(pst_obj);
}

static void gst_wrtc_pacer_set_property(GObject *pst_obj, guint u32_id,
                                        const GValue *pst_val,
                                        GParamSpec *pst_pspec)
{
    GstWrtcPacer *pst_self = (GstWrtcPacer *)pst_obj;

    switch (u32_id)
    {
        case PROP_BITRATE:
            (void)g_mutex_lock(&pst_self->st_lock);
            pst_self->u32_pacing_rate   = g_value_get_uint(pst_val);
            pst_self->u32_adjusted_rate = pst_self->u32_pacing_rate;
            /* ★ 对应 C++ `SetPacerConfig()`：改速率**不动** debt/last_process_time。
             *   重置会让下一次 NextSendTime 凭空多出时间 ⇒ 突发一次。*/
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        case PROP_BURST_INTERVAL_MS:
            (void)g_mutex_lock(&pst_self->st_lock);
            pst_self->u64_send_burst_interval =
                (GstClockTime)g_value_get_uint(pst_val) * GST_MSECOND;
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        case PROP_QUEUE_TIME_LIMIT_MS:
            (void)g_mutex_lock(&pst_self->st_lock);
            pst_self->u64_queue_time_limit =
                (GstClockTime)g_value_get_uint(pst_val) * GST_MSECOND;
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(pst_obj, u32_id, pst_pspec);
            break;
    }
}

static void gst_wrtc_pacer_get_property(GObject *pst_obj, guint u32_id,
                                        GValue *pst_val, GParamSpec *pst_pspec)
{
    GstWrtcPacer *pst_self = (GstWrtcPacer *)pst_obj;

    switch (u32_id)
    {
        case PROP_BITRATE:
            (void)g_mutex_lock(&pst_self->st_lock);
            g_value_set_uint(pst_val, pst_self->u32_pacing_rate);
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        case PROP_BURST_INTERVAL_MS:
            (void)g_mutex_lock(&pst_self->st_lock);
            g_value_set_uint(pst_val,
                             (guint)(pst_self->u64_send_burst_interval
                                     / GST_MSECOND));
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        case PROP_QUEUE_TIME_LIMIT_MS:
            (void)g_mutex_lock(&pst_self->st_lock);
            g_value_set_uint(pst_val,
                             (guint)(pst_self->u64_queue_time_limit
                                     / GST_MSECOND));
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        case PROP_STAT_PACKETS_IN:
            (void)g_mutex_lock(&pst_self->st_lock);
            g_value_set_uint64(pst_val, pst_self->u64_pkts_in);
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        case PROP_STAT_PACKETS_OUT:
            (void)g_mutex_lock(&pst_self->st_lock);
            g_value_set_uint64(pst_val, pst_self->u64_pkts_out);
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        case PROP_STAT_BYTES_OUT:
            (void)g_mutex_lock(&pst_self->st_lock);
            g_value_set_uint64(pst_val, pst_self->u64_bytes_out);
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        case PROP_STAT_ACTUAL_BPS:
            (void)g_mutex_lock(&pst_self->st_lock);
            {
                /* 滑动窗口：每读到一次就重置，得到“最近一个窗口”的速率 */
                GstClockTime u64_t   = gst_util_get_timestamp();
                guint        u32_bps = 0u;

                if (GST_CLOCK_TIME_IS_VALID(pst_self->u64_rate_t0) &&
                    ((u64_t - pst_self->u64_rate_t0) > (2u * GST_SECOND)))
                {
                    guint64 u64_dbytes = pst_self->u64_bytes_out
                                         - pst_self->u64_rate_bytes_t0;
                    guint64 u64_dt     = u64_t - pst_self->u64_rate_t0;

                    u32_bps = (guint)((u64_dbytes * 8u * GST_SECOND)
                                      / u64_dt);

                    /* ★ 重置窗口：上一次的值已经消费掉了 */
                    pst_self->u64_rate_t0       = u64_t;
                    pst_self->u64_rate_bytes_t0 = pst_self->u64_bytes_out;
                }

                g_value_set_uint(pst_val, u32_bps);
            }
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        case PROP_STAT_TICKS:
            (void)g_mutex_lock(&pst_self->st_lock);
            g_value_set_uint64(pst_val, pst_self->u64_ticks);
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        case PROP_STAT_QUEUE_BYTES:
            (void)g_mutex_lock(&pst_self->st_lock);
            g_value_set_uint64(pst_val, queue_bytes_locked(pst_self));
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        case PROP_STAT_QUEUE_BYTES_MAX:
            (void)g_mutex_lock(&pst_self->st_lock);
            g_value_set_uint64(pst_val, pst_self->u64_queue_max);
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        case PROP_STAT_BURST_BYTES_MAX:
            (void)g_mutex_lock(&pst_self->st_lock);
            g_value_set_uint64(pst_val, pst_self->u64_burst_max);
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        case PROP_STAT_MEDIA_DEBT:
            (void)g_mutex_lock(&pst_self->st_lock);
            g_value_set_uint64(pst_val,
                               (guint64)((pst_self->s64_media_debt > 0)
                                         ? pst_self->s64_media_debt : 0));
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        case PROP_STAT_ADJUSTED_RATE:
            (void)g_mutex_lock(&pst_self->st_lock);
            g_value_set_uint(pst_val, pst_self->u32_adjusted_rate);
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        case PROP_STAT_EXPECTED_QUEUE_MS:
            (void)g_mutex_lock(&pst_self->st_lock);
            {
                /* C++: ExpectedQueueTime() = QueueSizeData() / adjusted_media_rate_ */
                guint64 u64_bytes = queue_bytes_locked(pst_self);
                guint   u32_ms    = 0u;

                if (0u != pst_self->u32_adjusted_rate)
                {
                    u32_ms = (guint)((u64_bytes * 8u * 1000u)
                                     / pst_self->u32_adjusted_rate);
                }

                g_value_set_uint(pst_val, u32_ms);
            }
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        case PROP_STAT_DRAIN_BOOST:
            (void)g_mutex_lock(&pst_self->st_lock);
            g_value_set_uint64(pst_val, pst_self->u64_drain_boost);
            (void)g_mutex_unlock(&pst_self->st_lock);
            break;

        /* ---- 帧级诊断 ----
         * ⚠️ `u64_round_no` / `u64_pus_*` 由 task 线程无锁读写，
         *    这里读到瞬时不一致的中间值（例如 rounds 比实际少 1）
         *    对诊断结论无影响，但**不能**用它做逻辑判断。*/
        case PROP_STAT_FRAME_ROUNDS_MAX:
            g_value_set_uint64(pst_val, pst_self->u64_frame_rounds_max);
            break;

        case PROP_STAT_FRAME_SPAN_MAX_US:
            g_value_set_uint64(pst_val, pst_self->u64_frame_span_max_us);
            break;

        case PROP_STAT_FRAME_BYTES_MAX:
            g_value_set_uint(pst_val, (guint)pst_self->u32_frame_bytes_max);
            break;

        case PROP_STAT_FRAME_PKTS_MAX:
            g_value_set_uint(pst_val, (guint)pst_self->u32_frame_pkts_max);
            break;

        case PROP_STAT_FRAME_CNT:
            g_value_set_uint64(pst_val, pst_self->u64_frame_cnt);
            break;

        case PROP_STAT_FRAME_ROUNDS_LAST:
            g_value_set_uint64(pst_val, pst_self->u64_last_frame_rounds);
            break;

        case PROP_STAT_FRAME_SPAN_LAST_US:
            g_value_set_uint64(pst_val, pst_self->u64_last_frame_span_us);
            break;

        case PROP_STAT_FRAME_BYTES_LAST:
            g_value_set_uint(pst_val, (guint)pst_self->u32_last_frame_bytes);
            break;

        case PROP_STAT_FRAME_PKTS_LAST:
            g_value_set_uint(pst_val, (guint)pst_self->u32_last_frame_pkts);
            break;

        case PROP_STAT_BIG_ROUNDS_LAST:
            g_value_set_uint64(pst_val, pst_self->u64_big_rounds_last);
            break;

        case PROP_STAT_BIG_SPAN_LAST_US:
            g_value_set_uint64(pst_val, pst_self->u64_big_span_last_us);
            break;

        case PROP_STAT_BIG_GAP_LAST_US:
            g_value_set_uint64(pst_val, pst_self->u64_big_gap_last_us);
            break;

        case PROP_STAT_BIG_BYTES_LAST:
            g_value_set_uint(pst_val, (guint)pst_self->u32_big_bytes_last);
            break;

        case PROP_STAT_BIG_ROUNDS_MAX:
            g_value_set_uint64(pst_val, pst_self->u64_big_rounds_max);
            break;

        case PROP_STAT_BIG_SPAN_MAX_US:
            g_value_set_uint64(pst_val, pst_self->u64_big_span_max_us);
            break;

        case PROP_STAT_BIG_GAP_MAX_US:
            g_value_set_uint64(pst_val, pst_self->u64_big_gap_max_us);
            break;

        case PROP_STAT_BIG_CNT:
            g_value_set_uint64(pst_val, pst_self->u64_big_cnt);
            break;

        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(pst_obj, u32_id, pst_pspec);
            break;
    }
}

/* ============================ 对外 ============================ */

gboolean wrtc_pacer_register(void)
{
    if (NULL != gst_element_factory_find(WRTC_PACER_FACTORY_NAME))
    {
        return TRUE;
    }

    return gst_element_register(NULL, WRTC_PACER_FACTORY_NAME, GST_RANK_NONE,
                                gst_wrtc_pacer_get_type());
}
