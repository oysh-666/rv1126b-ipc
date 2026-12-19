/**
 * @file    audio_capture.h
 * @brief   ALSA 麦克风采集（RV1126B + ES8390）—— 关卡 10
 * @author  oysh
 * @date    2026-09-21
 *
 * ==================== 这个模块负责什么 ====================
 *
 *   ALSA 硬件（stereo S16_LE @16kHz）
 *        │
 *        │ snd_pcm_readi()  ← 每次返回的帧数【可能浮动】
 *        ▼
 *   环形缓冲（吸收抖动）
 *        │
 *        │ 固定取 320 样本（20ms）
 *        ▼
 *   回调：int16 PCM[320]  ──► 交给 Opus 编码
 *
 * ==================== ★★★ 三个实测确认的关键点 ====================
 *
 * 以下全部是 2026-09-21 用 `tools/audio/alsa_diag` 在板子上实测的，
 * 不是推测。改这个模块前请先读 `docs` 或重跑诊断确认。
 *
 * 【① 必须用详细 hw_params 流程，不能用 snd_pcm_set_params】
 *
 *   ⚠️ 上一版踩过的坑：`snd_pcm_set_params()`（高层便捷接口）
 *      在这块 SAI 上**返回 0（看起来成功）**，但
 *      `snd_pcm_readi()` 会报 **-5 (EIO)**。
 *      → "打开成功"不能作为判据，**必须真的读一次**。
 *
 *   必须的步骤（顺序不能改）：
 *     hw_params_any → set_access → set_format → set_channels
 *     → set_rate_near → set_period_size_near → set_buffer_size_near
 *     → hw_params（提交）
 *
 * 【② 必须显式 prepare + start】
 *
 *   RV1126B 的 SAI 需要**先 start 触发 DMA** 才开始出数据。
 *   依赖 readi 自动 start 会失败。
 *   → 上一版实测 + 本次诊断程序复验（prepare=0 start=0，之后 0 失败）。
 *
 * 【③ 麦克风在 slot1（右声道），不在 slot0】
 *
 *   实测 RMS：slot1 = 3633.5 (−19.1 dBFS)，slot0 = 835.1 (−31.9 dBFS)
 *   → **相差 4.3 倍**，跟着 dts 的 `Main Mic → INPUT2 → PGAR → ADCR` 走。
 *
 *   ⚠️ 注意干扰信息：mixer 里 `SAI0 SDI0 Loopback I2S LR Channel Sel`
 *      的取值描述写的是 `[0]L:MIC R:LP` —— **字面上暗示 MIC 在左**。
 *      但那个控件是 **Loopback**（回环测试用），
 *      描述的是"回环时把 MIC 送到哪个声道"，**不是实际采集通路**。
 *      → 别被它误导，以实测 RMS 为准。
 *
 * ==================== 帧长为什么用环形缓冲 ====================
 *
 *   ⚠️ `snd_pcm_readi()` 返回的帧数**不保证**等于请求值。
 *      本次实测 150 次读取都恰好是 320，但**不能依赖**——
 *      那是调度顺利时的运气，不是 API 契约。
 *
 *   ★ 如果直接"读多少编多少"，会出两个问题：
 *       ① Opus **要求固定帧长**（320），长度不对会失败
 *       ② RTP 时间戳增量就不再是恒定的 960，时间轴变成"算出来"的
 *          → 这正是视频侧刚踩过的坑（按固定 fps 合成时间戳）
 *
 *   → 所以：读到的样本先进环形缓冲，编码侧**固定取 320**。
 *     样本不够就等下一轮，多了就留着 —— 抖动被缓冲吸收。
 *
 * ==================== 增益必须在代码里设 ====================
 *
 *   ★ 出厂默认 `ADCL PGA` / `ADCR PGA` = **0**（实测确认）
 *     → 录音电平约 **−66 dBFS（几乎无声）**
 *
 *   必须在打开 PCM 之前设好（顺序不能反，见 audio_capture_create）。
 *
 *   ⚠️⚠️ 两个反直觉陷阱：
 *
 *     ① **`Main Mic` / `Headset Mic` 是 playback switch（psw），
 *        不是 capture switch！**
 *        必须用 `snd_mixer_selem_set_playback_switch_all()`。
 *        用 capture 版本**不报错也不生效** —— 只能靠"还是没声"发现。
 *        （本次实测：这两个控件出厂已是期望状态 on/off，
 *          但仍然显式设一次，不依赖出厂值。）
 *
 *     ② **mixer 卡名必须是 `hw:0`，不能是 `hw:0,0`**
 *        实测 `hw:0,0` 报 `Invalid CTL hw:0,0`。
 *
 *   ★ 增益值的选择依据（上一版 3 天试错）：
 *       PGA 0~14 每档 3dB，实测线性生效：0→−66dB  10→−44dB  14→−32dB
 *       本次实测 PGA=14 + VOL=255 得到 −19.1 dBFS（健康）
 *     → 默认拉满 14。
 *
 *   ★ 不要开的东西（实测反而更差）：
 *       · `ADC OSR Volume ON` —— 会放大模拟底噪
 *       · `ALC` —— 安静段狂拉增益 → 泵吸噪声
 */

#ifndef AUDIO_CAPTURE_H_
#define AUDIO_CAPTURE_H_

#include <stdint.h>

/* ★ AEC 句柄类型（audio_capture_set_aec 的参数）。
 *   只为了 `audio_aec_t*` 这一个不完整类型而 include，
 *   不会引入 SpeexDSP 依赖（那个在 audio_aec.c 里）。*/
#include "lib/media/audio/aec.h"
/* ===[新增] audio_ns_stats_t —— ★ 为了暴露降噪统计
 *
 * ⚠️ 为什么这里要包含它（而不是用前置声明）：
 *   本头文件里 audio_capture_get_ns_stats() 的签名**按值**使用
 *   audio_ns_stats_t（`audio_ns_stats_t *pst_out`）——
 *   那需要完整定义，前置声明不够。
 *
 * ★ 依赖方向是单向的：audio_capture → audio_ns。
 *   audio_ns.h **不**反过来包含 audio_capture.h，
 *   所以不会形成循环包含。*/
#include "lib/media/audio/ns.h"
#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 常量 ============================ */

/** 采集设备（★ 用 hw:0,0 打开 PCM；注意 mixer 用的是 hw:0）*/
#define AUDIO_CAP_DEVICE           "hw:0,0"

/** mixer 卡名（★ 不带子设备！带 ,0 会 Invalid CTL）*/
#define AUDIO_CAP_MIXER_CARD       "hw:0"

/**
 * 采样率
 *
 * ★ 统一引用 `AUDIO_SAMPLE_RATE_HZ`（见 audio_format.h），
 *   不再各写一个 16000 —— 与降噪/扬声器/AEC 必须严格一致。
 * ⚠️ 这里的“采样率”与 **ALSA 通道数**是两件事：
 *   本设备 SAI 不支持单声道 PCM，所以采集要按 2 声道打开设备，
 *   但通路的逻辑声道数是 `AUDIO_CHANNELS_MONO`。*/
#define AUDIO_CAP_SAMPLE_RATE      (AUDIO_SAMPLE_RATE_HZ)

/** ★ 硬件通道数：固定 2
 *
 *  实测驱动支持 1~2，但固定用 2 有个好处：
 *    逻辑声道数改动时不用碰驱动配置，只改抽取的 slot 即可。
 *  而且上一版验证过的流程就是 2 声道，复用风险最低。*/
#define AUDIO_CAP_HW_CHANNELS      (2u)

/** ★ 麦克风所在的物理 slot（实测：slot1 = 右声道）*/
#define AUDIO_CAP_MIC_SLOT         (1u)

/** 一个 ALSA 周期的帧数（= 20ms @16kHz，与 Opus 帧一致）
 *
 *  ★ 实测驱动 period 范围 8~4096 → 320 原生支持，
 *    **不需要软件重切块**（比预想的好）。*/
#define AUDIO_CAP_PERIOD_FRAMES     (320u)

/** 硬件缓冲区的帧数（4 个周期 = 80ms）
 *
 *  ★ 为什么是 4 个周期：
 *    太大 → 增加延迟（音频最怕这个）
 *    太小 → 调度稍有抖动就 overrun（EPIPE）
 *    80ms 在"能容忍的延迟"与"不溢出的余量"之间。
 *  ⚠️ 注意：这只是【硬件 DMA 缓冲】，不是我们的应用层缓冲。
 *     真正的抖动吸收在环形缓冲里。*/
#define AUDIO_CAP_BUFFER_FRAMES     (1280u)

/** ★ 环形缓冲容量（样本数，mono）
 *
 *  200ms。为什么需要这么大：
 *    正常情况下环形缓冲里应该几乎总是空的（读得多快就取多快），
 *    但若编码/发送线程被短暂阻塞（比如日志 IO 卡住），
 *    这里要有余量兜住，否则会丢样 → 音频出现咔哒声。
 *  ⚠️ 若这个缓冲长期填满，说明消费端跟不上，
 *     此时会【主动丢最老的样本】并计 drop 统计（见 audio_capture_get_stats）。*/
#define AUDIO_CAP_RING_SAMPLES     (AUDIO_CAP_SAMPLE_RATE / 5u)  /* 3200 */

/** 采集线程读取超时（毫秒）—— 用于及时响应 stop 请求
 *
 *  ⚠️ 不能用 0（非阻塞）：那会变成忙等烧 CPU。
 *     100ms 是"退出够快"与"不空转"的平衡。*/
#define AUDIO_CAP_READ_TIMEOUT_MS  (100)

/* ============================ 返回码 ============================ */

#define AUDIO_CAP_OK               (0)
#define AUDIO_CAP_ERR_PARAM        (-1)     /**< 参数错误 */
#define AUDIO_CAP_ERR_MIXER        (-2)     /**< mixer 打开/设置失败 */
#define AUDIO_CAP_ERR_PCM_OPEN     (-3)     /**< snd_pcm_open 失败 */
#define AUDIO_CAP_ERR_HW_PARAMS    (-4)     /**< hw_params 协商/提交失败 */
#define AUDIO_CAP_ERR_THREAD       (-5)     /**< 线程创建失败 */

/* ============================ 统计 ============================ */

typedef struct
{
    uint64_t u64_periods_read;      /**< 成功读取的周期数 */
    uint64_t u64_samples_in;        /**< 累计读入的样本数（mono）*/
    uint64_t u64_frames_out;        /**< 累计交给回调的帧数（每帧 320 样本）*/
    uint64_t u64_read_errors;       /**< readi 失败次数 */
    uint64_t u64_recover_ok;        /**< 成功 recover 的次数（EPIPE 等）*/
    uint64_t u64_ring_dropped;      /**< 环形缓冲溢出丢弃的样本数 */
    uint64_t u64_short_reads;       /**< readi 返回【少于请求】的次数
                                     *   ★ 正常应该很少；若持续增长说明
                                     *     系统负载有压力（值得关注）*/
    uint32_t u32_last_period_frames;/**< 最近一次 readi 返回的帧数 */

    /* ---- 电平监测（滚动，用于判断"到底有没有声音"）---- */
    uint32_t u32_last_rms;          /**< 最近一帧的 RMS（16 位满幅 = 32768）*/
    uint32_t u32_peak_rms;          /**< 历史最大 RMS（判断是否采到过声音）*/
} audio_capture_stats_t;

/* ============================ 回调 ============================ */

/**
 * @brief 采集到一整帧 PCM 时的回调（★ 在采集线程里执行）
 *
 * @param p_user      注册时传的用户指针
 * @param pi16_pcm    PCM 数据，**恰好** AUDIO_CAP_FRAME_SAMPLES 个 int16（mono）
 * @param u32_samples 样本数（★ 恒为 320，但显式传参以免调用方写死）
 * @param u64_pts_us  该帧的采集时刻（CLOCK_MONOTONIC 微秒）
 *
 * @note  ★★ 回调里【必须尽快返回】—— 它是采集线程，
 *          阻塞在这里会导致 ALSA 缓冲堆积 → overrun（丢音）。
 *          所以不要在回调里做：编码以外的事、IO、加锁等待。
 *
 *        ★ 为什么必须传 pts_us：
 *            后续做 A/V 同步时要靠它算"音频到得多早/多晚"。
 *            音频是 master，视频跟着它走。
 */
typedef void (*audio_capture_cb_t)(void *p_user, const int16_t *pi16_pcm,
                                   uint32_t u32_samples, uint64_t u64_pts_us);

/* ============================ 配置 ============================ */

typedef struct
{
    /** 目标 ADC PGA 增益档（0~14）。填 -1 用默认 **10**
     *  ★ 出厂值是 0（−66dBFS，几乎无声），必须改
     *
     *  ⚠️ 但**也别用满档 14** —— 实测满档 + 数字音量满格时
     *    语音 p75 = -17.7 dBFS、峰值 -5.6 dBFS（离削波只剩 5.6dB），
     *    用户反馈"电脑开到 30 音量就很吵"。
     *  ★ 现默认 **10**（约 -12dB），用户实测确认"已经很合理了"。
     *  ⚠️ 每档约 3dB，降到太低会让有效位数变少（量化噪声变大）。 */
    int32_t s32_pga;

    /** 目标 ADC 数字音量（0~255）。填 -1 用默认 255 */
    int32_t s32_volume;

    /** 是否开启 ALC。填 -1 用默认 0（关）
     *  ★ 实测开 ALC 会在安静段泵吸噪声，反而更差 */
    int32_t s32_alc_on;

    /** 是否在创建时自动设置增益。
     *  ★ 默认 1（必须设，否则录到的是 −66dBFS 的噪声）。
     *  ⚠️ 若系统里还有别的音频服务（如 PulseAudio/出厂的录音程序）
     *     可能在启动时重置 codec 寄存器 ——
     *     那种情况下需要在每次打开 PCM 前都设一次。 */
    int32_t s32_auto_gain;

    /* ===[新增] 降噪（SpeexDSP）—— 关卡 10 底噪治理 ===
     *
     * ★ 为什么必须上降噪（实测 2026-09-21，安静房间）：
     *     底噪 -24.8 dBFS（> -45 即"明显可闻"）
     *     SNR  ≈ 5.6 dB（正常通话应 ≥ 25dB）
     *   而以下方向**全部实测无效**、不要再试：
     *     · 降 PGA / 降数字音量 → SNR 三档恒定，改不了音质
     *     · 高通滤波            → SNR 反而变差 -1.5dB
     *     · ADC OSR 全扫 0~255  → 变化 <0.6dB
     *     · ADC MUX AMIC/DMIC   → 两者相同
     *     · 环境噪声            → 房间安静时底噪依旧
     *   ⇒ 麦克风集成在板子上不可换，只能用软件降噪。
     *
     * ★ 实测效果（主机侧用真实录音验证 tools/audio/ns_verify.c）：
     *     纯噪声：压掉 40 dB；含语音：逐窗 Δ 中位 -10.8dB，
     *     且语音段降得少（-2.8dB）→ **保留语音、抑制噪声**。*/

    /** 是否开启降噪。填 -1 用默认（开）。
     *  ★ 关掉可用于 A/B 对比听感。*/
    int32_t s32_denoise_on;

    /** 噪声抑制量（dB，负值）。填 0 用默认 **-40**。
     *  ★ 实测 -10/-25/-40 对停顿底噪分别约 -59/-68.8/-71.0 dBFS
     *    —— -25 之后收益递减，但 -40 更保险（用户选定 -40）。*/
    int32_t s32_denoise_db;

} audio_capture_config_t;

/* ============================ 句柄 ============================ */

typedef struct audio_capture_t audio_capture_t;

/* ============================ 接口 ============================ */

/**
 * @brief   创建采集实例（打开 mixer + 设增益 + 打开 PCM + 协商 hw_params）
 *
 * @param   pst_cfg 配置；NULL 用全部默认值
 * @param   fn_cb   帧回调（★ 必须非 NULL）
 * @param   p_user  回调用户指针
 *
 * @return  成功: 句柄（须由 audio_capture_destroy 释放）
 *          失败: NULL（具体原因看日志）
 *
 * @note    ★ 创建时会打印实测确认的协商结果（rate/period/buffer），
 *            便于对比"驱动这次给的"与"上次给的"是否一致。
 *
 *          ⚠️ 顺序很讲究（改错会静默失败）：
 *             ① 打开 mixer 并设增益  ← 必须在开 PCM 之前
 *             ② 打开 PCM
 *             ③ 协商 hw_params
 *             ④ prepare + start
 *             （④ 其实在 start() 里做，见 audio_capture_start）
 */
audio_capture_t *audio_capture_create(const audio_capture_config_t *pst_cfg,
                                      audio_capture_cb_t fn_cb,
                                      void *p_user);

/**
 * @brief   启动采集线程
 *
 * @return  AUDIO_CAP_OK / 负数错误码
 *
 * @note    ★ 线程里第一件事就是 `snd_pcm_prepare()` + `snd_pcm_start()`
 *            （实测必需：SAI 要先 start 触发 DMA）。
 *          ⚠️ 不是在 create 里做 —— 那样从 create 到 start 之间
 *             DMA 一直在跑，硬件缓冲会溢出。
 */
int32_t audio_capture_start(audio_capture_t *pst_cap);

/**
 * @brief   停止采集（阻塞直到线程退出）
 *
 * @note    ★ 幂等：重复调用安全。
 *          ⚠️ 内部先置停止标志再 join —— 不用 cancel，
 *            因为我们有 clean 的退出路径（readi 有超时）。
 */
void audio_capture_stop(audio_capture_t *pst_cap);

/**
 * @brief   销毁实例（会先 stop）
 * @param   pst_cap 可为 NULL（安全）
 */
void audio_capture_destroy(audio_capture_t *pst_cap);

/**
 * @brief   取统计快照（可在运行时从别的线程调）
 *
 * @param   pst_cap 句柄
 * @param   pst_out 出参
 *
 * @note    ⚠️ 统计字段不是原子的 —— 在多线程下读可能看到
 *            "略微不一致"的快照（比如 frames_out 与 samples_in 不匹配）。
 *            对排障足够了，不为此加锁（加锁会影响采集路径）。
 */
void audio_capture_get_stats(const audio_capture_t *pst_cap,
                             audio_capture_stats_t *pst_out);

/**
 * @brief   读取【降噪】统计（★ 用于从外部验证降噪真的在工作）
 *
 * @param   pst_cap  采集句柄（不可为 NULL）
 * @param   pst_out  输出（不可为 NULL）
 * @return  0: 成功; -1: 参数错误或降噪器未创建
 *
 * ★ 为什么需要这个接口：
 *   降噪句柄是 audio_capture **内部**持有的。上层要把
 *   "处理了多少帧"暴露到状态接口上，否则**无法区分**
 *   "降噪在工作"与"降噪被静默跳过"。
 *
 *   ⚠️ 后者实测踩过：调用方 memset 配置结构后漏填
 *      `s32_denoise_on`（默认 0 = 关闭），而初始化日志照打
 *      "已就绪" —— 结果降噪建了、日志正常、但一帧都没处理，
 *      用户反馈"跟之前基本没区别"而从日志完全看不出来。
 *
 * @note    非阻塞，只读。
 */
int32_t audio_capture_get_ns_stats(const audio_capture_t *pst_cap,
                                   audio_ns_stats_t *pst_out);

/**
 * @brief   查询实测生效的 hw_params（诊断用）
 *
 * @param   pst_cap      句柄
 * @param   pu32_rate    【出，可 NULL】实际采样率
 * @param   pu32_period  【出，可 NULL】实际 period（帧）
 * @param   pu32_buffer  【出，可 NULL】实际 buffer（帧）
 *
 * @note    ★ 为什么值得暴露：驱动**可能**不采纳我们请求的值
 *            （虽然本次实测原样接受了 320）。若哪天驱动升级后
 *            把 320 改成别的值，这个接口能立刻看出来，
 *            而不是靠"音频节奏不对"慢慢猜。
 */
void audio_capture_get_hw_params(const audio_capture_t *pst_cap,
                                 uint32_t *pu32_rate,
                                 uint32_t *pu32_period,
                                 uint32_t *pu32_buffer);

/**
 * @brief   运行时重设增益（如用户调音量）
 *
 * @param   pst_cap 句柄
 * @param   s32_pga     PGA 档（0~14），负数 = 不改
 * @param   s32_volume  数字音量（0~255），负数 = 不改
 *
 * @return  AUDIO_CAP_OK / AUDIO_CAP_ERR_MIXER
 *
 * @note    非阻塞（只是 ioctl）。
 */
int32_t audio_capture_set_gain(audio_capture_t *pst_cap, int32_t s32_pga,
                               int32_t s32_volume);

/**
 * @brief   挂上 AEC（回声消除）—— 必须在 audio_capture_start() 【之前】调用
 *
 * @param   pst_cap  句柄
 * @param   pst_aec  AEC 句柄（`audio_aec_t*`）。传 NULL 可卸下。
 *
 * @return  AUDIO_CAP_OK / AUDIO_CAP_ERR_PARAM
 *
 * @note   ★★ 为什么会把 AEC 放到【采集模块】里，而不是让上层自己处理：
 *
 *      AEC 的输入是“麦克风帧 + 对应时刻的参考信号”，
 *      而麦克风帧的**每一个样本的采集时刻只有采集线程知道**
 *      （本次 readi 读到的 320 个样本，是硬件在过去 20ms 里录的）。
 *      如果把它抽到上层去调，就必须把“录音时刻”也一并传出，
 *      否则上层拿到的参考信号很可能对不上时间 —— 而 AEC 对
 *      时间对齐极度敏感（错半个帧就收敛不了）。
 *
 *      ⇒ 放在采集线程里、就在 `audio_ns_process()` 之前，
 *        是最不容易出错的位置。
 *
 *   ★ 顺序硬性要求：**AEC 必须在 NS 之前**。
 *      理由见 `audio_ns_set_echo_state()` ——
 *      NS 需要拿到 AEC 处理后的频谱才能做残余回声抑制。
 *
 *   ⚠️ 非线程安全（会在采集运行中被读到）：
 *      请在 start 前调用。内部会在挂载时自动把
 *      `SpeexEchoState` 交给 NS（即自动完成 RES 接线），
 *      所以调用方**不需要**再自己调 `audio_ns_set_echo_state()`。
 */
int32_t audio_capture_set_aec(audio_capture_t *pst_cap, audio_aec_t *pst_aec);

#ifdef __cplusplus
}
#endif

#endif /* AUDIO_CAPTURE_H_ */
