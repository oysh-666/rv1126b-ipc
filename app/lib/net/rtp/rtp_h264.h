/**
 * @file    rtp_h264.h
 * @brief   H.264/H.265 的 RTP 打包（RFC 6184 / RFC 7798）
 * @author  oysh
 * @date    2026-09-16
 *
 * 输入 Annex-B 码流（带 00 00 01 起始码），输出 RTP 包。
 * 不含网络发送 —— 只负责"怎么切、怎么装"，由调用方决定发到哪。
 * 这样本模块是纯函数，可以在宿主机上完整单元测试。
 *
 * 分包规则：
 *   单包    payload <= max_payload           整个 NAL 一个包
 *   FU-A    大于 max_payload 的 H.264 NAL   按 max_payload 切片
 *   FU      大于 max_payload 的 H.265 NAL   同上
 *
 * ★ max_payload 默认 1400 字节：RTP(12) + FU 头(2) + 载荷 < 1500(以太网 MTU)，
 *   留出富余避免 IP 分片。
 *
 * ★ marker 位只在"一帧的最后一个包"置 1。这是解码器判断帧边界的依据。
 *   注意是【最后一个 NAL 的最后一个分片】，不是"最后一个 NAL 的第一个分片"。
 */

#ifndef RTP_H264_H_
#define RTP_H264_H_

#include <stddef.h>
#include <stdint.h>

/* ★ 关卡 10：线程安全的 twcc 序号分配器（音视频共用序号空间）*/
#include "lib/net/rtp/rtp_twcc_counter.h"
#ifdef __cplusplus
extern "C"
{
#endif

/** RTP 头的固定长度 */
#define RTP_HEADER_BYTES        (12u)

/** RTP 时间戳时钟频率（RFC 3550 §4.2：视频惯用 90kHz）*/
#define RTP_CLOCK_HZ            (90000u)

/** 默认帧率（合成时间戳的步长依据）*/
#define RTP_DEFAULT_FPS         (30u)

/** 默认单包最大载荷（RTP 头之外的字节数）*/
#define RTP_DEFAULT_MAX_PAYLOAD (1400u)

/** 默认 payload type。
 *  ★ 96 是动态载荷类型的起点，H.264/H.265 的惯例约定。
 *  ⚠️ 但 WebRTC 里 PT 由 SDP 决定 —— 实测 Chrome 的 offer 用 **108**。
 *     所以 WebRTC 路径必须调 rtp_packetizer_set_payload_type() 覆盖它。
 *     RTSP 路径不用改（默认 96，零回归）。*/
#define RTP_DEFAULT_PAYLOAD_TYPE    (96u)

/* ------------------------------------------------------------------
 * ★★ 关卡 9：RTP 头扩展在线路上占的字节数
 *
 * ⚠️⚠️ 这个值必须在 `RTP_MAX_PACKET_BYTES` **之前**定义 ——
 *     因为缓冲区大小要把它算进去（上板踩过的坑，详见下面那段注释）。
 *
 * 推导（one-byte 形式 + 一个 twcc 元素）：
 *     4 字节 = 扩展头（0xBEDE 魔数 2 字节 + 长度字段 2 字节）
 *     4 字节 = 元素头 1 字节 + 2 字节序号 + **1 字节填充**
 *              ★ 填充是 RFC 8285 要求的：扩展区要补齐到 4 字节边界，
 *                而 1(元素头) + 2(序号) = 3 字节 → 补 1 字节。
 *   ---------------------------------------------------------------
 *     8 字节 总计（一个 twcc 扩展的固定开销）
 * ------------------------------------------------------------------ */
#define RTP_EXT_TOTAL_BYTES     (8u)

/** libsrtp 的最坏尾部预留量（`SRTP_MAX_TRAILER_BYTES` = 144）。
 *
 *  ★ 为什么是 144 而不是实际的 10：
 *    AES-CM 的认证标签只有 10 字节，但 libsrtp 内部用
 *    `SRTP_MAX_TRAILER_BYTES`（144）做**容量检查** ——
 *    它要同时兼容 AES-GCM（16 字节标签）、
 *    MKI（最多 128 字节）等更长的尾部。
 *
 *  ⚠️ 所以我们的缓冲区必须按 144 留，否则 libsrtp 会**拒绝**加密
 *     （它宁可失败也不越界写 —— 这个设计本身是对的）。
 *
 *  ★ 定义在这里是为了让下面的编译期断言能引用它；
 *    与 `lib/net/srtp/srtp_session.h` 里的定义保持一致。
 *
 *  ⚠️ 2026-10-09：`lib/net/srtp/` 已随手写 WebRTC 栈一起归档到
 *     app/archive/handwritten-webrtc/。本文件【不依赖】它（无 include），
 *     只是这个 144 的取值当年与它对齐过 —— 保留注释作为出处记录。
 *     ★ 这个预留量在接 GStreamer webrtcbin 后【依然需要】：
 *       SRTP 加密由 GStreamer 侧做，但 RTP 缓冲区仍要能装下尾部。*/
#define RTP_SRTP_MAX_TRAILER_BYTES  (144u)

/** 单个 RTP 包最大总长（含 RTP 头）*/
//#define RTP_MAX_PACKET_BYTES    (RTP_HEADER_BYTES + RTP_DEFAULT_MAX_PAYLOAD)
/* 改成（预留 libsrtp 要求的 144 字节尾部）*/
#define RTP_MAX_PACKET_BYTES    (RTP_HEADER_BYTES + RTP_EXT_TOTAL_BYTES + \
                                 RTP_DEFAULT_MAX_PAYLOAD + 144u)   /* 1564 */

/* ================================================================
 * ★★ 关卡 9 上板踩的坑：twcc 扩展把缓冲区撑爆了
 *
 *   ⚠️⚠️ 这个坑**只在真实上板后才暴露**，单测完全测不到
 *      （单测用的是小包，不打满载荷）。
 *
 * 【症状】
 *   板子日志里 `打包失败` 与 `SRTP 加密失败（-1）` 各刷了 5978 次
 *   —— **几乎每一帧都失败**。表现：
 *     · 帧率掉到 4fps（应 30fps）
 *     · 码率只有 33 kbps（应 4096 kbps）
 *     · 但 `twcc_feedback` 在涨（少数包确实发出去了）
 *     → "反馈通了"掩盖了"大部分帧根本没发出去"
 *
 * 【根因】
 *   `RTP_MAX_PACKET_BYTES` 的容量算术是：
 *        12(RTP头) + 1400(载荷) + 144(SRTP尾) = 1556
 *
 *   SRTP 的容量检查（`srtp_session.c`）：
 *        if (*len + 144(SRTP_MAX_TRAILER_BYTES) > capacity) return -1;
 *
 *   | | 满载荷包长 | +144 后 | 对比 1556 |
 *   |---|---|---|---|
 *   | 关卡 9 之前 | 12+1400 = **1412** | 1556 | 恰好**相等** ✓ |
 *   | 关卡 9 之后 | 12+8+1400 = **1420** | 1564 | **超出 8** ✗ |
 *
 *   ★ 那 8 字节正是 twcc 扩展：
 *       4 字节扩展头（0xBEDE + 长度）
 *     + 4 字节元素（元素头 + 2 字节序号 + 1 字节填充）
 *
 *   ⚠️ 关卡 9 之前**恰好卡在边界上**（1556 == 1556）——
 *     所以这是个"零余量"的设计，任何新增头部字段都会越界。
 *     **教训：缓冲区大小的推导必须显式列出所有可变字段，
 *       并留出余量，而不是精打细算到刚好相等。**
 *
 * 【为什么影响这么大】
 *   1080p 的 IDR 帧约 155 KB → 约 111 个分片，
 *   其中 **110 个是满载荷分片** → 全部被拒 →
 *   `rtp_packetize_frame` 返回 <0 → **整帧丢弃**。
 *   ★ 也就是说：我们丢掉的是**几乎整个画面**，
 *     而保住的只有每帧最后那个不满载荷的小分片。
 *
 * 【修法】
 *   把扩展开销**显式**加进 `RTP_MAX_PACKET_BYTES`：
 *       12 + 8(扩展) + 1400 + 144 = 1564
 *
 *   ★ 注意 `RTP_DEFAULT_MAX_PAYLOAD`（1400）**不变** ——
 *     它描述的是"载荷"上限，不是包长上限。
 *     载荷仍然最多 1400 字节，只是包的总长上限变大了。
 *     这样线路上单个 UDP 包仍是 1564 字节（< 以太网 MTU 1500 的
 *     IP 分片阈值？不是 —— 1564 > 1500，见下面的说明）。
 *
 * ⚠️ **关于 MTU（一个需要单独说明的点）**：
 *   1564 字节的 UDP 包在以太网（MTU 1500）上会**触发 IP 分片**。
 *   但这是**关卡 9 之前就存在**的情况（原来上限 1556 也 > 1500），
 *   因为 1400 的载荷 + 12 头 + 144 SRTP 尾已经超了。
 *
 *   ★ 那 144 字节的"SRTP 尾"是**预留量**，实际只追加 10 字节
 *     （AES-CM 的认证标签）。所以正常包长是：
 *       12 + 8 + 1400 + 10 = 1430 字节 < 1500 ✓ 不触发分片
 *
 *   ⚠️ 所以 `RTP_MAX_PACKET_BYTES` 是"**最坏情况的缓冲区大小**"
 *      （含保守的 144 预留），不是"实际线路上会有 1564 字节的包"。
 *     实际包长由 `RTP_DEFAULT_MAX_PAYLOAD` 决定 → 安全。
 * ================================================================ */

/* ================================================================
 * ★★ 关卡 9：RTP 头扩展（RFC 8285）
 *
 * 【为什么需要】
 *   拥塞控制（GCC）的核心是"测量每个包的排队延迟"。
 *   接收方要算延迟，就必须知道【每个包的发送时刻】——
 *   这个信息靠 transport-cc 头扩展携带（见 TWCC 部分）。
 *
 * 【头扩展的线路格式（RFC 8285 §4.2 的 one-byte 形式）】
 *
 *   RTP 头（12 字节，X=1 表示有扩展）
 *     ↓
 *   +0: 0xBEDE          ← 魔数（0xBEDE = one-byte 形式）
 *   +2: 长度（以 4 字节为单位，不含这 4 字节）
 *   +4: 第一个扩展元素（每个元素 1 字节头 + N 字节数据）
 *
 *   元素头（1 字节）：
 *     bit 7-4 = ID（1~14，★ 0 和 15 是保留值）
 *     bit 3-0 = 数据长度 - 1（所以数据 1~16 字节）
 *
 *   ⚠️ ID=0 表示"填充"（必须跳过）；ID=15 是保留（出现即表示格式异常）。
 *
 * 【为什么用 one-byte 而不是 two-byte 形式】
 *   two-byte（0x100X 魔数）支持 ID 到 255、数据到 255 字节。
 *   但 transport-cc 只需要 ID + 2 字节序号，one-byte 足够，
 *   且省一个字节 —— WebRTC 生态默认用 one-byte。
 * ================================================================ */

/** 头扩展的魔数（RFC 8285 §4.2 one-byte 形式）*/
#define RTP_EXT_MAGIC_0         (0xBEu)
#define RTP_EXT_MAGIC_1         (0xDEu)

/** 头扩展头部的总长度（魔数 2 + 长度 2）*/
#define RTP_EXT_HEADER_BYTES    (4u)

/** 单个扩展元素的最大数据字节数（one-byte 形式）*/
#define RTP_EXT_MAX_DATA        (16u)

/** ★ 无效的 twcc 序号（表示"本次没有可用序号"）。
 *
 *  ⚠️ 为什么用 0xFFFF 而不是 0：
 *     0 是**合法**的 twcc 序号（16 位空间从 0 开始），
 *     用 0 当"无效"会让第一次分配的包被误判为"没序号"。
 *     0xFFFF 也是合法序号 —— 所以严格说这不是完美的哨兵值，
 *     但它在实践中是可达的最后一个值，而且我们只在
 *     "扩展未启用"时才返回它（那时序号本来就无意义）。
 *     ★ 更好的做法是返回 int + 布尔，但为保持 API 简洁沿用此约定
 *       （与 rtp_opus.h 的 RTP_OPUS_TWCC_SEQ_NONE 一致）。*/
#define RTP_EXT_TWCC_SEQ_NONE   (0xFFFFu)

/** transport-cc 扩展的数据长度（2 字节的序号）*/
#define RTP_EXT_TWCC_BYTES      (2u)

/** transport-cc 扩展的默认 ID。
 *  ★ 注意：真实 ID 由 SDP 的 a=extmap 协商（实测 Chrome offer 用 **5**）。
 *    这里只是默认值，WebRTC 路径必须用 rtp_packetizer_set_twcc_ext_id()
 *    覆盖成 offer 里的值。填错 → 浏览器读不到发送时刻 → 无法算延迟
 *    → 拥塞控制退化为"只靠丢包"（慢且容易过量）。*/
#define RTP_EXT_TWCC_DEFAULT_ID (5u)

/** 无效的扩展 ID（表示不启用该扩展）*/
#define RTP_EXT_ID_NONE         (0u)

/* ================================================================
 * ★★★ 编译期断言：缓冲区必须装得下"最坏情况的包"
 *
 * ⚠️⚠️ 为什么必须有这个断言（关卡 9 上板踩的坑）：
 *
 *   这个坑**只在真实上板后才暴露**，单测完全测不到 ——
 *   因为单测用的包很小，从来不打满载荷。
 *
 *   症状：板子日志 `打包失败` + `SRTP 加密失败(-1)` 各刷 5978 次，
 *         帧率掉到 4fps、码率 33kbps，而 `twcc_feedback` 还在涨
 *         （少数小包发出去了）→ **"反馈通了"掩盖了"整帧被丢"**。
 *
 *   根因：`RTP_MAX_PACKET_BYTES` 的算术**恰好卡在边界**上
 *         （12+1400+144 = 1556 == 1556 的容量检查），
 *         加了 8 字节扩展开销后就超出 → 每个满载荷分片都被拒。
 *
 *   ★ 所以这里用**编译期断言**把不变式钉死：
 *     以后任何人再加头部字段（或改这些常量）而忘了同步
 *     更新 `RTP_MAX_PACKET_BYTES`，**编译直接失败** ——
 *     而不是等到上板才发现"画面卡了但不知道为什么"。
 *
 *   不变式：
 *       RTP_MAX_PACKET_BYTES >=
 *           12(RTP头) + 8(扩展) + 1400(最大载荷) + 144(SRTP最坏尾部)
 *
 *   ⚠️ 144 而不是 10：libsrtp 的 `SRTP_MAX_TRAILER_BYTES` 是保守预留
 *      （实际 AES-CM 只追加 10 字节认证标签，但库的容量检查用 144）。
 * ================================================================ */
#if (RTP_MAX_PACKET_BYTES <                                                \
     (RTP_HEADER_BYTES + RTP_EXT_TOTAL_BYTES + RTP_DEFAULT_MAX_PAYLOAD +   \
      RTP_SRTP_MAX_TRAILER_BYTES))
#error "RTP_MAX_PACKET_BYTES 装不下最坏情况的包 —— SRTP 会拒绝加密满载荷分片，\
导致整帧被丢弃（上板表现为帧率骤降 + 码率极低，但 TWCC 反馈仍正常）"
#endif

/**
 * @brief   RTP 打包器状态
 * @note    ★ 每个客户端一个实例：seq 与 timestamp 是每个会话独立的。
 *          多客户端共用会使 seq 跳变，客户端判定丢包。
 */
typedef struct
{
    uint32_t ssrc;              /**< 同步源标识，会话内不变 */
    uint16_t sequence;          /**< 下一个 RTP 序列号，每包 +1 */
    uint32_t timestamp;         /**< 当前 RTP 时间戳（90kHz）*/
    int32_t  is_h265;           /**< 0 = H.264, 1 = H.265 */
    uint32_t max_payload;       /**< 单包最大载荷 */
    uint8_t  u8_payload_type;   /**< ★ RTP 载荷类型。RTSP 用默认 96；
                                 *   WebRTC 必须用 SDP offer 里的值（实测 Chrome=108）。
                                 *   填错 → 浏览器把包当成未知编码丢弃 → 黑屏。*/
    uint64_t last_pts_us;       /**< 上一次传入的时间戳（set_timestamp 用）*/
    uint32_t random_seed;       /**< ssrc 生成用，避免每客户端相同 */

    /* ---- 合成时钟（★ 回退方案，正常路径不用）----
     * ★ RTSP 实时流用 set_timestamp（采集 PTS 相对首帧的累计值），
     *   不用这个 —— 原因见 rtp_packetizer_advance_timestamp 的说明。
     * ★ 仅当帧源【拿不到 PTS】时才退回合成时钟。*/
    uint32_t fps;               /**< 帧率，合成时钟的步长依据 = 90000/fps */
    uint64_t frame_count;       /**< 合成时钟已推进的帧数（仅 advance 用）*/

    /* ---- ★ 关卡 9：头扩展 ---- */
    uint8_t  u8_twcc_ext_id;    /**< transport-cc 的扩展 ID。
                                 *   RTP_EXT_ID_NONE(0) = 不携带（RTSP 默认）*/
    uint16_t u16_twcc_seq;      /**< transport-cc 序号（每包 +1，16 位回绕）*/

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
} rtp_packetizer_t;

/**
 * @brief   设置共享的 twcc 序号计数器（★ 关卡 10：音视频共用序号空间）
 *
 * @param   pst_packetizer  打包器，不可为 NULL
 * @param   pst_counter     指向会话级分配器；非 NULL 即启用共享
 *
 * @return  0: 成功; -1: 参数错误
 *
 * @note    ★ 启用的条件：**打包器开启了 twcc 扩展**（否则共享无意义）。
 *            两者可以独立设置，但只有都启用才真正生效。
 *          ⚠️ 必须在开始发送【之前】设置 ——
 *             中途切换会让序号空间出现重叠/断层，
 *             浏览器侧表现为"大量丢包"（因为断言不出顺序）。
 */
int32_t rtp_packetizer_set_twcc_counter(rtp_packetizer_t *pst_packetizer,
                                       rtp_twcc_counter_t *pst_counter);

/**
 * @brief   ★★★ 原子分配一个 twcc 序号（内部用，也可供单测）
 *
 * @param   pst_packetizer 打包器
 * @return  分配到的序号
 *
 * @note    ★★ 语义（详见 rtp_twcc_counter.h 的文件头）：
 *            "分配" = 读 + 递增 在同一临界区内完成，
 *            取号那一刻号码就已唯一属于本次调用。
 *
 *          ⚠️ 为什么不能写成"先读、发包后再递增"：
 *             音视频在**不同线程**分配同一个序号空间，
 *             两步之间的发包窗口会让两个线程拿到同一个号
 *             → TWCC 反馈里两个包同号 → 延迟梯度偏差
 *             → 虚假拥塞信号（而这是偶发的，极难定位）。
 *
 *          ★ 无分配器注入时退回本地计数器（单线程安全，
 *            用于纯视频场景与单测）。
 */
uint16_t rtp_packetizer_alloc_twcc_seq(rtp_packetizer_t *pst_packetizer);

/**
 * @brief   初始化打包器
 * @param   pst_packetizer 打包器，不可为 NULL
 * @param   u32_ssrc       SSRC，传 0 则内部按种子生成
 * @param   s32_is_h265    0 = H.264, 1 = H.265
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。seq 与 timestamp 会被随机初始化 —— RFC 3550 建议
 *          如此（防止明文推断出流时长等信息）。
 */
int32_t rtp_packetizer_init(rtp_packetizer_t *pst_packetizer, uint32_t u32_ssrc,
                            int32_t s32_is_h265);

/**
 * @brief   设置时间戳（微秒）
 * @param   pst_packetizer 打包器，不可为 NULL
 * @param   u64_pts_us     时间戳（微秒）。RTSP 实时流传【采集 PTS 相对
 *                         首帧的累计值】；回放传 playback 给的相对时间
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。内部换算成 90kHz 的 RTP 时间戳：
 *            rtp_ts = pts_us * 9 / 100
 *          ★ 只在值变化时更新，同一帧的多个分片共用同一时间戳 ——
 *            这是解码器能正确拼帧的前提。
 *          ★ 单调性保护：新值不大于旧值时保持原时间戳不变。
 *            RTP 时间戳倒退会被接收端判定为乱序/重放。
 *          ★ 首帧传 0 时不会写入（与 restart 已置的 0 相同），
 *            这正是 RTSP 想要的：rtptime 声明为 0，首帧也是 0。
 */
int32_t rtp_packetizer_set_timestamp(rtp_packetizer_t *pst_packetizer,
                                     uint64_t u64_pts_us);

/**
 * @brief   设置帧率（★ 仅合成时钟回退方案用）
 * @param   pst_packetizer 打包器，不可为 NULL
 * @param   u32_fps        帧率，须 > 0
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。
 *          ★ RTSP 实时流用采集 PTS 定时间戳，不需要这个。
 *            它只影响 rtp_packetizer_advance_timestamp()（回退方案）。
 *            回放限速用的 tick 由 rtsp 侧自己按 fps 算，与本函数无关。
 *          ★ 步长按整数运算 (frame_count × 90000) / fps 得出，
 *            不预先算 90000/fps —— 后者对 25fps(3600) 尚可，
 *            对 7fps(12857.14) 之类会截断出累积漂移。
 */
int32_t rtp_packetizer_set_fps(rtp_packetizer_t *pst_packetizer,
                               uint32_t u32_fps);

/**
 * @brief   设置 RTP 载荷类型（payload type）
 * @param   pst_packetizer  打包器，不可为 NULL
 * @param   u8_payload_type PT，0 ~ 127（只有 7 位）
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。
 *          ★ 默认是 96（RTSP 惯例），**WebRTC 路径必须覆盖**。
 *          ⚠️ 必须用 SDP 协商出来的值（实测 Chrome offer 用 108）。
 *             填错 → 浏览器按未知编码丢弃 → 黑屏，而 ICE/DTLS 全绿。
 *          ⚠️ 要在 rtp_packetize_frame() 之前调（中途改会让同一帧的
 *             分片用不同 PT）。
 */
int32_t rtp_packetizer_set_payload_type(rtp_packetizer_t *pst_packetizer,
                                        uint8_t u8_payload_type);

/**
 * @brief   设置 transport-cc 头扩展的 ID（★ 关卡 9）
 *
 * @param   pst_packetizer 打包器
 * @param   u8_ext_id      扩展 ID（1~14 = 启用；0 = 关闭）
 *
 * @return  0: 成功; -1: 参数错误
 *
 * @note    ★★ 这是拥塞控制的【第一步】，也是整个 GCC 能否工作的前提：
 *
 *          拥塞控制的核心是"测量每个包的排队延迟"。接收方要算延迟，
 *          就必须知道【每个包的发送时刻】—— 而这个信息靠
 *          transport-cc 头扩展携带（2 字节递增序号）。
 *
 *          WebRTC 的流程：
 *            发送方：给每个包打上递增的 twcc 序号（本函数启用后自动做）
 *            接收方：记录每个序号对应的【到达时刻】
 *            接收方：定期发 TWCC 反馈（哪些序号收到了、间隔多久）
 *            发送方：用反馈算出延迟梯度 → 判断是否拥塞 → 调码率
 *
 *          ⚠️ **ID 必须与 SDP 协商的一致**（`a=extmap:<id> ...transport-cc...`）。
 *             实测 Chrome offer 用 **5**。
 *             填错 → 浏览器按错误的偏移读扩展 → 读到垃圾或崩溃
 *             → 表现为"拥塞控制完全不工作"，而视频仍然正常（极难发现）。
 *
 *          ⚠️ 必须在 rtp_packetize_frame() 之前调（中途改会让同一帧的
 *             分片用不同 ID）。
 *
 *          ★ 传 0 关闭 —— RTSP 路径保持关闭（零回归）。
 */
int32_t rtp_packetizer_set_twcc_ext_id(rtp_packetizer_t *pst_packetizer,
                                       uint8_t u8_ext_id);

/**
 * @brief   取【最近一个已发出包的】twcc 序号（★ 关卡 9）
 *
 * @param   pst_packetizer 打包器
 *
 * @return  序号；返回 0xFFFF 表示"未启用 twcc"（不可用）
 *
 * @note   ★★ 为什么需要这个读取接口（设计说明）：
 *
 *           调用方（`webrtc_session`）必须在每个包发出后，
 *           把 `(twcc 序号 → 出发时刻 + 字节数)` 记进发送记录表
 *           （`gcc_send_history`）—— 因为 TWCC 反馈里**只有序号和到达
 *           时刻，没有包大小**（见 gcc_send_history.h 的说明）。
 *
 *         ⚠️ 三种可能的做法，我们选第一种：
 *
 *           ① **读"上一个用掉的序号"**（本函数）
 *              调用方在**回调里**（包刚发出时）读取 →
 *              拿到"这个包用的序号"。✔ 无侵入、无额外参数
 *
 *           ② 改回调签名，多传一个 `u16_twcc_seq`
 *              ✘ 会破坏 RTSP 路径（回调签名是共用的）
 *
 *           ③ 让调用方自己维护一个计数器
 *              ✘ 两处各自递增 → 一旦不同步（比如回调失败导致
 *                 打包器不递增而调用方递增）就**永久错位** →
 *                 TWCC 反馈全部查不到记录 → **接收码率恒为 0**
 *                 → 减码率直接砸到下限。这种 bug 极难定位。
 *
 *         ★ 所以唯一可靠的做法是**只在一处维护序号**，
 *           调用方通过本接口"读"而不是"自己算"。
 *
 *         ⚠️ 时序要求：必须在 `fn_send` 回调内部（或紧接着）调用 ——
 *            因为打包器在回调**成功返回后**才递增序号，
 *            所以回调期间读到的是"本包用的序号"。
 */
uint16_t rtp_packetizer_get_last_twcc_seq(const rtp_packetizer_t *pst_packetizer);

/**
 * @brief   从【已打包好的包】里解析出 twcc 序号（★ 关卡 9 调优）
 *
 * @param   pu8_packet  完整的 RTP 包（含 12 字节头）
 * @param   u32_len     字节数
 *
 * @return  twcc 序号；**0xFFFF** = 这个包不带 twcc 扩展
 *
 * @note   ★★ 为什么需要它（上板实测抓出的 bug）：
 *
 *           我们的发送路径是：
 *             打包 → **入 pacer 队列** → (pacer 线程) 出队 → sendto
 *
 *           ⚠️ 而"出发时刻"（departure）最初记在了**入队**的时刻，
 *              不是**真正发出**的时刻！
 *
 *           后果：pacer 队列的排队延迟（0 ~ 一个 tick，即 0~5ms）
 *           会污染 departure → 出发间隔忽大忽小
 *           → Δd = 到达间隔 - 出发间隔 出现**系统性偏差**。
 *
 *           ★ 实测症状：`estimate` 系统性偏负（-250 ~ -814µs，
 *             几乎从不为正），物理上不可能（局域网里 Δd 应为 0）。
 *
 *         ★ 修法：把 departure 的记录**移到 pacer 的发送回调里**。
 *           但那时我们手上只有【包字节】，没有序号变量 ——
 *           所以要能从包里【反解】出序号。
 *
 *           所幸 twcc 序号就写在包的扩展头里（`emit_packet` 写的），
 *           解析出来正是那个包所用的序号，**比传变量更可靠**
 *           （不存在"传错/错位一格"的风险 —— 那是本模块早先踩过的坑）。
 *
 * @note   ⚠️ 只解析 **one-byte 形式**（0xBEDE）的扩展头。
 *           我们发出去的包一定是这个形式（见 `emit_packet`）。
 */
uint16_t rtp_packet_extract_twcc_seq(const uint8_t *pu8_packet, uint32_t u32_len);


/**
 * @brief   从 SDP 的 extmap 行解析 transport-cc 的扩展 ID（★ 关卡 9）
 *
 * @param   psz_extmap_line 形如：
 *            "a=extmap:5 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"
 * @return  解析出的 ID（1~14）；0 = 不是 transport-cc 行 / 解析失败
 *
 * @note    ★ 单独做成函数是为了【可单独测试】——
 *          从 SDP 文本里认扩展 ID 是纯逻辑，不需要真实握手。
 *
 *          ⚠️ 要同时匹配两种 URI（历史原因，Chrome 用 draft 版本）：
 *            · urn:ietf:params:rtp-hdrext:transport-wide-cc
 *            · http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01
 */
uint8_t rtp_parse_twcc_ext_id(const char *psz_extmap_line);

/**
 * @brief   把会话的时间轴复位到零点（每次 PLAY 时调用）
 * @param   pst_packetizer 打包器，不可为 NULL
 * @note    非阻塞。seq / timestamp / frame_count 全部归零。
 *          ★ 必须与 PLAY 响应里的 RTP-Info 保持一致：
 *            客户端拿 RTP-Info 建立 NPT↔RTP 映射，若服务器实际首包
 *            seq/rtptime 与声明的不同，客户端算出的时间轴就是错的。
 */
void rtp_packetizer_restart(rtp_packetizer_t *pst_packetizer);

/**
 * @brief   用合成时钟推进到下一帧的时间戳（★ 回退方案）
 * @param   pst_packetizer 打包器，不可为 NULL
 * @return  0: 成功; -1: 参数错误（未设 fps）
 * @note    ★★ 正常路径【不要用这个】。时间戳应当来自采集 PTS
 *          （见 rtp_packetizer_set_timestamp）。本函数只在帧源
 *          根本拿不到 PTS 时作为回退。
 *
 *          ★ 它的问题（这正是弃用它的原因）：
 *            时间戳 = frame_count × 90000 / fps，只数"发出去的帧"。
 *            一旦丢帧，发送帧数就与真实时间脱钩 ——
 *            例如丢掉一帧后，下一帧的增量仍是 3000 而不是 6000，
 *            整条时间轴被压缩。丢帧 50% 时视频看起来是 2 倍速，
 *            录成文件后时长也按同比例变短，且【不报任何错】。
 *
 *          ★ 曾经的错误论据（记录在此以免重犯）：
 *            说"采集 PTS 有抖动（2999/3000/3001）所以要平滑"。
 *            抖动恰恰是真实采样时刻的如实反映，RTP 时间戳的语义
 *            （RFC 3550 §5.1）就是 sampling instant，等间隔不是前提。
 *            起点是"开机至今的绝对值"这个真问题，靠减首帧基准解决，
 *            不需要换成合成时钟。
 *
 *          ★ 若确实要用（帧源无 PTS），调用时机是【发完一整帧之后】，
 *            这样首帧时间戳为 0，与 PLAY 响应的 RTP-Info 一致。
 */
int32_t rtp_packetizer_advance_timestamp(rtp_packetizer_t *pst_packetizer);

/**
 * @brief   打包回调：每切出一个 RTP 包调用一次
 * @param   p_ctx        上下文
 * @param   pu8_packet   RTP 包数据（含 12 字节 RTP 头）
 * @param   u32_size     包总字节数
 * @param   s32_marker   1 = 本包是本帧最后一个包
 * @return  0: 已发送; 非 0: 发送失败，打包过程立即中止
 * @note    ★ 回调内必须非阻塞（典型是 send/sendto）。
 */
typedef int32_t (*rtp_send_fn)(void *p_ctx, const uint8_t *pu8_packet,
                               uint32_t u32_size, int32_t s32_marker);

/**
 * @brief   打包一整帧
 * @param   pst_packetizer 打包器，不可为 NULL
 * @param   pu8_annexb     Annex-B 码流，不可为 NULL
 * @param   u32_size       字节数，须 > 0
 * @param   fn_send        发送回调，不可为 NULL
 * @param   p_send_ctx     回调上下文
 * @return  >=0: 成功，返回切出的包数
 *          -1:  参数错误
 *          -2:  send 回调返回非 0（调用方应断开该客户端）
 * @note    ★ 非阻塞（无锁、无等待；耗时取决于回调）。
 *          ★ 【非线程安全】：seq/timestamp 是实例状态，每客户端一个实例，
 *            且只允许单线程调用。
 *          ★ 时间戳须先用 rtp_packetizer_set_timestamp 设置。
 *          ★ 数据中若无有效 NAL（全是填充/垃圾）会打印告警并返回 0。
 */
int32_t rtp_packetize_frame(rtp_packetizer_t *pst_packetizer,
                            const uint8_t *pu8_annexb, uint32_t u32_size,
                            rtp_send_fn fn_send, void *p_send_ctx);

/**
 * @brief   从码流中提取 SDP 需要的参数集（H.264 的 SPS/PPS）
 * @param   pu8_annexb   Annex-B 码流，不可为 NULL
 * @param   u32_size     字节数
 * @param   pu8_sps      输出 SPS（含 NAL 头），可为 NULL
 * @param   pu32_sps_len 输入容量 / 输出实际长度，不可为 NULL
 * @param   pu8_pps      输出 PPS（含 NAL 头），可为 NULL
 * @param   pu32_pps_len 输入容量 / 输出实际长度，不可为 NULL
 * @return  0: 成功找到并输出; -1: 参数错误; -2: 码流中没有参数集
 * @note    非阻塞。
 *          ★ 为什么不用 MPP 的 is_key 来定位参数集：实测该 meta 失效
 *            （恒为 0），且参数集不一定每帧都有 —— 只能扫流提取。
 *          ★ 只取最后一次出现的 SPS/PPS（码流中途变参数时以最新为准）。
 */
int32_t rtp_extract_sps_pps(const uint8_t *pu8_annexb, uint32_t u32_size,
                            uint8_t *pu8_sps, uint32_t *pu32_sps_len,
                            uint8_t *pu8_pps, uint32_t *pu32_pps_len);

/**
 * @brief   判断码流中是否含 IDR 帧（H.264 nal_type==5 / H.265 19,20）
 * @param   pu8_annexb  Annex-B 码流，不可为 NULL
 * @param   u32_size    字节数
 * @param   s32_is_h265 0 = H.264, 1 = H.265
 * @return  1: 含 IDR; 0: 不含（含参数错误）
 * @note    非阻塞。
 *          ★ 用途：新客户端接入时必须等到 IDR 才能开始发，
 *            从 P 帧开始解码器无法建立参考，会一直黑屏。
 */
int32_t rtp_contains_idr(const uint8_t *pu8_annexb, uint32_t u32_size,
                         int32_t s32_is_h265);

#ifdef __cplusplus
}
#endif

#endif /* RTP_H264_H_ */
