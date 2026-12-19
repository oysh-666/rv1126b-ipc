/**
 * @file    twcc_test.c
 * @brief   TWCC 反馈解析单元测试（★ 含 pion 的真实字节向量）
 * @author  oysh
 * @date    2026-09-20
 *
 * 运行：
 *   gcc -std=gnu11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
 *       -Iapp/lib/net/webrtc/bwe \
 *       app/lib/net/webrtc/bwe/twcc_test.c \
 *       app/lib/net/webrtc/bwe/twcc_feedback.c \
 *       -o /tmp/twcc_test
 *   /tmp/twcc_test
 *
 * ==================== 为什么必须用【真实向量】====================
 *
 *   chunk 编码是本协议最绕的地方（跨字节的位域、两种符号宽度、
 *   delta 的宽度由 status 决定）。自己"想一个"测试数据只能验证
 *   "我的实现和我的理解一致"—— 理解错了就一起错。
 *
 *   所以本测试用 **pion/rtcp 测试里的真实字节**（example1 / example2），
 *   它们是按 draft 手工构造并经过大量真实互通检验的。
 *   这相当于关卡 4 的"Python 独立实现交叉验证"同一思路：
 *   **用别人的实现对表**。
 */

#include "twcc_feedback.h"

#include <stdio.h>
#include <string.h>

/* ================================================================
 * 测试框架
 * ================================================================ */

static int32_t g_total = 0;
static int32_t g_failed = 0;

#define CHECK(cond, msg)                                                      \
    do                                                                        \
    {                                                                         \
        g_total++;                                                            \
        if (!(cond))                                                          \
        {                                                                     \
            g_failed++;                                                       \
            printf("  \033[31mFAIL\033[0m L%d: %s\n", __LINE__, (msg));        \
        }                                                                     \
        else                                                                  \
        {                                                                     \
            printf("  \033[32mok\033[0m   %s\n", (msg));                       \
        }                                                                     \
    } while (0)

/* ================================================================
 * 测试 1：pion example1 —— 最简单的 RunLength + 1 个 small delta
 * ================================================================ */

static void test_vector_example1(void)
{
    /* ★ 来自 pion/rtcp transport_layer_cc_test.go 的 "example1"
     *
     * 结构：
     *   头: V=2, P=1, FMT=15, PT=205, length=5 (→ 24 字节)
     *   sender SSRC = 4195875351
     *   media  SSRC = 1124282272
     *   base seq    = 153, status count = 1
     *   ref time    = 4057090 (× 64ms), fb count = 23
     *   chunk       = 0x2001 → RunLength, S=SMALL_DELTA, len=1
     *   delta       = 0x94 = 148 → 148 × 250µs = 37000µs
     */
    static const uint8_t au8_pkt[] = {
        0xaf, 0xcd, 0x00, 0x05,
        0xfa, 0x17, 0xfa, 0x17,
        0x43, 0x03, 0x2f, 0xa0,
        0x00, 0x99, 0x00, 0x01,
        0x3d, 0xe8, 0x02, 0x17,
        0x20, 0x01, 0x94, 0x01,
    };
    twcc_feedback_t st_fb;

    printf("\n===== 测试 1：pion example1（RunLength + 1 small delta）=====\n");

    CHECK(0 == twcc_feedback_parse(au8_pkt, sizeof(au8_pkt), &st_fb),
          "解析成功");

    CHECK(4195875351u == st_fb.u32_sender_ssrc, "sender SSRC");
    CHECK(1124282272u == st_fb.u32_media_ssrc, "media SSRC");
    CHECK(153u == st_fb.u16_base_seq, "base seq = 153");
    CHECK(1u == st_fb.u16_status_count, "status count = 1");
    CHECK(23u == st_fb.u32_fb_count, "fb count = 23");

    /* ★ reference time：24 位值 × 64000µs */
    CHECK(4057090LL * 64000LL == st_fb.s64_reference_us,
          "reference time = 4057090 × 64ms");

    CHECK(1u == st_fb.u32_packet_count, "展开 1 个包");
    CHECK(1u == st_fb.u32_recv_count, "收到 1 个");
    CHECK(0u == st_fb.u32_lost_count, "丢 0 个");
    CHECK(0u == st_fb.u32_truncated, "未截断");

    CHECK(153u == st_fb.ast_packets[0].u16_seq, "包序号 = 153");
    CHECK(1u == st_fb.ast_packets[0].b_received, "包已收到");
    CHECK(TWCC_STATUS_SMALL_DELTA == st_fb.ast_packets[0].u8_status,
          "★ status = SMALL_DELTA（1 字节 delta）");

    /* ★★ 到达时刻 = reference + delta × 250µs
     *   ★ 关键理解：delta 是【相对 reference time 的偏移】，
     *     第一个包的到达时刻 = ref + delta（不是 ref 本身）*/
    CHECK((4057090LL * 64000LL) + (148LL * 250LL) ==
              st_fb.ast_packets[0].s64_arrival_us,
          "★ 到达时刻 = ref + 148×250µs（delta 是相对偏移）");
}

/* ================================================================
 * 测试 2：StatusVector（2 位符号）—— 混合状态
 * ================================================================ */

static void test_status_vector(void)
{
    /* ★ 手工构造一个 StatusVector chunk（2 位符号，7 个包）
     *
     * chunk = T=1, S=1（2 位符号）, 然后 7 个 2 位符号
     *   符号序列（从 MSB 到 LSB，即 bits 2..15）：
     *     1=SMALL, 2=LARGE, 0=NOT_RECV, 3=RESERVED, 1, 1, 1
     *
     * 位组装（16 位）：
     *   bit0    = 1        (T)
     *   bit1    = 1        (S = 2 位符号)
     *   bits2-3 = 01       (SMALL)
     *   bits4-5 = 10       (LARGE)
     *   bits6-7 = 00       (NOT_RECV)
     *   bits8-9 = 11       (RESERVED)
     *   bits10-11=01       (SMALL)
     *   bits12-13=01       (SMALL)
     *   bits14-15=01       (SMALL)
     *
     * 拼起来 = 11 01 10 00 11 01 01 01 = 0xD8D5
     */
    uint8_t au8_pkt[64];
    twcc_feedback_t st_fb;
    uint32_t u32_len;

    printf("\n===== 测试 2：StatusVector（2 位符号，混合状态）=====\n");

    memset(au8_pkt, 0, sizeof(au8_pkt));

    /* RTCP 头 */
    au8_pkt[0] = 0x80u | 15u;       /* V=2, P=0, FMT=15 */
    au8_pkt[1] = 205u;              /* RTPFB */
    /* 头(4) + 16 = 20 字节；再 2 chunk + 4 delta(1+2+0+0+1+1+1=5)
     * 其实下面算得更准：chunk=2 字节，delta = 1+2+0+0+1+1+1 = 6 字节
     * 总 = 20 + 2 + 6 = 28 → length = 28/4 - 1 = 6 */
    au8_pkt[2] = 0x00u;
    au8_pkt[3] = 0x06u;

    /* SSRC */
    au8_pkt[4] = 0x11; au8_pkt[5] = 0x11; au8_pkt[6] = 0x11; au8_pkt[7] = 0x11;
    au8_pkt[8] = 0x22; au8_pkt[9] = 0x22; au8_pkt[10] = 0x22; au8_pkt[11] = 0x22;

    /* base seq = 100, status count = 7 */
    au8_pkt[12] = 0x00; au8_pkt[13] = 0x64;
    au8_pkt[14] = 0x00; au8_pkt[15] = 0x07;

    /* ref time = 0, fb count = 0 */
    au8_pkt[16] = 0; au8_pkt[17] = 0; au8_pkt[18] = 0; au8_pkt[19] = 0;

    /* chunk = 0xD8D5 */
    au8_pkt[20] = 0xD8u;
    au8_pkt[21] = 0xD5u;

    /* deltas（按 status 顺序消费，只给 SMALL/LARGE）
     *   包0 SMALL → 1 字节：0x0A = 10 → 10×250 = 2500µs（累计 2500）
     *   包1 LARGE → 2 字节：0xFF 0xF6 = -10 → -2500µs（累计 0）
     *   包2 NOT_RECV → 不消费
     *   包3 RESERVED → 不消费
     *   包4 SMALL → 1 字节：0x14 = 20 → 5000µs（累计 5000）
     *   包5 SMALL → 1 字节：0x14 = 20 → 5000µs（累计 10000）
     *   包6 SMALL → 1 字节：0x14 = 20 → 5000µs（累计 15000）
     */
    au8_pkt[22] = 0x0Au;
    au8_pkt[23] = 0xFFu;
    au8_pkt[24] = 0xF6u;
    au8_pkt[25] = 0x14u;
    au8_pkt[26] = 0x14u;
    au8_pkt[27] = 0x14u;

    u32_len = 28u;

    CHECK(0 == twcc_feedback_parse(au8_pkt, u32_len, &st_fb), "解析成功");
    CHECK(7u == st_fb.u32_packet_count, "展开 7 个包");
    CHECK(5u == st_fb.u32_recv_count, "收到 5 个（2 个没收到/保留不算）");
    CHECK(2u == st_fb.u32_lost_count, "未收到 2 个");

    /* 逐个验证 status */
    CHECK(TWCC_STATUS_SMALL_DELTA == st_fb.ast_packets[0].u8_status,
          "包0 = SMALL_DELTA");
    CHECK(TWCC_STATUS_LARGE_DELTA == st_fb.ast_packets[1].u8_status,
          "包1 = LARGE_DELTA");
    CHECK(TWCC_STATUS_NOT_RECEIVED == st_fb.ast_packets[2].u8_status,
          "包2 = NOT_RECEIVED");
    CHECK(TWCC_STATUS_RESERVED == st_fb.ast_packets[3].u8_status,
          "包3 = RESERVED");
    CHECK(TWCC_STATUS_SMALL_DELTA == st_fb.ast_packets[4].u8_status,
          "包4 = SMALL_DELTA");

    /* ★★ 关键：delta 消费规则
     *   SMALL → 1 字节，LARGE → 2 字节，NOT_RECV/RESERVED → 不消费
     *   如果这里错了，后面的到达时刻会全错。*/
    CHECK(100u == st_fb.ast_packets[0].u16_seq, "包0 序号 = 100");
    CHECK(106u == st_fb.ast_packets[6].u16_seq, "包6 序号 = 106");

    CHECK(2500LL == st_fb.ast_packets[0].s64_arrival_us,
          "★ 包0 到达 = 10×250 = 2500µs");
    CHECK(0LL == st_fb.ast_packets[1].s64_arrival_us,
          "★ 包1 到达 = 2500 + (-10×250) = 0（LARGE 有符号）");
    CHECK(0u == st_fb.ast_packets[2].b_received, "包2 未收到（无到达时刻）");
    CHECK(0u == st_fb.ast_packets[3].b_received, "包3 保留（无到达时刻）");
    CHECK(5000LL == st_fb.ast_packets[4].s64_arrival_us,
          "★★ 包4 到达 = 0 + 20×250 = 5000µs —— 证明 NOT_RECV/RESERVED 没消费 delta");
    CHECK(10000LL == st_fb.ast_packets[5].s64_arrival_us,
          "包5 到达 = 10000µs");
    CHECK(15000LL == st_fb.ast_packets[6].s64_arrival_us,
          "包6 到达 = 15000µs");
}

/* ================================================================
 * 测试 3：StatusVector 1 位符号（14 个包）
 * ================================================================ */

static void test_status_vector_1bit(void)
{
    uint8_t au8_pkt[64];
    twcc_feedback_t st_fb;

    printf("\n===== 测试 3：StatusVector（1 位符号，14 个包）=====\n");

    /* chunk = T=1, S=0（1 位符号）, 14 个 1 位符号
     *   bit0 = 1 (T), bit1 = 0 (S)
     *   bits 2..15 = 14 个符号（每符号 1 位）
     *
     * 设前 10 个 = 1（收到），后 4 个 = 0（没收到）
     *
     * ⚠️ 这个值我第一版手算错了（写成 0xBFFC 却期望 10 收到）——
     *    实际 0xBFFC 解出来是 12 收到 2 未收到。
     *    ★ 教训：**位域测试数据必须用脚本算，不能手拼**。
     *
     * 正确值用脚本生成：
     *   syms = [1]*10 + [0]*4
     *   chunk = (1 << 15) | syms[i] << (13 - i)
     */
    memset(au8_pkt, 0, sizeof(au8_pkt));

    au8_pkt[0] = 0x80u | 15u;       /* V=2, FMT=15 */
    au8_pkt[1] = 205u;              /* RTPFB */
    /* 20 + 2(chunk) + 10(delta) = 32 → length = 32/4 - 1 = 7 */
    au8_pkt[2] = 0x00u;
    au8_pkt[3] = 0x07u;

    au8_pkt[12] = 0x00; au8_pkt[13] = 0x0Au;   /* base seq = 10 */
    au8_pkt[14] = 0x00; au8_pkt[15] = 0x0Eu;   /* status count = 14 */

    {
        uint32_t u32_chunk = (1u << 15);    /* T=1 */
        uint32_t i;

        /* S = bit14 = 0（1 位符号）→ 不置位 */

        for (i = 0u; i < 14u; i++)
        {
            /* 第 i 个符号占 bit (13 - i) */
            uint32_t u32_sym = (i < 10u) ? 1u : 0u;

            u32_chunk |= (u32_sym << (13u - i));
        }

        au8_pkt[20] = (uint8_t)((u32_chunk >> 8) & 0xFFu);
        au8_pkt[21] = (uint8_t)(u32_chunk & 0xFFu);

        printf("  （1 位符号 chunk = 0x%04X，前 10 收到后 4 未收到）\n",
               (unsigned)u32_chunk);
    }

    /* 10 个 delta，每个 1 字节 = 0x04（= 1000µs）*/
    {
        uint32_t i;
        for (i = 0u; i < 10u; i++)
        {
            au8_pkt[22u + i] = 0x04u;
        }
    }

    CHECK(0 == twcc_feedback_parse(au8_pkt, 32u, &st_fb), "解析成功");
    CHECK(14u == st_fb.u32_packet_count, "★ 展开 14 个包（1 位符号能装 14 个）");
    CHECK(10u == st_fb.u32_recv_count, "收到 10 个");
    CHECK(4u == st_fb.u32_lost_count, "未收到 4 个");

    /* ★ 1 位模式 → 收到的一定是 SMALL_DELTA */
    CHECK(TWCC_STATUS_SMALL_DELTA == st_fb.ast_packets[0].u8_status,
          "★ 1 位模式下 SMALL_DELTA（无法表示 large）");
    CHECK(TWCC_STATUS_NOT_RECEIVED == st_fb.ast_packets[13].u8_status,
          "第 14 个 = 未收到");

    /* 累计：每个 +1000µs */
    CHECK(1000LL == st_fb.ast_packets[0].s64_arrival_us, "包0 = 1000µs");
    CHECK(10000LL == st_fb.ast_packets[9].s64_arrival_us,
          "★ 包9 = 10000µs（10 个各 +1000）");
}

/* ================================================================
 * 测试 4：RunLength 跨字节长度（★ 最容易错的位域）
 * ================================================================ */

static void test_runlength_multibyte(void)
{
    uint8_t au8_pkt[300];
    twcc_feedback_t st_fb;

    printf("\n===== 测试 4：RunLength 跨字节长度（★ 位域陷阱）=====\n");

    /* ★★ 这个测试专门验证 RunLength 的【跨字节长度字段】：
     *
     *   bits3-7 = 长度【高 5 位】，byte1 = 长度【低 8 位】
     *
     *   如果只写 `b0 & 0x1F`（漏掉 byte1），长度会小 256 倍 ——
     *   比如声称跑 200 个包会变成 0 个 → 解析直接卡死或错位。
     *
     *   这里构造长度 = 200（= 0xC8）：
     *     高 5 位 = 0xC8 >> 8 = 0
     *     低 8 位 = 0xC8 & 0xFF = 0xC8 = 200
     *   chunk = (0 << 15) | (1 << 13) | (0 << 8) | 0xC8
     *         = 0x2000 | 0xC8 = 0x20C8
     *
     *   用长度 200 而不是 14 就能暴露"漏算 byte1"的 bug
     *   （14 的高 5 位是 0，漏算也碰巧对）。
     */
    memset(au8_pkt, 0, sizeof(au8_pkt));

    au8_pkt[0] = 0x80u | 15u;
    au8_pkt[1] = 205u;
    /* 20 + 2 + 200 delta = 222 → 补齐到 4 的倍数 = 224 → length = 55 */
    au8_pkt[2] = 0x00u;
    au8_pkt[3] = 55u;

    au8_pkt[12] = 0x00; au8_pkt[13] = 0x00;    /* base seq = 0 */
    au8_pkt[14] = 0x00; au8_pkt[15] = 0xC8u;   /* ★ status count = 200 */

    au8_pkt[20] = 0x20u;                       /* chunk 高字节 */
    au8_pkt[21] = 0xC8u;                       /* ★ 长度低字节 = 200 */

    {
        uint32_t i;
        for (i = 0u; i < 200u; i++)
        {
            au8_pkt[22u + i] = 0x01u;          /* 每个 +250µs */
        }
    }

    CHECK(0 == twcc_feedback_parse(au8_pkt, 224u, &st_fb), "解析成功");
    CHECK(200u == st_fb.u32_packet_count,
          "★★ RunLength = 200（证明跨字节长度字段正确）");
    CHECK(200u == st_fb.u32_recv_count, "收到 200 个");

    /* 累计到达时刻：第 199 个 = 200 × 250µs = 50000µs */
    CHECK(50000LL == st_fb.ast_packets[199].s64_arrival_us,
          "★ 包199 到达 = 200×250 = 50000µs");
}

/* ================================================================
 * 测试 5：容错
 * ================================================================ */

static void test_tolerance(void)
{
    uint8_t au8_pkt[64];
    twcc_feedback_t st_fb;
    uint8_t au8_bad[64];

    printf("\n===== 测试 5：容错 =====\n");

    memset(au8_pkt, 0, sizeof(au8_pkt));
    au8_pkt[0] = 0x80u | 15u;
    au8_pkt[1] = 205u;
    au8_pkt[2] = 0x00u;
    au8_pkt[3] = 0x05u;         /* 24 字节 */
    au8_pkt[15] = 0x00u;        /* status count = 0 */

    /* ★ status count = 0 是合法的（"本周期没收到东西"）*/
    CHECK(0 == twcc_feedback_parse(au8_pkt, 24u, &st_fb),
          "★ status count = 0 → 成功（不是错误）");
    CHECK(0u == st_fb.u32_packet_count, "0 个包");

    /* ---- 错误的 PT / FMT 应被拒 ---- */
    memcpy(au8_bad, au8_pkt, 24u);
    au8_bad[1] = 206u;          /* PSFB 而不是 RTPFB */
    CHECK(-1 == twcc_feedback_parse(au8_bad, 24u, &st_fb), "错误 PT 被拒");

    memcpy(au8_bad, au8_pkt, 24u);
    au8_bad[0] = 0x80u | 1u;    /* FMT=1（那是 NACK）*/
    CHECK(-1 == twcc_feedback_parse(au8_bad, 24u, &st_fb), "错误 FMT 被拒");

    /* ---- 版本不是 2 ---- */
    memcpy(au8_bad, au8_pkt, 24u);
    au8_bad[0] = 0x40u | 15u;
    CHECK(-1 == twcc_feedback_parse(au8_bad, 24u, &st_fb), "版本 != 2 被拒");

    /* ---- 长度不足 ---- */
    CHECK(-1 == twcc_feedback_parse(au8_pkt, 10u, &st_fb), "长度不足被拒");
    CHECK(-1 == twcc_feedback_parse(NULL, 24u, &st_fb), "NULL 被拒");
    CHECK(-1 == twcc_feedback_parse(au8_pkt, 24u, NULL), "NULL 输出被拒");

    /* ---- ★ length 字段越界（声称比实际长）---- */
    memcpy(au8_bad, au8_pkt, 24u);
    au8_bad[3] = 0xFFu;         /* 声称 1024 字节，实际只有 24 */
    CHECK(-1 == twcc_feedback_parse(au8_bad, 24u, &st_fb),
          "★ length 越界被拒（不越界读）");
}

/* ================================================================
 * 测试 6：到达时刻收集（给延迟梯度用的接口）
 * ================================================================ */

static void test_collect_arrivals(void)
{
    uint8_t au8_pkt[64];
    twcc_feedback_t st_fb;
    int64_t  as64_times[32];
    uint16_t au16_seqs[32];
    uint32_t u32_n;

    printf("\n===== 测试 6：到达时刻收集 =====\n");

    /* 构造：5 个包，其中第 2 个没收到 */
    memset(au8_pkt, 0, sizeof(au8_pkt));
    au8_pkt[0] = 0x80u | 15u;
    au8_pkt[1] = 205u;
    au8_pkt[3] = 0x06u;         /* 28 字节 */
    au8_pkt[13] = 0x05u;        /* base seq = 5 */
    au8_pkt[15] = 0x05u;        /* status count = 5 */

    /* chunk: StatusVector 2 位符号
     *   T=1, S=1
     *   符号: SMALL(01) SMALL(01) NOTRECV(00) SMALL(01) SMALL(01) + 2 个填充(00 00)
     *   = 1 1 | 01 01 00 01 01 00 00
     *   = 0b11010100 01010000 = 0xD450
     */
    au8_pkt[20] = 0xD4u;
    au8_pkt[21] = 0x50u;

    /* 4 个 delta（第 3 个包没收到，不消费）*/
    au8_pkt[22] = 0x04u;        /* +1000µs */
    au8_pkt[23] = 0x04u;        /* +1000µs → 2000 */
    au8_pkt[24] = 0x08u;        /* +2000µs → 4000（这是包3）*/
    au8_pkt[25] = 0x04u;        /* +1000µs → 5000（包4）*/

    CHECK(0 == twcc_feedback_parse(au8_pkt, 28u, &st_fb), "解析成功");
    CHECK(5u == st_fb.u32_packet_count, "5 个包");
    CHECK(4u == st_fb.u32_recv_count, "收到 4 个");

    u32_n = twcc_feedback_collect_arrivals(&st_fb, as64_times, au16_seqs, 32u);
    CHECK(4u == u32_n, "★ 收集到 4 个到达时刻（跳过没收到的）");

    CHECK(5u == au16_seqs[0], "序号 5");
    CHECK(6u == au16_seqs[1], "序号 6");
    CHECK(8u == au16_seqs[2], "★ 序号 8（跳过了 7 —— 证明丢包不输出）");
    CHECK(9u == au16_seqs[3], "序号 9");

    CHECK(1000LL == as64_times[0], "时刻0 = 1000µs");
    CHECK(2000LL == as64_times[1], "时刻1 = 2000µs");
    CHECK(4000LL == as64_times[2], "时刻2 = 4000µs（不因丢包而重置累计）");
    CHECK(5000LL == as64_times[3], "时刻3 = 5000µs");

    /* 容量不足时截断 */
    u32_n = twcc_feedback_collect_arrivals(&st_fb, as64_times, au16_seqs, 2u);
    CHECK(2u == u32_n, "容量 2 时只收集 2 个（不越界）");
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("================================================\n");
    printf("  TWCC 反馈解析单元测试（关卡 9）\n");
    printf("  含 pion/rtcp 的真实字节向量\n");
    printf("================================================\n");

    test_vector_example1();
    test_status_vector();
    test_status_vector_1bit();
    test_runlength_multibyte();
    test_tolerance();
    test_collect_arrivals();

    printf("\n================================================\n");
    if (0 == g_failed)
    {
        printf("  \033[32m全部通过\033[0m：%d 项断言\n", g_total);
    }
    else
    {
        printf("  \033[31m失败 %d / %d\033[0m 项断言\n", g_failed, g_total);
    }
    printf("================================================\n");

    return (0 == g_failed) ? 0 : 1;
}
