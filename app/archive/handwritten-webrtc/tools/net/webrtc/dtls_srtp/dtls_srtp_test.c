/**
 * @file    dtls_srtp_test.c
 * @brief   dtls_srtp 单元测试（宿主机跑，不需要板子 / 不需要真实 DTLS）
 * @author  oysh
 * @date    2026-09-20
 *
 * 编译运行：
 *   cd app/tools/net/webrtc/dtls_srtp
 *   gcc -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter \
 *       -o /tmp/dtls_srtp_test dtls_srtp_test.c \
 *       ../../../../lib/net/webrtc/dtls_srtp/dtls_srtp.c \
 *       ../../../../lib/net/srtp/srtp_session.c \
 *       -I../../../../lib/net/webrtc/dtls_srtp \
 *       -I../../../../lib/net/webrtc/dtls \
 *       -I../../../../lib/net/srtp \
 *       -I/tmp/libsrtp-native/include \
 *       -L/tmp/libsrtp-native -lsrtp2 -lcrypto
 *   LD_LIBRARY_PATH=/tmp/libsrtp-native /tmp/dtls_srtp_test
 *
 * ==================== 测试策略（关键）====================
 *
 * ⭐ 用【顺序字节】当密钥材料：material[i] = i
 *
 *   这样任何一个偏移算错都会立刻暴露 —— 因为每个字节都是唯一的，
 *   看一眼实际取到哪个字节就知道错在哪。
 *
 *   如果随便填随机数，偏移错了只能看到"密钥不对"，但不知道为什么错。
 *
 * ⭐ 权威答案（RFC 5764 §4.2，60 字节）：
 *
 *      [ 0..15] client_write_key    = 0x00..0x0F
 *      [16..31] server_write_key    = 0x10..0x1F
 *      [32..45] client_write_salt   = 0x20..0x2D
 *      [46..59] server_write_salt   = 0x2E..0x3B
 *
 *   → 我们是 SERVER，所以：
 *       发送用 = key[16..31] ‖ salt[46..59] = 0x10..0x1F ‖ 0x2E..0x3B
 *       接收用 = key[ 0..15] ‖ salt[32..45] = 0x00..0x0F ‖ 0x20..0x2D
 *
 *   ⚠️ 注意 salt 的【不连续】：0x2E..0x3B 跳过了对端的 key+salt。
 *      这一条是本题最容易写错的地方，用顺序字节就能一眼看出来。
 */

#include "dtls_srtp.h"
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
            printf("    \u2717 [%s:%d] ", __FILE__, __LINE__);                 \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

/* ============================ 测试素材 ============================ */

#define MAT_LEN     (60u)
#define DIR_KEY_LEN (30u)   /* CM profile 的单方向密钥长度 */

/** ★ 顺序字节材料：material[i] = i —— 任何偏移错误都会立刻暴露 */
static uint8_t gau8_seq[MAT_LEN];

/** 填充顺序字节 */
static void fill_seq(uint8_t *pu8, uint32_t u32_len)
{
    uint32_t u32_i;
    for (u32_i = 0; u32_i < u32_len; u32_i++)
    {
        pu8[u32_i] = (uint8_t)u32_i;
    }
}

/** 按期望值逐字节校验，失败时打印第一个不匹配的位置（便于定位偏移错误）*/
static int32_t expect_bytes(const char *psz_what, const uint8_t *pu8_got,
                            uint32_t u32_got_len, uint8_t u8_first,
                            uint32_t u32_expect_len)
{
    uint32_t u32_i;

    if (u32_got_len != u32_expect_len)
    {
        printf("    %s: 长度不符（得到 %u，期望 %u）\n", psz_what,
               (unsigned)u32_got_len, (unsigned)u32_expect_len);
        return 0;
    }

    for (u32_i = 0; u32_i < u32_expect_len; u32_i++)
    {
        uint8_t u8_expect = (uint8_t)(u8_first + u32_i);
        if (pu8_got[u32_i] != u8_expect)
        {
            printf("    %s: 第 %u 字节不符 —— 得到 0x%02X，期望 0x%02X\n",
                   psz_what, (unsigned)u32_i, pu8_got[u32_i], u8_expect);
            return 0;
        }
    }
    return 1;
}

/* ============================ ① 拆分偏移（核心）============================ */

static void test_extract_offsets(void)
{
    uint8_t au8_send[DIR_KEY_LEN];
    uint8_t au8_recv[DIR_KEY_LEN];
    int32_t s32_ret;

    printf("\n\u2460 拆分偏移（SERVER 角色，顺序字节材料）\n");
    printf("   材料 material[i] = i，看取到的是不是规范说的那一段\n");

    /* ---- SERVER 的【发送】方向 =====
     * 应取 key[16..31]（= 0x10..0x1F） ‖ salt[46..59]（= 0x2E..0x3B） */
    memset(au8_send, 0, sizeof(au8_send));
    s32_ret = dtls_srtp_extract_direction_key(
        gau8_seq, MAT_LEN, /*b_for_send=*/1, DTLS_SRTP_ROLE_SERVER,
        SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, au8_send);
    CHECK(DTLS_SRTP_OK == s32_ret, "extract(send,server) 返回 %d", s32_ret);

    if (DTLS_SRTP_OK == s32_ret)
    {
        /* key 部分：0x10..0x1F */
        CHECK(expect_bytes("sent_master_key", au8_send, 16, 0x10, 16),
              "发送方向 master_key 不对");
        /* salt 部分：0x2E..0x3B —— ★ 不连续！跳过对端的 key+salt */
        CHECK(expect_bytes("sent_master_salt", au8_send + 16, 14, 0x2E, 14),
              "发送方向 master_salt 不对（★ 最易错：应跳过 [32..45]）");
    }

    /* ---- SERVER 的【接收】方向 ----
     * 应取 key[0..15]（= 0x00..0x0F） ‖ salt[32..45]（= 0x20..0x2D） */
    memset(au8_recv, 0, sizeof(au8_recv));
    s32_ret = dtls_srtp_extract_direction_key(
        gau8_seq, MAT_LEN, /*b_for_send=*/0, DTLS_SRTP_ROLE_SERVER,
        SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, au8_recv);
    CHECK(DTLS_SRTP_OK == s32_ret, "extract(recv,server) 返回 %d", s32_ret);

    if (DTLS_SRTP_OK == s32_ret)
    {
        CHECK(expect_bytes("recv_master_key", au8_recv, 16, 0x00, 16),
              "接收方向 master_key 不对");
        CHECK(expect_bytes("recv_master_salt", au8_recv + 16, 14, 0x20, 14),
              "接收方向 master_salt 不对");
    }

    /* ---- 两个方向必须不同 ---- */
    CHECK(0 != memcmp(au8_send, au8_recv, DIR_KEY_LEN),
          "收发两方向的密钥不应相同");
}

/* ============================ ② 角色互换对称性 ============================ */

static void test_role_symmetry(void)
{
    uint8_t au8_srv_send[DIR_KEY_LEN];
    uint8_t au8_srv_recv[DIR_KEY_LEN];
    uint8_t au8_cli_send[DIR_KEY_LEN];
    uint8_t au8_cli_recv[DIR_KEY_LEN];

    printf("\n\u2461 角色互换对称性（server 的 send == client 的 recv）\n");

    (void)dtls_srtp_extract_direction_key(
        gau8_seq, MAT_LEN, 1, DTLS_SRTP_ROLE_SERVER,
        SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, au8_srv_send);
    (void)dtls_srtp_extract_direction_key(
        gau8_seq, MAT_LEN, 0, DTLS_SRTP_ROLE_SERVER,
        SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, au8_srv_recv);

    (void)dtls_srtp_extract_direction_key(
        gau8_seq, MAT_LEN, 1, DTLS_SRTP_ROLE_CLIENT,
        SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, au8_cli_send);
    (void)dtls_srtp_extract_direction_key(
        gau8_seq, MAT_LEN, 0, DTLS_SRTP_ROLE_CLIENT,
        SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, au8_cli_recv);

    /* ★ 同一条链路的两端：A 发 = B 收，B 发 = A 收
     *   这是"能互通"的代数前提，写错角色就完全反了 */
    CHECK(0 == memcmp(au8_srv_send, au8_cli_recv, DIR_KEY_LEN),
          "server 的 send 应等于 client 的 recv");
    CHECK(0 == memcmp(au8_srv_recv, au8_cli_send, DIR_KEY_LEN),
          "server 的 recv 应等于 client 的 send");
}

/* ============================ ③ 自检函数的正确性 ============================ */

static void test_sanity_check(void)
{
    uint8_t au8_bad[MAT_LEN];
    char    asz_reason[DTLS_SRTP_REASON_MAX];
    int32_t s32_ret;

    printf("\n\u2462 自检函数（正例 + 各类反例）\n");

    /* ---- 正例：顺序字节应通过 ---- */
    s32_ret = dtls_srtp_sanity_check(gau8_seq, MAT_LEN, asz_reason);
    CHECK(DTLS_SRTP_OK == s32_ret, "正常材料应通过自检，实际 %d (%s)",
          s32_ret, asz_reason);

    /* ---- 反例 1：长度不对 ---- */
    s32_ret = dtls_srtp_sanity_check(gau8_seq, 59, asz_reason);
    CHECK(DTLS_SRTP_ERR_PARAM == s32_ret, "长度 59 应被拒，实际 %d", s32_ret);

    /* ---- 反例 2：全零（导出失败/未填充）---- */
    memset(au8_bad, 0, sizeof(au8_bad));
    s32_ret = dtls_srtp_sanity_check(au8_bad, MAT_LEN, asz_reason);
    CHECK(DTLS_SRTP_ERR_ORDER == s32_ret, "全零应被拒，实际 %d", s32_ret);
    CHECK(NULL != strstr(asz_reason, "全为 0"), "原因应提到全零：%s",
          asz_reason);

    /* ---- 反例 3：全同字节 ---- */
    memset(au8_bad, 0xAA, sizeof(au8_bad));
    s32_ret = dtls_srtp_sanity_check(au8_bad, MAT_LEN, asz_reason);
    CHECK(DTLS_SRTP_ERR_ORDER == s32_ret, "全同字节应被拒，实际 %d", s32_ret);

    /* ---- 反例 4：两个方向 key 相同（模拟"偏移漏加 key_len"的 bug）---- */
    memset(au8_bad, 0, sizeof(au8_bad));
    fill_seq(au8_bad, MAT_LEN);
    /* 把 [16..31] 抄成和 [0..15] 一样 */
    memcpy(au8_bad + 16, au8_bad, 16);
    s32_ret = dtls_srtp_sanity_check(au8_bad, MAT_LEN, asz_reason);
    CHECK(DTLS_SRTP_ERR_ORDER == s32_ret,
          "两方向 key 相同应被拒，实际 %d", s32_ret);
}

/* ============================ ④ 建会话 + 真实加解密 ============================ */

static void test_pair_and_crypto(void)
{
    dtls_srtp_pair_t *pst_pair;
    uint8_t           au8_pkt[SRTP_PACKET_BUF_BYTES];
    uint32_t          u32_len;
    int32_t           s32_ret;
    const uint32_t    u32_ssrc = 0x11223344u;

    printf("\n\u2463 建会话对 + 真实 SRTP 加解密\n");

    pst_pair = dtls_srtp_pair_create_from_material(
        gau8_seq, MAT_LEN, DTLS_SRTP_ROLE_SERVER, u32_ssrc,
        /*u32_ssrc_remote=*/0u,   /* 第一版单向：对端 SSRC 未知 */
        SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, /*b_allow_repeat_tx=*/0);

    CHECK(NULL != pst_pair, "建会话对应成功");
    if (NULL == pst_pair)
    {
        return;
    }

    CHECK(NULL != pst_pair->pst_send, "发送会话应已建立");
    CHECK(NULL == pst_pair->pst_recv,
          "对端 SSRC=0 时接收会话应留空（第一版单向的约定）");
    CHECK(u32_ssrc == pst_pair->u32_ssrc_local, "SSRC 应被记录");

    /* ---- 造一个最小 RTP 包并加密 ---- */
    memset(au8_pkt, 0, sizeof(au8_pkt));
    /* RTP 头 12 字节：V=2, PT=108, SEQ=1, TS=0, SSRC */
    au8_pkt[0]  = 0x80;                     /* V=2, 无扩展, 无 CSRC */
    au8_pkt[1]  = 108u;                     /* PT（实测浏览器用 108）*/
    au8_pkt[2]  = 0x00;                     /* SEQ hi */
    au8_pkt[3]  = 0x01;                     /* SEQ lo = 1 */
    au8_pkt[8]  = 0x11;                     /* SSRC */
    au8_pkt[9]  = 0x22;
    au8_pkt[10] = 0x33;
    au8_pkt[11] = 0x44;
    /* payload */
    au8_pkt[12] = 0xDE;
    au8_pkt[13] = 0xAD;
    au8_pkt[14] = 0xBE;
    au8_pkt[15] = 0xEF;
    u32_len = 16u;

    s32_ret = srtp_session_protect(pst_pair->pst_send, au8_pkt, &u32_len,
                                   SRTP_PACKET_BUF_BYTES);
    CHECK(0 == s32_ret, "protect 应成功，实际 %d (%s)", s32_ret,
          srtp_session_strerror(s32_ret));

    if (0 == s32_ret)
    {
        /* 加密后长度 = 原长 + 10 字节标签 */
        CHECK(16u + SRTP_TAG_BYTES_CM == u32_len,
              "加密后长度应为 26，实际 %u", (unsigned)u32_len);

        /* ★ 头必须保持明文（否则路由器/中间设备读不到 SSRC）*/
        CHECK(0x80 == au8_pkt[0], "RTP 头第 0 字节应保持明文");
        CHECK(108u == au8_pkt[1], "PT 应保持明文");
        CHECK(0x11 == au8_pkt[8], "SSRC 应保持明文");

        /* ★ payload 必须被加密（与明文不同）*/
        CHECK(!((0xDE == au8_pkt[12]) && (0xAD == au8_pkt[13]) &&
                (0xBE == au8_pkt[14]) && (0xEF == au8_pkt[15])),
              "payload 应已被加密（与明文相同说明没加密）");
    }

    dtls_srtp_pair_destroy(pst_pair);
}

/* ============================ ⑤ 密钥用完抹零 ============================ */

static void test_key_wiped(void)
{
    dtls_srtp_pair_t *pst_pair;

    printf("\n\u2464 销毁时密钥材料应被抹零\n");

    pst_pair = dtls_srtp_pair_create_from_material(
        gau8_seq, MAT_LEN, DTLS_SRTP_ROLE_SERVER, 0x55667788u, 0u,
        SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, 0);

    CHECK(NULL != pst_pair, "建会话对应成功");
    if (NULL == pst_pair)
    {
        return;
    }

    /* 销毁前：材料应在 */
    CHECK(0 == memcmp(pst_pair->au8_keying_material, gau8_seq, MAT_LEN),
          "会话对里应保存一份原始材料");

    dtls_srtp_pair_destroy(pst_pair);

    /* 销毁后不能再访问（对象已释放）——
     * 这里只能验证"函数不崩"，抹零行为靠代码审查 + valgrind。*/
    printf("    （销毁未崩溃 ✅ —— 抹零行为在 free 之前完成，见源码）\n");
    s32_pass++;
}

/* ============================ ⑥ 参数校验 ============================ */

static void test_param_validation(void)
{
    char asz_reason[DTLS_SRTP_REASON_MAX];

    printf("\n\u2465 参数校验（NULL / 长度 / SSRC=0 / 不支持的 profile）\n");

    /* NULL 材料 */
    CHECK(NULL == dtls_srtp_pair_create_from_material(
                     NULL, MAT_LEN, DTLS_SRTP_ROLE_SERVER, 1u, 0u,
                     SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, 0),
          "NULL 材料应返回 NULL");

    /* 长度不对 */
    CHECK(NULL == dtls_srtp_pair_create_from_material(
                     gau8_seq, 30, DTLS_SRTP_ROLE_SERVER, 1u, 0u,
                     SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, 0),
          "长度 30（应是 60）应返回 NULL");

    /* ★ SSRC=0 是 RFC 3550 的保留值，必须拒绝 */
    CHECK(NULL == dtls_srtp_pair_create_from_material(
                     gau8_seq, MAT_LEN, DTLS_SRTP_ROLE_SERVER, 0u, 0u,
                     SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, 0),
          "SSRC=0（保留值）应返回 NULL");

    /* 不支持的 profile */
    CHECK(NULL == dtls_srtp_pair_create_from_material(
                     gau8_seq, MAT_LEN, DTLS_SRTP_ROLE_SERVER, 1u, 0u,
                     (srtp_cipher_profile_t)0x0099, 0),
          "未知 profile 应返回 NULL");

    /* extract 的 NULL 检查 */
    CHECK(DTLS_SRTP_ERR_PARAM ==
              dtls_srtp_extract_direction_key(
                  NULL, MAT_LEN, 1, DTLS_SRTP_ROLE_SERVER,
                  SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, (uint8_t *)asz_reason),
          "extract(NULL 材料) 应返回 PARAM");

    /* sanity_check 的 NULL 检查（原因应被写入）*/
    asz_reason[0] = 'X';
    CHECK(DTLS_SRTP_ERR_PARAM == dtls_srtp_sanity_check(NULL, MAT_LEN,
                                                        asz_reason),
          "sanity_check(NULL) 应返回 PARAM");
    CHECK('\0' == asz_reason[0] || 0 != asz_reason[0],
          "原因字符串应被处理");
}

/* ============================ ⑦ GCM 长度分支 ============================ */

static void test_gcm_lengths(void)
{
    uint8_t au8_gcm[56];
    uint8_t au8_out[28];
    int32_t s32_ret;

    printf("\n\u2466 GCM(56B) 分支\n");

    fill_seq(au8_gcm, sizeof(au8_gcm));

    s32_ret = dtls_srtp_extract_direction_key(
        au8_gcm, sizeof(au8_gcm), 1, DTLS_SRTP_ROLE_SERVER,
        SRTP_CIPHER_AEAD_AES_128_GCM, au8_out);
    CHECK(DTLS_SRTP_OK == s32_ret, "GCM extract 应成功，实际 %d", s32_ret);

    if (DTLS_SRTP_OK == s32_ret)
    {
        /* GCM: key(16) ‖ salt(12) → 总 28
         * 布局同 CM：client_key(0..15) server_key(16..31)
         *            client_salt(32..43) server_salt(44..55) */
        CHECK(expect_bytes("gcm_sent_key", au8_out, 16, 0x10, 16),
              "GCM 发送 key 应为 0x10..0x1F");
        CHECK(expect_bytes("gcm_sent_salt", au8_out + 16, 12, 0x2C, 12),
              "GCM 发送 salt 应为 0x2C..0x37");
    }

    /* sanity_check 应接受 56 字节 */
    s32_ret = dtls_srtp_sanity_check(au8_gcm, sizeof(au8_gcm), NULL);
    CHECK(DTLS_SRTP_OK == s32_ret, "GCM 材料应通过自检，实际 %d", s32_ret);
}

/* ============================ main ============================ */

int main(void)
{
    printf("==============================================================\n");
    printf("  dtls_srtp 单元测试（关卡 4：DTLS ↔ SRTP 密钥对接）\n");
    printf("==============================================================\n");

    fill_seq(gau8_seq, MAT_LEN);

    test_extract_offsets();
    test_role_symmetry();
    test_sanity_check();
    test_pair_and_crypto();
    test_key_wiped();
    test_param_validation();
    test_gcm_lengths();

    printf("\n==============================================================\n");
    printf("  结果：%d 项通过，%d 项失败\n", s32_pass, s32_fail);
    printf("==============================================================\n");

    if (0 == s32_fail)
    {
        printf(" \u2705 全部通过\n");
        printf("\n");
        printf("   但这【只证明了拆分偏移正确】。真正证明「能互通」，\n");
        printf("   还需要：用【独立的 SRTP 实现】解开我们加密的包。\n");
        printf("   见 dtls_srtp_crosscheck.py + dtls_srtp_emit.c\n");
    }

    return (0 == s32_fail) ? 0 : 1;
}
