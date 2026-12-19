/**
 * @file    audio_format.h
 * @brief   音频通路的**唯一样式来源** —— 采样率 / 声道数
 * @author  oysh
 * @date    2026-11-01
 *
 * @par 为什么需要这个文件（待办 #31）
 *
 * 板子的音频链路有**五处**必须用同一个采样率：
 *
 * @code
 *   ALSA 采集 (capture.c)      AUDIO_CAP_SAMPLE_RATE
 *        ↓
 *   降噪     (ns.c)            AUDIO_NS_SAMPLE_RATE
 *        ↓
 *   Opus 编码 → WebRTC 上行
 *        ↓
 *   扬声器   (speaker.c)       AUDIO_SPEAKER_RATE
 *        ↓
 *   AEC 参考 (aec.c)           AUDIO_AEC_SAMPLE_RATE   ← 必须与采集**严格**同格式
 *        +
 *   GStreamer 下行 capsfilter  （曾硬编码 16000）
 * @endcode
 *
 * 在此之前，这四个宏**各自定义成 (16000u)**，每个文件都写了一句
 * "必须与 XXX 保持一致" —— 但一致性只靠注释约束。
 *
 * @par 不一致会怎样（为什么这值得单独一个头文件）
 *
 * **不会有任何报错。** 症状全都是"效果变差"或不明显的行为异常：
 *
 * | 谁和谁不一致 | 症状 |
 * |---|---|
 * | AEC 与采集 | 回声消除完全失效，但日志一切正常，只是"有回音" |
 * | 播放与 AEC 参考 | AEC 消错东西（把要说的话消掉、回声留着） |
 * | GStreamer 下行 capsfilter 与 speaker | 播放模块把它当另一种格式重排 ⇒ 声音乱掉 |
 * | 采集与 Opus 编码器 | Opus 报参数错（这一条反倒会报错） |
 *
 * ⇒ 这类"静默劣化"是最难查的一类。所以改为**单点定义**：
 *   四个宏全部展开成同一个常量，不一致在类型层面不可能发生。
 *
 * @par 为什么是 16000
 *
 * 板端 ALSA 采集方向的原生率就是 16 kHz（见 speaker.h 的说明），
 * 播放跟着它最稳，避免额外重采样。
 * ⚠️ 改这个值要同时确认 ALSA 侧支持、并且 AEC/NS 算法是否按 16k 假设
 *    （AEC 的滤波器长度、NS 的帧长都是按 16k 调过的）。
 *
 * @par 使用方式
 *
 * 新代码**直接用本文件的宏**；四个模块头文件里的旧宏保留，
 * 但已改为引用这里 —— 所以改这一处，全线生效。
 */

#ifndef AUDIO_FORMAT_H_
#define AUDIO_FORMAT_H_

#include <stdint.h>

/**
 * @brief 全链路统一的音频采样率（Hz）
 *
 * ★ 这是**唯一真源**。四个模块头文件里的
 *   `AUDIO_CAP_SAMPLE_RATE` / `AUDIO_NS_SAMPLE_RATE` /
 *   `AUDIO_SPEAKER_RATE` / `AUDIO_AEC_SAMPLE_RATE`
 *   全部定义为它，不再各写一个 16000。
 */
#define AUDIO_SAMPLE_RATE_HZ        (16000u)

/**
 * @brief 全链路统一的声道数
 *
 * ★ 必须单调（mono）：
 *   · Opus 编码器按单声道配置
 *   · AEC 只用单声道参考
 *   · 播放模块只接受单声道（内部自己做 mono→stereo 展开）
 *
 * ⚠️ ALSA 采集侧要按 **2 声道**打开设备（SAI 不支持单声道 PCM），
 *   那是**硬件接口**的约束，与这里"通路的逻辑声道数"是两件事，
 *   见 capture.c 里的说明 —— 不要把这个值当成 ALSA 的通道数。
 */
#define AUDIO_CHANNELS_MONO         (1u)

/**
 * @brief 一帧的样本数（20 ms @ 16 kHz = 320）
 *
 * ★ Opus 的标准帧长就是 20 ms；采样率改了这个值也要跟着改。
 * ★ 用它而不是各自写 320，理由同上。
 */
#define AUDIO_FRAME_SAMPLES_20MS    (AUDIO_SAMPLE_RATE_HZ / 50u)

#endif /* AUDIO_FORMAT_H_ */
