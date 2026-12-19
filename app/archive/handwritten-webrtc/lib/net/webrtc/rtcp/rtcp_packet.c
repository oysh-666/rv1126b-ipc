/**
 * @file    rtcp_packet.c
 * @brief   RTCP 报文解析与构造实现（关卡 7）
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== 实现要点（都是踩过才写下的）====================
 *
 * ① **必须遍历复合包**，不能只看第一个子包
 *
 *    RFC 3550 §6.1 要求 RTCP 以【复合包】形式发送：
 *       [ RR ][ SDES ][ RTPFB(NACK) ]
 *    一个 UDP 数据报里可能有多个子包。漏掉遍历的后果：
 *    NACK 恰好排在第二个 → 永远读不到 →
 *    "浏览器明明发了 NACK，设备却不重传"（而日志里什么都不缺）。
 *
 * ② **length 字段的单位是 32 位字，且值 = 字数 - 1**
 *
 *    总字节数 = (length + 1) × 4
 *    ⚠️ 不是 length 本身！写成 `u32_len` 会多读 4 字节
 *       （然后解析出垃圾，或越界）。
 *
 * ③ **NACK 的 BLP 最低位对应 PID+1**
 *
 *    RFC 4585 §6.2.1 明确："least significant bit as bit 1"。
 *    搞反的话：丢包恢复会重传【完全错误】的包 ——
 *    浏览器收到不认识的包 → 再次 NACK → 来回空转。
 *    ⚠️ 这个错误在单测里很容易漏，因为它"看起来在工作"，
 *       且丢包少时（BLP=0）完全看不出区别。
 *
 * ④ **未知类型要跳过而不是失败**
 *
 *    浏览器可能发 REMB/XR/TWCC 等我们没实现的类型。
 *    遇到不认识的就整体失败 → "有时能连有时不能"，极难定位。
 *    所以：跳过 + 计数，只有缓冲区放不下一个最小头时才返回错误。
 *
 * ⑤ **FMT 在 byte0 的低 5 位**，与 PT 是两个独立字段
 *
 *    | byte0 | 字段 |
 *    |---|---|
 *    | 高 2 位 | V（版本，=2）|
 *    | 第 3 位 | P（padding）|
 *    | 低 5 位 | RC（SR/RR）或 **FMT**（FB 包）|
 *
 *    ⚠️ 同一个字节在不同 PT 下含义不同 —— 这是 RTCP 最小巧
 *       也最容易看错的地方。
 */

#include "rtcp_packet.h"

#include <stdio.h>
#include <string.h>

/* ============================ 内部工具 ============================ */

/** 读大端 16 位 */
static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

/** 读大端 32 位 */
static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/** 写大端 16 位 */
static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

/** 写大端 32 位 */
static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

/* ============================ NACK 展开 ============================ */

uint32_t rtcp_nack_expand(const rtcp_nack_block_t *pst_block,
                          uint16_t *pu16_out, uint32_t u32_cap)
{
    uint32_t u32_count = 0u;
    uint32_t u32_i;

    if ((NULL == pst_block) || (NULL == pu16_out) || (0u == u32_cap))
    {
        return 0u;
    }

    /* ---- ① PID 本身一定丢 ---- */
    pu16_out[u32_count++] = pst_block->u16_pid;

    /* ---- ② BLP 位图 ----
     *
     * ★★ 位序（RFC 4585 §6.2.1）：
     *   "least significant bit as bit 1"
     *   → bit i（从 0 起）置位 = PID + i + 1 丢
     *
     * 例：PID=100
     *   BLP=0x8000 → 只有 PID+16=116 丢
     *   BLP=0x0001 → 只有 PID+1 =101 丢
     *   BLP=0x0003 → 101 和 102 都丢
     *
     * ⚠️ 顺序：从低位往高位扫，序号递增 —— 这样输出是【升序】的，
     *    重传时能按序发出（对端 jitter buffer 更友好）。*/
    for (u32_i = 0u; u32_i < 16u; u32_i++)
    {
        if (0u == (pst_block->u16_blp & (uint16_t)(1u << u32_i)))
        {
            continue;
        }

        if (u32_count >= u32_cap)
        {
            break;
        }

        /* ★ 序号是 16 位、会回绕（65535 → 0），用 uint16 自然回绕 */
        pu16_out[u32_count++] = (uint16_t)(pst_block->u16_pid + u32_i + 1u);
    }

    return u32_count;
}

/* ============================ 各类型的处理 ============================ */

/**
 * @brief 处理一个反馈包（RTPFB / PSFB）
 *
 * @param pu8_body    指向 FB 包体（跳过 4 字节 RTCP 头）
 * @param u32_body    包体长度（不含 RTCP 头）
 * @param u8_fmt      FMT（byte0 低 5 位）
 * @param u8_pt       PT（RTPFB=205 / PSFB=206）
 * @param pst_visitor 回调
 * @param pst_stats   统计
 */
static void handle_fb(const uint8_t *pu8_body, uint32_t u32_body,
                      uint8_t u8_fmt, uint8_t u8_pt,
                      const rtcp_visitor_t *pst_visitor,
                      rtcp_parse_stats_t *pst_stats)
{
    rtcp_fb_header_t st_hdr;
    const uint8_t   *pu8_fci;
    uint32_t         u32_fci;

    /* ★★ FB 包体的最小长度是 8（= sender SSRC + media SSRC），
     *     不是 12！因为本函数的 u32_body 【不含】4 字节 RTCP 头。
     *
     *   ⚠️ 这里写成 RTCP_FB_HEADER_BYTES(12) 是个实测踩到的 bug：
     *      PLI 在线路上 12 字节 → 包体 8 字节 → 被误判"太短"丢弃
     *      → 症状是"PLI 永远收不到、浏览器请求关键帧没反应"，
     *      而 NACK（包体 12）却恰好通过 —— 极难定位。*/
    if (u32_body < RTCP_FB_BODY_MIN_BYTES)
    {
        pst_stats->u32_bad++;
        return;
    }

    st_hdr.u32_sender_ssrc = be32(&pu8_body[0]);
    st_hdr.u32_media_ssrc  = be32(&pu8_body[4]);

    pu8_fci  = &pu8_body[8];
    u32_fci  = u32_body - 8u;

    /* ================================================================
     * RTPFB + FMT=1 → NACK
     * ================================================================ */
    if ((RTCP_PT_RTPFB == u8_pt) && (RTCP_FMT_RTPFB_NACK == u8_fmt))
    {
        uint32_t u32_block_count = u32_fci / 4u;    /* 每块 4 字节 */
        uint32_t u32_i;

        for (u32_i = 0u; u32_i < u32_block_count; u32_i++)
        {
            rtcp_nack_block_t st_block;

            st_block.u16_pid = be16(&pu8_fci[u32_i * 4u]);
            st_block.u16_blp = be16(&pu8_fci[u32_i * 4u + 2u]);

            pst_stats->u32_nack_blocks++;

            if (NULL != pst_visitor->fn_on_nack)
            {
                pst_visitor->fn_on_nack(pst_visitor->p_user, &st_hdr,
                                        &st_block);
            }
        }

        return;
    }

    /* ================================================================
     * PSFB 系列
     * ================================================================ */
    if (RTCP_PT_PSFB == u8_pt)
    {
        /* ---- FMT=1 PLI：无 FCI（RFC 4585 §6.3.1.2）---- */
        if (RTCP_FMT_PSFB_PLI == u8_fmt)
        {
            pst_stats->u32_pli++;

            if (NULL != pst_visitor->fn_on_pli)
            {
                pst_visitor->fn_on_pli(pst_visitor->p_user, &st_hdr);
            }

            return;
        }

        /* ---- FMT=4 FIR：每块 8 字节（RFC 5104 §4.3.1.1）---- */
        if (RTCP_FMT_PSFB_FIR == u8_fmt)
        {
            uint32_t u32_block_count = u32_fci / 8u;
            uint32_t u32_i;

            for (u32_i = 0u; u32_i < u32_block_count; u32_i++)
            {
                rtcp_fir_block_t st_fir;

                st_fir.u32_ssrc  = be32(&pu8_fci[u32_i * 8u]);
                st_fir.u8_seq_nr = pu8_fci[u32_i * 8u + 4u];

                pst_stats->u32_fir++;

                if (NULL != pst_visitor->fn_on_fir)
                {
                    pst_visitor->fn_on_fir(pst_visitor->p_user, &st_hdr,
                                           &st_fir);
                }
            }

            return;
        }

        /* ★ 其他 PSFB（SLI/RPSI/AFB/REMB）—— 跳过不报错。
         *   REMB 其实是 PSFB+FMT=15，很常见，但我们不用（关卡 8 再说）。*/
        pst_stats->u32_unknown++;
        return;
    }

    /* RTPFB 的其他 FMT（如 TWCC=FMT 15）—— 跳过 */
    pst_stats->u32_unknown++;
}

/**
 * @brief 处理一个 RR（接收端报告，RFC 3550 §6.4.1）
 */
static void handle_rr(const uint8_t *pu8_body, uint32_t u32_body,
                      uint8_t u8_rc,
                      const rtcp_visitor_t *pst_visitor,
                      rtcp_parse_stats_t *pst_stats)
{
    uint32_t u32_sender_ssrc;
    uint32_t u32_want_blocks;
    uint32_t u32_got_blocks;
    uint32_t u32_i;
    rtcp_rr_block_t ast_blocks[RTCP_MAX_REPORT_BLOCKS];

    /* RR 最小：4 头已去掉，剩 4 字节 sender SSRC */
    if (u32_body < 4u)
    {
        pst_stats->u32_bad++;
        return;
    }

    u32_sender_ssrc = be32(&pu8_body[0]);

    /* ---- 实际能解析多少块：RC 声明 vs 数据实际长度，取小 ----
     * ★ 必须取小：恶意/损坏的包可能 RC=31 但实际只有 1 块，
     *   不检查就【越界读】。*/
    u32_want_blocks = (uint32_t)u8_rc;
    u32_got_blocks  = (u32_body - 4u) / RTCP_RR_BLOCK_BYTES;

    if (u32_want_blocks > RTCP_MAX_REPORT_BLOCKS)
    {
        u32_want_blocks = RTCP_MAX_REPORT_BLOCKS;
    }

    if (u32_got_blocks > u32_want_blocks)
    {
        u32_got_blocks = u32_want_blocks;
    }

    if (u32_got_blocks < u32_want_blocks)
    {
        /* 声明比实际多 —— 包被截断，记录但不失败 */
        pst_stats->u32_bad++;
    }

    /* ================================================================
     * 解析报告块（0 个也合法 —— 见下方说明）
     * ================================================================ */
    memset(ast_blocks, 0, sizeof(ast_blocks));

    for (u32_i = 0u; u32_i < u32_got_blocks; u32_i++)
    {
        const uint8_t *p = &pu8_body[4u + (u32_i * RTCP_RR_BLOCK_BYTES)];

        ast_blocks[u32_i].u32_ssrc            = be32(&p[0]);
        ast_blocks[u32_i].u8_fraction_lost    = p[4];
        /* ★ 累计丢包是 24 位（有符号语义：以补码表示负值）*/
        ast_blocks[u32_i].u32_cum_lost =
            ((uint32_t)p[5] << 16) | ((uint32_t)p[6] << 8) | (uint32_t)p[7];
        ast_blocks[u32_i].u32_ext_highest_seq = be32(&p[8]);
        ast_blocks[u32_i].u32_jitter          = be32(&p[12]);
        ast_blocks[u32_i].u32_lsr             = be32(&p[16]);
        ast_blocks[u32_i].u32_dlsr            = be32(&p[20]);
    }

    /* ================================================================
     * ★★ 即使 0 个报告块也要回调！
     *
     * 实测踩到的 bug：原来这里写 `if (0 == u32_got_blocks) return;`，
     * 导致【空 RR 完全不被上报】。
     *
     * 为什么这是严重错误：
     *   RFC 3550 §6.1 要求 RTCP 必须【复合】，且第一个子包
     *   【必须】是 SR 或 RR。浏览器在没有媒体要报告时（单向接收、
     *   只发 RR 当复合包头）就发【空的 RR】——
     *   这是最常见的形态，而不是异常！
     *
     *   所以 0 个块 ≠ 没意义：
     *     · 它证明"对端还活着"（存活检测）
     *     · 它携带 sender SSRC（可用于身份核对）
     *     · 统计上需要知道"收到了多少 RR"（关卡 8 的反馈回路）
     *
     * → 正确做法：照常统计 + 回调（u32_count = 0）。
     *   回调方自己决定"0 块要不要做事"。
     * ================================================================ */

    pst_stats->u32_rr++;
    pst_stats->u32_rr_blocks += u32_got_blocks;

    if (NULL != pst_visitor->fn_on_rr)
    {
        pst_visitor->fn_on_rr(pst_visitor->p_user, u32_sender_ssrc,
                              (u32_got_blocks > 0u) ? ast_blocks : NULL,
                              u32_got_blocks);
    }
}

/* ============================ 主解析函数 ============================ */

int32_t rtcp_parse(const uint8_t *pu8_data, uint32_t u32_len,
                   const rtcp_visitor_t *pst_visitor,
                   rtcp_parse_stats_t *pst_stats)
{
    rtcp_parse_stats_t st_local;
    rtcp_visitor_t     st_null_visitor;
    uint32_t           u32_offset = 0u;

    if ((NULL == pu8_data) || (u32_len < RTCP_HEADER_BYTES))
    {
        return -1;
    }

    /* ---- 允许传 NULL（调用方只想要统计）---- */
    memset(&st_local, 0, sizeof(st_local));
    if (NULL == pst_stats)
    {
        pst_stats = &st_local;
    }
    else
    {
        memset(pst_stats, 0, sizeof(*pst_stats));
    }

    if (NULL == pst_visitor)
    {
        /* ★ 用零值 visitor：所有回调都是 NULL，下面统一判空 */
        memset(&st_null_visitor, 0, sizeof(st_null_visitor));
        pst_visitor = &st_null_visitor;
    }

    /* ================================================================
     * 遍历复合包
     *
     * 每个子包：
     *   byte0   = V(2) P(1) RC/FMT(5)
     *   byte1   = PT
     *   byte2-3 = length（★ 单位是 32 位字，值 = 字数 - 1）
     *
     *   子包总字节数 = (length + 1) × 4
     * ================================================================ */
    while ((u32_offset + RTCP_HEADER_BYTES) <= u32_len)
    {
        const uint8_t *pu8_pkt = &pu8_data[u32_offset];
        uint8_t        u8_v;
        uint8_t        u8_p;
        uint8_t        u8_rc_or_fmt;
        uint8_t        u8_pt;
        uint16_t       u16_words;
        uint32_t       u32_pkt_bytes;
        uint32_t       u32_body_bytes;

        u8_v         = (uint8_t)(pu8_pkt[0] >> 6);
        u8_p         = (uint8_t)((pu8_pkt[0] >> 5) & 0x01u);
        u8_rc_or_fmt = (uint8_t)(pu8_pkt[0] & 0x1Fu);
        u8_pt        = pu8_pkt[1];
        u16_words    = be16(&pu8_pkt[2]);

        /* ---- 版本必须是 2（RFC 3550）----
         * ★ 不是 2 说明这不是 RTCP 或流已错位 —— 停止解析，
         *   继续读只会产生更多垃圾。*/
        if (2u != u8_v)
        {
            pst_stats->u32_bad++;
            break;
        }

        /* ★★ length 单位是 32 位字，且值 = 字数 - 1：
         *      总字节 = (length + 1) × 4
         *    ⚠️ 写成 u16_words 本身就会少算 4 字节 → 解析错位。*/
        u32_pkt_bytes = ((uint32_t)u16_words + 1u) * 4u;

        /* ---- 边界检查（防御损坏/恶意的 length）---- */
        if ((u32_pkt_bytes < RTCP_HEADER_BYTES) ||
            ((u32_offset + u32_pkt_bytes) > u32_len))
        {
            pst_stats->u32_bad++;
            break;      /* length 不可信 → 后面的都没法定位 */
        }

        u32_body_bytes = u32_pkt_bytes - RTCP_HEADER_BYTES;

        /* ---- padding（RFC 3550 §6.4.4）----
         * P=1 时，包【最后一个字节】是 padding 长度（含它自己）。
         * ★ 这些字节不属于控制信息，解析子包时要减掉。*/
        if (0u != u8_p) {
            if (u32_body_bytes > 0u)
            {
                uint8_t u8_pad = pu8_pkt[u32_pkt_bytes - 1u];

                if (((uint32_t)u8_pad <= u32_body_bytes) && (u8_pad > 0u))
                {
                    u32_body_bytes -= (uint32_t)u8_pad;
                }
            }
        }

        pst_stats->u32_packets++;

        /* ---- 按 PT 分派 ---- */
        switch (u8_pt)
        {
        case RTCP_PT_RR:
            handle_rr(&pu8_pkt[RTCP_HEADER_BYTES], u32_body_bytes,
                      u8_rc_or_fmt, pst_visitor, pst_stats);
            break;

        case RTCP_PT_RTPFB:
        case RTCP_PT_PSFB:
            handle_fb(&pu8_pkt[RTCP_HEADER_BYTES], u32_body_bytes,
                      u8_rc_or_fmt, u8_pt, pst_visitor, pst_stats);
            break;

        case RTCP_PT_SR:
        case RTCP_PT_SDES:
        case RTCP_PT_BYE:
        case RTCP_PT_APP:
        case RTCP_PT_XR:
            /* ★ 我们知道这些类型，但关卡 7 不需要处理它们。
             *   跳过（不计入 unknown —— 它们是预期内的）。*/
            break;

        default:
            /* ★ 未知类型：跳过但【不失败】（见文件头 ④ 的说明）*/
            pst_stats->u32_unknown++;
            break;
        }

        u32_offset += u32_pkt_bytes;
    }

    return 0;
}

/* ============================ 构造 ============================ */

int32_t rtcp_build_pli(uint8_t *pu8_out, uint32_t u32_cap, uint32_t *pu32_len,
                       uint32_t u32_sender_ssrc, uint32_t u32_media_ssrc)
{
    /* PLI 固定 12 字节：4 头 + 4 sender + 4 media（无 FCI）*/
    const uint32_t u32_total = 12u;

    if ((NULL == pu8_out) || (NULL == pu32_len) || (u32_cap < u32_total))
    {
        return -1;
    }

    /* ---- 头 ----
     * byte0 = V(2) P(0) FMT(1)  → 0b10_00001 = 0x81
     * ★ FMT 在低 5 位，PLI = 1 */
    pu8_out[0] = (uint8_t)(0x80u | (RTCP_FMT_PSFB_PLI & 0x1Fu));
    pu8_out[1] = (uint8_t)RTCP_PT_PSFB;
    /* length = 字数 - 1 = (12/4) - 1 = 2 */
    put_be16(&pu8_out[2], 2u);

    put_be32(&pu8_out[4], u32_sender_ssrc);
    put_be32(&pu8_out[8], u32_media_ssrc);

    *pu32_len = u32_total;

    return 0;
}

int32_t rtcp_build_rr(uint8_t *pu8_out, uint32_t u32_cap, uint32_t *pu32_len,
                      uint32_t u32_sender_ssrc,
                      const rtcp_rr_block_t *past_blocks,
                      uint32_t u32_block_count)
{
    uint32_t u32_total;
    uint32_t u32_i;
    uint32_t u32_off;

    if ((NULL == pu8_out) || (NULL == pu32_len))
    {
        return -1;
    }

    if (u32_block_count > RTCP_MAX_REPORT_BLOCKS)
    {
        return -1;      /* RC 只有 5 位，装不下 */
    }

    if ((0u != u32_block_count) && (NULL == past_blocks))
    {
        return -1;
    }

    /* 总长 = 4 头 + 4 sender SSRC + 24 × 块数 */
    u32_total = RTCP_HEADER_BYTES + 4u +
                (u32_block_count * RTCP_RR_BLOCK_BYTES);

    if (u32_cap < u32_total)
    {
        return -1;
    }

    memset(pu8_out, 0, u32_total);

    /* byte0 = V(2) P(0) RC（报告块数）*/
    pu8_out[0] = (uint8_t)(0x80u | (uint8_t)(u32_block_count & 0x1Fu));
    pu8_out[1] = (uint8_t)RTCP_PT_RR;
    /* length = 字数 - 1；总长必是 4 的倍数，故整除 */
    put_be16(&pu8_out[2], (uint16_t)((u32_total / 4u) - 1u));

    put_be32(&pu8_out[4], u32_sender_ssrc);
    u32_off = 8u;

    for (u32_i = 0u; u32_i < u32_block_count; u32_i++)
    {
        const rtcp_rr_block_t *p = &past_blocks[u32_i];

        put_be32(&pu8_out[u32_off], p->u32_ssrc);
        pu8_out[u32_off + 4u] = p->u8_fraction_lost;
        /* 24 位累计丢包 */
        pu8_out[u32_off + 5u] = (uint8_t)((p->u32_cum_lost >> 16) & 0xFFu);
        pu8_out[u32_off + 6u] = (uint8_t)((p->u32_cum_lost >> 8) & 0xFFu);
        pu8_out[u32_off + 7u] = (uint8_t)(p->u32_cum_lost & 0xFFu);
        put_be32(&pu8_out[u32_off + 8u], p->u32_ext_highest_seq);
        put_be32(&pu8_out[u32_off + 12u], p->u32_jitter);
        put_be32(&pu8_out[u32_off + 16u], p->u32_lsr);
        put_be32(&pu8_out[u32_off + 20u], p->u32_dlsr);

        u32_off += RTCP_RR_BLOCK_BYTES;
    }

    *pu32_len = u32_total;

    return 0;
}

/* ============================ 调试输出 ============================ */

void rtcp_stats_dump(const rtcp_parse_stats_t *pst_stats)
{
    if (NULL == pst_stats)
    {
        return;
    }

    (void)printf("RTCP 解析: 子包=%u NACK块=%u PLI=%u FIR=%u RR=%u(块%u) "
                 "未知=%u 非法=%u\n",
                 pst_stats->u32_packets, pst_stats->u32_nack_blocks,
                 pst_stats->u32_pli, pst_stats->u32_fir, pst_stats->u32_rr,
                 pst_stats->u32_rr_blocks, pst_stats->u32_unknown,
                 pst_stats->u32_bad);
}
