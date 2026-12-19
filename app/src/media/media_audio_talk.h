/**
 * @file    media_audio_talk.h
 * @brief   音频对讲 —— 麦克风 → Opus → WebRTC 发送链路（Phase D）
 *
 * ============================ 它是什么 ============================
 *
 * 把三个既有模块接起来，本身**不做任何编解码或采集**：
 *
 *     audio_capture        audio_ring + opus_encoder      wrtc_bridge
 *    (ALSA 采集线程)   →   (凑整帧 → 编码)           →   (appsrc→rtpopuspay)
 *         回调              在采集线程里完成              扇出到 N 个会话
 *
 * ============================ 为什么单独一层 ============================
 *
 * ★ 采集模块不该知道 Opus，编码模块不该知道 WebRTC。
 *   这层胶水只做"凑帧 + 转发"，改任何一端都不影响另外两端。
 *
 * ★★ 线程模型（最需要说清楚的一点）：
 *
 *     on_capture_pcm() 直接在 **ALSA 采集线程** 里跑，不另起线程。
 *     因此整条链路是"采集节拍驱动"的 —— 采集给多少帧就编多少帧。
 *
 *     为什么不开独立线程 + 队列：
 *       ① 音频是**等时**的（20ms 一帧，恒定），没有视频那种"突发大帧"
 *          需要缓冲削峰；
 *       ② 多一个队列就多一层延迟和一处可能积压的地方，
 *          而积压的表现是"越说越延迟"（延迟只增不减）。
 *       ③ Opus 16kHz 单声道编码约 0.1~0.5ms/帧，
 *          在 20ms 的采集周期里占比小，直接编不会拖慢采集。
 *
 *     这依赖一个前提：wrtc_bridge_push_audio() **绝不阻塞**
 *       —— 它内部的 appsrc 设了 block=FALSE（满了丢帧而非反压）。
 *       如果哪天改成阻塞式，这条链会立刻变成"录音爆音制造机"。
 *
 * ============================ PTS 与同步 ============================
 *
 * ★ Opus 的 RTP 时钟固定 **48kHz**（RFC 7587），与采样率无关。
 *   16kHz / 20ms 一帧 ⇒ 时间戳步进 = 48000 × 0.02 = 960。
 *   rtpopuspay 会自动把 GstBuffer 的 PTS（纳秒）换算成这个时钟，
 *   所以我们只需给出**正确的 PTS**，不必自己算 RTP 时间戳。
 *
 * ⚠️ 已知限制：音频 PTS 基准与视频 PTS 基准**各自独立**
 *    （bridge 内部按"每会话首个包"归零）。
 *    因此音视频起点可能相差几十毫秒 —— 日常对讲听不出，
 *    但严格意义的唇音同步（lip sync）不保证。
 *    要做到精确对齐，需要音视频共用同一系统时钟做基准（见 Phase G）。
 */

#ifndef MEDIA_AUDIO_TALK_H_
#define MEDIA_AUDIO_TALK_H_

#include <stdint.h>

/* ★ 用 "wrtc/xxx.h" 而不是 "wrtc_bridge.h"：
 *   Makefile 的 -I 只到 -I$(LIB)/net（没有 -I$(LIB)/net/wrtc），
 *   这是项目既有约定（media_pipeline_internal.h 同样写法）。*/
#include "lib/net/wrtc/wrtc_bridge.h"
/* ★ AEC 句柄类型（media_audio_talk_set_aec 的参数）*/
#include "lib/media/audio/aec.h"
#ifdef __cplusplus
extern "C"
{
#endif

typedef struct media_audio_talk_t media_audio_talk_t;

/** 运行时统计（用于诊断输出）*/
typedef struct
{
    uint64_t u64_pcm_callbacks;     /**< 采集回调次数 */
    uint64_t u64_encoded;           /**< 成功编码的 Opus 帧数 */
    uint64_t u64_encode_err;        /**< 编码失败次数 */
    uint64_t u64_bridge_pushed;     /**< 交给 bridge 的包数 */
    uint64_t u64_ring_peak;         /**< 环形缓冲历史峰值（样本）—— 判断是否积压 */
    uint64_t u64_ring_drop;         /**< 因环形缓冲满而丢掉的样本数（★非 0 = 有问题）*/
} media_audio_talk_stats_t;

/**
 * @brief   创建音频对讲（不启动）
 *
 * @param   pst_bridge  已创建但**无需已启动**的桥接（须保证存活期覆盖本对象）
 * @return  NULL: 失败（ALSA 打不开 / Opus 创建失败 / 内存不足）
 *
 * @note    ★ 只创建采集与编码器，不碰 GStreamer。
 *            bridge 能不能发出去由 bridge 自己的会话决定 ——
 *            没有浏览器连接时，包推给 bridge 会返回 0，
 *            这是正常状态，不是错误。
 *
 *          ⚠️ 创建时会设置 codec 增益（见 audio_capture_config_t 的说明：
 *             出厂 PGA=0 会导致录到 −66dBFS 的"有数据但无声"）。
 */
media_audio_talk_t *media_audio_talk_create(wrtc_bridge_t *pst_bridge);

/**
 * @brief   启动采集（起 ALSA 采集线程）
 * @return  0: 成功; 非 0: 失败
 */
int32_t media_audio_talk_start(media_audio_talk_t *pst_talk);

/**
 * @brief   停止采集（阻塞到采集线程退出）
 *
 * @note    ★ 必须在 bridge 停止**之前**调用：
 *            否则采集线程还在往已经拆掉的会话里推包。
 *            （bridge 内部有锁保护不会崩，但会白推一堆无用包。）
 */
void media_audio_talk_stop(media_audio_talk_t *pst_talk);

/** 销毁（会先 stop）。允许传 NULL */
void media_audio_talk_destroy(media_audio_talk_t *pst_talk);

/** 取统计快照 */
void media_audio_talk_get_stats(const media_audio_talk_t *pst_talk,
                                media_audio_talk_stats_t *pst_out);

/**
 * @brief   把 AEC 挂到音频采集链上（必须在 start 之前调用）
 *
 * @param   pst_talk  句柄
 * @param   pst_aec   AEC 句柄（`audio_aec_t*`）；传 NULL 卸载
 *
 * @return  0: 成功; 非 0: 失败
 *
 * @note   ★ 本函数只是**转发**给 `audio_capture_set_aec()`。
 *
 *     为什么保留这一层而不是让上层直接拿 `audio_capture_t*`：
 *       上层（pipeline）不应该知道“采集模块”的存在 ——
 *       它只知道“音频对讲”这个整体。
 *       （反过来也成立：talk 不暴露内部句柄，以后换掉采集实现
 *         不需要改上层。）
 *
 *   ★★ 调用方还需同时做一件事：把 WebRTC 下行注册为参考信号源。
 *      即：
 *          media_audio_talk_set_aec(talk, aec);
 *          wrtc_bridge_set_ref_sink(bridge, on_ref, aec);
 *      少任何一步，AEC 都拿不到参考信号 ——
 *      表现为“AEC 跑着但 ERLE≈0、回声完全没消”。
 *      （采集侧与 bridge 侧分属两个模块，没法在内部自动接起来。）
 */
int32_t media_audio_talk_set_aec(media_audio_talk_t *pst_talk,
                                 audio_aec_t *pst_aec);

#ifdef __cplusplus
}
#endif

#endif /* MEDIA_AUDIO_TALK_H_ */
