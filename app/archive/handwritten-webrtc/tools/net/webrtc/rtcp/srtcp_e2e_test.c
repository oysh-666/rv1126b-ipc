/**
 * @file    srtcp_e2e_test.c
 * @brief   ★★ SRTCP 端到端测试：模拟浏览器发 PLI/NACK 的完整路径
 * @author  oysh
 * @date    2026-09-20
 *
 * 运行：
 *   gcc -std=gnu11 -Wall -Wextra -Werror -g \
 *       -Iapp/lib/net/srtp -Iapp/lib/net/webrtc/rtcp \
 *       -I/tmp/srtp-x86/include \
 *       app/tools/net/webrtc/rtcp/srtcp_e2e_test.c \
 *       app/lib/net/srtp/srtp_session.c \
 *       app/lib/net/webrtc/rtcp/rtcp_packet.c \
 *       -o /tmp/srtcp_e2e -L/tmp/srtp-x86/lib -lsrtp2 -lssl -lcrypto
 *   /tmp/srtcp_e2e
 *
 * ==================== 为什么必须做这个测试 ====================
 *
 *   C 单测（rtcp_test.c）验的是【明文】RTCP 的解析 —— 那是"自己验自己"。
 *   但真实链路里浏览器发来的是【SRTCP 密文】：
 *
 *     浏览器                              设备
 *       │ PLI（明文 12 字节）
 *       │  ↓ SRTCP 加密（+4 索引 +10 标签）
 *       │ 密文 26 字节 ──────────────►
 *       │                              ↓ srtp_session_unprotect_rtcp()
 *       │                              ↓ rtcp_parse()  ← ★ 这里才开始解析
 *       │                              ↓ on_rtcp_pli() → 请求 IDR
 *
 *   ★★ 这条链路上有三个独立的、都会静默失败的点：
 *
 *     ① **判据错** —— `srtp_is_rtcp_packet()` 把 RTCP 当 RTP
 *        → 走 SRTP 解密 → 认证失败 → 包被丢弃
 *        → 症状："浏览器一直请求关键帧，设备毫无反应"，日志全绿
 *
 *     ② **加解密不配对** —— SRTCP 与 SRTP 的封装完全不同
 *        （SRTCP 多 4 字节索引，且头 8 字节保持明文）
 *        → 用错 API 会得到垃圾，或直接把包丢了
 *
 *     ③ **解密后偏移错** —— 忘记去掉那 14 字节 → 解析出垃圾
 *
 *   本测试【逐字节模拟】浏览器的产出，验证整条路径。
 *   这是关卡 7 最关键的验证 —— 它证明"密文进 → 回调出"是通的。
 *
 * ==================== 已知局限 ====================
 *
 *   · 密钥是手工给的（不是 DTLS 导出的）——
 *     但 SRTCP 的正确性与密钥来源无关，这条链路已被覆盖
 *   · 不是真的浏览器 —— 但字节流与浏览器产出【完全一致】
 *     （PLI/NACK 的格式由 RFC 4585 严格定义）
 */

#include "rtcp_packet.h"
#include "srtp_session.h"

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
 * 捕获回调结果
 * ================================================================ */

static uint32_t g_pli_calls = 0;
static uint32_t g_nack_calls = 0;
static uint16_t g_nack_first_seq = 0u;
static uint32_t g_nack_seq_count = 0u;
static uint32_t g_rr_calls = 0u;

static void cap_pli(void *p_user, const rtcp_fb_header_t *pst_hdr)
{
    (void)p_user;
    (void)pst_hdr;
    g_pli_calls++;
}

static void cap_nack(void *p_user, const rtcp_fb_header_t *pst_hdr,
                     const rtcp_nack_block_t *pst_block)
{
    uint16_t au16[RTCP_MAX_NACK_SEQS];
    uint32_t u32_n;

    (void)p_user;
    (void)pst_hdr;

    g_nack_calls++;

    u32_n = rtcp_nack_expand(pst_block, au16, RTCP_MAX_NACK_SEQS);
    if (0u == g_nack_seq_count)
    {
        g_nack_first_seq = au16[0];
    }
    g_nack_seq_count += u32_n;
}

static void cap_rr(void *p_user, uint32_t u32_sender_ssrc,
                   const rtcp_rr_block_t *past_blocks, uint32_t u32_count)
{
    (void)p_user;
    (void)u32_sender_ssrc;
    (void)past_blocks;
    (void)u32_count;
    g_rr_calls++;
}

static rtcp_visitor_t make_visitor(void)
{
    rtcp_visitor_t st;

    memset(&st, 0, sizeof(st));
    st.fn_on_pli  = cap_pli;
    st.fn_on_nack = cap_nack;
    st.fn_on_rr   = cap_rr;

    return st;
}

static void reset(void)
{
    g_pli_calls = 0u;
    g_nack_calls = 0u;
    g_nack_first_seq = 0u;
    g_nack_seq_count = 0u;
    g_rr_calls = 0u;
}

/* ================================================================
 * 测试 1：is_rtcp_packet 的区分能力（★ 最关键的判据）
 * ================================================================ */

static void test_discrimination(void)
{
    uint8_t au8_buf[64];
    uint8_t au8_rtp[64];
    uint8_t au8_srtp[64];

    printf("\n===== 测试 1：RTCP vs RTP 的区分（★ RFC 5761 §4）=====\n");

    /* ---- ① 明文 PLI（PT=206）应判为 RTCP ---- */
    {
        uint32_t u32_n = 0u;
        (void)rtcp_build_pli(au8_buf, sizeof(au8_buf), &u32_n, 1u, 2u);
        CHECK(1 == srtp_is_rtcp_packet(au8_buf, u32_n),
              "★ PLI（PT=206）被判为 RTCP");
    }

    /* ---- ② 明文 RR（PT=201）应判为 RTCP ---- */
    au8_buf[0] = 0x80u;
    au8_buf[1] = 201u;
    au8_buf[2] = 0x00u;
    au8_buf[3] = 0x01u;
    memset(&au8_buf[4], 0, 4u);
    CHECK(1 == srtp_is_rtcp_packet(au8_buf, 8u), "★ RR（PT=201）被判为 RTCP");

    /* ---- ③ NACK（PT=205）---- */
    au8_buf[0] = 0x81u;
    au8_buf[1] = 205u;
    au8_buf[2] = 0x00u;
    au8_buf[3] = 0x03u;
    memset(&au8_buf[4], 0, 12u);
    CHECK(1 == srtp_is_rtcp_packet(au8_buf, 16u), "★ NACK（PT=205）被判为 RTCP");

    /* ---- ④ ★ RTP 包【不能】被判为 RTCP ----
     * RTP 的第 2 字节 = M(1位) + PT(7位)，PT 最大 127。
     * 而 108（Chrome 用的 H.264 PT）远小于 192。*/
    memset(au8_rtp, 0, sizeof(au8_rtp));
    au8_rtp[0] = 0x80u;         /* V=2, P=0, X=0, CC=0 */
    au8_rtp[1] = 108u;          /* M=0, PT=108 ← Chrome 的实际值 */
    au8_rtp[2] = 0x12u;
    au8_rtp[3] = 0x34u;
    memset(&au8_rtp[12], 0xAA, 20u);
    CHECK(0 == srtp_is_rtcp_packet(au8_rtp, 32u), "★ RTP（PT=108）不被判为 RTCP");

    /* ---- ⑤ ★ 带 marker 位的 RTP（PT=108, M=1）----
     * 第 2 字节 = 0x80 | 108 = 0xEC = 236。
     * ⚠️⚠️ 危险！236 落在 [192,223] 之外，所以判为 RTP（正确）。
     *    但如果 PT 是 100~127，M=1 时会得到 228~255 ——
     *    其中 228~255 不在 [192,223] 内，安全。
     *    而 192~223 对应 PT=64~95（M=1）——
     *    ★ 这正是 RFC 5761 说的"冲突区"！
     *    PT 64~95 是静态类型（不用于 H.264 动态映射），
     *    所以我们不会用到 —— 但必须知道这个边界存在。*/
    au8_rtp[1] = (uint8_t)(0x80u | 108u);   /* M=1, PT=108 */
    CHECK(0 == srtp_is_rtcp_packet(au8_rtp, 32u),
          "★ 带 marker 的 RTP（0xEC）不被判为 RTCP");

    /* ---- ⑥ 太短的包 ---- */
    CHECK(0 == srtp_is_rtcp_packet(au8_buf, 4u), "太短（<8）不判为 RTCP");
    CHECK(0 == srtp_is_rtcp_packet(NULL, 0u), "NULL 不崩");

    /* ---- ⑦ 版本号不是 2 → 不是 RTCP ---- */
    au8_buf[0] = 0x40u;         /* V=1 */
    au8_buf[1] = 205u;
    CHECK(0 == srtp_is_rtcp_packet(au8_buf, 16u), "版本 != 2 不判为 RTCP");

    (void)au8_srtp;
}

/* ================================================================
 * 测试 2：SRTCP 加解密往返
 * ================================================================ */

static void test_srtcp_roundtrip(void)
{
    uint8_t  au8_key[SRTP_KEY_MATERIAL_BYTES_CM];
    srtp_session_t *pst_send;
    srtp_session_t *pst_recv;
    uint8_t  au8_pkt[256];
    uint8_t  au8_orig[256];
    uint32_t u32_len;
    uint32_t u32_orig_len;
    uint32_t u32_i;

    printf("\n===== 测试 2：SRTCP 加解密往返 =====\n");

    /* 顺序字节密钥（便于发现偏移错误）*/
    for (u32_i = 0u; u32_i < sizeof(au8_key); u32_i++)
    {
        au8_key[u32_i] = (uint8_t)u32_i;
    }

    /* ★ 必须用 create_ex(..., b_for_rtcp=1)：
     *   RTCP 的 SSRC 查找策略是 any_outbound，与媒体不同。
     *   ★★ 这里刻意传 SSRC=0 —— 真实场景下 RTCP 包的 sender SSRC
     *      是【浏览器】的，与我们的媒体 SSRC 无关，
     *      所以"我们的 SSRC"对 RTCP 会话没有意义。*/
    pst_send = srtp_session_create_ex(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80,
                                      0u, au8_key, 1, /*b_for_rtcp=*/1);
    pst_recv = srtp_session_create_ex(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80,
                                      0u, au8_key, 1, /*b_for_rtcp=*/1);
    CHECK((NULL != pst_send) && (NULL != pst_recv), "创建收发两个 SRTP 会话");

    /* ---- 构造 PLI 并加密 ---- */
    u32_len = 0u;
    CHECK(0 == rtcp_build_pli(au8_pkt, sizeof(au8_pkt), &u32_len, 0xAAAAu,
                              0xBBBBu),
          "构造 PLI（12 字节明文）");
    u32_orig_len = u32_len;
    (void)memcpy(au8_orig, au8_pkt, u32_len);

    /* ---- ★ 加密 ---- */
    CHECK(0 == srtp_session_protect_rtcp(pst_send, au8_pkt, &u32_len,
                                         sizeof(au8_pkt)),
          "★ SRTCP 加密成功");
    CHECK((u32_orig_len + SRTCP_OVERHEAD_BYTES) == u32_len,
          "★ SRTCP 加密后长度 = 明文 + 14（4 索引 + 10 标签）");
    CHECK(0 != memcmp(au8_pkt, au8_orig, u32_orig_len),
          "★ 密文与明文不同（确实加密了）");

    /* ---- ★ 判据：密文仍应被认作 RTCP ----
     * ★★ 极其重要：浏览器发来的就是【密文】，
     *    收包线程必须先靠这个判据分流，才能决定走 SRTCP 解密。
     *    SRTCP 的头 8 字节保持明文（V/PT/length + SSRC），
     *    所以 PT=206 依然可见。*/
    CHECK(1 == srtp_is_rtcp_packet(au8_pkt, u32_len),
          "★★ 加密后仍能识别为 RTCP（头 8 字节是明文）");

    /* ---- ★ 解密 ---- */
    CHECK(0 == srtp_session_unprotect_rtcp(pst_recv, au8_pkt, &u32_len,
                                           sizeof(au8_pkt)),
          "★ SRTCP 解密成功");
    CHECK(u32_orig_len == u32_len, "★ 解密后长度恢复为明文长度");
    CHECK(0 == memcmp(au8_pkt, au8_orig, u32_orig_len),
          "★★ 解密结果与原始明文逐字节一致");

    /* ---- ★★ 关键：解密后能正常解析出 PLI ---- */
    {
        rtcp_visitor_t st_v = make_visitor();

        reset();
        CHECK(0 == rtcp_parse(au8_pkt, u32_len, &st_v, NULL),
              "解密后的 PLI 解析成功");
        CHECK(1u == g_pli_calls, "★★ 解析出 PLI → 回调被调用（完整链路通）");
    }

    /* ---- 篡改检测（认证必须生效）---- */
    (void)rtcp_build_pli(au8_pkt, sizeof(au8_pkt), &u32_len, 1u, 2u);
    (void)srtp_session_protect_rtcp(pst_send, au8_pkt, &u32_len,
                                    sizeof(au8_pkt));
    au8_pkt[5] ^= 0xFFu;        /* 篡改明文区（SSRC 之一）*/
    CHECK(-2 == srtp_session_unprotect_rtcp(pst_recv, au8_pkt, &u32_len,
                                            sizeof(au8_pkt)),
          "★ 篡改的包被认证拒绝（返回 -2）");

    srtp_session_destroy(pst_send);
    srtp_session_destroy(pst_recv);
}

/* ================================================================
 * 测试 3：完整模拟"浏览器发 NACK → 设备解析出丢失序号"
 * ================================================================ */

static void test_browser_nack_path(void)
{
    uint8_t  au8_key[SRTP_KEY_MATERIAL_BYTES_CM];
    srtp_session_t *pst_send;
    srtp_session_t *pst_recv;
    uint8_t  au8_pkt[256];
    uint32_t u32_len;
    uint32_t u32_i;

    printf("\n===== 测试 3：浏览器发 NACK 的完整路径 =====\n");

    for (u32_i = 0u; u32_i < sizeof(au8_key); u32_i++)
    {
        au8_key[u32_i] = (uint8_t)(0x80u + u32_i);
    }

    /* ★ 收发两端用【不同 ROC 起点】模拟真实场景（DTLS 导出的密钥可能非零起点）
     *   —— 这里都用 0，但 sessions 独立，更接近真实。*/
    pst_send = srtp_session_create_ex(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80,
                                      0u, au8_key, 1, /*b_for_rtcp=*/1);
    pst_recv = srtp_session_create_ex(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80,
                                      0u, au8_key, 1, /*b_for_rtcp=*/1);

    /* ---- 手工构造 NACK：PID=5000, BLP=0x0005（丢 5000, 5001, 5003）----
     *   BLP=0x0005 = bit0 + bit2 → PID+1=5001, PID+3=5003
     *   ★ 这是验证位序的关键用例：最低位对应 PID+1。*/
    {
        uint8_t *p = au8_pkt;

        p[0] = 0x81u;           /* V=2, FMT=1 (NACK) */
        p[1] = 205u;            /* RTPFB */
        p[2] = 0x00u;
        p[3] = 0x03u;           /* length=3 → 16 字节 */

        /* sender SSRC */
        p[4] = 0x11u; p[5] = 0x22u; p[6] = 0x33u; p[7] = 0x44u;
        /* media SSRC（我们的 SSRC）*/
        p[8] = 0xDEu; p[9] = 0xADu; p[10] = 0xBEu; p[11] = 0xEFu;
        /* PID = 5000 = 0x1388 */
        p[12] = 0x13u; p[13] = 0x88u;
        /* BLP = 0x0005 */
        p[14] = 0x00u; p[15] = 0x05u;

        u32_len = 16u;
    }

    /* ---- 浏览器侧：加密 ---- */
    CHECK(0 == srtp_session_protect_rtcp(pst_send, au8_pkt, &u32_len,
                                         sizeof(au8_pkt)),
          "浏览器侧 SRTCP 加密 NACK");

    /* ---- 设备侧：分流判据 ---- */
    CHECK(1 == srtp_is_rtcp_packet(au8_pkt, u32_len),
          "★ 设备识别出这是 RTCP（不是 SRTP 媒体）");

    /* ---- 设备侧：解密 ---- */
    CHECK(0 == srtp_session_unprotect_rtcp(pst_recv, au8_pkt, &u32_len,
                                           sizeof(au8_pkt)),
          "设备侧 SRTCP 解密成功");

    /* ---- 设备侧：解析出丢失序号 ---- */
    {
        rtcp_visitor_t st_v = make_visitor();

        reset();
        CHECK(0 == rtcp_parse(au8_pkt, u32_len, &st_v, NULL), "NACK 解析成功");
        CHECK(1u == g_nack_calls, "NACK 回调被调用");
        CHECK(3u == g_nack_seq_count,
              "★★ 展开出 3 个丢失序号（5000, 5001, 5003）");
        CHECK(5000u == g_nack_first_seq, "第一个丢失序号 = 5000");

        /* ★★ 位序验证（本测试最关键的一条）：
         *   BLP=0x0005 → bit0(PID+1=5001) 和 bit2(PID+3=5003)
         *   搞反的话会重传 5015/5013 —— 完全错误的包。*/
        {
            rtcp_nack_block_t st_b;

            uint16_t au16[RTCP_MAX_NACK_SEQS];
            uint32_t u32_n;
            uint32_t u32_k;

            st_b.u16_pid = 5000u;
            st_b.u16_blp = 0x0005u;
            u32_n = rtcp_nack_expand(&st_b, au16, RTCP_MAX_NACK_SEQS);

            CHECK(3u == u32_n, "展开 3 个序号");
            CHECK(5001u == au16[1],
                  "★★ BLP=0x0005 的 bit0 → 5001（最低位 = PID+1）");
            CHECK(5003u == au16[2],
                  "★★ BLP=0x0005 的 bit2 → 5003（不是 5013！）");

            (void)u32_k;
        }
    }

    srtp_session_destroy(pst_send);
    srtp_session_destroy(pst_recv);
}

/* ================================================================
 * 测试 4：复合包（RR + PLI）—— 浏览器实际会这么发
 * ================================================================ */

static void test_compound_srtcp(void)
{
    uint8_t  au8_key[SRTP_KEY_MATERIAL_BYTES_CM];
    srtp_session_t *pst_send;
    srtp_session_t *pst_recv;
    uint8_t  au8_pkt[256];
    uint32_t u32_off = 0u;
    uint32_t u32_len;
    uint32_t u32_i;

    printf("\n===== 测试 4：复合包（空 RR + PLI）走 SRTCP =====\n");

    for (u32_i = 0u; u32_i < sizeof(au8_key); u32_i++)
    {
        au8_key[u32_i] = (uint8_t)(u32_i * 3u);
    }

    pst_send = srtp_session_create_ex(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80,
                                      0u, au8_key, 1, /*b_for_rtcp=*/1);
    pst_recv = srtp_session_create_ex(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80,
                                      0u, au8_key, 1, /*b_for_rtcp=*/1);

    /* ---- 构造 [空 RR][PLI] —— RFC 3550 要求复合包以 RR/SR 开头 ---- */
    {
        rtcp_rr_block_t st_none;
        uint32_t         u32_n = 0u;

        (void)memset(&st_none, 0, sizeof(st_none));

        /* 空 RR（0 个报告块）*/
        CHECK(0 == rtcp_build_rr(&au8_pkt[0], sizeof(au8_pkt), &u32_n, 0x99u,
                                 NULL, 0u),
              "构造空 RR");
        u32_off = u32_n;

        /* PLI */
        (void)rtcp_build_pli(&au8_pkt[u32_off], sizeof(au8_pkt) - u32_off,
                             &u32_n, 0x99u, 0x55667788u);
        u32_off += u32_n;
    }

    CHECK(20u == u32_off, "复合包 = 空 RR(8) + PLI(12) = 20 字节");

    /* ---- SRTCP 加密整个复合包 ---- */
    u32_len = u32_off;
    CHECK(0 == srtp_session_protect_rtcp(pst_send, au8_pkt, &u32_len,
                                         sizeof(au8_pkt)),
          "★ 复合包整体加密（SRTCP 是对整个 datagram 加密的）");
    CHECK((20u + SRTCP_OVERHEAD_BYTES) == u32_len, "加密后 = 34 字节");

    /* ---- 解密 + 解析 ---- */
    CHECK(0 == srtp_session_unprotect_rtcp(pst_recv, au8_pkt, &u32_len,
                                           sizeof(au8_pkt)),
          "解密成功");
    CHECK(20u == u32_len, "解密后恢复 20 字节");

    {
        rtcp_visitor_t st_v = make_visitor();
        rtcp_parse_stats_t st_stats;

        reset();
        CHECK(0 == rtcp_parse(au8_pkt, u32_len, &st_v, &st_stats),
              "★ 复合包解析成功");
        CHECK(2u == st_stats.u32_packets, "★ 遍历到 2 个子包（RR + PLI）");
        CHECK(1u == g_rr_calls, "★ 空 RR 也被上报（RFC 要求它必须在最前）");
        CHECK(1u == g_pli_calls, "★ PLI 被解析到（不是只看第一个子包）");
    }

    srtp_session_destroy(pst_send);
    srtp_session_destroy(pst_recv);
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("================================================\n");
    printf("  SRTCP 端到端测试：模拟浏览器反馈（关卡 7）\n");
    printf("================================================\n");

    test_discrimination();
    test_srtcp_roundtrip();
    test_browser_nack_path();
    test_compound_srtcp();

    printf("\n================================================\n");
    if (0 == g_failed)
    {
        printf("  \033[32m全部通过\033[0m：%d 项断言\n", g_total);
        printf("  ★ 证明：密文进 → 解密 → 解析 → 回调，全链路通\n");
    }
    else
    {
        printf("  \033[31m失败 %d / %d\033[0m 项断言\n", g_failed, g_total);
    }
    printf("================================================\n");

    return (0 == g_failed) ? 0 : 1;
}
