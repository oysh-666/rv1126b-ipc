/**
 * @file    twcc_feedback.h
 * @brief   TWCC 反馈解析 —— 关卡 9 拥塞控制的输入
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== ⚠️⚠️ 先纠正一个容易搞错的事实 ====================
 *
 *   网上说"TWCC 的规范是 RFC 8888"—— **但那不是 Chrome 用的格式**！
 *
 *   | 规范 | FMT | 格式 |
 *   |---|---|---|
 *   | **RFC 8888**（2021 正式版）| **11** | 每包 16 位字段，头部布局不同 |
 *   | **draft-holmer-rmcat-transport-wide-cc-extensions-01**（2015）| **15** | ★ 包状态用 chunk 编码 |
 *
 *   **Chrome / Firefox / pion 至今用的都是 draft 版（FMT=15）**。
 *   本模块实现的是 **draft 版**（与浏览器对齐）。
 *
 *   ⚠️ 按 RFC 8888 实现会完全收不到正确的反馈 ——
 *      因为 FMT 就不匹配（我们会把它当"未知反馈"丢掉）。
 *      这是个真实的坑：**文档说 RFC，实现却跟 draft**。
 *
 *   权威参考：`~/go/pkg/mod/github.com/pion/rtcp@v1.2.14/transport_layer_cc.go`
 *
 * ==================== TWCC 在拥塞控制里的位置 ====================
 *
 *   发送方（我们）                          接收方（浏览器）
 *   ─────────────────────────────────────────────────────────────
 *   每个包打上递增 twcc 序号 ──────────────►
 *   （RTP 头扩展，见 rtp_h264.h）            记录每个序号的到达时刻
 *                                             ↓
 *                          ◄──────────────── 发 TWCC 反馈
 *   用反馈算【延迟梯度】                      （哪些序号到了、间隔多久）
 *      ↓
 *   判断是否拥塞 → 调码率
 *
 * ★★ **为什么需要它（GCC 的核心洞察）**：
 *
 *   传统拥塞控制靠【丢包】感知拥塞 —— 但那时路由器队列已经满了，
 *   降速太晚（先丢几十个包才反应过来）。
 *
 *   GCC 靠【延迟梯度】—— 队列刚开始堆积时，包与包的到达间隔
 *   就会变长（还没丢包）。这时就能提前降速，避免丢包。
 *
 *   而"到达间隔"这个信息【只有接收方知道】——
 *   所以必须有 TWCC 这样的反馈机制把它传回来。
 *
 * ==================== TWCC 反馈包的格式 ====================
 *
 *   RTCP PT=205 (RTPFB), FMT=15
 *
 * ```text
 *   0                   1                   2                   3
 *   0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
 *  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  |V=2|P|  FMT=15 |      PT=205   |          length               |
 *  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  |                     SSRC of packet sender                     |
 *  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  |                      SSRC of media source                     |
 *  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  |      base sequence number     |      packet status count      |
 *  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  |                 reference time                | fb pkt. count |
 *  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  |          packet chunk         |         packet chunk           |
 *  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  :                              ...                              :
 *  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  |         recv delta              |         recv delta           |
 *  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * ```
 *
 * ★ **reference time 的单位是 64ms 的倍数**（24 位）——
 *   加上 recv delta 得到绝对到达时刻。这是为了省字节（24 位表示
 *   ~13 天范围，精度 64ms 足够作为基准）。
 *
 * ★ **recv delta** 有两种宽度：
 *     · 1 字节：无符号，单位 250µs（0~63.75ms）—— 小间隔用
 *     · 2 字节：有符号，单位 250µs（-8192~8191）—— 大间隔或乱序用
 *   是否需要 2 字节由 chunk 里的 status 决定（见下）。
 *
 * ★★ **packet chunk 的编码是本协议最绕的地方**：
 *
 *   有四种 chunk（由 chunk 头 2 位区分）：
 *
 *   | 类型 | 名称 | 能表示几个包 | 说明 |
 *   |---|---|---|---|
 *   | 0 | Run Length | **1** 个 status 重复 1~14 次 | 连续相同状态时最省 |
 *   | 1 | Status Vector | **最多 7** 个（每包 2 位）| 状态多样时用 |
 *   | 2 | (保留) | — | 收到即视为协议错误 |
 *   | 3 | (保留) | — | 同上 |
 *
 *   ⚠️ Run Length 的"长度"在 chunk 的第二字节（低 5 位 + 1）。
 *      类型 0 只需要 1 个字节（长度隐含在两个 status 符号里）——
 *      但为了 4 字节对齐，可能会有一个"空 chunk"（第 2 字节为 0）。
 *
 *   ⚠️⚠️ **最容易搞错的是"哪些 status 需要 recv delta"**：
 *      · 只有 "small delta"(1) 和 "large delta"(2) 消费 delta
 *      · "not received"(0) 和 "reserved"(3) 【不消费】
 *      搞错的后果：delta 指针错位 → 后面所有包的到达时刻全错
 *      → 延迟梯度全错 → 拥塞控制做出完全错误的决策。
 */

#ifndef TWCC_FEEDBACK_H_
#define TWCC_FEEDBACK_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 常量 ============================ */

/** TWCC 反馈包的 RTCP 类型 */
#define TWCC_RTCP_PT        (205u)  /**< RTPFB */
#define TWCC_RTCP_FMT       (15u)   /**< transport-cc */

/** TWCC 固定头部长度（4 RTCP 头 + 4 sender SSRC + 4 media SSRC +
 *  2 base seq + 2 status count + 3 ref time + 1 fb count）= 20 */
#define TWCC_HEADER_BYTES   (20u)

/** recv delta 的时间单位（微秒）—— RFC 8888 §3.2.2 */
#define TWCC_DELTA_UNIT_US  (250u)

/** 1 字节 delta 的最大值（无符号，0~255 → 0~63.75ms）*/
#define TWCC_DELTA1_MAX     (255u)

/** 2 字节 delta 的范围（有符号，-32768~32767）*/
#define TWCC_DELTA2_MIN     (-32768)
#define TWCC_DELTA2_MAX     (32767)

/** 一次反馈里最多解析多少个包状态。
 *  ★ 一个反馈包通常含几十~几百个包；取 512 够覆盖
 *     （按 4Mbps/1400B ≈ 357 包/秒，反馈间隔 100ms → 约 36 个包）。
 *  ⚠️ 而且我们不能无限制展开 —— 恶意/损坏的包可能声称几万个包，
 *     展开会耗 CPU + 内存。超过上限就截断。*/
#define TWCC_MAX_PACKETS    (512u)

/* ============================ 包状态 ============================ */

/** 包状态符号（RFC 8888 §3.1.4.1 的 2 位符号）*/
typedef enum
{
    TWCC_STATUS_NOT_RECEIVED = 0,   /**< 没收到 */
    TWCC_STATUS_SMALL_DELTA  = 1,   /**< 收到，delta 用 1 字节表示 */
    TWCC_STATUS_LARGE_DELTA  = 2,   /**< 收到，delta 用 2 字节表示 */
    TWCC_STATUS_RESERVED     = 3    /**< 保留（★ 不消费 delta）*/

} twcc_status_t;

/**
 * @brief 一个包的状态
 *
 * @note ★ 用【绝对到达时刻】而不是 delta ——
 *          调用方（延迟梯度计算）需要的是时刻，
 *          让它在解析时算好，调用方少一层出错机会。
 */
typedef struct
{
    uint16_t u16_seq;           /**< twcc 序号（从 base sequence number 递增）*/
    uint8_t  u8_status;         /**< twcc_status_t */
    int32_t  b_received;        /**< 1 = 收到 */
    int64_t  s64_arrival_us;    /**< 到达时刻（微秒，相对 reference time）*/
} twcc_packet_status_t;

/**
 * @brief 解析结果
 *
 * @note ★ 只暴露必要字段，不暴露内部 chunk 遍历细节
 */
typedef struct
{
    uint32_t u32_sender_ssrc;   /**< 反馈发送方（浏览器）*/
    uint32_t u32_media_ssrc;    /**< 被反馈的媒体源（应 = 我们的 SSRC）*/

    uint16_t u16_base_seq;      /**< 第一个包状态对应的 twcc 序号 */
    uint16_t u16_status_count;  /**< 反馈里声称的包数 */
    uint32_t u32_fb_count;      /**< 反馈包计数（检测丢反馈用）*/

    /** ★ reference time（微秒）。
     *  线路上的值是 64ms 的倍数，这里已乘回微秒。*/
    int64_t  s64_reference_us;

    /** 展开后的包状态数组（最多 TWCC_MAX_PACKETS 个）*/
    twcc_packet_status_t ast_packets[TWCC_MAX_PACKETS];
    uint32_t             u32_packet_count;  /**< 实际展开的个数 */

    /* ---- 统计（排障用）---- */
    uint32_t u32_recv_count;    /**< 其中"收到"的个数 */
    uint32_t u32_lost_count;    /**< 其中"没收到"的个数 */
    uint32_t u32_truncated;     /**< 1 = 因为超过上限被截断 */

} twcc_feedback_t;

/* ============================ 解析 ============================ */

/**
 * @brief   解析一个 TWCC 反馈包（★ 必须是【已 SRTCP 解密】的明文）
 *
 * @param   pu8_data  RTCP 包数据
 * @param   u32_len   长度
 * @param   pst_out   输出（会被完整填充，包括 ast_packets）
 *
 * @return  0:  成功
 *         -1:  参数错误 / 不是 TWCC 包 / 格式非法
 *
 * @note    ★★ 调用前提：已 SRTCP 解密。
 *            浏览器发来的 TWCC 是加密的，直接解析密文会得到垃圾。
 *
 *          【容错策略】
 *            格式错误时返回 -1（调用方忽略该反馈即可）。
 *            但**部分可解析**时返回 0 并给出已解析的部分 ——
 *            因为一个反馈包里的 chunk 很多，前面几个坏了
 *            不代表后面的都没用。
 *
 *          ⚠️ 回调里不要做阻塞操作 —— 它在收包线程执行。
 */
int32_t twcc_feedback_parse(const uint8_t *pu8_data, uint32_t u32_len,
                            twcc_feedback_t *pst_out);

/**
 * @brief   把解析结果转成"到达时刻序列"给延迟梯度用
 *
 * @param   pst_fb        解析结果
 * @param   ps64_times    输出：到达时刻数组（微秒）
 * @param   pu16_seqs     输出：对应的 twcc 序号
 * @param   u32_cap       数组容量
 *
 * @return  写入的个数（只含【收到】的包，按序号升序）
 *
 * @note    ★ 为什么单独一层：延迟梯度的输入必须是"连续收到的包"，
 *          丢包会让时间差出现跳变（那是丢包，不是排队延迟）。
 *          所以这里只输出收到的包 —— 但保留序号，让上层能
 *          检测"序号不连续"（中间有丢包，该重置梯度计算）。
 */
uint32_t twcc_feedback_collect_arrivals(const twcc_feedback_t *pst_fb,
                                        int64_t *ps64_times,
                                        uint16_t *pu16_seqs,
                                        uint32_t u32_cap);

/** 把解析统计打成一行文本（日志用）*/
void twcc_feedback_dump(const twcc_feedback_t *pst_fb);

#ifdef __cplusplus
}
#endif

#endif /* TWCC_FEEDBACK_H_ */
