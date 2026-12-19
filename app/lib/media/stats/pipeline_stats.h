/**
 * @file    pipeline_stats.h
 * @brief   推流数据通路各环节耗时统计
 * @author  oysh
 * @date    2026-09-18
 *
 * ================================================================
 * 为什么要这个模块
 * ================================================================
 *
 * "4K 下丢帧""延迟高"这类问题的排查，若只有总耗时（例如"端到端 35ms"），
 * 无法判断时间花在【排队】还是【计算】。而这两者的处理方式完全相反：
 *   - 计算慢  → 换硬件路径 / 降参数
 *   - 排队久  → 加缓冲 / 调线程优先级 / 减少锁竞争
 *
 * 所以必须把链路切开看。本模块按环节记录耗时。
 *
 * ================================================================
 * 测量方法：用采集 PTS 作统一锚点
 * ================================================================
 *
 * 采集层给出的 PTS 是【硬件时钟的采集时刻】，它会随帧一路透传：
 *
 *   V4L2 timestamp
 *     → frame_pool.u64_pts_us
 *     → video_encoder_encode(u64_pts_us)
 *     → MppFrame PTS → MppPacket PTS     （MPP 原样透传）
 *     → stream_frame.pts_us
 *
 * 所以在任意环节只要算 `now − pts`，就得到"从采集到此刻"的累计耗时，
 * 【不需要】在结构体里逐层添加时间戳字段，也不用传递额外的上下文。
 *
 *   ┌─ 各环节记录的累计值 ────────────────────────┐
 *   │ 采集 ──┬─ cap_to_encode    （帧池排队）      │
 *   │        ├─ encode           （编码本身）      │
 *   │        ├─ cap_to_push      （入队完成）      │
 *   │        ├─ cap_to_sender    （RTSP 线程取到） │
 *   │        └─ cap_to_sent      （socket 写完）   │
 *   └─────────────────────────────────────────────┘
 *
 * 派生量（本模块在打印时算好）：
 *   pool_wait  = cap_to_encode
 *   encode     = encode
 *   queue_wait = cap_to_sender − cap_to_push
 *   send       = cap_to_sent   − cap_to_sender
 *   total      = cap_to_sent
 *
 * ★ 为什么每个环节各记一份“累计值”而不是记“本环节耗时”：
 *   记本环节耗时需要在数据里携带"上一环节的时刻"，
 *   那会污染 video_stream_t / stream_frame_t 等对外结构。
 *   累计值+相减没有任何结构改动，而各环节的计数在稳态下是相等的。
 *   ★ 代价：客户端中途接入时各环节计数会不等，此时派生量略有偏差 ——
 *   属诊断用途可接受，稳态下无影响。
 *
 * ================================================================
 * 线程安全
 * ================================================================
 *
 * 各字段由不同线程写入（采集线程 / 编码线程 / 每客户端发送线程），
 * 故用原子操作累加。读取时不加锁（统计是只读诊断量，
 * 偶发的计数不同步无实际影响）。
 *
 * ★ 不做"每客户端独立统计"：本模块定位是链路级的整体观测。
 *   要看单客户端，应另开模块 —— 否则 8 客户端时会把采样点搅在一起。
 */

#ifndef PIPELINE_STATS_H_
#define PIPELINE_STATS_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 * 1. 类型
 * ================================================================ */

/** 采集 PTS 与 CLOCK_MONOTONIC 的时钟域不同，需要上层注入偏移 */
typedef enum
{
    /** 采集出帧 → 编码线程取到（帧池排队等待）*/
    PSTAGE_CAP_TO_ENCODE = 0,

    /** 编码本身耗时（put_frame + get_packet）*/
    PSTAGE_ENCODE,

    /** 采集 → 编码完成并入队（= 帧池排队 + 编码 + 回调开销）*/
    PSTAGE_CAP_TO_PUSH,

    /** 采集 → RTSP 发送线程取到（+ 队列排队）*/
    PSTAGE_CAP_TO_SENDER,

    /** 采集 → 写入 socket 完成（端到端）*/
    PSTAGE_CAP_TO_SENT,

    PSTAGE_COUNT
} pipeline_stage_e;

/** 单环节统计 */
typedef struct
{
    uint64_t u64_count;     /**< 累计样本数 */
    uint64_t u64_total_ns;  /**< 累计耗时（算平均）*/
    uint64_t u64_max_ns;    /**< 最大耗时（看长尾）*/
    uint64_t u64_min_ns;    /**< 最小耗时（0 = 尚未有样本）*/
} pipeline_stage_stats_t;

/* ================================================================
 * 2. 生命周期
 * ================================================================ */

/**
 * @brief   复位全部统计
 * @note    非线程安全，只应在链路启动前调用一次。
 */
void pipeline_stats_reset(void);

/**
 * @brief   设置采集 PTS 与 CLOCK_MONOTONIC 的偏移
 * @param   s64_offset_ns  偏移量，满足：monotonic_ns ≈ pts_ns + offset
 * @note    ★ 为什么要区分两个参数：
 *            ① offset   ：时钟【域】不同带来的固定偏移
 *                          （实测本平台为 0 —— 驱动用 ktime_get_ns()，
 *                            与用户态 CLOCK_MONOTONIC 同源）
 *            ② baseline：采集【硬件】填完 PTS 后，帧还要走完 ISP 输出 +
 *                          DMA + vb2 队列 + select 唤醒 + DQBUF 才到用户态，
 *                          这段是固有开销，【必然】计入 now−pts。
 *                          实测与本平台为 32.66ms 且极为稳定
 *                          （三次测量 32.652/32.663/32.660，抖动 11µs）。
 *          不扣掉 baseline 的话，"帧池排队"会被虚报成 32.7ms+。
 *
 * ★ 两者的区别：offset 是【误差】（应归零），baseline 是【物理延迟】
 *   （真实存在，只是不属于我们要观测的那几段）。
 */
void pipeline_stats_set_clock_offset(int64_t s64_offset_ns);

/**
 * @brief   设置采集到用户态的固有基线延迟
 * @param   u64_baseline_ns  基线延迟（纳秒）
 * @note    在链路启动时用探针测一次即可（该值不随时间变化）。
 *          设为 0 则不做扣除（此时 pool 项会偏大，但各环节的相对
 *          大小仍可对比）。
 */
void pipeline_stats_set_baseline_ns(uint64_t u64_baseline_ns);

/**
 * @brief   取当前基线延迟
 */
uint64_t pipeline_stats_get_baseline_ns(void);

/* ================================================================
 * 3. 记录
 * ================================================================ */

/**
 * @brief   记录一个环节的耗时
 * @param   en_stage   环节
 * @param   u64_elapsed_ns 耗时（纳秒）
 * @note    非阻塞、无锁（原子累加）。可在热路径调用。
 */
void pipeline_stats_record(pipeline_stage_e en_stage, uint64_t u64_elapsed_ns);

/**
 * @brief   便捷接口：记录"从采集 PTS 到当前时刻"的累计耗时
 * @param   en_stage     环节
 * @param   u64_now_ns   当前时刻（CLOCK_MONOTONIC，纳秒）
 * @param   u64_pts_us   该帧的采集 PTS（微秒）
 * @note    内部会套用时钟偏移。若结果为负（说明时钟域不符或 PTS 异常），
 *          记 0 并累加一个异常计数，避免污染最小值。
 */
void pipeline_stats_record_since_pts(pipeline_stage_e en_stage,
                                     uint64_t u64_now_ns, uint64_t u64_pts_us);

/* ================================================================
 * 4. 输出
 * ================================================================ */

/**
 * @brief   读取某环节统计
 * @return  0: 成功; -1: 参数错误
 */
int32_t pipeline_stats_get(pipeline_stage_e en_stage,
                           pipeline_stage_stats_t *pst_out);

/**
 * @brief   把各环节耗时打成一行日志
 * @param   str_tag  前缀标签（如 "latency"），便于 grep
 * @note    格式：
 *            latency: n=306 | pool=1.2ms enc=28.7ms queue=0.4ms send=2.1ms
 *                     total=32.4ms (max 45.1) | neg=0
 *          各值均为【平均】，total 额外给最大值。neg 是时钟异常计数。
 */
void pipeline_stats_log(const char *str_tag);

#ifdef __cplusplus
}
#endif

#endif /* PIPELINE_STATS_H_ */
