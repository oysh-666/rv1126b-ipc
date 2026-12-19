/* ============================================================================
 * audio_noise_probe.c —— 麦克风"嘶嘶底噪"来源定位工具
 * ============================================================================
 *
 * ★★★ 要解决的问题
 *
 *   现象：WebRTC 通话里能听到**持续的"嘶嘶"底噪**（像收音机没台的沙沙声），
 *         人声清晰，安静时底噪也在。
 *
 *   这个描述意味着：**不是编码噪声，是采集链路的模拟底噪**。
 *   而"人声清晰"说明信号没削波 —— 那底噪是从哪来的？
 *
 * ---- 为什么不能直接上降噪库 ----
 *
 *   SDK 里有现成的降噪方案（见文末），但**先用降噪去掩盖增益问题
 *   是错误的工程决策**：
 *
 *     · 降噪库会把"信号 + 噪声"一起处理 → 语音也会有轻微损伤
 *     · 如果底噪来自"PGA 拉满放大了 codec 输入级噪声"，
 *       那么**降增益 + 数字补偿**能从根本上提高信噪比，
 *       根本不需要降噪
 *     · 降噪库是 CPU 开销（RV1126B 还要跑 H.264 编码）
 *
 *   ★ 所以：**先量化，再决定用不用降噪库。**
 *
 * ============================ 测量原理 ============================
 *
 *   ★ 核心思路：**扫增益，看底噪怎么变**
 *
 *   底噪可以拆成两部分：
 *
 *     N_total = N_digital(G_dig) + N_analog(G_pga) × G_dig
 *               ───────────────   ──────────────────────────
 *               数字侧线性放大      模拟侧噪声被数字放大
 *
 *   ★★ 关键判据：
 *
 *     · 如果**降低 PGA 能显著降低底噪**（而信号只是等比例下降）
 *       → 底噪来自**模拟前端**（codec 输入级 / 麦克风本身）
 *       → 对策：降 PGA + 提高数字音量补偿，或换麦克风/加屏蔽
 *
 *     · 如果**降低数字音量能降低底噪**，但降 PGA 影响不大
 *       → 底噪来自**数字侧**（DMA/量化/驱动）
 *       → 对策：调数字音量
 *
 *     · 如果**无论怎么调，SNR 都不变**
 *       → 底噪来自麦克风**本身**（硬件问题）
 *       → 对策：换麦克风，或只能上降噪库
 *
 *   ---- 怎么在没有标准声源的情况下测 SNR ----
 *
 *   ⚠️ 我们没有信号发生器，所以不能直接测 SNR。
 *   但有两个可用的替代量：
 *
 *     ① **安静底噪 RMS**（不说话时的电平）—— 直接可测，绝对值有意义
 *     ② **峰值 / 底噪比**—— 让用户拍手或说话，峰值相对底噪的倍数
 *
 *   ★ 本工具同时输出两者，并给出明确的 dBFS 数值。
 *     人耳可闻的"嘶嘶声"通常在 −45dBFS 以上；
 *     做到 −60dBFS 以下基本就听不到了。
 *
 * ============================ 用法 ============================
 *
 *   ./audio_noise_probe              扫全部增益组合（默认，约 30 秒）
 *   ./audio_noise_probe 2            每档测 2 秒
 *   ./audio_noise_probe chan         只测"麦克风在哪个 slot"（1 秒）
 *   ./audio_noise_probe 14 255       只测指定 PGA=14 音量=255
 *   ./audio_noise_probe alc          对比 ALC 开/关（ALC 会放大底噪）
 *
 * ⚠️ 测试时请**保持环境安静**（不要说话、不要拍手）——
 *    我们要测的是"纯底噪"。工具会在每档开始时提示。
 *
 * ⚠️ 本程序【只读不写】声卡（不打开 playback），不会让板子出声。
 * ============================================================================
 */

#define _GNU_SOURCE

#include <alsa/asoundlib.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ============================ 配置（与 audio_capture.c 对齐）============================ */

#define PROBE_CARD          "hw:0"      /* ★ 不带子设备（实测 hw:0,0 报 Invalid CTL）*/
#define PROBE_DEV           "hw:0,0"
#define PROBE_RATE          (16000u)
#define PROBE_CHANNELS      (2u)
#define PROBE_PERIOD        (320u)      /* 20ms @16k */
#define PROBE_BUFFER        (1280u)     /* 4 × period */

/** ★ 实测：麦克风在 slot1（right），slot0 只有底噪（RMS 差 4.3 倍）
 *
 *  ⚠️ 但本工具会**两个 slot 都测**，用来**复核**这个结论 ——
 *     因为"slot1 是麦克风"是别人测出来的，不是我测的。
 *     万一硬件改版或接错，这里会立刻暴露。*/
#define PROBE_MIC_SLOT      (1)

/* ============================ 统计 ============================ */

typedef struct
{
    double d_rms;           /* 均方根（原始 int16 单位）*/
    double d_rms_dbfs;      /* 转 dBFS */
    int32_t s32_peak;       /* 绝对峰值 */
    double d_peak_dbfs;
    double d_dc;            /* 直流偏置（★ 非零说明 codec 有 DC offset）*/
    uint64_t u64_clipped;   /* 削波样本数（|x| >= 32767）*/
    uint64_t u64_samples;
    uint64_t u64_zc;        /* 过零点数（★ 能量相同时，过零率高 = 高频噪声）*/
} probe_stat_t;

static volatile int32_t g_s32_run = 1;

static void on_sigint(int32_t s32_sig)
{
    (void)s32_sig;
    g_s32_run = 0;
}

/* ============================ 工具函数 ============================ */

static double to_dbfs(double d_linear)
{
    if (d_linear <= 0.0)
    {
        return -120.0;      /* 视为静音下限，避免 log(0) = -inf */
    }
    /* 满量程 = 32768（int16 的正半轴）*/
    return 20.0 * log10(d_linear / 32768.0);
}

static void print_sep(void)
{
    printf("──────────────────────────────────────────────────────────────"
           "────────\n");
}

/* ============================ 增益设置 ============================ */

/**
 * @brief 打开 mixer
 *
 * ⚠️ 卡名用 "hw:0"（不带子设备）—— 实测 "hw:0,0" 报 Invalid CTL。
 */
static snd_mixer_t *open_mixer(void)
{
    snd_mixer_t *pst_mixer = NULL;

    if (snd_mixer_open(&pst_mixer, 0) < 0)
    {
        printf("  ❌ snd_mixer_open 失败\n");
        return NULL;
    }
    if (snd_mixer_attach(pst_mixer, PROBE_CARD) < 0)
    {
        printf("  ❌ snd_mixer_attach(%s) 失败\n", PROBE_CARD);
        snd_mixer_close(pst_mixer);
        return NULL;
    }
    if (snd_mixer_selem_register(pst_mixer, NULL, NULL) < 0)
    {
        printf("  ❌ snd_mixer_selem_register 失败\n");
        snd_mixer_close(pst_mixer);
        return NULL;
    }
    if (snd_mixer_load(pst_mixer) < 0)
    {
        printf("  ❌ snd_mixer_load 失败\n");
        snd_mixer_close(pst_mixer);
        return NULL;
    }
    return pst_mixer;
}

static snd_mixer_elem_t *find_selem(snd_mixer_t *pst_mixer,
                                    const char *psz_name)
{
    snd_mixer_elem_t *pe;

    for (pe = snd_mixer_first_elem(pst_mixer); NULL != pe;
         pe = snd_mixer_elem_next(pe))
    {
        if ((0 != snd_mixer_selem_is_active(pe)) &&
            (0 == strcmp(snd_mixer_selem_get_name(pe), psz_name)))
        {
            return pe;
        }
    }
    return NULL;
}

/** 设置 capture 音量（找不到控件时返回 -1，不视为致命）*/
static int32_t set_cap_vol(snd_mixer_t *pst_mixer, const char *psz_ctl,
                           long l_val)
{
    snd_mixer_elem_t *pe = find_selem(pst_mixer, psz_ctl);
    long              l_min, l_max;

    if (NULL == pe)
    {
        return -1;
    }
    if (0 == snd_mixer_selem_has_capture_volume(pe))
    {
        return -1;
    }
    snd_mixer_selem_get_capture_volume_range(pe, &l_min, &l_max);
    if (l_val > l_max) { l_val = l_max; }
    if (l_val < l_min) { l_val = l_min; }

    (void)snd_mixer_selem_set_capture_volume(pe, SND_MIXER_SCHN_FRONT_LEFT,
                                             l_val);
    (void)snd_mixer_selem_set_capture_volume(pe, SND_MIXER_SCHN_FRONT_RIGHT,
                                             l_val);
    return 0;
}

/** 设置 playback switch（⚠️ Main Mic / ADC OSR 这类是 psw，不是 csw）*/
static int32_t set_play_sw(snd_mixer_t *pst_mixer, const char *psz_ctl,
                           int32_t s32_on)
{
    snd_mixer_elem_t *pe = find_selem(pst_mixer, psz_ctl);

    if (NULL == pe)
    {
        return -1;
    }
    if (0 == snd_mixer_selem_has_playback_switch(pe))
    {
        return -1;
    }
    (void)snd_mixer_selem_set_playback_switch(pe, SND_MIXER_SCHN_FRONT_LEFT,
                                              s32_on);
    (void)snd_mixer_selem_set_playback_switch(pe, SND_MIXER_SCHN_FRONT_RIGHT,
                                              s32_on);
    return 0;
}

/** 按名字子串在枚举控件里找取值（★ 与 audio_capture.c 同样的策略）*/
static int32_t set_enum_by_name(snd_mixer_t *pst_mixer, const char *psz_ctl,
                                const char *psz_want)
{
    snd_mixer_elem_t *pe = find_selem(pst_mixer, psz_ctl);
    char              asz_buf[128];
    int32_t           s32_i;

    if (NULL == pe)
    {
        return -1;
    }
    if (0 == snd_mixer_selem_is_enumerated(pe))
    {
        return -1;
    }
    for (s32_i = 0; s32_i < 16; s32_i++)
    {
        if (snd_mixer_selem_get_enum_item_name(
                pe, (unsigned)s32_i, sizeof(asz_buf), asz_buf) < 0)
        {
            break;
        }
        if (NULL != strstr(asz_buf, psz_want))
        {
            (void)snd_mixer_selem_set_enum_item(
                pe, SND_MIXER_SCHN_FRONT_LEFT, (unsigned)s32_i);
            (void)snd_mixer_selem_set_enum_item(
                pe, SND_MIXER_SCHN_FRONT_RIGHT, (unsigned)s32_i);
            return 0;
        }
    }
    return -1;
}

/** 固化的基础路由（与正式模块一致）—— 保证每次测的是同一套配置 */
static void setup_base_routing(snd_mixer_t *pst_mixer)
{
    (void)set_play_sw(pst_mixer, "Main Mic", 1);
    (void)set_play_sw(pst_mixer, "Headset Mic", 0);
    /* ★ 关掉（实测它会放大模拟底噪，反而更差）*/
    (void)set_play_sw(pst_mixer, "ADC OSR Volume ON", 0);
}

/* ============================ 采集 ============================ */

/**
 * @brief 打开采集（详细的 hw_params 流程）
 *
 * ⚠️ 不能用 snd_pcm_set_params —— 实测它在 readi 时报 -5。
 *    必须走 hw_params_any + set_* + prepare + start。
 */
static snd_pcm_t *open_capture(void)
{
    snd_pcm_t           *ppcm = NULL;
    snd_pcm_hw_params_t *phw;
    unsigned int         u32_rate   = PROBE_RATE;
    snd_pcm_uframes_t    u64_period = PROBE_PERIOD;
    snd_pcm_uframes_t    u64_buffer = PROBE_BUFFER;
    int32_t              s32_dir = 0;
    int32_t              s32_ret;

    s32_ret = snd_pcm_open(&ppcm, PROBE_DEV, SND_PCM_STREAM_CAPTURE, 0);
    if (s32_ret < 0)
    {
        printf("  ❌ snd_pcm_open(%s): %s\n", PROBE_DEV, snd_strerror(s32_ret));
        return NULL;
    }

    snd_pcm_hw_params_alloca(&phw);

    if (((s32_ret = snd_pcm_hw_params_any(ppcm, phw)) < 0) ||
        ((s32_ret = snd_pcm_hw_params_set_access(
              ppcm, phw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0) ||
        ((s32_ret = snd_pcm_hw_params_set_format(
              ppcm, phw, SND_PCM_FORMAT_S16_LE)) < 0) ||
        ((s32_ret = snd_pcm_hw_params_set_channels(
              ppcm, phw, PROBE_CHANNELS)) < 0) ||
        ((s32_ret = snd_pcm_hw_params_set_rate_near(
              ppcm, phw, &u32_rate, &s32_dir)) < 0) ||
        ((s32_ret = snd_pcm_hw_params_set_period_size_near(
              ppcm, phw, &u64_period, &s32_dir)) < 0) ||
        ((s32_ret = snd_pcm_hw_params_set_buffer_size_near(
              ppcm, phw, &u64_buffer)) < 0) ||
        ((s32_ret = snd_pcm_hw_params(ppcm, phw)) < 0))
    {
        printf("  ❌ hw_params 配置失败: %s\n", snd_strerror(s32_ret));
        snd_pcm_close(ppcm);
        return NULL;
    }

    /* ★ prepare + start 必须显式调用（实测不调则 readi 无数据）*/
    if ((s32_ret = snd_pcm_prepare(ppcm)) < 0)
    {
        printf("  ❌ snd_pcm_prepare: %s\n", snd_strerror(s32_ret));
        snd_pcm_close(ppcm);
        return NULL;
    }

    return ppcm;
}

/**
 * @brief 采集 seconds 秒，统计两个 slot 的底噪
 *
 * @param pi16_ml  出：slot0（左）统计
 * @param pi16_mr  出：slot1（右）统计
 */
static int32_t measure(snd_pcm_t *ppcm, double d_seconds,
                       probe_stat_t *pst_left, probe_stat_t *pst_right)
{
    int16_t        *pi16_raw;
    uint32_t        u32_periods;
    uint32_t        u32_i;
    uint64_t        u64_sum_sq_l = 0, u64_sum_sq_r = 0;
    int64_t         i64_sum_l = 0, i64_sum_r = 0;
    int32_t         s32_peak_l = 0, s32_peak_r = 0;
    uint64_t        u64_clip = 0;
    uint64_t        u64_zc_l = 0, u64_zc_r = 0;
    uint64_t        u64_n = 0;
    int16_t         i16_prev_l = 0, i16_prev_r = 0;
    int32_t         s32_prev_valid = 0;

    pi16_raw = (int16_t *)malloc((size_t)PROBE_PERIOD * PROBE_CHANNELS *
                                 sizeof(int16_t));
    if (NULL == pi16_raw)
    {
        printf("  ❌ malloc 失败\n");
        return -1;
    }

    /* ★ 丢弃【启动期】数据 —— 约 500ms
     *
     *   ⚠️ 原来只丢 10 次（200ms），实测不够：RV1126B 的 SAI 在
     *      `start()` 后约 500ms 才输出有效数据，前 300~500ms 读到全 0。
     *      而且原来【没检查返回值】—— 若 readi 失败，
     *      缓冲里是未初始化的脏数据（详见 dump 模式的长注释）。
     */
    {
        uint32_t u32_dropped = 0u;

        while (u32_dropped < 25u && 0 != g_s32_run)
        {
            snd_pcm_sframes_t s64_d = snd_pcm_readi(ppcm, pi16_raw,
                                                    PROBE_PERIOD);

            if (s64_d < 0)
            {
                (void)snd_pcm_recover(ppcm, (int)s64_d, 1);
                continue;      /* ★ 失败不计数，重试 */
            }
            u32_dropped++;
        }
        memset(pi16_raw, 0,
               (size_t)PROBE_PERIOD * PROBE_CHANNELS * sizeof(int16_t));
    }

    u32_periods = (uint32_t)(d_seconds * 1000.0 /
                             ((double)PROBE_PERIOD * 1000.0 /
                              (double)PROBE_RATE));

    for (u32_i = 0; u32_i < u32_periods && 0 != g_s32_run; u32_i++)
    {
        snd_pcm_sframes_t s64_got = snd_pcm_readi(ppcm, pi16_raw, PROBE_PERIOD);

        if (s64_got < 0)
        {
            /* ★ 用 recover 而不是放弃 —— xrun 在嵌入式是常态 */
            (void)snd_pcm_recover(ppcm, (int)s64_got, 1);
            continue;
        }

        {
            snd_pcm_sframes_t s64_j;

            for (s64_j = 0; s64_j < s64_got; s64_j++)
            {
                int16_t i16_l = pi16_raw[s64_j * 2 + 0];
                int16_t i16_r = pi16_raw[s64_j * 2 + 1];

                u64_sum_sq_l += (uint64_t)((int32_t)i16_l * i16_l);
                u64_sum_sq_r += (uint64_t)((int32_t)i16_r * i16_r);
                i64_sum_l    += i16_l;
                i64_sum_r    += i16_r;

                if (abs((int)i16_l) > s32_peak_l) { s32_peak_l = abs((int)i16_l); }
                if (abs((int)i16_r) > s32_peak_r) { s32_peak_r = abs((int)i16_r); }

                if ((32767 == i16_l) || (-32768 == i16_l) ||
                    (32767 == i16_r) || (-32768 == i16_r))
                {
                    u64_clip++;
                }

                /* ★ 过零率：能量相同时，过零越高 = 频率越高（"嘶嘶"就是高频）*/
                if (0 != s32_prev_valid)
                {
                    if (((i16_prev_l < 0) && (i16_l >= 0)) ||
                        ((i16_prev_l >= 0) && (i16_l < 0)))
                    {
                        u64_zc_l++;
                    }
                    if (((i16_prev_r < 0) && (i16_r >= 0)) ||
                        ((i16_prev_r >= 0) && (i16_r < 0)))
                    {
                        u64_zc_r++;
                    }
                }
                i16_prev_l = i16_l;
                i16_prev_r = i16_r;
                s32_prev_valid = 1;
                u64_n++;
            }
        }
    }

    free(pi16_raw);

    if (0 == u64_n)
    {
        printf("  ❌ 没采到数据\n");
        return -1;
    }

    /* ---- 汇总 —— 用【交流 RMS】（减掉 DC）★ 更接近听觉感受 ---- */
    {
        double d_mean_l = (double)i64_sum_l / (double)u64_n;
        double d_mean_r = (double)i64_sum_r / (double)u64_n;
        double d_ms_l = (double)u64_sum_sq_l / (double)u64_n - d_mean_l * d_mean_l;
        double d_ms_r = (double)u64_sum_sq_r / (double)u64_n - d_mean_r * d_mean_r;

        if (d_ms_l < 0.0) { d_ms_l = 0.0; }
        if (d_ms_r < 0.0) { d_ms_r = 0.0; }

        pst_left->d_rms       = sqrt(d_ms_l);
        pst_left->d_rms_dbfs  = to_dbfs(pst_left->d_rms);
        pst_left->s32_peak    = s32_peak_l;
        pst_left->d_peak_dbfs = to_dbfs((double)s32_peak_l);
        pst_left->d_dc        = d_mean_l;
        pst_left->u64_clipped = u64_clip;
        pst_left->u64_samples = u64_n;
        pst_left->u64_zc      = u64_zc_l;

        pst_right->d_rms       = sqrt(d_ms_r);
        pst_right->d_rms_dbfs  = to_dbfs(pst_right->d_rms);
        pst_right->s32_peak    = s32_peak_r;
        pst_right->d_peak_dbfs = to_dbfs((double)s32_peak_r);
        pst_right->d_dc        = d_mean_r;
        pst_right->u64_clipped = u64_clip;
        pst_right->u64_samples = u64_n;
        pst_right->u64_zc      = u64_zc_r;
    }

    return 0;
}

/* ============================ 模式 1：扫增益 ============================ */

/**
 * @brief 扫 PGA × 数字音量，输出底噪矩阵
 *
 * ★★ 这是本工具的核心 —— 用【底噪随增益的变化规律】
 *    判断噪声源在【模拟侧】还是【数字侧】。
 *
 * ── 怎么读这张表 ──
 *
 *   ① 若降 PGA 时底噪明显下降（~3dB/档，与 PGA 线性关系吻合）
 *      ⇒ 模拟前端噪声被 PGA 放大 → **降 PGA 是对的方向**
 *
 *   ② 若降数字音量时底噪下降，但降 PGA 影响小
 *      ⇒ 数字侧问题 → 调数字音量
 *
 *   ③ 若各档底噪都不变（被钉在某个电平）
 *      ⇒ 底噪来自 DAC/ADC 固有噪底或麦克风本身 → 需要降噪库
 */
static void mode_sweep(double d_secs_per_step)
{
    /* ★ PGA 取 14/12/10/8/6 —— 每档 3dB（实测），共 24dB 跨度 */
    static const int32_t as32_pga[] = { 14, 12, 10, 8, 6 };
    /* ★ 数字音量取 255(满) / 191(出厂) / 128 */
    static const long    al_vol[]   = { 255, 191, 128 };
    uint32_t u32_p, u32_v;
    snd_mixer_t *pst_mixer;

    printf("\n");
    print_sep();
    printf("  模式：扫增益（找底噪的来源）\n");
    print_sep();
    printf("  ⚠️ 请【保持安静】—— 本模式测的是纯底噪，不要说话/拍手\n");
    printf("  ⚠️ 每档 %.1f 秒，共 %u 档，预计 %.0f 秒\n",
           d_secs_per_step,
           (unsigned)(sizeof(as32_pga) / sizeof(as32_pga[0]) *
                      sizeof(al_vol) / sizeof(al_vol[0])),
           d_secs_per_step *
           (double)(sizeof(as32_pga) / sizeof(as32_pga[0]) *
                    sizeof(al_vol) / sizeof(al_vol[0])) + 5.0);
    printf("\n  准备中...\n");
    sleep(2);

    /* ★ 表头与前面各列【全用 ASCII】
     *
     *   ⚠️ 踩过：原来表头写中文，而中文在终端占【 2 列】，
     *      printf("%-12s") 却按【字符数】算宽度
     *      → 中文表头 + 数字数据必然错位，贴进文档也没法看。
     *   ★ 修法：中文只留在【最后一列】（说明列），前面全 ASCII。
     */
    printf("\n  %-4s %-5s | %-10s %-9s | %-10s %-9s | %-9s %-6s | %s\n",
           "PGA", "Vol", "ref_RMS", "ref_dBFS",
           "mic_RMS", "mic_dBFS", "peak_dBFS", "clip", "note");
    print_sep();

    for (u32_p = 0; u32_p < sizeof(as32_pga) / sizeof(as32_pga[0]); u32_p++)
    {
        for (u32_v = 0; u32_v < sizeof(al_vol) / sizeof(al_vol[0]); u32_v++)
        {
            snd_pcm_t    *ppcm;
            probe_stat_t  st_l, st_r;
            const char   *psz_note = "";

            memset(&st_l, 0, sizeof(st_l));
            memset(&st_r, 0, sizeof(st_r));

            /* ---- ① 先设增益（★ 必须在打开 PCM 之前）---- */
            pst_mixer = open_mixer();
            if (NULL == pst_mixer)
            {
                printf("  ❌ mixer 打开失败\n");
                return;
            }
            setup_base_routing(pst_mixer);
            (void)set_cap_vol(pst_mixer, "ADCL PGA", as32_pga[u32_p]);
            (void)set_cap_vol(pst_mixer, "ADCR PGA", as32_pga[u32_p]);
            (void)set_cap_vol(pst_mixer, "ADCL", al_vol[u32_v]);
            (void)set_cap_vol(pst_mixer, "ADCR", al_vol[u32_v]);
            snd_mixer_close(pst_mixer);

            /* ---- ② 打开并测量 ---- */
            ppcm = open_capture();
            if (NULL == ppcm)
            {
                printf("  %-4d %-5ld | open failed\n",
                       (int)as32_pga[u32_p], al_vol[u32_v]);
                continue;
            }
            (void)snd_pcm_start(ppcm);

            if (0 != measure(ppcm, d_secs_per_step, &st_l, &st_r))
            {
                snd_pcm_close(ppcm);
                continue;
            }
            snd_pcm_close(ppcm);

            /* ---- ③ 标注 ----
             *
             * ⚠️ 这里【不要】把噪音低写成"已可接受"——
             *    低增益下底噪当然低，但**信号也同步低了**，
             *    SNR 并没有改善。误标会把人引向"降增益就好了"的错结论。
             */
            if ((14 == as32_pga[u32_p]) && (255 == al_vol[u32_v]))
            {
                psz_note = "<== 当前默认（双满格）";
            }
            else if (st_r.u64_clipped > 0u)
            {
                psz_note = "CLIPPING!";
            }
            else if (st_r.d_rms_dbfs < -60.0)
            {
                psz_note = "noise<-60dBFS (信号同步降低, SNR 未变)";
            }

            printf("  %-4d %-5ld | %-10.1f %-9.1f | %-10.1f %-9.1f | "
                   "%-9.1f %-6lu | %s\n",
                   (int)as32_pga[u32_p], al_vol[u32_v],
                   st_l.d_rms, st_l.d_rms_dbfs,
                   st_r.d_rms, st_r.d_rms_dbfs,
                   st_r.d_peak_dbfs, (unsigned long)st_r.u64_clipped,
                   psz_note);
        }
    }

    print_sep();
    printf("\n  【怎么读这张表】\n");
    printf("   1) mic_RMS 应明显大于 ref_RMS（mic 在 slot1）—— 若不是，声道接反了\n");
    printf("   2) 看 noise 随 PGA 的斜率：\n");
    printf("        ~6dB / 2 档  => 噪声被 PGA 同比例放大 => 噪声源自【模拟前端】\n");
    printf("        几乎不动     => 噪声在 PGA 之后注入 => 数字域问题\n");
    printf("   3) 看 noise 随 Vol 的斜率（实测 ≈ 0.5 dB/count）：\n");
    printf("        若 noise 与 Vol 同步变化 => 噪声在【ADC 数字音量之前】\n");
    printf("        => 再次指向模拟域（数字/DMA 噪声不会跟着 ADC 音量变）\n");
    printf("\n  ⚠️⚠️ 【重要】这张表【不能】用来选\"最低底噪\"的增益！\n");
    printf("     低增益下底噪也低，是因为【信号被同步降低了】——\n");
    printf("     决定听感的是 SNR，而 SNR 与增益【基本无关】（见上面两条斜率）。\n");
    printf("     选增益要看【不削波的前提下尽量用满 ADC 量程】，\n");
    printf("     并看真正决定音质的 SNR —— 请用：%s snr 14 255\n", "audio_noise_probe");
}

/* ============================ 模式 2：声道定位 ============================ */

static void mode_chan(void)
{
    snd_mixer_t  *pst_mixer;
    snd_pcm_t    *ppcm;
    probe_stat_t  st_l, st_r;

    printf("\n");
    print_sep();
    printf("  模式：确认麦克风在哪个 slot\n");
    print_sep();
    printf("  ⚠️ 请【对着麦克风正常说话】（这句要说！）\n");
    sleep(3);
    printf("  采集中（1 秒）...\n");

    pst_mixer = open_mixer();
    if (NULL == pst_mixer)
    {
        return;
    }
    setup_base_routing(pst_mixer);
    (void)set_cap_vol(pst_mixer, "ADCL PGA", 14);
    (void)set_cap_vol(pst_mixer, "ADCR PGA", 14);
    (void)set_cap_vol(pst_mixer, "ADCL", 255);
    (void)set_cap_vol(pst_mixer, "ADCR", 255);
    snd_mixer_close(pst_mixer);

    ppcm = open_capture();
    if (NULL == ppcm)
    {
        return;
    }
    (void)snd_pcm_start(ppcm);
    if (0 != measure(ppcm, 1.0, &st_l, &st_r))
    {
        snd_pcm_close(ppcm);
        return;
    }
    snd_pcm_close(ppcm);

    printf("\n  slot0(左): RMS %8.1f  (%.1f dBFS)  峰值 %6d\n",
           st_l.d_rms, st_l.d_rms_dbfs, st_l.s32_peak);
    printf("  slot1(右): RMS %8.1f  (%.1f dBFS)  峰值 %6d\n",
           st_r.d_rms, st_r.d_rms_dbfs, st_r.s32_peak);
    printf("\n");
    if (st_r.d_rms > st_l.d_rms * 2.0)
    {
        printf("  ✅ 麦克风在 slot1（右）—— 与代码 AUDIO_CAP_MIC_SLOT=%d 一致\n",
               PROBE_MIC_SLOT);
    }
    else if (st_l.d_rms > st_r.d_rms * 2.0)
    {
        printf("  ❌ 麦克风在 slot0（左）！代码写的是 slot1 —— 取错声道了\n");
        printf("     症状就是\"只有底噪\"（因为 slot0 只有噪声没有信号）\n");
    }
    else
    {
        printf("  ⚠️ 两声道差别不大（%.2f 倍）—— 请确认刚才真的说话了\n",
               st_r.d_rms / (st_l.d_rms > 1.0 ? st_l.d_rms : 1.0));
    }
}

/* ============================ 模式 3：单点 + 过零分析 ============================ */

static void mode_point(int32_t s32_pga, long l_vol)
{
    snd_mixer_t  *pst_mixer;
    snd_pcm_t    *ppcm;
    probe_stat_t  st_l, st_r;
    double        d_zc_hz;

    printf("\n");
    print_sep();
    printf("  模式：PGA=%d 音量=%ld 的底噪（含频谱线索）\n", (int)s32_pga, l_vol);
    print_sep();
    printf("  ⚠️ 保持安静，采 2 秒...\n");

    pst_mixer = open_mixer();
    if (NULL == pst_mixer) { return; }
    setup_base_routing(pst_mixer);
    (void)set_cap_vol(pst_mixer, "ADCL PGA", (long)s32_pga);
    (void)set_cap_vol(pst_mixer, "ADCR PGA", (long)s32_pga);
    (void)set_cap_vol(pst_mixer, "ADCL", l_vol);
    (void)set_cap_vol(pst_mixer, "ADCR", l_vol);
    snd_mixer_close(pst_mixer);

    ppcm = open_capture();
    if (NULL == ppcm) { return; }
    (void)snd_pcm_start(ppcm);
    if (0 != measure(ppcm, 2.0, &st_l, &st_r)) { snd_pcm_close(ppcm); return; }
    snd_pcm_close(ppcm);

    /* ★ 过零率 → 估算噪声主频：
     *   过零率(次/秒) / 2 ≈ 主频(Hz)（对正弦而言）
     *   ⚠️ 这只是【粗略线索】，不是真频谱分析 —— 但它足以区分
     *      低频哼声(50/100Hz) 与 高频嘶嘶(>2kHz) */
    d_zc_hz = (double)st_r.u64_zc / 2.0 / 2.0;   /* /2 秒，/2 半周期 */

    printf("\n  麦克风 slot (slot%d):\n", PROBE_MIC_SLOT);
    printf("    RMS            : %8.1f  (%.1f dBFS)\n",
           st_r.d_rms, st_r.d_rms_dbfs);
    printf("    峰值           : %8d  (%.1f dBFS)\n",
           st_r.s32_peak, st_r.d_peak_dbfs);
    printf("    DC 偏置        : %8.2f  %s\n", st_r.d_dc,
           (fabs(st_r.d_dc) > 100.0) ? "⚠️ 偏大（codec DC offset）" : "（正常）✓");
    printf("    削波样本       : %8lu\n", (unsigned long)st_r.u64_clipped);
    printf("    ★ 噪声主频估算 : %8.0f Hz  %s\n", d_zc_hz,
           (d_zc_hz < 300.0)   ? "→ 低频（哼声/接地，降噪库无效）" :
           (d_zc_hz < 2000.0)  ? "→ 中频（可能是指向性噪声）" :
                                 "→ 高频（\"嘶嘶\"声，降噪库有效）");

    if (st_r.d_rms_dbfs > -45.0)
    {
        printf("\n  ⚠️ 底噪 %.1f dBFS —— 高于 −45dBFS，人耳【明显可闻】\n",
               st_r.d_rms_dbfs);
    }
    else if (st_r.d_rms_dbfs > -60.0)
    {
        printf("\n  ⚠️ 底噪 %.1f dBFS —— 介于 −60~−45，安静环境下【可闻】\n",
               st_r.d_rms_dbfs);
    }
    else
    {
        printf("\n  ✅ 底噪 %.1f dBFS —— 低于 −60dBFS，基本【不可闻】\n",
               st_r.d_rms_dbfs);
    }
}

/* ============================ 模式 4：ALC 对比 ============================ */

static void mode_alc(double d_secs)
{
    static const char *apsz_mode[] = { "ALC OFF",
                                       "ALC ON" };
    uint32_t u32_i;

    printf("\n");
    print_sep();
    printf("  模式：ALC 开/关对比\n");
    print_sep();
    printf("  ★ ALC = 自动电平控制，它会在安静时【把底噪拉上来】\n");
    printf("    → 若开 ALC 后底噪变大，说明 ALC 是罪魁之一\n");
    printf("  ⚠️ 保持安静，每档 %.1f 秒\n\n", d_secs);

    for (u32_i = 0; u32_i < 2u; u32_i++)
    {
        snd_mixer_t  *pst_mixer = open_mixer();
        snd_pcm_t    *ppcm;
        probe_stat_t  st_l, st_r;
        int32_t       s32_ret;

        if (NULL == pst_mixer) { return; }
        setup_base_routing(pst_mixer);
        (void)set_cap_vol(pst_mixer, "ADCL PGA", 14);
        (void)set_cap_vol(pst_mixer, "ADCR PGA", 14);
        (void)set_cap_vol(pst_mixer, "ADCL", 255);
        (void)set_cap_vol(pst_mixer, "ADCR", 255);
        s32_ret = set_enum_by_name(pst_mixer, "ALC", apsz_mode[u32_i]);
        snd_mixer_close(pst_mixer);

        if (0 != s32_ret)
        {
            printf("  档 %u: ⚠️ 设置 ALC=%s 失败（控件可能不存在）\n",
                   u32_i, apsz_mode[u32_i]);
            continue;
        }

        ppcm = open_capture();
        if (NULL == ppcm) { continue; }
        (void)snd_pcm_start(ppcm);
        if (0 != measure(ppcm, d_secs, &st_l, &st_r))
        {
            snd_pcm_close(ppcm);
            continue;
        }
        snd_pcm_close(ppcm);

        printf("  %-8s │ slot0 %8.1f (%.1f dBFS) │ slot1 %8.1f (%.1f dBFS)\n",
               apsz_mode[u32_i],
               st_l.d_rms, st_l.d_rms_dbfs,
               st_r.d_rms, st_r.d_rms_dbfs);
    }
}

/* ============================ 模式 5：SNR 测量 ============================ */

/** 升序比较（给 qsort 用）*/
static int32_t cmp_double_asc(const void *pv_a, const void *pv_b)
{
    double d_a = *(const double *)pv_a;
    double d_b = *(const double *)pv_b;

    if (d_a < d_b) { return -1; }
    if (d_a > d_b) { return  1; }
    return 0;
}

/** 取分位数（输入必须已排序）*/
static double pct_of(const double *pd_sorted, uint32_t u32_n, double d_pct)
{
    uint32_t u32_i;

    if (0u == u32_n) { return -120.0; }
    u32_i = (uint32_t)(d_pct * (double)(u32_n - 1u) + 0.5);
    if (u32_i >= u32_n) { u32_i = u32_n - 1u; }
    return pd_sorted[u32_i];
}

/**
 * @brief 用【分位数】分离"噪声底"与"语音电平"，估算 SNR
 *
 * ★★ 为什么用分位数，而不是"先录安静、再录说话"：
 *
 *   分两次测，就必须保证两次之间增益 / 环境 / 说话距离**完全一致**，
 *   否则测到的是"两次实验的差异"，而不是 SNR。
 *   而且要人工卡时间点，极易测错。
 *
 *   ★ 一次连续采集 + 分位数，可以自动分离：
 *     · 自然说话会有停顿 → 停顿段的短时电平 = 噪声底
 *     · 说话段的短时电平     = 信号
 *     · p05 作噪声底、p95 作语音电平 —— 对偶尔的咳嗽/拍手不敏感
 *
 *   ⚠️ 前提：【必须真的说话并且有停顿】。
 *      一直说话 → p05 也是语音，SNR 被严重低估；
 *      一直不吭声 → p95 也是噪声，SNR 被严重高估。
 *      所以下面会打印"语音活跃比例"供交叉验证。
 *
 *   ★★ 这个数字为什么要紧：
 *      它直接决定"要不要上降噪库"——
 *        SNR ≥ 35dB → 别动，听不出底噪
 *        SNR 25~35  → 勉强，安静时才可闻
 *        SNR 18~25  → 明显可闻（"嘶嘶"声），**需要 NS**
 *        SNR < 18   → 必须处理（NS + 查硬件）
 */
static void mode_snr(int32_t s32_pga, long l_vol, double d_secs)
{
    snd_mixer_t *pst_mixer;
    snd_pcm_t   *ppcm;
    int16_t     *pi16_raw = NULL;
    double      *pd_mic   = NULL;
    double      *pd_ref   = NULL;
    uint32_t     u32_frames;
    uint32_t     u32_i;
    uint32_t     u32_n = 0u;
    uint64_t     u64_clip = 0u;
    int32_t      s32_peak = 0;

    printf("\n");
    print_sep();
    printf("  模式：SNR 测量（PGA=%d  Vol=%ld  采集 %.0f 秒）\n",
           (int)s32_pga, l_vol, d_secs);
    print_sep();
    printf("\n  ★ 请【自然地说话，并留出停顿】——\n");
    printf("     说的部分 → 估【语音电平】\n");
    printf("     停的部分 → 估【噪声底】\n");
    printf("     ⚠️ 一直说不停 → 测不出噪声底；一直不说 → 测不出语音电平\n");
    printf("\n  3 秒后开始（请准备好）...\n");
    sleep(3);
    printf("  ▶ 开始！请说话（%.0f 秒）...\n", d_secs);

    /* ---- ① 设增益（★ 必须在打开 PCM 之前）---- */
    pst_mixer = open_mixer();
    if (NULL == pst_mixer) { return; }
    setup_base_routing(pst_mixer);
    (void)set_cap_vol(pst_mixer, "ADCL PGA", (long)s32_pga);
    (void)set_cap_vol(pst_mixer, "ADCR PGA", (long)s32_pga);
    (void)set_cap_vol(pst_mixer, "ADCL", l_vol);
    (void)set_cap_vol(pst_mixer, "ADCR", l_vol);
    snd_mixer_close(pst_mixer);

    /* ---- ② 采集并逐帧算短期电平 ---- */
    ppcm = open_capture();
    if (NULL == ppcm) { return; }

    u32_frames = (uint32_t)(d_secs * 50.0);     /* 20ms 帧 -> 50 帧/秒 */
    pi16_raw = (int16_t *)malloc((size_t)PROBE_PERIOD * PROBE_CHANNELS *
                                 sizeof(int16_t));
    pd_mic   = (double *)malloc((size_t)u32_frames * sizeof(double));
    pd_ref   = (double *)malloc((size_t)u32_frames * sizeof(double));

    if ((NULL == pi16_raw) || (NULL == pd_mic) || (NULL == pd_ref))
    {
        printf("  ❌ 内存分配失败\n");
        goto done;
    }

    (void)snd_pcm_start(ppcm);

    /* ★ 丢弃启动期（★ 同 dump 模式：约 500ms 才出有效数据）*/
    {
        uint32_t u32_dropped = 0u;

        while (u32_dropped < 25u && 0 != g_s32_run)
        {
            snd_pcm_sframes_t s64_d = snd_pcm_readi(ppcm, pi16_raw,
                                                    PROBE_PERIOD);

            if (s64_d < 0)
            {
                (void)snd_pcm_recover(ppcm, (int)s64_d, 1);
                continue;
            }
            u32_dropped++;
        }
        memset(pi16_raw, 0,
               (size_t)PROBE_PERIOD * PROBE_CHANNELS * sizeof(int16_t));
    }

    for (u32_i = 0u; u32_i < u32_frames; u32_i++)
    {
        snd_pcm_sframes_t s64_got = snd_pcm_readi(ppcm, pi16_raw, PROBE_PERIOD);

        if (s64_got < 0)
        {
            (void)snd_pcm_recover(ppcm, (int)s64_got, 1);
            continue;
        }

        {
            snd_pcm_sframes_t s64_j;
            double d_sum_l = 0.0, d_sum_r = 0.0;
            double d_sq_l  = 0.0, d_sq_r  = 0.0;

            for (s64_j = 0; s64_j < s64_got; s64_j++)
            {
                int16_t i16_l = pi16_raw[s64_j * 2 + 0];
                int16_t i16_r = pi16_raw[s64_j * 2 + 1];

                d_sum_l += (double)i16_l;
                d_sum_r += (double)i16_r;
                d_sq_l  += (double)((int32_t)i16_l * i16_l);
                d_sq_r  += (double)((int32_t)i16_r * i16_r);

                if (abs((int)i16_r) > s32_peak) { s32_peak = abs((int)i16_r); }
                if ((32767 == i16_r) || (-32768 == i16_r))
                {
                    u64_clip++;
                }
            }

            if (s64_got > 0)
            {
                double d_n   = (double)s64_got;
                double d_ml  = d_sum_l / d_n;
                double d_mr  = d_sum_r / d_n;
                double d_vs_l = d_sq_l / d_n - d_ml * d_ml;   /* AC 方差 */
                double d_vs_r = d_sq_r / d_n - d_mr * d_mr;

                if (d_vs_l < 0.0) { d_vs_l = 0.0; }
                if (d_vs_r < 0.0) { d_vs_r = 0.0; }

                pd_ref[u32_n] = to_dbfs(sqrt(d_vs_l));
                pd_mic[u32_n] = to_dbfs(sqrt(d_vs_r));
                u32_n++;
            }
        }
    }

    if (u32_n < 20u)
    {
        printf("  ❌ 有效帧太少（%u）—— 采集是否失败？\n", (unsigned)u32_n);
        goto done;
    }

    /* ---- ③ 排序求分位 ---- */
    qsort(pd_mic, (size_t)u32_n, sizeof(double), cmp_double_asc);
    qsort(pd_ref, (size_t)u32_n, sizeof(double), cmp_double_asc);

    {
        double d_noise  = pct_of(pd_mic, u32_n, 0.05);
        double d_p25    = pct_of(pd_mic, u32_n, 0.25);
        double d_med    = pct_of(pd_mic, u32_n, 0.50);
        double d_p75    = pct_of(pd_mic, u32_n, 0.75);
        double d_speech = pct_of(pd_mic, u32_n, 0.95);
        double d_snr    = d_speech - d_noise;
        double d_snr_robust = d_p75 - d_noise;   /* ★ 更保守的估计 */
        uint32_t u32_active = 0u;
        uint32_t u32_k;
        double   d_peak_dbfs = to_dbfs((double)s32_peak);

        for (u32_k = 0u; u32_k < u32_n; u32_k++)
        {
            if ((pd_mic[u32_k] - d_noise) > 6.0)
            {
                u32_active++;
            }
        }

        printf("\n");
        print_sep();
        printf("  结果\n");
        print_sep();
        printf("  mic 电平分布（%u 帧 / %.1f 秒）:\n",
               (unsigned)u32_n, (double)u32_n / 50.0);
        printf("    p05 (噪声底) : %8.1f dBFS\n", d_noise);
        printf("    p25          : %8.1f dBFS\n", d_p25);
        printf("    p50 (中位)   : %8.1f dBFS\n", d_med);
        printf("    p75 (强语音) : %8.1f dBFS\n", d_p75);
        printf("    p95 (语音峰) : %8.1f dBFS\n", d_speech);
        printf("    ref(p05)     : %8.1f dBFS  (slot0, 应明显更低)\n",
               pct_of(pd_ref, u32_n, 0.05));
        printf("\n    峰值         : %8.1f dBFS\n", d_peak_dbfs);
        printf("    削波样本     : %8lu  %s\n", (unsigned long)u64_clip,
               (u64_clip > 0u) ? "<== 增益过高！" : "（无）OK");
        printf("    语音活跃比例 : %8.1f %%   %s\n",
               100.0 * (double)u32_active / (double)u32_n,
               (u32_active * 100u / u32_n < 10u) ? "<== 太低，SNR 不可信（请多说话）" :
               (u32_active * 100u / u32_n > 85u) ? "<== 太高，噪声底偏高（请留停顿）" :
                                                   "（合理）OK");

        printf("\n");
        print_sep();
        printf("  ★ SNR = p95 - p05 = %.1f dB\n", d_snr);
        printf("  ★ SNR(保守, p75-p05) = %.1f dB\n", d_snr_robust);
        print_sep();

        printf("\n  判读（以保守值为准）:\n");
        if (d_snr_robust >= 35.0)
        {
            printf("    >= 35 dB  → 很好，听不出底噪。不需要 NS。\n");
        }
        else if (d_snr_robust >= 25.0)
        {
            printf("    25~35 dB  → 可接受，安静环境下才可闻。\n");
            printf("                可以先调增益，NS 可选。\n");
        }
        else if (d_snr_robust >= 18.0)
        {
            printf("    18~25 dB  → **明显可闻**（\"嘶嘶\"声）。\n");
            printf("                ⇒ 建议上 NS（SpeexDSP，见下方）\n");
        }
        else
        {
            printf("    < 18 dB   → 很差。**必须处理**：\n");
            printf("                ① 先查硬件（麦克风、接线、屏蔽、地）\n");
            printf("                ② 再上 NS —— 但 NS 也救不了 10dB 的信噪比\n");
        }

        printf("\n  ⚠️ 注意比较不同增益下的 SNR：\n");
        printf("     若各增益 SNR 基本一致  => 模拟前端受限，\n");
        printf("        降增益/调音量都【改不了】音质，只能靠 NS。\n");
        printf("     若高 PGA 下 SNR 明显更好 => 是 ADC 量化受限，\n");
        printf("        应加大 PGA 并压低数字音量。\n");

        if (u64_clip > 0u)
        {
            printf("\n  ❗ 本次有削波 —— 该增益不可用（先降 Vol 或 PGA）。\n");
        }
    }

done:
    free(pd_ref);
    free(pd_mic);
    free(pi16_raw);
    if (NULL != ppcm) { snd_pcm_close(ppcm); }
}

/* ============================ 模式 6：原始 PCM 录制 ============================ */

/**
 * @brief 一次说话，在【多档增益】下连续录原始 PCM
 *
 * ★★ 为什么要把多档增益做在【一次运行】里：
 *
 *   分几次跑，用户就得反复说话 —— 而人的音量、距离、角度
 *   **每次都不同**，那样测到的差异里混着"两次说话不一致"，
 *   无法归因到增益。
 *
 *   一次跑完 + 请用户"持续说话不停"，各档之间**唯一变量就是增益**。
 *
 * ---- 为什么要录原始 PCM，而不在板子上直接算 ----
 *
 *   ⚠️ 板子上能做的只有 RMS / 峰值 / 过零率。
 *     而本工具早先的过零率估算给出了 **639 Hz**（中频），
 *     但用户的口述是"嘶嘶声"（高频）—— **两者矛盾**。
 *     过零率对**宽带噪声**本来就不可靠（它偏重能量最大的分量）。
 *
 *   ★ 要真正知道噪声是"低频哼声"还是"宽带嘶嘶"，
 *     必须看【频谱】。而板子上没 numpy/scipy。
 *   ⇒ 录 PCM 下来，在主机上用 FFT 分析 —— 又快又准。
 *
 * ---- 输出文件格式（★ 主机侧分析器必须知道）----
 *
 *   原始 interleaved S16_LE，**立体声不分流**（便于对比两个 slot）
 *       采样率 16000 Hz，2 声道，16 bit 小端
 *       帧字节数 = 样本数 × 4
 *
 *   ★ 写到 /tmp（tmpfs）而不是 /userdata ——
 *     /userdata 是无日志 ext4，强杀时易损坏（见问题 #16）；
 *     而这些文件是临时产物，本来就该放 tmpfs。
 *
 * ⚠️ 本模式【只读不写】声卡（不打开 playback），不会让板子出声。
 */
static void mode_dumpseq(double d_secs_each, const char *psz_prefix)
{
    static const int32_t as32_pga[] = { 14, 10, 6 };
    static const long    l_vol      = 255;
    const uint32_t       u32_cnt = (uint32_t)(sizeof(as32_pga) /
                                              sizeof(as32_pga[0]));
    uint32_t u32_i;

    printf("\n");
    print_sep();
    printf("  模式：多档增益原始 PCM 录制（主机侧 FFT 分析用）\n");
    print_sep();
    printf("  PGA 档位 : ");
    for (u32_i = 0u; u32_i < u32_cnt; u32_i++)
    {
        printf("%d%s", (int)as32_pga[u32_i],
               (u32_i + 1u < u32_cnt) ? " / " : "");
    }
    printf("   (Vol=%ld)\n", l_vol);
    printf("  每档 %.1f 秒，共约 %.0f 秒\n",
           d_secs_each, d_secs_each * (double)u32_cnt + 6.0);
    printf("  输出 : %s_pga<PGA>.pcm\n", psz_prefix);
    printf("         raw S16_LE, %u Hz, %u ch\n", PROBE_RATE, PROBE_CHANNELS);
    printf("\n  ★★ 请【持续说话，并不时停顿】\n");
    printf("     从 3 秒后开始，一直说到所有档位结束（中途不要长停）\n");
    printf("     这样各档之间唯一的变化就是【增益】\n");
    printf("\n  3 秒后开始...\n");
    sleep(3);

    for (u32_i = 0u; u32_i < u32_cnt; u32_i++)
    {
        snd_mixer_t *pst_mixer;
        snd_pcm_t   *ppcm;
        char         asz_path[256];
        FILE        *pst_f;
        int16_t     *pi16_raw;
        uint32_t     u32_periods;
        uint32_t     u32_k;
        uint64_t     u64_written = 0u;

        /* ---- ① 设增益（★ 必须在打开 PCM 之前）---- */
        pst_mixer = open_mixer();
        if (NULL == pst_mixer)
        {
            printf("  ❌ mixer 打开失败，中止\n");
            return;
        }
        setup_base_routing(pst_mixer);
        (void)set_cap_vol(pst_mixer, "ADCL PGA", (long)as32_pga[u32_i]);
        (void)set_cap_vol(pst_mixer, "ADCR PGA", (long)as32_pga[u32_i]);
        (void)set_cap_vol(pst_mixer, "ADCL", l_vol);
        (void)set_cap_vol(pst_mixer, "ADCR", l_vol);
        snd_mixer_close(pst_mixer);

        /* ---- ② 打开采集 ---- */
        ppcm = open_capture();
        if (NULL == ppcm)
        {
            printf("  [%u/%u] PGA=%d ❌ 采集打开失败\n",
                   u32_i + 1u, u32_cnt, (int)as32_pga[u32_i]);
            continue;
        }

        (void)snprintf(asz_path, sizeof(asz_path), "%s_pga%d.pcm",
                       psz_prefix, (int)as32_pga[u32_i]);

        pst_f = fopen(asz_path, "wb");
        if (NULL == pst_f)
        {
            printf("  ❌ 无法写入 %s\n", asz_path);
            snd_pcm_close(ppcm);
            continue;
        }

        pi16_raw = (int16_t *)malloc((size_t)PROBE_PERIOD *
                                     PROBE_CHANNELS * sizeof(int16_t));
        if (NULL == pi16_raw)
        {
            printf("  ❌ malloc 失败\n");
            (void)fclose(pst_f);
            snd_pcm_close(ppcm);
            continue;
        }

        (void)snd_pcm_start(ppcm);

        /* ================================================================
         * ★★★ 丢弃前 200ms —— 但必须【真的丢完】
         *
         * ⚠️⚠️ 这里踩过一个坑（实测发现）：
         *
         *    原来写的是：
         *        for (k = 0; k < 10; k++) {
         *            snd_pcm_readi(ppcm, pi16_raw, PROBE_PERIOD);
         *        }
         *      —— 读10次就以为"丢完了"。
         *
         *    ★ 但实测录出来的文件【前 15 个窗（300ms）全是 0】！
         *      原因：RV1126B 的 SAI/codec 在 `start()` 之后
         *      大约需要 **500ms** 才真正输出有效数据 ——
         *      前 300~500ms 读回来的是【全零】。
         *
         *      这本身不是 bug（是硬件启动特性），
         *      但**没检查返回值**就很危险：
         *      若 readi 失败/返回 0，pi16_raw 里是【未初始化的栈脏数据】
         *      → fwrite 把脏数据当成"录音"写进文件
         *      → 分析时得到完全错误的结论（实测得到 SNR=57dB 的假象）。
         *
         * ---- 修法 ----
         *  ① 丢更多（500ms = 25 个周期）以覆盖硬件唤醒期
         *  ② **检查返回值** —— 失败就重试，成功才计数
         *  ③ 每次都 `memset` 清零 ——
         *     即使真的读到 0，也保证写出去的是【已知的 0】而非脏内存
         *
         *   ★ 主机侧 analyze_noise.py 也会自动检测并跳过前导静音作为二道防线。
         * ================================================================ */
        {
            uint32_t u32_dropped = 0u;

            while (u32_dropped < 25u && 0 != g_s32_run)
            {
                snd_pcm_sframes_t s64_d = snd_pcm_readi(ppcm, pi16_raw,
                                                        PROBE_PERIOD);

                if (s64_d < 0)
                {
                    (void)snd_pcm_recover(ppcm, (int)s64_d, 1);
                    continue;      /* ★ 失败不计数，重试 */
                }
                u32_dropped++;
            }

            /* ★ 开始正式录之前清零 —— 保证缓冲区内容是已知的 */
            memset(pi16_raw, 0,
                   (size_t)PROBE_PERIOD * PROBE_CHANNELS * sizeof(int16_t));
        }

        printf("\n  ▶ [%u/%u] PGA=%-2d  —— 请说话！（%.0f 秒）\n",
               u32_i + 1u, u32_cnt, (int)as32_pga[u32_i], d_secs_each);

        u32_periods = (uint32_t)(d_secs_each * 1000.0 /
                                 ((double)PROBE_PERIOD * 1000.0 /
                                  (double)PROBE_RATE));

        for (u32_k = 0u; u32_k < u32_periods && 0 != g_s32_run; u32_k++)
        {
            snd_pcm_sframes_t s64_got = snd_pcm_readi(ppcm, pi16_raw,
                                                     PROBE_PERIOD);

            if (s64_got <= 0)
            {
                /* ★ 用 recover 而不是放弃 —— xrun 在嵌入式是常态 */
                (void)snd_pcm_recover(ppcm, (int)s64_got, 1);
                continue;
            }

            if (fwrite(pi16_raw, sizeof(int16_t) * PROBE_CHANNELS,
                       (size_t)s64_got, pst_f) != (size_t)s64_got)
            {
                printf("  ❌ 写文件失败\n");
                break;
            }
            u64_written += (uint64_t)s64_got;
        }

        free(pi16_raw);
        (void)fclose(pst_f);
        snd_pcm_close(ppcm);

        printf("  ✔ [%u/%u] 已写 %s  （%lu 帧，%.1f 秒）\n",
               u32_i + 1u, u32_cnt, asz_path,
               (unsigned long)u64_written,
               (double)u64_written / (double)PROBE_RATE);
    }

    print_sep();
    printf("\n  完成。把文件拉到主机分析：\n");
    printf("    for f in %s_pga*.pcm; do adb pull \"$f\" . ; done\n", psz_prefix);
    printf("    python3 tools/audio/analyze_noise.py <文件>\n");
}

/* ============================ 模式 7：纯静音录制 ============================ */

/**
 * @brief 安静环境下，【一次运行】录完所有增益档
 *
 * ★★★ 为什么必须有这个模式（这是本轮最关键的一次测量）
 *
 *   之前的 `snr` 模式靠"说话 + 停顿"来分离信号与噪声，
 *   但那有个**根本缺陷**：
 *
 *     · "停顿"只是词间空隙，**不是真静音** ——
 *       而且说话时麦克风处于【近场】，低频会被近场效应抬高
 *     · 所以从"说话录音"里挑出的"安静窗"，
 *       挑到的其实是"说话声的低频残留"，
 *       而不是设备本身的底噪
 *
 *   ⚠️ 实测后果（我踩过）：分析显示"20-100Hz 占 46.7%、
 *      加高通反而让 SNR 变差" → 据此推断"噪声与语音同形 →
 *      指向环境噪声"。**但这个推断建立在一个坏前提上**：
 *      那些"安静窗"根本不是安静。
 *
 *   ★★ 正确的做法：**在确认安静的环境里，只录噪声，不说话。**
 *      这样拿到的就是**设备自身底噪**的纯净样本：
 *
 *        · 若此时仍有 −23dBFS 底噪 + 47% 低频
 *          ⇒ 是**设备/电路**问题（环境噪声被排除）
 *        · 若此时底噪很低（如 −60dBFS）
 *          ⇒ 之前测到的是**环境噪声**（我原来的推断成立）
 *
 *   ★ 为什么一次运行录完所有档：
 *      分几次跑，环境可能变化（空调启停、有人走动）；
 *      一次连续录完，各档之间**唯一变量就是增益**。
 *
 * ---- 怎么确认"真的安静" ----
 *   程序会给出每档的**零样本比例**和**绝对电平**。
 *   若某档出现大量零样本 → 说明采集有异常（不是"安静"）。
 *
 * ⚠️ 本模式【只读不写】声卡（不打开 playback），不会让板子出声。
 */
static void mode_quiet(double d_secs_each, const char *psz_prefix)
{
    static const int32_t as32_pga[] = { 14, 12, 10, 8, 6 };
    static const long    l_vol      = 255;
    const uint32_t u32_cnt = (uint32_t)(sizeof(as32_pga) /
                                         sizeof(as32_pga[0]));
    uint32_t u32_i;

    printf("\n");
    print_sep();
    printf("  模式：纯静音录制（★ 不要说话，保持安静）\n");
    print_sep();
    printf("  PGA 档位 : ");
    for (u32_i = 0u; u32_i < u32_cnt; u32_i++)
    {
        printf("%d%s", (int)as32_pga[u32_i],
               (u32_i + 1u < u32_cnt) ? " / " : "");
    }
    printf("   (Vol=%ld)\n", l_vol);
    printf("  每档 %.1f 秒，共约 %.0f 秒\n",
           d_secs_each, d_secs_each * (double)u32_cnt + 8.0);
    printf("  输出 : %s_quiet_pga<PGA>.pcm\n", psz_prefix);
    printf("         raw S16_LE, %u Hz, %u ch\n", PROBE_RATE, PROBE_CHANNELS);
    printf("\n  ★★★ 请【保持绝对安静】—— 不要说话、不要敲键盘、不要动线缆\n");
    printf("       （键盘敲击声会被麦克风明显拾取，污染测量）\n");
    printf("\n  5 秒后开始...\n");
    sleep(5);

    for (u32_i = 0u; u32_i < u32_cnt; u32_i++)
    {
        snd_mixer_t *pst_mixer;
        snd_pcm_t   *ppcm;
        char         asz_path[256];
        FILE        *pst_f;
        int16_t     *pi16_raw;
        uint32_t     u32_periods;
        uint32_t     u32_k;
        uint64_t     u64_written = 0u;
        uint64_t     u64_zero    = 0u;
        int32_t      s32_peak    = 0;

        /* ---- ① 设增益（★ 必须在打开 PCM 之前）---- */
        pst_mixer = open_mixer();
        if (NULL == pst_mixer)
        {
            printf("  ❌ mixer 打开失败，中止\n");
            return;
        }
        setup_base_routing(pst_mixer);
        (void)set_cap_vol(pst_mixer, "ADCL PGA", (long)as32_pga[u32_i]);
        (void)set_cap_vol(pst_mixer, "ADCR PGA", (long)as32_pga[u32_i]);
        (void)set_cap_vol(pst_mixer, "ADCL", l_vol);
        (void)set_cap_vol(pst_mixer, "ADCR", l_vol);
        snd_mixer_close(pst_mixer);

        /* ---- ② 打开采集 ---- */
        ppcm = open_capture();
        if (NULL == ppcm)
        {
            printf("  [%u/%u] PGA=%d ❌ 采集打开失败\n",
                   u32_i + 1u, u32_cnt, (int)as32_pga[u32_i]);
            continue;
        }

        (void)snprintf(asz_path, sizeof(asz_path), "%s_quiet_pga%d.pcm",
                       psz_prefix, (int)as32_pga[u32_i]);

        pst_f = fopen(asz_path, "wb");
        if (NULL == pst_f)
        {
            printf("  ❌ 无法写入 %s\n", asz_path);
            snd_pcm_close(ppcm);
            continue;
        }

        pi16_raw = (int16_t *)malloc((size_t)PROBE_PERIOD *
                                     PROBE_CHANNELS * sizeof(int16_t));
        if (NULL == pi16_raw)
        {
            printf("  ❌ malloc 失败\n");
            (void)fclose(pst_f);
            snd_pcm_close(ppcm);
            continue;
        }

        (void)snd_pcm_start(ppcm);

        /* ★ 丢弃启动期（约 500ms）—— 详见 dump 模式的长注释 */
        {
            uint32_t u32_dropped = 0u;

            while (u32_dropped < 25u && 0 != g_s32_run)
            {
                snd_pcm_sframes_t s64_d = snd_pcm_readi(ppcm, pi16_raw,
                                                        PROBE_PERIOD);

                if (s64_d < 0)
                {
                    (void)snd_pcm_recover(ppcm, (int)s64_d, 1);
                    continue;
                }
                u32_dropped++;
            }
            memset(pi16_raw, 0,
                   (size_t)PROBE_PERIOD * PROBE_CHANNELS * sizeof(int16_t));
        }

        printf("\n  ▶ [%u/%u] PGA=%-2d  —— 保持安静！（%.0f 秒）\n",
               u32_i + 1u, u32_cnt, (int)as32_pga[u32_i], d_secs_each);

        u32_periods = (uint32_t)(d_secs_each * 1000.0 /
                                 ((double)PROBE_PERIOD * 1000.0 /
                                  (double)PROBE_RATE));

        for (u32_k = 0u; u32_k < u32_periods && 0 != g_s32_run; u32_k++)
        {
            snd_pcm_sframes_t s64_got = snd_pcm_readi(ppcm, pi16_raw,
                                                     PROBE_PERIOD);

            if (s64_got <= 0)
            {
                (void)snd_pcm_recover(ppcm, (int)s64_got, 1);
                continue;
            }

            /* ★ 顺便统计零样本与峰值 —— 用于事后校验这段是不是真的有效 */
            {
                snd_pcm_sframes_t s64_j;

                for (s64_j = 0; s64_j < s64_got; s64_j++)
                {
                    int16_t i16_l = pi16_raw[s64_j * 2 + 0];
                    int16_t i16_r = pi16_raw[s64_j * 2 + 1];

                    if ((0 == i16_l) && (0 == i16_r))
                    {
                        u64_zero++;
                    }
                    if (abs((int)i16_l) > s32_peak) { s32_peak = abs((int)i16_l); }
                    if (abs((int)i16_r) > s32_peak) { s32_peak = abs((int)i16_r); }
                }
            }

            if (fwrite(pi16_raw, sizeof(int16_t) * PROBE_CHANNELS,
                       (size_t)s64_got, pst_f) != (size_t)s64_got)
            {
                printf("  ❌ 写文件失败\n");
                break;
            }
            u64_written += (uint64_t)s64_got;
        }

        free(pi16_raw);
        (void)fclose(pst_f);
        snd_pcm_close(ppcm);

        printf("  ✔ [%u/%u] %s  （%lu 帧，%.1f 秒）\n",
               u32_i + 1u, u32_cnt, asz_path,
               (unsigned long)u64_written,
               (double)u64_written / (double)PROBE_RATE);
        printf("      零样本 %lu / %lu (%.1f%%)   峰值 %d\n",
               (unsigned long)u64_zero,
               (unsigned long)(u64_written * PROBE_CHANNELS),
               (u64_written > 0u)
                   ? 100.0 * (double)u64_zero /
                     (double)(u64_written * PROBE_CHANNELS)
                   : 0.0,
               s32_peak);

        if (u64_zero > (u64_written * PROBE_CHANNELS / 4u))
        {
            printf("      ⚠️ 零样本过多 —— 该档数据可能无效（采集异常）\n");
        }
    }

    print_sep();
    printf("\n  完成。拉回主机分析：\n");
    printf("    for f in %s_quiet_pga*.pcm; do adb pull \"$f\" . ; done\n",
           psz_prefix);
    printf("    python3 tools/audio/analyze_noise.py --compare "
           "%s_quiet_pga*.pcm\n", psz_prefix);
    printf("\n  ★ 判读：\n");
    printf("    若底噪仍 ~-23dBFS 且低频占 ~47%%  ⇒ 设备/电路问题\n");
    printf("    若底噪降到 <<-45dBFS               ⇒ 之前测到的是环境噪声\n");
}

/* ============================ 模式 8：单点静音测量 ============================ */

/**
 * @brief 快速单点静音测量（可顺带调 ADC OSR / MUX）
 *
 * ★ 为什么需要它：
 *   `quiet` 模式扫全部 PGA 档要 30 多秒，用来"逐个验证单个参数"
 *   太慢。而这个模式一次只测一个配置，**约 2 秒出结果** ——
 *   适合做参数扫描（如 ADC OSR 从 0 到 255 试不同值）。
 *
 * ---- 为什么要试 ADC OSR ----
 *
 *   dump mixer 时发现两个从没动过的控件：
 *
 *     ADC OSR          范围 [0..255]  出厂 191   ← 过采样率
 *     ADC MUX          [0]AMIC / [1]DMIC         ← 当前 AMIC
 *
 *   ★ 过采样率直接决定 ADC 的**量化噪声底**：
 *     过采样率越高，带内量化噪声越低（噪声整形）。
 *     如果 OSR 当前值偏低，提高它可能直接改善底噪。
 *
 *   ⚠️ 但也不能盲目调高：OSR 与采样率/功耗相关，
 *      某些值可能不被当前时钟配置支持。
 *      → 所以我们**实测每个值**，而不是猜。
 *
 * @param s32_pga     PGA 档
 * @param l_vol       数字音量
 * @param s32_osr     ADC OSR 值；<0 = 不改
 * @param s32_mux_dmic  ADC MUX：-1=不改, 0=AMIC, 1=DMIC
 * @param d_secs      采集时长
 */
static void mode_q1(int32_t s32_pga, long l_vol, int32_t s32_osr,
                    int32_t s32_mux_dmic, double d_secs)
{
    snd_mixer_t  *pst_mixer;
    snd_pcm_t    *ppcm;
    probe_stat_t  st_l, st_r;
    char          asz_osr[32] = "unchanged";
    char          asz_mux[32] = "unchanged";

    printf("\n");
    print_sep();
    printf("  模式：单点静音测量  PGA=%d Vol=%ld OSR=%d MUX=%d\n",
           (int)s32_pga, l_vol, (int)s32_osr, (int)s32_mux_dmic);
    print_sep();

    /* ---- 设 mixer ---- */
    pst_mixer = open_mixer();
    if (NULL == pst_mixer)
    {
        printf("  ❌ mixer 打开失败\n");
        return;
    }

    setup_base_routing(pst_mixer);
    (void)set_cap_vol(pst_mixer, "ADCL PGA", (long)s32_pga);
    (void)set_cap_vol(pst_mixer, "ADCR PGA", (long)s32_pga);
    (void)set_cap_vol(pst_mixer, "ADCL", l_vol);
    (void)set_cap_vol(pst_mixer, "ADCR", l_vol);

    /* ★ ADC OSR（过采样率）—— 唯一还没试过的、能影响底噪的 ADC 参数 */
    if (s32_osr >= 0)
    {
        int32_t s32_r = set_cap_vol(pst_mixer, "ADC OSR", (long)s32_osr);

        (void)snprintf(asz_osr, sizeof(asz_osr),
                       (0 == s32_r) ? "%d" : "%d(失败)", (int)s32_osr);
    }

    /* ★ ADC MUX（模拟麦 / 数字麦）*/
    if (s32_mux_dmic >= 0)
    {
        int32_t s32_r = set_enum_by_name(pst_mixer, "ADC MUX",
                                         (0 == s32_mux_dmic) ? "AMIC" : "DMIC");

        (void)snprintf(asz_mux, sizeof(asz_mux),
                       (0 == s32_r) ? "%s" : "%s(失败)",
                       (0 == s32_mux_dmic) ? "AMIC" : "DMIC");
    }

    snd_mixer_close(pst_mixer);

    printf("  已设: OSR=%s  MUX=%s\n", asz_osr, asz_mux);
    printf("  ⚠️ 保持安静，采 %.1f 秒...\n", d_secs);

    /* ---- 采集 ---- */
    ppcm = open_capture();
    if (NULL == ppcm)
    {
        return;
    }
    (void)snd_pcm_start(ppcm);
    if (0 != measure(ppcm, d_secs, &st_l, &st_r))
    {
        snd_pcm_close(ppcm);
        return;
    }
    snd_pcm_close(ppcm);

    /* ---- 结果（★ 输出格式固定，便于脚本逐行扫描对比）---- */
    printf("\n  RESULT  PGA=%-3d Vol=%-4ld OSR=%-14s MUX=%-12s "
           "mic=%7.1f dBFS peak=%7.1f ref=%7.1f\n",
           (int)s32_pga, l_vol, asz_osr, asz_mux,
           st_r.d_rms_dbfs, st_r.d_peak_dbfs, st_l.d_rms_dbfs);
}

/* ============================ main ============================ */

static void usage(const char *psz_argv0)
{
    printf("\n用法：\n");
    printf("  %s                扫全部增益组合（默认，约 30 秒）\n", psz_argv0);
    printf("  %s 2              每档测 2 秒\n", psz_argv0);
    printf("  %s chan           确认麦克风在哪个 slot（要说话）\n", psz_argv0);
    printf("  %s 14 255         只测 PGA=14 音量=255（含频谱线索）\n", psz_argv0);
    printf("  %s alc            对比 ALC 开/关\n", psz_argv0);
    printf("  %s snr [PGA] [Vol] [秒]   ★ 测 SNR（要说话+停顿，默认 14 255 20s）\n",
           psz_argv0);
    printf("  %s dump 【秒】 [前缀]     ★ 多档增益录原始 PCM（默认 6s，/tmp/noise）\n",
           psz_argv0);
    printf("  %s quiet 【秒】 [前缀]    ★ 纯静音录多档 PCM（默认 5s，/tmp/quiet）\n",
           psz_argv0);
    printf("  %s q1 [PGA] [Vol] [OSR] [MUX] [秒]  ★ 单点静音测量（默认 14 255 -1 -1 2）\n",
           psz_argv0);
    printf("\n⚠️ 测底噪时请保持环境安静。本程序不出声。\n");
    printf("\n★ SDK 里的降噪方案（先看本工具结论再决定用不用）：\n");
    printf("  · sources/poky/meta/recipes-multimedia/speex/speexdsp_1.2.1.bb\n");
    printf("      → SpeexDSP 的 preprocess（NS + AGC + VAD），纯 C、~50KB、轻量\n");
    printf("  · sources/meta-openembedded/meta-multimedia/recipes-multimedia\n");
    printf("      /webrtc-audio-processing/webrtc-audio-processing-1_1.3.bb\n");
    printf("      → WebRTC 的 NS/AEC/AGC，效果好但重（C++ + abseil-cpp）\n");
}

int32_t main(int32_t s32_argc, char **ppsz_argv)
{
    double d_secs = 1.0;

    printf("\n");
    printf("==============================================================\n");
    printf("  麦克风底噪定位工具（audio_noise_probe）\n");
    printf("==============================================================\n");
    printf("  设备: %s  采样率 %u Hz  %u 声道\n",
           PROBE_DEV, PROBE_RATE, PROBE_CHANNELS);
    printf("  底噪判据: > -45dBFS 明显可闻 | -60~-45 安静时可闻 | < -60 基本不可闻\n");

    (void)signal(SIGINT, on_sigint);

    if (1 == s32_argc)
    {
        mode_sweep(d_secs);
        return 0;
    }

    if (0 == strcmp(ppsz_argv[1], "-h") || 0 == strcmp(ppsz_argv[1], "--help"))
    {
        usage(ppsz_argv[0]);
        return 0;
    }

    if (0 == strcmp(ppsz_argv[1], "chan"))
    {
        mode_chan();
        return 0;
    }

    if (0 == strcmp(ppsz_argv[1], "alc"))
    {
        mode_alc(1.5);
        return 0;
    }

    if (0 == strcmp(ppsz_argv[1], "snr"))
    {
        int32_t s32_pga = 14;
        long    l_vol   = 255;
        double  d_sec   = 20.0;

        if (s32_argc >= 3) { s32_pga = atoi(ppsz_argv[2]); }
        if (s32_argc >= 4) { l_vol   = strtol(ppsz_argv[3], NULL, 10); }
        if (s32_argc >= 5) { d_sec   = atof(ppsz_argv[4]); }
        if (d_sec < 5.0)   { d_sec   = 5.0;  }
        if (d_sec > 60.0)  { d_sec   = 60.0; }

        mode_snr(s32_pga, l_vol, d_sec);
        return 0;
    }

    if (0 == strcmp(ppsz_argv[1], "q1"))
    {
        int32_t s32_pga = 14;
        long    l_vol   = 255;
        int32_t s32_osr = -1;        /* -1 = 不改 */
        int32_t s32_mux = -1;        /* -1 = 不改 */
        double  d_sec   = 2.0;

        if (s32_argc >= 3) { s32_pga = atoi(ppsz_argv[2]); }
        if (s32_argc >= 4) { l_vol   = strtol(ppsz_argv[3], NULL, 10); }
        if (s32_argc >= 5) { s32_osr = atoi(ppsz_argv[4]); }
        if (s32_argc >= 6) { s32_mux = atoi(ppsz_argv[5]); }
        if (s32_argc >= 7) { d_sec   = atof(ppsz_argv[6]); }
        if (d_sec < 0.5)   { d_sec   = 0.5; }
        if (d_sec > 10.0)  { d_sec   = 10.0; }

        mode_q1(s32_pga, l_vol, s32_osr, s32_mux, d_sec);
        return 0;
    }

    if (0 == strcmp(ppsz_argv[1], "quiet"))
    {
        double      d_each = 5.0;
        const char *psz_pre = "/tmp/quiet";

        if (s32_argc >= 3) { d_each = atof(ppsz_argv[2]); }
        if (s32_argc >= 4) { psz_pre = ppsz_argv[3]; }
        if (d_each < 2.0)  { d_each = 2.0;  }
        if (d_each > 30.0) { d_each = 30.0; }

        mode_quiet(d_each, psz_pre);
        return 0;
    }

    if (0 == strcmp(ppsz_argv[1], "dump"))
    {
        double      d_each = 6.0;
        const char *psz_pre = "/tmp/noise";

        if (s32_argc >= 3) { d_each = atof(ppsz_argv[2]); }
        if (s32_argc >= 4) { psz_pre = ppsz_argv[3]; }
        if (d_each < 2.0)  { d_each = 2.0;  }
        if (d_each > 30.0) { d_each = 30.0; }

        mode_dumpseq(d_each, psz_pre);
        return 0;
    }

    /* 两个参数 → 单点测量 */
    if (s32_argc >= 3)
    {
        mode_point(atoi(ppsz_argv[1]), strtol(ppsz_argv[2], NULL, 10));
        return 0;
    }

    /* 一个数字参数 → 扫增益，指定每档秒数 */
    d_secs = atof(ppsz_argv[1]);
    if (d_secs < 0.5) { d_secs = 0.5; }
    if (d_secs > 10.0) { d_secs = 10.0; }
    mode_sweep(d_secs);

    return 0;
}
