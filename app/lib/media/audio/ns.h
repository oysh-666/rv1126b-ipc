/**
 * @file    audio_ns.h
 * @brief   音频降噪（基于 SpeexDSP preprocess）
 * @author  oysh
 * @date    2026-09-21
 *
 * 职责单一：把一帧 16-bit 单声道 PCM **原地**降噪。
 * 不持有 socket、不关心 ALSA/RTP，纯信号处理 —— 因此可独立单元测试。
 *
 * ============================ 为什么需要它 ============================
 *
 * 实测（2026-09-21，安静房间，麦克风集成在板子上不可更换）：
 *
 *   底噪         -24.8 dBFS（> -45 即"明显可闻"）
 *   SNR          ≈ 5.6 dB（正常语音通话应 ≥ 25dB）
 *   频谱         1/f（粉红）噪声，八度衰减 -3.1 dB/oct
 *   谱平坦度     0.32（宽带，非单频哼声）
 *   离散谱线     无（主峰 140/250/421Hz 都不是 50Hz 倍数 → 非电源哼声）
 *
 * ★ 已实测排除的方向（都不要再去试了）：
 *   · 降 PGA / 降数字音量 → SNR 三档恒定 5.6/5.0/5.1，**改不了音质**
 *   · 高通滤波            → SNR 反而**变差** -1.5dB（噪声与语音同形）
 *   · ADC OSR 全扫 0~255  → 底噪 -25.0~-25.6，变化 <0.6dB，**无效**
 *   · ADC MUX AMIC/DMIC   → 两者均 -25.5 dBFS，**无效**
 *   · 环境噪声            → 房间安静时底噪依旧 ⇒ **不是环境**
 *
 * ★ 主机侧用真实录音验证 SpeexDSP NS 的效果（见 tools/audio/ns_verify.c）：
 *   · 纯噪声录音：噪声压掉 **40 dB**
 *   · 含语音录音：逐窗 Δ 中位 **-10.8 dB**，且语音段降得少（-2.8dB）
 *     → 说明 NS 在**保留语音、抑制噪声**
 *   → 结论：**有效，值得集成**
 *
 * ============================ 设计要点 ============================
 *
 * ① **帧长必须 320（20ms @16kHz）**
 *    与 AUDIO_CAP_PERIOD_FRAMES 一致。SpeexDSP 按帧维护噪声估计，
 *    帧长变了必须重建 state（speex_preprocess_state_init 的 frame_size）。
 *
 * ② **原地处理**
 *    preprocess 的输入输出是同一个 int16 缓冲，正好省一次拷贝。
 *    实时线程里不能有 malloc —— 所有缓冲在 create 时一次分配好。
 *
 * ③ **AGC 默认关闭**
 *    ⚠️ 开 AGC 会改变整体电平，**掩盖 SNR 的真实变化**，也会把
 *    底噪在静音段重新"拉上来"（这是 AGC 的本性）。
 *    我们要解决的是"底噪"，所以默认关。
 *
 * ④ **VAD 用于统计，不用于门控**
 *    VAD 结果只记进 stats（判断"NS 是否在正常工作"），
 *    不做"非语音就静音"的硬门控 —— 硬门控会切掉语音的起止，
 *    听感上很突兀。
 *
 * ============================ 已知坑（必读）============================
 *
 * ★★ NOISE_SUPPRESS 参数必须传 spx_int32_t*
 *
 *    头文件里写的是 `void *ptr`，但它内部是 `*(spx_int32_t*)ptr`。
 *    传 `float*` **编译通过、运行不报错，但参数完全不生效** ——
 *    实测扫 -10/-15/-20/-25/-40 dB，结果一模一样。
 *    ⚠️ 这是"参数怎么调都没变化"的典型症状，先怀疑类型/传参。
 *
 * ★★ 板端采集有约 500ms 的"启动静音期"
 *
 *    snd_pcm_start() 后前 300~500ms 读到全 0（硬件特性）。
 *    这段数据如果参与 NS，会把噪声估计拉偏。
 *    所以用本模块时，**前若干帧应跳过**（见 audio_ns_process 的说明）。
 */
#ifndef AUDIO_NS_H_
#define AUDIO_NS_H_

#include <stdint.h>
#include "lib/media/audio/audio_format.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 常量 ============================ */

/**
 * 采样率
 *
 * ★ 统一引用 `AUDIO_SAMPLE_RATE_HZ`（见 audio_format.h）。
 *   降噪的帧长/滤波器参数都按此采样率调过，改采样率要重新调参。*/
#define AUDIO_NS_SAMPLE_RATE        (AUDIO_SAMPLE_RATE_HZ)

/** 帧长（样本数，20ms @16kHz —— 必须与 AUDIO_CAP_PERIOD_FRAMES 一致）*/
#define AUDIO_NS_FRAME_SAMPLES      (320u)

/** 默认噪声抑制量（dB，负值）。
 *
 * ★ 为什么默认 -25：
 *   实测 -10 ~ -40 的效果差异**不大**（都在 -40dB 附近），
 *   取中间值偏保守，避免过度抑制损伤语音。
 *   ⚠️ 注意 SpeexDSP 内部做的是 `-ABS(值)`，所以填正负号都一样。*/
#define AUDIO_NS_DEFAULT_SUPPRESS_DB    (-25)

/** 默认语音概率阈值（0~100）。
 *
 * ★ 越大越"保守"：越难被判为语音 → 非语音段压制更狠，但可能吃掉弱语音。
 *   实测 40~80 差异不大，取 60。*/
#define AUDIO_NS_DEFAULT_PROB_START     (60)

/* ============================ 统计 ============================ */

typedef struct
{
    uint64_t u64_frames;        /* 处理过的帧数 */
    uint64_t u64_vad_speech;    /* VAD 判为语音的帧数（★ 自检用）*/
    uint64_t u64_errs;          /* 处理出错次数（正常应为 0）*/
    uint64_t u64_ina_rms_sum;   /* 降噪前 RMS 累加（整数，用于算平均）*/
    uint64_t u64_out_rms_sum;   /* 降噪后 RMS 累加 */
    uint32_t u32_last_ina_rms;  /* 最近一帧降噪前 RMS */
    uint32_t u32_last_out_rms;  /* 最近一帧降噪后 RMS */
} audio_ns_stats_t;

/* ============================ 句柄 ============================ */

typedef struct audio_ns_t audio_ns_t;

/* ============================ 配置 ============================ */

typedef struct
{
    /** 噪声抑制量（dB，负值）。填 0 用 AUDIO_NS_DEFAULT_SUPPRESS_DB */
    int32_t s32_suppress_db;

    /** 语音概率阈值（0~100）。填 0 用 AUDIO_NS_DEFAULT_PROB_START */
    int32_t s32_prob_start;

    /** 是否开启降噪。填 0 = 关闭（此时 process 变成直通，便于 A/B 对比）*/
    int32_t s32_enable_denoise;

    /** 是否开启 AGC。
     *  ⚠️ 默认 0（关）。开 AGC 会掩盖 SNR 变化，且在静音段把底噪拉上来。*/
    int32_t s32_enable_agc;

    /** ★ 启动期跳过的帧数（默认 25 = 500ms）。
     *
     *  硬件 `start()` 后前 300~500ms 读到全 0，
     *  让这段数据参与噪声估计会把 NS 拉偏（它会以为"噪声是 0"）。
     *  填负数用默认值；填 0 = 不跳过。*/
    int32_t s32_warmup_frames;
} audio_ns_config_t;

/* ============================ API ============================ */

/**
 * @brief   创建降噪器
 *
 * @param   pst_cfg   配置；可传 NULL 用全默认值
 * @return  句柄；失败返回 NULL
 *
 * @note    非阻塞。内部一次分配所有缓冲（实时路径不再 malloc）。
 *          ⚠️ 监听线程与处理线程不要并发调用同一个句柄 ——
 *             本模块**不加锁**（实时线程里加锁是性能陷阱），
 *             约定"一个句柄只被一个采集线程使用"。
 */
audio_ns_t *audio_ns_create(const audio_ns_config_t *pst_cfg);

/**
 * @brief   销毁降噪器
 * @param   pst_ns  句柄；NULL 安全
 */
void audio_ns_destroy(audio_ns_t *pst_ns);

/**
 * @brief   对一帧 PCM **原地**降噪
 *
 * @param   pst_ns       句柄（不可为 NULL）
 * @param   pi16_pcm     PCM 帧（原地修改），长度须为 AUDIO_NS_FRAME_SAMPLES
 * @param   u32_samples  样本数（必须 == AUDIO_NS_FRAME_SAMPLES）
 * @return  0: 成功（含"跳帧期直通"）; -1: 参数错误
 *
 * @note    非阻塞，无内存分配。
 *          ★ 启动期（前 s32_warmup_frames 帧）**直通不处理** ——
 *            因为那段时间读到的是全 0，参与噪声估计会拉偏。
 *            直通可保证音频不中断（只是没有降噪效果）。
 */
int32_t audio_ns_process(audio_ns_t *pst_ns, int16_t *pi16_pcm,
                         uint32_t u32_samples);

/**
 * @brief   把 AEC 的 `SpeexEchoState` 交给降噪模块 —— 启用【残余回声抑制】
 *
 * @param   pst_ns      句柄（不可为 NULL）
 * @param   p_echo_state  `SpeexEchoState*`（用 void* 以免头文件泄漏 speex 依赖）。
 *                      传 NULL = 关闭残余回声抑制（默认状态）。
 *
 * @return  0: 成功; -1: 参数错误
 *
 * @note   ★★ 为什么必须调用它（不做也能跑，但效果差一截）：
 *
 *      `speex_echo_cancellation()` 只做**线性**自适应滤波 ——
 *      它能消掉"扬声器声音经房间传到麦克风"的直达路径，
 *      但总有一部分残留，来源有三个：
 *        ① 滤波器的抽头数有限，覆盖不完整条回声路径
 *        ② 扬声器/功放的**非线性失真**（线性滤波器无法建模）
 *        ③ 滤波器收敛过程中（尤其刚开始的几百毫秒）
 *
 *      把 echo_state 交给 preprocess 后，SpeexDSP 会启用
 *      **残余回声抑制（RES）**：用回声与近端语音的统计特征
 *      去压制"有回声但没人在说话"的频谱成分。
 *      这是从"能听到回声但小一些"到"基本听不到回声"的关键一步。
 *
 *  ★★ 顺序要求：必须在 `audio_ns_process()` 之前调用一次（一次性设置），
 *      且 AEC 处理必须发生在 NS 处理之前（否则 RES 拿到的
 *      频谱里回声成分已被 NS 打散，抑制效果变差）。
 *
 *  ★ 线程安全：应在采集线程启动【之前】调用（创建期配置，非运行期）。
 */
int32_t audio_ns_set_echo_state(audio_ns_t *pst_ns, void *p_echo_state);

/**
 * @brief   读取统计（用于排障）
 * @param   pst_ns   句柄（不可为 NULL）
 * @param   pst_out  输出（不可为 NULL）
 * @return  0: 成功; -1: 参数错误
 *
 * @note    非阻塞。此函数只读，可从其他线程调用（统计值非严格一致，
 *          但用于观察足够）。
 */
int32_t audio_ns_get_stats(const audio_ns_t *pst_ns,
                           audio_ns_stats_t *pst_out);

/**
 * @brief   复位统计（不清噪声估计）
 * @param   pst_ns  句柄
 */
void audio_ns_reset_stats(audio_ns_t *pst_ns);

#ifdef __cplusplus
}
#endif

#endif /* AUDIO_NS_H_ */
