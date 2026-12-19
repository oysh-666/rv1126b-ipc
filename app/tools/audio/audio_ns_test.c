/**
 * @file    audio_ns_test.c
 * @brief   降噪 A/B 板端验证（★ 同一份采集数据，开关降噪各跑一遍）
 * @author  oysh
 * @date    2026-09-21
 *
 * ============================ 为什么需要这个工具 ============================
 *
 * ★★ 为什么不直接跑 media_main 看效果：
 *
 *   media_main 跑起来是"一次配置、一个结果"，无法做严格 A/B：
 *     · 靠人耳听两个版本？主观、不可复现、且"降噪前后"音量会有变化
 *     · 靠浏览器统计？那条链路上还有 Opus 编解码、SRTP、网络 —
 *       噪声到底是在哪一环被改变的，说不清
 *
 *   ★ 正确做法：**同一台设备、同一环境、连续两次采集，
 *     唯一变量是"降噪开/关"**，然后对比同一套指标。
 *
 * ---- 本工具做什么 ----
 *
 *   ① 开降噪采 N 秒 → 算指标
 *   ② 关降噪采 N 秒 → 算指标
 *   ③ 并排输出，直接看出降噪的净效果
 *
 * ---- 关键指标（不是简单看"底噪降了多少"）----
 *
 *   ★ 只看"底噪降了 40dB"是**会骗人的** ——
 *     如果语音也被降了 40dB，那 SNR 完全没改善，只是整体变小声。
 *
 *   所以必须同时看三个数：
 *     · 噪声底下降多少  （越多越好）
 *     · 语音电平降多少  （越少越好 ← 关键！）
 *     · SNR 净改善      = 前两者之差
 *
 * ============================ 用法 ============================
 *
 *   ./audio_ns_test [秒数] [抑制量dB] [采集档位]
 *
 *   例：
 *     ./audio_ns_test                 默认 5 秒，-25dB
 *     ./audio_ns_test 5 -15           5 秒，较弱的抑制
 *     ./audio_ns_test 5 -40           5 秒，强抑制
 *
 * ⚠️ 测试时请【正常说话，并留停顿】——
 *    说话段用于算"语音电平"，停顿段用于算"噪声底"。
 *    （与 tools/audio/audio_noise_probe.c 的 snr 模式要求一致）
 *
 * ⚠️ 本程序【只读不写】声卡（不打开 playback），不会让板子出声。
 */
#define _GNU_SOURCE

#include "lib/media/audio/capture.h"
#include "lib/media/audio/ns.h"
#include "lib/log/cam_log.h"

#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TEST_RATE       16000u
#define TEST_FRAME      320u
#define MAX_FRAMES      3000u      /* 最多存 60 秒（3000 × 20ms）*/

static volatile int32_t g_s32_run = 1;

static void on_sigint(int32_t s32_sig)
{
    (void)s32_sig;
    g_s32_run = 0;
}

/* ============================ 采集缓冲 ============================ */

/** 每次采集得到的帧电平（dBFS），用于事后算分位数 */
typedef struct
{
    double   ad_level[MAX_FRAMES];  /* 每帧短时电平 */
    uint32_t u32_count;
    uint64_t u64_frames;
} capture_result_t;

/**
 * @brief 采集回调：只记电平，不存 PCM
 *
 * ★ 为什么不存 PCM：
 *   5 秒 = 250 帧 × 320 样本 × 2 字节 = 160KB。
 *   板子上当然放得下，但我们**只需要电平序列**就能算 SNR ——
 *   存 PCM 只是为了回主机做更细的频谱分析（那用 audio_noise_probe dump）。
 */
static void on_frame(void *p_user, const int16_t *pi16_pcm,
                     uint32_t u32_samples, uint64_t u64_pts_us)
{
    capture_result_t *pst_res = (capture_result_t *)p_user;
    double            d_sq = 0.0;
    uint32_t          u32_i;

    (void)u64_pts_us;

    if (NULL == pst_res)
    {
        return;
    }

    for (u32_i = 0u; u32_i < u32_samples; u32_i++)
    {
        double d_v = (double)pi16_pcm[u32_i];

        d_sq += d_v * d_v;
    }

    pst_res->u64_frames++;

    if (pst_res->u32_count < MAX_FRAMES)
    {
        double d_rms = sqrt(d_sq / (double)u32_samples);

        pst_res->ad_level[pst_res->u32_count] =
            (d_rms > 0.0) ? 20.0 * log10(d_rms / 32768.0) : -120.0;
        pst_res->u32_count++;
    }
}

/* ============================ 统计工具 ============================ */

static int32_t cmp_double(const void *pv_a, const void *pv_b)
{
    double d_a = *(const double *)pv_a;
    double d_b = *(const double *)pv_b;

    if (d_a < d_b) { return -1; }
    if (d_a > d_b) { return  1; }
    return 0;
}

static double pct_of(double *pd_sorted, uint32_t u32_n, double d_pct)
{
    uint32_t u32_k;

    if (0u == u32_n) { return -120.0; }

    u32_k = (uint32_t)(d_pct * (double)(u32_n - 1u) + 0.5);
    if (u32_k >= u32_n) { u32_k = u32_n - 1u; }

    return pd_sorted[u32_k];
}

/**
 * @brief 跑一次采集
 *
 * @param d_secs     采集秒数
 * @param s32_denoise 1 = 开降噪, 0 = 关
 * @param s32_db     抑制量（dB，负值）
 */
static int32_t run_capture(double d_secs, int32_t s32_denoise, int32_t s32_db,
                           const char *psz_tag, capture_result_t *pst_res)
{
    audio_capture_config_t st_cfg;
    audio_capture_t       *pst_cap;
    uint32_t               u32_wait_ms;

    memset(pst_res, 0, sizeof(*pst_res));

    memset(&st_cfg, 0, sizeof(st_cfg));
    st_cfg.s32_pga          = -1;      /* 默认 14 */
    st_cfg.s32_volume       = -1;      /* 默认 255 */
    st_cfg.s32_alc_on       = -1;      /* 默认关 */
    st_cfg.s32_auto_gain    = 1;
    st_cfg.s32_denoise_on   = s32_denoise;
    st_cfg.s32_denoise_db   = s32_db;

    pst_cap = audio_capture_create(&st_cfg, on_frame, pst_res);
    if (NULL == pst_cap)
    {
        printf("  ❌ [%s] audio_capture_create 失败\n", psz_tag);
        return -1;
    }

    if (0 != audio_capture_start(pst_cap))
    {
        printf("  ❌ [%s] audio_capture_start 失败\n", psz_tag);
        audio_capture_destroy(pst_cap);
        return -1;
    }

    printf("  ▶ [%s] 降噪=%s  采 %.1f 秒 —— 请说话并留停顿...\n",
           psz_tag,
           (s32_denoise) ? "开" : "关",
           d_secs);

    /* ★ 等采集跑够时间（多给 1 秒余量）*/
    u32_wait_ms = (uint32_t)(d_secs * 1000.0) + 1000u;
    {
        uint32_t u32_elapsed = 0u;

        while ((u32_elapsed < u32_wait_ms) && (0 != g_s32_run))
        {
            (void)usleep(100u * 1000u);
            u32_elapsed += 100u;
        }
    }

    audio_capture_stop(pst_cap);

    /* ---- 顺便取采集统计（判断采集本身是否健康）---- */
    {
        audio_capture_stats_t st_st;

        audio_capture_get_stats(pst_cap, &st_st);
        printf("     采集: 帧=%llu 读错误=%llu 环形丢弃=%llu 短读=%llu\n",
               (unsigned long long)st_st.u64_frames_out,
               (unsigned long long)st_st.u64_read_errors,
               (unsigned long long)st_st.u64_ring_dropped,
               (unsigned long long)st_st.u64_short_reads);
    }

    audio_capture_destroy(pst_cap);

    return 0;
}

/**
 * @brief 打印一份采集结果的分位数
 */
static void analyze(const char *psz_tag, capture_result_t *pst_res,
                    double *pd_noise, double *pd_speech, double *pd_snr)
{
    uint32_t u32_n = pst_res->u32_count;

    if (u32_n < 10u)
    {
        printf("  ⚠️ [%s] 有效帧太少（%u）—— 采集是否失败？\n",
               psz_tag, (unsigned)u32_n);
        *pd_noise  = -120.0;
        *pd_speech = -120.0;
        *pd_snr    = 0.0;
        return;
    }

    qsort(pst_res->ad_level, u32_n, sizeof(double), cmp_double);

    *pd_noise  = pct_of(pst_res->ad_level, u32_n, 0.05);   /* 噪声底 */
    *pd_speech = pct_of(pst_res->ad_level, u32_n, 0.95);   /* 语音电平 */
    *pd_snr    = *pd_speech - *pd_noise;
}

/* ============================ main ============================ */

int32_t main(int32_t s32_argc, char **ppsz_argv)
{
    double            d_secs = 5.0;
    int32_t           s32_db = -25;
    capture_result_t  st_off;
    capture_result_t  st_on;
    double            d_noise_off, d_speech_off, d_snr_off;
    double            d_noise_on,  d_speech_on,  d_snr_on;

    if (s32_argc >= 2) { d_secs = atof(ppsz_argv[1]); }
    if (s32_argc >= 3) { s32_db = atoi(ppsz_argv[2]); }
    if (d_secs < 2.0)  { d_secs = 2.0;  }
    if (d_secs > 30.0) { d_secs = 30.0; }

    printf("\n");
    printf("==============================================================\n");
    printf("  降噪 A/B 验证（同一设备、同环境，唯一变量=降噪开关）\n");
    printf("==============================================================\n");
    printf("  每轮 %.1f 秒，抑制量 %d dB\n", d_secs, (int)s32_db);
    printf("  帧长 %u 样本（%.0f ms @ %u Hz）\n",
           TEST_FRAME, 1000.0 * (double)TEST_FRAME / (double)TEST_RATE,
           TEST_RATE);

    (void)signal(SIGINT, on_sigint);

    /* ================================================================
     * ★★ 为什么先测"关"再测"开"：
     *
     *   如果先测"开"，SpeexDSP 会先建立起噪声估计，
     *   而我们想验证的是"从零开始的表现"。
     *   更重要的是：**两次之间必须重新 create 采集实例** ——
     *   否则 SpeexDSP 的噪声估计会从上一轮继承，
     *   那就不是干净的 A/B 了。
     *
     *   ⚠️ 顺序也影响人耳：先测关（原始噪声），
     *      再测开（降噪后），对照更直观。
     * ================================================================ */

    printf("\n  准备：%.0f 秒后开始【第一轮：降噪关】\n", 4.0);
    sleep(4);

    /* ---- 第一轮：降噪关 ---- */
    if (0 != run_capture(d_secs, 0, 0, "关", &st_off))
    {
        printf("\n  ❌ 第一轮失败，终止\n");
        return 1;
    }

    analyze("关", &st_off, &d_noise_off, &d_speech_off, &d_snr_off);

    printf("\n  休息 3 秒，然后开始【第二轮：降噪开】—— 请再说一遍\n");
    sleep(3);

    /* ---- 第二轮：降噪开 ---- */
    if (0 != run_capture(d_secs, 1, s32_db, "开", &st_on))
    {
        printf("\n  ❌ 第二轮失败，终止\n");
        return 1;
    }

    analyze("开", &st_on, &d_noise_on, &d_speech_on, &d_snr_on);

    /* ---- 对比输出 ---- */
    printf("\n");
    printf("==============================================================\n");
    printf("  结果对比\n");
    printf("==============================================================\n");
    printf("  %-20s %12s %12s %10s\n",
           "", "降噪关", "降噪开", "变化");
    printf("  ----------------------------------------------------\n");
    printf("  %-20s %12.1f %12.1f %+10.1f\n", "噪声底 p05 (dBFS)",
           d_noise_off, d_noise_on, d_noise_on - d_noise_off);
    printf("  %-20s %12.1f %12.1f %+10.1f\n", "语音 p95 (dBFS)",
           d_speech_off, d_speech_on, d_speech_on - d_speech_off);
    printf("  %-20s %12.1f %12.1f %+10.1f\n", "SNR (dB)",
           d_snr_off, d_snr_on, d_snr_on - d_snr_off);
    printf("  ----------------------------------------------------\n");

    printf("\n  ★★ 判读（关键是第 2 行和第 3 行）：\n");
    printf("     噪声下降 %.1f dB，语音下降 %.1f dB\n",
           d_noise_on - d_noise_off, d_speech_on - d_speech_off);
    printf("     → SNR 净改善 %+.1f dB\n", d_snr_on - d_snr_off);

    if ((d_snr_on - d_snr_off) > 6.0)
    {
        printf("     ✅ 降噪【有效】\n");
    }
    else if ((d_snr_on - d_snr_off) > 3.0)
    {
        printf("     ⚠️ 降噪效果【一般】—— 可试试更强的抑制量\n");
    }
    else
    {
        printf("     ❌ 降噪效果【不足】—— 检查降噪是否真的开启了\n");
    }

    if ((d_speech_on - d_speech_off) < -3.0)
    {
        printf("     ⚠️ 语音也降了 %.1f dB —— 可能过度抑制。\n"
               "        建议减小抑制量绝对值（如 -15）\n",
               d_speech_on - d_speech_off);
    }
    else
    {
        printf("     ✅ 语音基本保留（下降 %.1f dB，在可接受范围）\n",
               d_speech_on - d_speech_off);
    }

    /* ---- 提醒：真正的判据是人耳 ---- */
    printf("\n  ⚠️ 离线指标只能说明\"SNR 改善了\"，\n");
    printf("     **听感（语音是否自然）必须你自己听** ——\n");
    printf("     跑 media_main 用浏览器听，并可用配置项关掉降噪做对比。\n");

    printf("\n");
    return 0;
}
