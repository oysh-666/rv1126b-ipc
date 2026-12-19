/**
 * @file    media_audio_talk.c
 * @brief   音频对讲发送链路实现（Phase D）
 *
 * 链路：ALSA 采集回调 → 环形缓冲凑 20ms 整帧 → Opus 编码 → bridge 扇出
 *
 * ★ 本文件不含任何编解码/采集实现，只负责"接起来"。
 *   设计理由、线程模型、PTS 规则见 media_audio_talk.h 的文件头。
 */

#include "src/media/media_audio_talk.h"

#include <stdlib.h>
#include <string.h>

#include "lib/media/audio/capture.h"
#include "lib/media/audio/ring.h"
#include "lib/log/cam_log.h"
#include "lib/codec/audio/opus_encoder.h"

/* ============================ 常量 ============================ */

/** 环形缓冲容量（样本数）。取 2 秒：
 *  ★ 16kHz × 2s = 32000 样本 = 64KB，占用可忽略。
 *  ★ 为什么留这么大余量：正常情况它会被"边进边出"地维持在
 *    不足一帧（<320）的水平；一旦看到它涨起来，
 *    就是"采集快于编码/发送"的明确信号 —— 大容量让我们有时间观察。*/
#define TALK_RING_SAMPLES   (AUDIO_OPUS_SAMPLE_RATE * 2u)

/* ============================ 结构与内部 ============================ */

struct media_audio_talk_t
{
    wrtc_bridge_t   *pst_bridge;    /**< 不持有所有权 */
    audio_capture_t *pst_cap;
    audio_opus_t    *pst_opus;

    audio_ring_t     st_ring;
    int16_t         *pi16_ring;     /**< 环形缓冲内存（随之 free）*/

    uint64_t         u64_callbacks;
    uint64_t         u64_encoded;
    uint64_t         u64_encode_err;
    uint64_t         u64_bridge_pushed;
    uint64_t         u64_ring_peak;

    int32_t          s32_started;
};

/**
 * @brief   采集回调 —— ★ 跑在 ALSA 采集线程里
 *
 * @param   u32_samples  本次读到的样本数（通常是 period 大小，不是 320）
 * @param   u64_pts_us   本次这批样本的**起始**采集时刻（微秒）
 *
 * @note    ★ 一次回调可能够 0 帧、1 帧、或好几帧 —— 必须用 while。
 *          ⚠️ 绝不能假定 u32_samples == AUDIO_OPUS_FRAME_SAMPLES：
 *             ALSA 的 period 由驱动协商决定（实测多见 256/512/1024），
 *             与 Opus 的 320 没有整除关系。
 *             这就是环形缓冲存在的**唯一**理由。
 */
static void on_capture_pcm(void *p_user, const int16_t *pi16_pcm,
                           uint32_t u32_samples, uint64_t u64_pts_us)
{
    media_audio_talk_t *pst_talk = (media_audio_talk_t *)p_user;
    int16_t             ai16_frame[AUDIO_OPUS_FRAME_SAMPLES];
    uint8_t             au8_pkt[AUDIO_OPUS_MAX_PACKET_BYTES];
    uint32_t            u32_pending;
    uint64_t            u64_pts_base;
    uint32_t            u32_frame_idx = 0u;
    uint32_t            u32_now;

    if ((NULL == pst_talk) || (NULL == pi16_pcm))
    {
        return;
    }
    pst_talk->u64_callbacks++;

    /* ★ 先记下"本次回调之前"残留的样本数：
     *   它们属于**上一次**回调的时间段，比 u64_pts_us 更早。
     *   后面算 PTS 要往前退这么多，否则每帧的时间轴会整体后移
     *   （误差虽小但会随回调次数累积）。*/
    u32_pending = audio_ring_count(&pst_talk->st_ring);

    audio_ring_push(&pst_talk->st_ring, pi16_pcm, u32_samples);

    u32_now = audio_ring_count(&pst_talk->st_ring);
    if (u32_now > pst_talk->u64_ring_peak)
    {
        pst_talk->u64_ring_peak = u32_now;
    }

    /* ★ 往前退 pending 个样本的时间（微秒）。
     *   加下溢保护：u64 一旦回绕会变成天文数字，宁可取 0。*/
    {
        uint64_t u64_back_us =
            ((uint64_t)u32_pending * 1000000u) / (uint64_t)AUDIO_OPUS_SAMPLE_RATE;

        u64_pts_base = (u64_pts_us > u64_back_us)
                           ? (u64_pts_us - u64_back_us)
                           : 0u;
    }

    /* ★ while 而非 if：一次回调可能凑出好几帧 */
    while (AUDIO_OPUS_FRAME_SAMPLES <= audio_ring_count(&pst_talk->st_ring))
    {
        uint32_t u32_len = 0u;
        uint64_t u64_pts;

        if (0 == audio_ring_pop(&pst_talk->st_ring, ai16_frame,
                                AUDIO_OPUS_FRAME_SAMPLES))
        {
            break;      /* 理论不会走到（上面刚判断过数量够）*/
        }

        if (AUDIO_OPUS_OK != audio_opus_encode(pst_talk->pst_opus, ai16_frame,
                                               au8_pkt, (uint32_t)sizeof(au8_pkt),
                                               &u32_len))
        {
            pst_talk->u64_encode_err++;
            /* ★ 限流打日志：这是实时线程，只能在开头几次打 */
            if (pst_talk->u64_encode_err <= 5u)
            {
                CAM_LOG_ERR("[talk] !! Opus encode failed (occurrence %llu) - no packet sent",
                        (unsigned long long)pst_talk->u64_encode_err);
            }
            u32_frame_idx++;
            continue;
        }

        if (0u == u32_len)
        {
            /* Opus 在正常配置下（DTX 关闭）不会返回 0 长度，
             * 长度 0 说明有异常，跳过但计入编码错误便于发现。*/
            pst_talk->u64_encode_err++;
            u32_frame_idx++;
            continue;
        }

        pst_talk->u64_encoded++;

        /* ★ 本帧的起始时刻 = 基准 + 已消费帧数 × 帧长 */
        u64_pts = u64_pts_base +
                  ((uint64_t)u32_frame_idx * (uint64_t)AUDIO_OPUS_FRAME_MS * 1000u);

        /* ★ 前几帧打详细日志：一次就能看出“编码是否成功、包多大、
         *   PTS 是否单调递增” */
        if (pst_talk->u64_encoded <= 3u)
        {
            CAM_LOG("[talk] encode #%llu: %u samples -> %u bytes, pts=%llums"
                    " (callback got %u samples)",
                    (unsigned long long)pst_talk->u64_encoded,
                    (unsigned)AUDIO_OPUS_FRAME_SAMPLES,
                    (unsigned)u32_len,
                    (unsigned long long)(u64_pts / 1000u),
                    (unsigned)u32_samples);
        }

        /* ★ 没有会话时返回 0 —— 这是正常状态（还没人打开网页），
         *   不是错误，所以不当作失败计数。*/
        (void)wrtc_bridge_push_audio(pst_talk->pst_bridge, au8_pkt,
                                     u32_len, u64_pts);
        pst_talk->u64_bridge_pushed++;

        u32_frame_idx++;
    }

    return;
}

/* ============================ 生命周期 ============================ */

media_audio_talk_t *media_audio_talk_create(wrtc_bridge_t *pst_bridge)
{
    media_audio_talk_t     *pst_talk;
    audio_capture_config_t  st_cap_cfg;
    audio_opus_config_t     st_opus_cfg;

    if (NULL == pst_bridge)
    {
        return NULL;
    }

    pst_talk = (media_audio_talk_t *)calloc(1u, sizeof(*pst_talk));
    if (NULL == pst_talk)
    {
        return NULL;
    }
    pst_talk->pst_bridge = pst_bridge;

    /* ---- 环形缓冲：结构与内存一起分配 ---- */
    pst_talk->pi16_ring = (int16_t *)malloc((size_t)TALK_RING_SAMPLES *
                                            sizeof(int16_t));
    if (NULL == pst_talk->pi16_ring)
    {
        CAM_LOG_ERR("[talk] !! ring buffer allocation failed (%u samples)",
                (unsigned)TALK_RING_SAMPLES);
        free(pst_talk);
        return NULL;
    }

    if (0 != audio_ring_init(&pst_talk->st_ring, pst_talk->pi16_ring,
                             TALK_RING_SAMPLES))
    {
        CAM_LOG_ERR("[talk] !! ring buffer init failed");
        free(pst_talk->pi16_ring);
        free(pst_talk);
        return NULL;
    }

    /* ---- Opus 编码器 ----
     * ★ 全用默认值（结构体清零 + 字段填"用默认"的哨兵）：
     *     采样率 16000 / 单声道 / 20ms / 32kbps / VOIP 模式
     *   ⚠️ 这里**不能**覆盖采样率 —— 它与 AUDIO_OPUS_FRAME_SAMPLES
     *      和 bridge 的 caps 必须三者一致（bridge 侧有校验告警）。*/
    (void)memset(&st_opus_cfg, 0, sizeof(st_opus_cfg));
    st_opus_cfg.u32_bitrate    = 0u;    /* 0 = 用默认 32kbps */
    st_opus_cfg.s32_complexity = -1;    /* -1 = 用库默认 */
    st_opus_cfg.s32_use_fec    = 1;     /* ★ 抗丢包优先（面试卖点之一）*/
    st_opus_cfg.s32_use_dtx    = 0;     /* ★ 关：DTX 会让时间戳跳跃、难排障 */
    st_opus_cfg.s32_vbr        = -1;    /* -1 = 用库默认（开）*/

    pst_talk->pst_opus = audio_opus_create(&st_opus_cfg);
    if (NULL == pst_talk->pst_opus)
    {
        CAM_LOG_ERR("[talk] !! Opus encoder creation failed");
        free(pst_talk->pi16_ring);
        free(pst_talk);
        return NULL;
    }

    /* ---- ALSA 采集 ----
     * ★ 全 -1 = 用 audio_capture 的默认（含 codec 增益固化）。
     *   ⚠️ 增益必须由采集模块负责：出厂 PGA=0 时录到的是 −66dBFS
     *      的噪声，"有数据但无声"，且从 WebRTC 这侧完全看不出原因。*/
    (void)memset(&st_cap_cfg, 0, sizeof(st_cap_cfg));
    st_cap_cfg.s32_pga       = -1;
    st_cap_cfg.s32_volume    = -1;
    st_cap_cfg.s32_alc_on    = -1;
    st_cap_cfg.s32_auto_gain = -1;
    st_cap_cfg.s32_denoise_on = -1;
    st_cap_cfg.s32_denoise_db = 0;

    pst_talk->pst_cap = audio_capture_create(&st_cap_cfg, on_capture_pcm,
                                             pst_talk);
    if (NULL == pst_talk->pst_cap)
    {
        CAM_LOG_ERR("[talk] !! audio capture creation failed (ALSA device busy?)");
        audio_opus_destroy(pst_talk->pst_opus);
        free(pst_talk->pi16_ring);
        free(pst_talk);
        return NULL;
    }

    CAM_LOG("[talk] audio talk created: %uHz/%uch, %ums/frame (%u samples),"
            " FEC=on DTX=off, ring %u samples",
            (unsigned)AUDIO_OPUS_SAMPLE_RATE,
            (unsigned)AUDIO_OPUS_CHANNELS,
            (unsigned)AUDIO_OPUS_FRAME_MS,
            (unsigned)AUDIO_OPUS_FRAME_SAMPLES,
            (unsigned)TALK_RING_SAMPLES);

    return pst_talk;
}

int32_t media_audio_talk_start(media_audio_talk_t *pst_talk)
{
    if (NULL == pst_talk)
    {
        return -1;
    }
    if (0 != pst_talk->s32_started)
    {
        return 0;       /* 幂等 */
    }

    if (0 != audio_capture_start(pst_talk->pst_cap))
    {
        CAM_LOG_ERR("[talk] !! audio capture start failed");
        return -2;
    }

    pst_talk->s32_started = 1;
    CAM_LOG_NOTICE("[talk] * audio uplink started"
            " (speak into the board mic - browser will hear it)");

    return 0;
}

void media_audio_talk_stop(media_audio_talk_t *pst_talk)
{
    if ((NULL == pst_talk) || (0 == pst_talk->s32_started))
    {
        return;
    }

    audio_capture_stop(pst_talk->pst_cap);
    pst_talk->s32_started = 0;

    CAM_LOG("[talk] audio uplink stopped (callbacks %llu, encoded %llu frames,"
            " encode errors %llu, pushed to bridge %llu,"
            " ring peak %llu samples)",
            (unsigned long long)pst_talk->u64_callbacks,
            (unsigned long long)pst_talk->u64_encoded,
            (unsigned long long)pst_talk->u64_encode_err,
            (unsigned long long)pst_talk->u64_bridge_pushed,
            (unsigned long long)pst_talk->u64_ring_peak);

    return;
}

void media_audio_talk_destroy(media_audio_talk_t *pst_talk)
{
    if (NULL == pst_talk)
    {
        return;
    }

    media_audio_talk_stop(pst_talk);

    if (NULL != pst_talk->pst_opus)
    {
        audio_opus_destroy(pst_talk->pst_opus);
        pst_talk->pst_opus = NULL;
    }
    if (NULL != pst_talk->pst_cap)
    {
        audio_capture_destroy(pst_talk->pst_cap);
        pst_talk->pst_cap = NULL;
    }

    free(pst_talk->pi16_ring);
    free(pst_talk);

    return;
}

int32_t media_audio_talk_set_aec(media_audio_talk_t *pst_talk,
                                 audio_aec_t *pst_aec)
{
    if (NULL == pst_talk)
    {
        return -1;
    }

    /* ★ 只做转发：真正的顺序约束（AEC → 降噪 → 回调）
     *   由 audio_capture_set_aec 内部保证 —— 见那个函数的说明。*/
    if (AUDIO_CAP_OK != audio_capture_set_aec(pst_talk->pst_cap, pst_aec))
    {
        CAM_LOG_ERR("[talk] !! AEC attach failed (capture already started?)");
        return -2;
    }

    return 0;
}

void media_audio_talk_get_stats(const media_audio_talk_t *pst_talk,
                                media_audio_talk_stats_t *pst_out)
{
    uint64_t u64_dropped = 0u;

    if ((NULL == pst_talk) || (NULL == pst_out))
    {
        return;
    }

    (void)memset(pst_out, 0, sizeof(*pst_out));

    audio_ring_get_stats(&pst_talk->st_ring, NULL, NULL, &u64_dropped, NULL);

    pst_out->u64_pcm_callbacks = pst_talk->u64_callbacks;
    pst_out->u64_encoded       = pst_talk->u64_encoded;
    pst_out->u64_encode_err    = pst_talk->u64_encode_err;
    pst_out->u64_bridge_pushed = pst_talk->u64_bridge_pushed;
    pst_out->u64_ring_peak     = pst_talk->u64_ring_peak;
    pst_out->u64_ring_drop     = u64_dropped;

    return;
}
