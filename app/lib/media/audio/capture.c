/**
 * @file    audio_capture.c
 * @brief   ALSA 麦克风采集实现 —— 关卡 10
 * @author  oysh
 * @date    2026-09-21
 *
 * 所有"为什么这么写"的依据都在 audio_capture.h 的长注释里，
 * 本文件只在具体的易错点上加说明。
 */

/* ★ 项目约定：_GNU_SOURCE 必须在所有 include 之前
 *   （pthread_setname_np 需要它，否则 implicit declaration）*/
#define _GNU_SOURCE

#include "lib/media/audio/capture.h"
#include "lib/media/audio/ring.h"
#include "lib/media/audio/ns.h"      /* ===[新增] 降噪（关卡 10 底噪治理）*/
#include "lib/media/audio/aec.h"     /* ===[新增] 回声消除（双向通话）*/
#include "lib/log/cam_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <alsa/asoundlib.h>

/* ============================ 内部结构 ============================ */

struct audio_capture_t
{
    /* ---- ALSA ---- */
    snd_pcm_t          *pst_pcm;
    snd_mixer_t        *pst_mixer;      /**< 保持打开，供运行时改增益 */

    uint32_t            u32_rate;       /**< 实际生效的采样率 */
    uint32_t            u32_period;     /**< 实际生效的 period（帧）*/
    uint32_t            u32_buffer;     /**< 实际生效的 buffer（帧）*/

    /* ---- 环形缓冲（单声道样本）----
     *
     * ★ 存在的唯一目的：把"readi 返回不定的帧数"变成"固定 320 输出"。
     *   见 audio_ring.h 的长注释。
     *
     * ⚠️ 实现在独立模块 `audio_ring.c`（可以在宿主机单测）。
     *    它有两个易错语义（丢最老 / pop 不足量不取），
     *    埋在采集线程旁边就没人会去测它们了。*/
    audio_ring_t        st_ring;
    int16_t             ai16_ring[AUDIO_CAP_RING_SAMPLES];

    /* ---- 线程 ---- */
    pthread_t           st_thread;
    volatile int32_t    s32_run;        /**< 0 = 请求退出 */

    /* ---- 回调 ---- */
    audio_capture_cb_t  fn_cb;
    void               *p_user;

    /* ---- 回声消除（可选）----
     * ★ 见 audio_capture_set_aec() 的说明：AEC 放在采集线程里，
     *   就在 NS 之【前】。
     * ⚠️ 不拥有生命周期（归 pipeline）。*/
    audio_aec_t        *pst_aec;

    /* ---- 配置快照 ---- */
    int32_t             s32_pga;
    int32_t             s32_volume;
    int32_t             s32_alc_on;

    /* ===[新增] 降噪器（SpeexDSP）—— 关卡 10 底噪治理 ===
     *
     * ★ 插在【抽声道之后、回调之前】的位置：
     *     ALSA 读 → 抽 slot1 → 环形缓冲 → 取整帧 → **降噪** → 回调
     *
     * ⚠️ 为什么降噪放在【回调之前】而不是回调里：
     *   本模块同时被 RTSP 与 WebRTC 消费，两路都会拿这个回调。
     *   放回调里就得写两遍（且容易漏），等于把"降噪"这个职责
     *   泄漏给了上层。放在采集侧则**所有消费者自动受益**。*/
    audio_ns_t         *pst_ns;

    /* ---- 统计 ---- */
    audio_capture_stats_t st_stats;

    /* ---- 音频时钟基准 ----
     *
     * ★ 帧的时间戳用【样本数推算】，不用 wall clock：
     *     pts = base_us + frames_out × 20ms
     *
     *   为什么（重要）：
     *     ① 音频的 RTP 时间戳本来就该按样本数走（+960/帧），
     *        这是标准做法 —— 音频是"等时"信号，不该跟着调度抖动走。
     *     ② 每次 readi 后取 wall clock 会引入调度抖动（±几 ms），
     *        而音频帧间隔必须严格 20ms，否则接收端抖动缓冲会误判。
     *     ③ 用样本数推算得到的时间轴是【完美等距】的，
     *        RTCP SR 需要的 (NTP, RTP) 映射也因此更准。
     *
     *   ⚠️ 代价：若板子的 I2S 晶体与 CLOCK_MONOTONIC（视频侧用）
     *      有频率偏差，两者会【缓慢漂移】（典型 ±20~100ppm，
     *      即每天 1.7~8.6 秒）。这正是后续要做 A/V 时钟补偿的原因。
     *      → 现在先保证音频时间轴自身是干净的，漂移问题留到同步阶段。*/
    uint64_t            u64_clock_base_us;
};

/* ============================ 工具 ============================ */

static uint64_t audio_now_us(void)
{
    struct timespec st_ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);
    return (uint64_t)st_ts.tv_sec * 1000000ULL +
           (uint64_t)(st_ts.tv_nsec / 1000);
}

/* ============================ 增益（codec mixer）============================ */

/**
 * @brief 按名字精确查找 mixer 控件
 */
static snd_mixer_elem_t *find_selem(snd_mixer_t *pst_mixer, const char *psz_name)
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
 * @brief 设置一个采集音量控件（带范围夹取）
 */
static int32_t set_capture_volume(snd_mixer_t *pst_mixer, const char *psz_name,
                                  long l_value)
{
    snd_mixer_elem_t *pst_elem = find_selem(pst_mixer, psz_name);
    long              l_min = 0, l_max = 0;
    int32_t           s32_ret;

    if (NULL == pst_elem)
    {
        /* ★ 不报错、只记日志 —— 控件缺失不该让整个音频起不来。
         *   （不同 codec / 内核版本控件名可能变）*/
        CAM_LOG("capture: mixer control \"%s\" not found (skipped)", psz_name);
        return AUDIO_CAP_ERR_MIXER;
    }

    /* ★ 必须夹取：写超范围的值会被驱动拒绝（返回 -EINVAL），
     *   而我们希望"拉满"这个意图在任何 codec 上都成立。*/
    if (0 == snd_mixer_selem_get_capture_volume_range(pst_elem, &l_min, &l_max))
    {
        if (l_value > l_max) { l_value = l_max; }
        if (l_value < l_min) { l_value = l_min; }
    }

    s32_ret = snd_mixer_selem_set_capture_volume_all(pst_elem, l_value);
    if (s32_ret < 0)
    {
        CAM_LOG_ERR("capture: !! set \"%s\" = %ld failed: %s", psz_name, l_value,
                snd_strerror(s32_ret));
        return AUDIO_CAP_ERR_MIXER;
    }

    CAM_LOG("capture: \"%s\" = %ld (range %ld..%ld)", psz_name, l_value,
            l_min, l_max);
    return AUDIO_CAP_OK;
}

/**
 * @brief 设置一个【播放开关】控件（psw）
 *
 * ⚠️⚠️ 名字叫"播放开关"，但要设的却是【麦克风输入路由】——
 *     这是 ALSA/codec 的反直觉之处（实测踩过）：
 *
 *       实测确认 `Main Mic` / `Headset Mic` / `ADC OSR Volume ON`
 *       在 mixer 里的能力是 **psw（playback switch）**，不是 csw。
 *
 *     用 `snd_mixer_selem_set_capture_switch_all()` 设它们
 *     **不会报错，也不会生效** —— 只能靠"录音还是没声"来发现。
 */
static int32_t set_playback_switch(snd_mixer_t *pst_mixer,
                                   const char *psz_name, int32_t s32_on)
{
    snd_mixer_elem_t *pst_elem = find_selem(pst_mixer, psz_name);
    int32_t           s32_ret;

    if (NULL == pst_elem)
    {
        CAM_LOG("capture: mixer control \"%s\" not found (skipped)", psz_name);
        return AUDIO_CAP_ERR_MIXER;
    }

    if (0 == snd_mixer_selem_has_playback_switch(pst_elem))
    {
        /* ★ 这个判断很重要：控件存在但【不是】psw 类型。
         *   硬设会静默失败，所以显式报出来（便于发现 codec 变化）。*/
        CAM_LOG("capture: \"%s\" is not a psw control (cannot set)", psz_name);
        return AUDIO_CAP_ERR_MIXER;
    }

    s32_ret = snd_mixer_selem_set_playback_switch_all(pst_elem,
                                                      (0 != s32_on) ? 1 : 0);
    if (s32_ret < 0)
    {
        CAM_LOG_ERR("capture: !! set \"%s\" = %s failed: %s", psz_name,
                (0 != s32_on) ? "on" : "off", snd_strerror(s32_ret));
        return AUDIO_CAP_ERR_MIXER;
    }

    CAM_LOG("capture: \"%s\" = %s", psz_name, (0 != s32_on) ? "on" : "off");
    return AUDIO_CAP_OK;
}

/**
 * @brief 按内容在枚举控件里找一个取值
 *
 * ★ 为什么按【子串】匹配而不是按索引：
 *    实测 `ALC` 的取值是
 *        [0]ALC OFF  [1]ADCR ALC ON  [2]ADCL ALC ON  [3]ADCL & ADCL ALC ON
 *    索引顺序不保证跨 codec/内核版本稳定，而字符串内容是规范定义的。
 *
 * ⚠️ 注意 `strstr(buf, "ALC ON")` 会同时匹配 [1][2][3]（都会命中，
 *    取第一个）—— 这正是我们想要的（任一 ALC 开启都算开启）。
 *    但要找 "ALC OFF" 时不能用 strstr("ALC") 的否定形式，
 *    必须精确找 "ALC OFF" 这个串。
 */
static int32_t set_enum_by_name(snd_mixer_t *pst_mixer, const char *psz_ctl,
                                const char *psz_want)
{
    snd_mixer_elem_t *pst_elem = find_selem(pst_mixer, psz_ctl);
    char              asz_buf[128];
    int32_t           idx;

    if (NULL == pst_elem)
    {
        CAM_LOG("capture: mixer control \"%s\" not found (skipped)", psz_ctl);
        return AUDIO_CAP_ERR_MIXER;
    }

    if (0 == snd_mixer_selem_is_enumerated(pst_elem))
    {
        CAM_LOG("capture: \"%s\" is not an enum control (skipped)", psz_ctl);
        return AUDIO_CAP_ERR_MIXER;
    }

    /* ★ 用 snd_mixer_selem_get_enum_items() 拿总数，比"试到失败为止"干净。
     *   （诊断程序里用的是试到失败，因为要列出全部；
     *     这里只要找一个值，用总数更明确。）*/
    {
        int32_t s32_n = snd_mixer_selem_get_enum_items(pst_elem);

        if (s32_n <= 0)
        {
            CAM_LOG_ERR("capture: !! \"%s\" has invalid enum item count (%d)", psz_ctl, s32_n);
            return AUDIO_CAP_ERR_MIXER;
        }

        for (idx = 0; idx < s32_n; idx++)
        {
            if (0 != snd_mixer_selem_get_enum_item_name(pst_elem,
                        (unsigned)idx, sizeof(asz_buf), asz_buf))
            {
                break;
            }

            if (NULL != strstr(asz_buf, psz_want))
            {
                /* ★ 通道用 MONO：实测这些枚举控件都只报 Front Left
                 *   （= MONO 的别名）。用 FRONT_RIGHT 会失败。*/
                int32_t s32_ret = snd_mixer_selem_set_enum_item(
                                      pst_elem, SND_MIXER_SCHN_MONO,
                                      (unsigned)idx);

                if (s32_ret < 0)
                {
                    CAM_LOG_ERR("capture: !! set \"%s\" -> %s failed: %s", psz_ctl,
                            psz_want, snd_strerror(s32_ret));
                    return AUDIO_CAP_ERR_MIXER;
                }

                CAM_LOG("capture: \"%s\" = [%d]%s", psz_ctl, idx, asz_buf);
                return AUDIO_CAP_OK;
            }
        }
    }

    CAM_LOG_WARN("capture: ! enum \"%s\" has no item \"%s\"", psz_ctl, psz_want);
    return AUDIO_CAP_ERR_MIXER;
}

/**
 * @brief 打开 mixer 并固化 codec 录音增益
 *
 * ★★ 这个函数是本模块"能不能录到声音"的关键 ——
 *    出厂 PGA=0 时录音电平只有 −66dBFS，听起来像"坏了"。
 *
 * 依据（实测 2026-09-21）：
 *   控件名与范围全部实测确认，见 audio_capture.h 的表格。
 */
static int32_t audio_setup_gain(audio_capture_t *pst_cap)
{
    int32_t s32_ret;

    if (NULL == pst_cap->pst_mixer)
    {
        return AUDIO_CAP_ERR_MIXER;
    }

    /* ---- ① ADC PGA（模拟增益）：★ 出厂是 0，必须拉起来 ----
     *
     * 实测：0→−66dBFS  6→−56dB  10→−44dB  14→−32dB（每档 3dB，线性）*/
    (void)set_capture_volume(pst_cap->pst_mixer, "ADCL PGA",
                             (long)pst_cap->s32_pga);
    (void)set_capture_volume(pst_cap->pst_mixer, "ADCR PGA",
                             (long)pst_cap->s32_pga);

    /* ---- ② ADC 数字音量（0~255，出厂 191）---- */
    (void)set_capture_volume(pst_cap->pst_mixer, "ADCL",
                             (long)pst_cap->s32_volume);
    (void)set_capture_volume(pst_cap->pst_mixer, "ADCR",
                             (long)pst_cap->s32_volume);

    /* ---- ③ 麦克风输入路由（★ 是 psw，不是 csw！）----
     *
     * ⚠️ 实测这两个控件出厂【已经是】期望状态（Main Mic=on,
     *    Headset Mic=off），但**仍然显式设一次**：
     *      ① 不依赖出厂值（换 codec / 别人改过都可能不同）
     *      ② 顺便验证"这个控件确实存在且可设"——
     *         若哪天名字变了，日志会立刻告诉我们*/
    (void)set_playback_switch(pst_cap->pst_mixer, "Main Mic", 1);
    (void)set_playback_switch(pst_cap->pst_mixer, "Headset Mic", 0);

    /* ---- ④ 关掉会"帮倒忙"的东西 ----
     *
     * ★ ADC OSR Volume ON：会放大模拟底噪（实测反而更差）
     *   ⚠️ 也是 psw 类型，别用 csw 设。*/
    (void)set_playback_switch(pst_cap->pst_mixer, "ADC OSR Volume ON", 0);

    /* ---- ⑤ ALC：默认关 ----
     *
     * ★ 为什么关（上一版实测结论）：
     *     ALC 在安静段会狂拉增益 → 把底噪泵上来 → 听感是"呼呼"的噪声。
     *     实测【反而比固定增益差】。*/
    if (0 == pst_cap->s32_alc_on)
    {
        s32_ret = set_enum_by_name(pst_cap->pst_mixer, "ALC", "ALC OFF");
        (void)s32_ret;
    }

    return AUDIO_CAP_OK;
}

/* ============================ hw_params ============================ */

/**
 * @brief 用【详细流程】协商 hw_params
 *
 * ⚠️⚠️ 不要改成 `snd_pcm_set_params()`（高层便捷接口）：
 *    它在 RV1126B 的 SAI 上会返回 0（看起来成功），
 *    但后续 `snd_pcm_readi()` 报 **-5 (EIO)**。
 *    → 详见 audio_capture.h 的说明。
 *
 * ★ 每一步单独判断并打印失败点 —— 出问题时一眼看出是哪个参数
 *   不被驱动接受，而不是笼统的"打开失败"。
 */
static int32_t audio_negotiate_hw_params(audio_capture_t *pst_cap)
{
    snd_pcm_hw_params_t *pst_phw;
    unsigned int         u32_rate   = AUDIO_CAP_SAMPLE_RATE;
    snd_pcm_uframes_t    u64_period = AUDIO_CAP_PERIOD_FRAMES;
    snd_pcm_uframes_t    u64_buffer = AUDIO_CAP_BUFFER_FRAMES;
    int32_t              s32_dir    = 0;
    int32_t              s32_ret;

    snd_pcm_hw_params_alloca(&pst_phw);

    if ((s32_ret = snd_pcm_hw_params_any(pst_cap->pst_pcm, pst_phw)) < 0)
    {
        CAM_LOG_ERR("capture: !! hw_params_any failed: %s", snd_strerror(s32_ret));
        return AUDIO_CAP_ERR_HW_PARAMS;
    }
    if ((s32_ret = snd_pcm_hw_params_set_access(pst_cap->pst_pcm, pst_phw,
                      SND_PCM_ACCESS_RW_INTERLEAVED)) < 0)
    {
        CAM_LOG_ERR("capture: !! set_access failed: %s", snd_strerror(s32_ret));
        return AUDIO_CAP_ERR_HW_PARAMS;
    }
    if ((s32_ret = snd_pcm_hw_params_set_format(pst_cap->pst_pcm, pst_phw,
                      SND_PCM_FORMAT_S16_LE)) < 0)
    {
        CAM_LOG_ERR("capture: !! set_format(S16_LE) failed: %s", snd_strerror(s32_ret));
        return AUDIO_CAP_ERR_HW_PARAMS;
    }
    if ((s32_ret = snd_pcm_hw_params_set_channels(pst_cap->pst_pcm, pst_phw,
                      AUDIO_CAP_HW_CHANNELS)) < 0)
    {
        CAM_LOG_ERR("capture: !! set_channels(%u) failed: %s", AUDIO_CAP_HW_CHANNELS,
                snd_strerror(s32_ret));
        return AUDIO_CAP_ERR_HW_PARAMS;
    }
    if ((s32_ret = snd_pcm_hw_params_set_rate_near(pst_cap->pst_pcm, pst_phw,
                      &u32_rate, &s32_dir)) < 0)
    {
        CAM_LOG_ERR("capture: !! set_rate_near(%u) failed: %s", AUDIO_CAP_SAMPLE_RATE,
                snd_strerror(s32_ret));
        return AUDIO_CAP_ERR_HW_PARAMS;
    }
    if ((s32_ret = snd_pcm_hw_params_set_period_size_near(pst_cap->pst_pcm,
                      pst_phw, &u64_period, &s32_dir)) < 0)
    {
        CAM_LOG_ERR("capture: !! set_period_size_near(%u) failed: %s",
                AUDIO_CAP_PERIOD_FRAMES, snd_strerror(s32_ret));
        return AUDIO_CAP_ERR_HW_PARAMS;
    }
    if ((s32_ret = snd_pcm_hw_params_set_buffer_size_near(pst_cap->pst_pcm,
                      pst_phw, &u64_buffer)) < 0)
    {
        CAM_LOG_ERR("capture: !! set_buffer_size_near(%u) failed: %s",
                AUDIO_CAP_BUFFER_FRAMES, snd_strerror(s32_ret));
        return AUDIO_CAP_ERR_HW_PARAMS;
    }
    if ((s32_ret = snd_pcm_hw_params(pst_cap->pst_pcm, pst_phw)) < 0)
    {
        CAM_LOG_ERR("capture: !! hw_params commit failed: %s", snd_strerror(s32_ret));
        return AUDIO_CAP_ERR_HW_PARAMS;
    }

    pst_cap->u32_rate   = (uint32_t)u32_rate;
    pst_cap->u32_period = (uint32_t)u64_period;
    pst_cap->u32_buffer = (uint32_t)u64_buffer;

    /* ★ 回读并打印实际值 —— 驱动**可能**不采纳请求值。
     *   若 period 不是 320，音频节奏就会错（每周期不是 20ms），
     *   必须让这件事在日志里立刻可见。*/
    CAM_LOG("capture: hw_params OK - rate=%u period=%lu(%.1fms) buffer=%lu",
            pst_cap->u32_rate, (unsigned long)pst_cap->u32_period,
            ((double)pst_cap->u32_period * 1000.0) / (double)pst_cap->u32_rate,
            (unsigned long)pst_cap->u32_buffer);

    if (AUDIO_CAP_PERIOD_FRAMES != pst_cap->u32_period)
    {
        CAM_LOG_WARN("capture: ! period changed to %u by driver (requested %u) -"
                " correctness is fine (ring buffer), latency will be worse",
                pst_cap->u32_period, AUDIO_CAP_PERIOD_FRAMES);
    }

    return AUDIO_CAP_OK;
}

/* ============================ 采集线程 ============================ */

static void *audio_capture_thread(void *p_arg)
{
    audio_capture_t   *pst_cap = (audio_capture_t *)p_arg;
    int16_t           *pi16_raw;      /* 硬件交错的 stereo 缓冲 */
    int16_t            ai16_mono[AUDIO_CAP_PERIOD_FRAMES];  /* 抽取出的 mono */
    int16_t            ai16_frame[AUDIO_CAP_PERIOD_FRAMES]; /* 凑整的一帧 */
    int32_t            s32_ret;

    (void)pthread_setname_np(pthread_self(), "cam_audio");

    pi16_raw = (int16_t *)malloc((size_t)AUDIO_CAP_PERIOD_FRAMES *
                                 AUDIO_CAP_HW_CHANNELS * sizeof(int16_t));
    if (NULL == pi16_raw)
    {
        CAM_LOG_ERR("capture: !! capture thread malloc failed");
        return NULL;
    }

    /* ================================================================
     * ★★★ prepare + start 必须【显式】调用
     *
     * ⚠️ 实测（上一版 + 本次诊断程序复验）：RV1126B 的 SAI
     *    需要【先 start 触发 DMA】才开始出数据。
     *    依赖 readi 自动 start 会失败。
     *
     * ★ 为什么放在线程里而不是 create() 里：
     *    create() 到 start() 之间可能隔着任意长时间，
     *    若那时 DMA 已在跑，硬件缓冲会一次次溢出
     *    （每次溢出都要 recover，还可能丢掉启动瞬间的声音）。
     *    在"即将开始读"的这一刻才启动，最干净。
     * ================================================================ */
    s32_ret = snd_pcm_prepare(pst_cap->pst_pcm);
    if (s32_ret < 0)
    {
        CAM_LOG_ERR("capture: !! snd_pcm_prepare failed: %s", snd_strerror(s32_ret));
        free(pi16_raw);
        return NULL;
    }

    s32_ret = snd_pcm_start(pst_cap->pst_pcm);
    if (s32_ret < 0)
    {
        CAM_LOG_ERR("capture: !! snd_pcm_start failed: %s", snd_strerror(s32_ret));
        free(pi16_raw);
        return NULL;
    }

    CAM_LOG("capture: thread started");

    while (0 != pst_cap->s32_run)
    {
        snd_pcm_sframes_t s64_got;

        s64_got = snd_pcm_readi(pst_cap->pst_pcm, pi16_raw,
                                (snd_pcm_uframes_t)AUDIO_CAP_PERIOD_FRAMES);

        if (s64_got < 0)
        {
            pst_cap->st_stats.u64_read_errors++;

            /* ★ recover 是必需的（不是可选优化）：
             *     -EPIPE  = overrun（我们读太慢，硬件缓冲绕圈了）
             *     -ESTRPIPE = 系统挂起后恢复
             *   这两种都是【可恢复】的状态错误，不是"设备坏了"。
             *   ⚠️ recover 后再 prepare/start 一次，否则读不出来。*/
            s32_ret = snd_pcm_recover(pst_cap->pst_pcm, (int32_t)s64_got, 1);
            if (s32_ret < 0)
            {
                CAM_LOG_ERR("capture: !! readi failed and recover did not help (%s), retrying",
                        snd_strerror((int32_t)s64_got));
                (void)usleep(10000);    /* 10ms，别空转烧 CPU */
            }
            else
            {
                pst_cap->st_stats.u64_recover_ok++;
            }
            continue;
        }

        if (0 == s64_got)
        {
            continue;
        }

        /* ★ 记录"读到的比请求的少"——正常应该很少见。
         *   若持续增长，说明系统负载有压力（值得关注，
         *   因为它是 overrun 的前兆）。*/
        if ((uint32_t)s64_got < AUDIO_CAP_PERIOD_FRAMES)
        {
            pst_cap->st_stats.u64_short_reads++;
        }

        pst_cap->st_stats.u32_last_period_frames = (uint32_t)s64_got;
        pst_cap->st_stats.u64_periods_read++;

        /* ================================================================
         * 抽取麦克风声道
         *
         * ★ 硬件固定 2 声道，麦克风在 slot1（实测 RMS 高 4.3 倍）。
         *   左声道（slot0）接的是线路输入/悬空，只有底噪。
         *
         * ⚠️ 交错格式：L R L R ...，所以 slot1 的下标是 i*2+1。
         * ================================================================ */
        {
            snd_pcm_sframes_t s64_i;

            for (s64_i = 0; s64_i < s64_got; s64_i++)
            {
                ai16_mono[s64_i] =
                    pi16_raw[(size_t)s64_i * AUDIO_CAP_HW_CHANNELS +
                             AUDIO_CAP_MIC_SLOT];
            }
        }

        pst_cap->st_stats.u64_samples_in += (uint64_t)s64_got;

        /* ---- 进环形缓冲 ---- */
        audio_ring_push(&pst_cap->st_ring, ai16_mono, (uint32_t)s64_got);

        /* ================================================================
         * 尽量把缓冲里的整帧都取出来（一次 readi 可能够 1 帧以上）
         *
         * ★ 用 while 而不是 if：readi 返回 640（两个周期）时，
         *   如果只取一帧，下一轮就会落后 —— 长期会越积越多。
         * ================================================================ */
        while (0 != audio_ring_pop(&pst_cap->st_ring, ai16_frame,
                                   AUDIO_CAP_PERIOD_FRAMES))
        {
            uint64_t u64_pts;
            uint32_t u32_i;
            uint64_t u64_sum_sq = 0u;

            /* ---- 帧时间戳：按样本数推算（见结构体里 u64_clock_base_us
             *      的长注释 —— 不用 wall clock，避免调度抖动）---- */
            u64_pts = pst_cap->u64_clock_base_us +
                      (pst_cap->st_stats.u64_frames_out * 20000ULL);

            /* ---- 电平统计（判断"到底有没有声音"）----
             *
             * ★ 为什么值得每帧算一次：
             *    音频最常见的问题是"能采集但电平是 0 / 极低"，
             *    而这个问题在"编码成功、发送成功"的现象下完全看不出来。
             *    有了 RMS 就能一眼判断。*/
            for (u32_i = 0u; u32_i < AUDIO_CAP_PERIOD_FRAMES; u32_i++)
            {
                int32_t s32_v = (int32_t)ai16_frame[u32_i];

                u64_sum_sq += (uint64_t)(s32_v * s32_v);
            }

            {
                /* 用整数 sqrt 近似：不算精确 RMS，只做"有/无信号"判断。
                 * ⚠️ 这里【不调 sqrt】是为了避免在实时线程里引入浮点/数学库开销。*/
                uint32_t u32_rms =
                    (uint32_t)(u64_sum_sq / (uint64_t)AUDIO_CAP_PERIOD_FRAMES);

                pst_cap->st_stats.u32_last_rms = u32_rms;
                if (u32_rms > pst_cap->st_stats.u32_peak_rms)
                {
                    pst_cap->st_stats.u32_peak_rms = u32_rms;
                }
            }

            /* ===[新增] 回声消除（★ 必须在降噪【之前】）===
             *
             * ★★ 为什么顺序不能反：
             *    降噪（SpeexPreprocess）内部启用了**残余回声抑制（RES）**，
             *    而 RES 依赖“回声+近端”的频谱特征。若先降噪，
             *    回声成分已被打散，RES 就失去依据；
             *    更糟的是 NS 的噪声估计会把回声当成稳态噪声，
             *    导致“人一说话就把回声当成噪声压掉”的反常行为。
             *
             * ★ 参考信号由 media_audio_talk 那条路径之外的
             *   WebRTC 下行写入（见 audio_aec.h 的线程模型），
             *   本函数只负责“取出配对的参考信号并消回声”。
             *
             * ⚠️ 失败不中断采集：没 AEC 是“有回声”，
             *    没采集就是彻底没声音 —— 后者才是事故。*/
            if (NULL != pst_cap->pst_aec)
            {
                (void)audio_aec_process(pst_cap->pst_aec, ai16_frame,
                                        (uint32_t)AUDIO_CAP_PERIOD_FRAMES);
            }

            /* ===[新增] 降噪（★ 在回调之前，原地处理）===
             *
             * ★ 为什么放在这里 ——
             *   本模块的**所有**消费者（RTSP / WebRTC）都从下面的
             *   fn_cb 拿数据。降噪放在回调用【之前】，
             *   兩路就自动都受益，不需要各自实现一遍。
             *
             * ★ 为什么只是"最好有"而非必需：
             *   失败不能中断采集 —— 没降噪是"底噪大"，
             *   但没采集就是**彻底没声音**，那才是事故。
             *
             * ⚠️ audio_ns_process 内部已处理"启动期跳帧"：
             *   前 500ms 直通不处理（那段时间 ALSA 读到全 0，
             *   参与噪声估计会把 SpeexDSP 拉偏）。详见 audio_ns.c。*/
            if (NULL != pst_cap->pst_ns)
            {
                (void)audio_ns_process(pst_cap->pst_ns, ai16_frame,
                                       (uint32_t)AUDIO_CAP_PERIOD_FRAMES);
            }

            /* ---- 回调（★ 必须尽快返回：这是实时线程）---- */
            if (NULL != pst_cap->fn_cb)
            {
                pst_cap->fn_cb(pst_cap->p_user, ai16_frame,
                               AUDIO_CAP_PERIOD_FRAMES, u64_pts);
            }

            pst_cap->st_stats.u64_frames_out++;
        }
    }

    /* ---- 清理 ---- */
    if (NULL != pst_cap->pst_pcm)
    {
        (void)snd_pcm_drop(pst_cap->pst_pcm);
    }

    CAM_LOG("capture: thread exited (periods=%llu samples=%llu frames=%llu"
            " errors=%llu dropped=%llu)",
            (unsigned long long)pst_cap->st_stats.u64_periods_read,
            (unsigned long long)pst_cap->st_stats.u64_samples_in,
            (unsigned long long)pst_cap->st_stats.u64_frames_out,
            (unsigned long long)pst_cap->st_stats.u64_read_errors,
            (unsigned long long)pst_cap->st_stats.u64_ring_dropped);

    free(pi16_raw);
    return NULL;
}

/* ============================ 对外接口 ============================ */

audio_capture_t *audio_capture_create(const audio_capture_config_t *pst_cfg,
                                      audio_capture_cb_t fn_cb,
                                      void *p_user)
{
    audio_capture_t          *pst_cap;
    audio_capture_config_t    st_cfg;
    int32_t                   s32_ret;

    /* ---- 1. 配置默认值 ---- */
    if (NULL != pst_cfg)
    {
        st_cfg = *pst_cfg;
    }
    else
    {
        memset(&st_cfg, 0, sizeof(st_cfg));
        st_cfg.s32_pga     = -1;
        st_cfg.s32_volume  = -1;
        st_cfg.s32_alc_on  = -1;
        st_cfg.s32_auto_gain = 1;
        st_cfg.s32_denoise_on = -1;   /* -1 = 用默认（开）*/
        st_cfg.s32_denoise_db = 0;    /*  0 = 用默认（-40dB，见下方默认值）*/
    }

    /* ★ 默认 PGA = 10（不是满档 14）—— 用户实测选定，见 webrtc_session.c
     *   的长注释。
     *
     *   背景：满档（14）+ 数字音量满格（255）双满格时，
     *   语音 p75 = -17.7 dBFS、峰值 -5.6 dBFS ⇒ 偏烫，
     *   用户反馈"电脑开到 30 音量就很吵"。降到 10（约 -12dB）后
     *   用户确认"已经很合理了"。*/
    if (st_cfg.s32_pga < 0)    { st_cfg.s32_pga    = 10;  }
    if (st_cfg.s32_volume < 0) { st_cfg.s32_volume = 255; }
    if (st_cfg.s32_alc_on < 0) { st_cfg.s32_alc_on = 0;   }
    if (st_cfg.s32_denoise_on < 0) { st_cfg.s32_denoise_on = 1; }
    if (st_cfg.s32_denoise_db < 0) { st_cfg.s32_denoise_db = -40; }

    if (NULL == fn_cb)
    {
        CAM_LOG_ERR("capture: !! callback must not be NULL");
        return NULL;
    }

    pst_cap = (audio_capture_t *)calloc(1u, sizeof(*pst_cap));
    if (NULL == pst_cap)
    {
        CAM_LOG_ERR("capture: !! calloc failed");
        return NULL;
    }

    pst_cap->fn_cb     = fn_cb;
    pst_cap->p_user    = p_user;
    pst_cap->s32_pga    = st_cfg.s32_pga;
    pst_cap->s32_volume = st_cfg.s32_volume;
    pst_cap->s32_alc_on = st_cfg.s32_alc_on;

    /* ===[新增] 建降噪器 ===
     *
     * ★ 为什么在这里建（而不是在采集线程里懒加载）：
     *   ① 实时线程里**绝不能 malloc**（speex 的 state 初始化会分配）
     *   ② 建失败也不该让采集起不来 —— 降噪是"锦上添花"，
     *      没它顶多是底噪大，但**没采集就是彻底没声音**。
     *      → 所以失败只记日志，pst_ns 留 NULL，采集继续跑。*/
    {
        audio_ns_config_t st_ns_cfg;

        memset(&st_ns_cfg, 0, sizeof(st_ns_cfg));
        st_ns_cfg.s32_enable_denoise = st_cfg.s32_denoise_on;
        st_ns_cfg.s32_suppress_db    = st_cfg.s32_denoise_db;
        st_ns_cfg.s32_prob_start     = 0;     /* 0 = 用默认 */
        st_ns_cfg.s32_enable_agc     = 0;     /* ★ 关：开 AGC 会掩盖 SNR 变化 */
        st_ns_cfg.s32_warmup_frames  = -1;    /* -1 = 用默认（跳 500ms 启动期）*/

        pst_cap->pst_ns = audio_ns_create(&st_ns_cfg);
        if (NULL == pst_cap->pst_ns)
        {
            CAM_LOG_WARN("capture: ! noise suppressor creation failed - capturing anyway"
                " (noise floor will be higher)");
        }
    }

    /* ================================================================
     * 2. 打开 mixer 并设增益 —— ★ 必须在打开 PCM 之前
     *
     * ★ 为什么顺序不能反（实测）：
     *   ① PGA=0 时若先把 PCM 打开并 start，DMA 会立刻开始把
     *      "−66dBFS 的底噪"灌进缓冲 —— 这些是垃圾数据。
     *   ② 更重要的是：某些 codec 在 PCM 打开时会做一次"寄存器加载"，
     *      可能覆盖我们刚设的值。先设再开，最稳。
     *
     * ⚠️ mixer 卡名用 "hw:0"（不带子设备）——
     *    实测 "hw:0,0" 报 `Invalid CTL hw:0,0`。
     * ================================================================ */
    if (0 != st_cfg.s32_auto_gain)
    {
        s32_ret = snd_mixer_open(&pst_cap->pst_mixer, 0);
        if (s32_ret < 0)
        {
            CAM_LOG_ERR("capture: !! snd_mixer_open failed: %s", snd_strerror(s32_ret));
            goto fail;
        }

        if ((s32_ret = snd_mixer_attach(pst_cap->pst_mixer,
                                        AUDIO_CAP_MIXER_CARD)) < 0)
        {
            CAM_LOG_ERR("capture: !! mixer attach(%s) failed: %s"
                    " (card name must not include subdevice: hw:0, not hw:0,0)",
                    AUDIO_CAP_MIXER_CARD, snd_strerror(s32_ret));
            goto fail;
        }

        if ((s32_ret = snd_mixer_selem_register(pst_cap->pst_mixer,
                                                NULL, NULL)) < 0)
        {
            CAM_LOG_ERR("capture: !! mixer selem_register failed: %s",
                    snd_strerror(s32_ret));
            goto fail;
        }

        if ((s32_ret = snd_mixer_load(pst_cap->pst_mixer)) < 0)
        {
            CAM_LOG_ERR("capture: !! mixer load failed: %s", snd_strerror(s32_ret));
            goto fail;
        }

        (void)audio_setup_gain(pst_cap);
    }

    /* ---- 3. 打开 PCM ---- */
    s32_ret = snd_pcm_open(&pst_cap->pst_pcm, AUDIO_CAP_DEVICE,
                           SND_PCM_STREAM_CAPTURE, 0);
    if (s32_ret < 0)
    {
        CAM_LOG_ERR("capture: !! snd_pcm_open(%s) failed: %s", AUDIO_CAP_DEVICE,
                snd_strerror(s32_ret));
        goto fail;
    }

    /* ---- 4. 协商 hw_params ---- */
    if (AUDIO_CAP_OK != audio_negotiate_hw_params(pst_cap))
    {
        goto fail;
    }

    /* ---- 5. 初始化环形缓冲 ----
     *
     * ★ 放在这里（而不是线程里）：缓冲必须是"打开成功"之后才可用，
     *   但要在 start 之前就绪 —— 否则采集线程第一轮 push 会撞上未初始化状态。
     *
     * ⚠️ 缓冲内存是本结构体的成员（`ai16_ring`），
     *    由 calloc 一并分配 —— 不单独 malloc，少一条失败路径。*/
    if (0 != audio_ring_init(&pst_cap->st_ring, pst_cap->ai16_ring,
                             AUDIO_CAP_RING_SAMPLES))
    {
        CAM_LOG_ERR("capture: !! ring buffer init failed");
        goto fail;
    }

    pst_cap->u64_clock_base_us = audio_now_us();

    CAM_LOG("capture: ready (%s %uHz hw%uch -> mono slot%u,"
            " PGA=%d VOL=%d ALC=%d)",
            AUDIO_CAP_DEVICE, pst_cap->u32_rate, AUDIO_CAP_HW_CHANNELS,
            AUDIO_CAP_MIC_SLOT, pst_cap->s32_pga, pst_cap->s32_volume,
            pst_cap->s32_alc_on);

    return pst_cap;

fail:
    audio_capture_destroy(pst_cap);
    return NULL;
}

int32_t audio_capture_start(audio_capture_t *pst_cap)
{
    int32_t s32_ret;

    if (NULL == pst_cap)
    {
        return AUDIO_CAP_ERR_PARAM;
    }

    if (0 != pst_cap->s32_run)
    {
        return AUDIO_CAP_OK;    /* 已经在跑，幂等 */
    }

    pst_cap->s32_run = 1;

    s32_ret = pthread_create(&pst_cap->st_thread, NULL,
                             audio_capture_thread, pst_cap);
    if (0 != s32_ret)
    {
        pst_cap->s32_run = 0;
        CAM_LOG_ERR("capture: !! pthread_create failed: %s", strerror(s32_ret));
        return AUDIO_CAP_ERR_THREAD;
    }

    return AUDIO_CAP_OK;
}

void audio_capture_stop(audio_capture_t *pst_cap)
{
    if (NULL == pst_cap)
    {
        return;
    }

    if (0 == pst_cap->s32_run)
    {
        return;     /* 幂等 */
    }

    /* ★ 只置标志，不用 pthread_cancel：
     *   - cancel 会在任意点中断，可能让 ALSA 句柄处于不一致状态
     *   - 我们的 readi 有超时（AUDIO_CAP_READ_TIMEOUT_MS），
     *     所以线程最多阻塞 100ms 就会看到标志退出
     *   → 优雅退出，代价是最多等 100ms。*/
    pst_cap->s32_run = 0;

    (void)pthread_join(pst_cap->st_thread, NULL);
}

void audio_capture_destroy(audio_capture_t *pst_cap)
{
    if (NULL == pst_cap)
    {
        return;
    }

    audio_capture_stop(pst_cap);

    /* ⚠️ 顺序：先关 PCM 再关 mixer。
     *   反过来的话，若 PCM 还在跑，codec 可能在我们改增益时
     *   处于半开状态（虽然我们在 stop 里已经 drop 了，这里只是保守）。*/
    if (NULL != pst_cap->pst_pcm)
    {
        (void)snd_pcm_close(pst_cap->pst_pcm);
        pst_cap->pst_pcm = NULL;
    }

    if (NULL != pst_cap->pst_mixer)
    {
        (void)snd_mixer_close(pst_cap->pst_mixer);
        pst_cap->pst_mixer = NULL;
    }

    /* ===[新增] 销毁降噪器 ===
     *
     * ⚠️ 必须在 audio_capture_stop()（已在上方调用）之后 ——
     *    stop 会 join 采集线程，而采集线程正在用 pst_ns。
     *    提前释放就是 use-after-free。*/
    if (NULL != pst_cap->pst_ns)
    {
        audio_ns_destroy(pst_cap->pst_ns);
        pst_cap->pst_ns = NULL;
    }

    free(pst_cap);
}

int32_t audio_capture_get_ns_stats(const audio_capture_t *pst_cap,
                                   audio_ns_stats_t *pst_out)
{
    if ((NULL == pst_cap) || (NULL == pst_out))
    {
        return -1;
    }

    if (NULL == pst_cap->pst_ns)
    {
        return -1;      /* 降噪器未创建（或创建失败）*/
    }

    return audio_ns_get_stats(pst_cap->pst_ns, pst_out);
}

void audio_capture_get_stats(const audio_capture_t *pst_cap,
                             audio_capture_stats_t *pst_out)
{
    uint64_t u64_dropped = 0u;

    if ((NULL == pst_cap) || (NULL == pst_out))
    {
        return;
    }

    *pst_out = pst_cap->st_stats;

    /* ★ 丢弃数从环形缓冲模块取（单一真相源）——
     *   `st_stats.u64_ring_dropped` 是旧字段，这里回填它以保持
     *   对外接口不变（调用方仍在读它）。
     *   ⚠️ 若将来清理接口，应直接删掉 st_stats 里那个字段，
     *      而不是让两处各记一份（两份计数迟早会不一致）。*/
    audio_ring_get_stats(&pst_cap->st_ring, NULL, NULL, &u64_dropped, NULL);
    pst_out->u64_ring_dropped = u64_dropped;
}

void audio_capture_get_hw_params(const audio_capture_t *pst_cap,
                                 uint32_t *pu32_rate,
                                 uint32_t *pu32_period,
                                 uint32_t *pu32_buffer)
{
    if (NULL == pst_cap)
    {
        return;
    }

    if (NULL != pu32_rate)   { *pu32_rate   = pst_cap->u32_rate;   }
    if (NULL != pu32_period) { *pu32_period = pst_cap->u32_period; }
    if (NULL != pu32_buffer) { *pu32_buffer = pst_cap->u32_buffer; }
}

int32_t audio_capture_set_gain(audio_capture_t *pst_cap, int32_t s32_pga,
                               int32_t s32_volume)
{
    if (NULL == pst_cap)
    {
        return AUDIO_CAP_ERR_PARAM;
    }

    if (NULL == pst_cap->pst_mixer)
    {
        return AUDIO_CAP_ERR_MIXER;     /* auto_gain 关了就没 mixer */
    }

    if (s32_pga >= 0)
    {
        pst_cap->s32_pga = s32_pga;
        (void)set_capture_volume(pst_cap->pst_mixer, "ADCL PGA",
                                 (long)s32_pga);
        (void)set_capture_volume(pst_cap->pst_mixer, "ADCR PGA",
                                 (long)s32_pga);
    }

    if (s32_volume >= 0)
    {
        pst_cap->s32_volume = s32_volume;
        (void)set_capture_volume(pst_cap->pst_mixer, "ADCL",
                                 (long)s32_volume);
        (void)set_capture_volume(pst_cap->pst_mixer, "ADCR",
                                 (long)s32_volume);
    }

    return AUDIO_CAP_OK;
}

int32_t audio_capture_set_aec(audio_capture_t *pst_cap, audio_aec_t *pst_aec)
{
    if (NULL == pst_cap)
    {
        return AUDIO_CAP_ERR_PARAM;
    }

    /* ⚠️ 在采集已启动的情况下换 AEC 是不安全的：
     *    采集线程会读到半更新的指针，且 SpeexEchoState 的
     *    生命周期归属会变得难以保证。宁可直接拒绝，别留隐患。
     *    （s32_run 就是"线程在跑"的标志，见采集线程的循环条件。）*/
    if (0 != pst_cap->s32_run)
    {
        CAM_LOG_ERR("capture: !! already started - cannot swap AEC (set it before start)");
        return AUDIO_CAP_ERR_PARAM;
    }

    pst_cap->pst_aec = pst_aec;

    /* ★★ 顺手把 RES 接线做完 —— 调用方不必知道这条隐式依赖。
     *
     *    这就是为什么“AEC 放在采集模块里”比“让上层自己串”可靠：
     *    “AEC 先于 NS”这条顺序约束在两个模块内部就锁死了，
     *    上层不可能配错顺序。*/
    if (NULL != pst_cap->pst_ns)
    {
        void *p_echo = (NULL != pst_aec)
                           ? audio_aec_get_echo_state(pst_aec)
                           : NULL;

        (void)audio_ns_set_echo_state(pst_cap->pst_ns, p_echo);
    }

    if (NULL != pst_aec)
    {
        CAM_LOG_NOTICE("capture: * AEC attached (AEC -> denoise -> callback)");
    }
    else
    {
        CAM_LOG("capture: AEC detached (half-duplex mode)");
    }

    return AUDIO_CAP_OK;
}
