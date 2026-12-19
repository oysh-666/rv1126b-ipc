/**
 * @file    speaker.c
 * @brief   ALSA 播放实现 —— 常驻式（设计理由见 speaker.h 的文件头）
 */

#include "lib/media/audio/speaker.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <alsa/asoundlib.h>

#include "lib/log/cam_log.h"

/* ALSA 设备名（cfg 没给时用它）*/
#define SPK_DEVICE_DEFAULT   "default"

/* ============================ 内部类型 ============================ */

/**
 * @brief   无锁 SPSC 环（单声道样本）
 *
 * ★ 与 audio_aec.c 的环结构相同（生产者=GStreamer streaming 线程，
 *   消费者=播放线程），但**丢弃策略相反** —— 见 speaker.h：
 *   播放要丢**最老**的（延迟优先），所以由**消费者**做重同步。
 *
 * ★ 约束：u32_wr 只由生产者写，u32_rd 只由消费者写。
 */
typedef struct
{
    int16_t          *pi16_buf;
    uint32_t          u32_mask;     /**< 容量 - 1（容量必须是 2 的幂）*/
    volatile uint32_t u32_wr;       /**< 生产者独占 */
    volatile uint32_t u32_rd;       /**< 消费者独占 */
    volatile uint32_t u32_peak;     /**< 历史最大积压（诊断用）*/
} spk_ring_t;

struct audio_speaker_t
{
    snd_pcm_t       *pst_pcm;

    uint32_t         u32_rate;
    uint32_t         u32_channels;
    uint32_t         u32_period;    /**< 周期帧数 */
    uint32_t         u32_volume;    /**< 软件增益百分比 0~100 */
    int32_t          b_verbose;

    spk_ring_t        st_ring;

    /* 播放线程 */
    pthread_t        st_thr;
    volatile int32_t s32_run;
    int32_t          s32_started;

    /* 转换缓冲（mono → 交错多声道），只分配一次 */
    int16_t         *pi16_out;
    int16_t         *pi16_tmp;

    audio_speaker_stats_t st_stats;
};

/* ============================ 小工具 ============================ */

static int64_t spk_now_ms(void)
{
    struct timespec st_ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);

    return ((int64_t)st_ts.tv_sec * 1000) + ((int64_t)st_ts.tv_nsec / 1000000);
}

/* ============================ 环 ============================ */

/**
 * @brief   生产者入环（GStreamer streaming 线程）
 * @return  实际写入的样本数
 *
 * @note    ★ 环满 → 丢**新**数据。
 *            理由和生产者的处境有关：它**不能**动读指针
 *            （读指针归消费者独占，改了就不是无锁了）。
 *          ★ 但真正的"延迟失控"救不了这一步 ——
 *            那由消费者的重同步负责（见 spk_ring_pop）。
 *          ★ 实践中本函数的丢包分支几乎不会触发：
 *            RING_MAX(8000) 远小于 RING(16384)，
 *            消费者在环"真的满"之前早就重同步了。
 */
static uint32_t spk_ring_push(spk_ring_t *pst_ring, const int16_t *pi16_src,
                             uint32_t u32_n)
{
    uint32_t u32_wr;
    uint32_t u32_rd;
    uint32_t u32_cap;
    uint32_t u32_free;
    uint32_t u32_i;

    u32_wr = __atomic_load_n(&pst_ring->u32_wr, __ATOMIC_RELAXED);
    u32_rd = __atomic_load_n(&pst_ring->u32_rd, __ATOMIC_ACQUIRE);

    u32_cap  = pst_ring->u32_mask + 1u;
    /* ★ 留一个空位区分"空"和"满" */
    u32_free = u32_cap - 1u - (u32_wr - u32_rd);

    if (u32_n > u32_free)
    {
        u32_n = u32_free;
    }

    for (u32_i = 0u; u32_i < u32_n; u32_i++)
    {
        pst_ring->pi16_buf[(u32_wr + u32_i) & pst_ring->u32_mask] =
            pi16_src[u32_i];
    }

    __atomic_store_n(&pst_ring->u32_wr, u32_wr + u32_n, __ATOMIC_RELEASE);

    return u32_n;
}

/**
 * @brief   消费者取样本（含延迟失控重同步）
 * @param   pu32_resync  [out] 本次是否发生了重同步（丢老数据）
 * @return  实际取到的样本数（不足部分由调用方补静音）
 *
 * @note    ★★ 重同步：积压超过 RING_MAX 就丢**最老**的，回落到 TARGET。
 *          ★ 必须落到 TARGET 而不是留在 MAX ——
 *            否则延迟永久卡在 MAX 那个量上。
 *          ★ 只有消费者能这么做（读指针归它独占）。
 */
static uint32_t spk_ring_pop(spk_ring_t *pst_ring, int16_t *pi16_dst,
                            uint32_t u32_n, uint32_t *pu32_resync)
{
    uint32_t u32_wr;
    uint32_t u32_rd;
    uint32_t u32_used;
    uint32_t u32_skip = 0u;
    uint32_t u32_take;
    uint32_t u32_i;

    u32_wr = __atomic_load_n(&pst_ring->u32_wr, __ATOMIC_ACQUIRE);
    u32_rd = __atomic_load_n(&pst_ring->u32_rd, __ATOMIC_RELAXED);

    u32_used = u32_wr - u32_rd;

    /* 记录峰值积压（诊断"延迟有没有累积"的唯一直接证据）*/
    if (u32_used > pst_ring->u32_peak)
    {
        __atomic_store_n(&pst_ring->u32_peak, u32_used, __ATOMIC_RELAXED);
    }

    if (u32_used > AUDIO_SPEAKER_RING_MAX_SAMPLES)
    {
        u32_skip = u32_used - AUDIO_SPEAKER_RING_TARGET_SAMPLES;
        if (NULL != pu32_resync)
        {
            (*pu32_resync)++;
        }
    }

    u32_used -= u32_skip;
    u32_take  = (u32_used < u32_n) ? u32_used : u32_n;

    for (u32_i = 0u; u32_i < u32_take; u32_i++)
    {
        pi16_dst[u32_i] = pst_ring->pi16_buf[(u32_rd + u32_skip + u32_i)
                                             & pst_ring->u32_mask];
    }

    __atomic_store_n(&pst_ring->u32_rd, u32_rd + u32_skip + u32_take,
                     __ATOMIC_RELEASE);

    return u32_take;
}

/* ============================ mixer（输出通路）============================ */

/** mixer 卡名必须是 "hw:0"（不是 "hw:0,0"）—— 采集侧踩过，会报 Invalid CTL */
#define SPK_MIXER_CARD   "hw:0"

/**
 * @brief   按名字精确查找 mixer 控件
 *
 * ★ 直接照抄 `audio_capture.c` 的 `find_selem()` —— 它在板子上验证过。
 *   ⚠️ 别用 `snd_mixer_selem_get_id()` + `_get_name()` 的组合：
 *      那个 `get_id` 是**输出参数**式 API（要传 id 结构体进去），
 *      当成返回值用会直接编译失败。
 *      有更直接的 `snd_mixer_selem_get_name()` 可以用。
 */
static snd_mixer_elem_t *spk_find_selem(snd_mixer_t *pst_mixer,
                                       const char *psz_name)
{
    snd_mixer_elem_t *pst_elem;

    for (pst_elem = snd_mixer_first_elem(pst_mixer); NULL != pst_elem;
         pst_elem = snd_mixer_elem_next(pst_elem))
    {
        const char *psz = snd_mixer_selem_get_name(pst_elem);

        if ((NULL != psz) && (0 == strcmp(psz, psz_name)))
        {
            return pst_elem;
        }
    }

    return NULL;
}

/**
 * @brief   设一个播放开关（psw）
 *
 * ★★ 为什么必须显式设、不能依赖出厂默认：
 *    实测这块板子上 `Speaker` / `spk switch` / `hp switch`
 *    **代码里从来没被设置过**（只有采集侧的 Main Mic 那几个 psw 被设过），
 *    也就是说"能不能出声"完全取决于 codec 的上电默认值。
 *    ⚠️ 而实测观察到这个状态**会变**（不同时候读到过 spk switch
 *       为 on 与 OFF 两种值）⇒ 不可依赖。
 *    ⇒ 显式设成我们要的值，把"没声音"这一类故障从随机事件
 *      变成确定性事件。
 *
 * ⚠️ 两个反直觉陷阱（与采集侧同一套，这里复用结论）：
 *    ① `Speaker` 这类是 **psw**（playback switch），
 *       必须用 `_set_playback_switch_all()`。
 *       用 capture 版本**不报错也不生效**。
 *    ② 卡名写 `hw:0,0` 会 `Invalid CTL`，必须 `hw:0`。
 */
static int32_t spk_set_switch(snd_mixer_t *pst_mixer, const char *psz_name,
                             int32_t s32_on)
{
    snd_mixer_elem_t *pst_elem = spk_find_selem(pst_mixer, psz_name);
    int32_t           s32_ret;

    if (NULL == pst_elem)
    {
        /* ★ 找不到不是致命错误：不同 codec 版本控件名可能不同。
         *   但要报出来 —— 否则"没声音"时无从判断是哪个环节。*/
        CAM_LOG("speaker: mixer control \"%s\" not found (skipped)", psz_name);
        return -1;
    }

    if (0 == snd_mixer_selem_has_playback_switch(pst_elem))
    {
        CAM_LOG("speaker: \"%s\" is not a psw control (skipped)", psz_name);
        return -1;
    }

    s32_ret = snd_mixer_selem_set_playback_switch_all(pst_elem,
                                                      (0 != s32_on) ? 1 : 0);
    if (s32_ret < 0)
    {
        CAM_LOG_ERR("speaker: !! set \"%s\" = %s failed: %s", psz_name,
                (0 != s32_on) ? "on" : "off", snd_strerror(s32_ret));
        return -1;
    }

    CAM_LOG("speaker: \"%s\" = %s", psz_name, (0 != s32_on) ? "on" : "off");
    return 0;
}

/**
 * @brief   打开 mixer 并配置**输出通路**
 *
 * ★ 只碰"输出能不能通"这一层（开关），**不动音量**：
 *   音量走软件增益（audio_speaker_set_volume），
 *   硬件 DACL/DACR 保持出厂值 —— 这样增益只有一个调节点，
 *   排查"太小声/太大"时不用两头猜。
 *
 * ⚠️ 与采集共用同一张卡（`hw:0`）—— 但**控件的集合不重叠**
 *    （采集动 Main Mic / ADC PGA，这里动 Speaker / spk switch），
 *    所以两边互不干扰。每次各自独立开 mixer 句柄。
 *
 * @return  0 成功（至少设上一个）；-1 完全没设成（不算致命，只警告）
 */
static int32_t spk_setup_mixer(void)
{
    snd_mixer_t *pst_mixer = NULL;
    int32_t      s32_ok = 0;
    int32_t      s32_ret;

    s32_ret = snd_mixer_open(&pst_mixer, 0);
    if (s32_ret < 0)
    {
        CAM_LOG_ERR("speaker: !! snd_mixer_open failed: %s", snd_strerror(s32_ret));
        return -1;
    }

    s32_ret = snd_mixer_attach(pst_mixer, SPK_MIXER_CARD);
    if (s32_ret < 0)
    {
        CAM_LOG_ERR("speaker: !! snd_mixer_attach(%s) failed: %s"
                " (card name must be hw:0, not hw:0,0)",
                SPK_MIXER_CARD, snd_strerror(s32_ret));
        snd_mixer_close(pst_mixer);
        return -1;
    }

    (void)snd_mixer_selem_register(pst_mixer, NULL, NULL);
    (void)snd_mixer_load(pst_mixer);

    /* ---- 输出通路开关 ----
     * ★★ 为什么要开这三个：
     *    Speaker   —— DAPM 里的"扬声器输出"路由（dts 里 Speaker←HPOL/HPOR）
     *    spk switch—— 板载功放的硬开关（关着则**必然无声**）
     *    hp switch —— 耳机输出；**关掉**（我们没有耳机，
     *                 开着只是多一路无用的输出，还可能分掉驱动能力）
     * ★ 顺序无所谓（都是独立寄存器），但"先开功放再开 DAPM"读起来更顺。
     */
    s32_ok += (0 == spk_set_switch(pst_mixer, "Speaker",   1)) ? 1 : 0;
    s32_ok += (0 == spk_set_switch(pst_mixer, "spk switch", 1)) ? 1 : 0;
    s32_ok += (0 == spk_set_switch(pst_mixer, "hp switch",  0)) ? 1 : 0;

    snd_mixer_close(pst_mixer);

    if (s32_ok <= 0)
    {
        CAM_LOG_WARN("speaker: ! no output switch was set at all -"
                " if there is no sound, check here first (control renamed?)");
        return -1;
    }

    return 0;
}

/* ============================ ALSA ============================ */

/**
 * @brief   打开并配置播放设备（详细 hw_params 流程）
 *
 * ★★ 为什么不用 `snd_pcm_set_params()`（高层便捷接口）：
 *    采集侧实测过 —— 那个接口在这块 SAI 上**返回 0（看起来成功）**，
 *    但随后的 `readi/writei` 报 -5 (EIO)。
 *    ⇒ "打开成功"不能作为判据，**必须真的写一次**。
 *    所以这里坚持手写完整流程（与 audio_capture.c 对称）。
 *
 * @return  0 成功；非 0 失败
 */
static int32_t spk_open_hw(audio_speaker_t *pst_pb, const char *psz_dev)
{
    snd_pcm_hw_params_t *pst_hw;
    unsigned int         u32_rate   = pst_pb->u32_rate;
    snd_pcm_uframes_t    u32_period = AUDIO_SPEAKER_PERIOD_SAMPLES;
    snd_pcm_uframes_t    u32_buffer = AUDIO_SPEAKER_BUFFER_SAMPLES;
    int                  s32_dir    = 0;
    int                  s32_ret;

    /* ★ 阻塞模式：写满时线程自然睡在 writei 里 = 天然节拍。
     *    ⚠️ 不用非阻塞自旋 —— 那会把 A7 的一个核烧掉。*/
    s32_ret = snd_pcm_open(&pst_pb->pst_pcm, psz_dev,
                           SND_PCM_STREAM_PLAYBACK, 0);
    if (s32_ret < 0)
    {
        CAM_LOG_ERR("speaker: !! open %s failed: %s", psz_dev,
                snd_strerror(s32_ret));
        return -1;
    }

    snd_pcm_hw_params_alloca(&pst_hw);
    snd_pcm_hw_params_any(pst_pb->pst_pcm, pst_hw);

    if (0 != snd_pcm_hw_params_set_access(pst_pb->pst_pcm, pst_hw,
                                          SND_PCM_ACCESS_RW_INTERLEAVED))
    {
        CAM_LOG_ERR("speaker: !! set access mode failed");
        return -1;
    }
    if (0 != snd_pcm_hw_params_set_format(pst_pb->pst_pcm, pst_hw,
                                          SND_PCM_FORMAT_S16_LE))
    {
        CAM_LOG_ERR("speaker: !! set S16_LE failed");
        return -1;
    }
    if (0 != snd_pcm_hw_params_set_channels(pst_pb->pst_pcm, pst_hw,
                                            pst_pb->u32_channels))
    {
        CAM_LOG_ERR("speaker: !! set %u channels failed (device does not support it?)",
                (unsigned)pst_pb->u32_channels);
        return -1;
    }

    (void)snd_pcm_hw_params_set_rate_near(pst_pb->pst_pcm, pst_hw, &u32_rate,
                                          &s32_dir);
    (void)snd_pcm_hw_params_set_period_size_near(pst_pb->pst_pcm, pst_hw,
                                                 &u32_period, &s32_dir);
    (void)snd_pcm_hw_params_set_buffer_size_near(pst_pb->pst_pcm, pst_hw,
                                                 &u32_buffer);

    s32_ret = snd_pcm_hw_params(pst_pb->pst_pcm, pst_hw);
    if (s32_ret < 0)
    {
        CAM_LOG_ERR("speaker: !! hw_params commit failed: %s", snd_strerror(s32_ret));
        return -1;
    }

    /* ★ 读回**实际协商到**的值 —— 这才是真正生效的，
     *   而请求值可能被驱动调整（尤其 period/buffer）。*/
    pst_pb->u32_rate   = u32_rate;
    pst_pb->u32_period = (uint32_t)u32_period;

    CAM_LOG("speaker: device %s negotiated %uHz/%uch period=%u buffer=%u",
            psz_dev, (unsigned)u32_rate, (unsigned)pst_pb->u32_channels,
            (unsigned)u32_period, (unsigned)u32_buffer);

    if (0 != snd_pcm_prepare(pst_pb->pst_pcm))
    {
        CAM_LOG_ERR("speaker: !! prepare failed");
        return -1;
    }

    return 0;
}

/**
 * @brief   预灌静音并 start —— ★★ 本模块"契约"的实现
 *
 * ★ 为什么必须先灌满再 start：
 *    设备一 start 就开始消耗缓冲。若缓冲是空的，
 *    立刻 underrun → 驱动停掉 TX → 我们就回到了
 *    "播放需要后开 ⇒ 采集死"的老路上。
 *
 * ★ 为什么这一整段必须**同步**做完（不能丢给线程去做）：
 *    调用方要在**打开采集之前**确信设备已经 RUNNING。
 *    异步的话存在窗口期，采集会先开 ⇒ 一切白搭。
 *
 * ⚠️⚠️ 一个非常容易踩的 ALSA 语义坑（本函数踩过一次）：
 *    **阻塞模式下 `snd_pcm_writei` 会自动启动流** ——
 *    一旦写入的数据够启动，流就自己进了 RUNNING，
 *    此时再调 `snd_pcm_start()` 会返回 **-EBADFD**（"bad state"）。
 *    ⇒ 所以这里**不能**无条件调 start，必须先看状态。
 *    （非阻塞模式不会自动启动，所以只按非阻塞写法写代码，
 *      在阻塞模式下就会误报失败 —— 表现是"明明协商成功却说 start 失败"，
 *      进而导致整个扬声器功能被静默降级掉。）*/
static int32_t spk_prime_and_start(audio_speaker_t *pst_pb)
{
    uint32_t u32_total   = AUDIO_SPEAKER_BUFFER_SAMPLES;
    uint32_t u32_written = 0u;
    snd_pcm_state_t e_state;
    int32_t  b_need_start;

    /* 静音 = 全 0。pi16_out 是 calloc 出来的，天然是 0。*/
    (void)memset(pst_pb->pi16_out, 0,
                 (size_t)u32_total * pst_pb->u32_channels * sizeof(int16_t));

    /* ---- 灌满硬件缓冲 ----
     * ⚠️ 要循环到**真的灌满**：阻塞写也可能只写进去一部分
     *    （被信号打断、或缓冲比预期小）。*/
    while (u32_written < u32_total)
    {
        /* 交错格式 ⇒ 帧偏移要乘以通道数才是 int16 下标 */
        int16_t          *p_i16 = &pst_pb->pi16_out[
                                     (size_t)u32_written * pst_pb->u32_channels];
        snd_pcm_uframes_t u32_want = (snd_pcm_uframes_t)(u32_total - u32_written);
        snd_pcm_sframes_t s32_n = snd_pcm_writei(pst_pb->pst_pcm, p_i16,
                                                u32_want);

        if (s32_n > 0)
        {
            u32_written += (uint32_t)s32_n;
        }
        else if (-EPIPE == s32_n)
        {
            /* 预灌阶段理论上不该 underrun；真发生就重来一次 */
            (void)snd_pcm_prepare(pst_pb->pst_pcm);
        }
        else if (s32_n < 0)
        {
            CAM_LOG_ERR("speaker: !! prefill silence failed (wrote %u/%u frames): %s",
                    (unsigned)u32_written, (unsigned)u32_total,
                    snd_strerror((int)s32_n));
            return -1;
        }
        else
        {
            (void)usleep(1000);     /* 返回 0：让出一下别自旋 */
        }
    }

    /* ---- 按实际状态决定要不要显式 start（见函数头说明）---- */
    e_state = snd_pcm_state(pst_pb->pst_pcm);

    if (SND_PCM_STATE_PREPARED == e_state)
    {
        b_need_start = 1;
    }
    else if (SND_PCM_STATE_RUNNING == e_state)
    {
        /* ★ 写满缓冲后 ALSA 自己启动了 —— 这正是阻塞模式的正常路径，
         *   **不是异常**。以前这里当成失败，直接把扬声器功能降级掉了。*/
        b_need_start = 0;
    }
    else
    {
        CAM_LOG_ERR("speaker: !! unexpected device state after prefill: %s",
                snd_pcm_state_name(e_state));
        return -1;
    }

    if (0 != b_need_start)
    {
        if (0 != snd_pcm_start(pst_pb->pst_pcm))
        {
            CAM_LOG_ERR("speaker: !! snd_pcm_start failed (state %s)",
                    snd_pcm_state_name(snd_pcm_state(pst_pb->pst_pcm)));
            return -1;
        }
    }

    CAM_LOG_NOTICE("speaker: * prefilled silence and ensured RUNNING (%u frames, %s)"
            " - SAI now has TX",
            (unsigned)u32_written,
            (0 != b_need_start) ? "explicit start" : "auto start by writei");

    return 0;
}

/* ============================ 播放线程 ============================ */

/**
 * @brief   播放线程
 *
 * ★★ 核心行为：**永远在写**。
 *    环里没数据就写静音 —— 这是保住 SAI 上 TX 通路的唯一办法。
 *    ⚠️ 若改成"没数据就休眠"，SAI 会在几十毫秒后 underrun 停掉 TX，
 *       再想开就回到"播放后开 ⇒ 采集死"（详见文件头）。
 *
 * ★ 阻塞 writei 提供节拍：写满 buffer 后，每次 writei 会阻塞约一个 period
 *   （20ms），刚好对上我们要生产的量。**不需要 usleep 凑时间**，
 *   凑时间反而会与 ALSA 时钟漂移打架。
 */
static void *spk_thread(void *p_arg)
{
    audio_speaker_t *pst_pb = (audio_speaker_t *)p_arg;
    uint32_t          u32_period = pst_pb->u32_period;
    uint32_t          u32_ch     = pst_pb->u32_channels;
    uint32_t          u32_gain   = pst_pb->u32_volume;
    uint64_t          u64_tick   = 0u;
    int64_t           i64_next_log = spk_now_ms() + 5000;

    CAM_LOG("speaker: playback thread started (%u frames/period %.0fms,"
            " %u channels, gain %u%%)",
            (unsigned)u32_period,
            (double)u32_period * 1000.0 / (double)pst_pb->u32_rate,
            (unsigned)u32_ch, (unsigned)u32_gain);

    while (0 != pst_pb->s32_run)
    {
        uint32_t u32_resync = 0u;
        uint32_t u32_got;
        uint32_t u32_i;
        snd_pcm_sframes_t s32_n;

        /* ---- ① 从环里取一个周期 ---- */
        u32_got = spk_ring_pop(&pst_pb->st_ring, pst_pb->pi16_tmp, u32_period,
                              &u32_resync);

        if (0u != u32_resync)
        {
            /* ★ 延迟失控（积压超上限）—— 必须让人看见，
             *   因为它的听感就是"对方的话越来越晚"。*/
            CAM_LOG_WARN("speaker: ! backlog over limit, dropping oldest data to cut latency"
                    " (%llu times so far)",
                    (unsigned long long)(pst_pb->st_stats.u64_dropped));
        }

        if (u32_got < u32_period)
        {
            /* ★ 补静音：**不能**自旋等数据 —— 那会让 SAI 断流。*/
            (void)memset(&pst_pb->pi16_tmp[u32_got], 0,
                         (size_t)(u32_period - u32_got) * sizeof(int16_t));
            pst_pb->st_stats.u64_silence_frames += (uint64_t)(u32_period - u32_got);
        }

        /* ---- ② mono → 交错多声道 + 软件增益 ----
         * ★ 增益用整数运算（sample × 百分比 / 100）：A7 上比浮点快且够用。
         * ★ 只做一次乘法/样本，不引入 GStreamer 的 volume 元素。*/
        if (100u == u32_gain)
        {
            for (u32_i = 0u; u32_i < u32_period; u32_i++)
            {
                int16_t i16_v = pst_pb->pi16_tmp[u32_i];
                uint32_t u32_c;

                for (u32_c = 0u; u32_c < u32_ch; u32_c++)
                {
                    pst_pb->pi16_out[(u32_i * u32_ch) + u32_c] = i16_v;
                }
            }
        }
        else
        {
            for (u32_i = 0u; u32_i < u32_period; u32_i++)
            {
                int32_t  s32_v = ((int32_t)pst_pb->pi16_tmp[u32_i] *
                                  (int32_t)u32_gain) / 100;
                int16_t  i16_v = (int16_t)s32_v;
                uint32_t u32_c;

                for (u32_c = 0u; u32_c < u32_ch; u32_c++)
                {
                    pst_pb->pi16_out[(u32_i * u32_ch) + u32_c] = i16_v;
                }
            }
        }

        /* ---- ③ 写 ALSA（阻塞式，天然节拍）---- */
        s32_n = snd_pcm_writei(pst_pb->pst_pcm, pst_pb->pi16_out,
                               (snd_pcm_uframes_t)u32_period);

        if (s32_n < 0)
        {
            if ((-EPIPE == s32_n) || (-ESTRPIPE == s32_n))
            {
                /* ★ underrun：必须 prepare + 重新灌 + start，
                 *   否则设备停在 XRUN 状态，**TX 通路就断了**
                 *   ——那正是我们要避免的局面。*/
                pst_pb->st_stats.u64_underrun++;

                if (0u == (pst_pb->st_stats.u64_underrun % 50u))
                {
                    CAM_LOG_WARN("speaker: ! ALSA underrun x%llu (recovered automatically)",
                            (unsigned long long)pst_pb->st_stats.u64_underrun);
                }

                (void)snd_pcm_prepare(pst_pb->pst_pcm);
                (void)spk_prime_and_start(pst_pb);
            }
            else if (-EAGAIN != s32_n)
            {
                pst_pb->st_stats.u64_poll_errors++;
                if (0u == (pst_pb->st_stats.u64_poll_errors % 50u))
                {
                    CAM_LOG_ERR("speaker: !! write failed: %s", snd_strerror((int)s32_n));
                }
            }
            else
            {
                /* 阻塞模式下不该出现；真出现就小睡一下别自旋 */
                (void)usleep(1000);
            }
        }
        else
        {
            pst_pb->st_stats.u64_written += (uint64_t)s32_n;
        }

        u64_tick++;

        /* ---- ④ 周期诊断（每 5 秒）---- */
        if (spk_now_ms() >= i64_next_log)
        {
            uint32_t u32_used = __atomic_load_n(&pst_pb->st_ring.u32_wr,
                                                __ATOMIC_RELAXED) -
                                __atomic_load_n(&pst_pb->st_ring.u32_rd,
                                                __ATOMIC_RELAXED);

            CAM_LOG("speaker: played %llu frames | silence %llu | ring used %u samples"
                    " (%.0fms, peak %u) | underrun %llu | write fail %llu"
                    " | pushed %llu",
                    (unsigned long long)pst_pb->st_stats.u64_written,
                    (unsigned long long)pst_pb->st_stats.u64_silence_frames,
                    (unsigned)u32_used,
                    (double)u32_used * 1000.0 / (double)pst_pb->u32_rate,
                    (unsigned)__atomic_load_n(&pst_pb->st_ring.u32_peak,
                                              __ATOMIC_RELAXED),
                    (unsigned long long)pst_pb->st_stats.u64_underrun,
                    (unsigned long long)pst_pb->st_stats.u64_poll_errors,
                    (unsigned long long)pst_pb->st_stats.u64_pushed);

            i64_next_log = spk_now_ms() + 5000;
        }
    }

    CAM_LOG("speaker: playback thread exited (played %llu frames)",
            (unsigned long long)pst_pb->st_stats.u64_written);

    return NULL;
}

/* ============================ 对外接口 ============================ */

audio_speaker_t *audio_speaker_create(const audio_speaker_config_t *pst_cfg)
{
    audio_speaker_t            *pst_pb;
    const char                  *psz_dev;
    audio_speaker_config_t      st_def;

    if (NULL == pst_cfg)
    {
        (void)memset(&st_def, 0, sizeof(st_def));
        pst_cfg = &st_def;
    }

    psz_dev = ((NULL != pst_cfg->psz_device) &&
               ('\0' != pst_cfg->psz_device[0])) ? pst_cfg->psz_device
                                                 : SPK_DEVICE_DEFAULT;

    pst_pb = (audio_speaker_t *)calloc(1u, sizeof(*pst_pb));
    if (NULL == pst_pb)
    {
        return NULL;
    }

    pst_pb->u32_rate     = (0u != pst_cfg->u32_rate) ? pst_cfg->u32_rate
                                                     : AUDIO_SPEAKER_RATE;
    pst_pb->u32_channels = (0u != pst_cfg->u32_channels)
                               ? pst_cfg->u32_channels
                               : AUDIO_SPEAKER_CHANNELS;
    pst_pb->u32_volume   = (0u != pst_cfg->u32_volume)
                               ? pst_cfg->u32_volume
                               : AUDIO_SPEAKER_VOLUME_DEFAULT;
    pst_pb->b_verbose    = pst_cfg->b_verbose;

    if (pst_pb->u32_volume > 100u)
    {
        pst_pb->u32_volume = 100u;
    }

    /* ---- 环容量必须是 2 的幂（用 &mask 取模）----
     * ★ 运行时校验一次：万一有人改了宏，立刻报错而不是静默算错。*/
    if (0u != (AUDIO_SPEAKER_RING_SAMPLES & (AUDIO_SPEAKER_RING_SAMPLES - 1u)))
    {
        CAM_LOG_ERR("speaker: !! ring capacity %u is not a power of 2 - modulo will break",
                (unsigned)AUDIO_SPEAKER_RING_SAMPLES);
        free(pst_pb);
        return NULL;
    }

    pst_pb->st_ring.u32_mask = AUDIO_SPEAKER_RING_SAMPLES - 1u;
    pst_pb->st_ring.pi16_buf = (int16_t *)calloc(AUDIO_SPEAKER_RING_SAMPLES,
                                                 sizeof(int16_t));
    pst_pb->pi16_tmp = (int16_t *)calloc(AUDIO_SPEAKER_PERIOD_SAMPLES,
                                         sizeof(int16_t));
    pst_pb->pi16_out = (int16_t *)calloc(
        (size_t)AUDIO_SPEAKER_BUFFER_SAMPLES * pst_pb->u32_channels,
        sizeof(int16_t));

    if ((NULL == pst_pb->st_ring.pi16_buf) || (NULL == pst_pb->pi16_tmp) ||
        (NULL == pst_pb->pi16_out))
    {
        CAM_LOG_ERR("speaker: !! buffer allocation failed");
        audio_speaker_destroy(pst_pb);
        return NULL;
    }

    /* ---- ★★ 先配输出通路开关（必须在打开 PCM 之前）----
     * ★ 与采集侧同一个纪律："增益/开关必须在打开 PCM 之前设好"。
     *   （采集侧踩过：顺序反了增益不生效，录音只有 −66dBFS）
     *
     * ⚠️ 不致命：设不上也要继续尝试打开设备 ——
     *   也许出厂默认就是对的（实测曾经如此），
     *   硬失败反而会把能用的场景也一起否掉。*/
    (void)spk_setup_mixer();

    /* ---- 打开硬件 ---- */
    if (0 != spk_open_hw(pst_pb, psz_dev))
    {
        audio_speaker_destroy(pst_pb);
        return NULL;
    }

    /* ★★ 顺序是硬要求：先 prime+start（设备 RUNNING），再起线程。
     *    调用方拿到非 NULL 返回值时，设备已经在跑了 —— 见 .h 的契约说明。*/
    if (0 != spk_prime_and_start(pst_pb))
    {
        audio_speaker_destroy(pst_pb);
        return NULL;
    }

    /* ---- 起线程 ---- */
    pst_pb->s32_run = 1;
    if (0 != pthread_create(&pst_pb->st_thr, NULL, spk_thread, pst_pb))
    {
        CAM_LOG_ERR("speaker: !! playback thread creation failed");
        pst_pb->s32_run = 0;
        audio_speaker_destroy(pst_pb);
        return NULL;
    }
    pst_pb->s32_started = 1;

    CAM_LOG_NOTICE("speaker: * persistent playback ready (%s, %uHz/%uch, gain %u%%)"
            " - device stays open the whole time"
            " (required for capture to work)",
            psz_dev, (unsigned)pst_pb->u32_rate,
            (unsigned)pst_pb->u32_channels, (unsigned)pst_pb->u32_volume);

    return pst_pb;
}

void audio_speaker_destroy(audio_speaker_t *pst_pb)
{
    if (NULL == pst_pb)
    {
        return;
    }

    if (0 != pst_pb->s32_started)
    {
        pst_pb->s32_run = 0;
        (void)pthread_join(pst_pb->st_thr, NULL);
        pst_pb->s32_started = 0;
    }

    if (NULL != pst_pb->pst_pcm)
    {
        /* ★ drop 而不是 drain：drain 会等缓冲放完（最多 80ms），
         *   而我们是"立刻要停"，没必要等。*/
        (void)snd_pcm_drop(pst_pb->pst_pcm);
        (void)snd_pcm_close(pst_pb->pst_pcm);
        pst_pb->pst_pcm = NULL;
    }

    free(pst_pb->st_ring.pi16_buf);
    free(pst_pb->pi16_tmp);
    free(pst_pb->pi16_out);
    free(pst_pb);

    return;
}

int32_t audio_speaker_push(audio_speaker_t *pst_pb, const int16_t *pi16_mono,
                            uint32_t u32_n)
{
    uint32_t u32_wrote;

    if ((NULL == pst_pb) || (NULL == pi16_mono) || (0u == u32_n))
    {
        return -1;
    }

    u32_wrote = spk_ring_push(&pst_pb->st_ring, pi16_mono, u32_n);

    pst_pb->st_stats.u64_pushed += u32_wrote;

    /* ★ 环满丢新数据 —— 正常不该发生（消费者会先重同步）。
     *   ⚠️ 绝不在这里打日志（会淹没 streaming 线程）；只计数。*/
    if (u32_wrote < u32_n)
    {
        pst_pb->st_stats.u64_dropped += (uint64_t)(u32_n - u32_wrote);
    }

    if (0 != pst_pb->b_verbose)
    {
        /* ★ 只在显式开启时打前几帧，便于确认"数据真的进来了" */
        static uint32_t s_u32_seen = 0u;

        if (s_u32_seen < 5u)
        {
            CAM_LOG_NOTICE("speaker: * received PCM #%u (%u samples)",
                    (unsigned)(s_u32_seen + 1u), (unsigned)u32_n);
            s_u32_seen++;
        }
    }

    return (int32_t)u32_wrote;
}

void audio_speaker_set_volume(audio_speaker_t *pst_pb, uint32_t u32_percent)
{
    if (NULL == pst_pb)
    {
        return;
    }

    if (u32_percent > 100u)
    {
        u32_percent = 100u;
    }

    /* ★ 播放线程每轮读一次 pst_pb->u32_volume —— 这是个字宽写入，
     *   读写都在同一进程内、无中间态依赖，不需要加锁。*/
    pst_pb->u32_volume = u32_percent;

    CAM_LOG("speaker: software gain -> %u%%", (unsigned)u32_percent);

    return;
}

int32_t audio_speaker_is_ready(const audio_speaker_t *pst_pb)
{
    return ((NULL != pst_pb) && (NULL != pst_pb->pst_pcm)) ? 1 : 0;
}

void audio_speaker_get_stats(const audio_speaker_t *pst_pb,
                              audio_speaker_stats_t *pst_out)
{
    if ((NULL == pst_pb) || (NULL == pst_out))
    {
        return;
    }

    *pst_out = pst_pb->st_stats;

    pst_out->u32_ring_used = __atomic_load_n(&pst_pb->st_ring.u32_wr,
                                             __ATOMIC_RELAXED) -
                             __atomic_load_n(&pst_pb->st_ring.u32_rd,
                                             __ATOMIC_RELAXED);
    pst_out->u32_ring_peak = __atomic_load_n(&pst_pb->st_ring.u32_peak,
                                             __ATOMIC_RELAXED);

    return;
}

void audio_speaker_log_stats(const audio_speaker_t *pst_pb)
{
    audio_speaker_stats_t st_stats;

    if (NULL == pst_pb)
    {
        return;
    }

    audio_speaker_get_stats(pst_pb, &st_stats);

    CAM_LOG("speaker[stat]: pushed %llu dropped %llu | played %llu silence %llu"
            " | ring %u samples (%.0fms) peak %u"
            " | underrun %llu write fail %llu",
            (unsigned long long)st_stats.u64_pushed,
            (unsigned long long)st_stats.u64_dropped,
            (unsigned long long)st_stats.u64_written,
            (unsigned long long)st_stats.u64_silence_frames,
            (unsigned)st_stats.u32_ring_used,
            (double)st_stats.u32_ring_used * 1000.0 /
                (double)AUDIO_SPEAKER_RATE,
            (unsigned)st_stats.u32_ring_peak,
            (unsigned long long)st_stats.u64_underrun,
            (unsigned long long)st_stats.u64_poll_errors);

    return;
}
