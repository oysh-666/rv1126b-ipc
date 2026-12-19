/**
 * @file    stun_test.c
 * @brief   STUN 报文的单元测试 —— 用 RFC 5769 官方向量验证
 * @author  oysh
 * @date    2026-09-19
 *
 * 编译运行（宿主机，不需要板子）：
 *   cd app/tools
 *   gcc -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter \
 *       -o /tmp/stun_test stun_test.c \
 *       ../lib/net/webrtc/stun/stun_message.c \
 *       -I../lib/net/webrtc/stun
 *   /tmp/stun_test
 *
 * 为什么用 RFC 5769 向量：
 *   它是 STUN 的"标准答案"（对应 libsrtp 的 roc_driver）。
 *   一个向量同时能验证三件事：TLV 解析（含 padding）、HMAC-SHA1 的
 *   计算范围、CRC32 的算法 —— 任何一处算错都对不上。
 */

#include "stun_message.h"

#include <stdio.h>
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
            printf("    x [%s:%d] ", __FILE__, __LINE__);                      \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

/* ============================ RFC 5769 §2.1 官方向量 ============================ */

/**
 * Sample Request（108 字节）
 * ★ 注意 USERNAME 后面的 3 个 0x20 是 padding，不计入属性的 Length
 * ★ MESSAGE-INTEGRITY 的 key（短凭证密码）见 gau8_rfc5769_password
 */
static const uint8_t gau8_rfc5769_request[] = {
    /* ---- 20 字节头 ---- */
    0x00, 0x01, 0x00, 0x58,             /* Type=Binding Request, Len=88 */
    0x21, 0x12, 0xa4, 0x42,             /* Magic Cookie */
    0xb7, 0xe7, 0xa7, 0x01, 0xbc, 0x34, 0xd6, 0x86, 0xfa, 0x87, 0xdf, 0xae,
    /* ---- 属性区（88 字节）---- */
    /* SOFTWARE: 0x8022, len=16 */
    0x80, 0x22, 0x00, 0x10,
    'S',  'T',  'U',  'N',  ' ',  't',  'e',  's',  't',  ' ',  'c',  'l',
    'i',  'e',  'n',  't',
    /* PRIORITY: 0x0024, len=4 */
    0x00, 0x24, 0x00, 0x04,
    0x6e, 0x00, 0x01, 0xff,
    /* ICE-CONTROLLED: 0x8029, len=8 */
    0x80, 0x29, 0x00, 0x08,
    0x93, 0x2f, 0xf9, 0xb1, 0x51, 0x26, 0x3b, 0x36,
    /* USERNAME: 0x0006, len=9（值 9 字节 + padding 3 字节）*/
    0x00, 0x06, 0x00, 0x09,
    'e',  'v',  't',  'j',  ':',  'h',  '6',  'v',  'Y',
    0x20, 0x20, 0x20,
    /* MESSAGE-INTEGRITY: 0x0008, len=20 */
    0x00, 0x08, 0x00, 0x14,
    0x9a, 0xea, 0xa7, 0x0c, 0xbf, 0xd8, 0xcb, 0x56,
    0x78, 0x1e, 0xf2, 0xb5, 0xb2, 0xd3, 0xf2, 0x49,
    0xc1, 0xb5, 0x71, 0xa2,
    /* FINGERPRINT: 0x8028, len=4 */
    0x80, 0x28, 0x00, 0x04,
    0xe5, 0x7a, 0x3b, 0xcf,
};

/** RFC 5769 §2.1 给的短凭证密码（short-term credential）*/
static const char *g_psz_rfc5769_password = "VOkJxbRl1RmTxUk/WvJxBt";

/* ============================ ① 基础算法：SHA1 ============================ */

static void test_sha1(void)
{
    uint8_t au8_digest[20];
    /* 标准向量：SHA1("abc") = a9993e364706816aba3e25717850c26c9cd0d89d */
    static const uint8_t au8_expect[20] = {
        0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e,
        0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d
    };

    printf("\n① SHA1（标准向量 sha1(\"abc\")）\n");

    stun_sha1((const uint8_t *)"abc", 3u, au8_digest);

    CHECK(0 == memcmp(au8_digest, au8_expect, 20),
          "SHA1(\"abc\") 不匹配");

    /* 再做一组：长输入跨块（"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"）
     * = 84983e441c3bd26ebaae4aa1f95129e5e54670f1 */
    {
        static const uint8_t au8_expect2[20] = {
            0x84, 0x98, 0x3e, 0x44, 0x1c, 0x3b, 0xd2, 0x6e, 0xba, 0xae,
            0x4a, 0xa1, 0xf9, 0x51, 0x29, 0xe5, 0xe5, 0x46, 0x70, 0xf1
        };
        const char *psz = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
        stun_sha1((const uint8_t *)psz, (uint32_t)strlen(psz), au8_digest);
        CHECK(0 == memcmp(au8_digest, au8_expect2, 20),
              "SHA1(56 字节输入) 不匹配 —— padding 逻辑可能有问题");
    }
}

/* ============================ ② 基础算法：CRC32 ============================ */

static void test_crc32(void)
{
    printf("\n② CRC32（标准向量 crc32(\"123456789\")）\n");

    /* 标准向量：CRC32("123456789") = 0xCBF43926 */
    CHECK(0xCBF43926u == stun_crc32((const uint8_t *)"123456789", 9u),
          "CRC32(\"123456789\") 不匹配，实际 0x%08X",
          (unsigned)stun_crc32((const uint8_t *)"123456789", 9u));
}

/* ============================ ③ 解析 RFC5769 向量 ============================ */

static void test_parse_rfc5769(void)
{
    stun_msg_t  st_msg;
    stun_attr_t st_attr;
    int32_t     s32_ret;
    uint32_t    u32_off = 0;
    int32_t     s32_count = 0;
    const uint32_t u32_expect_len = (uint32_t)sizeof(gau8_rfc5769_request);

    printf("\n③ 解析 RFC5769 向量（%u 字节）\n", (unsigned)u32_expect_len);

    /* 先测 is_stun 快速判断 */
    CHECK(1 == stun_msg_is_stun(gau8_rfc5769_request, u32_expect_len),
          "is_stun 应返回 1");

    s32_ret = stun_msg_parse(gau8_rfc5769_request, u32_expect_len, &st_msg);
    CHECK(STUN_OK == s32_ret, "parse 失败，返回 %d", (int)s32_ret);

    CHECK(STUN_TYPE_BINDING_REQUEST == st_msg.u16_type,
          "Type 应为 0x0001，实际 0x%04X", (unsigned)st_msg.u16_type);
    CHECK(88u == st_msg.u16_length,
          "Length 应为 88，实际 %u", (unsigned)st_msg.u16_length);
    CHECK(STUN_MAGIC_COOKIE == st_msg.u32_magic,
          "Magic 应为 0x2112A442，实际 0x%08X", (unsigned)st_msg.u32_magic);

    /* Transaction ID 前 4 字节应是 b7 e7 a7 01 */
    CHECK((0xb7u == st_msg.au8_txid[0]) && (0xe7u == st_msg.au8_txid[1]) &&
          (0xa7u == st_msg.au8_txid[2]) && (0x01u == st_msg.au8_txid[3]),
          "Transaction ID 不匹配");

    /* 遍历全部属性，应有 6 个 */
    for (;;)
    {
        s32_ret = stun_msg_attr_next(&st_msg, &u32_off, &st_attr);
        if (STUN_OK != s32_ret)
        {
            break;
        }
        s32_count++;
        printf("    属性 %d: type=0x%04X len=%u\n", (int)s32_count,
               (unsigned)st_attr.u16_type, (unsigned)st_attr.u16_len);
    }
    CHECK(6 == s32_count, "属性个数应为 6，实际 %d", (int)s32_count);

    /* 逐个查关键属性 */
    s32_ret = stun_msg_find_attr(&st_msg, STUN_ATTR_SOFTWARE, &st_attr);
    CHECK(STUN_OK == s32_ret, "找不到 SOFTWARE");
    if (STUN_OK == s32_ret)
    {
        CHECK(16u == st_attr.u16_len, "SOFTWARE 长度应为 16");
        CHECK(0 == memcmp(st_attr.pu8_value, "STUN test client", 16),
              "SOFTWARE 内容不匹配");
    }

    s32_ret = stun_msg_find_attr(&st_msg, STUN_ATTR_USERNAME, &st_attr);
    CHECK(STUN_OK == s32_ret, "找不到 USERNAME");
    if (STUN_OK == s32_ret)
    {
        /* ★ 长度是 9，不是 12 —— padding 不计入 Length */
        CHECK(9u == st_attr.u16_len, "USERNAME 长度应为 9（不含 padding），实际 %u",
              (unsigned)st_attr.u16_len);
        CHECK(0 == memcmp(st_attr.pu8_value, "evtj:h6vY", 9),
              "USERNAME 内容不匹配");
    }

    /* 不存在的属性 */
    s32_ret = stun_msg_find_attr(&st_msg, STUN_ATTR_REALM, &st_attr);
    CHECK(STUN_ERR_NOT_FOUND == s32_ret,
          "REALM 不存在，应返回 NOT_FOUND，实际 %d", (int)s32_ret);
}

/* ============================ ④ FINGERPRINT 校验 ============================ */

static void test_fingerprint(void)
{
    printf("\n④ 校验 RFC5769 向量的 FINGERPRINT\n");

    CHECK(STUN_OK == stun_check_fingerprint(gau8_rfc5769_request,
                                            (uint32_t)sizeof(gau8_rfc5769_request)),
          "FINGERPRINT 校验失败");

    /* 改一个字节 → 必须失败 */
    {
        uint8_t au8_bad[sizeof(gau8_rfc5769_request)];
        memcpy(au8_bad, gau8_rfc5769_request, sizeof(au8_bad));
        au8_bad[30] ^= 0x01u;   /* 改 SOFTWARE 内容里的一个 bit */
        CHECK(STUN_ERR_BAD_FINGERPRINT == stun_check_fingerprint(au8_bad,
                                                                 sizeof(au8_bad)),
              "改字节后 FINGERPRINT 应失败");
    }
}

/* ============================ ⑤ MESSAGE-INTEGRITY 校验 ============================ */

static void test_integrity(void)
{
    printf("\n⑤ 校验 RFC5769 向量的 MESSAGE-INTEGRITY\n");

    CHECK(STUN_OK == stun_check_integrity(
                         gau8_rfc5769_request,
                         (uint32_t)sizeof(gau8_rfc5769_request),
                         (const uint8_t *)g_psz_rfc5769_password,
                         (uint32_t)strlen(g_psz_rfc5769_password)),
          "MESSAGE-INTEGRITY 校验失败");

    /* 错密码 → 必须失败 */
    CHECK(STUN_ERR_BAD_INTEGRITY == stun_check_integrity(
                                        gau8_rfc5769_request,
                                        (uint32_t)sizeof(gau8_rfc5769_request),
                                        (const uint8_t *)"wrong-password", 14u),
          "错密码应导致 MI 校验失败");
}

/* ============================ ⑥ XOR-MAPPED-ADDRESS ============================ */

static void test_xor_addr(void)
{
    /* RFC 5769 §2.2 的响应向量里，XOR-MAPPED-ADDRESS 值是：
     *   00 01 a1 47 e1 12 a6 43
     * 应解出 192.0.2.1:32853（txid 同 request）*/
    static const uint8_t au8_txid[12] = {
        0xb7, 0xe7, 0xa7, 0x01, 0xbc, 0x34, 0xd6, 0x86, 0xfa, 0x87, 0xdf, 0xae
    };
    static const uint8_t au8_value[8] = {
        0x00, 0x01, 0xa1, 0x47, 0xe1, 0x12, 0xa6, 0x43
    };
    stun_attr_t st_attr;
    uint8_t     au8_ip[16];
    uint16_t    u16_port = 0;
    int32_t     s32_is_ipv6 = 0;
    int32_t     s32_ret;

    printf("\n⑥ XOR-MAPPED-ADDRESS 解码（RFC5769 响应向量）\n");

    memset(&st_attr, 0, sizeof(st_attr));
    memset(au8_ip, 0, sizeof(au8_ip));
    st_attr.u16_type  = STUN_ATTR_XOR_MAPPED_ADDRESS;
    st_attr.u16_len   = 8u;
    st_attr.pu8_value = au8_value;

    s32_ret = stun_attr_get_xor_addr(&st_attr, au8_txid, au8_ip, &u16_port,
                                     &s32_is_ipv6);
    CHECK(STUN_OK == s32_ret, "解码失败，返回 %d", (int)s32_ret);
    CHECK(0 == s32_is_ipv6, "应为 IPv4");
    CHECK((192u == au8_ip[0]) && (0u == au8_ip[1]) && (2u == au8_ip[2]) &&
          (1u == au8_ip[3]),
          "IP 应为 192.0.2.1，实际 %u.%u.%u.%u", au8_ip[0], au8_ip[1],
          au8_ip[2], au8_ip[3]);
    CHECK(32853u == u16_port, "端口应为 32853，实际 %u", (unsigned)u16_port);
}

/* ============================ ⑦ 构造响应 + 往返 ============================ */

static void test_build_response(void)
{
    stun_msg_t  st_req;
    stun_msg_t  st_resp;
    stun_attr_t st_attr;
    uint8_t     au8_out[256];
    uint32_t    u32_out_len = 0;
    uint8_t     au8_ip[16];
    uint16_t    u16_port = 0;
    int32_t     s32_ret;
    int32_t     s32_is_ipv6 = 0;
    static const uint8_t au8_src_ip[4] = { 192u, 168u, 0u, 158u };
    const uint16_t u16_src_port = 54321u;
    const char    *psz_pwd = "test-ice-pwd-1234567890";

    printf("\n⑦ 构造 Binding Response + 往返验证\n");

    s32_ret = stun_msg_parse(gau8_rfc5769_request, sizeof(gau8_rfc5769_request),
                             &st_req);
    CHECK(STUN_OK == s32_ret, "解析请求失败");

    s32_ret = stun_build_binding_response(&st_req, au8_src_ip, u16_src_port,
                                          (const uint8_t *)psz_pwd,
                                          (uint32_t)strlen(psz_pwd),
                                          "rv1126b-stun",
                                          au8_out, sizeof(au8_out), &u32_out_len);
    CHECK(STUN_OK == s32_ret, "构造响应失败，返回 %d", (int)s32_ret);
    printf("    生成 %u 字节\n", (unsigned)u32_out_len);

    /* --- 解析回来 --- */
    s32_ret = stun_msg_parse(au8_out, u32_out_len, &st_resp);
    CHECK(STUN_OK == s32_ret, "响应解析失败");
    CHECK(STUN_TYPE_BINDING_SUCCESS_RESP == st_resp.u16_type,
          "响应 Type 应为 0x0101，实际 0x%04X", (unsigned)st_resp.u16_type);
    CHECK(0 == memcmp(st_resp.au8_txid, st_req.au8_txid, 12),
          "Transaction ID 未正确回显");

    /* --- XOR-MAPPED-ADDRESS 能解回原地址 --- */
    s32_ret = stun_msg_find_attr(&st_resp, STUN_ATTR_XOR_MAPPED_ADDRESS, &st_attr);
    CHECK(STUN_OK == s32_ret, "找不到 XOR-MAPPED-ADDRESS");
    if (STUN_OK == s32_ret)
    {
        memset(au8_ip, 0, sizeof(au8_ip));
        s32_ret = stun_attr_get_xor_addr(&st_attr, st_resp.au8_txid, au8_ip,
                                         &u16_port, &s32_is_ipv6);
        CHECK(STUN_OK == s32_ret, "XOR-MAPPED-ADDRESS 解码失败");
        CHECK(0 == memcmp(au8_ip, au8_src_ip, 4), "IP 往返不一致");
        CHECK(u16_src_port == u16_port, "端口往返不一致：期望 %u 实际 %u",
              (unsigned)u16_src_port, (unsigned)u16_port);
    }

    /* --- MI 校验（用同一密码）--- */
    CHECK(STUN_OK == stun_check_integrity(au8_out, u32_out_len,
                                          (const uint8_t *)psz_pwd,
                                          (uint32_t)strlen(psz_pwd)),
          "自生成响应的 MI 校验失败");

    /* --- MI 校验（用错密码必须失败）--- */
    CHECK(STUN_ERR_BAD_INTEGRITY ==
              stun_check_integrity(au8_out, u32_out_len,
                                   (const uint8_t *)"bad", 3u),
          "错密码应导致 MI 校验失败");

    /* --- FP 校验 --- */
    CHECK(STUN_OK == stun_check_fingerprint(au8_out, u32_out_len),
          "自生成响应的 FINGERPRINT 校验失败");

    /* --- 属性顺序必须是 XMA → SW → MI → FP --- */
    {
        uint32_t    u32_off = 0;
        uint16_t    au16_order[4];
        int32_t     s32_i = 0;

        while ((s32_i < 4) &&
               (STUN_OK == stun_msg_attr_next(&st_resp, &u32_off, &st_attr)))
        {
            au16_order[s32_i] = st_attr.u16_type;
            s32_i++;
        }
        CHECK((4 == s32_i) &&
              (STUN_ATTR_XOR_MAPPED_ADDRESS == au16_order[0]) &&
              (STUN_ATTR_SOFTWARE == au16_order[1]) &&
              (STUN_ATTR_MESSAGE_INTEGRITY == au16_order[2]) &&
              (STUN_ATTR_FINGERPRINT == au16_order[3]),
              "属性顺序不对（MI 必须在 FP 之前）");
    }
}

/* ============================ ⑧ 边界与错误处理 ============================ */

static void test_edge_cases(void)
{
    stun_msg_t st_msg;
    uint8_t    au8_bad[64];

    printf("\n⑧ 边界与错误处理\n");

    /* 太短 */
    CHECK(STUN_ERR_TOO_SHORT == stun_msg_parse(gau8_rfc5769_request, 10u, &st_msg),
          "长度 10 应报 TOO_SHORT");

    /* Magic Cookie 错 */
    memcpy(au8_bad, gau8_rfc5769_request, 64);
    au8_bad[4] = 0x00u;
    CHECK(STUN_ERR_BAD_MAGIC == stun_msg_parse(au8_bad, 64u, &st_msg),
          "Magic 错应报 BAD_MAGIC");

    /* is_stun 对短包返回 0 */
    CHECK(0 == stun_msg_is_stun(gau8_rfc5769_request, 10u),
          "短包 is_stun 应返回 0");

    /* is_stun 对错误的 magic 返回 0 */
    memcpy(au8_bad, gau8_rfc5769_request, 64);
    au8_bad[4] = 0x00u;
    CHECK(0 == stun_msg_is_stun(au8_bad, 64u), "bad magic 应返回 0");

    /* 头的 Length 超过实收长度 */
    memcpy(au8_bad, gau8_rfc5769_request, 64);
    au8_bad[3] = 0xFFu;    /* Length = 0xFFFF */
    CHECK(STUN_ERR_LEN_MISMATCH == stun_msg_parse(au8_bad, 64u, &st_msg),
          "Length 超长应报 LEN_MISMATCH");

    /* 输出缓冲不足 */
    {
        stun_msg_t st_req;
        uint8_t    au8_small[24];
        uint32_t   u32_len = 0;
        static const uint8_t au8_ip[4] = { 1u, 2u, 3u, 4u };

        stun_msg_parse(gau8_rfc5769_request, sizeof(gau8_rfc5769_request), &st_req);
        CHECK(STUN_ERR_NO_SPACE ==
                  stun_build_binding_response(&st_req, au8_ip, 1234u, NULL, 0u,
                                              NULL, au8_small, sizeof(au8_small),
                                              &u32_len),
              "缓冲 24 字节应报 NO_SPACE");
    }

    /* 空参数 */
    CHECK(STUN_ERR_PARAM == stun_msg_parse(NULL, 100u, &st_msg), "NULL buf");
    CHECK(STUN_ERR_PARAM == stun_msg_parse(gau8_rfc5769_request, 100u, NULL),
          "NULL msg");
}

/* ============================ main ============================ */

int main(void)
{
    printf("========================================\n");
    printf(" STUN message 单元测试\n");
    printf(" 基准：RFC 5769 §2 官方测试向量\n");
    printf("========================================\n");

    test_sha1();
    test_crc32();
    test_parse_rfc5769();
    test_fingerprint();
    test_integrity();
    test_xor_addr();
    test_build_response();
    test_edge_cases();

    printf("\n========================================\n");
    printf(" 通过 %d 项，失败 %d 项\n", (int)s32_pass, (int)s32_fail);
    printf("========================================\n");

    return (0 == s32_fail) ? 0 : 1;
}