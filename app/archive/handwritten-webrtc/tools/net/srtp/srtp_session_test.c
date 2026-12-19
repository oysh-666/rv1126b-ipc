/**
 * @file    srtp_session_test.c
 * @brief   srtp_session 单元测试（宿主机跑，不需要板子）
 * @author  oysh
 * @date    2026-09-19
 *
 * 编译运行：
 *   gcc -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter \
 *       -o /tmp/srtp_session_test srtp_session_test.c \
 *       ../lib/net/srtp/srtp_session.c \
 *       -I../lib/net/srtp -I/tmp/libsrtp-native/include \
 *       -L/tmp/libsrtp-native -lsrtp2 -lcrypto
 *   LD_LIBRARY_PATH=/tmp/libsrtp-native /tmp/srtp_session_test
 *
 * 覆盖 8 项（见下）。最关键的是 ② 与 ⑤⑥：
 *   ② 索引敏感性 —— 若"改 SEQ 密文不变"，说明 SEQ 没参与密钥流计算。
 *      症状是"自己加自己解没问题，真实对端解不开"，极难查。
 *   ⑤⑥ ROC 回绕 —— 本项目 468 包/秒，每 140 秒回绕一次。
 *      写错了大部分包正常，只在回绕附近花屏几秒，会被误判为网络问题。
 */

#include "srtp_session.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================ 测试框架 ============================ */

static int32_t s32_pass = 0;
static int32_t s32_fail = 0;

#define CHECK(cond, ...)                                                       \
    do                                                                         \
    {                                                                          \
        if (cond)                                                              \
        {                                                                      \
            s32_pass++;                                                        \
        }                                                                      \
        else                                                                   \
        {                                                                      \
            s32_fail++;                                                        \
            printf("    ✗ [%s:%d] ", __FILE__, __LINE__);                      \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

/* ============================ 测试用常量 ============================ */

/** 写死的密钥（RFC 3711 附录 B.3 的测试 key，30 字节 = 16 key + 14 salt）
 *  ⚠️ 仅测试用。正式代码里这个值必须来自 DTLS（关卡 4）。 */
static const uint8_t gau8_key[30] = {
    0xE1, 0xF9, 0x7A, 0x0D, 0x3E, 0x01, 0x8B, 0xE0,
    0xD6, 0x4F, 0xA3, 0x2C, 0x06, 0xDE, 0x41, 0x39,
    0x0E, 0xC6, 0x75, 0xED, 0x26, 0xB4, 0xC4, 0xF1,
    0x4A, 0x3F, 0x33, 0x75, 0xA9, 0xA5
};

#define TEST_SSRC       (0xDEADBEEFu)
#define TEST_PT         (96u)
#define TEST_PAYLOAD    (64u)

/* ============================ 工具函数 ============================ */

/** 构造一个 RTP 包：12 字节头 + payload */
static uint32_t rtp_build(uint8_t *pu8_pkt, uint16_t u16_seq, uint32_t u32_ssrc,
                          uint8_t u8_fill)
{
    uint32_t i;

    pu8_pkt[0]  = 0x80u;                    /* V=2 P=0 X=0 CC=0 */
    pu8_pkt[1]  = (uint8_t)TEST_PT;
    pu8_pkt[2]  = (uint8_t)(u16_seq >> 8);
    pu8_pkt[3]  = (uint8_t)(u16_seq & 0xFFu);
    pu8_pkt[4]  = 0x00u;                    /* timestamp */
    pu8_pkt[5]  = 0x00u;
    pu8_pkt[6]  = 0x00u;
    pu8_pkt[7]  = 0x00u;
    pu8_pkt[8]  = (uint8_t)(u32_ssrc >> 24);
    pu8_pkt[9]  = (uint8_t)(u32_ssrc >> 16);
    pu8_pkt[10] = (uint8_t)(u32_ssrc >> 8);
    pu8_pkt[11] = (uint8_t)(u32_ssrc & 0xFFu);

    for (i = 0; i < TEST_PAYLOAD; i++)
    {
        pu8_pkt[12 + i] = (uint8_t)(u8_fill + i);
    }

    return 12u + TEST_PAYLOAD;
}

/** 建一对收发会话（同一密钥、同一 SSRC）*/
static void make_pair(srtp_session_t **ppst_tx, srtp_session_t **ppst_rx,
                      int32_t b_allow_repeat_tx)
{
    *ppst_tx = srtp_session_create(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80,
                                   TEST_SSRC, gau8_key, b_allow_repeat_tx);
    *ppst_rx = srtp_session_create(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80,
                                   TEST_SSRC, gau8_key, 0);
}

/* ============================ ① 往返 ============================ */

static void test_roundtrip(void)
{
    srtp_session_t *pst_tx = NULL;
    srtp_session_t *pst_rx = NULL;
    uint8_t au8_pkt[SRTP_PACKET_BUF_BYTES];
    uint8_t au8_plain[SRTP_PACKET_BUF_BYTES];
    uint32_t u32_len;
    uint32_t u32_plain_len;

    printf("\n① 往返测试（encrypt → decrypt 逐字节还原）\n");

    make_pair(&pst_tx, &pst_rx, 0);
    CHECK(NULL != pst_tx, "创建发送会话失败");
    CHECK(NULL != pst_rx, "创建接收会话失败");
    if ((NULL == pst_tx) || (NULL == pst_rx)) goto out;

    u32_len = rtp_build(au8_pkt, 0x1234u, TEST_SSRC, 0x01u);
    u32_plain_len = u32_len;
    memcpy(au8_plain, au8_pkt, u32_len);

    /* 加密 */
    CHECK(0 == srtp_session_protect(pst_tx, au8_pkt, &u32_len,
                                    sizeof(au8_pkt)),
          "protect 失败");
    CHECK(u32_len == u32_plain_len + SRTP_TAG_BYTES_CM,
          "加密后长度应为 %u，实际 %u",
          (unsigned)(u32_plain_len + SRTP_TAG_BYTES_CM), (unsigned)u32_len);

    /* 头部必须是明文（12 字节，含 SEQ）*/
    CHECK(0 == memcmp(au8_pkt, au8_plain, 12),
          "RTP 头被加密了 —— 头必须保持明文，否则对端无法路由");

    /* payload 必须变了 */
    CHECK(0 != memcmp(au8_pkt + 12, au8_plain + 12, TEST_PAYLOAD),
          "payload 没被加密");

    /* 解密 */
    CHECK(0 == srtp_session_unprotect(pst_rx, au8_pkt, &u32_len,
                                      sizeof(au8_pkt)),
          "unprotect 失败");
    CHECK(u32_len == u32_plain_len, "解密后长度应为 %u，实际 %u",
          (unsigned)u32_plain_len, (unsigned)u32_len);
    CHECK(0 == memcmp(au8_pkt, au8_plain, u32_plain_len),
          "解密结果与明文不一致");

out:
    srtp_session_destroy(pst_tx);
    srtp_session_destroy(pst_rx);
}

/* ============================ ② 索引敏感性 ============================ */

static void test_ciphertext_differs(void)
{
    srtp_session_t *pst = NULL;
    uint8_t au8_a[SRTP_PACKET_BUF_BYTES];
    uint8_t au8_b[SRTP_PACKET_BUF_BYTES];
    uint32_t u32_a;
    uint32_t u32_b;

    printf("\n② 索引敏感性（防「索引没进 IV」这个极难查的 bug）\n");

    /* --- SEQ 不同 → 密文必须不同 --- */
    pst = srtp_session_create(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, TEST_SSRC,
                              gau8_key, 0);
    if (NULL == pst) { CHECK(0, "创建会话失败"); return; }

    u32_a = rtp_build(au8_a, 0x1234u, TEST_SSRC, 0x01u);
    u32_b = rtp_build(au8_b, 0x1235u, TEST_SSRC, 0x01u);
    srtp_session_protect(pst, au8_a, &u32_a, sizeof(au8_a));
    srtp_session_protect(pst, au8_b, &u32_b, sizeof(au8_b));

    CHECK(0 != memcmp(au8_a + 12, au8_b + 12, TEST_PAYLOAD),
          "改 SEQ 后密文没变 —— SEQ 没参与密钥流计算！"
          "症状：自己加自己解没问题，真实对端解不开");
    srtp_session_destroy(pst);

    /* --- SSRC 不同 → 密文必须不同 --- */
    {
        srtp_session_t *pst2 = NULL;

        pst  = srtp_session_create(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80,
                                   0x11111111u, gau8_key, 0);
        pst2 = srtp_session_create(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80,
                                   0x22222222u, gau8_key, 0);
        if ((NULL == pst) || (NULL == pst2)) { CHECK(0, "创建会话失败"); 
            srtp_session_destroy(pst); srtp_session_destroy(pst2); return; }

        u32_a = rtp_build(au8_a, 0x1234u, 0x11111111u, 0x01u);
        u32_b = rtp_build(au8_b, 0x1234u, 0x22222222u, 0x01u);
        srtp_session_protect(pst,  au8_a, &u32_a, sizeof(au8_a));
        srtp_session_protect(pst2, au8_b, &u32_b, sizeof(au8_b));

        CHECK(0 != memcmp(au8_a + 12, au8_b + 12, TEST_PAYLOAD),
              "改 SSRC 后密文没变 —— SSRC 没参与密钥流计算");
        srtp_session_destroy(pst);
        srtp_session_destroy(pst2);
    }

    /* --- 参数完全相同 → 密文必须相同（CTR 是确定性加密）--- */
    {
        srtp_session_t *pst2 = NULL;

        pst  = srtp_session_create(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80,
                                   TEST_SSRC, gau8_key, 0);
        pst2 = srtp_session_create(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80,
                                   TEST_SSRC, gau8_key, 0);
        if ((NULL == pst) || (NULL == pst2)) { CHECK(0, "创建会话失败");
            srtp_session_destroy(pst); srtp_session_destroy(pst2); return; }

        u32_a = rtp_build(au8_a, 0x1234u, TEST_SSRC, 0x01u);
        u32_b = rtp_build(au8_b, 0x1234u, TEST_SSRC, 0x01u);
        srtp_session_protect(pst,  au8_a, &u32_a, sizeof(au8_a));
        srtp_session_protect(pst2, au8_b, &u32_b, sizeof(au8_b));

        CHECK(0 == memcmp(au8_a, au8_b, u32_a),
              "相同输入产生不同密文 —— CTR 模式应是确定性的");
        srtp_session_destroy(pst);
        srtp_session_destroy(pst2);
    }
}

/* ============================ ③ 篡改检测 ============================ */

static void test_tamper(void)
{
    srtp_session_t *pst_tx = NULL;
    srtp_session_t *pst_rx = NULL;
    uint8_t au8_pkt[SRTP_PACKET_BUF_BYTES];
    uint8_t au8_saved[SRTP_PACKET_BUF_BYTES];
    uint32_t u32_len;
    uint32_t u32_saved;

    printf("\n③ 篡改检测（改 1 bit 必须被拒）\n");

    make_pair(&pst_tx, &pst_rx, 0);
    if ((NULL == pst_tx) || (NULL == pst_rx)) { CHECK(0, "创建会话失败"); goto out; }

    u32_len = rtp_build(au8_pkt, 0x2000u, TEST_SSRC, 0x01u);
    srtp_session_protect(pst_tx, au8_pkt, &u32_len, sizeof(au8_pkt));
    memcpy(au8_saved, au8_pkt, u32_len);
    u32_saved = u32_len;

    /* --- 篡改 payload 1 bit --- */
    au8_pkt[20] ^= 0x01u;
    {
        int32_t s32_ret = srtp_session_unprotect(pst_rx, au8_pkt, &u32_len,
                                                 sizeof(au8_pkt));
        CHECK(-2 == s32_ret, "改 payload 后应返回 -2(auth_fail)，实际 %d",
              (int)s32_ret);
    }

    /* --- 篡改 SEQ（头部明文，但参与认证）--- */
    memcpy(au8_pkt, au8_saved, u32_saved);
    u32_len = u32_saved;
    au8_pkt[3] ^= 0x01u;
    {
        int32_t s32_ret = srtp_session_unprotect(pst_rx, au8_pkt, &u32_len,
                                                 sizeof(au8_pkt));
        CHECK((-2 == s32_ret) || (-3 == s32_ret),
              "改 SEQ 后应被拒（-2 或 -3），实际 %d", (int)s32_ret);
    }

    /* --- 篡改认证标签 --- */
    memcpy(au8_pkt, au8_saved, u32_saved);
    u32_len = u32_saved;
    au8_pkt[u32_saved - 1] ^= 0x01u;
    {
        int32_t s32_ret = srtp_session_unprotect(pst_rx, au8_pkt, &u32_len,
                                                 sizeof(au8_pkt));
        CHECK((-2 == s32_ret) || (-3 == s32_ret),
              "改认证标签后应被拒，实际 %d", (int)s32_ret);
    }

    /* --- 统计应记录到失败 --- */
    {
        srtp_session_stats_t st;
        srtp_session_get_stats(pst_rx, &st);
        CHECK(st.auth_failed_count > 0, "auth_failed_count 应 > 0，实际 %llu",
              (unsigned long long)st.auth_failed_count);
    }

out:
    srtp_session_destroy(pst_tx);
    srtp_session_destroy(pst_rx);
}

/* ============================ ④ 重放拒绝 ============================ */

static void test_replay(void)
{
    srtp_session_t *pst_tx = NULL;
    srtp_session_t *pst_rx = NULL;
    uint8_t au8_pkt[SRTP_PACKET_BUF_BYTES];
    uint8_t au8_dup[SRTP_PACKET_BUF_BYTES];
    uint32_t u32_len;
    uint32_t u32_dup;

    printf("\n④ 重放拒绝（同一个包解两次）\n");

    make_pair(&pst_tx, &pst_rx, 0);
    if ((NULL == pst_tx) || (NULL == pst_rx)) { CHECK(0, "创建会话失败"); goto out; }

    u32_len = rtp_build(au8_pkt, 0x3000u, TEST_SSRC, 0x01u);
    srtp_session_protect(pst_tx, au8_pkt, &u32_len, sizeof(au8_pkt));
    memcpy(au8_dup, au8_pkt, u32_len);
    u32_dup = u32_len;

    CHECK(0 == srtp_session_unprotect(pst_rx, au8_pkt, &u32_len,
                                      sizeof(au8_pkt)),
          "首次解密应成功");

    CHECK(-3 == srtp_session_unprotect(pst_rx, au8_dup, &u32_dup,
                                       sizeof(au8_dup)),
          "重复包应返回 -3(replay_fail)");

out:
    srtp_session_destroy(pst_tx);
    srtp_session_destroy(pst_rx);
}

/* ============================ ⑤ ⭐ ROC 回绕 ============================ */

static void test_roc_rollover(void)
{
    srtp_session_t *pst = NULL;
    uint8_t au8_pkt[SRTP_PACKET_BUF_BYTES];
    uint32_t u32_len;
    uint32_t u32_roc;
    int32_t  s32_i;

    /* SEQ → 期望 ROC。
     * ★ 这是 srtp_driver.c:srtp_test_out_of_order_after_rollover 的核心断言 */
    static const struct
    {
        uint16_t u16_seq;
        uint32_t u32_expect_roc;
    } ast_cases[] = {
        { 65534u, 0u },     /* 回绕前 */
        { 65535u, 0u },     /* 回绕前最后一个 */
        { 0u,     1u },     /* ★ 回绕发生 */
        { 1u,     1u },
        { 2u,     1u },
    };

    printf("\n⑤ ⭐ ROC 回绕（关卡1 验收④ —— 断言 ROC 数值，不靠猜）\n");

    pst = srtp_session_create(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, TEST_SSRC,
                              gau8_key, 0);
    if (NULL == pst) { CHECK(0, "创建会话失败"); return; }

    for (s32_i = 0; s32_i < (int32_t)(sizeof(ast_cases) / sizeof(ast_cases[0]));
         s32_i++)
    {
        u32_len = rtp_build(au8_pkt, ast_cases[s32_i].u16_seq, TEST_SSRC, 0x01u);
        CHECK(0 == srtp_session_protect(pst, au8_pkt, &u32_len,
                                        sizeof(au8_pkt)),
              "protect SEQ=%u 失败", ast_cases[s32_i].u16_seq);

        u32_roc = 0xFFFFFFFFu;
        CHECK(0 == srtp_session_get_roc(pst, &u32_roc), "get_roc 失败");
        CHECK(u32_roc == ast_cases[s32_i].u32_expect_roc,
              "SEQ=%u 时期望 ROC=%u，实际 ROC=%u",
              ast_cases[s32_i].u16_seq, ast_cases[s32_i].u32_expect_roc,
              u32_roc);
    }

    srtp_session_destroy(pst);
}

/* ============================ ⑥ ⭐ 回绕后乱序 ============================ */

static void test_roc_out_of_order(void)
{
    srtp_session_t *pst_tx = NULL;
    srtp_session_t *pst_rx = NULL;
    uint8_t au8_all[5][SRTP_PACKET_BUF_BYTES];
    uint32_t au32_len[5];
    uint32_t u32_roc;
    int32_t  s32_i;

    /* ★ 复刻 libsrtp 官方 srtp_test_out_of_order_after_rollover：
     *   接收顺序 65534, 0, 2, 1, 65535 —— 故意打乱，
     *   最后一条 65535 是"回绕前的包"，此时本地已到 ROC=1，
     *   必须正确判为 ROC=0 才能解开。这就是半空间逻辑的实战检验。*/
    static const uint16_t au16_seq[5]      = { 65534u, 65535u, 0u, 1u, 2u };
    static const int32_t  as32_order[5]    = { 0, 2, 4, 3, 1 };  /* 索引顺序 */
    static const uint32_t au32_expect[5]   = { 0u, 1u, 1u, 1u, 1u };

    printf("\n⑥ ⭐ 回绕后乱序（官方 srtp_test_out_of_order_after_rollover 的复刻）\n");

    make_pair(&pst_tx, &pst_rx, 0);
    if ((NULL == pst_tx) || (NULL == pst_rx)) { CHECK(0, "创建会话失败"); goto out; }

    /* 发送侧：顺序发出 5 个包 */
    for (s32_i = 0; s32_i < 5; s32_i++)
    {
        au32_len[s32_i] = rtp_build(au8_all[s32_i], au16_seq[s32_i], TEST_SSRC,
                                    0x01u);
        CHECK(0 == srtp_session_protect(pst_tx, au8_all[s32_i],
                                        &au32_len[s32_i], sizeof(au8_all[0])),
              "protect SEQ=%u 失败", au16_seq[s32_i]);
    }

    /* 接收侧：按打乱顺序解开，逐个断言 ROC */
    for (s32_i = 0; s32_i < 5; s32_i++)
    {
        int32_t s32_idx = as32_order[s32_i];
        uint8_t au8_tmp[SRTP_PACKET_BUF_BYTES];
        uint32_t u32_len = au32_len[s32_idx];

        memcpy(au8_tmp, au8_all[s32_idx], u32_len);

        CHECK(0 == srtp_session_unprotect(pst_rx, au8_tmp, &u32_len,
                                          sizeof(au8_tmp)),
              "第 %d 个解开 SEQ=%u 失败 —— 半空间判断错了",
              (int)s32_i, au16_seq[s32_idx]);

        u32_roc = 0xFFFFFFFFu;
        srtp_session_get_roc(pst_rx, &u32_roc);
        CHECK(u32_roc == au32_expect[s32_idx],
              "解开 SEQ=%u 后期望接收侧 ROC=%u，实际 %u",
              au16_seq[s32_idx], au32_expect[s32_idx], u32_roc);
    }

out:
    srtp_session_destroy(pst_tx);
    srtp_session_destroy(pst_rx);
}

/* ============================ ⑦ 容量保护 ============================ */

static void test_capacity_guard(void)
{
    srtp_session_t *pst = NULL;
    uint8_t au8_pkt[SRTP_PACKET_BUF_BYTES];
    uint32_t u32_len;
    uint32_t u32_i;

    printf("\n⑦ 容量保护（不足时必须拒绝，绝不越界写）\n");

    pst = srtp_session_create(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, TEST_SSRC,
                              gau8_key, 0);
    if (NULL == pst) { CHECK(0, "创建会话失败"); return; }

    /* --- 容量刚好差 1 字节 → 必须拒绝 --- */
    u32_len = rtp_build(au8_pkt, 0x4000u, TEST_SSRC, 0x01u);
    CHECK(-1 == srtp_session_protect(pst, au8_pkt, &u32_len,
                                     u32_len + SRTP_MAX_TRAILER_BYTES - 1u),
          "容量差 1 字节时应拒绝");

    /* --- 容量刚好够 → 应成功 --- */
    u32_len = rtp_build(au8_pkt, 0x4001u, TEST_SSRC, 0x01u);
    CHECK(0 == srtp_session_protect(pst, au8_pkt, &u32_len,
                                    u32_len + SRTP_MAX_TRAILER_BYTES),
          "容量刚好够时应成功");

    /* --- 用金丝雀检查没有越界写：在缓冲区尾部之后再放哨兵 --- */
    {
        /* 分配 "RTP 包 + 144" ，再往后 32 字节填哨兵，
         * 加密后检查哨兵是否被改写。这是验证 libsrtp 真的没越界的硬办法。*/
        uint8_t  au8_big[SRTP_PACKET_BUF_BYTES + 32u];
        uint32_t u32_pkt_len = rtp_build(au8_big, 0x4002u, TEST_SSRC, 0x01u);
        uint32_t u32_guard_at = u32_pkt_len + SRTP_MAX_TRAILER_BYTES;

        for (u32_i = u32_guard_at; u32_i < sizeof(au8_big); u32_i++)
        {
            au8_big[u32_i] = 0xA5u;
        }

        CHECK(0 == srtp_session_protect(pst, au8_big, &u32_pkt_len,
                                        u32_guard_at),
              "protect 失败");

        for (u32_i = u32_guard_at; u32_i < sizeof(au8_big); u32_i++)
        {
            if (0xA5u != au8_big[u32_i])
            {
                break;
            }
        }
        CHECK(u32_i == sizeof(au8_big),
              "★ 哨兵被改写：libsrtp 写越界了（偏移 %u）", u32_i);
    }

    srtp_session_destroy(pst);
}

/* ============================ ⑧ 重传开关 ============================ */

static void test_repeat_tx(void)
{
    srtp_session_t *pst_off = NULL;
    srtp_session_t *pst_on  = NULL;
    uint8_t au8_pkt[SRTP_PACKET_BUF_BYTES];
    uint32_t u32_len;

    printf("\n⑧ 重传开关 allow_repeat_tx（关卡7 NACK 预演）\n");

    /* ⚠️ 这个开关只管【发送侧】—— 防止自己把同一个 SEQ 加密两次。
     *    libsrtp 源码：protect 路径检查该标志，unprotect 路径不检查。*/

    /* --- 默认（关闭）：同 SEQ 二次 protect 应失败 --- */
    pst_off = srtp_session_create(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80,
                                  TEST_SSRC, gau8_key, 0);
    if (NULL == pst_off) { CHECK(0, "创建会话失败"); return; }

    u32_len = rtp_build(au8_pkt, 0x5000u, TEST_SSRC, 0x01u);
    CHECK(0 == srtp_session_protect(pst_off, au8_pkt, &u32_len,
                                    sizeof(au8_pkt)),
          "首次 protect 应成功");

    u32_len = rtp_build(au8_pkt, 0x5000u, TEST_SSRC, 0x01u);  /* 同 SEQ */
    CHECK(-1 == srtp_session_protect(pst_off, au8_pkt, &u32_len,
                                     sizeof(au8_pkt)),
          "allow_repeat_tx=0 时，同 SEQ 二次 protect 应被拒");
    srtp_session_destroy(pst_off);

    /* --- 打开：同 SEQ 二次 protect 应成功 --- */
    pst_on = srtp_session_create(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80,
                                 TEST_SSRC, gau8_key, 1);
    if (NULL == pst_on) { CHECK(0, "创建会话失败"); return; }

    u32_len = rtp_build(au8_pkt, 0x5001u, TEST_SSRC, 0x01u);
    CHECK(0 == srtp_session_protect(pst_on, au8_pkt, &u32_len,
                                    sizeof(au8_pkt)),
          "首次 protect 应成功");

    u32_len = rtp_build(au8_pkt, 0x5001u, TEST_SSRC, 0x01u);  /* 同 SEQ */
    CHECK(0 == srtp_session_protect(pst_on, au8_pkt, &u32_len,
                                    sizeof(au8_pkt)),
          "allow_repeat_tx=1 时，同 SEQ 重传应成功（NACK 必需）");
    srtp_session_destroy(pst_on);
}

/* ============================ main ============================ */

int main(void)
{
    printf("========================================\n");
    printf(" srtp_session 单元测试\n");
    printf("  套件：AES128_CM_HMAC_SHA1_80\n");
    printf("========================================\n");

    test_roundtrip();
    test_ciphertext_differs();
    test_tamper();
    test_replay();
    test_roc_rollover();
    test_roc_out_of_order();
    test_capacity_guard();
    test_repeat_tx();

    printf("\n========================================\n");
    printf(" 通过 %d 项，失败 %d 项\n", (int)s32_pass, (int)s32_fail);
    printf("========================================\n");

    return (0 == s32_fail) ? 0 : 1;
}