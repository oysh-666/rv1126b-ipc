/**
 * @file    rtcp_packet.h
 * @brief   RTCP 报文解析与构造（RFC 3550 / RFC 4585 / RFC 5104）—— 关卡 7
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== RTCP 在 WebRTC 里的位置 ====================
 *
 *   关卡 6 完成后，我们只做【单向发送】：设备 → 浏览器。
 *   但浏览器一直在给我们发 RTCP 反馈，之前全被当垃圾丢掉了。
 *   本模块把这些反馈【读懂】，关卡 7 才能真正"闭环"：
 *
 *   浏览器                                    设备（本模块）
 *   ──────────────────────────────────────────────────────────
 *   PLI  "我解不出画面，给我关键帧" ────────►  请求编码器插 IDR
 *   NACK "第 1234 号包我丢了"       ────────►  从重传缓冲取出来重发
 *   FIR  "重来一个完整序列（换解码器）"──────►  请求 IDR + 重置序号
 *   RR   "我收到 95%，抖动 3ms"     ────────►  算丢包率 → 调码率（关卡 8）
 *
 * ★ 关卡 7 只需做【响应方】—— 检测/请求由浏览器负责，这是 WebRTC 的
 *   分工（浏览器有完整的解码器反馈信息，设备没有）。
 *
 * ==================== ⚠️ RTCP 与 RTP 共用一个端口 ====================
 *
 *   关卡 6 的 SDP 里有 a=rtcp-mux（WebRTC 强制），所以 RTP 和 RTCP
 *   走【同一个 UDP 端口】，只能靠内容区分：
 *
 *   | 判据 | 包类型 |
 *   |---|---|
 *   | 第 0 字节低 2 位 != 2 | 非法（版本号必须是 2）|
 *   | 第 1 字节 ∈ [192, 223] | RTCP |
 *   | 其他 | RTP / SRTP |
 *
 *   原理（RFC 5761 §4）：RTP 的第 2 字节是 M(1位)+PT(7位)，
 *   PT 只有 7 位 → 最大 127；而 RTCP 的第 2 字节是完整 8 位 PT，
 *   已定义类型全在 192~223。
 *
 * ★ 实现见 srtp_session.h 的 srtp_is_rtcp_packet()（放在那边是因为
 *   它需要在 SRTCP 解密【之前】就用上，而那个判断与 SRTP 库同源）。
 *
 * ==================== ⚠️⚠️ RTCP 是加密的（SRTCP）====================
 *
 *   媒体走 SRTP，RTCP 就必须走 SRTCP（RFC 3711 §3.4）——
 *   **浏览器发来的 PLI/NACK 全是密文**。
 *
 *   不解密的后果极具迷惑性：
 *     · 收到的是一堆随机字节 → 解析出垃圾或直接失败
 *     · 表现为"浏览器一直在请求关键帧，但设备毫无反应"
 *     · 而 ICE/DTLS/SRTP 全绿，看不出哪里错
 *
 *   → 所以顺序必须是：收包 → 判断是 RTCP → **SRTCP 解密** → 本模块解析
 *
 * ==================== 复合包（Compound RTCP）====================
 *
 *   RFC 3550 要求每个 RTCP 包必须是【复合】形式：至少含 SR/RR，
 *   后面可跟 SDES 等。所以一个 UDP 数据报里可能有【多个】RTCP 子包：
 *
 *   [ RR ][ SDES ][ RTPFB(NACK) ]   ← 一次 datagram，三个子包
 *
 *   本模块按 length 字段逐个遍历，不是"只解析第一个"。
 *   ⚠️ 漏掉遍历的后果：NACK 恰好排在第二个 → 永远读不到 →
 *      "浏览器明明发了 NACK 但设备不重传"。
 *
 * ==================== 只解析要用的，不做完整实现 ====================
 *
 *   RFC 3550 定义的 RTCP 类型很多（SR/RR/SDES/BYE/APP/XR/...），
 *   我们只解析关卡 7 需要的四类：
 *     · RTPFB + FMT=1  → NACK
 *     · PSFB  + FMT=1  → PLI
 *     · PSFB  + FMT=4  → FIR
 *     · RR             → 丢包率/抖动（关卡 8 用）
 *   其他类型【跳过但不报错】—— 这是有意的：未知类型不该让解析失败，
 *   否则将来浏览器多发一种反馈就会把整条链路打断。
 */

#ifndef RTCP_PACKET_H_
#define RTCP_PACKET_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 常量 ============================ */

/** RTCP 包类型（RFC 3550 §12.1 / RFC 4585 §6.1）*/
#define RTCP_PT_SR              (200u)  /**< Sender Report */
#define RTCP_PT_RR              (201u)  /**< Receiver Report */
#define RTCP_PT_SDES            (202u)  /**< Source Description */
#define RTCP_PT_BYE             (203u)  /**< Goodbye */
#define RTCP_PT_APP             (204u)  /**< Application-defined */
#define RTCP_PT_RTPFB           (205u)  /**< Transport-layer FB（含 NACK）*/
#define RTCP_PT_PSFB            (206u)  /**< Payload-specific FB（含 PLI/FIR）*/
#define RTCP_PT_XR              (207u)  /**< Extended Report */

/** RTPFB 的 FMT（RFC 4585 §6.2 / RFC 5104 §4.3）*/
#define RTCP_FMT_RTPFB_NACK     (1u)    /**< Generic NACK */

/** PSFB 的 FMT（RFC 4585 §6.3 / RFC 5104 §4.3）*/
#define RTCP_FMT_PSFB_PLI       (1u)    /**< Picture Loss Indication */
#define RTCP_FMT_PSFB_SLI       (2u)    /**< Slice Loss Indication */
#define RTCP_FMT_PSFB_RPSI      (3u)    /**< Reference Picture Selection */
#define RTCP_FMT_PSFB_FIR       (4u)    /**< Full Intra Request */

/** 固定头部长度（V/P/RC + PT + length）*/
#define RTCP_HEADER_BYTES       (4u)

/** 反馈包（RTPFB/PSFB）的公共头部长度：
 *  4 字节 RTCP 头 + 4 字节 sender SSRC + 4 字节 media SSRC = 12 */
#define RTCP_FB_HEADER_BYTES    (12u)

/**
 * @brief 反馈包的【包体】最小长度（★ 不含 4 字节 RTCP 头）
 *
 * ⚠️⚠️ 这个宏存在的原因是一个实测踩到的 bug：
 *
 *   `rtcp_parse()` 在调用 handle_fb 时传的是【去掉 4 字节 RTCP 头之后】
 *   的包体。所以：
 *
 *     PLI 在线路上是 12 字节 → 包体只有 8 字节
 *     FB 包体最小 = sender SSRC(4) + media SSRC(4) = 8
 *
 *   而 RTCP_FB_HEADER_BYTES 是 12（含 RTCP 头）——
 *   如果拿 12 去判断包体长度，PLI（8 字节）会被误判为"太短"而丢弃，
 *   NACK（包体 12 字节）却恰好通过。
 *
 *   症状极具迷惑性：**PLI 永远收不到（浏览器请求关键帧没反应），
 *   而 NACK 却工作正常** —— 看起来像"PLI 逻辑没写对"，
 *   实际是长度检查用错了基准。
 *
 * → 结论：处理【包体】的函数必须用本宏，不能用 RTCP_FB_HEADER_BYTES。
 */
#define RTCP_FB_BODY_MIN_BYTES  (RTCP_FB_HEADER_BYTES - RTCP_HEADER_BYTES)

/** RR 最多能带多少个报告块（RC 只有 5 bit → 0~31）*/
#define RTCP_MAX_REPORT_BLOCKS  (31u)

/**
 * @brief 一个 NACK 块最多报告多少个丢失包
 * @note  PID(1 个) + BLP(16 bit) = 最多 17 个。
 *        BLP 的第 i 位为 1 表示 PID+i+1 也丢了。
 */
#define RTCP_MAX_NACK_SEQS      (17u)

/** RR 报告块的字节数（fraction lost 到 DLSR）*/
#define RTCP_RR_BLOCK_BYTES     (24u)

/** 单个 RTCP 包的解析上限（正常不会超过 MTU）*/
#define RTCP_PACKET_MAX_BYTES   (1500u)

/** 名称/文本字段的最大长度（SDES 的 CNAME 等）*/
#define RTCP_CNAME_MAX_BYTES    (256u)

/* ============================ 数据结构 ============================ */

/**
 * @brief 反馈包（RTPFB / PSFB）的公共头
 * @note  RFC 4585 §6.1：所有反馈包的前 12 字节布局相同。
 */
typedef struct
{
    uint32_t u32_sender_ssrc;   /**< 发这个反馈的一方（浏览器）的 SSRC */
    uint32_t u32_media_ssrc;    /**< 被反馈的媒体源 SSRC。
                                 *   ★ 对单向视频：这应该是【我们的】SSRC。
                                 *     不匹配 → 说明反馈不是给我们的，应忽略。*/
} rtcp_fb_header_t;

/**
 * @brief NACK 的一个 FCI 块（RFC 4585 §6.2.1）
 *
 * ```text
 *  0                   1                   2                   3
 *  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |            PID (Packet ID)    |             BLP               |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * ```
 *
 * ★ BLP 是位图，"后续哪些也丢了"，不是"哪些收到了"。
 *
 *   ⚠️⚠️ 位序极易搞反（RFC 4585 §6.2.1 原文）：
 *     "Denoting the BLP's **least significant bit as bit 1**, and its
 *      most significant bit as bit 16, then bit i ... is set to 1 if
 *      the receiver has not received RTP packet number (PID+i)"
 *
 *     即：**最低位（bit 0）= PID+1**，最高位（bit 15）= PID+16。
 *
 *   | BLP 值（读出的 16 位数）| 含义 |
 *   |---|---|
 *   | `0x8000`（最高位置位）| 只有 PID+16 丢 |
 *   | `0x0001`（最低位置位）| 只有 PID+1 丢 |
 *   | `0x0003` | PID+1 和 PID+2 丢 |
 *
 *   ★ 与该字段在线路上是【大端】的（高字节先传），
 *     所以读出来要 ntohs 一次再按位展开。
 */
typedef struct
{
    uint16_t u16_pid;       /**< 丢失的第一个包序号 */
    uint16_t u16_blp;       /**< 后续丢失包的位图（★ 已转成主机字节序）*/
} rtcp_nack_block_t;

/**
 * @brief FIR 的 FCI 块（RFC 5104 §4.3.1.1）
 *
 * ```text
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |                              SSRC                             |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * | Seq nr.       |    Reserved                                   |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * ```
 */
typedef struct
{
    uint32_t u32_ssrc;      /**< 要请求关键帧的媒体源（0 = 全部）*/
    uint8_t  u8_seq_nr;     /**< 命令序号，每次 +1（用于去重）*/
} rtcp_fir_block_t;

/**
 * @brief RR 的一个报告块（RFC 3550 §6.4.1）
 *
 * ★ 解析它就能拿到"浏览器侧看到的丢包率" —— 这正是关卡 8（拥塞控制）
 *   反馈回路的基础。
 */
typedef struct
{
    uint32_t u32_ssrc;              /**< 被报告的媒体源（我们的 SSRC）*/
    uint8_t  u8_fraction_lost;      /**< 自上个 RR 以来的丢包率（0~255，= 百分比 × 2.56）*/
    uint32_t u32_cum_lost;          /**< 累计丢包数（24 bit，有符号语义）*/
    uint32_t u32_ext_highest_seq;   /**< 收到的最大序号（含 ROC 回绕）*/
    uint32_t u32_jitter;            /**< 到达间隔抖动（RTP 时间戳单位）*/
    uint32_t u32_lsr;               /**< 最后一个 SR 的 NTP 中间 32 位 */
    uint32_t u32_dlsr;              /**< 距那个 SR 的延迟（1/65536 秒）*/
} rtcp_rr_block_t;

/* ============================ 访问器（回调）============================ */

/**
 * @brief 解析结果的回调集合
 *
 * @note  ★ 用回调而不是"解析成一个大结构体"的理由：
 *          · 复合包里各类型数量不定，预分配数组会浪费
 *          · 调用方（webrtc_session）需要【立刻】响应（重传/请求 IDR），
 *            攒起来再处理反而多一层
 */
typedef struct
{
    /** NACK：请求重传 u16_pid 及其后 BLP 位图标记的包 */
    void (*fn_on_nack)(void *p_user, const rtcp_fb_header_t *pst_hdr,
                       const rtcp_nack_block_t *pst_block);

    /** PLI：请求立刻产生一个 IDR */
    void (*fn_on_pli)(void *p_user, const rtcp_fb_header_t *pst_hdr);

    /** FIR：同 PLI，但语义更强（换解码器/重来）*/
    void (*fn_on_fir)(void *p_user, const rtcp_fb_header_t *pst_hdr,
                      const rtcp_fir_block_t *pst_block);

    /** RR：收到接收端报告（丢包率/抖动）*/
    void (*fn_on_rr)(void *p_user, uint32_t u32_sender_ssrc,
                     const rtcp_rr_block_t *pst_block, uint32_t u32_count);

    void *p_user;               /**< 透传给上面所有回调 */
} rtcp_visitor_t;

/* ============================ 解析统计 ============================ */

typedef struct
{
    uint32_t u32_packets;       /**< 遍历到的 RTCP 子包总数 */
    uint32_t u32_nack_blocks;   /**< NACK FCI 块数（不是包数）*/
    uint32_t u32_pli;           /**< PLI 个数 */
    uint32_t u32_fir;           /**< FIR 个数 */
    uint32_t u32_rr;            /**< RR 个数 */
    uint32_t u32_rr_blocks;     /**< RR 报告块总数 */
    uint32_t u32_unknown;       /**< 类型未知被跳过的子包数 */
    uint32_t u32_bad;           /**< 格式非法被跳过的子包数 */
} rtcp_parse_stats_t;

/* ============================ 解析 ============================ */

/**
 * @brief   解析一个（可能是复合的）RTCP 数据报，按类型回调
 *
 * @param   pu8_data    明文 RTCP 数据（★ 必须已 SRTCP 解密）
 * @param   u32_len     数据长度
 * @param   pst_visitor 回调集合，可为 NULL（则只做统计不回调）
 * @param   pst_stats   统计输出，可为 NULL
 *
 * @return  0: 解析完成（可能含跳过项）; -1: 参数错误（NULL / 太短）
 *
 * @note    ★ 【容错优先】的设计：
 *            · 未知包类型 → 跳过，继续解析下一个
 *            · 单个子包格式非法 → 记录 u32_bad，继续
 *            · 只有整个缓冲区无法容纳一个最小头时才返回 -1
 *
 *          为什么这么设计：浏览器可能发我们没实现的反馈类型
 *          （REMB/XR/TWCC...）。若因"遇到不认识的类型"就整体失败，
 *          会导致【一条不该断的链路断掉】—— 而这类问题在真机上
 *          极难定位（表现为"有时能连有时不能"）。
 *
 *          ⚠️ 回调里【不要】做阻塞操作（解析运行在收包线程）。
 */
int32_t rtcp_parse(const uint8_t *pu8_data, uint32_t u32_len,
                   const rtcp_visitor_t *pst_visitor,
                   rtcp_parse_stats_t *pst_stats);

/**
 * @brief   把一个 NACK 块展开成具体的丢失序号列表
 *
 * @param   pst_block    NACK 块
 * @param   pu16_out     输出数组（容量至少 RTCP_MAX_NACK_SEQS）
 * @param   u32_cap      数组容量
 *
 * @return  写入的序号个数（1 ~ 17）
 *
 * @note    ★ 这是纯逻辑函数，单独可测。
 *
 *          BLP 的位序容易搞反（RFC 的位图是从最高位开始计），
 *          所以单独把这步拆出来做单测。
 *
 *          例：PID=100, BLP=0b1000_0000_0000_0000
 *              → {100, 101}（bit0 对应 PID+1）
 */
uint32_t rtcp_nack_expand(const rtcp_nack_block_t *pst_block,
                          uint16_t *pu16_out, uint32_t u32_cap);

/* ============================ 构造 ============================ */

/**
 * @brief   构造一个 PLI 包（12 字节，无 FCI）
 *
 * @param   pu8_out          输出缓冲（至少 RTCP_HEADER_BYTES + 8 字节）
 * @param   u32_cap          缓冲容量
 * @param   pu32_len         出参：写入的字节数（= 12）
 * @param   u32_sender_ssrc  我们（发送方）的 SSRC
 * @param   u32_media_ssrc   要请求关键帧的媒体源 SSRC
 *
 * @return  0: 成功; -1: 参数错误 / 容量不足
 *
 * @note    ★ 关卡 7 也【可能】需要发 PLI（当我们检测到需要关键帧时），
 *          但第一版不需要 —— 浏览器负责请求，我们负责响应。
 *          保留此函数是为了关卡 9（双向）与将来"设备主动请求关键帧"。
 */
int32_t rtcp_build_pli(uint8_t *pu8_out, uint32_t u32_cap, uint32_t *pu32_len,
                       uint32_t u32_sender_ssrc, uint32_t u32_media_ssrc);

/**
 * @brief   构造一个 RR 包（含报告块）
 *
 * @param   pu8_out          输出缓冲（容量需 8 + 24×u32_block_count）
 * @param   u32_cap          缓冲容量
 * @param   pu32_len         出参：写入字节数
 * @param   u32_sender_ssrc  我们（发送方）的 SSRC
 * @param   past_blocks      报告块数组，可为 NULL（则 u32_block_count 必须为 0）
 * @param   u32_block_count  报告块个数（0 ~ 31）
 *
 * @return  0: 成功; -1: 参数错误 / 容量不足
 *
 * @note    ★ 关卡 7 用不上（我们只发不收媒体），但关卡 8（拥塞控制）
 *          需要靠 RR 让浏览器知道我们的接收质量，关卡 9（双向音频）
 *          更是必需。接口先备好，避免以后返工 —— 与关卡 1 的
 *          srtp_session_unprotect 同样的理由。
 */
int32_t rtcp_build_rr(uint8_t *pu8_out, uint32_t u32_cap, uint32_t *pu32_len,
                      uint32_t u32_sender_ssrc,
                      const rtcp_rr_block_t *past_blocks,
                      uint32_t u32_block_count);

/** 把解析统计打成一行可读文本（日志用）*/
void rtcp_stats_dump(const rtcp_parse_stats_t *pst_stats);

#ifdef __cplusplus
}
#endif

#endif /* RTCP_PACKET_H_ */
