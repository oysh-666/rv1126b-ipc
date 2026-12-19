/**
 * @file    speaker.h
 * @brief   ALSA 播放（板子扬声器）—— ★★ 常驻式，为绕开 SAI 全双工限制而生
 * @author  oysh
 * @date    2026-10-09
 *
 * ==================== ★★★ 为什么必须有这个模块 ====================
 *
 * 之前用 GStreamer 的 `alsasink` 播放下行音频，**只要一开，麦克风采集就死**。
 * 实测（`tools/audio/alsa_duplex_probe.c`，板端自研工具）：
 *
 *   | 顺序 / 配置                         | 播放运行时的采集    |
 *   |-------------------------------------|---------------------|
 *   | 采集先开 → 播放后开（default 16k）  | **85 帧/秒** ❌     |
 *   | 采集先开 → 播放后开（hw:0,0 16k）   | 48 帧/秒 ❌         |
 *   | 采集先开 → 播放后开（default 48k）  | 80 帧/秒 ❌         |
 *   | **播放先开 → 采集后开**             | **16003 帧/秒** ✅  |
 *   | 开播放→**关掉**→采集→再开播放       | 再开播放**又死** ❌  |
 *   | **播放常驻（不关）+ 采集**          | 15984 帧/秒 ✅      |
 *   | 播放常驻 + 采集 + 第二个播放        | 第二个**打不开** ❌ |
 *   （基线：无播放时 15992 帧/秒）
 *
 * 内核侧证据：`rockchip-sai 20960000.sai: ASoC: error at
 * soc_component_trigger ... -12`（-ENOMEM），每 10ms 刷一次。
 *
 * ⇒ 三条铁律（本模块的整个设计就建立在它们之上）：
 *
 *   ① **不是采样率问题、不是设备名问题**（`default`/`hw:0,0`、16k/48k 全都会死）
 *      —— 是 **SAI 的启动顺序**：
 *      纯采集时 SAI 被配成 **RX-only**；播放后来加入要重配成 TX+RX，
 *      驱动做这一步**失败**。先开播放则 SAI 从一开始就带 TX，之后加 RX 没问题。
 *
 *   ② **"碰一下"播放不够** —— 播放**一关，SAI 就退回去**，再开播放照样死。
 *      ⇒ 必须**全程保持**一个播放流。
 *
 *   ③ **ALSA 只有 1 个 playback 子设备**（`subdevices_count: 1`）
 *      ⇒ **两个播放流不可能共存**。
 *      ⇒ 「每个会话建一个 alsasink」的架构**从原理上就不可能工作**。
 *
 * ==================== 本模块怎么解决 ====================
 *
 * ```
 *  启动阶段（★ 顺序是硬要求）：
 *      ① audio_speaker_create()
 *           ├─ 打开播放设备
 *           ├─ 灌满静音
 *           └─ snd_pcm_start()      ← 设备进入 RUNNING，SAI 拿到 TX
 *      ② media_audio_talk_create() ← 此时才开采集（RX 加入已有 TX）
 *
 *  运行阶段：
 *      webrtcbin → rtpopusdepay → opusdec → audioconvert
 *                → capsfilter[16k/mono] → appsink
 *                                            │ on_new_sample
 *                                            ▼
 *                                    audio_speaker_push()
 *                                            │ （无锁环）
 *                                            ▼
 *                                    播放线程：mono→stereo + 增益
 *                                            │
 *                                            ▼
 *                                    snd_pcm_writei(阻塞)  ← 天然节拍
 * ```
 *
 * ★★ 关键设计：**播放线程永远在写**。
 *    环里没有数据就写**静音** —— 这不浪费（静音本来就要占满 DAC 的时间轴），
 *    而且是**保住 SAI 的 TX 通路**的唯一办法。
 *    ⚠️ 若改成"没数据就休眠不写"，SAI 会在几十毫秒后因 underrun 停掉 TX，
 *       那时再想开就回到"播放后开 ⇒ 采集死"的老问题。
 *
 * ★ 为什么换成 appsink 而不是继续用 alsasink：
 *    因为 alsasink 会**自己打开 ALSA 设备**（每会话一个），
 *    而我们必须在启动时就把那唯一一个播放子设备占住。
 *    ⇒ 播放设备的所有权必须收到一个**全局唯一的模块**手里。
 *
 * ==================== 顺带的好处 ====================
 *
 *   · **不用再抢扬声器**：设备是全局独占的，会话只往环里推，不碰硬件。
 *     （原来 `u32_speaker_owner` 那套"抢占 if 旧会话已死"的复杂逻辑
 *       根本原因是 alsasink 独占设备，现在这个前提消失了。）
 *   · **格式零协商风险**：opusdec 出 16k/mono，播放就是 16k；
 *     与采集**同采样率同格式** ⇒ 不需要 audioresample、不需要 audioconvert 链尾，
 *     少一段 GStreamer 协商就少一类 `not-negotiated` 隐形故障。
 *   · **增益在软件里做**（一个整数乘法），比 volume 元素更好观测。
 */

#ifndef AUDIO_SPEAKER_H_
#define AUDIO_SPEAKER_H_

#include <stdint.h>
#include "lib/media/audio/audio_format.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 常量 ============================ */

/** 播放采样率。
 *  ★★ 必须与采集（`AUDIO_CAP_*`）/ Opus 编码器**完全一致**：
 *     三者任一不同，AEC 的参考信号就与麦克风信号对不上，
 *     结果是**只会"效果变差"，不报任何错**。
 *  ★ 16kHz 是板端 ALSA 采集方向的硬件原生率，播放跟着它最稳。*/
#define AUDIO_SPEAKER_RATE             (AUDIO_SAMPLE_RATE_HZ)

/** 硬件通道数。
 *  ★ ES8389 是立体声 codec，采集侧用的就是 2ch。
 *    播放侧给 2ch 与采集**对称**，避免"两个方向通道数不同"
 *    又要驱动去重新配置（那正是踩坑的地方）。
 *  ★ 本模块**对外接收单声道**（Opus 解出来就是 mono），
 *    内部把每个样本复制到所有通道。*/
#define AUDIO_SPEAKER_CHANNELS         (2u)

/** 周期（20ms @16kHz）—— 与采集侧一致 */
#define AUDIO_SPEAKER_PERIOD_SAMPLES   (320u)

/** ALSA 缓冲帧数 = 4 个周期（80ms）
 *  ⚠️ 这是**硬件/FIFO 那一段**的延迟，不是软件环的。
 *    调大能抗调度抖动，但会直接加到"对讲延迟"上。*/
#define AUDIO_SPEAKER_BUFFER_SAMPLES   (1280u)

/** 软件环容量（样本，单声道）。
 *  ★ 必须是 2 的幂（用 &mask 取模，有运行时校验）。
 *  ★ 16384 = 1.024 秒。
 *    ⚠️ 这不是"延迟"：环只装「webrtc 已经送到、但还没轮到播」的数据，
 *       稳态下只有二十来毫秒。这个容量是给"会话刚建立时的一小段突发"留的余量。*/
#define AUDIO_SPEAKER_RING_SAMPLES     (16384u)

/** 环积压上限（样本）：超过就丢**最老**的数据。
 *  ★★ 与采集侧的参考信号环相反，播放侧必须丢最老而不是最新：
 *     播放是"时间轴"——积压意味着**延迟越来越大**，
 *     用户会听到"对方的话越来越晚"。丢最新只是丢一小段，
 *     丢最老才能把延迟拉回来。
 *
 *  ★ 实现在**消费者侧**（播放线程）—— 因为只有它拥有读指针。
 *    生产者（GStreamer 线程）环满时只能丢新增的，
 *    但它**几乎永远不会触发**：本上限远小于 AUDIO_SPEAKER_RING_SAMPLES，
 *    消费者早在环真满之前就重同步了。*/
#define AUDIO_SPEAKER_RING_MAX_SAMPLES (8000u)     /* 0.5 秒 */

/** 环积压回落目标（丢完之后保留的量）*/
#define AUDIO_SPEAKER_RING_TARGET_SAMPLES (1600u)  /* 0.1 秒 */

/** 默认软件增益（百分比）*/
#define AUDIO_SPEAKER_VOLUME_DEFAULT   (40u)

/* ============================ 配置 ============================ */

typedef struct
{
    /** ALSA 设备名。NULL 或空串 = 用 ALSA 的 "default"。
     *  ⚠️ 实测 `default` 与 `hw:0,0` 在**冲突行为上没有区别**
     *     （都一样会死），所以这里选哪个不影响本模块的修复效果。
     *     保留 `default` 是因为它兼容将来加 dmix/plug 配置。*/
    const char *psz_device;

    /** 采样率；0 = 用 AUDIO_SPEAKER_RATE */
    uint32_t    u32_rate;

    /** 硬件通道数；0 = 用 AUDIO_SPEAKER_CHANNELS */
    uint32_t    u32_channels;

    /** 软件增益（0~100）；0 = 用默认 40
     *  ★ 这是"听感"参数，最终以人耳为准 —— 别照公式定。*/
    uint32_t    u32_volume;

    /** 是否把真彩色试听细节打到日志（前几帧）*/
    int32_t     b_verbose;

} audio_speaker_config_t;

/* ============================ 统计 ============================ */

typedef struct
{
    uint64_t u64_pushed;        /**< 从 GStreamer 推进来的样本（mono）*/
    uint64_t u64_dropped;       /**< 因环满被丢掉的样本（★ 应恒为 0）*/
    uint64_t u64_written;       /**< 真正写进 ALSA 的帧数（含静音）*/
    uint64_t u64_silence_frames;/**< 其中补的是静音的帧数 */
    uint64_t u64_underrun;      /**< ALSA -EPIPE 次数 */
    uint64_t u64_poll_errors;   /**< 其它写失败次数 */
    uint32_t u32_ring_used;     /**< 当前环积压（样本）*/
    uint32_t u32_ring_peak;     /**< 历史最大积压（样本）★ 判断"延迟有没有累积" */
} audio_speaker_stats_t;

/* ============================ 句柄 ============================ */

typedef struct audio_speaker_t audio_speaker_t;

/* ============================ 接口 ============================ */

/**
 * @brief   创建播放实例（★ 打开 ALSA + 灌静音 + start + 起线程）
 *
 * @param   pst_cfg 配置；NULL 用全部默认
 * @return  成功: 句柄；失败: NULL（原因见日志）
 *
 * @note    ★★ 返回时**设备已经 RUNNING**（本函数内同步完成 prime+start）。
 *            这不是实现细节，而是**契约**：
 *            调用方必须在打开采集**之前**调用本函数，
 *            否则 SAI 会先被配成 RX-only，之后再说 TX 就晚了（见文件头）。
 *
 *          ⚠️ 失败时**不能静默降级**（不能"没声音也继续跑"）：
 *             现在必须让调用方知道"扬声器不可用"，
 *             因为改动启动顺序本身是有代价的（会占用一个 ALSA 子设备）。
 */
audio_speaker_t *audio_speaker_create(const audio_speaker_config_t *pst_cfg);

/**
 * @brief   销毁（停线程 + 关设备）
 *
 * ⚠️ 调用顺序上有讲究：**必须在下行音频链路完全停止之后**再调，
 *    否则 appsink 回调可能正在 push（那边会看到 pst == NULL 而安全返回，
 *    但更干净的做法是先停 GStreamer 管道）。
 */
void audio_speaker_destroy(audio_speaker_t *pst_pb);

/**
 * @brief   推入待播放的单声道 PCM（★ 在 GStreamer streaming 线程里调用）
 *
 * @param   pi16_mono  单声道 S16LE 样本
 * @param   u32_n      样本数
 * @return  >=0: 实际入环的样本数；<0: 参数错误
 *
 * @note    ★★ 本函数**绝不允许阻塞、绝不分配内存、绝不打日志**（前几帧除外）：
 *            它是 GStreamer 的 streaming 线程，阻塞会直接卡住整条下行链。
 *          ★ 环满（极端情况）时丢**新**数据 —— 这里丢不了老的，
 *            因为读指针归播放线程独占（改了就不是无锁了）。
 *            真正治"延迟失控"的是播放线程的重同步，
 *            见 AUDIO_SPEAKER_RING_MAX_SAMPLES。
 *          ⚠️ 丢数据时**不能**在这里打印 —— 会淹没 streaming 线程的日志。
 *             丢弃计数走 stats，由周期诊断打印。
 */
int32_t audio_speaker_push(audio_speaker_t *pst_pb, const int16_t *pi16_mono,
                            uint32_t u32_n);

/**
 * @brief   运行时调整软件增益（0~100）
 * @note    也可以在 push 之前就通过 create 的 cfg 设好。
 */
void audio_speaker_set_volume(audio_speaker_t *pst_pb, uint32_t u32_percent);

/**
 * @brief   是否已就绪（设备真的在 RUNNING）
 * @return  1 = 就绪；0 = 未就绪/参数为 NULL
 *
 * ★ 用于调用方判断"要不要把下行音频接到 appsink"：
 *   没就绪的话接了也是白接（数据没人播）。
 */
int32_t audio_speaker_is_ready(const audio_speaker_t *pst_pb);

/**
 * @brief   取统计（任意线程可调）
 */
void audio_speaker_get_stats(const audio_speaker_t *pst_pb,
                              audio_speaker_stats_t *pst_out);

/**
 * @brief   打印一行诊断（周期日志用；内部自己判断是否该打）
 */
void audio_speaker_log_stats(const audio_speaker_t *pst_pb);

#ifdef __cplusplus
}
#endif

#endif /* AUDIO_SPEAKER_H_ */
