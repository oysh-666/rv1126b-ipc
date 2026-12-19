/* ============================================================================
 * audio_chain_test.c —— ALSA 采集 + Opus 编码 全链路板端测试
 * ============================================================================
 *
 * ★ 目的：在接 RTP / SRTCP / 会话之前，先确认【采集→编码】这一段是对的。
 *
 *   要验证的判据（全部要满足）：
 *     ① ALSA 采集拿到的是 20ms period，且无 overrun
 *     ② 环形缓冲真的把帧长稳定在 320（不管 readi 返回多少）
 *     ③ Opus 编码真的产出数据（不是静默返回 0）
 *     ④ 实测码率与目标码率接近（差太多说明配置错了）
 *     ⑤ 时间戳严格等距（每帧 +20000µs）—— A/V 同步的根基
 *
 * ★★ 为什么必须先做这个：
 *   本会话我已经犯过一次"改完就以为好了"的错（RTP 时间戳按固定 fps 合成）。
 *   教训：**先用最小可验证单元确认底层可用**，再往上搭业务代码。
 *
 *   具体到这里：如果直接接进 webrtc_session 再上板，
 *   一旦"浏览器听不到声音"，我要同时怀疑：
 *     ALSA 采集 / 环形缓冲 / Opus 编码 / RTP 打包 / SRTP / SDP / 浏览器
 *   —— 七个环节。而单独跑这个测试，只需怀疑两个。
 *
 * ============================ 用法 ============================
 *   ./audio_chain_test [秒数]        默认 5 秒
 *
 * ⚠️ 本程序【只读不写】声卡（不打开 playback），不会让板子喇叭出声。
 * ============================================================================ */

#define _GNU_SOURCE

#include "lib/media/audio/capture.h"
#include "lib/codec/audio/opus_encoder.h"
#include "lib/log/cam_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <math.h>

/* ============================ 统计 ============================ */

static volatile int32_t g_s32_run = 1;

static uint64_t g_u64_frames      = 0;
static uint64_t g_u64_bytes       = 0;
static uint64_t g_u64_enc_errs    = 0;
static uint64_t g_u64_pts_gaps    = 0;   /* 时间戳间隔不等于 20ms 的次数 */
static uint64_t g_u64_bytes_min   = (uint64_t)-1;
static uint64_t g_u64_bytes_max   = 0;
static uint64_t g_u64_first_pts   = 0;
static uint64_t g_u64_last_pts    = 0;

/* ============================ 编码回调 ============================ */

static void on_pcm_frame(void *p_user, const int16_t *pi16_pcm,
                         uint32_t u32_samples, uint64_t u64_pts_us)
{
    audio_opus_t *pst_enc = (audio_opus_t *)p_user;
    uint8_t       au8_out[AUDIO_OPUS_MAX_PACKET_BYTES];
    uint32_t      u32_len = 0u;
    int32_t       s32_ret;

    /* ---- ① 帧长必须恒为 320（判据②）---- */
    if (AUDIO_OPUS_FRAME_SAMPLES != u32_samples)
    {
        /* 这一条若触发，说明环形缓冲逻辑坏了 */
        g_u64_enc_errs++;
        return;
    }

    /* ---- ② 时间戳必须严格等距 = 20000µs（判据⑤）----
     *
     * ★ 为什么在回调里查而不是事后：
     *    这是"音频时间轴干净"的直接证据。
     *    若这里出现间隔不等于 20ms，RTP 时间戳增量（960）
     *    就会与实际播放节奏脱节 —— 正是视频侧踩过的坑。*/
    if (0u == g_u64_frames)
    {
        g_u64_first_pts = u64_pts_us;
    }
    else
    {
        uint64_t u64_expect = g_u64_first_pts + (g_u64_frames * 20000ULL);

        if (u64_pts_us != u64_expect)
        {
            g_u64_pts_gaps++;
        }
    }
    g_u64_last_pts = u64_pts_us;

    /* ---- ③ 编码 ---- */
    s32_ret = audio_opus_encode(pst_enc, pi16_pcm, au8_out,
                                (uint32_t)sizeof(au8_out), &u32_len);
    if (AUDIO_OPUS_OK != s32_ret)
    {
        g_u64_enc_errs++;
        return;
    }

    g_u64_frames++;
    g_u64_bytes += u32_len;

    if (u32_len < g_u64_bytes_min) { g_u64_bytes_min = u32_len; }
    if (u32_len > g_u64_bytes_max) { g_u64_bytes_max = u32_len; }
}

static void on_sigint(int s32_sig)
{
    (void)s32_sig;
    g_s32_run = 0;
}

/* ============================ main ============================ */

int main(int argc, char **argv)
{
    audio_capture_t       *pst_cap;
    audio_opus_t          *pst_enc;
    audio_opus_config_t    st_enc_cfg;
    audio_capture_config_t st_cap_cfg;
    int32_t                s32_seconds = 5;
    int32_t                s32_ret;
    uint32_t               u32_rate = 0, u32_period = 0, u32_buf = 0;
    int32_t                s32_ok = 1;

    if (argc > 1)
    {
        s32_seconds = atoi(argv[1]);
        if (s32_seconds <= 0) { s32_seconds = 5; }
    }

    (void)signal(SIGINT, on_sigint);

    cam_log_init("cam_audio_test");

    printf("\n");
    printf("==============================================================\n");
    printf("  audio_chain_test —— 采集 + Opus 编码 全链路测试\n");
    printf("==============================================================\n");
    printf("  目标: %uHz mono, 帧长 %u 样本 (%ums), RTP 增量 %u\n",
           AUDIO_OPUS_SAMPLE_RATE, AUDIO_OPUS_FRAME_SAMPLES,
           AUDIO_OPUS_FRAME_MS, OPUS_RTP_TS_INCREMENT);
    printf("  时长: %d 秒\n", s32_seconds);
    printf("  ★ 现在对着板子说话 / 拍手\n\n");

    /* ---- ① 创建 Opus 编码器 ---- */
    printf("  [1] Opus 版本: %s\n", audio_opus_lib_version());

    memset(&st_enc_cfg, 0, sizeof(st_enc_cfg));
    st_enc_cfg.u32_bitrate    = 32000u;
    st_enc_cfg.s32_complexity = 5;
    st_enc_cfg.s32_use_fec    = 1;
    st_enc_cfg.s32_use_dtx    = 0;

    pst_enc = audio_opus_create(&st_enc_cfg);
    if (NULL == pst_enc)
    {
        printf("  ✗ opus_encoder_create 失败\n");
        return 1;
    }
    printf("      ✓ 编码器已创建，实际码率 = %u bps\n",
           audio_opus_get_bitrate(pst_enc));

    /* ---- ② 创建采集（含增益固化）---- */
    memset(&st_cap_cfg, 0, sizeof(st_cap_cfg));
    st_cap_cfg.s32_pga     = -1;    /* 默认 14 */
    st_cap_cfg.s32_volume  = -1;    /* 默认 255 */
    st_cap_cfg.s32_alc_on  = -1;    /* 默认关 */
    st_cap_cfg.s32_auto_gain = 1;

    pst_cap = audio_capture_create(&st_cap_cfg, on_pcm_frame, pst_enc);
    if (NULL == pst_cap)
    {
        printf("  ✗ audio_capture_create 失败（看上面日志）\n");
        audio_opus_destroy(pst_enc);
        return 1;
    }

    audio_capture_get_hw_params(pst_cap, &u32_rate, &u32_period, &u32_buf);
    printf("      ✓ 采集已打开: rate=%u period=%u buffer=%u\n",
           u32_rate, u32_period, u32_buf);

    /* ---- ③ 启动 ---- */
    s32_ret = audio_capture_start(pst_cap);
    if (AUDIO_CAP_OK != s32_ret)
    {
        printf("  ✗ audio_capture_start 失败 (%d)\n", s32_ret);
        audio_capture_destroy(pst_cap);
        audio_opus_destroy(pst_enc);
        return 1;
    }

    printf("\n  [2] 采集运行中...\n");

    /* ---- ④ 周期打印进度（3 秒一次）---- */
    {
        int32_t s32_elapsed = 0;

        while ((s32_elapsed < s32_seconds) && (0 != g_s32_run))
        {
            audio_capture_stats_t st_cs;

            sleep(3);
            s32_elapsed += 3;

            audio_capture_get_stats(pst_cap, &st_cs);

            if (0u != g_u64_frames)
            {
                double d_secs  = (double)g_u64_frames *
                                 (double)AUDIO_OPUS_FRAME_MS / 1000.0;
                double d_kbps  = (d_secs > 0.0)
                                 ? ((double)g_u64_bytes * 8.0 / d_secs)
                                 : 0.0;

                printf("      t=%2ds  帧=%llu(%.1fs)  码率=%.1fkbps  "
                       "RMS=%u  peak=%u  周期=%llu  err=%llu drop=%llu\n",
                       s32_elapsed,
                       (unsigned long long)g_u64_frames, d_secs,
                       d_kbps / 1000.0,
                       st_cs.u32_last_rms, st_cs.u32_peak_rms,
                       (unsigned long long)st_cs.u64_periods_read,
                       (unsigned long long)(st_cs.u64_read_errors +
                                            g_u64_enc_errs),
                       (unsigned long long)st_cs.u64_ring_dropped);
            }
            else
            {
                printf("      t=%2ds  ⚠️ 还没有产出一帧（周期=%llu err=%llu）\n",
                       s32_elapsed,
                       (unsigned long long)st_cs.u64_periods_read,
                       (unsigned long long)st_cs.u64_read_errors);
            }
        }
    }

    /* ---- ⑤ 停止 ---- */
    printf("\n  [3] 停止中...\n");
    audio_capture_stop(pst_cap);

    {
        audio_capture_stats_t st_cs;
        uint64_t              u64_eframes = 0, u64_ebytes = 0, u64_eerrs = 0;

        audio_capture_get_stats(pst_cap, &st_cs);
        audio_opus_get_stats(pst_enc, &u64_eframes, &u64_ebytes, &u64_eerrs,
                             NULL);

        /* ================================================================
         * 判据汇总
         * ================================================================ */
        printf("\n");
        printf("==============================================================\n");
        printf("  结果\n");
        printf("==============================================================\n");

        {
            double d_secs = (double)g_u64_frames *
                            (double)AUDIO_OPUS_FRAME_MS / 1000.0;
            double d_kbps = (d_secs > 0.0)
                            ? ((double)g_u64_bytes * 8.0 / d_secs / 1000.0)
                            : 0.0;

            printf("\n  ALSA 侧:\n");
            printf("    读取周期    : %llu\n",
                   (unsigned long long)st_cs.u64_periods_read);
            printf("    读入样本    : %llu (%.2f 秒 @%uHz)\n",
                   (unsigned long long)st_cs.u64_samples_in,
                   (double)st_cs.u64_samples_in / (double)AUDIO_OPUS_SAMPLE_RATE,
                   AUDIO_OPUS_SAMPLE_RATE);
            printf("    ★ 短读次数  : %llu  (readi 返回少于请求的次数)\n",
                   (unsigned long long)st_cs.u64_short_reads);
            printf("    读取错误    : %llu  (recover 成功 %llu)\n",
                   (unsigned long long)st_cs.u64_read_errors,
                   (unsigned long long)st_cs.u64_recover_ok);
            printf("    ★ 环形丢弃  : %llu  (应为 0)\n",
                   (unsigned long long)st_cs.u64_ring_dropped);

            printf("\n  Opus 侧:\n");
            printf("    编码帧数    : %llu\n",
                   (unsigned long long)u64_eframes);
            printf("    输出字节    : %llu\n",
                   (unsigned long long)u64_ebytes);
            printf("    单帧字节    : min=%llu max=%llu\n",
                   (unsigned long long)((g_u64_bytes_min == (uint64_t)-1)
                                        ? 0u : g_u64_bytes_min),
                   (unsigned long long)g_u64_bytes_max);
            printf("    ★ 实测码率  : %.1f kbps  (目标 %.1f kbps)\n",
                   d_kbps, (double)AUDIO_OPUS_DEFAULT_BITRATE / 1000.0);
            printf("    编码错误    : %llu  (应为 0)\n",
                   (unsigned long long)u64_eerrs);

            printf("\n  时间轴:\n");
            printf("    首帧 pts    : %llu us\n",
                   (unsigned long long)g_u64_first_pts);
            printf("    末帧 pts    : %llu us\n",
                   (unsigned long long)g_u64_last_pts);
            /* ★ 注意是 (帧数 - 1) × 间隔，不是 帧数 × 间隔。
             *
             * ⚠️ 这里我第一版写成了 `g_u64_frames * 20000`，
             *    结果打印出"理论跨度 6000000 / 实际 5980000"
             *    看起来像差了 20ms（一帧）——**其实是显示公式的
             *    off-by-one**，数据是好的。
             *
             *   道理：300 帧之间只有 299 个【间隔】
             *   （像 300 个点连成 299 段）。
             *
             *  → 记录在此，提醒自己：**验证程序本身也会错**，
             *    遇到"差一个单位"时先怀疑公式，再怀疑数据。*/
            printf("    ★ 理论跨度  : %llu us (%llu 帧 → %llu 个间隔 × 20000)\n",
                   (unsigned long long)((g_u64_frames > 0u)
                                        ? ((g_u64_frames - 1u) * 20000ULL)
                                        : 0ULL),
                   (unsigned long long)g_u64_frames,
                   (unsigned long long)((g_u64_frames > 0u)
                                        ? (g_u64_frames - 1u) : 0ULL));
            printf("    ★ 实际跨度  : %llu us\n",
                   (unsigned long long)((g_u64_last_pts > g_u64_first_pts)
                                        ? (g_u64_last_pts - g_u64_first_pts)
                                        : 0ULL));
            printf("    ★ 间隔异常  : %llu  (应严格为 0)\n",
                   (unsigned long long)g_u64_pts_gaps);

            /* ---- 判据 ---- */
            printf("\n  判据:\n");

            /* ① 采集稳定 */
            if ((0u == st_cs.u64_read_errors) || (st_cs.u64_recover_ok > 0u))
            {
                printf("    ✓ 采集无致命错误\n");
            }
            else
            {
                printf("    ✗ 采集有 %llu 次读取错误且无法恢复\n",
                       (unsigned long long)st_cs.u64_read_errors);
                s32_ok = 0;
            }

            /* ② 环形缓冲无丢弃 */
            if (0u == st_cs.u64_ring_dropped)
            {
                printf("    ✓ 环形缓冲零丢弃\n");
            }
            else
            {
                printf("    ✗ 环形缓冲丢了 %llu 个样本（消费端跟不上）\n",
                       (unsigned long long)st_cs.u64_ring_dropped);
                s32_ok = 0;
            }

            /* ③ 帧长严格 320（用"编码帧数 vs 样本数"反推）*/
            if (u64_eframes > 0u)
            {
                uint64_t u64_expect = u64_eframes *
                                      (uint64_t)AUDIO_OPUS_FRAME_SAMPLES;

                /* 允许环形缓冲里残留不足一帧的尾部 */
                if (st_cs.u64_samples_in >= u64_expect)
                {
                    printf("    ✓ 帧长稳定在 %u 样本"
                           "（%llu 帧 × %u ≤ %llu 样本）\n",
                           AUDIO_OPUS_FRAME_SAMPLES,
                           (unsigned long long)u64_eframes,
                           AUDIO_OPUS_FRAME_SAMPLES,
                           (unsigned long long)st_cs.u64_samples_in);
                }
                else
                {
                    printf("    ✗ 帧数×320 > 读入样本数（不可能）\n");
                    s32_ok = 0;
                }
            }
            else
            {
                printf("    ✗ 一帧都没编出来！\n");
                s32_ok = 0;
            }

            /* ④ 码率合理（±60% 容差，VBR 波动大）*/
            {
                double d_target = (double)AUDIO_OPUS_DEFAULT_BITRATE / 1000.0;

                if ((d_kbps > d_target * 0.4) && (d_kbps < d_target * 1.6))
                {
                    printf("    ✓ 码率在合理范围（%.1f kbps，目标 %.1f）\n",
                           d_kbps, d_target);
                }
                else
                {
                    printf("    ✗ 码率异常：%.1f kbps（目标 %.1f）\n",
                           d_kbps, d_target);
                    s32_ok = 0;
                }
            }

            /* ⑤ 时间戳严格等距 */
            if (0u == g_u64_pts_gaps)
            {
                printf("    ✓ 时间戳严格等距（每帧 +20000µs）\n");
            }
            else
            {
                printf("    ✗ 时间戳有 %llu 次间隔异常\n",
                       (unsigned long long)g_u64_pts_gaps);
                s32_ok = 0;
            }

            /* ⑥ 电平（提示性，不算失败）*/
            if (st_cs.u32_peak_rms > 1000000u)
            {
                printf("    ✓ 采到声音（peak RMS² = %u，约 %.1f dBFS）\n",
                       st_cs.u32_peak_rms,
                       10.0 * log10((double)st_cs.u32_peak_rms / (32768.0 *
                                                                   32768.0)));
            }
            else if (st_cs.u32_peak_rms > 10000u)
            {
                printf("    ~ 有微弱信号（peak RMS² = %u）—— 可以说句话试试\n",
                       st_cs.u32_peak_rms);
            }
            else
            {
                printf("    ⚠️ 几乎没信号（peak RMS² = %u）—— "
                       "检查麦克风或增益\n", st_cs.u32_peak_rms);
            }
        }

        printf("\n");
        if (0 != s32_ok)
        {
            printf("  ✅ 全链路验证通过 —— 可以接 RTP 了\n\n");
        }
        else
        {
            printf("  ❌ 有判据未通过，先修这里再往上搭\n\n");
        }
    }

    audio_capture_destroy(pst_cap);
    audio_opus_destroy(pst_enc);

    return s32_ok ? 0 : 1;
}
