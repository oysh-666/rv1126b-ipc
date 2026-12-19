/**
 * @file    rtp_h264.c
 * @brief   H.264/H.265 的 RTP 打包实现
 * @author  oysh
 * @date    2026-09-16
 *
 * 相比上一版实现的三处结构性改进：
 *
 *   ① 【不再预先数 NAL 个数】
 *      上一版分两遍扫描：先数出帧内 NAL 总数，再逐个发送时比较
 *      nal_idx == nal_count-1 判断 is_last。两遍扫描不仅慢，而且
 *      第一次扫描的"跳过 start code"写法极易写错（上一版注释里
 *      记着这个坑：i++ 会导致 4 字节 start code 被重复计数）。
 *
 *      本实现改为【边找边发】：找到一个 NAL 时，顺手记下它的结束
 *      位置也就是下一个 NAL 的起始位置 —— 若已到帧尾，它就是最后
 *      一个。一遍扫描，marker 判定天然正确。
 *
 *   ② 【NAL 提取与分包解耦】
 *      next_nal() 只负责"从 offset 开始找下一个 NAL"，返回偏移与
 *      长度；分包逻辑独立。两者可以分别测试。
 *
 *   ③ 【H.264 / H.265 共用分包框架】
 *      差异只在 NAL 头长度（1 字节 vs 2 字节）与 FU 头构造。
 *
 * 沿用上一版调试出来的关键细节（都有对应的单元测试用例）：
 *   - FU indicator 必须保留原 NAL 的 F + NRI 位，不能写死 0x1C
 *   - FU-A 载荷从 NAL 头【之后】开始（off = nal_header_len）
 *   - NAL 结束扫描必须能扫到帧尾，不能因 j+3 < len 漏掉最后 3 字节
 *   - marker 只在"最后一个 NAL 的最后一个分片"置位
 */

#include "lib/net/rtp/rtp_h264.h"
#include "lib/log/cam_log.h"

#include <string.h>

/* ★ 关卡 9：RTP 初始序号必须用真的熵源（不能拿指针当地址）——
 *   理由见 `rtp_packetizer_init()` 里那段长注释。
 *   · `syscall(SYS_getrandom, ...)` 需要 <sys/syscall.h> + <unistd.h>
 *   · `getpid()` 需要 <unistd.h>
 *   · `clock_gettime()`/`struct timespec` 需要 <time.h>*/
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* ================================================================
 * 内部辅助
 * ================================================================ */

/** NAL 单元类型（H.264 用低 5 位，H.265 用高 6 位）*/
#define NAL_TYPE_H264_IDR       (5u)
#define NAL_TYPE_H264_SPS       (7u)
#define NAL_TYPE_H264_PPS       (8u)
#define NAL_TYPE_H264_FU_A      (28u)

#define NAL_TYPE_H265_IDR_W_RADL (19u)
#define NAL_TYPE_H265_IDR_N_LP   (20u)
#define NAL_TYPE_H265_SPS        (33u)
#define NAL_TYPE_H265_PPS        (34u)
#define NAL_TYPE_H265_VPS        (32u)
#define NAL_TYPE_H265_FU         (49u)

/**
 * @brief   取 NAL 类型
 * @param   pu8_nal       NAL 首字节（H.265 需保证有 2 字节）
 * @param   s32_is_h265   0 = H.264, 1 = H.265
 * @return  NAL 类型值
 */
static uint32_t nal_type_of(const uint8_t *pu8_nal, int32_t s32_is_h265)
{
    if (0 != s32_is_h265)
    {
        return ((uint32_t)pu8_nal[0] >> 1) & 0x3Fu;
    }

    return (uint32_t)pu8_nal[0] & 0x1Fu;
}

/** 取 NAL 头长度：H.264 = 1 字节，H.265 = 2 字节 */
static uint32_t nal_header_bytes(int32_t s32_is_h265)
{
    return (0 != s32_is_h265) ? 2u : 1u;
}

/**
 * @brief   从指定偏移开始查找下一个 NAL
 * @param   pu8_data        Annex-B 数据
 * @param   u32_size        数据总长
 * @param   u32_search_from 从哪个字节开始找起始码
 * @param   s32_is_h265     0 = H.264, 1 = H.265
 * @param   pu32_nal_offset 输出：NAL 数据（含 NAL 头）的起始偏移
 * @param   pu32_nal_bytes  输出：NAL 数据字节数（不含起始码）
 * @return  1: 找到; 0: 后面没有更多 NAL
 * @note    ★ 起始码支持 3 字节(00 00 01)与 4 字节(00 00 00 01)两种。
 *            优先匹配 4 字节，避免把 4 字节起始码误判成"1 字节 NAL"。
 *          ★ NAL 结束的扫描必须能走到 u32_size：
 *            若写成"j + 3 < size"，帧尾最后 3 字节会被算作非 NAL 数据，
 *            导致最后一个 FU-A 分片少 3 字节 —— 表现为画面底部一行花屏。
 */
static int32_t next_nal(const uint8_t *pu8_data, uint32_t u32_size,
                        uint32_t u32_search_from,
                        int32_t s32_is_h265,
                        uint32_t *pu32_nal_offset, uint32_t *pu32_nal_bytes)
{
    uint32_t u32_scan;
    uint32_t u32_start_code_bytes;
    uint32_t u32_nal_start;
    uint32_t u32_nal_end;

    (void)s32_is_h265;

    /* ---- 找起始码 ---- */
    for (u32_scan = u32_search_from; u32_scan + 2u < u32_size; u32_scan++)
    {
        if ((0u != pu8_data[u32_scan]) || (0u != pu8_data[u32_scan + 1u]))
        {
            continue;
        }

        if (1u == pu8_data[u32_scan + 2u])
        {
            u32_start_code_bytes = 3u;
        }
        else if ((0u == pu8_data[u32_scan + 2u]) &&
                 (u32_scan + 3u < u32_size) &&
                 (1u == pu8_data[u32_scan + 3u]))
        {
            u32_start_code_bytes = 4u;
        }
        else
        {
            continue;
        }

        u32_nal_start = u32_scan + u32_start_code_bytes;
        break;
    }

    if (u32_scan + 2u >= u32_size)
    {
        return 0;       /* 没有更多起始码 */
    }

    if (u32_nal_start >= u32_size)
    {
        return 0;       /* 起始码在末尾，没有 NAL 数据 */
    }

    /* ---- 找该 NAL 的结束位置：下一个起始码，或帧尾 ---- */
    for (u32_nal_end = u32_nal_start; u32_nal_end < u32_size; u32_nal_end++)
    {
        if ((u32_nal_end + 2u < u32_size) &&
            (0u == pu8_data[u32_nal_end]) &&
            (0u == pu8_data[u32_nal_end + 1u]) &&
            ((1u == pu8_data[u32_nal_end + 2u]) ||
             ((u32_nal_end + 3u < u32_size) &&
              (0u == pu8_data[u32_nal_end + 2u]) &&
              (1u == pu8_data[u32_nal_end + 3u]))))
        {
            break;
        }
    }

    *pu32_nal_offset = u32_nal_start;
    *pu32_nal_bytes  = u32_nal_end - u32_nal_start;

    return 1;
}

/**
 * @brief   构造并发送一个 RTP 包
 * @param   pst_packetizer 打包器
 * @param   pu8_payload    载荷（含可能的 FU 头）
 * @param   u32_payload    载荷字节数
 * @param   s32_marker     marker 位
 * @param   fn_send        发送回调
 * @param   p_send_ctx     回调上下文
 * @return  0: 成功; -1: 回调失败
 */
/**
 * @brief ★★★ 原子分配一个 twcc 序号
 *
 * ★★ 关键：读 + 递增在 `rtp_twcc_counter_alloc()` 内部的**同一个临界区**
 *    里完成 —— 见 `rtp_twcc_counter.h` 文件头（为什么不能拆两步）。
 *
 * ⚠️ 无分配器时退回本地计数器 —— 那是关卡 9 之前的行为，
 *    在"只有视频、没有音频"时是安全的（单线程访问）。
 *    这条退路保留：① 纯视频场景零改动 ② 单测方便。
 */
uint16_t rtp_packetizer_alloc_twcc_seq(rtp_packetizer_t *pst_packetizer)
{
    if (NULL == pst_packetizer)
    {
        return RTP_EXT_TWCC_SEQ_NONE;
    }

    if (NULL != pst_packetizer->pst_twcc_counter)
    {
        return rtp_twcc_counter_alloc(pst_packetizer->pst_twcc_counter);
    }

    /* ---- 退路：本地计数器（单线程安全）---- */
    {
        uint16_t u16_got = pst_packetizer->u16_twcc_seq;

        pst_packetizer->u16_twcc_seq++;
        return u16_got;
    }
}

static int32_t emit_packet(rtp_packetizer_t *pst_packetizer,
                           const uint8_t *pu8_payload, uint32_t u32_payload,
                           int32_t s32_marker,
                           rtp_send_fn fn_send, void *p_send_ctx)
{
    uint8_t  au8_packet[RTP_MAX_PACKET_BYTES];
    uint32_t u32_offset = 0u;

    if (u32_payload > pst_packetizer->max_payload)
    {
        CAM_LOG("payload too large: %u > %u", u32_payload,
                pst_packetizer->max_payload);
        return -1;
    }

    /* ---- RTP 头 12 字节（RFC 3550 §5.1）---- */
    au8_packet[u32_offset++] = 0x80u;                       /* V=2, P=0, X=0, CC=0 */
    /* M 位 + payload type。
     * ★ PT 不再硬编码 96 —— 它由 SDP 决定：
     *     RTSP 路径     → 默认 96（packetizer_init 填的）
     *     WebRTC 路径   → SDP offer 里的值（实测 Chrome 用 108）
     *   填错 → 浏览器按未知编码丢弃 → 黑屏（ICE/DTLS 全绿）。*/
    au8_packet[u32_offset++] = (uint8_t)((0 != s32_marker ? 0x80u : 0x00u) |
                                         (pst_packetizer->u8_payload_type & 0x7Fu));
    au8_packet[u32_offset++] = (uint8_t)((pst_packetizer->sequence >> 8) & 0xFFu);
    au8_packet[u32_offset++] = (uint8_t)(pst_packetizer->sequence & 0xFFu);
    au8_packet[u32_offset++] = (uint8_t)((pst_packetizer->timestamp >> 24) & 0xFFu);
    au8_packet[u32_offset++] = (uint8_t)((pst_packetizer->timestamp >> 16) & 0xFFu);
    au8_packet[u32_offset++] = (uint8_t)((pst_packetizer->timestamp >> 8) & 0xFFu);
    au8_packet[u32_offset++] = (uint8_t)(pst_packetizer->timestamp & 0xFFu);
    au8_packet[u32_offset++] = (uint8_t)((pst_packetizer->ssrc >> 24) & 0xFFu);
    au8_packet[u32_offset++] = (uint8_t)((pst_packetizer->ssrc >> 16) & 0xFFu);
    au8_packet[u32_offset++] = (uint8_t)((pst_packetizer->ssrc >> 8) & 0xFFu);
    au8_packet[u32_offset++] = (uint8_t)(pst_packetizer->ssrc & 0xFFu);

    /* ================================================================
     * ★★ 关卡 9：transport-cc 头扩展（RFC 8285 one-byte 形式）
     *
     * 【布线格式】以 ID=5、twcc 序号=0x1234 为例：
     *
     *   RTP 头 12 字节（第 0 字节的 X 位置 1）
     *     +0: 0xBE 0xDE      ← 魔数（one-byte 形式）
     *     +2: 0x00 0x01      ← 长度（★ 单位为 4 字节，且不含这 4 字节）
     *     +4: 0x51 0x12 0x34 0x00
     *         ^^   ^^^^^   ^^
     *         |    |       └─ 填充（补齐到 4 字节边界，值 0）
     *         |    └───────── twcc 序号（大端 16 位）
     *         └────────────── 元素头
     *
     * 【元素头的位布局】  (ID << 4) | (数据长度 - 1)
     *   ID=5, 数据长=2  →  (5 << 4) | (2-1) = 0x51
     *   ⚠️ 低 4 位是"长度 - 1"而不是"长度"！写成长度会少读 1 字节。
     *
     * 【为什么长度字段是 1】
     *   1 个元素 = 1(元素头) + 2(数据) = 3 字节
     *   RFC 8285 要求扩展区补齐到 4 字节边界 → 3 + 1(填充) = 4 字节
     *   长度字段 = 4 / 4 = 1
     *
     * ⚠️ ID 必须与 SDP 的 a=extmap 协商一致（实测 Chrome 用 5）。
     *    填错 → 浏览器按错误偏移读扩展 → 拥塞控制完全不工作，
     *    而视频照常播放（这个 bug 极难发现）。
     * ================================================================ */
    if (RTP_EXT_ID_NONE != pst_packetizer->u8_twcc_ext_id)
    {
        /* ================================================================
         * ★★★ 关卡 10：原子分配 twcc 序号
         *
         * ⚠️⚠️ 为什么是"分配"而不是"读当前值 + 事后递增"：
         *
         *   音频线程也会分配同一个序号空间（transport-cc 是 per-transport，
         *   音视频必须共用一个序列）。若写成"读 → 填包头 → 发包 → 递增"，
         *   两个线程会在中间交错 → **拿到同一个号**。
         *   即使给读和递增各加锁也不行 —— 两步之间有 sendto（不能持锁）。
         *
         *   ★ `rtp_twcc_counter_alloc()` 把"读+递增"合成一个原子动作，
         *     取号那一刻号码就已属于本包。详见 rtp_twcc_counter.h。
         * ================================================================ */
        uint16_t u16_twcc = rtp_packetizer_alloc_twcc_seq(pst_packetizer);

        /* ★ 缓存本包用的号 —— 供 on_rtp_packet 里记录 departure 用，
         *   以及给 get_last_twcc_seq() 读。*/
        pst_packetizer->u16_last_alloc_twcc = u16_twcc;

        /* ★ 置 X 位（第 0 字节的 bit 4）—— 忘了这步浏览器会忽略扩展 */
        au8_packet[0] = (uint8_t)(au8_packet[0] | 0x10u);

        au8_packet[u32_offset++] = RTP_EXT_MAGIC_0;
        au8_packet[u32_offset++] = RTP_EXT_MAGIC_1;
        au8_packet[u32_offset++] = 0x00u;   /* 长度高字节 */
        au8_packet[u32_offset++] = 0x01u;   /* 长度低字节 = 1 */

        /* 元素头：(ID << 4) | (数据长度 - 1) */
        au8_packet[u32_offset++] =
            (uint8_t)((pst_packetizer->u8_twcc_ext_id << 4) |
                      (RTP_EXT_TWCC_BYTES - 1u));
        /* twcc 序号（大端 16 位）*/
        au8_packet[u32_offset++] =
            (uint8_t)((u16_twcc >> 8) & 0xFFu);
        au8_packet[u32_offset++] =
            (uint8_t)(u16_twcc & 0xFFu);
        /* ★ 填充 1 字节凑满 4 字节边界（RFC 8285 要求）*/
        au8_packet[u32_offset++] = 0x00u;
    }

    if (0u != u32_payload)
    {
        (void)memcpy(&au8_packet[u32_offset], pu8_payload, (size_t)u32_payload);
        u32_offset += u32_payload;
    }

    /* ★ seq 只在【成功发出】后递增：若回调失败，客户端看到的是
     *   "丢了一个 seq"，比"seq 白涨了但没收到数据"更容易定位。 */
    if (0 != fn_send(p_send_ctx, au8_packet, u32_offset, s32_marker))
    {
        return -1;
    }

    pst_packetizer->sequence++;

    /* ================================================================
     * ⚠️ twcc 序号【不在这里递增】
     *
     *   它已在打包时"分配"过了（分配 = 原子的读+递增，
     *   见 emit_packet 里的说明与 rtp_twcc_counter.h）。
     *
     * ★ 所以"发送失败时序号也已被消耗" —— 这是有意为之：
     *     失败罕见；空洞对 TWCC 语义是正确的（包确实没上线）；
     *     试图"还号"需要额外同步且必然出错。
     *
     * ⚠️ 注意 RTP seq 的语义**不同** ——
     *    它是在**成功之后**才递增（见上面的 fn_send 失败提前 return），
     *    因为 NACK 重传依赖"seq 空间与真实上线包一致"。
     * ================================================================ */

    return 0;
}

/**
 * @brief   发送一个 NAL（自动选择单包或分片）
 * @param   pst_packetizer 打包器
 * @param   pu8_nal        NAL 数据（含 NAL 头）
 * @param   u32_nal_bytes  NAL 字节数
 * @param   s32_is_last   1 = 这是本帧最后一个 NAL
 * @param   fn_send        发送回调
 * @param   p_send_ctx     回调上下文
 * @return  0: 成功; -1: 回调失败
 */
static int32_t emit_nal(rtp_packetizer_t *pst_packetizer,
                        const uint8_t *pu8_nal, uint32_t u32_nal_bytes,
                        int32_t s32_is_last,
                        rtp_send_fn fn_send, void *p_send_ctx)
{
    uint32_t u32_header_bytes = nal_header_bytes(pst_packetizer->is_h265);

    if (u32_nal_bytes < u32_header_bytes)
    {
        /* 空 NAL 或只有半个头：丢弃。真实码流里偶尔出现填充。 */
        return 0;
    }

    /* ---- 情况一：能装进单包 ---- */
    if (u32_nal_bytes <= pst_packetizer->max_payload)
    {
        /* marker 只在最后一个 NAL 置位 */
        return emit_packet(pst_packetizer, pu8_nal, u32_nal_bytes,
                           (0 != s32_is_last) ? 1 : 0, fn_send, p_send_ctx);
    }

    /* ---- 情况二：需要分片 ---- */
    {
        uint8_t  au8_fragment_header[2];
        uint32_t u32_payload_capacity;
        uint32_t u32_offset;

        if (0 != pst_packetizer->is_h265)
        {
            /* ---- H.265 FU（RFC 7798 §4.4.3）----
             * 载荷 = 1 字节 PayloadHdr + 1 字节 FU header + 数据
             *   PayloadHdr: F(1) Type(6) LayerId(6) TID(3)
             *               Type 改成 49(FU)
             *   FU header : S(1) E(1) FuType(6)
             */
            au8_fragment_header[0] = (uint8_t)(
                ((pu8_nal[0] & 0x81u) | (NAL_TYPE_H265_FU << 1)));
            /* FuType 保留原 NAL 类型 */
            au8_fragment_header[1] = (uint8_t)(nal_type_of(pu8_nal, 1) << 1);

            u32_payload_capacity = pst_packetizer->max_payload - 2u;
            u32_offset = 2u;        /* 跳过 H.265 的 2 字节 NAL 头 */
        }
        else
        {
            /* ---- H.264 FU-A（RFC 6184 §5.8）----
             *   FU indicator: F(1) NRI(2) Type(5) = 28
             *   FU header    : S(1) E(1) R(1) Type(5)
             *
             * ★ FU indicator 必须保留原 NAL 的 F + NRI：
             *   固定写 0x1C 会把 nal_ref_idc 清成 0，
             *   解码端重建出的 NAL 头是 0x05 而非 0x65，
             *   于是 IDR 被当作非参考帧 —— I 帧全错，画面糊。
             */
            au8_fragment_header[0] = (uint8_t)((pu8_nal[0] & 0xE0u) |
                                               NAL_TYPE_H264_FU_A);
            au8_fragment_header[1] = (uint8_t)(nal_type_of(pu8_nal, 0));

            u32_payload_capacity = pst_packetizer->max_payload - 2u;
            u32_offset = 1u;        /* ★ 跳过 NAL 头：FU 载荷不含 NAL 头 */
        }

        while (u32_offset < u32_nal_bytes)
        {
            uint8_t  au8_payload[RTP_DEFAULT_MAX_PAYLOAD];
            uint32_t u32_chunk = u32_nal_bytes - u32_offset;
            uint32_t u32_dot = 0u;      /* 在 au8_payload 中的写偏移 */
            uint32_t u32_chunk_end;
            int32_t  s32_is_first;
            int32_t  s32_is_end;

            if (u32_chunk > u32_payload_capacity)
            {
                u32_chunk = u32_payload_capacity;
            }

            u32_chunk_end = u32_offset + u32_chunk;
            s32_is_first  = (u32_offset == u32_header_bytes) ? 1 : 0;
            s32_is_end    = (u32_chunk_end >= u32_nal_bytes) ? 1 : 0;

            au8_payload[u32_dot++] = au8_fragment_header[0];

            /* FU header 的第二字节：S / E 位 + 原 NAL 类型 */
            if (0 != pst_packetizer->is_h265)
            {
                uint32_t u32_fu_type = nal_type_of(pu8_nal, 1);

                au8_payload[u32_dot] = (uint8_t)(u32_fu_type << 1);
                if (0 != s32_is_first)
                {
                    au8_payload[u32_dot] |= 0x80u;
                }
                if (0 != s32_is_end)
                {
                    au8_payload[u32_dot] |= 0x40u;
                }
                u32_dot++;
            }
            else
            {
                au8_payload[u32_dot] = au8_fragment_header[1];
                if (0 != s32_is_first)
                {
                    au8_payload[u32_dot] |= 0x80u;
                }
                if (0 != s32_is_end)
                {
                    au8_payload[u32_dot] |= 0x40u;
                }
                u32_dot++;
            }

            (void)memcpy(&au8_payload[u32_dot], &pu8_nal[u32_offset],
                         (size_t)u32_chunk);
            u32_dot += u32_chunk;

            /* ★ marker 只在"最后一个 NAL 的最后一个分片"置位 */
            if (0 != emit_packet(pst_packetizer, au8_payload, u32_dot,
                                 ((0 != s32_is_last) && (0 != s32_is_end)) ? 1 : 0,
                                 fn_send, p_send_ctx))
            {
                return -1;
            }

            u32_offset = u32_chunk_end;
        }
    }

    return 0;
}

/* ================================================================
 * 对外接口
 * ================================================================ */

int32_t rtp_packetizer_init(rtp_packetizer_t *pst_packetizer, uint32_t u32_ssrc,
                            int32_t s32_is_h265)
{
    if (NULL == pst_packetizer)
    {
        CAM_LOG("invalid params: pst_packetizer is NULL");
        return -1;
    }

    (void)memset(pst_packetizer, 0, sizeof(*pst_packetizer));

    pst_packetizer->is_h265     = (0 != s32_is_h265) ? 1 : 0;
    pst_packetizer->max_payload = RTP_DEFAULT_MAX_PAYLOAD;

    /* ★ 默认 PT=96（RTSP 惯例）。
     *   WebRTC 路径必须用 rtp_packetizer_set_payload_type() 覆盖成
     *   SDP offer 里的值 —— 实测 Chrome 用 108，不是 96。*/
    pst_packetizer->u8_payload_type = RTP_DEFAULT_PAYLOAD_TYPE;

    /* ★ 关卡 9：transport-cc 头扩展【默认关闭】。
     *
     *   理由：RTSP 路径用不到（它对端是 VLC/ffplay，不认 transport-cc），
     *   带上扩展反而白白多 8 字节/包（在 4Mbps 下约 0.7% 开销）。
     *
     *   WebRTC 路径由 webrtc_session 用 rtp_packetizer_set_twcc_ext_id()
     *   按 SDP offer 协商出的 ID 启用。*/
    pst_packetizer->u8_twcc_ext_id = RTP_EXT_ID_NONE;
    pst_packetizer->u16_twcc_seq   = 0u;
    pst_packetizer->pst_twcc_counter = NULL;    /* ★ 共享分配器待注入 */
    pst_packetizer->u16_last_alloc_twcc = RTP_EXT_TWCC_SEQ_NONE;

    /* ★ 合成时钟默认按 30fps 走，调用方可用 set_fps 覆盖。
     *   不在这里随机化 timestamp —— 实时流的首帧必须是 0，
     *   才能与 PLAY 响应里 RTP-Info 声明的 rtptime 对上。
     *   （RFC 3550 的随机初值建议是针对"一次性会话"的，
     *     而这里每帧的时间戳本身就暴露不了流的时长。）*/
    pst_packetizer->fps         = RTP_DEFAULT_FPS;
    pst_packetizer->frame_count = 0u;
    pst_packetizer->timestamp   = 0u;

    /* ★ seq 应取随机初值（RFC 3550 §5.1 的推荐做法）：
     *   固定初值会让观察者从 seq 推断出流的启动顺序与时长。
     *   seq 与 timestamp 不同 —— seq 不参与客户端的 NPT 换算，
     *   随机化它不影响时间轴正确性。
     *
     * ⚠️⚠️ 原实现是 `random_seed = (uint32_t)(uintptr_t)pst_packetizer ^ 0x5A5A5A5A`
     *     —— **这是错的，实测可证明**：
     *
     *   ① 打包器对象在 `webrtc_session_t` 里（内嵌结构体），
     *      而会话是 `calloc` 分配的 → 每次重启进程，堆地址**完全相同**
     *      → 算出同一个 seq。
     *   ② 实测（连续创建 3 次）：指针 = `0x55d1535f62a0`（三次一样）
     *      → seq = **14586**（三次一样）
     *   ③ 板子上跨进程重启也一致：`ssrc=0x5C3D20B7 seq=20994` /
     *      `ssrc=0x4FDDEF64 seq=20994` —— ssrc 变了而 **seq 没变**，
     *      因为 ssrc 里混入了随机化的时间戳，而 seq 只取指针低位。
     *
     *   ★ 根因：**指针地址不是随机数，它是一个可预测的、
     *     在同一二进制+同一启动路径下会重复的值**。
     *     用它当"随机种子" = "随机化"完全没有发生。
     *
     *   ★ 危害：seq 可预测 → 攻击者能推断"这个流是第几次启动"，
     *     也能更精确地构造 RTP 注入/重放（配合 RTCP 反馈）。
     *     这正是 RFC 3550 §5.1 要求随机化的**原始动机**。
     *
     * ⚠️ 还**顺带解释了一个真实故障**：多个会话拿到**同一个初值**
     *     → 序号区间重叠 → 旧客户端的残留 NACK 会被新会话"当成自己的"
     *     去查重传缓冲（且查不到，因为已被 reset）→
     *     表现为启动瞬间一批 100% 未命中（实测 1789 次）。
     *     序号彻底随机化后，这种跨会话的"序号碰撞"概率降到 1/65536。
     *
     * ★ 正确做法：用真正的熵源。
     *   `getrandom()` 是 Linux 的专用系统调用（无 fd、不消耗 fd、
     *   失败时返回 -1）。失败则退回 `time ^ clock` —— 不完美，
     *   但**远好于指针**（至少跨重启会变）。
     *   ⚠️ 不用 `rand()`：它需要先 seed，而 seed 的来源还是同样的问题。*/
    {
        uint32_t u32_rand = 0u;

        if (4u != (uint32_t)syscall(SYS_getrandom, &u32_rand,
                                    sizeof(u32_rand), 0u))
        {
            /* 退回：时间 + 时钟周期（两者都随运行环境变化）*/
            struct timespec st_ts;

            (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);
            u32_rand = (uint32_t)((uint64_t)st_ts.tv_sec * 1000000007ULL +
                                  (uint64_t)st_ts.tv_nsec) ^
                       (uint32_t)getpid();
        }

        pst_packetizer->random_seed = u32_rand;
        pst_packetizer->sequence    = (uint16_t)(u32_rand & 0xFFFFu);

        /* ★ 顺带：twcc 序号也应该从随机值起步 ——
         *   同理（避免跨会话碰撞）。它只用于 transport-cc 反馈配对，
         *   初值随意，只要每会话不同即可。*/
        pst_packetizer->u16_twcc_seq = (uint16_t)((u32_rand >> 16) & 0xFFFFu);
    }

    if (0u != u32_ssrc)
    {
        pst_packetizer->ssrc = u32_ssrc;
    }
    else
    {
        /* 用一个简单但足够分散的混合，避免多客户端得到相同 SSRC */
        uint32_t u32_mix = pst_packetizer->random_seed;

        u32_mix ^= (u32_mix << 13);
        u32_mix ^= (u32_mix >> 17);
        u32_mix ^= (u32_mix << 5);

        pst_packetizer->ssrc = (0u != u32_mix) ? u32_mix : 0x12345678u;
    }

    CAM_LOG("initialized: ssrc=0x%08X seq=%u h265=%d max_payload=%u fps=%u pt=%u",
            pst_packetizer->ssrc, pst_packetizer->sequence,
            pst_packetizer->is_h265, pst_packetizer->max_payload,
            pst_packetizer->fps, (unsigned)pst_packetizer->u8_payload_type);

    return 0;
}

int32_t rtp_packetizer_set_payload_type(rtp_packetizer_t *pst_packetizer,
                                         uint8_t u8_payload_type)
{
    if (NULL == pst_packetizer)
    {
        return -1;
    }

    /* ★ PT 只有 7 位（0~127）—— 高位的 M 位是 marker 标志，不属 PT。
     *   传入 96~127 是动态类型（RFC 3551 的约定）。*/
    if (u8_payload_type > 127u)
    {
        CAM_LOG("invalid payload type %u (must be 0..127)",
                (unsigned)u8_payload_type);
        return -1;
    }

    pst_packetizer->u8_payload_type = u8_payload_type;

    return 0;
}

int32_t rtp_packetizer_set_twcc_ext_id(rtp_packetizer_t *pst_packetizer,
                                       uint8_t u8_ext_id)
{
    if (NULL == pst_packetizer)
    {
        return -1;
    }

    /* ================================================================
     * ★★ ID 的合法范围是 1~14（RFC 8285 §4.2）
     *
     *   为什么不能是 0 或 15：
     *     0  → 保留为"填充元素"的 ID（表示"跳过这个元素"）
     *     15 → 保留为"这是个 two-byte 元素头"的标志
     *
     *   ⚠️ 填 15 会让浏览器按 two-byte 格式解析 → 把我们的数据
     *      当成长度字段 → 读到垃圾或越界。所以必须拦住。
     *
     *   ★ 传 0 = 关闭（合法）。
     * ================================================================ */
    if (15u == u8_ext_id)
    {
        CAM_LOG("invalid twcc ext id 15 (reserved for two-byte form)");
        return -1;
    }

    pst_packetizer->u8_twcc_ext_id = u8_ext_id;

    /* 换 ID 时把序号清零 —— 否则接收侧会把新链路的序号
     * 与旧链路的混在一起算延迟（产生巨大的假梯度）。*/
    pst_packetizer->u16_twcc_seq = 0u;

    return 0;
}

uint16_t rtp_packetizer_get_last_twcc_seq(
    const rtp_packetizer_t *pst_packetizer)
{
    /* ⚠️ 未启用 twcc 时返回 0xFFFF（明确的"不可用"标记）——
     *   不能返回 0，因为 0 是个**合法的** twcc 序号
     *   （启用后第一个包就是 0）。
     *   ★ 返回 0 会让调用方把"未启用"误当成"序号 0"，
     *     于是往发送记录表里塞一条永远查不中的记录。*/
    if ((NULL == pst_packetizer) ||
        (RTP_EXT_ID_NONE == pst_packetizer->u8_twcc_ext_id))
    {
        return 0xFFFFu;
    }

    /* ★ 返回打包时缓存的号（本包实际用的），不是"下一个" */
    return pst_packetizer->u16_last_alloc_twcc;
}

int32_t rtp_packetizer_set_twcc_counter(rtp_packetizer_t *pst_packetizer,
                                       rtp_twcc_counter_t *pst_counter)
{
    if ((NULL == pst_packetizer) || (NULL == pst_counter))
    {
        return -1;
    }

    pst_packetizer->pst_twcc_counter = pst_counter;
    return 0;
}

uint16_t rtp_packet_extract_twcc_seq(const uint8_t *pu8_packet,
                                     uint32_t u32_len)
{
    uint8_t  u8_cc;
    uint32_t u32_hdr;
    uint32_t u32_ext_len;

    if ((NULL == pu8_packet) || (u32_len < (RTP_HEADER_BYTES + 4u)))
    {
        return 0xFFFFu;
    }

    /* ---- ① X 位（第 0 字节 bit4）必须为 1，否则没有扩展头 ---- */
    if (0u == (pu8_packet[0] & 0x10u))
    {
        return 0xFFFFu;
    }

    /* ---- ② 算出 RTP 头的实际长度（CSRC 会占 4 字节/个）----
     * ★ 我们的包没有 CSRC（cc 恒 0），但不能假设 ——
     *   万一将来加了 CSRC，固定偏移就会读错。*/
    u8_cc  = (uint8_t)(pu8_packet[0] & 0x0Fu);
    u32_hdr = RTP_HEADER_BYTES + ((uint32_t)u8_cc * 4u);

    if ((u32_hdr + 4u) > u32_len)
    {
        return 0xFFFFu;
    }

    /* ---- ③ 校验扩展头魔数（必须是 one-byte 形式）---- */
    if ((RTP_EXT_MAGIC_0 != pu8_packet[u32_hdr]) ||
        (RTP_EXT_MAGIC_1 != pu8_packet[u32_hdr + 1u]))
    {
        return 0xFFFFu;
    }

    /* ---- ④ 扩展数据长度（单位 4 字节，不含 4 字节头）---- */
    u32_ext_len = ((uint32_t)pu8_packet[u32_hdr + 2u] << 8) |
                  (uint32_t)pu8_packet[u32_hdr + 3u];
    u32_ext_len *= 4u;

    if ((u32_hdr + 4u + u32_ext_len) > u32_len)
    {
        return 0xFFFFu;
    }

    /* ---- ⑤ 遍历扩展元素，找 twcc 序号 ----
     *
     * 元素格式（RFC 8285 §4.2 one-byte）：
     *   元素头 1 字节：(ID << 4) | (数据长度 - 1)
     *   ⚠️ ID=0 是"填充"（跳过 1 字节），ID=15 是保留（异常）。
     *
     * ★ 我们只会写**一个**元素（twcc），所以理论上第一个元素就是它。
     *   但按规范遍历更稳妥（将来若加别的扩展仍能工作）。*/
    {
        uint32_t u32_pos = u32_hdr + 4u;
        uint32_t u32_end = u32_hdr + 4u + u32_ext_len;

        while ((u32_pos + 1u) <= u32_end)
        {
            uint8_t u8_hdr = pu8_packet[u32_pos];
            uint8_t u8_id  = (uint8_t)(u8_hdr >> 4);
            uint32_t u32_dlen = (uint32_t)(u8_hdr & 0x0Fu) + 1u;

            if (0u == u8_id)
            {
                u32_pos++;      /* 填充，跳过 1 字节 */
                continue;
            }

            if (15u == u8_id)
            {
                return 0xFFFFu; /* 保留值 → 格式异常，放弃 */
            }

            /* ★ twcc 的数据长度是 2 字节（大端序号）*/
            if (2u == u32_dlen)
            {
                if ((u32_pos + 1u + 2u) > u32_end)
                {
                    return 0xFFFFu;
                }

                return (uint16_t)(((uint16_t)pu8_packet[u32_pos + 1u] << 8) |
                                  (uint16_t)pu8_packet[u32_pos + 2u]);
            }

            u32_pos += 1u + u32_dlen;
        }
    }

    return 0xFFFFu;
}

uint8_t rtp_parse_twcc_ext_id(const char *psz_extmap_line)
{
    const char *psz_colon;
    const char *psz_space;
    uint32_t    u32_id = 0u;
    int32_t     b_is_twcc = 0;

    if (NULL == psz_extmap_line)
    {
        return RTP_EXT_ID_NONE;
    }

    /* ---- 必须以 "a=extmap:" 开头 ---- */
    if (0 != strncmp(psz_extmap_line, "a=extmap:", 9u))
    {
        return RTP_EXT_ID_NONE;
    }

    psz_colon = psz_extmap_line + 9;

    /* ---- 先确认是 transport-cc 行（★ 两种 URI 都要认）----
     *
     * ★ 为什么有两种：
     *   · `urn:ietf:params:rtp-hdrext:transport-wide-cc` 是最终注册的正式 URI
     *   · `http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01`
     *     是 draft 期的 URI —— **Chrome 至今仍在用这个**
     *
     * ⚠️ 只认正式 URI 的话，Chrome 的 offer 会被漏掉 →
     *    拿不到扩展 ID → 拥塞控制静默失效。*/
    if (NULL != strstr(psz_extmap_line, "transport-wide-cc"))
    {
        b_is_twcc = 1;
    }
    else if (NULL != strstr(psz_extmap_line, "transport-cc"))
    {
        /* 宽松匹配：某些实现会简写 */
        b_is_twcc = 1;
    }

    if (0 == b_is_twcc)
    {
        return RTP_EXT_ID_NONE;
    }

    /* ---- 解析 ID（"a=extmap:<id> <uri>" 里 id 是空格前的数字）---- */
    psz_space = strchr(psz_colon, ' ');
    if (NULL == psz_space)
    {
        return RTP_EXT_ID_NONE;     /* 没有 URI 部分，格式不对 */
    }

    /* 逐字符解析数字（不用 atoi —— 它遇到非数字会静默返回 0，
     * 而 0 在我们的语义里是"有效但表示关闭"，会掩盖格式错误）*/
    while (psz_colon < psz_space)
    {
        if ((*psz_colon < '0') || (*psz_colon > '9'))
        {
            return RTP_EXT_ID_NONE;     /* 非数字 → 格式不对 */
        }

        u32_id = (u32_id * 10u) + (uint32_t)(*psz_colon - '0');
        psz_colon++;
    }

    /* 合法范围 1~14（与 set_twcc_ext_id 的约束一致）*/
    if ((u32_id < 1u) || (u32_id > 14u))
    {
        return RTP_EXT_ID_NONE;
    }

    return (uint8_t)u32_id;
}

int32_t rtp_packetizer_set_fps(rtp_packetizer_t *pst_packetizer,
                               uint32_t u32_fps)
{
    if (NULL == pst_packetizer)
    {
        CAM_LOG("invalid params: pst_packetizer is NULL");
        return -1;
    }

    if (0u == u32_fps)
    {
        CAM_LOG("invalid fps: 0");
        return -1;
    }

    pst_packetizer->fps = u32_fps;

    return 0;
}

void rtp_packetizer_restart(rtp_packetizer_t *pst_packetizer)
{
    if (NULL == pst_packetizer)
    {
        return;
    }

    pst_packetizer->timestamp   = 0u;
    pst_packetizer->frame_count = 0u;
    pst_packetizer->last_pts_us = 0u;

    /* ★ seq 也归零：PLAY 响应里的 RTP-Info 要声明 seq，
     *   两者必须一致（见 rtsp_server handle_play）。*/
    pst_packetizer->sequence = 0u;

    return;
}

int32_t rtp_packetizer_advance_timestamp(rtp_packetizer_t *pst_packetizer)
{
    if (NULL == pst_packetizer)
    {
        CAM_LOG("invalid params: pst_packetizer is NULL");
        return -1;
    }

    if (0u == pst_packetizer->fps)
    {
        CAM_LOG("fps not set, call rtp_packetizer_set_fps() first");
        return -1;
    }

    /* ★★ 回退方案：只有帧源拿不到 PTS 时才用。正常路径是
     *   set_timestamp(采集 PTS 相对首帧的累计值)。
     *   本函数只数"发出去的帧"，丢帧会让时间轴压缩 —— 详见头文件。*/

    /* ★ 步长按 (帧号 × 时钟) / 帧率 整体计算，而不是
     *   timestamp += 90000/fps：后者对不能整除的帧率会截断，
     *   误差随帧数线性累积（例如 7fps：12857.14 → 12857，
     *   跑 1 小时偏 4 秒）。整体计算则只有 ±1 刻度的舍入误差，
     *   且永不累积。*/
    pst_packetizer->frame_count++;
    pst_packetizer->timestamp =
        (uint32_t)((pst_packetizer->frame_count * (uint64_t)RTP_CLOCK_HZ) /
                   (uint64_t)pst_packetizer->fps);

    return 0;
}

int32_t rtp_packetizer_set_timestamp(rtp_packetizer_t *pst_packetizer,
                                     uint64_t u64_pts_us)
{
    if (NULL == pst_packetizer)
    {
        CAM_LOG("invalid params: pst_packetizer is NULL");
        return -1;
    }

    /* ★ 只在变化时更新：同一帧的多个分片必须共用同一时间戳，
     *   否则解码器无法把它们归为一帧。 */
    if (u64_pts_us != pst_packetizer->last_pts_us)
    {
        /* ★★ 单调性保护：PTS 【倒退】时保持上一个时间戳。
         *
         *  ⚠️ 为什么需要：RTP 时间戳倒退会让接收端的 jitter buffer
         *     判定为"乱序/重放"，后果比偏移更严重 ——
         *     可能直接丢弃或重建时间轴。
         *
         *  正常情况（同一路 V4L2 采集）PTS 严格递增，
         *  但下面两种情形会让它倒退：
         *    · 采集重新开始 / 换分辨率后 buffer 时间戳基准重置
         *    · 多路源混流时的时序交错
         *
         *  ★ 这里只"卡住"不"修正"：保持上一个值，让时间轴原地停一拍。
         *    这比倒退好得多（接收端最多是重复时间戳，不会反向）。
         *  ⚠️ 刻意【不刷日志】—— 正常运行时每帧都会打的话会淹没真正的错误；
         *     若将来发现真有问题，应该加计数器而不是刷日志。*/
        if (u64_pts_us > pst_packetizer->last_pts_us)
        {
            /* 微秒 → 90kHz：ts = us * 90000 / 1000000 = us * 9 / 100
             * ★ 先乘后除，避免精度损失；us 最大约 2^44，*9 不会溢出 uint64 */
            pst_packetizer->timestamp   =
                (uint32_t)((u64_pts_us * 9u) / 100u);
            pst_packetizer->last_pts_us = u64_pts_us;
        }
    }

    return 0;
}

int32_t rtp_packetize_frame(rtp_packetizer_t *pst_packetizer,
                            const uint8_t *pu8_annexb, uint32_t u32_size,
                            rtp_send_fn fn_send, void *p_send_ctx)
{
    uint32_t u32_search_from = 0u;
    uint32_t u32_nal_offset = 0u;
    uint32_t u32_nal_bytes  = 0u;
    uint32_t u32_next_offset = 0u;
    int32_t  s32_packet_count = 0;

    if ((NULL == pst_packetizer) || (NULL == pu8_annexb) ||
        (0u == u32_size) || (NULL == fn_send))
    {
        CAM_LOG("invalid params: pktz=%p, data=%p, size=%u, send=%p",
                (void *)pst_packetizer, (const void *)pu8_annexb, u32_size,
                (void *)fn_send);
        return -1;
    }

    /* 逐个 NAL：找到当前 NAL 后，先探测【下一个】NAL 是否存在 ——
     * 它的存在与否就是"当前 NAL 是不是最后一个"的答案。
     * 这样一遍扫描即可决定 marker，无需预先统计 NAL 个数。 */
    while (0 != next_nal(pu8_annexb, u32_size, u32_search_from,
                         pst_packetizer->is_h265,
                         &u32_nal_offset, &u32_nal_bytes))
    {
        uint32_t u32_hdr_bytes = nal_header_bytes(pst_packetizer->is_h265);
        int32_t  s32_is_last;

        u32_next_offset = u32_nal_offset + u32_nal_bytes;

        /* 判断是否最后一个：从本 NAL 结束后再找一个，看有没有 */
        {
            uint32_t u32_probe_offset = 0u;
            uint32_t u32_probe_bytes  = 0u;

            s32_is_last = (0 == next_nal(pu8_annexb, u32_size, u32_next_offset,
                                         pst_packetizer->is_h265,
                                         &u32_probe_offset, &u32_probe_bytes))
                        ? 1 : 0;
        }

        if (u32_nal_bytes < u32_hdr_bytes)
        {
            /* NAL 太短（只有部分头），跳过 */
            u32_search_from = u32_next_offset;
            continue;
        }

        {
            int32_t s32_emit_ret;

            s32_emit_ret = emit_nal(pst_packetizer, &pu8_annexb[u32_nal_offset],
                                    u32_nal_bytes, s32_is_last,
                                    fn_send, p_send_ctx);
            if (0 != s32_emit_ret)
            {
                return -2;      /* 回调返回失败，让调用方断开该客户端 */
            }

            /* 按实际切出的包数累加（emit_nal 内部不回报包数，
             * 这里粗略以"至少 1 包"计，精确值对调用方无意义） */
            s32_packet_count++;
        }

        u32_search_from = u32_next_offset;
    }

    if (0 == s32_packet_count)
    {
        CAM_LOG("no valid NAL found in %u bytes (all padding?)", u32_size);
        return 0;
    }

    return s32_packet_count;
}

int32_t rtp_extract_sps_pps(const uint8_t *pu8_annexb, uint32_t u32_size,
                            uint8_t *pu8_sps, uint32_t *pu32_sps_len,
                            uint8_t *pu8_pps, uint32_t *pu32_pps_len)
{
    uint32_t u32_search_from = 0u;
    uint32_t u32_nal_offset = 0u;
    uint32_t u32_nal_bytes  = 0u;
    uint32_t u32_sps_found = 0u;
    uint32_t u32_pps_found = 0u;

    if ((NULL == pu8_annexb) || (0u == u32_size))
    {
        CAM_LOG("invalid params: data=%p, size=%u",
                (const void *)pu8_annexb, u32_size);
        return -1;
    }

    while (0 != next_nal(pu8_annexb, u32_size, u32_search_from, 0,
                         &u32_nal_offset, &u32_nal_bytes))
    {
        uint32_t u32_type;

        if (u32_nal_bytes < 1u)
        {
            u32_search_from = u32_nal_offset + 1u;
            continue;
        }

        u32_type = nal_type_of(&pu8_annexb[u32_nal_offset], 0);

        if ((NAL_TYPE_H264_SPS == u32_type) &&
            (NULL != pu8_sps) && (NULL != pu32_sps_len) &&
            (u32_nal_bytes <= *pu32_sps_len))
        {
            (void)memcpy(pu8_sps, &pu8_annexb[u32_nal_offset],
                         (size_t)u32_nal_bytes);
            *pu32_sps_len = u32_nal_bytes;
            u32_sps_found = 1u;
        }
        else if ((NAL_TYPE_H264_PPS == u32_type) &&
                 (NULL != pu8_pps) && (NULL != pu32_pps_len) &&
                 (u32_nal_bytes <= *pu32_pps_len))
        {
            (void)memcpy(pu8_pps, &pu8_annexb[u32_nal_offset],
                         (size_t)u32_nal_bytes);
            *pu32_pps_len = u32_nal_bytes;
            u32_pps_found = 1u;
        }

        u32_search_from = u32_nal_offset + u32_nal_bytes;
    }

    if ((0u == u32_sps_found) || (0u == u32_pps_found))
    {
        return -2;      /* 本帧不含参数集（正常：只有关键帧才带）*/
    }

    return 0;
}

int32_t rtp_contains_idr(const uint8_t *pu8_annexb, uint32_t u32_size,
                         int32_t s32_is_h265)
{
    uint32_t u32_search_from = 0u;
    uint32_t u32_nal_offset = 0u;
    uint32_t u32_nal_bytes  = 0u;

    if ((NULL == pu8_annexb) || (0u == u32_size))
    {
        CAM_LOG("invalid params: data=%p, size=%u",
                (const void *)pu8_annexb, u32_size);
        return 0;
    }

    while (0 != next_nal(pu8_annexb, u32_size, u32_search_from, s32_is_h265,
                         &u32_nal_offset, &u32_nal_bytes))
    {
        uint32_t u32_type;

        if (u32_nal_bytes < nal_header_bytes(s32_is_h265))
        {
            u32_search_from = u32_nal_offset + 1u;
            continue;
        }

        u32_type = nal_type_of(&pu8_annexb[u32_nal_offset], s32_is_h265);

        if (0 != s32_is_h265)
        {
            if ((NAL_TYPE_H265_IDR_W_RADL == u32_type) ||
                (NAL_TYPE_H265_IDR_N_LP == u32_type))
            {
                return 1;
            }
        }
        else
        {
            if (NAL_TYPE_H264_IDR == u32_type)
            {
                return 1;
            }
        }

        u32_search_from = u32_nal_offset + u32_nal_bytes;
    }

    return 0;
}
