/**
 * @file    twcc_feedback.c
 * @brief   TWCC 反馈解析实现（draft-holmer FMT=15）
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== 逐行对照参考实现 ====================
 *
 *   权威参考：pion/rtcp `transport_layer_cc.go` 的 `Unmarshal()`
 *   （已逐条核对，下面的注释标出了每个易错点的出处）
 *
 * ==================== 位域布局（★ 全部按"从 MSB 数"）====================
 *
 *   本文件的 `get_bits(u16_val, start, len)` 语义与 pion 的
 *   `getNBitsFromByte(byte, start, len)` 一致：**start 从最高位数起**。
 *
 *   | 字段 | 位（从 MSB）| 提取式 |
 *   |---|---|---|
 *   | chunk 类型 T | bit 0 | `(b0 >> 7) & 0x01` |
 *   | RunLength 的 S | bits 1-2 | `(b0 >> 5) & 0x03` |
 *   | RunLength 的长度 | bits 3-7 + b1 | `((b0 & 0x1F) << 8) \| b1` |
 *   | StatusVector 的 S | bit 1 | `(b0 >> 6) & 0x01` |
 *   | StatusVector 的符号 | bits 2-15 | 见 sv_symbol_at() |
 *
 *   ⚠️⚠️ **最容易错的两处**：
 *
 *   ① **RunLength 的长度跨字节**：高 5 位在 b0 的低 5 位，
 *      低 8 位是 b1。写成 `b0 & 0x1F` 会漏掉 b1（长度小了 256 倍）。
 *
 *   ② **只有 SMALL_DELTA / LARGE_DELTA 消费 delta 字节**：
 *      NOT_RECEIVED 和 RESERVED 【不消费】。
 *      搞错 → delta 指针错位 → 之后所有包的到达时刻全错 →
 *      延迟梯度全错 → 拥塞控制做出完全相反的决策。
 *      （而视频照常播放，只是码率调节失灵 —— 极难发现）
 */

#include "twcc_feedback.h"

#include <stdio.h>
#include <string.h>

/* ============================ 内部工具 ============================ */

/** 读大端 16 位 */
static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

/** 读大端 24 位（reference time 用）*/
static uint32_t be24(const uint8_t *p)
{
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
}

/**
 * @brief 从一个 16 位值里取连续的位（★ 从 MSB 数起）
 *
 * @param u16_val 16 位值（已按大端组装好）
 * @param u32_start 起始位（0 = 最高位）
 * @param u32_len   位数
 *
 * @note ★ 与 pion 的 getNBitsFromByte 语义一致。
 *          单独抽出这个函数是为了让"从 MSB 数"这件事只写一次 ——
 *          位运算散落在各处是这类解析器的头号 bug 来源。
 */
static uint32_t get_bits(uint16_t u16_val, uint32_t u32_start, uint32_t u32_len)
{
    uint32_t u32_shift = 16u - u32_start - u32_len;

    return ((uint32_t)u16_val >> u32_shift) & ((1u << u32_len) - 1u);
}

/**
 * @brief 取 StatusVector 里第 idx 个符号（★ 支持 1 位/2 位两种符号宽度）
 *
 * @param u16_chunk   chunk 的 16 位大端值
 * @param u32_idx     符号下标（从 0 起）
 * @param u32_bits    每符号位数（1 或 2）
 *
 * @return 符号值
 *
 * @note 【位布局推导】
 *         chunk 共 16 位 = 1(type) + 1(S) + 14(数据)
 *         数据从 bit 2 开始。
 *         2 位符号：7 个，占 bits 2..15
 *         1 位符号：14 个，占 bits 2..15
 *
 *         ★ 所以两种情况下"数据区起点"都是 bit 2，
 *           只是每个符号的宽度不同 —— 这让同一个函数能处理两者。
 */
static uint32_t sv_symbol_at(uint16_t u16_chunk, uint32_t u32_idx,
                             uint32_t u32_bits)
{
    return get_bits(u16_chunk, 2u + (u32_idx * u32_bits), u32_bits);
}

/* ============================ 解析 ============================ */

int32_t twcc_feedback_parse(const uint8_t *pu8_data, uint32_t u32_len,
                            twcc_feedback_t *pst_out)
{
    uint32_t u32_total;         /* RTCP 声称的总长 */
    uint32_t u32_chunk_pos;
    uint32_t u32_delta_pos;
    uint16_t u16_processed = 0u;
    uint16_t u16_base_seq;
    uint16_t u16_status_count;
    uint32_t u32_i;

    if ((NULL == pu8_data) || (NULL == pst_out))
    {
        return -1;
    }

    if (u32_len < TWCC_HEADER_BYTES)
    {
        return -1;
    }

    /* ---- 校验 RTCP 头：必须是 RTPFB + FMT=15 ---- */
    {
        uint8_t u8_ver = (uint8_t)(pu8_data[0] >> 6);
        uint8_t u8_fmt = (uint8_t)(pu8_data[0] & 0x1Fu);
        uint8_t u8_pt  = pu8_data[1];
        uint32_t u32_claimed;

        if (2u != u8_ver)
        {
            return -1;
        }

        if ((TWCC_RTCP_PT != u8_pt) || (TWCC_RTCP_FMT != u8_fmt))
        {
            /* ★ 不是 TWCC —— 调用方应忽略（可能是 NACK/PLI 等）*/
            return -1;
        }

        /* ★★ length 字段 = 字数 - 1 → 总字节 = (length + 1) × 4
         *    （这个坑在关卡 7 的 rtcp_packet.c 里已经踩过一次）*/
        u32_claimed = ((uint32_t)be16(&pu8_data[2]) + 1u) * 4u;

        if ((u32_claimed < TWCC_HEADER_BYTES) || (u32_claimed > u32_len))
        {
            return -1;      /* 声称的长度不可信 */
        }

        u32_total = u32_claimed;
    }

    memset(pst_out, 0, sizeof(*pst_out));

    /* ---- 固定头字段 ---- */
    pst_out->u32_sender_ssrc = ((uint32_t)pu8_data[4] << 24) |
                               ((uint32_t)pu8_data[5] << 16) |
                               ((uint32_t)pu8_data[6] << 8) |
                               (uint32_t)pu8_data[7];

    pst_out->u32_media_ssrc  = ((uint32_t)pu8_data[8] << 24) |
                               ((uint32_t)pu8_data[9] << 16) |
                               ((uint32_t)pu8_data[10] << 8) |
                               (uint32_t)pu8_data[11];

    u16_base_seq     = be16(&pu8_data[12]);
    u16_status_count = be16(&pu8_data[14]);

    pst_out->u16_base_seq     = u16_base_seq;
    pst_out->u16_status_count = u16_status_count;

    /* ★ reference time 是 24 位，单位 64ms —— 乘回微秒：
     *     64ms = 64000µs
     *   ⚠️ 用 int64 存（24 位 × 64000 ≈ 1.07e12，超过 uint32）*/
    pst_out->s64_reference_us =
        (int64_t)be24(&pu8_data[16]) * 64000;

    pst_out->u32_fb_count = pu8_data[19];

    if (0u == u16_status_count)
    {
        /* ★ 没有包状态是合法的（"本周期没收到东西"）——
         *   不是错误，直接返回成功。*/
        return 0;
    }

    /* ================================================================
     * 第一遍：遍历 chunk，为每个包确定 status
     *
     * 同时按顺序记录"哪些包需要 delta"（供第二遍消费）——
     * 这样第二遍不用重新解析 chunk。
     * ================================================================ */
    u32_chunk_pos = TWCC_HEADER_BYTES;

    while (u16_processed < u16_status_count)
    {
        uint16_t u16_chunk;
        uint32_t u32_type;

        /* ★ chunk 是 2 字节，且不能越过包尾 */
        if ((u32_chunk_pos + 2u) > u32_total)
        {
            /* 数据不够但还声称有包 —— 格式异常。
             * ★ 返回 0（已解析的部分有效）而不是 -1：
             *   前几个 chunk 的信息仍然有用。*/
            pst_out->u32_truncated = 1u;
            break;
        }

        u16_chunk = be16(&pu8_data[u32_chunk_pos]);
        u32_type  = get_bits(u16_chunk, 0u, 1u);    /* MSB */

        if (0u == u32_type)
        {
            /* ============================================
             * Run Length（T=0）
             *
             *   bit0    = 0（类型）
             *   bits1-2 = S（包状态符号，重复 run_length 次）
             *   bits3-7 = 长度的【高 5 位】
             *   byte1   = 长度的【低 8 位】
             * ============================================ */
            uint32_t u32_symbol = get_bits(u16_chunk, 1u, 2u);
            uint32_t u32_run    = get_bits(u16_chunk, 3u, 5u) << 8;
            uint16_t u16_take;

            u32_run |= (uint32_t)pu8_data[u32_chunk_pos + 1u];

            /* ★ 取 min(run, 剩余包数) ——
             *   chunk 可能声称跑 14 个但只剩 3 个包，
             *   不取 min 会多展开出包（污染统计）。*/
            u16_take = (uint16_t)((u32_run < (uint32_t)(u16_status_count -
                                                        u16_processed))
                                      ? u32_run
                                      : (uint16_t)(u16_status_count -
                                                   u16_processed));

            for (u32_i = 0u; u32_i < u16_take; u32_i++)
            {
                if (pst_out->u32_packet_count >= TWCC_MAX_PACKETS)
                {
                    pst_out->u32_truncated = 1u;
                    break;
                }

                {
                    twcc_packet_status_t *pst_pk =
                        &pst_out->ast_packets[pst_out->u32_packet_count];

                    pst_pk->u16_seq  = (uint16_t)(u16_base_seq +
                                                  u16_processed + u32_i);
                    pst_pk->u8_status = (uint8_t)u32_symbol;
                    pst_pk->b_received =
                        ((TWCC_STATUS_SMALL_DELTA == u32_symbol) ||
                         (TWCC_STATUS_LARGE_DELTA == u32_symbol)) ? 1 : 0;

                    pst_out->u32_packet_count++;
                    if (0 != pst_pk->b_received)
                    {
                        pst_out->u32_recv_count++;
                    }
                    else
                    {
                        pst_out->u32_lost_count++;
                    }
                }
            }

            u16_processed = (uint16_t)(u16_processed + u16_take);
        }
        else
        {
            /* ============================================
             * Status Vector（T=1）
             *
             *   bit0    = 1（类型）
             *   bit1    = S（符号宽度：0 = 1 位，1 = 2 位）
             *   bits2.. = 符号列表
             *
             *   1 位符号 → 14 个符号：0=没收到, 1=收到(small delta)
             *   2 位符号 → 7 个符号：0=没收到, 1=small, 2=large, 3=保留
             *
             * ⚠️ 1 位模式下【没有 large delta】——
             *    所以收到的一定是 small delta（1 字节）。
             * ============================================ */
            uint32_t u32_sym_size = get_bits(u16_chunk, 1u, 1u);
            uint32_t u32_bits     = (0u == u32_sym_size) ? 1u : 2u;
            uint32_t u32_count    = (1u == u32_bits) ? 14u : 7u;
            uint32_t u32_take;

            /* ★ 同样取 min(符号数, 剩余包数) */
            u32_take = (u32_count < (uint32_t)(u16_status_count -
                                               u16_processed))
                           ? u32_count
                           : (uint32_t)(u16_status_count - u16_processed);

            for (u32_i = 0u; u32_i < u32_take; u32_i++)
            {
                uint32_t u32_sym;
                twcc_packet_status_t *pst_pk;

                if (pst_out->u32_packet_count >= TWCC_MAX_PACKETS)
                {
                    pst_out->u32_truncated = 1u;
                    break;
                }

                u32_sym = sv_symbol_at(u16_chunk, u32_i, u32_bits);

                /* ★★ 1 位模式下把符号映射成标准状态
                 *   （1 位符号的 1 表示"收到"，但没说是 small 还是 large ——
                 *     draft 规定 1 位模式的收到一定是 small delta）*/
                if (1u == u32_bits)
                {
                    u32_sym = (0u == u32_sym) ? TWCC_STATUS_NOT_RECEIVED
                                              : TWCC_STATUS_SMALL_DELTA;
                }

                pst_pk = &pst_out->ast_packets[pst_out->u32_packet_count];

                pst_pk->u16_seq   = (uint16_t)(u16_base_seq +
                                               u16_processed + u32_i);
                pst_pk->u8_status = (uint8_t)u32_sym;
                pst_pk->b_received =
                    ((TWCC_STATUS_SMALL_DELTA == u32_sym) ||
                     (TWCC_STATUS_LARGE_DELTA == u32_sym)) ? 1 : 0;

                pst_out->u32_packet_count++;
                if (0 != pst_pk->b_received)
                {
                    pst_out->u32_recv_count++;
                }
                else
                {
                    pst_out->u32_lost_count++;
                }
            }

            u16_processed = (uint16_t)(u16_processed + u32_take);
        }

        u32_chunk_pos += 2u;
    }

    /* ================================================================
     * 第二遍：按顺序消费 recv delta
     *
     * ★★ 关键规则（draft §3.1.5）：
     *       SMALL_DELTA → 消费 1 字节（无符号，单位 250µs）
     *       LARGE_DELTA → 消费 2 字节（有符号，单位 250µs）
     *       其他        → 【不消费】
     *
     *   累加规则：每消费一个 delta，就加到 running time 上 ——
     *   **delta 是相对于【前一个包的到达时刻】的增量，不是相对
     *   reference time 的绝对值**（这一点极易理解错）。
     * ================================================================ */
    u32_delta_pos = u32_chunk_pos;
    {
        int64_t s64_running = pst_out->s64_reference_us;

        for (u32_i = 0u; u32_i < pst_out->u32_packet_count; u32_i++)
        {
            twcc_packet_status_t *pst_pk = &pst_out->ast_packets[u32_i];

            if (TWCC_STATUS_SMALL_DELTA == pst_pk->u8_status)
            {
                if ((u32_delta_pos + 1u) > u32_total)
                {
                    pst_out->u32_truncated = 1u;
                    break;
                }

                /* 无符号，单位 250µs */
                s64_running += (int64_t)pu8_data[u32_delta_pos] *
                               (int64_t)TWCC_DELTA_UNIT_US;
                pst_pk->s64_arrival_us = s64_running;
                u32_delta_pos += 1u;
            }
            else if (TWCC_STATUS_LARGE_DELTA == pst_pk->u8_status)
            {
                int16_t s16_delta;

                if ((u32_delta_pos + 2u) > u32_total)
                {
                    pst_out->u32_truncated = 1u;
                    break;
                }

                /* ★ 有符号 16 位（大端）—— 网络乱序时 delta 可能为负 */
                s16_delta = (int16_t)be16(&pu8_data[u32_delta_pos]);

                s64_running += (int64_t)s16_delta *
                               (int64_t)TWCC_DELTA_UNIT_US;
                pst_pk->s64_arrival_us = s64_running;
                u32_delta_pos += 2u;
            }
            else
            {
                /* NOT_RECEIVED / RESERVED → 不消费 delta。
                 * ★ 到达时刻保持"未知"（0）—— 上层靠 b_received 过滤。*/
                pst_pk->s64_arrival_us = 0;
            }
        }
    }

    return 0;
}

/* ============================ 到达时刻收集 ============================ */

uint32_t twcc_feedback_collect_arrivals(const twcc_feedback_t *pst_fb,
                                        int64_t *ps64_times,
                                        uint16_t *pu16_seqs,
                                        uint32_t u32_cap)
{
    uint32_t u32_n = 0u;
    uint32_t u32_i;

    if ((NULL == pst_fb) || (NULL == ps64_times) || (0u == u32_cap))
    {
        return 0u;
    }

    for (u32_i = 0u; u32_i < pst_fb->u32_packet_count; u32_i++)
    {
        const twcc_packet_status_t *pst_pk = &pst_fb->ast_packets[u32_i];

        if (0u == pst_pk->b_received)
        {
            continue;       /* ★ 只输出收到的包（见头文件说明）*/
        }

        if (u32_n >= u32_cap)
        {
            break;
        }

        ps64_times[u32_n] = pst_fb->ast_packets[u32_i].s64_arrival_us;
        if (NULL != pu16_seqs)
        {
            pu16_seqs[u32_n] = pst_fb->ast_packets[u32_i].u16_seq;
        }
        u32_n++;
    }

    return u32_n;
}

/* ============================ 调试输出 ============================ */

void twcc_feedback_dump(const twcc_feedback_t *pst_fb)
{
    if (NULL == pst_fb)
    {
        return;
    }

    (void)printf("TWCC: base=%u count=%u recv=%u lost=%u fb#%u "
                 "ref=%.1fms%s\n",
                 (unsigned)pst_fb->u16_base_seq,
                 (unsigned)pst_fb->u16_status_count,
                 (unsigned)pst_fb->u32_recv_count,
                 (unsigned)pst_fb->u32_lost_count,
                 (unsigned)pst_fb->u32_fb_count,
                 (double)pst_fb->s64_reference_us / 1000.0,
                 (0u != pst_fb->u32_truncated) ? " [TRUNCATED]" : "");
}
