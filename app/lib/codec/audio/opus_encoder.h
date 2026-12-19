/**
 * @file    opus_encoder.h
 * @brief   Opus 音频编码器封装（RFC 6716 / RFC 7587）—— 关卡 10
 * @author  oysh
 * @date    2026-09-21
 *
 * ==================== 这个模块负责什么 ====================
 *
 *   16kHz 单声道 PCM（int16） ──► Opus 编码 ──► 一帧字节流
 *
 *   就这么简单一件事。复杂的部分（ALSA 采集、RTP 打包、发送）
 *   都在别的模块，这里【只做编码】——
 *   所以它不依赖任何网络/硬件头文件，可在宿主机完整单测。
 *
 * ==================== ★★★ 最容易错的地方：RTP 时钟 ====================
 *
 * ⚠️⚠️ 这是本模块最需要先讲清楚的事，写错了会导致
 *     "浏览器认为音频慢了 3 倍"这种极难定位的问题。
 *
 * 【两个不同的频率，别混为一谈】
 *
 *   ┌──────────────────────┬──────────┬─────────────────────────┐
 *   │ 概念                 │ 值       │ 用途                    │
 *   ├──────────────────────┼──────────┼─────────────────────────┤
 *   │ 采集/编码采样率      │ 16000    │ PCM 每秒多少个样本      │
 *   │ ★ RTP 时间戳时钟     │ 48000    │ RTP timestamp 的递增单位│
 *   └──────────────────────┴──────────┴─────────────────────────┘
 *
 *   ★ RFC 7587 §4.1 明确规定：
 *       Opus 的 RTP 时间戳【恒以 48000 Hz 计】，
 *       无论实际编码采样率是多少。
 *
 *   为什么这么规定：Opus 内部【永远】在 48kHz 域处理
 *   （其他采样率（8/12/16/24k）都是内部重采样进去的）。
 *   用固定的 48k 时钟，RFC 才能给出"每个包时间戳增量"的
 *   统一公式：
 *
 *       增量 = 帧长(ms) × 48       ← 与实际采集率【无关】
 *
 *   本项目 20ms 帧 → 增量 = 20 × 48 = **960**
 *
 *   ⚠️ 如果按直觉写 320（= 16000 × 0.02），浏览器会认为
 *      每包代表 320/48000 = 6.67ms，
 *      而实际是 20ms → **时间轴慢了 3 倍**
 *      → 抖动缓冲无限增长 → 音频越来越延迟，最终丢弃。
 *
 *   ★ 这与视频侧刚修的 bug（RTP 时间戳按固定 fps 合成）是
 *     **同一类错误**：时间轴与实际不符。只是方向相反。
 *
 * ==================== 帧长为什么必须固定 ====================
 *
 *   ⚠️ ALSA 的 `snd_pcm_readi()` 返回的帧数**可能少于请求值**
 *      （调度抖动、DMA 边界等）。上一版实测 150 次读取都很整齐，
 *      但**不能依赖这一点** —— 依赖它就等于把"音频节奏"
 *      建立在调度器的运气上。
 *
 *   ★ 所以本模块的做法：
 *       采集侧产出的样本先进一个【环形缓冲】，
 *       编码侧【固定】每次取 320 个样本编一帧。
 *       样本不够就等，多了就留着下次用。
 *     → ALSA 的抖动被环形缓冲吸收，Opus 永远收到整 20ms。
 *
 *   ★ 另一个必须固定的理由：RTP 时间戳增量必须恒定（960）。
 *     若帧长浮动，时间戳就要按实际样本数算 ——
 *     那就退回到"时间轴靠算"的老路（视频刚踩过坑）。
 */

#ifndef OPUS_ENCODER_H_
#define OPUS_ENCODER_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 常量 ============================ */

/** 采集与编码的采样率（Hz）
 *
 *  ★ 为什么选 16000：
 *    上一版项目用 3 天试错确认它在这块板子上最稳，
 *    且对"人声通话"这个场景足够（8k 是电话音质，16k 明显更清楚；
 *    48k 对麦克风+IPC 的语音场景是浪费带宽）。
 *    ★ 不动它 —— 它是已验证值。*/
#define AUDIO_OPUS_SAMPLE_RATE        (16000u)

/** 单声道（麦克风只有一个）*/
#define AUDIO_OPUS_CHANNELS           (1u)

/** 一帧的时长（毫秒）
 *
 *  ★ 为什么是 20ms：
 *    · Opus 的标准帧长之一（2.5/5/10/20/40/60ms）
 *    · WebRTC 生态的默认值（浏览器侧 negotiating 的 minptime=10 也兼容）
 *    · 20ms 是"低延迟"与"编码效率"的平衡点：
 *        10ms → 延迟更低但每包开销（RTP 头 12 字节）占比大
 *        40ms → 效率更高但单帧延迟翻倍
 */
#define AUDIO_OPUS_FRAME_MS           (20u)

/** 一帧的样本数（@16kHz，20ms → 320）*/
#define AUDIO_OPUS_FRAME_SAMPLES      \
    ((AUDIO_OPUS_SAMPLE_RATE * AUDIO_OPUS_FRAME_MS) / 1000u)    /* 320 */

/** ★ RTP 时间戳时钟频率（RFC 7587 §4.1：Opus 恒为 48000）*/
#define OPUS_RTP_CLOCK_HZ           (48000u)

/** ★ 每帧的 RTP 时间戳增量 = 20ms × 48 = 960
 *
 *  ⚠️ 注意这【不是】AUDIO_OPUS_FRAME_SAMPLES（320）！
 *     推导：20ms 在 48kHz 域 = 48000 × 0.02 = 960
 *     数值上等于 帧长(ms) × 48。
 *
 *  两个值同时出现在代码里是【故意的】——
 *  用不同的宏名让"16000 采样率"与"48000 时钟"的区分
 *  在每一处调用点都可见，避免有人顺手写成 320。*/
#define OPUS_RTP_TS_INCREMENT       \
    ((OPUS_RTP_CLOCK_HZ * AUDIO_OPUS_FRAME_MS) / 1000u)       /* 960 */

/** Opus 编码器可能产出的最大字节数（按 128 kbps + 余量算，足够任何 VOIP 配置）
 *
 *  ★ 为什么要给足余量：`opus_encode()` 的契约是按你给的容量返回，
 *    容量不够它会返回 -1（"buffer too small"）。
 *    给 1500 字节（≈ 600 kbps @20ms）远超我们要用的 32~64 kbps。*/
#define AUDIO_OPUS_MAX_PACKET_BYTES   (1500u)

/** 默认目标码率（bps）
 *
 *  ★ 32000 的选择：
 *    · Opus 在 16kHz 单声道下的"透明"码率约 24~32 kbps（语音）
 *    · 32 kbps 对语音已经很好，且对整体链路（视频 4 Mbps）
 *      只占 0.8%，几乎无影响
 *    · 与 WebRTC 浏览器侧的默认 `maxaveragebitrate`（32k）一致
 */
#define AUDIO_OPUS_DEFAULT_BITRATE    (32000u)

/* ============================ 返回码 ============================ */

#define AUDIO_OPUS_OK                 (0)
#define AUDIO_OPUS_ERR_PARAM          (-1)    /**< 参数错误（NULL / 帧长不对）*/
#define AUDIO_OPUS_ERR_CREATE         (-2)    /**< audio_opus_create 失败 */
#define AUDIO_OPUS_ERR_CTL            (-3)    /**< opus_encoder_ctl 失败 */
#define AUDIO_OPUS_ERR_ENCODE         (-4)    /**< opus_encode 失败 */

/* ============================ 句柄 ============================ */

/** 编码器句柄（不透明）*/
typedef struct audio_opus_t audio_opus_t;

/* ============================ 配置 ============================ */

typedef struct
{
    /** 目标码率（bps）。填 0 用 AUDIO_OPUS_DEFAULT_BITRATE */
    uint32_t u32_bitrate;

    /** 期望的编码复杂度 0~10。填 -1 用库默认（推荐）
     *
     *  ★ 复杂度与 CPU 占用的关系（A7 无 NEON，要留意）：
     *      Opus 是定点版编译的（--enable-fixed-point），
     *      复杂度 5 在 A7 单核上约占用 2~5% CPU（16kHz 单声道）。
     *      调高到 10 大约翻倍 —— 对这块板子不值得。*/
    int32_t  s32_complexity;

    /** 是否启用带内 FEC（前向纠错）
     *
     *  ★ 建议 1（开启），理由：
     *    丢包时接收端能用【后一帧】的数据重建【前一帧】，
     *    代价是码率上升约 20~30%。
     *    但对"低延迟弱网"这个面试卖点，抗丢包比省带宽重要。
     *
     *  ⚠️ 注意：FEC 只在【能容忍 1 帧延迟】的场景有效。
     *     我们的 SDP 会写 useinbandfec=1，由浏览器决定用不用。*/
    int32_t  s32_use_fec;

    /** 是否启用 DTX（不连续发送）
     *
     *  ★ 建议 0（关闭），理由：
     *    DTX 在静音时停发包以省带宽，但会让 RTP 时间戳出现"跳跃"，
     *    且浏览器侧的抖动缓冲要处理"突然没包"的情况。
     *    调试期开 DTX 会让"没声音"与"没发包"难以区分。
     *    → 先关，等链路稳定后再评估。*/
    int32_t  s32_use_dtx;

    /** 是否让 Opus 自己做 VBR（可变码率）。填 -1 用库默认（=1 开启）
     *
     *  ★ VBR 的好处：复杂段多给比特，安静段少给，同码率下音质更好。
     *    ⚠️ 但会让每帧字节数不同 —— 对 RTP 打包没影响
     *       （包长本来就是变的），对码率统计略有影响。*/
    int32_t  s32_vbr;

} audio_opus_config_t;

/* ============================ 接口 ============================ */

/**
 * @brief   创建 Opus 编码器
 *
 * @param   pst_cfg 配置；传 NULL 用全部默认值
 *
 * @return  成功: 句柄（须由 audio_opus_destroy 释放）
 *          失败: NULL
 *
 * @note    非阻塞。
 *          内部用 `OPUS_APPLICATION_VOIP` —— 针对语音优化的模式，
 *          会自动启用降噪与语音增强相关的内部处理。
 *          ★ 不用 AUDIO 模式：那是给音乐用的，比特分配策略不同，
 *            且在低码率下语音清晰度不如 VOIP 模式。
 */
audio_opus_t *audio_opus_create(const audio_opus_config_t *pst_cfg);

/**
 * @brief   销毁编码器
 * @param   pst_enc 可为 NULL（安全）
 */
void audio_opus_destroy(audio_opus_t *pst_enc);

/**
 * @brief   编码【恰好一帧】（AUDIO_OPUS_FRAME_SAMPLES 个样本）
 *
 * @param   pst_enc     编码器
 * @param   pi16_pcm    输入 PCM，**必须**是 AUDIO_OPUS_FRAME_SAMPLES 个 int16
 * @param   pu8_out     输出缓冲
 * @param   u32_out_cap 输出缓冲容量（建议 AUDIO_OPUS_MAX_PACKET_BYTES）
 * @param   pu32_out_len 【出】实际编码出的字节数
 *
 * @return  AUDIO_OPUS_OK 成功
 *          AUDIO_OPUS_ERR_PARAM   参数错误（含 pi16_pcm 为 NULL）
 *          AUDIO_OPUS_ERR_ENCODE  opus_encode 失败
 *
 * @note    ★ 本函数要求【恰好】一帧 —— 这是有意的约束。
 *            调用方（采集模块）负责用环形缓冲凑齐整帧，
 *            本模块不处理"半帧"或"多帧"。
 *            这样 `pu32_out_len` 与时间戳增量（960）的对应关系
 *            永远是 1:1，不会出现"一帧样本数不是 320"的意外。
 *
 *          ⚠️ 特别地：`opus_encode` 在**静音时也可能返回很小的值**
 *             （不是 0）—— 因为 DTX 关闭时它每帧都发包。
 *             若返回 0 说明有异常（正常不会）。
 */
int32_t audio_opus_encode(audio_opus_t *pst_enc,
                            const int16_t *pi16_pcm,
                            uint8_t *pu8_out,
                            uint32_t u32_out_cap,
                            uint32_t *pu32_out_len);

/**
 * @brief   运行时修改码率（供将来接 BWE 用）
 *
 * @param   pst_enc    编码器
 * @param   u32_bps    新码率（bps）
 *
 * @return  AUDIO_OPUS_OK / AUDIO_OPUS_ERR_CTL
 *
 * @note    ★ 为什么不打算让音频跟 BWE 走：
 *            音频才 32 kbps，视频 4 Mbps —— 让音频跟着降
 *            只会换来"声音变差"而省不下多少带宽。
 *            音频该做的是【抗丢包】（FEC），不是降码率。
 *            保留这个接口是为了极端情况（比如用户手动设低码率）。
 */
int32_t audio_opus_set_bitrate(audio_opus_t *pst_enc, uint32_t u32_bps);

/**
 * @brief   取编码器实际使用的码率（诊断用）
 * @return  实际码率（bps）；失败返回 0
 */
uint32_t audio_opus_get_bitrate(const audio_opus_t *pst_enc);

/**
 * @brief   取库版本字符串（诊断用，验证库真的加载了）
 * @return  形如 "libopus 1.4" 的静态字符串（永不返回 NULL）
 */
const char *audio_opus_lib_version(void);

/**
 * @brief   取编码器统计（诊断用）
 *
 * @param   pst_enc       编码器
 * @param   pu64_frames   【出，可 NULL】累计编码帧数
 * @param   pu64_bytes    【出，可 NULL】累计输出字节数
 * @param   pu64_errs     【出，可 NULL】累计错误次数
 * @param   pu32_last_len 【出，可 NULL】最近一帧的字节数
 *
 * @note    ★ 有了 `pu64_bytes` 与 `u64_frames` 就能算出【实际码率】：
 *            实际bps = bytes × 8 / (frames × 0.02)
 *          若它长期远超目标码率，说明配置有问题（或 VBR 波动大）。
 */
void audio_opus_get_stats(const audio_opus_t *pst_enc,
                            uint64_t *pu64_frames,
                            uint64_t *pu64_bytes,
                            uint64_t *pu64_errs,
                            uint32_t *pu32_last_len);

#ifdef __cplusplus
}
#endif

#endif /* OPUS_ENCODER_H_ */
