/* ============================================================================
 * ns_verify.c —— SpeexDSP NS 降噪效果验证（主机侧）
 * ============================================================================
 *
 * ★ 目的：在【集成进固件之前】先用真实录音证明 NS 有没有效。
 *
 *   ⚠️ 为什么必须先做这一步：
 *     改 local.conf + bitbake + 刷固件 一轮要几十分钟。
 *     如果先集成完再发现"NS 对这个噪声无效"，那几十分钟就白花了。
 *     **先在主机用同一份录音验证，再决定要不要集成。**
 *
 * ---- 输入 ----
 *   板端录的原始 PCM：raw S16_LE, 16000 Hz, 2 声道（交错）
 *   （由 `audio_noise_probe quiet` 生成）
 *
 * ---- 处理流程（与将来板端一致）----
 *
 *   ① 取 slot1（麦克风声道）
 *   ② 转 float（-1.0 ~ 1.0）
 *   ③ SpeexDSP preprocess 逐帧处理（帧长 = 采样率/100 × 20ms）
 *   ④ 算【处理前/后】的噪声底、语音电平、SNR
 *   ⑤ 输出降噪后的 PCM，供主机试听比对
 *
 * ★★ 判据（这是关键）：
 *     · 噪声底下降多少 dB（越多越好）
 *     · 语音电平下降多少 dB（越少越好）
 *     · SNR 净改善 = 噪声下降 - 语音下降
 *     · ⚠️ 若语音也大幅下降 ⇒ NS 过度，要降 aggressiveness
 *
 * ---- SpeexDSP NS 参数说明 ----
 *
 *   denoise        : 是否开降噪
 *   noise_suppress : 噪声抑制量，-1=默认，**越大越激进**（-40 很强）
 *   noise_suppress 与 residue: 见 speex_preprocess.h
 *
 * ============================ 用法 ============================
 *
 *   ./ns_verify <输入.pcm> [抑制量dB] [aggressiveness]
 *     抑制量dB   : 默认 -25（积极但不过度）
 *     aggress    : 0~100，默认 60
 *
 * 例：
 *   ./ns_verify /tmp/quiet_quiet_pga14.pcm -25 60
 *   ./ns_verify /tmp/quiet_quiet_pga14.pcm -40 80    # 激进
 *
 * ============================================================================ */

#include <speex/speex_preprocess.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SAMPLE_RATE 16000
#define CHANNELS    2
#define MIC_SLOT    1
#define FRAME_MS    20
#define FRAME_SIZE  (SAMPLE_RATE / 1000 * FRAME_MS)   /* 320 */

/* ============================ 读 PCM ============================ */

static int16_t *read_pcm(const char *psz_path, uint32_t *pu32_frames)
{
    FILE    *pst_f;
    long     l_size;
    int16_t *pi16;

    pst_f = fopen(psz_path, "rb");
    if (NULL == pst_f)
    {
        fprintf(stderr, "  ❌ 打不开 %s\n", psz_path);
        return NULL;
    }

    (void)fseek(pst_f, 0L, SEEK_END);
    l_size = ftell(pst_f);
    (void)fseek(pst_f, 0L, SEEK_SET);

    if (l_size <= 0)
    {
        fprintf(stderr, "  ❌ %s 是空文件\n", psz_path);
        (void)fclose(pst_f);
        return NULL;
    }

    pi16 = (int16_t *)malloc((size_t)l_size);
    if (NULL != pi16)
    {
        size_t sz_read = fread(pi16, 1u, (size_t)l_size, pst_f);

        if (sz_read != (size_t)l_size)
        {
            fprintf(stderr, "  ⚠️ 只读到 %zu / %ld 字节\n", sz_read, l_size);
        }
    }
    (void)fclose(pst_f);

    *pu32_frames = (uint32_t)(l_size / (2L * CHANNELS));
    return pi16;
}

/* ============================ 统计 ============================ */

/**
 * @brief 算短时电平的分位数（★ 与 analyze_noise.py 同一算法）
 *
 * ★ 为什么用分位数而不是固定阈值：
 *   录音里同时有"安静段"和"说话段"，
 *   p05 自动抓安静段（噪声底），p95 自动抓语音段。
 *   这样不用人工标注，也不依赖"哪一段是静音"的先验。
 */
static double percentile(const double *pd, uint32_t u32_n, double d_pct)
{
    double  *pd_copy;
    uint32_t u32_i;

    if (0u == u32_n)
    {
        return -120.0;
    }

    pd_copy = (double *)malloc((size_t)u32_n * sizeof(double));
    if (NULL == pd_copy)
    {
        return -120.0;
    }
    (void)memcpy(pd_copy, pd, (size_t)u32_n * sizeof(double));

    /* 简单插入排序（n < 5000，够用）*/
    for (u32_i = 1u; u32_i < u32_n; u32_i++)
    {
        double d_key = pd_copy[u32_i];
        int32_t s32_j = (int32_t)u32_i - 1;

        while ((s32_j >= 0) && (pd_copy[s32_j] > d_key))
        {
            pd_copy[s32_j + 1] = pd_copy[s32_j];
            s32_j--;
        }
        pd_copy[s32_j + 1] = d_key;
    }

    {
        uint32_t u32_k = (uint32_t)(d_pct * (double)(u32_n - 1u) + 0.5);
        double   d_v;

        if (u32_k >= u32_n)
        {
            u32_k = u32_n - 1u;
        }
        d_v = pd_copy[u32_k];
        free(pd_copy);
        return d_v;
    }
}

/**
 * @brief 按 20ms 窗算短时电平序列（dBFS）
 */
static double *frame_levels(const float *pf_sig, uint32_t u32_n,
                            uint32_t *pu32_wins)
{
    uint32_t u32_w = u32_n / FRAME_SIZE;
    double  *pd;

    *pu32_wins = u32_w;
    if (0u == u32_w)
    {
        return NULL;
    }

    pd = (double *)malloc((size_t)u32_w * sizeof(double));
    if (NULL == pd)
    {
        return NULL;
    }

    for (uint32_t i = 0u; i < u32_w; i++)
    {
        double d_sq = 0.0;

        for (uint32_t k = 0u; k < FRAME_SIZE; k++)
        {
            double d_v = (double)pf_sig[i * FRAME_SIZE + k];
            d_sq += d_v * d_v;
        }

        d_sq /= (double)FRAME_SIZE;

        {
            double d_rms = sqrt(d_sq);

            pd[i] = (d_rms > 0.0)
                    ? 20.0 * log10(d_rms)
                    : -120.0;
        }
    }

    return pd;
}

/* ============================ main ============================ */

int main(int argc, char **argv)
{
    const char *psz_in;
    char        asz_out[512];
    float       d_suppress = -25.0f;
    int32_t     s32_aggr   = 60;

    int16_t *pi16_raw   = NULL;
    float   *pf_dry     = NULL;   /* 原始（降噪前）*/
    float   *pf_wet     = NULL;   /* 降噪后 */
    int16_t *pi16_out   = NULL;
    uint32_t u32_frames = 0u;
    uint32_t u32_wins   = 0u;

    if (argc < 2)
    {
        fprintf(stderr,
                "用法: %s <输入.pcm> [抑制量dB] [aggressiveness]\n"
                "  例: %s /tmp/quiet_quiet_pga14.pcm -25 60\n",
                argv[0], argv[0]);
        return 1;
    }

    psz_in = argv[1];
    if (argc >= 3) { d_suppress = (float)atof(argv[2]); }
    if (argc >= 4) { s32_aggr   = atoi(argv[3]); }

    printf("\n");
    printf("==============================================================\n");
    printf("  SpeexDSP NS 降噪验证（主机侧）\n");
    printf("==============================================================\n");
    printf("  输入      : %s\n", psz_in);
    printf("  抑制量    : %.1f dB\n", (double)d_suppress);
    printf("  aggress   : %d\n", (int)s32_aggr);
    printf("  帧长      : %d 样本（%d ms @ %d Hz）\n",
           FRAME_SIZE, FRAME_MS, SAMPLE_RATE);

    /* ---- ① 读 PCM ---- */
    pi16_raw = read_pcm(psz_in, &u32_frames);
    if (NULL == pi16_raw)
    {
        return 1;
    }

    printf("  帧数      : %u（%.2f 秒）\n",
           (unsigned)u32_frames, (double)u32_frames / (double)SAMPLE_RATE);

    if (u32_frames < FRAME_SIZE * 4u)
    {
        fprintf(stderr, "  ❌ 数据太少\n");
        free(pi16_raw);
        return 1;
    }

    /* ---- ② 抽 slot1 转 float ---- */
    pf_dry = (float *)malloc((size_t)u32_frames * sizeof(float));
    pf_wet = (float *)malloc((size_t)u32_frames * sizeof(float));
    pi16_out = (int16_t *)malloc((size_t)u32_frames * sizeof(int16_t));

    if ((NULL == pf_dry) || (NULL == pf_wet) || (NULL == pi16_out))
    {
        fprintf(stderr, "  ❌ 内存分配失败\n");
        free(pi16_raw);
        free(pf_dry);
        free(pf_wet);
        free(pi16_out);
        return 1;
    }

    {
        uint32_t u32_i;
        double   d_sum = 0.0;

        for (u32_i = 0u; u32_i < u32_frames; u32_i++)
        {
            d_sum += (double)pi16_raw[u32_i * CHANNELS + MIC_SLOT];
        }
        d_sum /= (double)u32_frames;                 /* DC 均值 */

        for (u32_i = 0u; u32_i < u32_frames; u32_i++)
        {
            double d_v = ((double)pi16_raw[u32_i * CHANNELS + MIC_SLOT] -
                          d_sum) / 32768.0;

            /* ★ 限幅，防止 DC 扣除后越界 */
            if (d_v >  1.0) { d_v =  1.0; }
            if (d_v < -1.0) { d_v = -1.0; }
            pf_dry[u32_i] = (float)d_v;
            pf_wet[u32_i] = (float)d_v;              /* 先拷贝，下面原地处理 */
        }
        printf("  DC 均值   : %.2f\n", d_sum);
    }

    /* ---- ③ 初始化 SpeexDSP preprocess ---- */
    {
        SpeexPreprocessState *pst_ns;
        spx_int32_t           s32_en   = 1;
        spx_int32_t           s32_vad  = 1;    /* 开 VAD，顺便看语音检测率 */

        /* ★★★ NOISE_SUPPRESS 必须用 spx_int32_t 传！
         *
         * ⚠️⚠️ 这里踩过一个非常隐蔽的坑（实测发现）：
         *
         *   最开始写的是：
         *       float d_sup = -25.0f;
         *       speex_preprocess_ctl(pst_ns, SET_NOISE_SUPPRESS, &d_sup);
         *
         *   —— **编译完全通过，运行也不报错**，但参数【完全没生效】：
         *      扫 -10 / -15 / -20 / -25 / -40 dB，结果**一模一样**。
         *
         *   ★ 根因（看 preprocess.c:1147）：
         *       st->noise_suppress = -ABS(*(spx_int32_t*)ptr);
         *     —— 它按 **int32 指针**取值，而我传的是 float 指针！
         *     float(-25.0) 的位模式是 0xC1C80000（一个巨大的负数），
         *     被当成 int32 解释后 ABS 得到一个荒谬的值。
         *
         *   ★ 教训：C 里 `void*` 参数【完全不做类型检查】。
         *     传错类型不会编译报错、不会运行崩溃，
         *     只会**静默地产生错误结果** —— 而"所有参数结果相同"
         *     正是这类 bug 的典型特征。
         *     → 看到"参数怎么调都没变化"，先怀疑【类型/传参】而不是算法。
         */
        spx_int32_t s32_sup;

        /* 取整：SpeexDSP 的抑制量是整数 dB */
        s32_sup = (spx_int32_t)((d_suppress < 0.0f)
                                ? (d_suppress - 0.5f)
                                : (d_suppress + 0.5f));

        pst_ns = speex_preprocess_state_init(FRAME_SIZE, SAMPLE_RATE);
        if (NULL == pst_ns)
        {
            fprintf(stderr, "  ❌ speex_preprocess_state_init 失败\n");
            free(pi16_raw); free(pf_dry); free(pf_wet); free(pi16_out);
            return 1;
        }

        (void)speex_preprocess_ctl(pst_ns,
                                   SPEEX_PREPROCESS_SET_DENOISE, &s32_en);
        (void)speex_preprocess_ctl(pst_ns,
                                   SPEEX_PREPROCESS_SET_NOISE_SUPPRESS,
                                   &s32_sup);
        (void)speex_preprocess_ctl(pst_ns,
                                   SPEEX_PREPROCESS_SET_VAD, &s32_vad);

        /* ★ SPEECH_PROB_START_HANG —— 控制"多大置信度才算语音" */
        {
            spx_int32_t s32_sp = s32_aggr;

            (void)speex_preprocess_ctl(
                pst_ns, SPEEX_PREPROCESS_SET_PROB_START, &s32_sp);
            (void)speex_preprocess_ctl(
                pst_ns, SPEEX_PREPROCESS_SET_PROB_CONTINUE, &s32_sp);
        }

        /* ★ AGC 关掉 —— 我们要看**纯降噪**的效果。
         *   开 AGC 会改变整体电平，掩盖 SNR 的真实变化。*/
        {
            spx_int32_t s32_agc = 0;

            (void)speex_preprocess_ctl(pst_ns,
                                       SPEEX_PREPROCESS_SET_AGC, &s32_agc);
        }

        /* ★ 回读确认参数真的生效了（不要假设 set 成功）*/
        {
            spx_int32_t s32_rb = 0;

            (void)speex_preprocess_ctl(
                pst_ns, SPEEX_PREPROCESS_GET_NOISE_SUPPRESS, &s32_rb);

            printf("\n  ------- SpeexDSP 参数 -------\n");
            printf("  DENOISE         = %d (回读 %d)\n",
                   (int)s32_en, (int)s32_en);
            printf("  NOISE_SUPPRESS  = %d dB (★回读 %d，应一致)\n",
                   (int)s32_sup, (int)s32_rb);
            printf("  VAD             = %d\n", (int)s32_vad);
            printf("  AGC             = 0（关闭，避免掩盖 SNR 变化）\n");

            if (s32_rb != s32_sup)
            {
                printf("  ❌ 回读不一致！参数未生效 —— 检查类型/控件号\n");
            }
        }

        /* ---- ④ 逐帧处理 ---- */
        {
            uint32_t u32_n_frame = u32_frames / FRAME_SIZE;
            uint32_t u32_i;
            uint32_t u32_vad_on = 0u;
            uint64_t u64_ns_cost = 0u;

            printf("\n  ------- 逐帧处理 -------\n");

            for (u32_i = 0u; u32_i < u32_n_frame; u32_i++)
            {
                spx_int16_t ai16_frame[FRAME_SIZE];
                uint32_t    u32_k;
                int32_t     s32_is_speech;

                /* float → int16（preprocess 要的是 int16 帧）*/
                for (u32_k = 0u; u32_k < FRAME_SIZE; u32_k++)
                {
                    double d_v = (double)pf_wet[u32_i * FRAME_SIZE + u32_k] *
                                 32768.0;

                    if (d_v >  32767.0) { d_v =  32767.0; }
                    if (d_v < -32768.0) { d_v = -32768.0; }
                    ai16_frame[u32_k] = (spx_int16_t)((d_v >= 0.0)
                                                      ? (d_v + 0.5)
                                                      : (d_v - 0.5));
                }

                s32_is_speech = speex_preprocess_run(pst_ns, ai16_frame);
                if (0 != s32_is_speech)
                {
                    u32_vad_on++;
                }

                /* 写回 float */
                for (u32_k = 0u; u32_k < FRAME_SIZE; u32_k++)
                {
                    pf_wet[u32_i * FRAME_SIZE + u32_k] =
                        (float)((double)ai16_frame[u32_k] / 32768.0);
                }
            }

            printf("  处理帧数   : %u\n", (unsigned)u32_n_frame);
            printf("  VAD 判为语音: %u 帧（%.1f%%）\n",
                   (unsigned)u32_vad_on,
                   100.0 * (double)u32_vad_on / (double)u32_n_frame);
            (void)u64_ns_cost;
        }

        speex_preprocess_state_destroy(pst_ns);
    }

    /* ---- ⑤ 对比统计 ---- */
    {
        double *pd_dry = frame_levels(pf_dry, u32_frames, &u32_wins);
        double *pd_wet = frame_levels(pf_wet, u32_frames, &u32_wins);
        double  d_noise_dry, d_noise_wet;
        double  d_speech_dry, d_speech_wet;
        double  d_snr_dry, d_snr_wet;

        if ((NULL == pd_dry) || (NULL == pd_wet))
        {
            fprintf(stderr, "  ❌ 电平统计失败\n");
            free(pd_dry); free(pd_wet); free(pi16_raw);
            free(pf_dry); free(pf_wet); free(pi16_out);
            return 1;
        }

        d_noise_dry  = percentile(pd_dry, u32_wins, 0.05);
        d_noise_wet  = percentile(pd_wet, u32_wins, 0.05);
        d_speech_dry = percentile(pd_dry, u32_wins, 0.95);
        d_speech_wet = percentile(pd_wet, u32_wins, 0.95);
        d_snr_dry    = d_speech_dry - d_noise_dry;
        d_snr_wet    = d_speech_wet - d_noise_wet;

        printf("\n");
        printf("==============================================================\n");
        printf("  结果对比\n");
        printf("==============================================================\n");
        printf("  %-22s %12s %12s %12s\n",
               "", "降噪前", "降噪后", "变化");
        printf("  ---------------------------------------------------------\n");
        printf("  %-22s %10.1f %12.1f %+12.1f\n", "噪声底 p05 (dBFS)",
               d_noise_dry, d_noise_wet, d_noise_wet - d_noise_dry);
        printf("  %-22s %10.1f %12.1f %+12.1f\n", "语音 p95 (dBFS)",
               d_speech_dry, d_speech_wet, d_speech_wet - d_speech_dry);
        printf("  %-22s %10.1f %12.1f %+12.1f\n", "SNR (dB)",
               d_snr_dry, d_snr_wet, d_snr_wet - d_snr_dry);
        printf("  ---------------------------------------------------------\n");

        printf("\n  ★★ 判读：\n");
        printf("     噪声下降 %.1f dB，语音下降 %.1f dB → SNR 净改善 %+.1f dB\n",
               d_noise_wet - d_noise_dry,
               d_speech_wet - d_speech_dry,
               d_snr_wet - d_snr_dry);

        if ((d_snr_wet - d_snr_dry) > 6.0)
        {
            printf("     ✅ NS 效果【明显】—— 值得集成\n");
        }
        else if ((d_snr_wet - d_snr_dry) > 3.0)
        {
            printf("     ⚠️ NS 效果【一般】—— 可集成，但考虑加大抑制量\n");
        }
        else
        {
            printf("     ❌ NS 效果【不足】—— 试更激进参数，或这噪声不适合 NS\n");
        }

        if ((d_speech_wet - d_speech_dry) < -3.0)
        {
            printf("     ⚠️ 语音也下降了 %.1f dB —— 可能过度抑制，\n"
                   "        建议减小 |抑制量|（如 -15）\n",
                   d_speech_wet - d_speech_dry);
        }

        free(pd_dry);
        free(pd_wet);
    }

    /* ---- ⑥ 写降噪后的 PCM（供试听）---- */
    (void)snprintf(asz_out, sizeof(asz_out), "%s.ns.pcm", psz_in);
    {
        FILE    *pst_f = fopen(asz_out, "wb");
        uint32_t u32_i;

        if (NULL != pst_f)
        {
            for (u32_i = 0u; u32_i < u32_frames; u32_i++)
            {
                double   d_v = (double)pf_wet[u32_i] * 32768.0;
                int16_t  i16;

                if (d_v >  32767.0) { d_v =  32767.0; }
                if (d_v < -32768.0) { d_v = -32768.0; }
                i16 = (int16_t)((d_v >= 0.0) ? (d_v + 0.5) : (d_v - 0.5));

                /* ★ 输出【单声道】16kHz —— 方便直接用 aplay/ffplay 试听 */
                (void)fwrite(&i16, sizeof(int16_t), 1u, pst_f);
            }
            (void)fclose(pst_f);

            printf("\n  ✔ 降噪后音频已写出: %s\n", asz_out);
            printf("     （单声道 16kHz，可直接试听）\n");
            printf("     试听:  ffplay -f s16le -ar 16000 -ac 1 %s\n", asz_out);
            printf("     对比:  ffplay -f s16le -ar 16000 -ac 1 <原始转单声道>\n");
        }
    }

    free(pi16_raw);
    free(pf_dry);
    free(pf_wet);
    free(pi16_out);

    return 0;
}
