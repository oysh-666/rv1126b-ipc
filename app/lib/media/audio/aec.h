/**
 * @file    audio_aec.h
 * @brief   声学回声消除（AEC）—— 用 SpeexDSP，参考信号取自 WebRTC 下行
 *
 * ============================ 为什么板子侧必须做 AEC ============================
 *
 * 双向对讲里有【两条】回声路径，它们不是同一个问题：
 *
 *  ① 手机扬声器 → 手机麦克风 → 回到板子 → 板子扬声器 → 手机听到自己
 *     ★ 这条由【浏览器】消（getUserMedia 的 echoCancellation: true）
 *
 *  ② 板子扬声器 → 板子麦克风 → 回到手机 → 手机听到自己
 *     ★ 这条只能由【板子】消 —— 就是本模块
 *
 * ★★ 为什么不能交给另一端做（原理性原因，不是实现选择）：
 *    AEC 是一个自适应滤波器，它必须知道两件事：
 *      ① **我刚刚往扬声器送了什么**（参考信号 far-end reference）
 *      ② **这条回声路径的延迟是多少**
 *    对路径 ② 来说，这两件事**只有板子自己知道**：
 *      手机不知道板子扬声器在放什么，更不知道板子扬声器的声音
 *      绕到板子麦克风要多少毫秒（ALSA 播放缓冲 + codec +
 *      声学传播 + ALSA 采集缓冲 + 软件排队）。
 *    ⇒ 结论：**谁发送，谁消自己的回声**。
 *      WebRTC 全系（libwebrtc / Chrome / pion）都遵循这个模型 ——
 *      AEC 属于【发送端上行】的处理，因为回声是在发送端的麦克风里被采到的。
 *
 * ============================ 在链路中的位置 ============================
 *
 *     webrtcbin → rtpopusdepay → opusdec → audioconvert
 *                                              ├─→ [16k/mono] → appsink → audio_playback ─┐
 *                                              └─→ (探针取) 参考信号 → 本模块环缓冲        │
 *                                                                                          │
 *        ┌─────────────────────────────────────────────────────────────────────────────────┘
 *        │                                                      ★ 声学回声（路径②）
 *        ▼                                                              │
 *   板子麦克风 → ALSA capture → 凑 320 样本 → 【AEC（本模块）】→ 降噪 NS → Opus 编码 → 上行
 *                                              ▲
 *                          参考信号 x[n] ───────┘
 *
 * ★★ 必须在【Opus 编码之前】：
 *    ① AEC 是时域自适应滤波器，编完码就没有时域波形了；
 *    ② 顺带好处 —— 编码器不会把回声也编进去（省码率，也避免
 *       编码器把回声当成"有用信号"去分配比特）。
 *
 * ★★ 必须在【降噪 NS 之前】：
 *    SpeexDSP 的 preprocess 支持残余回声抑制（RES），
 *    但它需要一个 `SpeexEchoState` 才能工作 ——
 *    见 `audio_aec_get_echo_state()` 与 `audio_ns_set_echo_state()`。
 *    顺序反过来（先 NS 再 AEC）会让 NS 的噪声估计把回声当成噪声，
 *    同时 RES 完全失效。
 *
 * ============================ 参考信号取在哪一级 ============================
 *
 * ★ 取在 `audioconvert` 之后（= 16kHz 单声道 S16），**不是** ALSA 入口。
 *
 *   理由：ALSA 入口的格式由驱动/播放元素决定（历史上 alsasink 会要 48kHz 立体声），
 *   而 AEC 要求参考信号与麦克风信号**同采样率同声道数**（都是 16k mono）。
 *   若取 48k 立体声就要做降采样+混单，不仅多耗 CPU，
 *   而且我们自己的"简单抽取"与 audioresample 的**多相滤波**结果不同，
 *   反而引入误差。
 *
 *   ★ 换成 audio_playback 之后取在这里的好处更多了：
 *     这里就是**送进播放模块的同一份数据**（只差一个软件增益），
 *     而 SpeexDSP 的自适应滤波器会自己吸收常数增益差异。
 *
 * ============================ 延迟与滤波器长度 ============================
 *
 * ★★ 这是 AEC 成败的**唯一关键参数**（比算法本身更关键）。
 *    自适应滤波器能覆盖的延迟跨度 = filter_length / sample_rate。
 *    若真实延迟**超过**它，AEC 完全失效（不是变差，是完全没用）。
 *
 *   本系统里延迟的构成（粗估）：
 *     · 播放侧的内部缓冲    —— 见 audio_playback 的 period/buffer（20/80ms），
 *                               旧方案时是 WRTC_SPEAKER_BUFFER_US（60ms）
 *     · ALSA 硬件环形缓冲         —— 十几~几十 ms
 *     · 声学传播（喇叭到麦克风）  —— < 1ms（板子上不到 10cm）
 *     · ALSA **采集**侧缓冲       —— 采集 buffer=1280 帧(80ms)，
 *                                   我们拿到的样本可能已录完 80ms
 *     · 软件排队（GStreamer queue）—— 数 ms
 *   ⇒ 典型总量 **100~200ms**，所以默认给 **240ms** 的余量。
 *
 *   ⚠️ 但 DSP 的代价随 filter_length 线性增长（MDF 是分块 FFT：
 *      块数 = filter_length / frame_size）。240ms @16k = 3840 点
 *      = 12 块，A7 上要实测 CPU。
 *   ⇒ 先用大值把它"消得掉"（正确性优先），再用实测延迟往下压（性能优先）。
 *
 * ============================ 线程模型 ============================
 *
 *   生产者：GStreamer **streaming 线程**（下行音频流经 audioconvert 时探针写入）
 *   消费者：ALSA **采集线程**（每 20ms 取 320 个参考样本）
 *
 * ★★ 中间用**无锁 SPSC 环形缓冲**，而不是互斥锁：
 *    采集线程是准实时线程（它有 ALSA 的 read 超时约束），
 *    若用互斥锁，一旦 streaming 线程持锁时被调度器抢占，
 *    采集线程就会阻塞 → ALSA 缓冲溢出 → **录音出现爆音/断音**。
 *    这是典型的优先级反转，在 A7 这种小核上不是理论风险。
 *    单生产者单消费者用原子索引就足够，不需要锁。
 */

#ifndef AUDIO_AEC_H_
#define AUDIO_AEC_H_

#include <stdint.h>
#include "lib/media/audio/audio_format.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 常量 ============================ */

/**
 * 采样率必须与采集/编码一致
 *
 * ★ 不再各写一个 16000 —— 四个模块统一引用 `AUDIO_SAMPLE_RATE_HZ`
 *   （见 `lib/media/audio/audio_format.h` 的说明）。
 *   不一致的症状是“AEC 完全失效但不报错”，属于最难查的一类。
 */
#define AUDIO_AEC_SAMPLE_RATE       (AUDIO_SAMPLE_RATE_HZ)

/** 帧长必须与 Opus 帧一致（320 = 20ms）
 *  ★ SpeexEchoState 是按这个长度初始化的，传别的长度会读越界。*/
#define AUDIO_AEC_FRAME_SAMPLES     (320u)

/** 自适应滤波器默认覆盖的时间跨度（毫秒）
 *  ★ 见文件头"延迟与滤波器长度"：这是成败关键参数。
 *  ⚠️ 宁可先大后小：大了只是费 CPU，小了是**完全失效**。*/
#define AUDIO_AEC_DEFAULT_FILTER_MS (240u)

/** 参考信号环形缓冲容量（样本数）
 *  ★ 取 16384 = 2^14 ≈ 1.02 秒。
 *    正常情况下它只存 1024~1280 个样本（一个 GStreamer 缓冲量），
 *    大容量只是为了给观察和突发留余量。
 *
 *  ⚠️⚠️ **必须是 2 的幂**（内部用 `&mask` 取模，不是 `%`）。
 *     曾经写成 `AUDIO_AEC_SAMPLE_RATE`(16000) —— 那不是 2 的幂，
 *     会让取模算错、指针乱飞。所以 audio_aec_create() 里有一道
 *     运行期断言，一旦不是 2 的幂就直接拒绝创建（而不是静默出错）。*/
#define AUDIO_AEC_RING_SAMPLES      (16384u)

/** 稳态目标积压（样本数）= 1280 = 80ms
 *
 * ★★ 这个值直接决定“参考信号比麦克风晚多少”——
 *    而 AEC 能覆盖的总延迟就是滤波器长度，所以它不能大。
 *
 * ★ 为什么是 80ms：GStreamer 音频通常按 1024 样本（64ms）一块推送，
 *    消费者每次只取 320（20ms）。因此积压天然在 0~1024 之间振荡。
 *    把目标定在 1280（略高于一个满块）能让**稳态下永不触发重同步**，
 *    同时把参考信号的滞后限制在 ~80ms 以内。
 *
 * ⚠️ 若把目标设得很大（比如 400ms），参考信号就会稳定滞后 400ms，
 *    超过滤波器长度后 AEC **完全失效** —— 这是个很难发现的错，
 *    因为所有统计（包数/字节数）都完全正常。*/
#define AUDIO_AEC_RING_TARGET_SAMPLES (1280u)

/** 触发重同步的上限（样本数）= 3200 = 200ms
 *
 * ★★ 为什么需要重同步（时钟漂移）：
 *    参考信号由 ALSA **播放**侧的时钟推进，麦克风由 ALSA **采集**侧时钟推进。
 *    两者即使同源也可能有 ppm 级偏差。若生产者稍快，积压会持续增长：
 *      积压↑ → 参考信号滞后↑ → 超过滤波器长度 → AEC 失效。
 *
 * ⇒ 一旦积压超过本上限，消费者就把多余的最旧数据丢掉，
 *   回到 AUDIO_AEC_RING_TARGET_SAMPLES。
 *   （消费者独占读指针，丢弃对它是安全的；生产者不能动读指针。）
 *
 * ⚠️ 每次重同步都会给参考信号一个“台阶”，会让 AEC 瞬时变差。
 *    所以阈值给得比目标高很多（160ms 的滞环）—— 让它“很少发生”。
 *    ★ 如果日志里 u64_ref_resync 在持续增长，
 *      说明两个时钟真的在漂，应该考虑用同一时钟源驱动采集与播放。*/
#define AUDIO_AEC_RING_MAX_SAMPLES  (3200u)

/* ============================ 类型 ============================ */

typedef struct audio_aec_t audio_aec_t;

typedef struct
{
    uint64_t u64_ref_pushed;    /**< 写入环缓冲的参考样本总数 */
    uint64_t u64_ref_dropped;   /**< 生产者侧溢出丢弃的样本数（★非 0 = 有问题）*/
    uint64_t u64_ref_resync;    /**< 消费者侧因积压而重同步的次数（漂移指标）*/
    uint64_t u64_ref_underrun;  /**< 参考信号不足、补零的帧数（★非 0 = 有问题）*/
    uint64_t u64_proc_frames;   /**< 处理的帧数 */
    uint64_t u64_proc_errs;     /**< 参数错误等 */

    /* ---------------- 效果指标（每 ~1 秒更新一次）----------------
     *
     * ★★ 为什么要自己算而不是问 SpeexDSP 要：
     *    这个版本的 SpeexDSP **没有** SPEEX_ECHO_GET_ECHO_RETURN_LOSS
     *    （头文件里只有 FRAME_SIZE / SAMPLING_RATE / IMPULSE_RESPONSE）。
     *    但我拿到了更好的东西 —— 滤波器冲激响应。*/

    /** ★★★ 实测回声延迟（毫秒）—— 这是最能指导调参的数字
     *
     *  取滤波器冲激响应的**峰值位置**：自适应滤波器会把能量集中
     *  在真实回声延迟对应的位置上。
     *
     *  ⇒ 用法：看日志里的这个值，然后把 filter_ms 设成它的 1.5~2 倍。
     *    这比“猜一个很大的滤波器长度”靠谱得多 ——
     *    既不会因为估小了而完全失效，也不会因为估大了而白耗 CPU。*/
    int32_t  s32_delay_ms;

    /** 延迟估计的置信度（0..100）
     *  = 峰值能量 / 滤波器总能量 × 100。
     *  ★ 还没收敛时（刚启动/一直没回声）这个值会很低，
     *    此时 s32_delay_ms **不可信** —— 必须等它起来。*/
    int32_t  s32_delay_conf;

    /** ★ 长时 ERLE（回声抑制度，dB）
     *  = 10·log10(输入能量 / 输出能量)。
     *  ⚠️ 看这个值有两个陷阱，必须知道：
     *    ① 它只有在**近端没人说话时**才真实反映回声抑制；
     *       近端一说话，分母里多了语音能量，ERLE 会“袠降” ——
     *       这是**正常现象**，不是 AEC 坏了。
     *    ② 完全没回声时（扬声器没出声）它也很低，同样正常。
     *  ⇒ 判据：近端安静 + 远端在放音 时，ERLE 应明显大于 0（常见 10~40dB）。*/
    int32_t  s32_erle_db;

    /** 已参与 ERLE 计算的帧数（�000 起来之前不要下结论）*/
    uint64_t u64_erle_frames;

    uint32_t u32_ring_used;     /**< 当前环内积压样本数（实时观测）*/
    uint32_t u32_filter_samples;/**< 实际滤波器长度（样本数）*/
} audio_aec_stats_t;

/* ============================ 生命周期 ============================ */

/**
 * @brief   创建 AEC
 *
 * @param   u32_filter_ms  滤波器覆盖的时间跨度（毫秒）。
 *                         传 0 用 AUDIO_AEC_DEFAULT_FILTER_MS。
 * @return  NULL: 失败（SpeexDSP 初始化失败 / 内存不足）
 *
 * @note    ★ 创建时会把内部状态全部打印出来（采样率/帧长/滤波器长度
 *            /对应的毫秒数 / CPU 代价的粗略预估），
 *            因为这几个数一旦配错，表现是"消不掉"而不是"报错"。
 */
audio_aec_t *audio_aec_create(uint32_t u32_filter_ms);

/** 销毁（允许 NULL）*/
void audio_aec_destroy(audio_aec_t *pst_aec);

/* ============================ 数据通路 ============================ */

/**
 * @brief   【生产者】写入参考信号 —— 由 GStreamer streaming 线程调用
 *
 * @param   pi16_pcm  必须是 16kHz 单声道 S16（见文件头"参考信号取在哪一级"）
 * @param   u32_n     样本数（任意长度，内部按样本逐个入环）
 *
 * @return  >=0: 实际写入的样本数; 负数: 参数错误
 *
 * @note    ★ 环满时**丢弃新数据**并计数，绝不阻塞 ——
 *            这个函数跑在 GStreamer streaming 线程上，
 *            阻塞它会直接导致下行音频断续。
 *            （消费者侧有"高水位重同步"，所以正常不会满。）
 *
 *          ⚠️ 采样率/声道数不对时必须**不要**调用本函数：
 *            参考信号格式错了只会让 AEC 更难收敛，不会有任何报错。
 */
int32_t audio_aec_push_ref(audio_aec_t *pst_aec, const int16_t *pi16_pcm,
                           uint32_t u32_n);

/**
 * @brief   【消费者】消回声 —— 由 ALSA 采集线程调用，**就地改写**
 *
 * @param   pi16_pcm  麦克风 PCM（16kHz 单声道），函数返回后已被替换为
 *                    "消掉回声后的"信号（in-place）
 * @param   u32_n     必须恰好 = AUDIO_AEC_FRAME_SAMPLES(320)
 *
 * @return  0: 成功; 负数: 参数错误（帧长不对）
 *
 * @note    ★ 参考信号不足时补零并计数 —— **不要**因此跳过处理：
 *            跳帧会让自适应滤波器停止更新，更难收敛。
 *
 *          ⚠️ 内部用一个独立的输出缓冲再做 memcpy 回来，
 *            而不是依赖 `speex_echo_cancellation` 支持 in-place
 *            （不同版本的实现细节不同，不能赌）。
 */
int32_t audio_aec_process(audio_aec_t *pst_aec, int16_t *pi16_pcm,
                          uint32_t u32_n);

/**
 * @brief   取出底层 `SpeexEchoState*` 交给降噪模块做残余回声抑制（RES）
 *
 * @return  `SpeexEchoState*`（void* 以免头文件泄漏 speex 依赖）；未创建返回 NULL
 *
 * @note    ★ 用法：`audio_ns_set_echo_state(ns, audio_aec_get_echo_state(aec))`
 *            —— 这一步不做的话，AEC 仍能消掉主要回声，
 *               但**残余回声**（滤波器收敛不完的部分）会留在上行里。
 */
void *audio_aec_get_echo_state(const audio_aec_t *pst_aec);

/** 取统计快照 */
void audio_aec_get_stats(const audio_aec_t *pst_aec, audio_aec_stats_t *pst_out);

/**
 * @brief   主动测量一次回声延迟（读滤波器冲激响应的峰值位置）
 *
 * @param   pst_aec       句柄
 * @param   ps32_delay_ms 【出】实测延迟（毫秒）；无法判定时为 -1
 * @param   ps32_conf     【出】置信度 0..100（低 = 还没收敛，延迟不可信）
 *
 * @return  0: 成功; 负数: 参数错误
 *
 * @note    ★ 这是**调参工具**，不是运行必需 ——
 *            拿到实测延迟后，把 `--aec-filter-ms` 设成它的 1.5~2 倍即可，
 *            然后可以关掉周期测量省 CPU
 *            （见 audio_aec_process 里的自动测量频率）。
 *
 *          ⚠️ 必须等**远端在放音且近端安静**时测，否则滤波器没有
 *            可学习的回声，冲激响应会是一片噪声，峰位无意义。
 */
int32_t audio_aec_probe_delay(audio_aec_t *pst_aec, int32_t *ps32_delay_ms,
                              int32_t *ps32_conf);

#ifdef __cplusplus
}
#endif

#endif /* AUDIO_AEC_H_ */
