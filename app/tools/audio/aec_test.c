/**
 * @file    aec_test.c
 * @brief   AEC 确定性验证 —— 用【已知延迟的合成回声】量出 AEC 消掉多少 dB
 *
 * ============================ 为什么要有这个测试 ============================
 *
 * AEC 的验收有两条路：
 *   ① 现场：手机说话 → 板子扬声器出声 → 板子麦克风收到 → 听回声是否消失
 *      ⚠️ 这条路**不可复现**：房间、距离、音量、收敛时机都在变，
 *         而且只能靠耳朵判断"好像小了点"，给不出数字。
 *   ② 合成：自己造回声（参考信号延迟 D 样本、乘增益），喂给 AEC，
 *      量它压下去多少 dB。
 *      ✅ 完全确定、可复现、有数字；而且**真实延迟由我指定**，
 *         顺便能验证"延迟估计"测得准不准。
 *
 * 本工具走 ②。它能证明：
 *   · AEC 真的在收敛（不是"跑着但没效果"）
 *   · 参考信号环缓冲读写正确（不丢、不串位、不欠载）
 *   · 延迟估计（冲激响应峰值位置）与真值是否吻合
 *   · ERLE 统计是否可信
 *
 * ★★ 它**证明不了**（必须现场听）：
 *     ALSA 播放/采集的真实延迟、扬声器与房间的声学特性、
 *     功放到底有没有出声。所以现场测试仍然必须做。
 *
 * ============================ 判读方法 ============================
 *
 *   ★ 延迟估计 应 ≈ 传入的真实延迟（差几十 ms 可接受：
 *     AEC 时间分辨率是帧级 20ms，且收敛状态会影响峰值位置）。
 *   ★ ERLE 应明显大于 0。参考量级：延迟 100ms、增益 0.3 时，
 *     收敛良好通常 10~30 dB。
 *   ★★ 对照实验（最有说服力）：把延迟设成**超过滤波器长度**
 *      （默认 240ms ⇒ 传 300），ERLE 应**掉到接近 0**。
 *      这既证明"滤波器长度必须覆盖真实延迟"这个论断成立，
 *      也证明你看到的 ERLE 不是统计假象。
 *
 * 用法（板子上）：
 *     ./aec_test                 # 延迟 100ms、增益 0.3
 *     ./aec_test 50              # 延迟 50ms
 *     ./aec_test 200 0.5         # 延迟 200ms、增益 0.5
 *     ./aec_test 300             # ★ 对照：超过 240ms 滤波器，应当失效
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lib/media/audio/aec.h"

/* ============================ 参数 ============================ */

#define TEST_FRAME            AUDIO_AEC_FRAME_SAMPLES   /* 320 (20ms) */
#define TEST_RATE             AUDIO_AEC_SAMPLE_RATE     /* 16000 */

/** 总帧数（默认 400 帧 = 8 秒）
 *  ★ 必须够长：自适应滤波器收敛需要时间，只看前几帧会得到
 *    "ERLE≈0" 的错误结论。*/
#define TEST_FRAMES           (400u)

/** 统计时跳过前面的帧（收敛期，默认 200 帧 = 4 秒）
 *  ★★ 为什么必须跳过：AEC 最初几秒是在"学习"回声路径，
 *     这段时间几乎不抑制。把收敛期算进去会严重低估效果 ——
 *     这是评估 AEC 时最常见的误判来源。*/
#define TEST_SKIP_FRAMES      (200u)

/* ============================ 工具 ============================ */

/** 确定性伪随机（不用 rand()，保证每次跑同样的序列，便于对照）
 *  ★ 用宽带白噪声而不是单频正弦：AEC 需要各频率成分才能学出
 *    完整的冲激响应；单频会让它只在那一个频点收敛，
 *    得到的 ERLE 既不可信也不代表真实语音场景。*/
static uint32_t g_u32_seed = 12345u;

static int16_t prand16(void)
{
    g_u32_seed = (g_u32_seed * 1103515245u) + 12345u;
    return (int16_t)((int32_t)((g_u32_seed >> 16) & 0x7FFFu) - 16384);
}

static uint64_t frame_energy(const int16_t *pi16, uint32_t u32_n)
{
    uint64_t u64_sum = 0u;
    uint32_t u32_i;

    for (u32_i = 0u; u32_i < u32_n; u32_i++)
    {
        int32_t s32_v = (int32_t)pi16[u32_i];

        u64_sum += (uint64_t)(s32_v * s32_v);
    }

    return u64_sum;
}

/** 整数近似的 10·log10(ratio)，避免引入 libm
 *  （交叉编译时省一个依赖，且本工具只在板端跑，精度够用）*/
static double to_db(double d_ratio)
{
    int    s32_exp = 0;
    double d_m;

    if (d_ratio <= 0.0)
    {
        return -999.0;
    }

    /* 归一化到 [1,2) —— 只对尾数用多项式，指数直接来自位运算 */
    d_m = d_ratio;
    while (d_m >= 2.0) { d_m *= 0.5; s32_exp++; }
    while (d_m < 1.0)  { d_m *= 2.0; s32_exp--; }

    /* log10(x) = log10(2)·log2(x)
     * log2(1+f) 用 3 阶泰勒（f ∈ [0,1)，误差 ~1%）—— 对 dB 展示足够 */
    {
        double f = d_m - 1.0;
        double l2 = f * (1.4427 - f * (0.7213 - f * 0.4809));

        return 10.0 * 0.30103 * ((double)s32_exp + l2);
    }
}

/* ============================ 主流程 ============================ */

int main(int argc, char **argv)
{
    audio_aec_t      *pst_aec;
    uint32_t          u32_delay_ms = 100u;
    double            d_echo_gain  = 0.30;
    uint32_t          u32_delay_smp;
    uint32_t          u32_total;
    int16_t          *pi16_ref_all = NULL;   /**< 完整参考信号（一次生成）*/
    int16_t          *pi16_mic     = NULL;
    int16_t          *pi16_mic_in  = NULL;   /**< 处理【前】快照（算输入能量）*/
    uint64_t          u64_e_in  = 0u;
    uint64_t          u64_e_out = 0u;
    uint32_t          u32_f;
    audio_aec_stats_t st_stats;
    int32_t           s32_delay_meas = -1;
    int32_t           s32_conf       = 0;

    if (argc >= 2)
    {
        u32_delay_ms = (uint32_t)atoi(argv[1]);
    }
    if (argc >= 3)
    {
        d_echo_gain = atof(argv[2]);
    }
    if (0u == u32_delay_ms)
    {
        u32_delay_ms = 1u;
    }

    u32_delay_smp = (u32_delay_ms * TEST_RATE) / 1000u;
    u32_total     = TEST_FRAMES * TEST_FRAME;

    printf("==== AEC 确定性验证（合成回声）====\n");
    printf("  采样率        : %d Hz\n", TEST_RATE);
    printf("  帧长          : %d 样本 (%d ms)\n", TEST_FRAME,
           (TEST_FRAME * 1000) / TEST_RATE);
    printf("  ★ 真实回声延迟: %u ms (%u 样本)   ← 我造出来的\n",
           u32_delay_ms, u32_delay_smp);
    printf("  回声增益      : %.2f\n", d_echo_gain);
    printf("  总长          : %u ms（统计跳过前 %u ms 收敛期）\n",
           (TEST_FRAMES * TEST_FRAME * 1000) / TEST_RATE,
           (TEST_SKIP_FRAMES * TEST_FRAME * 1000) / TEST_RATE);
    printf("\n");

    /* ---- 一次性生成完整参考信号 ----
     * ★ 先生成再分帧，避免逐帧搬运导致的下标错误
     *   （第一版就是在这里写得太绕，很容易出错）。*/
    pi16_ref_all = (int16_t *)malloc((size_t)u32_total * sizeof(int16_t));
    pi16_mic     = (int16_t *)malloc((size_t)TEST_FRAME * sizeof(int16_t));
    pi16_mic_in  = (int16_t *)malloc((size_t)TEST_FRAME * sizeof(int16_t));

    if ((NULL == pi16_ref_all) || (NULL == pi16_mic) || (NULL == pi16_mic_in))
    {
        printf("❌ 缓冲分配失败（需要 %u KB）\n", (u32_total * 2) / 1024u);
        free(pi16_ref_all);
        free(pi16_mic);
        free(pi16_mic_in);
        return 1;
    }

    for (u32_f = 0u; u32_f < u32_total; u32_f++)
    {
        pi16_ref_all[u32_f] = prand16();
    }

    pst_aec = audio_aec_create(0);      /* 0 = 用默认滤波器长度 */
    if (NULL == pst_aec)
    {
        printf("❌ audio_aec_create 失败\n");
        free(pi16_ref_all);
        free(pi16_mic);
        free(pi16_mic_in);
        return 1;
    }

    printf("---- 开始喂帧 ----\n");

    for (u32_f = 0u; u32_f < TEST_FRAMES; u32_f++)
    {
        uint32_t u32_base = u32_f * TEST_FRAME;
        uint32_t u32_i;

        /* ① 造"麦克风"信号 = 参考延迟 D 个样本后 × 增益
         *  ★ 这就是回声的数学模型：y[n] = g · x[n-D]。
         *    真实房间还有混响（多径），这里只做单径 ——
         *    足够验证 AEC 是否工作，而且结果可解释。*/
        for (u32_i = 0u; u32_i < TEST_FRAME; u32_i++)
        {
            uint32_t u32_idx = u32_base + u32_i;

            if (u32_idx >= u32_delay_smp)
            {
                pi16_mic[u32_i] =
                    (int16_t)((double)pi16_ref_all[u32_idx - u32_delay_smp]
                              * d_echo_gain);
            }
            else
            {
                pi16_mic[u32_i] = 0;    /* 延迟还没到，头几帧无回声 */
            }
        }

        /* ② ★★ 处理【前】先快照 —— audio_aec_process 是**就地改写**，
         *     不先存一份就没法算输入能量，也就得不到 ERLE。
         *     （第一版就是漏了这一步，只能报"输出能量"，没有意义。）*/
        (void)memcpy(pi16_mic_in, pi16_mic,
                     (size_t)TEST_FRAME * sizeof(int16_t));

        /* ③ 写参考信号（模拟 GStreamer 下行）
         *  ★ 顺序与真实链路一致：参考先到（下行先播），
         *    麦克风后采（回声滞后 D）。*/
        (void)audio_aec_push_ref(pst_aec, &pi16_ref_all[u32_base], TEST_FRAME);

        /* ④ 消回声（就地改写 pi16_mic）*/
        (void)audio_aec_process(pst_aec, pi16_mic, TEST_FRAME);

        /* ⑤ 只统计收敛之后的帧 */
        if (u32_f >= TEST_SKIP_FRAMES)
        {
            u64_e_in  += frame_energy(pi16_mic_in, TEST_FRAME);
            u64_e_out += frame_energy(pi16_mic, TEST_FRAME);
        }
    }

    audio_aec_get_stats(pst_aec, &st_stats);
    (void)audio_aec_probe_delay(pst_aec, &s32_delay_meas, &s32_conf);

    printf("\n================ 结果 ================\n");

    printf("  [通道健康度]\n");
    printf("    处理帧数        : %llu\n",
           (unsigned long long)st_stats.u64_proc_frames);
    printf("    参考写入        : %llu 样本\n",
           (unsigned long long)st_stats.u64_ref_pushed);
    printf("    参考溢出丢弃    : %llu  ← 期望 0\n",
           (unsigned long long)st_stats.u64_ref_dropped);
    printf("    参考欠载(补零)  : %llu  ← 开始时环空，正常\n",
           (unsigned long long)st_stats.u64_ref_underrun);
    printf("    重同步次数      : %llu  ← 期望 0\n",
           (unsigned long long)st_stats.u64_ref_resync);
    printf("    环内残留        : %u 样本  ← 期望 ~0\n",
           (unsigned)st_stats.u32_ring_used);
    printf("    滤波器长度      : %u 样本 (%u ms)\n",
           (unsigned)st_stats.u32_filter_samples,
           (unsigned)(st_stats.u32_filter_samples * 1000u / TEST_RATE));

    printf("\n  [效果]\n");
    printf("    输入能量(含回声): %llu\n", (unsigned long long)u64_e_in);
    printf("    输出能量(消回声): %llu\n", (unsigned long long)u64_e_out);

    if ((0u != u64_e_in) && (0u != u64_e_out))
    {
        double d_erle = to_db((double)u64_e_in / (double)u64_e_out);

        printf("    ★★ 实测 ERLE    : %.1f dB\n", d_erle);

        if (d_erle > 6.0)
        {
            printf("       ⇒ ✅ AEC 在工作（回声被压下 %.1f dB）\n", d_erle);
        }
        else if (d_erle > 1.0)
        {
            printf("       ⇒ ⚠️ 有一点效果但很弱，可能没收敛好\n");
        }
        else
        {
            printf("       ⇒ ❌ AEC 几乎没起作用\n");
            printf("          先检查：真实延迟是否超过滤波器长度？\n");
        }
    }
    else
    {
        printf("    ⚠️ 能量为 0，无法算 ERLE（回声增益太小？）\n");
    }

    printf("\n  [延迟估计 vs 真值]\n");
    printf("    估计值          : %d ms (置信 %d%%)\n",
           s32_delay_meas, s32_conf);
    printf("    真值            : %u ms\n", u32_delay_ms);
    if (s32_delay_meas >= 0)
    {
        int32_t s32_diff = s32_delay_meas - (int32_t)u32_delay_ms;

        if (s32_diff < 0) { s32_diff = -s32_diff; }
        printf("    误差            : %d ms  %s\n", s32_diff,
               (s32_diff <= 40) ? "⇒ ✅ 可信" : "⇒ ⚠️ 偏差偏大");
    }
    else
    {
        printf("    ⇒ 拿不到估计（滤波器未收敛或冲激响应全 0）\n");
    }

    printf("\n  [库内部 ERLE 统计（整数近似，供对照）]\n");
    printf("    %d dB   ← 与上面实测值应当接近\n", st_stats.s32_erle_db);

    printf("\n======================================\n");

    free(pi16_ref_all);
    free(pi16_mic);
    free(pi16_mic_in);
    audio_aec_destroy(pst_aec);

    printf("==== 完成 ====\n");

    return 0;
}
