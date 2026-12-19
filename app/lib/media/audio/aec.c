/**
 * @file    audio_aec.c
 * @brief   声学回声消除实现（SpeexDSP + 无锁 SPSC 参考信号环缓冲）
 *
 * 设计理由、链路位置、参考信号取点、延迟与滤波器长度、
 * 线程模型 —— 全部见 audio_aec.h 的文件头。
 */

#include "lib/media/audio/aec.h"

#include <stdlib.h>
#include <string.h>
#include <speex/speex_echo.h>

#include "lib/log/cam_log.h"

/* ============================ 内部类型 ============================ */

/**
 * @brief   无锁 SPSC 环形缓冲（16 位样本）
 *
 * ★ 为什么不用互斥锁：见 audio_aec.h 的"线程模型" ——
 *   消费者是准实时的 ALSA 采集线程，被锁阻塞会导致 ALSA 溢出。
 *
 * ★ 约束（必须严格遵守，否则无锁不成立）：
 *      u32_wr 只由生产者写，u32_rd 只由消费者写。
 *      任何一方都不会写对方的索引。
 */
typedef struct
{
    int16_t         *pi16_buf;
    uint32_t         u32_mask;      /**< 容量-1（容量必须是 2 的幂）*/
    volatile uint32_t u32_wr;       /**< 生产者独占 */
    volatile uint32_t u32_rd;       /**< 消费者独占 */
} aec_ring_t;

struct audio_aec_t
{
    SpeexEchoState  *pst_echo;

    uint32_t         u32_filter_samples;

    aec_ring_t       st_ring;

    int16_t         *pi16_ref;      /**< 消费者侧取出的参考帧 */
    int16_t         *pi16_out;      /**< speex 输出缓冲（不 in-place）*/

    /* ---- 冲激响应测量用的缓冲（只分配一次）---- */
    spx_int32_t     *ps32_ir;       /**< 滤波器冲激响应 */
    int32_t          s32_ir_size;

    /* ---- ERLE 累积（每测量周期清零）----
     * ⚠️ 用 u64 且周期清零：单帧平方和最大 320×32768² ≈ 3.4e11，
     *    不清零累积几百万帧会溢出。*/
    uint64_t         u64_energy_in;
    uint64_t         u64_energy_out;
    uint32_t         u32_period_frames;   /**< 本周期已算帧数 */

    audio_aec_stats_t st_stats;

    uint32_t         u32_meas_period;/**< 每多少帧测一次（1 秒为默认）*/

    /** 上次日志时的 ref_pushed —— 用来判断"本周期有没有参考信号流入"。
     *  ★ 见周期日志的说明：没有下行音频时不该报 ERLE/延迟。*/
    uint64_t         u64_ref_last_log;
};

/** 测量周期：每 1 秒更新一次延迟/ERLE（50 帧 × 20ms）*/
#define AEC_MEAS_PERIOD_FRAMES      (50u)

/* ============================ 环形缓冲 ============================ */

/**
 * @brief   生产者入环
 * @return  实际写入的样本数
 *
 * @note    ★ 环满 → 丢**新**数据（不覆盖旧的）。
 *            理由：这里跑在 GStreamer streaming 线程，绝不能阻塞；
 *            丢新数据最多让参考信号滞后一点点，
 *            而消费者侧的"高水位重同步"会很快把它拉回来。
 *          ⚠️ 不能在这里"丢旧数据" —— 那要改读指针，
 *            而读指针归消费者独占（改了就不是无锁了）。
 */
static uint32_t aec_ring_push(aec_ring_t *pst_ring, const int16_t *pi16_src,
                              uint32_t u32_n)
{
    uint32_t u32_wr;
    uint32_t u32_rd;
    uint32_t u32_cap;
    uint32_t u32_used;
    uint32_t u32_free;
    uint32_t u32_i;

    /* ★ RELAXED 够了：只读自己的写指针，不需要与其他线程同步 */
    u32_wr   = __atomic_load_n(&pst_ring->u32_wr, __ATOMIC_RELAXED);
    /* ★ ACQUIRE：必须看到消费者推进后的最新读指针，否则会误判"已满" */
    u32_rd   = __atomic_load_n(&pst_ring->u32_rd, __ATOMIC_ACQUIRE);

    u32_cap  = pst_ring->u32_mask + 1u;
    u32_used = u32_wr - u32_rd;         /* uint 回绕天然正确 */
    /* ★ 留一个空位区分"空"与"满"（否则满和空都是 wr==rd）*/
    u32_free = u32_cap - 1u - u32_used;

    if (u32_n > u32_free)
    {
        u32_n = u32_free;               /* 丢弃放不下的新数据 */
    }

    for (u32_i = 0u; u32_i < u32_n; u32_i++)
    {
        pst_ring->pi16_buf[(u32_wr + u32_i) & pst_ring->u32_mask] =
            pi16_src[u32_i];
    }

    /* ★ RELEASE：保证上面写的数据对消费者可见后，才公布新写指针 */
    __atomic_store_n(&pst_ring->u32_wr, u32_wr + u32_n, __ATOMIC_RELEASE);

    return u32_n;
}

/**
 * @brief   消费者取样本（含时钟漂移重同步）
 * @return  实际取到的样本数（< u32_n 时不足部分由调用方补零）
 *
 * @note    ★★ 重同步逻辑见 audio_aec.h 的 AUDIO_AEC_RING_HIGH_FRAMES：
 *            积压超过高水位说明生产者更快，丢弃最旧的数据
 *            （读指针归消费者独占，改它是安全的）。
 */
static uint32_t aec_ring_pop(aec_ring_t *pst_ring, int16_t *pi16_dst,
                             uint32_t u32_n, uint32_t *pu32_resync)
{
    uint32_t u32_wr;
    uint32_t u32_rd;
    uint32_t u32_used;
    uint32_t u32_take;
    uint32_t u32_skip = 0u;
    uint32_t u32_i;

    u32_wr = __atomic_load_n(&pst_ring->u32_wr, __ATOMIC_ACQUIRE);
    u32_rd = __atomic_load_n(&pst_ring->u32_rd, __ATOMIC_RELAXED);

    u32_used = u32_wr - u32_rd;

    /* ★★ 重同步：积压超过上限 → 丢弃最旧的数据，回落到目标值。
     *    见 audio_aec.h 的 AUDIO_AEC_RING_MAX_SAMPLES ——
     *    关键在于**落回目标值而不是留在上限**，
     *    否则参考信号会永久滞后一个上限的量，直接吃掉滤波器预算。
     *    ⚠️ 只有消费者能这么做（读指针归它独占）。*/
    if (u32_used > AUDIO_AEC_RING_MAX_SAMPLES)
    {
        u32_skip = u32_used - AUDIO_AEC_RING_TARGET_SAMPLES;
        if (NULL != pu32_resync)
        {
            (*pu32_resync)++;
        }
    }

    u32_used -= u32_skip;

    u32_take = (u32_used < u32_n) ? u32_used : u32_n;

    for (u32_i = 0u; u32_i < u32_take; u32_i++)
    {
        pi16_dst[u32_i] = pst_ring->pi16_buf[(u32_rd + u32_skip + u32_i)
                                             & pst_ring->u32_mask];
    }

    /* ★ RELEASE：与生产者的 ACQUIRE 配对，让它看到我们释放出的空间 */
    __atomic_store_n(&pst_ring->u32_rd, u32_rd + u32_skip + u32_take,
                     __ATOMIC_RELEASE);

    return u32_take;
}

/* ============================ 生命周期 ============================ */

audio_aec_t *audio_aec_create(uint32_t u32_filter_ms)
{
    audio_aec_t *pst_aec;
    uint32_t     u32_filter_samples;
    uint32_t     u32_rate = AUDIO_AEC_SAMPLE_RATE;

    if (0u == u32_filter_ms)
    {
        u32_filter_ms = AUDIO_AEC_DEFAULT_FILTER_MS;
    }

    /* 滤波器长度（样本数）= ms × rate / 1000 */
    u32_filter_samples = (u32_filter_ms * AUDIO_AEC_SAMPLE_RATE) / 1000u;

    /* ★ SpeexDSP 硬要求：filter_length 必须 >= frame_size
     *   （否则 speex_echo_state_init 会失败或行为未定义）*/
    if (u32_filter_samples < AUDIO_AEC_FRAME_SAMPLES)
    {
        u32_filter_samples = AUDIO_AEC_FRAME_SAMPLES;
    }

    pst_aec = (audio_aec_t *)calloc(1u, sizeof(*pst_aec));
    if (NULL == pst_aec)
    {
        CAM_LOG_ERR("AEC: !! calloc failed");
        return NULL;
    }

    pst_aec->u32_filter_samples = u32_filter_samples;

    /* ---- 建 SpeexDSP 回声消除器 ---- */
    pst_aec->pst_echo = speex_echo_state_init((int)AUDIO_AEC_FRAME_SAMPLES,
                                              (int)u32_filter_samples);
    if (NULL == pst_aec->pst_echo)
    {
        CAM_LOG_ERR("AEC: !! speex_echo_state_init failed (frame %u, filter %u)",
                (unsigned)AUDIO_AEC_FRAME_SAMPLES,
                (unsigned)u32_filter_samples);
        free(pst_aec);
        return NULL;
    }

    /* ★★ 采样率必须显式告诉 SpeexDSP。
     *   它内部用这个值配置 VAD / 泄漏估计 / 最小能量门限。
     *   不设的话会按默认值（8000）算，在 16k 下会**明显变差**，
     *   而且不会报任何错 —— 又是"配错了只是效果差"的那类参数。*/
    {
        spx_int32_t s32_rate = (spx_int32_t)u32_rate;

        (void)speex_echo_ctl(pst_aec->pst_echo,
                             SPEEX_ECHO_SET_SAMPLING_RATE, &s32_rate);
    }

    /* ---- 缓冲 ---- */
    pst_aec->st_ring.u32_mask = AUDIO_AEC_RING_SAMPLES - 1u;
    pst_aec->st_ring.pi16_buf = (int16_t *)calloc(AUDIO_AEC_RING_SAMPLES,
                                                  sizeof(int16_t));
    pst_aec->pi16_ref = (int16_t *)calloc(AUDIO_AEC_FRAME_SAMPLES,
                                          sizeof(int16_t));
    pst_aec->pi16_out = (int16_t *)calloc(AUDIO_AEC_FRAME_SAMPLES,
                                          sizeof(int16_t));

    /* ---- 冲激响应缓冲 ----
     * ★ 先问 SpeexDSP 实际的长度（不假设它 == filter_length，
     *   可能会被内部调整），再分配。*/
    {
        spx_int32_t s32_size = 0;

        if (0 == speex_echo_ctl(pst_aec->pst_echo,
                                SPEEX_ECHO_GET_IMPULSE_RESPONSE_SIZE,
                                &s32_size))
        {
            pst_aec->s32_ir_size = (int32_t)s32_size;
        }
        else
        {
            pst_aec->s32_ir_size = (int32_t)u32_filter_samples;
        }
    }

    if (pst_aec->s32_ir_size > 0)
    {
        pst_aec->ps32_ir = (spx_int32_t *)calloc((size_t)pst_aec->s32_ir_size,
                                                 sizeof(spx_int32_t));
    }

    pst_aec->u32_meas_period = AEC_MEAS_PERIOD_FRAMES;

    if ((NULL == pst_aec->st_ring.pi16_buf) || (NULL == pst_aec->pi16_ref) ||
        (NULL == pst_aec->pi16_out))
    {
        CAM_LOG_ERR("AEC: !! buffer allocation failed");
        audio_aec_destroy(pst_aec);
        return NULL;
    }

    /* ★ 环容量必须是 2 的幂（用 &mask 取模）—— 编译期常量已在头文件保证，
     *   这里运行时再兜一次：万一有人改了宏，立刻报错而不是静默出错。*/
    if (0u != (AUDIO_AEC_RING_SAMPLES & (AUDIO_AEC_RING_SAMPLES - 1u)))
    {
        CAM_LOG_ERR("AEC: !! ring capacity %u is not a power of 2 - modulo will break",
                (unsigned)AUDIO_AEC_RING_SAMPLES);
        audio_aec_destroy(pst_aec);
        return NULL;
    }

    CAM_LOG_NOTICE("AEC: * created (%uHz frame=%u(%ums) filter=%u samples(~%ums))",
            (unsigned)AUDIO_AEC_SAMPLE_RATE,
            (unsigned)AUDIO_AEC_FRAME_SAMPLES,
            (unsigned)(AUDIO_AEC_FRAME_SAMPLES * 1000u / AUDIO_AEC_SAMPLE_RATE),
            (unsigned)u32_filter_samples,
            (unsigned)(u32_filter_samples * 1000u
                       / AUDIO_AEC_SAMPLE_RATE));
    CAM_LOG("AEC: cost note - filter %u samples = %u blocks of %u;"
            " if CPU is tight on A7, shrink it based on MEASURED delay,"
            " do not guess",
            (unsigned)u32_filter_samples,
            (unsigned)((u32_filter_samples + AUDIO_AEC_FRAME_SAMPLES - 1u)
                       / AUDIO_AEC_FRAME_SAMPLES),
            (unsigned)AUDIO_AEC_FRAME_SAMPLES);

    return pst_aec;
}

void audio_aec_destroy(audio_aec_t *pst_aec)
{
    if (NULL == pst_aec)
    {
        return;
    }

    if (NULL != pst_aec->pst_echo)
    {
        speex_echo_state_destroy(pst_aec->pst_echo);
        pst_aec->pst_echo = NULL;
    }

    free(pst_aec->st_ring.pi16_buf);
    free(pst_aec->pi16_ref);
    free(pst_aec->pi16_out);
    free(pst_aec->ps32_ir);
    free(pst_aec);

    return;
}

/* ============================ 生产者侧 ============================ */

int32_t audio_aec_push_ref(audio_aec_t *pst_aec, const int16_t *pi16_pcm,
                           uint32_t u32_n)
{
    uint32_t u32_wrote;

    if ((NULL == pst_aec) || (NULL == pi16_pcm) || (0u == u32_n))
    {
        return -1;
    }

    u32_wrote = aec_ring_push(&pst_aec->st_ring, pi16_pcm, u32_n);

    pst_aec->st_stats.u64_ref_pushed += u32_wrote;
    if (u32_wrote < u32_n)
    {
        pst_aec->st_stats.u64_ref_dropped += (uint64_t)(u32_n - u32_wrote);

        /* ★ 限流告警：环满说明参考信号与采集速率长期不匹配，
         *   继续下去 AEC 会逐渐失效（参考信号滞后）。*/
        if (0u == (pst_aec->st_stats.u64_ref_dropped % 16000u))
        {
            CAM_LOG_WARN("AEC: ! reference ring full (%llu samples dropped in total) -"
                    " playback/capture clocks may be drifting,"
                    " AEC quality will degrade",
                    (unsigned long long)pst_aec->st_stats.u64_ref_dropped);
        }
    }

    return (int32_t)u32_wrote;
}

/* ============================ 消费者侧 ============================ */

int32_t audio_aec_process(audio_aec_t *pst_aec, int16_t *pi16_pcm,
                          uint32_t u32_n)
{
    uint32_t u32_got;
    uint32_t u32_resync = 0u;

    if ((NULL == pst_aec) || (NULL == pi16_pcm))
    {
        return -1;
    }

    if (u32_n != AUDIO_AEC_FRAME_SAMPLES)
    {
        /* ⚠️ 帧长必须严格一致：SpeexEchoState 按 frame_size 初始化，
         *    传别的长度会读越界。必须拦住。*/
        pst_aec->st_stats.u64_proc_errs++;
        return -1;
    }

    /* ---- ① 取参考信号 ----
     * ⚠️ 重同步计数用的是**局部 u32**，回来后再累加到 u64 统计里。
     *    直接把 &u64 当 uint32_t* 传会写坏相邻内存（曾经差点这么写）。*/
    u32_got = aec_ring_pop(&pst_aec->st_ring, pst_aec->pi16_ref, u32_n,
                           &u32_resync);

    if (0u != u32_resync)
    {
        pst_aec->st_stats.u64_ref_resync += (uint64_t)u32_resync;
    }

    if (u32_got < u32_n)
    {
        /* ★ 补零而不是跳过：跳帧会让自适应滤波器停止更新（更难收敛）。
         *   补零等价于"这段时间扬声器没出声"，
         *   滤波器会据此更新，比完全不更新好。*/
        (void)memset(&pst_aec->pi16_ref[u32_got], 0,
                     (size_t)(u32_n - u32_got) * sizeof(int16_t));
        pst_aec->st_stats.u64_ref_underrun++;
    }

    /* ---- ② 消回声 ----
     * ★ 输出写到独立缓冲再拷回，不赌 speex 支持 in-place。*/
    speex_echo_cancellation(pst_aec->pst_echo, pi16_pcm, pst_aec->pi16_ref,
                            pst_aec->pi16_out);

    /* ---- ③ 累积 ERLE 能量（★ 在拷回之前拿"输入"，拷回后就是"输出"）----
     * ★ 用 int64 累加器：320 × 32768² 最大约 3.4e11，
     *   每测量周期（1 秒）清零，不会溢出 u64。*/
    {
        uint64_t u64_in  = 0u;
        uint64_t u64_out = 0u;
        uint32_t u32_i;

        for (u32_i = 0u; u32_i < u32_n; u32_i++)
        {
            int32_t s32_i = (int32_t)pi16_pcm[u32_i];
            int32_t s32_o = (int32_t)pst_aec->pi16_out[u32_i];

            u64_in  += (uint64_t)(s32_i * s32_i);
            u64_out += (uint64_t)(s32_o * s32_o);
        }

        pst_aec->u64_energy_in  += u64_in;
        pst_aec->u64_energy_out += u64_out;
        pst_aec->u32_period_frames++;
    }

    (void)memcpy(pi16_pcm, pst_aec->pi16_out,
                 (size_t)u32_n * sizeof(int16_t));

    pst_aec->st_stats.u64_proc_frames++;

    /* ---- ④ 周期性更新效果指标（默认每 1 秒一次）----
     * ★ 不每帧做：读冲激响应是 O(filter_length)，
     *   每帧做会白耗 CPU（每秒一次足够观察趋势）。*/
    if (pst_aec->u32_period_frames >= pst_aec->u32_meas_period)
    {
        /* ERLE = 10·log10(Σin² / Σout²) —— 用整数 log2 近似再换算，
         * 避免在准实时线程里调 log10（可接受，1 秒才一次，
         * 但整数版本更省且量级够用）。*/
        if ((0u != pst_aec->u64_energy_out) &&
            (pst_aec->u64_energy_in > pst_aec->u64_energy_out))
        {
            uint64_t u64_ratio = pst_aec->u64_energy_in /
                                 pst_aec->u64_energy_out;
            int32_t  s32_l2    = 0;
            uint64_t u64_tmp   = u64_ratio;

            while (u64_tmp > 1u)
            {
                u64_tmp >>= 1;
                s32_l2++;
            }
            /* 1 bit ≈ 3.0103 dB */
            pst_aec->st_stats.s32_erle_db = (int32_t)((s32_l2 * 30103) / 10000);
        }
        else
        {
            pst_aec->st_stats.s32_erle_db = 0;
        }

        pst_aec->st_stats.u64_erle_frames += pst_aec->u32_period_frames;

        /* 测一次真实回声延迟（见下面函数的说明）*/
        {
            int32_t s32_d = -1;
            int32_t s32_c = 0;

            if (0 == audio_aec_probe_delay(pst_aec, &s32_d, &s32_c))
            {
                pst_aec->st_stats.s32_delay_ms   = s32_d;
                pst_aec->st_stats.s32_delay_conf = s32_c;
            }
        }

        /* ★ 周期性把关键指标打到日志上 ——
         *   调参全靠它们，不能只在内存里转。
         *
         * ⚠️ 必须区分“真有下行音频”与“空转”：
         *    没人对着手机说话时根本没有参考信号，
         *    此时 ERLE≈0、延迟不可信、欠载计数一直涨 ——
         *    这些都是**正常现象**，不是故障。
         *    以前不分场景只看数字会把人带偏。*/
        {
            uint32_t u32_used;
            uint64_t u64_ref_now = pst_aec->st_stats.u64_ref_pushed;
            int32_t  b_ref_flowing;

            u32_used = __atomic_load_n(&pst_aec->st_ring.u32_wr,
                                       __ATOMIC_RELAXED) -
                       __atomic_load_n(&pst_aec->st_ring.u32_rd,
                                       __ATOMIC_RELAXED);

            b_ref_flowing = (u64_ref_now != pst_aec->u64_ref_last_log);
            pst_aec->u64_ref_last_log = u64_ref_now;

            if (0 == b_ref_flowing)
            {
                /* 本周期没有任何参考信号（手机没在收音）——
                 * 只报一行简讯，不报 ERLE/延迟这些无意义的数。*/
                if (0u == (pst_aec->st_stats.u64_erle_frames % 500u))
                {
                    CAM_LOG("AEC: idle (no downlink audio -> no reference;"
                            " captured frames=%llu)",
                            (unsigned long long)pst_aec->st_stats.u64_erle_frames);
                }
            }
            else
            {
                int32_t s32_lim_ms = (int32_t)(pst_aec->u32_filter_samples
                                               * 1000u / AUDIO_AEC_SAMPLE_RATE);

                CAM_LOG("AEC: ERLE=%d dB | measured echo delay=%d ms (confidence %d%%) |"
                        " reference backlog=%u samples(%.0f ms)"
                        " | processed frames=%llu",
                        (int)pst_aec->st_stats.s32_erle_db,
                        (int)pst_aec->st_stats.s32_delay_ms,
                        (int)pst_aec->st_stats.s32_delay_conf,
                        (unsigned)u32_used,
                        (double)u32_used * 1000.0 / (double)AUDIO_AEC_SAMPLE_RATE,
                        (unsigned long long)pst_aec->st_stats.u64_erle_frames);

                /* ★★★ 最要紧的一条告警：滤波器长度不够就【完全失效】
                 *
                 * ★ 为什么必须喊出来：
                 *   实测（板端合成回声验证）——
                 *      延迟 200ms / 滤波器 240ms → ERLE 25.9 dB（有效）
                 *      延迟 300ms / 滤波器 240ms → ERLE  0.0 dB（**零效果**）
                 *   失败模式是"悬崖式"的：不是效果变差，而是**一点用都没有**。
                 *   ⇒ 一旦实测延迟逼近滤波器上限，必须让人立刻看见。*/
                if ((pst_aec->st_stats.s32_delay_conf >= 10) &&
                    (pst_aec->st_stats.s32_delay_ms >= (s32_lim_ms * 8 / 10)))
                {
                    CAM_LOG_ERR("AEC: !! measured echo delay %d ms is close to the filter limit %d ms"
                            " - once exceeded, AEC FAILS COMPLETELY"
                            " rather than degrading."
                            " Raise --aec-filter-ms to at least %d"
                            " (1.5x-2x the measured value)",
                            (int)pst_aec->st_stats.s32_delay_ms, (int)s32_lim_ms,
                            (int)(pst_aec->st_stats.s32_delay_ms * 3 / 2));
                }

                /* 反过来：滤波器明显过大（实测延迟不到上限的一半）→ 提示可省 CPU。
                 * ★ 只在置信度够高时才劝缩减，否则可能被"没收敛"的假值带偏。*/
                if ((pst_aec->st_stats.s32_delay_conf >= 15) &&
                    (pst_aec->st_stats.s32_erle_db > 6) &&
                    (pst_aec->st_stats.s32_delay_ms > 0) &&
                    (pst_aec->st_stats.s32_delay_ms < (s32_lim_ms / 2)))
                {
                    CAM_LOG("AEC: note - measured delay %d ms is far below the filter limit %d ms;"
                            " --aec-filter-ms %d would save CPU",
                            (int)pst_aec->st_stats.s32_delay_ms, (int)s32_lim_ms,
                            (int)(pst_aec->st_stats.s32_delay_ms * 3 / 2));
                }
            }
        }

        pst_aec->u64_energy_in     = 0u;
        pst_aec->u64_energy_out    = 0u;
        pst_aec->u32_period_frames = 0u;
    }

    return 0;
}

int32_t audio_aec_probe_delay(audio_aec_t *pst_aec, int32_t *ps32_delay_ms,
                              int32_t *ps32_conf)
{
    uint64_t u64_total = 0u;
    uint64_t u64_peak  = 0u;
    int32_t  s32_peak_at = -1;
    int32_t  s32_i;

    if ((NULL == pst_aec) || (NULL == pst_aec->ps32_ir) ||
        (pst_aec->s32_ir_size <= 0))
    {
        return -1;
    }

    if (NULL != ps32_delay_ms) { *ps32_delay_ms = -1; }
    if (NULL != ps32_conf)     { *ps32_conf     = 0;  }

    if (0 != speex_echo_ctl(pst_aec->pst_echo, SPEEX_ECHO_GET_IMPULSE_RESPONSE,
                            pst_aec->ps32_ir))
    {
        return -2;
    }

    /* ★ 只关心**峰值位置**与**峰值占比**，所以完全不关心数值尺度
     *   （SpeexDSP 返回的是定点 Q 格式，不同版本/配置可能不同）。
     *   两个指标都是尺度无关的 —— 这正是选它们的原因。*/
    for (s32_i = 0; s32_i < pst_aec->s32_ir_size; s32_i++)
    {
        int64_t s64_v = (int64_t)pst_aec->ps32_ir[s32_i];
        uint64_t u64_a = (uint64_t)((s64_v < 0) ? -s64_v : s64_v);

        u64_total += u64_a;
        if (u64_a > u64_peak)
        {
            u64_peak    = u64_a;
            s32_peak_at = s32_i;
        }
    }

    if ((0u == u64_total) || (s32_peak_at < 0))
    {
        /* 滤波器还全是 0（刚启动 / 一直没有回声可学）*/
        return 0;
    }

    if (NULL != ps32_delay_ms)
    {
        *ps32_delay_ms = (s32_peak_at * 1000) / (int32_t)AUDIO_AEC_SAMPLE_RATE;
    }

    if (NULL != ps32_conf)
    {
        /* 置信度 = 峰值 / 总能量（0..100）。
         * ★ 滤波器未收敛时能量分散，这个值很小；
         *   收敛良好时能量集中在真实延迟处，该值显著上升。*/
        uint64_t u64_pct = (u64_peak * 100u) / u64_total;

        *ps32_conf = (int32_t)((u64_pct > 100u) ? 100u : u64_pct);
    }

    return 0;
}

void *audio_aec_get_echo_state(const audio_aec_t *pst_aec)
{
    return (NULL != pst_aec) ? (void *)pst_aec->pst_echo : NULL;
}

void audio_aec_get_stats(const audio_aec_t *pst_aec, audio_aec_stats_t *pst_out)
{
    uint32_t u32_wr;
    uint32_t u32_rd;

    if ((NULL == pst_aec) || (NULL == pst_out))
    {
        return;
    }

    *pst_out = pst_aec->st_stats;
    pst_out->u32_filter_samples = pst_aec->u32_filter_samples;

    u32_wr = __atomic_load_n(&pst_aec->st_ring.u32_wr, __ATOMIC_RELAXED);
    u32_rd = __atomic_load_n(&pst_aec->st_ring.u32_rd, __ATOMIC_RELAXED);
    pst_out->u32_ring_used = u32_wr - u32_rd;

    return;
}
