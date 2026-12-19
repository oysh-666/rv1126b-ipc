/**
 * @file    opus_encoder.c
 * @brief   Opus 编码器封装实现 —— 关卡 10
 * @author  oysh
 * @date    2026-09-21
 *
 * 设计原则：
 *   · 只做编码，不碰 ALSA / 网络 / 线程（纯逻辑，可单测）
 *   · 所有 opus_* 的返回码都要检查 —— 漏一个就可能变成"静默无声"
 */

#include "lib/codec/audio/opus_encoder.h"

#include <stdlib.h>
#include <string.h>
#include <opus/opus.h>

/* ============================ 内部结构 ============================ */

struct audio_opus_t
{
    OpusEncoder *pst_op;            /**< libopus 的句柄 */

    uint32_t     u32_bitrate;       /**< 当前目标码率 */

    /* ---- 统计（诊断用，不加锁：单线程调用编码）---- */
    uint64_t     u64_frames;
    uint64_t     u64_bytes;
    uint64_t     u64_errs;
    uint32_t     u32_last_len;
};

/* ============================ 内部辅助 ============================ */

/**
 * @brief 关闭 libopus 原生编码器句柄
 *
 * ★ 为什么包一层（而不是到处直接写 opus_encoder_destroy）：
 *   本模块自己的销毁函数叫 `audio_opus_destroy`，
 *   而 libopus 的叫 `opus_encoder_destroy` —— 名字不同但极易看错。
 *   包一层后，"关 libopus 句柄"与"关本模块句柄"在代码里
 *   一眼可辨，不会误把本模块的 destroy 用到 libopus 指针上。
 *
 * ⚠️ 另一个必须包一层的理由：libopus 的 `opus_encoder_destroy`
 *    在【创建失败的错误路径】里也要调（清理半成品），
 *    而那时我们自己的 audio_opus_t 还没分配出来。
 */
static void audio_opus_lib_close(OpusEncoder *pst_op)
{
    if (NULL != pst_op)
    {
        opus_encoder_destroy(pst_op);
    }
}

/* ============================ 实现 ============================ */

const char *audio_opus_lib_version(void)
{
    /* ★ opus_get_version_string() 返回静态字符串，不会 NULL。
     *   这个函数存在的价值：上板第一件事就调它，
     *   能立刻区分"库没加载"（找不到符号 → 程序起不来）
     *   与"库加载了但版本不对"（字符串不对）。*/
    return opus_get_version_string();
}

audio_opus_t *audio_opus_create(const audio_opus_config_t *pst_cfg)
{
    audio_opus_t           *pst_enc;
    audio_opus_config_t     st_cfg;
    int                       s32_err = 0;
    OpusEncoder              *pst_op;
    int32_t                   s32_ret;

    /* ---- 1. 配置默认值 ---- */
    if (NULL != pst_cfg)
    {
        st_cfg = *pst_cfg;
    }
    else
    {
        memset(&st_cfg, 0, sizeof(st_cfg));
    }

    if (0u == st_cfg.u32_bitrate)
    {
        st_cfg.u32_bitrate = AUDIO_OPUS_DEFAULT_BITRATE;
    }
    if ((-1 == st_cfg.s32_complexity) || (0 == st_cfg.s32_complexity))
    {
        /* ★ 用库里推荐的默认值（不是 0，0 表示"最低复杂度"）
         *
         * ⚠️ 注意 opus 的复杂度语义：0 = 最快但最差，10 = 最慢但最好。
         *    所以要"默认"不能填 0 —— 那是最低质量。
         *    OPUS_SET_COMPLEXITY 的合法范围是 0~10。
         */
        st_cfg.s32_complexity = 5;
    }
    if (-1 == st_cfg.s32_use_fec)
    {
        st_cfg.s32_use_fec = 1;     /* 默认开 FEC（抗丢包，见头文件说明）*/
    }
    if (-1 == st_cfg.s32_use_dtx)
    {
        st_cfg.s32_use_dtx = 0;     /* 默认关 DTX（否则"没声音"难判）*/
    }
    if (-1 == st_cfg.s32_vbr)
    {
        st_cfg.s32_vbr = 1;
    }

    /* ---- 2. 创建编码器 ----
     *
     * ★ 调的是 libopus 的 opus_encoder_create()。
     *   ⚠️ 注意本模块的公开函数叫 audio_opus_create() ——
     *      一开始我把它命名成 opus_encoder_create()，
     *      与 libopus 同名，C 里同翻译单元不允许两个同名函数
     *      （参数不同也不行，C 没有重载）→ 必然编译失败。
     *      所以本模块统一用 audio_opus_* 前缀避开 opus_* 命名空间。
     *
     * ★ 参数说明：
     *     Fs      = 16000（★ 采集率；Opus 内部会重采样到 48k 处理）
     *     channels= 1 （单声道 —— 麦克风只有一个）
     *     application = OPUS_APPLICATION_VOIP
     *                   （语音优化：更强的降噪与语音增强；
     *                     音乐用 OPUS_APPLICATION_AUDIO，
     *                     低延迟游戏用 OPUS_APPLICATION_RESTRICTED_LOWDELAY）
     *
     * ⚠️ 返回 NULL 时 err 里才是错误码 —— 必须【先看指针再看 err】，
     *    反过来会把未初始化的 err 当成错误码。*/
    pst_op = opus_encoder_create((opus_int32)AUDIO_OPUS_SAMPLE_RATE,
                                 (int)AUDIO_OPUS_CHANNELS,
                                 OPUS_APPLICATION_VOIP,
                                 &s32_err);
    if (NULL == pst_op)
    {
        return NULL;
    }

    /* ---- 3. 逐项设置参数（★ 每个都要检查返回值）---- */

    /* 码率 */
    s32_ret = opus_encoder_ctl(pst_op, OPUS_SET_BITRATE(
                                    (opus_int32)st_cfg.u32_bitrate));
    if (OPUS_OK != s32_ret)
    {
        (void)audio_opus_lib_close(pst_op);
        return NULL;
    }

    /* 复杂度 */
    s32_ret = opus_encoder_ctl(pst_op, OPUS_SET_COMPLEXITY(
                                    st_cfg.s32_complexity));
    if (OPUS_OK != s32_ret)
    {
        (void)audio_opus_lib_close(pst_op);
        return NULL;
    }

    /* 带内 FEC
     * ★ 语义提示：这里的 1 表示"【允许】在包里携带 FEC 数据"，
     *   接收端是否使用由它自己决定。
     *   与 SDP 的 useinbandfec=1 呼应。*/
    s32_ret = opus_encoder_ctl(pst_op, OPUS_SET_INBAND_FEC(
                                    st_cfg.s32_use_fec ? 1 : 0));
    if (OPUS_OK != s32_ret)
    {
        (void)audio_opus_lib_close(pst_op);
        return NULL;
    }

    /* 期望丢包率（让编码器为"可能要丢 X%"做优化）
     * ★ 设 10%：这是 IPC 弱网场景的合理预期。
     *   设 0 会让 FEC 形同虚设（编码器不为丢包做冗余）。*/
    if (0 != st_cfg.s32_use_fec)
    {
        s32_ret = opus_encoder_ctl(pst_op, OPUS_SET_PACKET_LOSS_PERC(10));
        if (OPUS_OK != s32_ret)
        {
            (void)audio_opus_lib_close(pst_op);
            return NULL;
        }
    }

    /* DTX */
    s32_ret = opus_encoder_ctl(pst_op, OPUS_SET_DTX(
                                    st_cfg.s32_use_dtx ? 1 : 0));
    if (OPUS_OK != s32_ret)
    {
        (void)audio_opus_lib_close(pst_op);
        return NULL;
    }

    /* VBR */
    s32_ret = opus_encoder_ctl(pst_op, OPUS_SET_VBR(
                                    st_cfg.s32_vbr ? 1 : 0));
    if (OPUS_OK != s32_ret)
    {
        (void)audio_opus_lib_close(pst_op);
        return NULL;
    }

    /* 信号类型提示：语音（让内部模型按语音优化）*/
    s32_ret = opus_encoder_ctl(pst_op, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    if (OPUS_OK != s32_ret)
    {
        (void)audio_opus_lib_close(pst_op);
        return NULL;
    }

    /* ---- 4. 装进我们的结构 ---- */
    pst_enc = (audio_opus_t *)calloc(1u, sizeof(*pst_enc));
    if (NULL == pst_enc)
    {
        (void)audio_opus_lib_close(pst_op);
        return NULL;
    }

    pst_enc->pst_op      = pst_op;
    pst_enc->u32_bitrate = st_cfg.u32_bitrate;

    return pst_enc;
}

void audio_opus_destroy(audio_opus_t *pst_enc)
{
    if (NULL == pst_enc)
    {
        return;
    }

    if (NULL != pst_enc->pst_op)
    {
        /* ★ 调的是 libopus 的 opus_encoder_destroy()（参数 OpusEncoder*）*/
        opus_encoder_destroy(pst_enc->pst_op);
        pst_enc->pst_op = NULL;
    }

    free(pst_enc);
}

int32_t audio_opus_encode(audio_opus_t *pst_enc,
                            const int16_t *pi16_pcm,
                            uint8_t *pu8_out,
                            uint32_t u32_out_cap,
                            uint32_t *pu32_out_len)
{
    opus_int32 s32_len;

    if ((NULL == pst_enc) || (NULL == pst_enc->pst_op) ||
        (NULL == pi16_pcm) || (NULL == pu8_out) || (NULL == pu32_out_len))
    {
        return AUDIO_OPUS_ERR_PARAM;
    }

    /* ★ 容量检查放在调用前（而不是靠 opus_return -1 来判断）：
     *   这样"我们给的空间不够"能被明确区分出来，
     *   而不是和"编码器内部错误"混成一个 -1。*/
    if (u32_out_cap < 2u)
    {
        return AUDIO_OPUS_ERR_PARAM;
    }

    /* ================================================================
     * 编码
     *
     * ★ 参数 frame_size 必须是「编码器创建时采样率下的样本数」
     *   → 320（@16000Hz × 20ms）
     *   ⚠️ 不是 960！960 是【RTP 时间戳增量】，不是编码样本数。
     *     这两个值在同一段代码里出现，是最容易写错的地方。
     *
     * ⚠️ 返回值语义（容易误解）：
     *     > 0  = 编码出的字节数
     *       0  = 正常但"没有数据要发"（只在 DTX 开启时出现）
     *      -1  = 内部错误（含缓冲区太小）
     *   我们 DTX 关闭，所以 0 不该出现 —— 若出现说明有异常。
     * ================================================================ */
    s32_len = opus_encode(pst_enc->pst_op, pi16_pcm,
                          (int)AUDIO_OPUS_FRAME_SAMPLES,
                          pu8_out, (opus_int32)u32_out_cap);

    if (s32_len < 0)
    {
        pst_enc->u64_errs++;
        return AUDIO_OPUS_ERR_ENCODE;
    }

    /* DTX 关闭时不该出现 0，当作异常但不算致命错误
     * （可能是极端静音帧被内部优化掉了）*/
    if (0 == s32_len)
    {
        pst_enc->u64_errs++;
        pst_enc->u32_last_len = 0u;
        *pu32_out_len = 0u;
        return AUDIO_OPUS_ERR_ENCODE;
    }

    pst_enc->u64_frames++;
    pst_enc->u64_bytes += (uint64_t)s32_len;
    pst_enc->u32_last_len = (uint32_t)s32_len;

    *pu32_out_len = (uint32_t)s32_len;
    return AUDIO_OPUS_OK;
}

int32_t audio_opus_set_bitrate(audio_opus_t *pst_enc, uint32_t u32_bps)
{
    int32_t s32_ret;

    if ((NULL == pst_enc) || (NULL == pst_enc->pst_op) || (0u == u32_bps))
    {
        return AUDIO_OPUS_ERR_PARAM;
    }

    /* ★ Opus 的码率范围（16kHz 单声道）大致是 500 ~ 256000 bps。
     *   库里会自己做范围校验并返回 OPUS_BAD_ARG，我们不再自己夹 —— 
     *   那样会掩盖"调用方传了离谱值"这个信号。*/
    s32_ret = opus_encoder_ctl(pst_enc->pst_op,
                               OPUS_SET_BITRATE((opus_int32)u32_bps));
    if (OPUS_OK != s32_ret)
    {
        return AUDIO_OPUS_ERR_CTL;
    }

    pst_enc->u32_bitrate = u32_bps;
    return AUDIO_OPUS_OK;
}

uint32_t audio_opus_get_bitrate(const audio_opus_t *pst_enc)
{
    opus_int32 s32_bps = 0;
    int32_t    s32_ret;

    if ((NULL == pst_enc) || (NULL == pst_enc->pst_op))
    {
        return 0u;
    }

    s32_ret = opus_encoder_ctl(pst_enc->pst_op, OPUS_GET_BITRATE(&s32_bps));
    if (OPUS_OK != s32_ret)
    {
        return 0u;
    }

    return (uint32_t)s32_bps;
}

void audio_opus_get_stats(const audio_opus_t *pst_enc,
                            uint64_t *pu64_frames,
                            uint64_t *pu64_bytes,
                            uint64_t *pu64_errs,
                            uint32_t *pu32_last_len)
{
    if (NULL == pst_enc)
    {
        return;
    }

    if (NULL != pu64_frames)   { *pu64_frames   = pst_enc->u64_frames;   }
    if (NULL != pu64_bytes)    { *pu64_bytes    = pst_enc->u64_bytes;    }
    if (NULL != pu64_errs)     { *pu64_errs     = pst_enc->u64_errs;     }
    if (NULL != pu32_last_len) { *pu32_last_len = pst_enc->u32_last_len; }
}
