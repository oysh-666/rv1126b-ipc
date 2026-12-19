/**
 * @file    rtp_opus.c
 * @brief   Opus 的 RTP 打包实现（RFC 7587）—— 关卡 10
 * @author  oysh
 * @date    2026-09-21
 *
 * 设计要点都在 rtp_opus.h 的长注释里，本文件只在易错点加说明。
 */

#define _GNU_SOURCE     /* syscall(SYS_getrandom) */

#include "lib/net/rtp/rtp_opus.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>

#include "lib/log/cam_log.h"

/* ★★ 这里**不** include "opus_encoder.h"（有意为之）：
 *
 *   本模块是纯 RTP 打包逻辑 —— 它不认识 Opus 的任何函数，
 *   只需要一个常量：时间戳增量（RTP_OPUS_TS_INCREMENT）。
 *
 *   ⚠️ 若 include 了 opus_encoder.h，就会间接依赖 libopus 头文件：
 *       · 交叉编译没问题（有 sysroot）
 *       · 但**宿主机单测就要去链 libopus** —— 而单测要验的是
 *         "RTP 头构造对不对"，跟 libopus 毫无关系。
 *       为了跑单测去装宿主的 libopus-dev 是不必要的负担。
 *
 *   ★ 两个模块的帧长（20ms）必须一致，这个约束由
 *     test_rtp_opus.c 里的编译期断言看守。
 *     让"不该耦合的东西解耦，而耦合关系被断言钉住" ——
 *     比"靠 include 传递耦合，但没人检查一致性"更可靠。*/

/* ============================ 内部工具 ============================ */

/**
 * @brief 取真实熵（用于 SSRC 与初始 seq）
 *
 * ★★ 为什么不用"看起来随机"的表达式（如指针地址 ^ 常量）：
 *
 *   本会话踩过的坑（视频侧实测）：
 *        seed = (uint32_t)(uintptr_t)pst_packetizer ^ 0x5A5A5A5A
 *     打包器是嵌在 `calloc()` 出来的会话结构里的，
 *     所以每次进程重启，**堆地址完全一样**
 *     → 初始 seq **永远是同一个值**（实测连续三次都是 14586）。
 *
 *   ⚠️ RFC 3550 §5.1 要求初始 seq 与 SSRC 随机，
 *      理由是防止第三方从明文头推断出流时长/内容特征。
 *      固定的值还会让"同一流重启"在老会话的接收窗口里
 *      被判为重放/乱序。
 *
 *   ★ 所以这里显式用 getrandom()，失败才退回时间戳+pid 的混合。
 */
static int32_t rtp_opus_get_entropy(uint32_t *pu32_out)
{
    uint32_t u32_rand = 0u;

    if (4u == (uint32_t)syscall(SYS_getrandom, &u32_rand, sizeof(u32_rand), 0u))
    {
        *pu32_out = u32_rand;
        return 0;
    }

    /* ---- 退路：时钟 + pid 混合 ----
     * ⚠️ 明确标注这是退路：它不是强随机，
     *    但至少"两次启动不同"，比固定值好得多。*/
    {
        struct timespec st_ts;

        (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);
        u32_rand = (uint32_t)((uint64_t)st_ts.tv_sec * 1000000007ULL +
                              (uint64_t)st_ts.tv_nsec) ^
                   (uint32_t)((uint64_t)getpid() * 2654435761ULL);
    }

    *pu32_out = u32_rand;
    return -1;      /* 告诉调用方"用了退路"（不影响功能）*/
}

/**
 * @brief ★★★ 原子分配一个 twcc 序号
 *
 * ★★ 关键：这是"读+递增"在同一个临界区内完成 —— 见
 *    `rtp_twcc_counter.h` 文件头说明（为什么不能拆成两步）。
 *
 * ⚠️ 无分配器时退回本地计数器（= 关卡 9 之前的行为，单线程安全）。
 *    这条退路保留是为了"只有视频、没有音频"的场景仍能工作，
 *    以及给单测提供便利。
 */
static uint16_t rtp_opus_alloc_twcc_seq(rtp_opus_t *pst_opus)
{
    if (NULL != pst_opus->pst_twcc_counter)
    {
        return rtp_twcc_counter_alloc(pst_opus->pst_twcc_counter);
    }

    /* ---- 退路：本地计数器（单线程安全）---- */
    {
        uint16_t u16_got = pst_opus->u16_twcc_seq;

        pst_opus->u16_twcc_seq++;
        return u16_got;
    }
}

/* ============================ 对外接口 ============================ */

int32_t rtp_opus_init(rtp_opus_t *pst_opus, uint32_t u32_ssrc, uint8_t u8_pt)
{
    uint32_t u32_rand = 0u;
    int32_t  s32_used_fallback;

    if (NULL == pst_opus)
    {
        return RTP_OPUS_ERR_PARAM;
    }

    (void)memset(pst_opus, 0, sizeof(*pst_opus));

    /* ---- 1. SSRC ---- */
    if (0u != u32_ssrc)
    {
        pst_opus->u32_ssrc = u32_ssrc;
    }
    else
    {
        s32_used_fallback = rtp_opus_get_entropy(&u32_rand);

        if (0 != s32_used_fallback)
        {
            CAM_LOG("audio RTP: getrandom unavailable, fell back to"
                    " clock+pid (acceptable)");
        }

        /* ★ SSRC 不能为 0（RFC 3550 保留值）——
         *   若熵恰好给出 0，强行改成 1（不是好随机，但合法且可用）。*/
        pst_opus->u32_ssrc = (0u != u32_rand) ? u32_rand : 1u;
    }

    /* ---- 2. 初始 seq（★ 也要真随机）---- */
    if (0 != rtp_opus_get_entropy(&u32_rand))
    {
        /* 退路，上面已经打过日志，这里不重复 */
    }
    pst_opus->u16_sequence = (uint16_t)(u32_rand & 0xFFFFu);

    /* ---- 3. 初始时间戳（随机起点，RFC 3550 建议）----
     * ★ 为什么时间戳也要随机起点：
     *   与 seq/SSRC 同理 —— 固定的起点会泄漏"流从什么时候开始"。
     *   ⚠️ 但要注意：一旦开始发包，增量必须严格是 960。
     *      这里的随机只是**起点**，不影响等距性。*/
    pst_opus->u32_timestamp = u32_rand;

    /* ---- 4. twcc 序号起点（与初始 seq 用同一份熵的另一个位置）---- */
    {
        uint32_t u32_r2 = 0u;

        (void)rtp_opus_get_entropy(&u32_r2);
        pst_opus->u16_twcc_seq = (uint16_t)((u32_r2 >> 16) & 0xFFFFu);
    }

    /* ---- 5. 其余参数 ---- */
    pst_opus->u8_payload_type = (0u != u8_pt) ? u8_pt : RTP_OPUS_DEFAULT_PT;
    pst_opus->u32_max_payload = RTP_OPUS_MAX_PAYLOAD;
    pst_opus->u8_twcc_ext_id  = RTP_EXT_ID_NONE;    /* 默认关闭，由会话启用 */
    pst_opus->pst_twcc_counter = NULL;               /* ★ 共享分配器待注入 */
    pst_opus->u16_last_alloc_twcc = RTP_OPUS_TWCC_SEQ_NONE;

    CAM_LOG("audio RTP: init ssrc=0x%08X seq=%u ts=%u pt=%u",
            pst_opus->u32_ssrc, pst_opus->u16_sequence,
            pst_opus->u32_timestamp, pst_opus->u8_payload_type);

    return RTP_OPUS_OK;
}

int32_t rtp_opus_set_twcc_ext_id(rtp_opus_t *pst_opus, uint8_t u8_ext_id)
{
    if (NULL == pst_opus)
    {
        return RTP_OPUS_ERR_PARAM;
    }

    /* ★ 校验范围：one-byte 形式的 ID 合法值是 1~14
     *   （0 = 填充，15 = 保留）。填错不会报错但浏览器读不到。*/
    if (u8_ext_id > 14u)
    {
        CAM_LOG_ERR("audio RTP: !! invalid twcc extension id %u"
                " (valid 1..14, 0 = disabled)",
                u8_ext_id);
        return RTP_OPUS_ERR_PARAM;
    }

    pst_opus->u8_twcc_ext_id = u8_ext_id;
    return RTP_OPUS_OK;
}

int32_t rtp_opus_set_twcc_counter(rtp_opus_t *pst_opus,
                                  rtp_twcc_counter_t *pst_counter)
{
    if ((NULL == pst_opus) || (NULL == pst_counter))
    {
        return RTP_OPUS_ERR_PARAM;
    }

    pst_opus->pst_twcc_counter = pst_counter;
    return RTP_OPUS_OK;
}

uint16_t rtp_opus_get_last_twcc_seq(const rtp_opus_t *pst_opus)
{
    if (NULL == pst_opus)
    {
        return RTP_OPUS_TWCC_SEQ_NONE;
    }

    if (RTP_EXT_ID_NONE == pst_opus->u8_twcc_ext_id)
    {
        return RTP_OPUS_TWCC_SEQ_NONE;      /* 没启用扩展，没有序号可报 */
    }

    /* ★ 返回打包时缓存的号（本包实际用的），不是"下一个" */
    return pst_opus->u16_last_alloc_twcc;
}

int32_t rtp_opus_pack_frame(rtp_opus_t *pst_opus, const uint8_t *pu8_opus,
                            uint32_t u32_opus_len,
                            rtp_send_fn fn_send, void *p_send_ctx)
{
    uint8_t  au8_packet[RTP_MAX_PACKET_BYTES];
    uint32_t u32_offset = 0u;

    if ((NULL == pst_opus) || (NULL == pu8_opus) || (NULL == fn_send))
    {
        return RTP_OPUS_ERR_PARAM;
    }

    /* ★ 载荷上限检查：Opus 帧远小于此（实测 80 字节 @32kbps/20ms），
     *   但 VBR 尖峰 + 高码率时需要这个保护。
     *   ⚠️ 注意这里比的是 max_payload（载荷），不是缓冲总容量 ——
     *      缓冲区还要留 RTP 头 + 扩展 + SRTP 尾部。*/
    if (u32_opus_len > pst_opus->u32_max_payload)
    {
        CAM_LOG_ERR("audio RTP: !! payload too large %u > %u", u32_opus_len,
                pst_opus->u32_max_payload);
        return RTP_OPUS_ERR_TOO_LARGE;
    }

    /* ================================================================
     * RTP 头 12 字节（RFC 3550 §5.1）
     * ================================================================ */
    au8_packet[u32_offset++] = 0x80u;   /* V=2, P=0, X=0, CC=0 */
    /* M 位 + PT。
     *
     * ★★ 音频的 marker **恒定置 0**（有意为之，不是遗漏）：
     *
     *   视频：marker=1 = "一帧的最后一个分片"（解码器靠它拼帧）
     *   音频：marker=1 = **一个话段的开始**（RFC 3551 §4.1:
     *                    "first packet after silence"）
     *
     *   ⚠️ 恒定置 1 是**错的** —— 那会让接收端每 20ms 以为"新话段开始"。
     *      我们没有 VAD / DTX，没有 silence 概念，所以正确做法是恒 0。
     *      接收端不依赖 marker 也能正确解 Opus（定长帧 + 时间戳驱动）。
     *
     *   ★ 若将来启用 DTX：这里必须做话段检测，
     *     在"静音结束后的第一个包"上置 1。
     *     否则接收端无法区分"静音结束"与"丢包"。
     */
    au8_packet[u32_offset++] =
        (uint8_t)(pst_opus->u8_payload_type & 0x7Fu);
    au8_packet[u32_offset++] =
        (uint8_t)((pst_opus->u16_sequence >> 8) & 0xFFu);
    au8_packet[u32_offset++] =
        (uint8_t)(pst_opus->u16_sequence & 0xFFu);
    au8_packet[u32_offset++] =
        (uint8_t)((pst_opus->u32_timestamp >> 24) & 0xFFu);
    au8_packet[u32_offset++] =
        (uint8_t)((pst_opus->u32_timestamp >> 16) & 0xFFu);
    au8_packet[u32_offset++] =
        (uint8_t)((pst_opus->u32_timestamp >> 8) & 0xFFu);
    au8_packet[u32_offset++] =
        (uint8_t)(pst_opus->u32_timestamp & 0xFFu);
    au8_packet[u32_offset++] =
        (uint8_t)((pst_opus->u32_ssrc >> 24) & 0xFFu);
    au8_packet[u32_offset++] =
        (uint8_t)((pst_opus->u32_ssrc >> 16) & 0xFFu);
    au8_packet[u32_offset++] =
        (uint8_t)((pst_opus->u32_ssrc >> 8) & 0xFFu);
    au8_packet[u32_offset++] =
        (uint8_t)(pst_opus->u32_ssrc & 0xFFu);

    /* ================================================================
     * transport-cc 头扩展（RFC 8285 one-byte 形式）
     *
     * ★ 格式与视频侧完全相同（同一份 RFC），逐字节对齐：
     *     +0: 0xBEDE          魔数
     *     +2: 长度（单位 4 字节，不含这 4 字节）= 1
     *     +4: 元素头 = (ID << 4) | (数据长度 - 1) = (5<<4)|(2-1) = 0x51
     *     +5: twcc 序号（大端 16 位）
     *     +7: 填充 1 字节（补齐到 4 字节边界）
     *
     * ⚠️ 低 4 位是"长度 - 1"而不是"长度" —— 写错会少读一字节。
     * ================================================================ */
    if (RTP_EXT_ID_NONE != pst_opus->u8_twcc_ext_id)
    {
        /* ★★★ 原子分配（必须在写包头之前，且只需一次）
         *
         * ⚠️⚠️ 顺序关键：分配 → 写包头 → （后面）发包。
         *     不能再出现"先读一个值、发包、再递增"的写法 ——
         *     那样两个线程会拿到同一个号（见 rtp_twcc_counter.h）。
         *
         * ★ 分配到的号同时缓存在结构体里，供发送侧记录 departure 用。*/
        uint16_t u16_twcc = rtp_opus_alloc_twcc_seq(pst_opus);

        pst_opus->u16_last_alloc_twcc = u16_twcc;

        /* ★ 置 X 位 —— 忘了这步浏览器会直接忽略扩展区 */
        au8_packet[0] = (uint8_t)(au8_packet[0] | 0x10u);

        au8_packet[u32_offset++] = RTP_EXT_MAGIC_0;
        au8_packet[u32_offset++] = RTP_EXT_MAGIC_1;
        au8_packet[u32_offset++] = 0x00u;   /* 长度高字节 */
        au8_packet[u32_offset++] = 0x01u;   /* 长度低字节 = 1 */

        au8_packet[u32_offset++] =
            (uint8_t)((pst_opus->u8_twcc_ext_id << 4) |
                      (RTP_EXT_TWCC_BYTES - 1u));
        au8_packet[u32_offset++] = (uint8_t)((u16_twcc >> 8) & 0xFFu);
        au8_packet[u32_offset++] = (uint8_t)(u16_twcc & 0xFFu);
        au8_packet[u32_offset++] = 0x00u;   /* 填充 */
    }

    /* ================================================================
     * ★ Opus 载荷：直接拷贝，**不加任何额外头**
     *
     * ⚠️ 与 H.264 对比（这里最容易"顺手加错"的地方）：
     *      H.264 单包 → 无额外头
     *      H.264 分片 → +2 字节 FU indicator/header
     *      Opus       → **无，一个字节都不加**
     *
     *   RFC 7587 §4.2 规定：每个 RTP 包里的 Opus 载荷
     *   就是一帧（或若干帧的组合）的裸 Opus 数据。
     *   多一个字节就解不出声（听感是刺耳噪声或完全静音）。
     * ================================================================ */
    if (0u != u32_opus_len)
    {
        (void)memcpy(&au8_packet[u32_offset], pu8_opus, (size_t)u32_opus_len);
        u32_offset += u32_opus_len;
    }

    /* ================================================================
     * 发送
     *
     * ★ marker 参数传 0（见上面 M 位的长注释）
     * ================================================================ */
    if (0 != fn_send(p_send_ctx, au8_packet, u32_offset, 0))
    {
        /* ⚠️ 失败时**不递增** seq ——
         *   与视频侧同一约定：客户端看到"丢了一个 seq"
         *   比"seq 白涨但没收到数据"更容易定位。
         *   （两者都表现为丢包，但前者能被 NACK 重传逻辑看见）*/
        return RTP_OPUS_ERR_SEND;
    }

    /* ---- 成功：递增 seq / timestamp ----
     *
     * ⚠️ twcc 序号【不在这里递增】—— 它已在打包时"分配"过了
     *    （分配是原子的"读+递增"，见 rtp_opus_alloc_twcc_seq）。
     *
     * ★ 所以"发送失败时序号也已被消耗" —— 这是**有意**的，
     *   理由见 rtp_twcc_counter.h 的"关于发包失败时序号被跳过"一节：
     *     · 失败罕见
     *     · 空洞对 TWCC 语义是正确的（那个包确实没上线）
     *     · 试图"还号"需要额外同步且必然出错
     *
     * ⚠️ 注意 RTP seq 的语义**不同** —— 它仍然是"发送成功才递增"
     *    （见下面 fn_send 失败时的提前 return）。*/
    pst_opus->u16_sequence++;

    /* ================================================================
     * ★★★ 时间戳递增：+960（20ms × 48kHz）
     *
     * ⚠️⚠️ 是 960，**不是 320**！
     *
     *   320 = 16000Hz × 0.02s（采集率下的样本数）
     *   960 = 48000Hz × 0.02s（★ RFC 7587 规定的 RTP 时钟）
     *
     *   若写成 320，浏览器会认为每包代表 320/48000 = 6.67ms，
     *   而实际是 20ms → **音频时间轴慢了 3 倍**
     *   → 抖动缓冲无限增长 → 声音越来越延迟，最终被丢弃。
     *
     *   这个宏定义在 rtp_opus.h 里（与 RTP_OPUS_CLOCK_HZ / 
     *   RTP_OPUS_FRAME_MS 放在一起，让"48000 时钟"与
     *   "20ms 帧长"的乘积关系在每一处调用点都可见）。
     * ================================================================ */
    pst_opus->u32_timestamp += RTP_OPUS_TS_INCREMENT;

    /* ---- 统计 ---- */
    pst_opus->u64_packets++;
    pst_opus->u64_bytes += (uint64_t)u32_opus_len;
    pst_opus->u32_last_payload = u32_opus_len;

    return RTP_OPUS_OK;
}

int32_t rtp_opus_reset_timestamp(rtp_opus_t *pst_opus, uint32_t u32_ts)
{
    if (NULL == pst_opus)
    {
        return RTP_OPUS_ERR_PARAM;
    }

    pst_opus->u32_timestamp = u32_ts;
    return RTP_OPUS_OK;
}

void rtp_opus_get_stats(const rtp_opus_t *pst_opus, uint64_t *pu64_packets,
                        uint64_t *pu64_bytes, uint32_t *pu32_last_len)
{
    if (NULL == pst_opus)
    {
        return;
    }

    if (NULL != pu64_packets)  { *pu64_packets  = pst_opus->u64_packets;      }
    if (NULL != pu64_bytes)    { *pu64_bytes    = pst_opus->u64_bytes;        }
    if (NULL != pu32_last_len) { *pu32_last_len = pst_opus->u32_last_payload; }
}
