/**
 * @file    pipeline_stats.c
 * @brief   推流数据通路各环节耗时统计
 * @author  oysh
 * @date    2026-09-18
 *
 * 设计说明见 pipeline_stats.h。
 *
 * ★ 两个实现要点：
 *   ① 用原子累加而非互斥锁：这些函数在【热路径】上被调用
 *      （每帧每环节一次），加锁会成为可观测的开销。
 *      统计是诊断量，偶发的计数轻微不同步无实际影响。
 *   ② min 用"CAS 循环"而非简单比较赋值：简单写法在并发下
 *      会丢失更新（两个线程同时读到旧值、各自以为更小）。
 *      min 只在初始 0 或新值更小时更新。
 */

#define _GNU_SOURCE

#include "lib/media/stats/pipeline_stats.h"
#include "lib/log/cam_log.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* ================================================================
 * 内部状态
 * ================================================================ */

/** 各环节计数（原子累加，避免热路径加锁）*/
static _Atomic uint64_t g_au64_count[PSTAGE_COUNT];
static _Atomic uint64_t g_au64_total_ns[PSTAGE_COUNT];
static _Atomic uint64_t g_au64_max_ns[PSTAGE_COUNT];
static _Atomic uint64_t g_au64_min_ns[PSTAGE_COUNT];

/** 采集 PTS 与 CLOCK_MONOTONIC 的偏移（纳秒）*/
static _Atomic int64_t g_s64_clock_offset_ns;

/** 采集到用户态的固有基线延迟（纳秒），打印时扣除 */
static _Atomic uint64_t g_u64_baseline_ns;

/** 时钟异常计数（now − pts 为负的次数）*/
static _Atomic uint64_t g_u64_negative_count;

/* ================================================================
 * 生命周期
 * ================================================================ */

void pipeline_stats_reset(void)
{
    uint32_t u32_index;

    for (u32_index = 0u; u32_index < PSTAGE_COUNT; u32_index++)
    {
        atomic_store(&g_au64_count[u32_index], 0u);
        atomic_store(&g_au64_total_ns[u32_index], 0u);
        atomic_store(&g_au64_max_ns[u32_index], 0u);
        atomic_store(&g_au64_min_ns[u32_index], 0u);
    }

    atomic_store(&g_u64_negative_count, 0u);

    return;
}

void pipeline_stats_set_clock_offset(int64_t s64_offset_ns)
{
    atomic_store(&g_s64_clock_offset_ns, s64_offset_ns);

    return;
}

int64_t pipeline_stats_get_clock_offset(void)
{
    return atomic_load(&g_s64_clock_offset_ns);
}

void pipeline_stats_set_baseline_ns(uint64_t u64_baseline_ns)
{
    atomic_store(&g_u64_baseline_ns, u64_baseline_ns);

    return;
}

uint64_t pipeline_stats_get_baseline_ns(void)
{
    return atomic_load(&g_u64_baseline_ns);
}

/* ================================================================
 * 记录
 * ================================================================ */

/**
 * @brief   取下界（CAS 循环，避免丢失更新）
 * @note    0 视为"尚无样本"，任何正数都比它小。
 */
static void stage_update_min(_Atomic uint64_t *pu64_min, uint64_t u64_value)
{
    uint64_t u64_old;

    if (0u == u64_value)
    {
        return;
    }

    u64_old = atomic_load(pu64_min);

    while ((0u == u64_old) || (u64_value < u64_old))
    {
        if (atomic_compare_exchange_weak(pu64_min, &u64_old, u64_value))
        {
            return;
        }

        /* CAS 失败时 u64_old 已被更新为当前值，循环继续 */
    }

    return;
}

/**
 * @brief   取上界（CAS 循环，理由同 min）
 */
static void stage_update_max(_Atomic uint64_t *pu64_max, uint64_t u64_value)
{
    uint64_t u64_old = atomic_load(pu64_max);

    while (u64_value > u64_old)
    {
        if (atomic_compare_exchange_weak(pu64_max, &u64_old, u64_value))
        {
            return;
        }
    }

    return;
}

void pipeline_stats_record(pipeline_stage_e en_stage, uint64_t u64_elapsed_ns)
{
    if (en_stage >= PSTAGE_COUNT)
    {
        return;
    }

    (void)atomic_fetch_add(&g_au64_count[en_stage], 1u);
    (void)atomic_fetch_add(&g_au64_total_ns[en_stage], u64_elapsed_ns);

    stage_update_max(&g_au64_max_ns[en_stage], u64_elapsed_ns);
    stage_update_min(&g_au64_min_ns[en_stage], u64_elapsed_ns);

    return;
}

void pipeline_stats_record_since_pts(pipeline_stage_e en_stage,
                                     uint64_t u64_now_ns, uint64_t u64_pts_us)
{
    int64_t  s64_pts_ns;
    int64_t  s64_elapsed_ns;
    int64_t  s64_offset_ns;

    if (en_stage >= PSTAGE_COUNT)
    {
        return;
    }

    s64_offset_ns = atomic_load(&g_s64_clock_offset_ns);
    s64_pts_ns    = (int64_t)(u64_pts_us * 1000ULL);

    /* monotonic_ns = pts_ns + offset  →  elapsed = now − (pts + offset) */
    s64_elapsed_ns = (int64_t)u64_now_ns - s64_pts_ns - s64_offset_ns;

    if (s64_elapsed_ns < 0)
    {
        /* ★ 负值说明时钟域不符或 PTS 异常。不能直接取绝对值 ——
         *   那会把"时钟错位 1 小时"显示成"耗时 1 小时"。
         *   记 0 并单独计数，让问题在 neg 列上暴露出来。*/
        (void)atomic_fetch_add(&g_u64_negative_count, 1u);
        return;
    }

    pipeline_stats_record(en_stage, (uint64_t)s64_elapsed_ns);

    return;
}

/* ================================================================
 * 输出
 * ================================================================ */

int32_t pipeline_stats_get(pipeline_stage_e en_stage,
                           pipeline_stage_stats_t *pst_out)
{
    if ((en_stage >= PSTAGE_COUNT) || (NULL == pst_out))
    {
        return -1;
    }

    pst_out->u64_count    = atomic_load(&g_au64_count[en_stage]);
    pst_out->u64_total_ns = atomic_load(&g_au64_total_ns[en_stage]);
    pst_out->u64_max_ns   = atomic_load(&g_au64_max_ns[en_stage]);
    pst_out->u64_min_ns   = atomic_load(&g_au64_min_ns[en_stage]);

    return 0;
}

/**
 * @brief   取某环节平均耗时（毫秒）
 */
static double stage_avg_ms(pipeline_stage_e en_stage,
                           const pipeline_stage_stats_t *past_stats)
{
    if (0u == past_stats[en_stage].u64_count)
    {
        return 0.0;
    }

    return (double)past_stats[en_stage].u64_total_ns /
           (double)past_stats[en_stage].u64_count / 1e6;
}

void pipeline_stats_log(const char *str_tag)
{
    pipeline_stage_stats_t ast_stats[PSTAGE_COUNT];
    uint32_t               u32_index;
    double                 d_baseline_ms;
    double                 d_cap_to_encode;
    double                 d_encode;
    double                 d_cap_to_push;
    double                 d_cap_to_sender;
    double                 d_cap_to_sent;
    double                 d_pool_wait;
    double                 d_queue_wait;
    double                 d_send;
    double                 d_total_max;

    if (NULL == str_tag)
    {
        str_tag = "latency";
    }

    for (u32_index = 0u; u32_index < PSTAGE_COUNT; u32_index++)
    {
        (void)pipeline_stats_get((pipeline_stage_e)u32_index,
                                 &ast_stats[u32_index]);
    }

    if (0u == ast_stats[PSTAGE_CAP_TO_SENT].u64_count)
    {
        return;     /* 还没有任何帧走完整个链路 */
    }

    /* ★ 扣除"采集→用户态可见"的固有基线延迟（实测 32.66ms 恒定）。
     *   它是物理流水线深度，不属于我们要观测的排队/计算开销。*/
    d_baseline_ms   = (double)atomic_load(&g_u64_baseline_ns) / 1e6;

    d_cap_to_encode = stage_avg_ms(PSTAGE_CAP_TO_ENCODE, ast_stats) -
                      d_baseline_ms;
    d_encode        = stage_avg_ms(PSTAGE_ENCODE, ast_stats);
    d_cap_to_push   = stage_avg_ms(PSTAGE_CAP_TO_PUSH, ast_stats) -
                      d_baseline_ms;
    d_cap_to_sender = stage_avg_ms(PSTAGE_CAP_TO_SENDER, ast_stats) -
                      d_baseline_ms;
    d_cap_to_sent   = stage_avg_ms(PSTAGE_CAP_TO_SENT, ast_stats) -
                      d_baseline_ms;
    d_total_max     = ((double)ast_stats[PSTAGE_CAP_TO_SENT].u64_max_ns / 1e6) -
                      d_baseline_ms;

    /* 派生各环节净耗时。
     * ★ 所有累计项都减了同一个 baseline，相减后 baseline 自然抵消，
     *   所以 queue_wait / send 上【不需要】再减一次。*/
    d_pool_wait  = d_cap_to_encode;
    d_queue_wait = d_cap_to_sender - d_cap_to_push;
    d_send       = d_cap_to_sent - d_cap_to_sender;

    /* ★ 防御：客户端中途接入时各环节计数不等，相减可能为负。
     *   夹到 0 而不是打出负值 —— 负的"排队耗时"会误导判断。*/
    if (d_pool_wait < 0.0)
    {
        d_pool_wait = 0.0;
    }
    if (d_encode < 0.0)
    {
        d_encode = 0.0;
    }
    if (d_queue_wait < 0.0)
    {
        d_queue_wait = 0.0;
    }
    if (d_send < 0.0)
    {
        d_send = 0.0;
    }

    CAM_LOG("%s: n=%llu base=%.1fms | pool=%.2fms enc=%.2fms queue=%.2fms "
            "send=%.2fms | total=%.2fms max=%.2fms (enc_max=%.2fms) | neg=%llu",
            str_tag,
            (unsigned long long)ast_stats[PSTAGE_CAP_TO_SENT].u64_count,
            d_baseline_ms,
            d_pool_wait, d_encode, d_queue_wait, d_send,
            d_cap_to_sent, d_total_max,
            (double)ast_stats[PSTAGE_ENCODE].u64_max_ns / 1e6,
            (unsigned long long)atomic_load(&g_u64_negative_count));

    return;
}
