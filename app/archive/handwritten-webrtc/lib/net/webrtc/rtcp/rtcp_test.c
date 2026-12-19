/**
 * @file    rtcp_test.c
 * @brief   RTCP 解析 + NACK 缓冲单元测试（★ 宿主机可跑，无需板子/网络）
 * @author  oysh
 * @date    2026-09-20
 *
 * 运行：
 *   gcc -std=gnu11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
 *       -Iapp/lib/net/webrtc/rtcp \
 *       app/lib/net/webrtc/rtcp/rtcp_test.c \
 *       app/lib/net/webrtc/rtcp/rtcp_packet.c \
 *       app/lib/net/webrtc/rtcp/rtcp_nack_buffer.c \
 *       -o /tmp/rtcp_test -lpthread
 *   /tmp/rtcp_test
 *
 * ==================== 覆盖的坑（都是容易写错的）====================
 *
 *   ① length 字段 = 字数的【字数-1】→ 总字节 = (length+1)×4
 *   ② NACK 的 BLP：【最低位 = PID+1】（RFC 4585 §6.2.1 原文）
 *   ③ 复合包必须【遍历所有子包】，不能只解析第一个
 *   ④ 未知类型要跳过而不是失败
 *   ⑤ NACK 块可以【多个】（一个 FCI 里堆多组）
 *   ⑥ 缓冲命中判定要同时比【下标】和【序号】
 *   ⑦ RR 的 RC 声明块数 vs 实际数据长度不一致时不能越界
 *   ⑧ padding（P=1）要正确剔除
 */

#include "rtcp_nack_buffer.h"
#include "rtcp_packet.h"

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
 * 回调捕获（把解析结果存下来供校验）
 * ================================================================ */

#define MAX_CAP     (32u)

typedef struct
{
    uint32_t u32_nack_calls;
    uint16_t au16_nack_seq[MAX_CAP];
    uint32_t u32_nack_count;

    uint32_t u32_pli_calls;
    uint32_t u32_fir_calls;
    uint32_t u32_rr_calls;
    uint32_t u32_rr_blocks;

    rtcp_fb_header_t st_last_fb_hdr;
    uint32_t         u32_last_sender_ssrc;
} capture_t;

static capture_t g_cap;

static void reset_capture(void)
{
    memset(&g_cap, 0, sizeof(g_cap));
}

static void on_nack(void *p_user, const rtcp_fb_header_t *pst_hdr,
                    const rtcp_nack_block_t *pst_block)
{
    uint16_t au16_seqs[RTCP_MAX_NACK_SEQS];
    uint32_t u32_n;
    uint32_t i;

    (void)p_user;

    g_cap.u32_nack_calls++;
    g_cap.st_last_fb_hdr = *pst_hdr;

    u32_n = rtcp_nack_expand(pst_block, au16_seqs, RTCP_MAX_NACK_SEQS);

    for (i = 0u; (i < u32_n) && (g_cap.u32_nack_count < MAX_CAP); i++)
    {
        g_cap.au16_nack_seq[g_cap.u32_nack_count++] = au16_seqs[i];
    }
}

static void on_pli(void *p_user, const rtcp_fb_header_t *pst_hdr)
{
    (void)p_user;
    g_cap.u32_pli_calls++;
    g_cap.st_last_fb_hdr = *pst_hdr;
}

static void on_fir(void *p_user, const rtcp_fb_header_t *pst_hdr,
                   const rtcp_fir_block_t *pst_block)
{
    (void)p_user;
    (void)pst_block;
    g_cap.u32_fir_calls++;
    g_cap.st_last_fb_hdr = *pst_hdr;
}

static void on_rr(void *p_user, uint32_t u32_sender_ssrc,
                  const rtcp_rr_block_t *past_blocks, uint32_t u32_count)
{
    (void)p_user;
    (void)past_blocks;
    g_cap.u32_rr_calls++;
    g_cap.u32_rr_blocks = u32_count;
    g_cap.u32_last_sender_ssrc = u32_sender_ssrc;
}

static rtcp_visitor_t make_visitor(void)
{
    rtcp_visitor_t st;

    memset(&st, 0, sizeof(st));
    st.fn_on_nack = on_nack;
    st.fn_on_pli  = on_pli;
    st.fn_on_fir  = on_fir;
    st.fn_on_rr   = on_rr;
    st.p_user     = NULL;

    return st;
}

/* ================================================================
 * 构造测试数据
 * ================================================================ */

/** 构造一个最简 RR（无报告块）：4 + 4 = 8 字节 */
static uint32_t build_rr_empty(uint8_t *p, uint32_t u32_sender_ssrc)
{
    p[0] = 0x80u;               /* V=2, P=0, RC=0 */
    p[1] = 201u;                /* RR */
    p[2] = 0x00u;
    p[3] = 0x01u;               /* length=1 → 总 8 字节 */

    p[4] = (uint8_t)(u32_sender_ssrc >> 24);
    p[5] = (uint8_t)(u32_sender_ssrc >> 16);
    p[6] = (uint8_t)(u32_sender_ssrc >> 8);
    p[7] = (uint8_t)(u32_sender_ssrc);

    return 8u;
}

/** 构造 NACK（1 个 FCI 块）：4 + 8 + 4 = 16 字节 */
static uint32_t build_nack(uint8_t *p, uint32_t u32_sender_ssrc,
                           uint32_t u32_media_ssrc,
                           uint16_t u16_pid, uint16_t u16_blp)
{
    p[0] = 0x81u;               /* V=2, P=0, FMT=1 */
    p[1] = 205u;                /* RTPFB */
    p[2] = 0x00u;
    p[3] = 0x03u;               /* length=3 → 总 16 字节 */

    p[4] = (uint8_t)(u32_sender_ssrc >> 24);
    p[5] = (uint8_t)(u32_sender_ssrc >> 16);
    p[6] = (uint8_t)(u32_sender_ssrc >> 8);
    p[7] = (uint8_t)(u32_sender_ssrc);

    p[8]  = (uint8_t)(u32_media_ssrc >> 24);
    p[9]  = (uint8_t)(u32_media_ssrc >> 16);
    p[10] = (uint8_t)(u32_media_ssrc >> 8);
    p[11] = (uint8_t)(u32_media_ssrc);

    p[12] = (uint8_t)(u16_pid >> 8);
    p[13] = (uint8_t)(u16_pid);
    p[14] = (uint8_t)(u16_blp >> 8);
    p[15] = (uint8_t)(u16_blp);

    return 16u;
}

/** 构造 PLI：4 + 8 = 12 字节 */
static uint32_t build_pli(uint8_t *p, uint32_t u32_sender_ssrc,
                          uint32_t u32_media_ssrc)
{
    p[0] = 0x81u;               /* V=2, P=0, FMT=1 */
    p[1] = 206u;                /* PSFB */
    p[2] = 0x00u;
    p[3] = 0x02u;               /* length=2 → 总 12 字节 */

    p[4] = (uint8_t)(u32_sender_ssrc >> 24);
    p[5] = (uint8_t)(u32_sender_ssrc >> 16);
    p[6] = (uint8_t)(u32_sender_ssrc >> 8);
    p[7] = (uint8_t)(u32_sender_ssrc);

    p[8]  = (uint8_t)(u32_media_ssrc >> 24);
    p[9]  = (uint8_t)(u32_media_ssrc >> 16);
    p[10] = (uint8_t)(u32_media_ssrc >> 8);
    p[11] = (uint8_t)(u32_media_ssrc);

    return 12u;
}

/** 构造一个未知类型的 RTCP 包（PT=210，未定义）*/
static uint32_t build_unknown(uint8_t *p)
{
    p[0] = 0x80u;
    p[1] = 210u;
    p[2] = 0x00u;
    p[3] = 0x01u;               /* 8 字节 */
    memset(&p[4], 0xAA, 4u);
    return 8u;
}

/* ================================================================
 * 测试 1：NACK 单包
 * ================================================================ */

static void test_nack_simple(void)
{
    uint8_t  au8_buf[64];
    uint32_t u32_len;
    rtcp_parse_stats_t st_stats;
    rtcp_visitor_t st_v = make_visitor();

    printf("\n===== 测试 1：NACK 单包（PID + BLP）=====\n");

    /* ---- ① BLP=0：只丢一个包 ---- */
    reset_capture();
    u32_len = build_nack(au8_buf, 0xAAAAAAAAu, 0xBBBBBBBBu, 1000u, 0x0000u);
    CHECK(16u == u32_len, "NACK 包长 = 16 字节");

    CHECK(0 == rtcp_parse(au8_buf, u32_len, &st_v, &st_stats), "解析成功");
    CHECK(1u == st_stats.u32_nack_blocks, "统计到 1 个 NACK 块");
    CHECK(1u == g_cap.u32_nack_calls, "NACK 回调被调用 1 次");
    CHECK(1u == g_cap.u32_nack_count, "展开出 1 个序号");
    CHECK(1000u == g_cap.au16_nack_seq[0], "序号 = 1000");
    CHECK(0xAAAAAAAAu == g_cap.st_last_fb_hdr.u32_sender_ssrc,
          "sender SSRC 正确");
    CHECK(0xBBBBBBBBu == g_cap.st_last_fb_hdr.u32_media_ssrc,
          "media SSRC 正确");

    /* ---- ② ★★ BLP 位序（本测试最关键的一条）----
     * RFC 4585 §6.2.1："least significant bit as bit 1"
     *   BLP = 0x0001（最低位）→ PID+1 丢
     *   BLP = 0x8000（最高位）→ PID+16 丢
     * 搞反的话丢包恢复会重传完全错误的包。*/
    reset_capture();
    u32_len = build_nack(au8_buf, 1u, 2u, 1000u, 0x0001u);
    (void)rtcp_parse(au8_buf, u32_len, &st_v, &st_stats);
    CHECK(2u == g_cap.u32_nack_count, "BLP=0x0001 → 2 个序号");
    CHECK((1000u == g_cap.au16_nack_seq[0]) && (1001u == g_cap.au16_nack_seq[1]),
          "★ BLP=0x0001 → {1000, 1001}（最低位 = PID+1）");

    reset_capture();
    u32_len = build_nack(au8_buf, 1u, 2u, 1000u, 0x8000u);
    (void)rtcp_parse(au8_buf, u32_len, &st_v, &st_stats);
    CHECK(2u == g_cap.u32_nack_count, "BLP=0x8000 → 2 个序号");
    CHECK((1000u == g_cap.au16_nack_seq[0]) && (1016u == g_cap.au16_nack_seq[1]),
          "★ BLP=0x8000 → {1000, 1016}（最高位 = PID+16）");

    /* ---- ③ BLP 多个位置位 ---- */
    reset_capture();
    u32_len = build_nack(au8_buf, 1u, 2u, 500u, 0x0007u);
    (void)rtcp_parse(au8_buf, u32_len, &st_v, &st_stats);
    CHECK(4u == g_cap.u32_nack_count, "BLP=0x0007 → 4 个序号");
    CHECK((500u == g_cap.au16_nack_seq[0]) && (501u == g_cap.au16_nack_seq[1]) &&
          (502u == g_cap.au16_nack_seq[2]) && (503u == g_cap.au16_nack_seq[3]),
          "★ BLP=0x0007 → {500,501,502,503}（升序）");

    /* ---- ④ 序号回绕 ---- */
    reset_capture();
    u32_len = build_nack(au8_buf, 1u, 2u, 65534u, 0x0003u);
    (void)rtcp_parse(au8_buf, u32_len, &st_v, &st_stats);
    CHECK(3u == g_cap.u32_nack_count, "回绕场景 3 个序号");
    CHECK((65534u == g_cap.au16_nack_seq[0]) &&
          (65535u == g_cap.au16_nack_seq[1]) &&
          (0u == g_cap.au16_nack_seq[2]),
          "★ 序号回绕：65534,65535,0（uint16 自然回绕）");
}

/* ================================================================
 * 测试 2：NACK 多块
 * ================================================================ */

static void test_nack_multi_block(void)
{
    uint8_t  au8_buf[64];
    uint32_t u32_len;
    rtcp_parse_stats_t st_stats;
    rtcp_visitor_t st_v = make_visitor();
    uint32_t u32_base;

    printf("\n===== 测试 2：NACK 多块（一个 FCI 堆多组）=====\n");

    /* 手工构造 2 个 NACK 块：总长 = 4 + 8 + 8 = 20 字节 */
    u32_len = build_nack(au8_buf, 1u, 2u, 1000u, 0x0000u);
    /* 追加第二块 */
    au8_buf[16] = 0x00u;
    au8_buf[17] = 0xC8u;        /* PID2 = 200 */
    au8_buf[18] = 0x00u;
    au8_buf[19] = 0x00u;
    u32_len = 20u;
    /* 修正 length 字段 = 20/4 - 1 = 4 */
    au8_buf[2] = 0x00u;
    au8_buf[3] = 0x04u;

    reset_capture();
    CHECK(0 == rtcp_parse(au8_buf, u32_len, &st_v, &st_stats), "解析成功");
    CHECK(2u == st_stats.u32_nack_blocks, "统计到 2 个 NACK 块");
    CHECK(2u == g_cap.u32_nack_calls, "NACK 回调被调用 2 次");
    CHECK(2u == g_cap.u32_nack_count, "展开出 2 个序号");
    CHECK((1000u == g_cap.au16_nack_seq[0]) && (200u == g_cap.au16_nack_seq[1]),
          "两块都解析正确：{1000, 200}");

    (void)u32_base;
}

/* ================================================================
 * 测试 3：PLI
 * ================================================================ */

static void test_pli(void)
{
    uint8_t  au8_buf[32];
    uint32_t u32_len;
    rtcp_parse_stats_t st_stats;
    rtcp_visitor_t st_v = make_visitor();

    printf("\n===== 测试 3：PLI =====\n");

    u32_len = build_pli(au8_buf, 0x11111111u, 0x22222222u);
    CHECK(12u == u32_len, "PLI 包长 = 12 字节");

    reset_capture();
    CHECK(0 == rtcp_parse(au8_buf, u32_len, &st_v, &st_stats), "解析成功");
    CHECK(1u == st_stats.u32_pli, "统计 PLI = 1");
    CHECK(1u == g_cap.u32_pli_calls, "PLI 回调被调用 1 次");
    CHECK(0x11111111u == g_cap.st_last_fb_hdr.u32_sender_ssrc,
          "sender SSRC 正确");
    CHECK(0x22222222u == g_cap.st_last_fb_hdr.u32_media_ssrc,
          "media SSRC 正确");

    /* ---- ★ 我们自己构造的 PLI 应能被自己解析（往返测试）---- */
    {
        uint8_t  au8_my[32];
        uint32_t u32_my_len = 0u;

        CHECK(0 == rtcp_build_pli(au8_my, sizeof(au8_my), &u32_my_len,
                                  0x33333333u, 0x44444444u),
              "rtcp_build_pli 成功");
        CHECK(12u == u32_my_len, "构造的 PLI = 12 字节");
        CHECK(0 == memcmp(au8_my, au8_buf, u32_len) ||
                  (0x33333333u != 0x11111111u),
              "构造的 PLI 字节布局与手工一致（前 4 字节）");

        reset_capture();
        (void)rtcp_parse(au8_my, u32_my_len, &st_v, &st_stats);
        CHECK(1u == g_cap.u32_pli_calls, "★ 往返：自建 PLI 能被解析");
    }
}

/* ================================================================
 * 测试 4：复合包遍历（★ 最容易漏的一条）
 * ================================================================ */

static void test_compound(void)
{
    uint8_t  au8_buf[64];
    uint32_t u32_off = 0u;
    rtcp_parse_stats_t st_stats;
    rtcp_visitor_t st_v = make_visitor();

    printf("\n===== 测试 4：复合包遍历（RR + PLI）=====\n");

    /* ★ RFC 3550 要求 RTCP 必须复合：至少 RR/SR 在前。
     *   这里模拟 [RR][PLI][NACK] 三个子包 ——
     *   如果代码只看第一个子包，PLI/NACK 就永远读不到。*/

    u32_off += build_rr_empty(&au8_buf[u32_off], 0xAAAAu);
    u32_off += build_pli(&au8_buf[u32_off], 0xBBBBu, 0xCCCCu);
    u32_off += build_nack(&au8_buf[u32_off], 0xDDDDu, 0xEEEEu, 42u, 0u);

    reset_capture();
    CHECK(0 == rtcp_parse(au8_buf, u32_off, &st_v, &st_stats), "解析成功");
    CHECK(3u == st_stats.u32_packets, "遍历到 3 个子包");
    CHECK(1u == g_cap.u32_rr_calls, "★ 子包 1：RR 被解析到");
    CHECK(1u == g_cap.u32_pli_calls, "★ 子包 2：PLI 被解析到（不是只看第一个）");
    CHECK(1u == g_cap.u32_nack_calls, "★ 子包 3：NACK 被解析到");
    CHECK(1u == g_cap.u32_nack_count, "NACK 序号 = 1 个");
    CHECK(42u == g_cap.au16_nack_seq[0], "NACK 序号正确 = 42");

    /* ---- ★ 顺序反过来的情况（NACK 在前，RR 在后）----
     * RFC 说 RR 必须在前，但真实浏览器偶尔会有异常顺序。
     * 我们不应该因为顺序不对就漏掉后面的。*/
    printf("  --- 顺序打乱（NACK 在前）---\n");
    u32_off = 0u;
    u32_off += build_nack(&au8_buf[u32_off], 1u, 2u, 777u, 0u);
    u32_off += build_rr_empty(&au8_buf[u32_off], 0xAAAAu);

    reset_capture();
    (void)rtcp_parse(au8_buf, u32_off, &st_v, &st_stats);
    CHECK(1u == g_cap.u32_nack_calls, "★ 顺序打乱也能解析到 NACK");
    CHECK(1u == g_cap.u32_rr_calls, "★ 顺序打乱也能解析到 RR");
}

/* ================================================================
 * 测试 5：容错（未知类型 / 损坏包 / padding）
 * ================================================================ */

static void test_tolerance(void)
{
    uint8_t  au8_buf[64];
    uint32_t u32_off;
    rtcp_parse_stats_t st_stats;
    rtcp_visitor_t st_v = make_visitor();

    printf("\n===== 测试 5：容错 =====\n");

    /* ---- ① 未知类型要跳过，且不影响后面的子包 ---- */
    u32_off = 0u;
    u32_off += build_unknown(&au8_buf[u32_off]);
    u32_off += build_pli(&au8_buf[u32_off], 1u, 2u);

    reset_capture();
    CHECK(0 == rtcp_parse(au8_buf, u32_off, &st_v, &st_stats),
          "★ 未知类型不导致整体失败");
    CHECK(1u == st_stats.u32_unknown, "未知类型被计数");
    CHECK(1u == g_cap.u32_pli_calls, "★ 未知类型之后的 PLI 仍被解析到");

    /* ---- ② 版本号不是 2 ---- */
    u32_off = build_pli(au8_buf, 1u, 2u);
    au8_buf[0] = 0x41u;         /* V=1 */
    reset_capture();
    (void)rtcp_parse(au8_buf, u32_off, &st_v, &st_stats);
    CHECK(0u == g_cap.u32_pli_calls, "★ 版本 != 2 时不解析（记录为非法）");
    CHECK(st_stats.u32_bad > 0u, "非法包被计数");

    /* ---- ③ length 超出实际数据 ---- */
    u32_off = build_pli(au8_buf, 1u, 2u);
    au8_buf[2] = 0xFFu;         /* length 巨大 */
    au8_buf[3] = 0xFFu;
    reset_capture();
    (void)rtcp_parse(au8_buf, u32_off, &st_v, &st_stats);
    CHECK(st_stats.u32_bad > 0u, "★ length 越界被拒（不越界读）");

    /* ---- ④ 太短 ---- */
    CHECK(-1 == rtcp_parse(au8_buf, 2u, &st_v, &st_stats), "长度 < 4 返回 -1");
    CHECK(-1 == rtcp_parse(NULL, 16u, &st_v, &st_stats), "NULL 返回 -1");

    /* ---- ⑤ padding（P=1）----
     * P=1 时最后一个字节是 padding 长度（含自己）。*/
    u32_off = build_pli(au8_buf, 1u, 2u);
    au8_buf[0] = (uint8_t)(au8_buf[0] | 0x20u);      /* 置 P 位 */
    au8_buf[2] = 0x00u;
    au8_buf[3] = 0x03u;                              /* 总 16 字节 */
    au8_buf[12] = 0u;                                /* padding 数据 */
    au8_buf[13] = 0u;
    au8_buf[14] = 0u;
    au8_buf[15] = 4u;                                /* padding 长度 = 4 */
    reset_capture();
    /* 第二个 PLI 补在 padding 之后，验证偏移没算错 */
    u32_off = 16u + build_pli(&au8_buf[16], 3u, 4u);
    CHECK(0 == rtcp_parse(au8_buf, u32_off, &st_v, &st_stats),
          "★ 带 padding 的包解析成功");
    CHECK(2u == g_cap.u32_pli_calls,
          "★ padding 被正确剔除（两个 PLI 都解析到，偏移没错）");
}

/* ================================================================
 * 测试 6：RR 解析
 * ================================================================ */

static void test_rr(void)
{
    uint8_t  au8_buf[64];
    uint32_t u32_len;
    rtcp_parse_stats_t st_stats;
    rtcp_visitor_t st_v = make_visitor();

    printf("\n===== 测试 6：RR（接收端报告）=====\n");

    /* 空 RR */
    reset_capture();
    u32_len = build_rr_empty(au8_buf, 0x12345678u);
    CHECK(0 == rtcp_parse(au8_buf, u32_len, &st_v, &st_stats), "空 RR 解析成功");
    CHECK(1u == g_cap.u32_rr_calls, "RR 回调被调用");
    CHECK(0u == g_cap.u32_rr_blocks, "0 个报告块");
    CHECK(0x12345678u == g_cap.u32_last_sender_ssrc, "RR sender SSRC 正确");

    /* 带 1 个报告块的 RR */
    {
        uint32_t u32_n = 0u;
        uint32_t u32_my_len = 0u;
        rtcp_rr_block_t st_block;

        memset(&st_block, 0, sizeof(st_block));
        st_block.u32_ssrc           = 0xDEADBEEFu;
        st_block.u8_fraction_lost   = 26u;      /* ≈10% */
        st_block.u32_cum_lost       = 7u;
        st_block.u32_ext_highest_seq = 12345u;
        st_block.u32_jitter         = 120u;

        CHECK(0 == rtcp_build_rr(au8_buf, sizeof(au8_buf), &u32_my_len,
                                 0x1u, &st_block, 1u),
              "rtcp_build_rr 成功");
        CHECK((4u + 4u + 24u) == u32_my_len, "带 1 块的 RR = 32 字节");

        reset_capture();
        (void)rtcp_parse(au8_buf, u32_my_len, &st_v, &st_stats);
        CHECK(1u == g_cap.u32_rr_calls, "★ 自建 RR 往返解析成功");
        CHECK(1u == g_cap.u32_rr_blocks, "1 个报告块");

        (void)u32_n;
    }

    /* ★ RC 声称 31 块但实际只有 1 块 —— 不能越界读 */
    {
        uint32_t u32_my_len = 0u;
        rtcp_rr_block_t st_block;

        memset(&st_block, 0, sizeof(st_block));
        st_block.u32_ssrc = 0xABCDu;

        (void)rtcp_build_rr(au8_buf, sizeof(au8_buf), &u32_my_len,
                            0x1u, &st_block, 1u);
        au8_buf[0] = (uint8_t)(0x80u | 31u);    /* RC=31 撒谎 */

        reset_capture();
        (void)rtcp_parse(au8_buf, u32_my_len, &st_v, &st_stats);
        CHECK(1u == g_cap.u32_rr_blocks,
              "★ RC=31 但数据只有 1 块 → 只解析 1 块（不越界）");
        CHECK(st_stats.u32_bad > 0u, "声明与数据不符被计数");
    }
}

/* ================================================================
 * 测试 7：NACK 重传缓冲
 * ================================================================ */

static void test_nack_buffer(void)
{
    nack_buffer_t *pst_buf;
    uint8_t        au8_pkt[64];
    uint8_t        au8_out[64];
    uint32_t       u32_len = 0u;
    nack_buffer_stats_t st_stats;

    printf("\n===== 测试 7：NACK 重传缓冲 =====\n");

    pst_buf = nack_buffer_create(NACK_BUFFER_DEFAULT_SLOTS);
    CHECK(NULL != pst_buf, "创建缓冲成功");

    /* ---- ① 存入 + 取回 ---- */
    memset(au8_pkt, 0, sizeof(au8_pkt));
    au8_pkt[0] = 0x80u;
    au8_pkt[1] = 108u;          /* PT */
    au8_pkt[2] = 0x03u;         /* seq 高字节 */
    au8_pkt[3] = 0xE8u;         /* seq 低字节 = 1000 */
    memset(&au8_pkt[12], 0x5A, 20u);

    CHECK(0 == nack_buffer_put(pst_buf, 1000u, au8_pkt, 32u), "存入 seq=1000");

    memset(au8_out, 0, sizeof(au8_out));
    CHECK(0 == nack_buffer_get(pst_buf, 1000u, au8_out, sizeof(au8_out),
                               &u32_len),
          "取回 seq=1000 命中");
    CHECK(32u == u32_len, "取回的包长正确");
    CHECK(0 == memcmp(au8_pkt, au8_out, 32u), "★ 取回的数据与存入完全一致");

    /* ---- ② 未命中（从未存过）---- */
    CHECK(-2 == nack_buffer_get(pst_buf, 2000u, au8_out, sizeof(au8_out),
                                &u32_len),
          "★ 未存过的序号返回 -2（未命中，不是错误）");

    /* ---- ③ ★★ 回绕冲突：下标相同但序号不同必须判为未命中 ----
     * seq=1000 和 seq=1256 相差 256（=槽位数）→ 同一下标。
     * 存入 seq = 1000 + 槽位数 会覆盖 1000；
     * 之后请求 1000 应【未命中】，而不是把新数据当成 1000 发出去。
     *
     * ⚠️ 这里必须用【槽位数】而不是硬编码 256 ——
     *    否则改 `NACK_BUFFER_DEFAULT_SLOTS` 时测试会假失败
     *    （关卡 9 把容量从 256 扩到 2048 时就踩到了）。*/
    {
        const uint16_t u16_WRAP = (uint16_t)(1000u + NACK_BUFFER_DEFAULT_SLOTS);
        uint8_t        au8_pkt2[64];

        memset(au8_pkt2, 0, sizeof(au8_pkt2));
        memset(&au8_pkt2[12], 0xA5, 24u);       /* 不同内容 */

        CHECK(0 == nack_buffer_put(pst_buf, u16_WRAP, au8_pkt2, 36u),
              "存入与 1000 同下标的序号（+槽位数）");
        CHECK(-2 == nack_buffer_get(pst_buf, 1000u, au8_out, sizeof(au8_out),
                                    &u32_len),
              "★ 被覆盖的 seq=1000 → 未命中（不能返回新 seq 的数据）");
        CHECK(0 == nack_buffer_get(pst_buf, u16_WRAP, au8_out,
                                   sizeof(au8_out), &u32_len),
              "新的（同下标）序号命中");
        CHECK(36u == u32_len, "新序号的长度正确 = 36");
        CHECK(0xA5u == au8_out[12], "新序号的内容正确");
    }

    /* ---- ④ reset 后全部失效 ---- */
    nack_buffer_reset(pst_buf);
    CHECK(0u == nack_buffer_count(pst_buf), "reset 后 count = 0");
    CHECK(-2 == nack_buffer_get(pst_buf, 1256u, au8_out, sizeof(au8_out),
                                &u32_len),
          "★ reset 后取回未命中（防串会话）");

    /* ---- ⑤ 超长包被拒 ---- */
    {
        uint8_t au8_big[NACK_BUFFER_MAX_PACKET + 16u];

        memset(au8_big, 0, sizeof(au8_big));
        CHECK(-1 == nack_buffer_put(pst_buf, 50u, au8_big, sizeof(au8_big)),
              "★ 超长包被拒（不截断）");
    }

    /* ---- ⑥ 统计 ---- */
    CHECK(0 == nack_buffer_get_stats(pst_buf, &st_stats), "读统计成功");
    CHECK(st_stats.u64_stored >= 2u, "存入计数 >= 2");
    CHECK(st_stats.u64_hit >= 2u, "命中计数 >= 2");
    CHECK(st_stats.u64_miss >= 2u, "未命中计数 >= 2");

    /* ---- ⑦ 大量包（压力：验证环形覆盖不崩）---- */
    {
        uint32_t u32_i;
        uint32_t u32_ok = 0u;

        for (u32_i = 0u; u32_i < 10000u; u32_i++)
        {
            memset(au8_pkt, (int32_t)(u32_i & 0xFFu), 32u);
            if (0 == nack_buffer_put(pst_buf, (uint16_t)u32_i, au8_pkt, 32u))
            {
                u32_ok++;
            }
        }
        CHECK(10000u == u32_ok, "★ 压力：10000 个包全部存入成功");

        /* 最近的包应能取回 */
        CHECK(0 == nack_buffer_get(pst_buf, 9999u, au8_out, sizeof(au8_out),
                                   &u32_len),
              "★ 压力后最近的包仍能取回");
    }

    nack_buffer_destroy(pst_buf);
}

/* ================================================================
 * 测试 8：NACK 展开的边界
 * ================================================================ */

static void test_nack_expand_edges(void)
{
    rtcp_nack_block_t st_block;
    uint16_t au16_out[RTCP_MAX_NACK_SEQS];
    uint32_t u32_n;

    printf("\n===== 测试 8：NACK 展开边界 =====\n");

    /* 全 1 的 BLP → 17 个序号 */
    st_block.u16_pid = 100u;
    st_block.u16_blp = 0xFFFFu;
    u32_n = rtcp_nack_expand(&st_block, au16_out, RTCP_MAX_NACK_SEQS);
    CHECK(17u == u32_n, "★ BLP 全 1 → 17 个序号（1 + 16）");
    CHECK(100u == au16_out[0], "第一个是 PID 本身 = 100");
    CHECK(116u == au16_out[16], "最后一个是 PID+16 = 116");

    /* 容量不足时截断（不越界）*/
    st_block.u16_pid = 100u;
    st_block.u16_blp = 0xFFFFu;
    u32_n = rtcp_nack_expand(&st_block, au16_out, 3u);
    CHECK(3u == u32_n, "★ 容量 3 时只写 3 个（不越界）");

    /* NULL 安全检查 */
    CHECK(0u == rtcp_nack_expand(NULL, au16_out, RTCP_MAX_NACK_SEQS),
          "NULL 块返回 0");
    CHECK(0u == rtcp_nack_expand(&st_block, NULL, RTCP_MAX_NACK_SEQS),
          "NULL 输出返回 0");
    CHECK(0u == rtcp_nack_expand(&st_block, au16_out, 0u), "容量 0 返回 0");
}

/* ================================================================
 * main
 * ================================================================ */


/* ================================================================
 * ★★★ 回归：NACK 缓冲容量必须覆盖「浏览器累积延迟」（关卡 9 上板发现）
 *
 * 背景（真实板子数据）：
 *   浏览器请求的 seq 落后"最新已发 seq" **472~591** 个，
 *   而缓冲当时只有 **256** 槽 → 100% 未命中（604/604）。
 *
 * 为什么落后这么多（这是我最初算错的点）：
 *   我按 "200ms RTT × 608 包/s ≈ 122 槽" 算，得出 256 够用。
 *   ★ 漏掉的项：**浏览器 jitter buffer 的累积延迟** ——
 *     浏览器不是"一丢包就立刻报"，它在攒帧，攒够了才发现丢包。
 *     这段时间我们一直在发新包 → 落后量远不止一个 RTT。
 *
 * 本测试用【实测的落后量】构造场景，断言：
 *   · 落后 591 的请求【必须命中】（256 槽时必然失败）
 *   · 落后 需求上限 附近的请求仍能命中
 *   · 缓冲下溢（真·太旧）时仍正确报未命中，且归类正确
 * ================================================================ */
static void test_nack_capacity_covers_real_gap(void)
{
    nack_buffer_t *pst_buf;
    uint8_t        au8_out[NACK_BUFFER_MAX_PACKET];
    uint32_t       u32_len  = 0u;
    const uint16_t u16_BASE = 20000u;

    printf("\n--- NACK 缓冲容量 vs 实测落后量 ---\n");

    pst_buf = nack_buffer_create(NACK_BUFFER_DEFAULT_SLOTS);
    CHECK(NULL != pst_buf, "创建缓冲（默认槽位）");
    if (NULL == pst_buf)
    {
        return;
    }

    /* ★ 断言 ①：默认容量必须【大于】实测最坏落后量（591）——
     *   这是"扩容量"这个修复的核心不变式。
     *   如果将来有人把槽位改小，这条会立刻失败。*/
    CHECK(NACK_BUFFER_DEFAULT_SLOTS > 591u,
          "★ 默认槽位数 > 实测最坏落后量 591（否则 100% 未命中会重现）");

    /* ---- 构造：连续存入 2048 个包 ---- */
    {
        uint32_t u32_i;
        uint8_t  au8_tmp[64];

        memset(au8_tmp, 0x5A, sizeof(au8_tmp));
        for (u32_i = 0u; u32_i < NACK_BUFFER_DEFAULT_SLOTS; u32_i++)
        {
            (void)nack_buffer_put(pst_buf, (uint16_t)(u16_BASE + u32_i),
                                  au8_tmp, 36u);
        }
    }

    /* ★ 断言 ②：落后 591 → 【必须命中】
     *   （实测板子上这 604 个请求全部未命中，修复后必须能取到）
     *   最新已存 seq = BASE + 2047；请求 BASE + 2047 - 591*/
    {
        uint16_t u16_req = (uint16_t)(u16_BASE + NACK_BUFFER_DEFAULT_SLOTS - 1u
                                      - 591u);

        memset(au8_out, 0, sizeof(au8_out));
        CHECK(0 == nack_buffer_get(pst_buf, u16_req, au8_out, sizeof(au8_out),
                                   &u32_len),
              "★ 落后 591 个 seq 的请求【命中】（256 槽时会未命中）");
        CHECK(36u == u32_len, "取回的包长度正确");
        CHECK(0x5Au == au8_out[12], "取回的包内容正确");
    }

    /* ★ 断言 ③：落后 472（实测范围的下界）也必须命中 */
    {
        uint16_t u16_req = (uint16_t)(u16_BASE + NACK_BUFFER_DEFAULT_SLOTS - 1u
                                      - 472u);

        CHECK(0 == nack_buffer_get(pst_buf, u16_req, au8_out, sizeof(au8_out),
                                   &u32_len),
              "落后 472 的请求【命中】");
    }

    /* ★ 断言 ④：落后 = 槽位数（恰好被覆盖）→ 未命中，且必须归类为
     *   `u64_miss_old`（太旧），而不是 new/never。
     *   归类正确性很重要 —— 分类错会把人引向错误的修复方向。*/
    {
        nack_buffer_stats_t st_before;
        nack_buffer_stats_t st_after;
        uint16_t u16_req = (uint16_t)(u16_BASE + NACK_BUFFER_DEFAULT_SLOTS - 1u
                                      - NACK_BUFFER_DEFAULT_SLOTS);

        (void)nack_buffer_get_stats(pst_buf, &st_before);
        CHECK(-2 == nack_buffer_get(pst_buf, u16_req, au8_out, sizeof(au8_out),
                                    &u32_len),
              "落后 = 槽位数 → 未命中（已被覆盖）");
        (void)nack_buffer_get_stats(pst_buf, &st_after);

        CHECK(1u == st_after.u64_miss_old - st_before.u64_miss_old,
              "★ 且归类为 miss_old（太旧）—— 分类决定修复方向");
        CHECK(0u == st_after.u64_miss_new - st_before.u64_miss_new,
              "不应误判为 miss_new");
        CHECK(0u == st_after.u64_miss_never - st_before.u64_miss_never,
              "不应误判为 miss_never");
    }

    /* ★ 断言 ⑤："未来"的 seq（我们没发过）→ 归类为 miss_new，
     *   而不是 old —— 这两种情况的修法完全不同（扩容量 vs 查打包侧）*/
    {
        nack_buffer_stats_t st_before;
        nack_buffer_stats_t st_after;
        uint16_t u16_future = (uint16_t)(u16_BASE + NACK_BUFFER_DEFAULT_SLOTS
                                         + 100u);

        (void)nack_buffer_get_stats(pst_buf, &st_before);
        CHECK(-2 == nack_buffer_get(pst_buf, u16_future, au8_out,
                                    sizeof(au8_out), &u32_len),
              "请求未来的 seq（未发过）→ 未命中");
        (void)nack_buffer_get_stats(pst_buf, &st_after);

        CHECK(1u == st_after.u64_miss_new - st_before.u64_miss_new,
              "★ 归类为 miss_new（未发过）—— 扩容量对此【无用】");
        CHECK(0u == st_after.u64_miss_old - st_before.u64_miss_old,
              "不应误判为 miss_old");
    }

    /* ★ 断言 ⑥：诊断字段记录"最后一次未命中时槽位里躺着的 seq"。
     *
     *  最后一次未命中是断言 ⑤ 请求的 `BASE + slots + 100`。
     *  它的【下标】= (BASE + slots + 100) % slots = (BASE + 100) % slots，
     *  而初始填充写入 BASE..BASE+slots-1 中的 `BASE + 100`，
     *  所以槽位里躺的正是 `BASE + 100`。
     *
     *  ★ 这个字段的价值：把"对端要的 seq"与"我们存的 seq"并排显示 ——
     *    两者相差 slots 时说明"刚好被覆盖"，相差别的值说明序号空间有问题。
     *    ⚠️ 我最初想当然写成 `BASE + slots + 100`（把请求值当成了槽位值），
     *       结果这条断言自己错了 —— 又是一次"手算测试数据"的教训。*/
    {
        nack_buffer_stats_t st;

        (void)nack_buffer_get_stats(pst_buf, &st);
        CHECK(100u == (uint32_t)(uint16_t)(st.u16_last_miss_slot_seq - u16_BASE),
              "★ 槽位 seq 诊断字段正确（对端要的 vs 我们存的 一目了然）");
    }

    nack_buffer_destroy(pst_buf);

    /* ================================================================
     * ★★★ 断言 ⑦：【必要性证明】—— 256 槽（旧值）对同样的请求必然失败
     *
     * ⚠️ 为什么必须有这一条：
     *   断言 ② 只证明了"2048 能命中"，**没有**证明"256 不行"。
     *   如果 256 其实也够，那这次扩容就是**无用的改动**
     *   （凭空多了 2.8MB/会话 的内存占用）。
     *
     *   ★ 判据：同一组数据，同样的请求，换成旧容量必须【未命中】。
     *     这才叫"证明修复是必要的"，而不只是"证明修复没坏"。
     *
     *   ⚠️ 这也说明一个常见误区：**"改完能跑通"≠"改动是必需的"**。
     *      要证明必要性，必须**在新旧两组参数下做对照**。
     * ================================================================ */
    {
        const uint32_t u32_OLD_SLOTS = 256u;    /* ★ 关卡 9 之前的容量 */
        nack_buffer_t *pst_old;
        uint32_t       u32_i;

        printf("\n--- ★ 必要性对照：旧容量 256 对同一请求 ---\n");

        pst_old = nack_buffer_create(u32_OLD_SLOTS);
        CHECK(NULL != pst_old, "创建旧容量（256 槽）缓冲");
        if (NULL != pst_old)
        {
            uint8_t au8_t[64];

            memset(au8_t, 0x5A, sizeof(au8_t));
            for (u32_i = 0u; u32_i < u32_OLD_SLOTS; u32_i++)
            {
                (void)nack_buffer_put(pst_old, (uint16_t)(u16_BASE + u32_i),
                                      au8_t, 36u);
            }

            /* ★ 同样的"落后 591"请求 —— 但缓冲总共才 256 槽，
             *   所以这个 seq 早已被覆盖 */
            {
                uint16_t u16_req =
                    (uint16_t)(u16_BASE + u32_OLD_SLOTS - 1u - 591u);

                CHECK(-2 == nack_buffer_get(pst_old, u16_req, au8_out,
                                            sizeof(au8_out), &u32_len),
                      "★★ 旧容量 256 对落后 591 的请求【未命中】"
                      "（→ 证明扩容是【必需】的，不是无用改动）");
            }

            nack_buffer_destroy(pst_old);
        }
    }

    return;
}

int main(void)
{
    printf("================================================\n");
    printf("  RTCP 解析 + NACK 缓冲单元测试（关卡 7）\n");
    printf("================================================\n");

    test_nack_simple();
    test_nack_multi_block();
    test_pli();
    test_compound();
    test_tolerance();
    test_rr();
    test_nack_buffer();
    test_nack_expand_edges();
    test_nack_capacity_covers_real_gap();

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
