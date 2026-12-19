/**
 * @file    audio_ns.c
 * @brief   音频降噪（SpeexDSP preprocess 封装）
 * @author  oysh
 * @date    2026-09-21
 *
 * ★ 设计约束（实时线程！）：
 *   · **不 malloc / free**（全部在 create 时分配）
 *   · **不加锁**（加锁是实时线程的性能陷阱；约定一句柄一线程）
 *   · 不做阻塞 IO、不打日志（日志走调用方或统计量）
 *
 * ★★ 本文件里最重要的两个"坑注释"：
 *   ① NOISE_SUPPRESS 必须传 spx_int32_t*（见 audio_ns_create）
 *   ② 启动期 500ms 必须跳过（见 audio_ns_process）
 *   两者都已在项目里实测踩过，细节见注释。
 */

#include "lib/media/audio/ns.h"
#include "lib/log/cam_log.h"

#include <speex/speex_preprocess.h>
#include <stdlib.h>
#include <string.h>

/* ============================ 内部结构 ============================ */

/** 把不透明的 audio_ns_t 定义在这里（外部只拿指针）*/
struct audio_ns_t
{
    SpeexPreprocessState *pst_state;    /* SpeexDSP 状态 */

    int32_t  s32_enable;                /* 是否真的降噪（0 = 直通）*/
    int32_t  s32_warmup_left;           /* 还要跳过多少帧（启动静音期）*/

    /* ★ 残余回声抑制：为 NULL 表示未接 AEC（默认）
     *   见 audio_ns_set_echo_state() 的说明。
     *   ⚠️ 这里只存指针，**不拥有**它的生命周期：
     *      SpeexEchoState 归 audio_aec_t，由 pipeline 保证活得比 NS 长。*/
    void    *p_echo_state;

    audio_ns_stats_t st_stats;
};

/* ============================ 小工具 ============================ */

/**
 * @brief 算一帧的整数 RMS（★ 不调 sqrt —— 实时线程避免浮点/数学库开销）
 *
 * ★ 与 audio_capture.c 里的做法一致：返回的是 **均方值**（RMS²），
 *   只用于"有/无信号"的横向比较，不需要真实量纲。
 */
static uint32_t frame_rms_sq(const int16_t *pi16, uint32_t u32_n)
{
    uint64_t u64_sum = 0u;
    uint32_t u32_i;

    for (u32_i = 0u; u32_i < u32_n; u32_i++)
    {
        int32_t s32_v = (int32_t)pi16[u32_i];

        u64_sum += (uint64_t)(s32_v * s32_v);
    }

    return (uint32_t)(u64_sum / (uint64_t)u32_n);
}

/* ============================ 创建 ============================ */

audio_ns_t *audio_ns_create(const audio_ns_config_t *pst_cfg)
{
    audio_ns_config_t st_cfg;
    audio_ns_t       *pst_ns;

    /* ---- 1. 配置默认值 ---- */
    if (NULL != pst_cfg)
    {
        st_cfg = *pst_cfg;
    }
    else
    {
        memset(&st_cfg, 0, sizeof(st_cfg));
        st_cfg.s32_suppress_db    = 0;
        st_cfg.s32_prob_start     = 0;
        st_cfg.s32_enable_denoise = -1;   /* -1 = 用默认（开）*/
        st_cfg.s32_enable_agc     = -1;
        st_cfg.s32_warmup_frames  = -1;
    }

    if (0 == st_cfg.s32_suppress_db)    { st_cfg.s32_suppress_db =
                                          AUDIO_NS_DEFAULT_SUPPRESS_DB; }
    if (0 == st_cfg.s32_prob_start)     { st_cfg.s32_prob_start =
                                          AUDIO_NS_DEFAULT_PROB_START; }
    if (st_cfg.s32_enable_denoise < 0)  { st_cfg.s32_enable_denoise = 1; }
    if (st_cfg.s32_enable_agc < 0)      { st_cfg.s32_enable_agc = 0;     }
    if (st_cfg.s32_warmup_frames < 0)   { st_cfg.s32_warmup_frames = 25; }

    /* 抑制量取负（SpeexDSP 语义是"抑制多少 dB"，用负值表达）*/
    if (st_cfg.s32_suppress_db > 0)
    {
        st_cfg.s32_suppress_db = -st_cfg.s32_suppress_db;
    }

    pst_ns = (audio_ns_t *)calloc(1u, sizeof(*pst_ns));
    if (NULL == pst_ns)
    {
        CAM_LOG_ERR("ns: !! calloc failed");
        return NULL;
    }

    pst_ns->s32_enable      = st_cfg.s32_enable_denoise;
    pst_ns->s32_warmup_left = st_cfg.s32_warmup_frames;

    /* ---- 2. 建 SpeexDSP 状态 ---- */
    pst_ns->pst_state = speex_preprocess_state_init(
                            (int)AUDIO_NS_FRAME_SAMPLES,
                            (int)AUDIO_NS_SAMPLE_RATE);
    if (NULL == pst_ns->pst_state)
    {
        CAM_LOG_ERR("ns: !! speex_preprocess_state_init failed");
        free(pst_ns);
        return NULL;
    }

    /* ---- 3. 下发参数 ---- */
    {
        spx_int32_t s32_v;
        spx_int32_t s32_rb = 0;

        /* ---- DENOISE ---- */
        s32_v = (0 != pst_ns->s32_enable) ? 1 : 0;
        (void)speex_preprocess_ctl(pst_ns->pst_state,
                                   SPEEX_PREPROCESS_SET_DENOISE, &s32_v);

        /* ================================================================
         * ★★★ NOISE_SUPPRESS —— 必须传 spx_int32_t*（不是 float*！）
         *
         * ⚠️⚠️ 这个坑实测踩过，症状极隐蔽：
         *
         *   当时写的是：
         *       float d_sup = -25.0f;
         *       speex_preprocess_ctl(..., SET_NOISE_SUPPRESS, &d_sup);
         *
         *   —— **编译完全通过、运行也不报错**，但参数【完全没生效】：
         *      扫 -10 / -15 / -20 / -25 / -40 dB，结果**一模一样**。
         *
         *   ★ 根因（sources 里 preprocess.c）：
         *       st->noise_suppress = -ABS(*(spx_int32_t*)ptr);
         *     它按 **int32 指针**取值，而 float(-25.0f) 的位模式是
         *     0xC1C80000（一个巨大的负数），被当成 int32 解释后
         *     取 -ABS 得到一个荒谬的值。
         *
         *   ★ 教训：C 里 `void*` 参数**完全不做类型检查** ——
         *     传错类型不报错、不崩溃，只会**静默产生错误结果**。
         *     "参数怎么调都没变化" 正是这类 bug 的典型特征。
         * ================================================================ */
        s32_v = (spx_int32_t)st_cfg.s32_suppress_db;
        (void)speex_preprocess_ctl(pst_ns->pst_state,
                                   SPEEX_PREPROCESS_SET_NOISE_SUPPRESS,
                                   &s32_v);

        /* ---- 回读校验（★ 不要假设 set 成功）---- */
        (void)speex_preprocess_ctl(pst_ns->pst_state,
                                   SPEEX_PREPROCESS_GET_NOISE_SUPPRESS,
                                   &s32_rb);
        if (s32_rb != s32_v)
        {
            CAM_LOG_WARN("ns: ! NOISE_SUPPRESS read-back mismatch (set %d read %d)"
                    " - parameter did not take effect, check type/control id",
                    (int)s32_v, (int)s32_rb);
        }

        /* ---- VAD（★ 只用于统计，不做硬门控）----
         *
         * ★ 为什么不做"非语音就静音"的硬门控：
         *   硬门控会切掉语音的起止音节（"半个字"），听感突兀。
         *   而 NS 本身已经在做"按语音概率调整抑制量"，
         *   我们只需要**观察** VAD 来判断 NS 是否在工作。*/
        s32_v = 1;
        (void)speex_preprocess_ctl(pst_ns->pst_state,
                                   SPEEX_PREPROCESS_SET_VAD, &s32_v);

        /* ---- 语音概率阈值 ---- */
        s32_v = (spx_int32_t)st_cfg.s32_prob_start;
        (void)speex_preprocess_ctl(pst_ns->pst_state,
                                   SPEEX_PREPROCESS_SET_PROB_START, &s32_v);
        (void)speex_preprocess_ctl(pst_ns->pst_state,
                                   SPEEX_PREPROCESS_SET_PROB_CONTINUE, &s32_v);

        /* ---- AGC（默认关）----
         *
         * ⚠️ 开 AGC 会改变整体电平，**掩盖 SNR 的真实变化**，
         *   而且它会在静音段把底噪重新"拉上来"（这是 AGC 的本性）。
         *   我们要解决的是"底噪"，所以默认关。*/
        s32_v = (0 != st_cfg.s32_enable_agc) ? 1 : 0;
        (void)speex_preprocess_ctl(pst_ns->pst_state,
                                   SPEEX_PREPROCESS_SET_AGC, &s32_v);
    }

    CAM_LOG("ns: %s (suppress=%d dB prob=%d AGC=%d warmup=%d frame=%u rate=%u)",
            (0 != pst_ns->s32_enable) ? "* enabled" : "! disabled (passthrough)",
            (int)st_cfg.s32_suppress_db,
            (int)st_cfg.s32_prob_start,
            (int)st_cfg.s32_enable_agc,
            (int)st_cfg.s32_warmup_frames,
            (unsigned)AUDIO_NS_FRAME_SAMPLES,
            (unsigned)AUDIO_NS_SAMPLE_RATE);

    /* ================================================================
     * ★ 额外再打一条【专门的告警】—— 当降噪被关掉时
     *
     * ⚠️ 为什么要单独一条：
     *   上一版的日志只写"已就绪（抑制=-25 dB ...）"，
     *   **不管 enable 是不是 0**。结果实测出现了：
     *     日志看着一切正常，但降噪一帧都没处理
     *     （配置结构被 memset 清零 → enable=0 → 直通）。
     *   用户反馈"跟之前基本没区别"，而日志毫无提示。
     *
     *   ★ 教训：初始化日志必须能**区分"建好了"和"真的在工作"**。
     *     只报"就绪"而不报"是否启用"，就是在给假象。
     * ================================================================ */
    if (0 == pst_ns->s32_enable)
    {
        CAM_LOG_ERR("ns: !! DENOISE IS DISABLED - audio passes through untouched!"
                " If that is not intended, check whether the caller left "
                "audio_capture_config_t.s32_denoise_on unset"
                " (after memset it defaults to 0 = off, not \"use default\")");
    }

    return pst_ns;
}

/* ============================ 销毁 ============================ */

void audio_ns_destroy(audio_ns_t *pst_ns)
{
    if (NULL == pst_ns)
    {
        return;
    }

    if (NULL != pst_ns->pst_state)
    {
        speex_preprocess_state_destroy(pst_ns->pst_state);
    }

    free(pst_ns);
}

/* ============================ 处理 ============================ */

int32_t audio_ns_process(audio_ns_t *pst_ns, int16_t *pi16_pcm,
                         uint32_t u32_samples)
{
    audio_ns_stats_t *pst_st;
    uint32_t          u32_ina;
    uint32_t          u32_out;

    if ((NULL == pst_ns) || (NULL == pi16_pcm))
    {
        return -1;
    }

    if (u32_samples != AUDIO_NS_FRAME_SAMPLES)
    {
        /* ⚠️ 帧长必须严格一致：SpeexDSP 的 state 是按 frame_size
         *    初始化的，传别的长度会读越界。**这里必须拦住。** */
        pst_ns->st_stats.u64_errs++;
        return -1;
    }

    pst_st = &pst_ns->st_stats;

    /* ---- 统计：降噪前 RMS ---- */
    u32_ina = frame_rms_sq(pi16_pcm, u32_samples);

    /* ================================================================
     * ★★★ 启动期跳帧（前 500ms 直通）
     *
     * ⚠️⚠️ 为什么必须跳 —— 实测发现：
     *
     *   RV1126B 的 SAI 在 `snd_pcm_start()` 之后，大约需要 **500ms**
     *   才真正输出有效数据 —— 前 300~500ms 读到的是**全 0**。
     *   （这是硬件启动特性，不是采集代码的 bug。）
     *
     *   ⚠️ 让这段"全 0"参与 NS 会有两个后果：
     *     ① SpeexDSP 的噪声估计被拉偏（它以为"噪声电平是 0"）→
     *        之后对真实噪声的抑制**明显变差**
     *     ② 更隐蔽：如果拿此时录的数据做分析，会得到
     *        "SNR = 57dB、平坦度 0.0000" 的**假象**
     *        （我在排查阶段就被这个骗过，得出"底噪很小不用管"
     *          的完全错误结论）
     *
     *   ★ 所以：启动期**直通不处理** ——
     *     保证音频不中断（只是没降噪效果），同时不污染噪声估计。
     * ================================================================ */
    if (pst_ns->s32_warmup_left > 0)
    {
        pst_ns->s32_warmup_left--;

        pst_st->u32_last_ina_rms = u32_ina;   /* 直通：前后一致 */
        pst_st->u32_last_out_rms = u32_ina;
        pst_st->u64_frames++;
        pst_st->u64_ina_rms_sum += u32_ina;
        pst_st->u64_out_rms_sum += u32_ina;

        return 0;
    }

    /* ---- 直通模式（enable=0，便于 A/B 对比）---- */
    if (0 == pst_ns->s32_enable)
    {
        pst_st->u32_last_ina_rms = u32_ina;
        pst_st->u32_last_out_rms = u32_ina;
        pst_st->u64_frames++;
        pst_st->u64_ina_rms_sum += u32_ina;
        pst_st->u64_out_rms_sum += u32_ina;

        return 0;
    }

    /* ---- ★ 原地降噪 ---- */
    {
        int32_t s32_speech;

        s32_speech = speex_preprocess_run(pst_ns->pst_state,
                                          (spx_int16_t *)pi16_pcm);
        if (0 != s32_speech)
        {
            pst_st->u64_vad_speech++;
        }
    }

    /* ---- 统计：降噪后 RMS ---- */
    u32_out = frame_rms_sq(pi16_pcm, u32_samples);

    pst_st->u32_last_ina_rms = u32_ina;
    pst_st->u32_last_out_rms = u32_out;
    pst_st->u64_frames++;
    pst_st->u64_ina_rms_sum += u32_ina;
    pst_st->u64_out_rms_sum += u32_out;

    return 0;
}

/* ============================ 统计 ============================ */

int32_t audio_ns_set_echo_state(audio_ns_t *pst_ns, void *p_echo_state)
{
    if (NULL == pst_ns)
    {
        return -1;
    }

    /* ★★ 交给 SpeexDSP 的 preprocess，启用残余回声抑制（RES）。
     *
     * ⚠️⚠️ 这里必须传**指针值本身**，不能传它的地址 ——
     *      曾经写成 `&p_echo_state`，直接导致**段错误**（EXIT=139）。
     *
     *   看 SpeexDSP 的实现（preprocess.c:1164）：
     *        case SPEEX_PREPROCESS_SET_ECHO_STATE:
     *           st->echo_state = (SpeexEchoState*)ptr;   ← 直接用 ptr
     *
     *   它要的是 `SpeexEchoState*` 这个**值**。
     *   传 `&p_echo_state`（栈上局部变量的地址）会让它存下一个
     *   **悬空指针**：本函数一返回，那个栈地址就失效了。
     *
     *   ★ 为什么崩溃点看起来"莫名其妙"（延迟了 ~500ms）：
     *     `audio_ns_process()` 前 25 帧（500ms）**直通不处理**
     *     （S AI 启动期读到全 0，参与噪声估计会拉偏，见那里的注释）。
     *     所以悬空指针要到第 26 帧才第一次被解引用。
     *     ⇒ 现象是"启动后大约半秒多钟才崩"，很难联想到是这里的锅。
     *
     *   ★★ 更坑的是**同一个库里两种相反约定**：
     *        SPEEX_ECHO_SET_SAMPLING_RATE    → *(int*)ptr          （要地址）
     *        SPEEX_PREPROCESS_SET_ECHO_STATE → (SpeexEchoState*)ptr（要值）
     *      所以不能靠"记住规矩"，只能**每用一个 CTL 就去看一眼实现**。
     *      （同类坑还有 audio_ns.c 里 SET_NOISE_SUPPRESS 的 float/int 类型混淆）
     *
     * ⚠️ 还必须在 audio_ns_process() 真正跑起来【之前】调用：
     *    preprocess 内部会据此分配残响状态，运行中切换行为未定义。*/
    (void)speex_preprocess_ctl(pst_ns->pst_state,
                               SPEEX_PREPROCESS_SET_ECHO_STATE,
                               p_echo_state);

    pst_ns->p_echo_state = p_echo_state;

    CAM_LOG("ns: residual echo suppression (RES) %s",
            (NULL != p_echo_state) ? "* enabled (AEC wired)" : "off");

    return 0;
}

int32_t audio_ns_get_stats(const audio_ns_t *pst_ns,
                           audio_ns_stats_t *pst_out)
{
    if ((NULL == pst_ns) || (NULL == pst_out))
    {
        return -1;
    }

    *pst_out = pst_ns->st_stats;

    return 0;
}

void audio_ns_reset_stats(audio_ns_t *pst_ns)
{
    if (NULL == pst_ns)
    {
        return;
    }

    /* ⚠️ 只清统计，**不动 SpeexDSP 的噪声估计** ——
     *    后者需要连续观察才能收敛，清掉会让它重新"学习"一遍。*/
    pst_ns->st_stats.u64_frames       = 0u;
    pst_ns->st_stats.u64_vad_speech   = 0u;
    pst_ns->st_stats.u64_errs         = 0u;
    pst_ns->st_stats.u64_ina_rms_sum  = 0u;
    pst_ns->st_stats.u64_out_rms_sum  = 0u;
}
