/**
 * @file    rtp_opus.h
 * @brief   Opus 的 RTP 打包（RFC 7587）—— 关卡 10
 * @author  oysh
 * @date    2026-09-21
 *
 * ==================== 为什么单独一个模块（不复用 rtp_h264.c）====================
 *
 * 三点理由，每条都成立：
 *
 *   ① **不需要分片逻辑**
 *      视频一个 IDR 帧 155 KB → 必须切成 ~111 个 FU-A 分片。
 *      音频一个 20ms 包只有 **80 字节**（实测），
 *      **永远一帧一包**，不可能触发 MTU 上限。
 *      → 复用带来的只有"用不上的复杂分支"。
 *
 *   ② **时钟频率不同**
 *      视频 90 kHz，Opus **恒为 48 kHz**（RFC 7587 §4.1）。
 *      `rtp_h264.c` 里到处写着 90000（换算、步长、断言），
 *      参数化它要动到刚稳定的视频热路径。
 *
 *   ③ **零回归风险**
 *      视频链路本会话刚修完 5 个 bug、刚验证通过。
 *      独立成模块 → **视频一行不改**。
 *
 * ==================== ★★★ 最容易错的三件事 ====================
 *
 * 【① RTP 时间戳时钟是 48000，不是采集率 16000】
 *
 *   ⚠️ 详见 `opus_encoder.h` 的长注释。要点：
 *      · 采集/编码在 16 kHz
 *      · 但 RTP timestamp **恒以 48 kHz 计**（RFC 7587 §4.1）
 *      · 每 20ms 帧的增量 = **960**（= 20ms × 48）
 *
 *   若写成 320（= 16000 × 0.02），浏览器会认为音频**慢了 3 倍**
 *   → 抖动缓冲无限增长 → 声音越来越延迟，最终被丢弃。
 *   ★ 这与视频侧刚修的 bug（按固定 fps 合成时间戳）是同一类错误。
 *
 * 【② marker 位对音频的语义与视频完全不同】
 *
 *   视频：marker=1 标记"一帧的最后一个包"→ 解码器靠它拼帧。
 *   音频：marker=1 标记**一个话段的开始**
 *         （RFC 3551 §4.1："first packet after silence"）。
 *
 *   ★ 本模块的做法：**恒定置 0**。
 *
 *   为什么（这是个有意的取舍，不是偷懒）：
 *     · 我们没有 VAD（语音活动检测）/ DTX（不连续发送）
 *       → 没有"silence"这个概念
 *     · 恒定置 1 是错的：会让接收端**每 20ms** 以为"新话段开始"
 *     · 恒定置 0 是安全的：接收端不依赖 marker 也能正确解码 Opus
 *       （Opus 是定长帧 + 时间戳驱动的，本身无帧边界歧义）
 *
 *   ⚠️ 若将来启用 DTX（静音停发），**必须**在这里做话段检测 ——
 *      否则静音后的第一个包没标记，接收端无法区分"静音结束"
 *      与"丢包"。这个注释就是给那时的自己看的。
 *
 * 【③ Opus 的 RTP 载荷没有额外头部】
 *
 *   ⚠️ 与 H.264 对比：
 *        H.264 单包 → RTP 头后直接是 NAL（无额外头）
 *        H.264 分片 → RTP 头后要加 2 字节 FU indicator + FU header
 *        Opus       → RTP 头后**直接就是 Opus 数据**，一个字节都不加
 *
 *   → 本模块的打包函数因此极其简单（就是把 Opus 数据拷到 RTP 头后面）。
 *     但要小心别"顺手"加上什么东西 —— 多一个字节就解不出声。
 *
 * ==================== PT 与 SDP 的对应 ====================
 *
 *   PT=111 是 WebRTC 生态对 Opus 的惯例值（非强制，由 SDP 协商）。
 *   SDP 里会写：
 *       m=audio 9 UDP/TLS/RTP/SAVPF 111
 *       a=rtpmap:111 opus/48000/2          ← ★ 注意这里写 48000
 *       a=fmtp:111 minptime=10;useinbandfec=1
 *
 *   ⚠️ `opus/48000/2` 里的 48000 是【RTP 时钟率】，
 *      不是采集率（我们采集是 16000）—— 这正是第 ① 条说的那件事。
 *      而 `/2` 是"最多 2 声道"（Opus 的规定写法，即使我们发单声道）。
 *
 *   ★ 所以 PT 应该从 SDP offer 里解析出来用，不要硬编码 111 ——
 *     虽然浏览器通常就发 111。本模块保留可配置。
 */

#ifndef RTP_OPUS_H_
#define RTP_OPUS_H_

#include <stdint.h>

/* ★ 复用 rtp_h264.h 里的公共常量与包头扩展定义 ——
 *   它们（RTP_HEADER_BYTES / RTP_EXT_* / RTP_MAX_PACKET_BYTES）
 *   是 RFC 层面的东西，与编码无关，不该重复定义。
 *   ⚠️ 但【不要】复用 rtp_packetizer_t —— 那里面满是视频专用的
 *      状态（is_h265 / max_payload / frame_count / fps）。*/
#include "lib/net/rtp/rtp_h264.h"
#include "lib/net/rtp/rtp_twcc_counter.h"
#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 常量 ============================ */

/** Opus 的 RTP 时钟频率（★ RFC 7587 §4.1 规定恒为 48000）*/
#define RTP_OPUS_CLOCK_HZ           (48000u)

/** 一帧的时长（毫秒）—— Opus 的标准帧长之一
 *
 *  ⚠️ 与 `AUDIO_OPUS_FRAME_MS`（opus_encoder.h）**必须保持一致**。
 *     这里重复定义是【有意】的：
 *       本模块是【纯打包逻辑】，不该依赖编码库的头文件
 *       （那样单测就必须链 libopus，而打包逻辑跟 libopus 毫无关系）。
 *     两个值的绑定关系由 `test_rtp_opus.c` 的编译期断言看守（见那里）。*/
#define RTP_OPUS_FRAME_MS           (20u)

/** ★★★ 每帧的 RTP 时间戳增量 = 20ms × 48kHz = **960**
 *
 *  ⚠️⚠️ 这是本模块最容易写错、后果最严重的地方：
 *
 *        960 = 20ms × 48000Hz   ← ✅ 正确（RFC 7587）
 *        320 = 20ms × 16000Hz   ← ❌ 直觉陷阱（那是【采集率】）
 *
 *  若写成 320，浏览器会认为每包代表 320/48000 = 6.67ms，
 *  而实际是 20ms → **音频时间轴慢了 3 倍**
 *  → 抖动缓冲无限增长 → 声音越来越延迟，最终丢弃。
 *  ★ 而板子侧一切正常（采集/编码/发包全对），极难定位。
 *
 *  与视频侧刚修的 bug（按固定 fps 合成时间戳）是**同一类错误**：
 *  时间轴与实际不符。只是方向相反。*/
#define RTP_OPUS_TS_INCREMENT       \
    ((RTP_OPUS_CLOCK_HZ * RTP_OPUS_FRAME_MS) / 1000u)       /* 960 */

/** 默认 payload type（WebRTC 生态惯例；实际应用 SDP 协商值覆盖）*/
#define RTP_OPUS_DEFAULT_PT         (111u)

/** 单包最大载荷（Opus 帧远小于此，留着是为了 API 一致性）*/
#define RTP_OPUS_MAX_PAYLOAD        (1200u)

/** 无效的 twcc 序号（表示"未启用"）*/
#define RTP_OPUS_TWCC_SEQ_NONE      (0xFFFFu)

/* ============================ 返回码 ============================ */

#define RTP_OPUS_OK                 (0)
#define RTP_OPUS_ERR_PARAM          (-1)    /**< 参数错误 */
#define RTP_OPUS_ERR_TOO_LARGE      (-2)    /**< 载荷超过 max_payload */
#define RTP_OPUS_ERR_SEND           (-3)    /**< 发送回调返回失败 */

/* ============================ 打包器 ============================ */

/**
 * @brief   Opus RTP 打包器状态
 *
 * @note    ★ 每个会话（每个客户端）一个实例 —— seq / timestamp / ssrc
 *            都是会话独立的。多客户端共用一个实例会让 seq 跳变，
 *            浏览器判定为丢包。
 */
typedef struct
{
    uint32_t  u32_ssrc;             /**< 同步源标识，会话内不变 */
    uint16_t  u16_sequence;         /**< 下一个 RTP 序列号 */
    uint32_t  u32_timestamp;        /**< 当前 RTP 时间戳（48kHz）*/
    uint8_t   u8_payload_type;      /**< PT（SDP 协商值）*/
    uint32_t  u32_max_payload;      /**< 单包最大载荷 */

    /* ---- 头扩展 ---- */
    uint8_t   u8_twcc_ext_id;       /**< transport-cc 扩展 ID（0 = 关闭）*/
    uint16_t  u16_twcc_seq;         /**< transport-cc 序号（每包 +1）*/

    /** ★★ 共享的 twcc 序号计数器（关卡 10 决定：会话级共享）
     *
     *  非 NULL 时**不再使用** `u16_twcc_seq`，改用这个指针指向的变量。
     *
     *  ★ 为什么必须共享（poll 一下传输层语义）：
     *      `transport-cc` 是 **per-transport**（BUNDLE 组）的概念，
     *      不是 per-SSRC。浏览器要靠这一个序号空间给"这个传输上
     *      收到的所有包"统一排序，才能正确测量延迟。
     *      → 音视频各自独立计数 = 序号在两组之间交错冲突
     *        → 浏览器算出的到达间隔全是错的 → 拥塞控制误判。
     *
     *  ★ 为什么用【指针】而不是把计数器整个挪到 session：
     *      视频打包器（rtp_h264.c）同样需要一个来源。
     *      用指针注入 → 两侧都保持"我只管用，不管存"的语义，
     *      计数器的所有者明确是 session（单一真相源）。
     *      改 `emit_packet` 只需 3 行，视频热路径风险接近零。
     *
     *  ⚠️ 生命周期：指向的变量必须比打包器活得久
     *     （本项目里它是 webrtc_session_t 的成员，会话存续期间有效）。
     */
    /** ★★ 共享的 twcc 序号【分配器】（关卡 10：音视频共用序号空间）
     *
     *  非 NULL 时**不再使用** `u16_twcc_seq`，而是每包向它分配。
     *
     *  ★★ 为什么是「分配器」而不是「计数器指针」（★ 关键设计）：
     *
     *    ⚠️⚠️ 用计数器指针时，流程必然是：
     *        读当前值 → 填包头 → 发包 → 递增
     *        两个线程会在这中间交错 → **拿到同一个号**
     *
     *     即使给"读"和"递增"各加锁也没用 ——
     *     因为两步之间有**发包**（不能持锁发包，sendto 可能阻塞），
     *     窗口永远存在。
     *
     *    ★ 正确做法：`rtp_twcc_counter_alloc()` 把"读+递增"
     *      合成一个原子动作 —— 取号的那一刻号码就已属于本包。
     *      这与现实中"取号机"的道理一样。
     *
     *  详见 `rtp_twcc_counter.h` 的文件头。
     *
     *  ⚠️ 生命周期：指向的分配器必须比打包器活得久
     *     （本项目里它是 webrtc_session_t 的成员）。*/
    rtp_twcc_counter_t *pst_twcc_counter;

    /** ★ 本包实际分配的 twcc 序号（供发送侧记录 departure 用）。
     *
     *  ⚠️ 必须在【打包时】缓存，不能事后重新分配 ——
     *     重新分配会得到**下一个**号，而包里写的是这一个。*/
    uint16_t            u16_last_alloc_twcc;

    /* ---- 统计（排障用）---- */
    uint64_t  u64_packets;          /**< 已打包的包数 */
    uint64_t  u64_bytes;            /**< 累计载荷字节数 */
    uint32_t  u32_last_payload;     /**< 最近一个包的数据字节数 */

} rtp_opus_t;

/* ============================ 接口 ============================ */

/**
 * @brief   初始化打包器
 *
 * @param   pst_opus    打包器，不可为 NULL
 * @param   u32_ssrc    SSRC。传 0 = 内部用真实熵生成（★ 不要用固定值）
 * @param   u8_pt       payload type（填 RTP_OPUS_DEFAULT_PT 或 SDP 协商值）
 *
 * @return  RTP_OPUS_OK / RTP_OPUS_ERR_PARAM
 *
 * @note    ★★ SSRC 与初始 seq 都用 `getrandom()` 取真实熵 ——
 *            这不是洁癖，本会话踩过坑：
 *
 *  ⚠️ 视频那边原来是 `seed = (uint32_t)(uintptr_t)pst ^ 0x5A5A5A5A`，
 *     以为"指针地址是随机的"。
 *     但打包器是**嵌在 calloc 出来的会话结构里**的
 *     → 每次重启进程，堆地址**完全一样**
 *     → 初始 seq **永远是同一个值**（实测：连续三次都是 14586）。
 *
 *     后果：RFC 3550 要求初始 seq/SSRC 随机，
 *     固定的值会让"同一个流重启"在老会话的接收窗口里被判定为重放/乱序。
 *     而且严格的对端（或某些中间设备）会因此丢弃整个流。
 *
 *     ★ 所以本模块**从一开始就用真熵**，不留这个坑。
 */
int32_t rtp_opus_init(rtp_opus_t *pst_opus, uint32_t u32_ssrc, uint8_t u8_pt);

/**
 * @brief   设置 transport-cc 头扩展 ID
 *
 * @param   pst_opus    打包器
 * @param   u8_ext_id   扩展 ID（1~14 = 启用，0 = 关闭）
 *
 * @return  RTP_OPUS_OK / RTP_OPUS_ERR_PARAM
 *
 * @note    ⚠️ ID 必须与 SDP 的 `a=extmap:<id>` 一致（实测 Chrome 用 5）。
 *          填错 → 浏览器按错误偏移读扩展 → 拥塞控制失效，
 *          但**音频照常能听**（这个 bug 极难发现）。
 */
int32_t rtp_opus_set_twcc_ext_id(rtp_opus_t *pst_opus, uint8_t u8_ext_id);

/**
 * @brief   ★★ 设置共享的 twcc 序号计数器（音视频共用一个序号空间）
 *
 * @param   pst_opus         打包器
 * @param   pu16_shared      指向会话级计数器（非 NULL 即启用共享）
 *
 * @return  RTP_OPUS_OK / RTP_OPUS_ERR_PARAM
 *
 * @note    详见结构体里 `pst_twcc_counter` 的长注释。
 *          ⚠️ 必须在开始发送【之前】设置（中途切换会让序号空间断层）。
 */
int32_t rtp_opus_set_twcc_counter(rtp_opus_t *pst_opus,
                                  rtp_twcc_counter_t *pst_counter);

/**
 * @brief   取【本包即将使用的】twcc 序号（★ 在发送回调内调用）
 *
 * @param   pst_opus 打包器
 * @return  twcc 序号；`RTP_OPUS_TWCC_SEQ_NONE` = 未启用
 *
 * @note   ★★ 语义（关卡 10 改为"返回本包实际分配的号"）：
 *            打包时已把分配到的号缓存在 `u16_last_alloc_twcc`，
 *            本函数只是把它读出来。
 *
 *         ⚠️ 所以必须**在打包后立即读**，中间不能插别的事
 *            （否则可能读到下一个包分配的值）。
 *
 *         ★ 与视频侧的差异值得注意：
 *           视频侧是"回调内部读，因为递增发生在回调之后"；
 *           音频侧是"分配时缓存，事后读缓存"。
 *           两者都是为了让**记录 departure 时拿到本包的号**，
 *           只是实现不同（因为音频无需回调时序假设，更直接）。
 *
 *         ⚠️ 号错位的后果（极端隐蔽，视频侧文档里有详述）：
 *            每个包的 (出发时刻, 字节数) 都挂到后一个包的序号上，
 *            而 TWCC 反馈里的到达时刻是对的 → 配错对
 *            → Δd 里混入包大小差异 → **虚假拥塞信号** → 无端降码率。
 *            而统计上 `send_hist_miss = 0`（序号都在表里），无任何报错。
 */
uint16_t rtp_opus_get_last_twcc_seq(const rtp_opus_t *pst_opus);

/**
 * @brief   打包一个 Opus 帧为 RTP 包并发送
 *
 * @param   pst_opus     打包器
 * @param   pu8_opus     Opus 数据（★ 不含任何额外头）
 * @param   u32_opus_len Opus 字节数
 * @param   fn_send      发送回调（与视频侧同签名，便于复用 session 的实现）
 * @param   p_send_ctx   回调上下文
 *
 * @return  RTP_OPUS_OK / RTP_OPUS_ERR_*
 *
 * @note    ★★ 时间戳处理策略：**主叫递增**
 *
 *            本函数内部**不碰** `u32_timestamp` 的值，
 *            而是用它当前的值发包，然后**按帧递增**
 *            （`+= OPUS_RTP_TS_INCREMENT`，即 960）。
 *
 *          ⚠️ 为什么不接受"外部传入 pts"（像视频侧那样）：
 *
 *            视频侧改成"用真实采集 PTS"是因为**帧率会变**
 *            （ISP 自动曝光让 30fps 掉到 7fps），
 *            按固定 fps 合成的时间戳会与真实时间脱节。
 *
 *            **音频不存在这个问题** —— 帧长恒为 20ms，
 *            960/帧 就是精确的时间轴。
 *            而且音频必须**等距**（它是等时信号），
 *            反而不能跟着 wall clock 的抖动走。
 *            （采集模块的时间戳也已经按样本数推算，见 audio_capture.h）
 *
 *          ★ 所以：音频这一侧"主叫递增"是**正确做法**，
 *            不是"没学视频的教训"。两者的正确答案不同，
 *            因为**约束不同**（视频帧率可变，音频帧长恒定）。
 *
 *          ⚠️ 若将来启用 DTX（静音停发），这里必须改成
 *            "按实际跳过的帧数补时间戳" —— 否则静音一段后
 *            时间戳会落后于真实时间。这个注释是给那时的自己看的。
 *
 * @note    ★ 载荷大小检查：超过 `u32_max_payload` 返回
 *            `RTP_OPUS_ERR_TOO_LARGE`。实测 32kbps@20ms 只有 80 字节，
 *            离上限很远 —— 但这个检查要留着（VBR 尖峰 + 高码率时有用）。
 */
int32_t rtp_opus_pack_frame(rtp_opus_t *pst_opus, const uint8_t *pu8_opus,
                            uint32_t u32_opus_len,
                            rtp_send_fn fn_send, void *p_send_ctx);

/**
 * @brief   重置时间戳（会话重建 / 长时间停发后重新开始时用）
 *
 * @param   pst_opus  打包器
 * @param   u32_ts    新的时间戳基准
 *
 * @return  RTP_OPUS_OK / RTP_OPUS_ERR_PARAM
 *
 * @note   ⚠️ 一般**不需要**调用。仅在"会话重建且对端换了浏览器"
 *          这类场景下才需要重置（新对端不需要延续旧时间轴）。
 *          同一会话内中途重置会让接收端误判为时间戳回绕。
 */
int32_t rtp_opus_reset_timestamp(rtp_opus_t *pst_opus, uint32_t u32_ts);

/**
 * @brief   取统计（诊断用）
 *
 * @param   pst_opus      打包器
 * @param   pu64_packets  【出，可 NULL】累计包数
 * @param   pu64_bytes    【出，可 NULL】累计载荷字节数
 * @param   pu32_last_len 【出，可 NULL】最近一包的数据字节数
 */
void rtp_opus_get_stats(const rtp_opus_t *pst_opus, uint64_t *pu64_packets,
                        uint64_t *pu64_bytes, uint32_t *pu32_last_len);

#ifdef __cplusplus
}
#endif

#endif /* RTP_OPUS_H_ */
