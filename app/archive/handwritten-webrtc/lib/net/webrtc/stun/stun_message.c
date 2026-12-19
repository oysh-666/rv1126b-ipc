/**
 * @file    stun_message.c
 * @brief   STUN 报文解析与构造实现（RFC 5389）
 * @author  oysh
 * @date    2026-09-19
 *
 * 实现要点（每个都有对应的单测）：
 *
 *   ① SHA1 / HMAC-SHA1 / CRC32 都自己写 —— STUN 的 HMAC 输入范围特殊
 *      （要临时改 Length 字段），用库也得自己控制输入；自己写能用
 *      标准向量独立验证。
 *
 *   ② 就地解析不拷贝 —— 与 rtp_h264.c 的零拷贝风格一致。
 *
 *   ③ parse / verify 分离 —— 构造响应时不需要验证，职责更清晰。
 *
 *   ④ 遇到"算的时候算进去、但不参与数据"的不对称处理（MI 和 FP），
 *      这里是最容易写错的地方，代码里用 ⚠️ 标注。
 */

#include "stun_message.h"

#include <string.h>

/* ================================================================
 * 大端读写（STUN 所有多字节字段都是网络字节序）
 * ================================================================ */

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t get_u32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

/* ================================================================
 * SHA-1（RFC 3174）
 *
 * 选择自己写而不是用 OpenSSL：STUN 的 HMAC 输入范围需要精细控制
 * （临时改写头的 Length 字段），自己写能完全掌控且有标准向量可验证。
 * ================================================================ */

#define SHA1_BLOCK_BYTES    (64u)
#define SHA1_DIGEST_BYTES   (20u)

typedef struct
{
    uint32_t au32_state[5];
    uint64_t u64_total_bits;
    uint8_t  au8_block[SHA1_BLOCK_BYTES];
    uint32_t u32_block_len;
} sha1_ctx_t;

#define ROTL32(x, n)    (((x) << (n)) | ((x) >> (32 - (n))))

static void sha1_init(sha1_ctx_t *pst_ctx)
{
    pst_ctx->au32_state[0] = 0x67452301u;
    pst_ctx->au32_state[1] = 0xEFCDAB89u;
    pst_ctx->au32_state[2] = 0x98BADCFEu;
    pst_ctx->au32_state[3] = 0x10325476u;
    pst_ctx->au32_state[4] = 0xC3D2E1F0u;
    pst_ctx->u64_total_bits = 0;
    pst_ctx->u32_block_len  = 0;
}

/** 处理一个已填满的 64 字节块 */
static void sha1_process_block(sha1_ctx_t *pst_ctx, const uint8_t *pu8_block)
{
    uint32_t au32_w[80];
    uint32_t u32_a;
    uint32_t u32_b;
    uint32_t u32_c;
    uint32_t u32_d;
    uint32_t u32_e;
    uint32_t u32_f;
    uint32_t u32_k;
    uint32_t u32_tmp;
    int32_t  s32_i;

    for (s32_i = 0; s32_i < 16; s32_i++)
    {
        au32_w[s32_i] = get_u32(pu8_block + (s32_i * 4));
    }
    for (s32_i = 16; s32_i < 80; s32_i++)
    {
        au32_w[s32_i] = ROTL32(au32_w[s32_i - 3] ^ au32_w[s32_i - 8] ^
                                   au32_w[s32_i - 14] ^ au32_w[s32_i - 16],
                               1);
    }

    u32_a = pst_ctx->au32_state[0];
    u32_b = pst_ctx->au32_state[1];
    u32_c = pst_ctx->au32_state[2];
    u32_d = pst_ctx->au32_state[3];
    u32_e = pst_ctx->au32_state[4];

    for (s32_i = 0; s32_i < 80; s32_i++)
    {
        if (s32_i < 20)
        {
            u32_f = (u32_b & u32_c) | ((~u32_b) & u32_d);
            u32_k = 0x5A827999u;
        }
        else if (s32_i < 40)
        {
            u32_f = u32_b ^ u32_c ^ u32_d;
            u32_k = 0x6ED9EBA1u;
        }
        else if (s32_i < 60)
        {
            u32_f = (u32_b & u32_c) | (u32_b & u32_d) | (u32_c & u32_d);
            u32_k = 0x8F1BBCDCu;
        }
        else
        {
            u32_f = u32_b ^ u32_c ^ u32_d;
            u32_k = 0xCA62C1D6u;
        }

        u32_tmp = ROTL32(u32_a, 5) + u32_f + u32_e + u32_k + au32_w[s32_i];
        u32_e   = u32_d;
        u32_d   = u32_c;
        u32_c   = ROTL32(u32_b, 30);
        u32_b   = u32_a;
        u32_a   = u32_tmp;
    }

    pst_ctx->au32_state[0] += u32_a;
    pst_ctx->au32_state[1] += u32_b;
    pst_ctx->au32_state[2] += u32_c;
    pst_ctx->au32_state[3] += u32_d;
    pst_ctx->au32_state[4] += u32_e;
}

static void sha1_update(sha1_ctx_t *pst_ctx, const uint8_t *pu8_data,
                        uint32_t u32_len)
{
    uint32_t u32_i = 0;
    uint32_t u32_need;
    uint32_t u32_take;

    pst_ctx->u64_total_bits += ((uint64_t)u32_len * 8u);

    while (u32_i < u32_len)
    {
        u32_need = SHA1_BLOCK_BYTES - pst_ctx->u32_block_len;
        u32_take = (u32_len - u32_i < u32_need) ? (u32_len - u32_i) : u32_need;

        memcpy(pst_ctx->au8_block + pst_ctx->u32_block_len, pu8_data + u32_i,
               u32_take);
        pst_ctx->u32_block_len += u32_take;
        u32_i += u32_take;

        if (SHA1_BLOCK_BYTES == pst_ctx->u32_block_len)
        {
            sha1_process_block(pst_ctx, pst_ctx->au8_block);
            pst_ctx->u32_block_len = 0;
        }
    }
}

static void sha1_final(sha1_ctx_t *pst_ctx, uint8_t au8_out[SHA1_DIGEST_BYTES])
{
    uint64_t u64_bits = pst_ctx->u64_total_bits;
    uint32_t u32_pad_len;
    uint32_t u32_i;

    /* 填充：先 0x80，再补 0 到 56 (mod 64)，最后 8 字节是【大端】的 bit 长度 */
    pst_ctx->au8_block[pst_ctx->u32_block_len] = 0x80u;
    pst_ctx->u32_block_len++;

    if (pst_ctx->u32_block_len > 56u)
    {
        while (pst_ctx->u32_block_len < SHA1_BLOCK_BYTES)
        {
            pst_ctx->au8_block[pst_ctx->u32_block_len] = 0x00u;
            pst_ctx->u32_block_len++;
        }
        sha1_process_block(pst_ctx, pst_ctx->au8_block);
        pst_ctx->u32_block_len = 0;
    }

    u32_pad_len = 56u - pst_ctx->u32_block_len;
    for (u32_i = 0; u32_i < u32_pad_len; u32_i++)
    {
        pst_ctx->au8_block[pst_ctx->u32_block_len + u32_i] = 0x00u;
    }
    pst_ctx->u32_block_len += u32_pad_len;

    put_u32(pst_ctx->au8_block + 56, (uint32_t)(u64_bits >> 32));
    put_u32(pst_ctx->au8_block + 60, (uint32_t)(u64_bits & 0xFFFFFFFFu));
    sha1_process_block(pst_ctx, pst_ctx->au8_block);

    for (u32_i = 0; u32_i < 5u; u32_i++)
    {
        put_u32(au8_out + (u32_i * 4u), pst_ctx->au32_state[u32_i]);
    }

    /* 抹掉中间状态，避免密钥残留 */
    memset(pst_ctx, 0, sizeof(*pst_ctx));
}

void stun_sha1(const uint8_t *pu8_data, uint32_t u32_len,
               uint8_t au8_out[SHA1_DIGEST_BYTES])
{
    sha1_ctx_t st_ctx;

    if ((NULL == pu8_data) || (NULL == au8_out))
    {
        return;
    }

    sha1_init(&st_ctx);
    sha1_update(&st_ctx, pu8_data, u32_len);
    sha1_final(&st_ctx, au8_out);
}

/* ================================================================
 * HMAC-SHA1（RFC 2104）
 * ================================================================ */

void stun_hmac_sha1(const uint8_t *pu8_key, uint32_t u32_key_len,
                    const uint8_t *pu8_data, uint32_t u32_data_len,
                    uint8_t au8_out[SHA1_DIGEST_BYTES])
{
    uint8_t  au8_k[SHA1_BLOCK_BYTES];       /* 规整后的密钥 */
    uint8_t  au8_ipad[SHA1_BLOCK_BYTES];
    uint8_t  au8_opad[SHA1_BLOCK_BYTES];
    uint8_t  au8_inner[SHA1_DIGEST_BYTES];
    sha1_ctx_t st_ctx;
    uint32_t u32_i;

    if ((NULL == pu8_key) || (NULL == pu8_data) || (NULL == au8_out))
    {
        return;
    }

    /* 密钥长于块长则先哈希，短则补 0 */
    memset(au8_k, 0, sizeof(au8_k));
    if (u32_key_len > SHA1_BLOCK_BYTES)
    {
        stun_sha1(pu8_key, u32_key_len, au8_k);
    }
    else
    {
        memcpy(au8_k, pu8_key, u32_key_len);
    }

    for (u32_i = 0; u32_i < SHA1_BLOCK_BYTES; u32_i++)
    {
        au8_ipad[u32_i] = (uint8_t)(au8_k[u32_i] ^ 0x36u);
        au8_opad[u32_i] = (uint8_t)(au8_k[u32_i] ^ 0x5Cu);
    }

    /* inner = SHA1(ipad ‖ data) */
    sha1_init(&st_ctx);
    sha1_update(&st_ctx, au8_ipad, SHA1_BLOCK_BYTES);
    sha1_update(&st_ctx, pu8_data, u32_data_len);
    sha1_final(&st_ctx, au8_inner);

    /* outer = SHA1(opad ‖ inner) */
    sha1_init(&st_ctx);
    sha1_update(&st_ctx, au8_opad, SHA1_BLOCK_BYTES);
    sha1_update(&st_ctx, au8_inner, SHA1_DIGEST_BYTES);
    sha1_final(&st_ctx, au8_out);

    memset(au8_k, 0, sizeof(au8_k));
    memset(au8_ipad, 0, sizeof(au8_ipad));
    memset(au8_opad, 0, sizeof(au8_opad));
    memset(au8_inner, 0, sizeof(au8_inner));
}

/* ================================================================
 * CRC-32（IEEE 802.3，反射多项式 0xEDB88320）
 *
 * 不用静态表：位运算版本对 STUN 这种百字节级输入完全够快，
 * 且避免静态初始化带来的线程安全隐患。
 * ================================================================ */

uint32_t stun_crc32(const uint8_t *pu8_data, uint32_t u32_len)
{
    uint32_t u32_crc = 0xFFFFFFFFu;
    uint32_t u32_i;
    int32_t  s32_j;

    if (NULL == pu8_data)
    {
        return 0;
    }

    for (u32_i = 0; u32_i < u32_len; u32_i++)
    {
        u32_crc ^= (uint32_t)pu8_data[u32_i];
        for (s32_j = 0; s32_j < 8; s32_j++)
        {
            if (0u != (u32_crc & 1u))
            {
                u32_crc = (u32_crc >> 1) ^ 0xEDB88320u;
            }
            else
            {
                u32_crc >>= 1;
            }
        }
    }

    return u32_crc ^ 0xFFFFFFFFu;
}

/** FINGERPRINT 用的值：CRC32 后再异或 "STUN"（0x5354554e）*/
static uint32_t fingerprint_value(const uint8_t *pu8_data, uint32_t u32_len)
{
    return stun_crc32(pu8_data, u32_len) ^ 0x5354554Eu;
}

/* ================================================================
 * 解析
 * ================================================================ */

int32_t stun_msg_is_stun(const uint8_t *pu8_buf, uint32_t u32_len)
{
    if (NULL == pu8_buf)
    {
        return 0;
    }
    if (u32_len < STUN_HEADER_BYTES)
    {
        return 0;
    }
    if (STUN_MAGIC_COOKIE != get_u32(pu8_buf + 4))
    {
        return 0;
    }
    return 1;
}

int32_t stun_msg_parse(const uint8_t *pu8_buf, uint32_t u32_len,
                       stun_msg_t *pst_msg)
{
    uint32_t u32_i;

    if ((NULL == pu8_buf) || (NULL == pst_msg))
    {
        return STUN_ERR_PARAM;
    }

    if (u32_len < STUN_HEADER_BYTES)
    {
        return STUN_ERR_TOO_SHORT;
    }

    if (STUN_MAGIC_COOKIE != get_u32(pu8_buf + 4))
    {
        return STUN_ERR_BAD_MAGIC;
    }

    memset(pst_msg, 0, sizeof(*pst_msg));

    pst_msg->u16_type   = get_u16(pu8_buf + 0);
    pst_msg->u16_length = get_u16(pu8_buf + 2);
    pst_msg->u32_magic  = get_u32(pu8_buf + 4);

    for (u32_i = 0; u32_i < STUN_TXID_BYTES; u32_i++)
    {
        pst_msg->au8_txid[u32_i] = pu8_buf[8 + u32_i];
    }

    /* 属性区长度必须 4 对齐 */
    if (0u != (pst_msg->u16_length & 3u))
    {
        return STUN_ERR_LEN_MISMATCH;
    }

    /* 头的 Length 不能超出实收长度 */
    if (((uint32_t)STUN_HEADER_BYTES + (uint32_t)pst_msg->u16_length) > u32_len)
    {
        return STUN_ERR_LEN_MISMATCH;
    }

    pst_msg->pu8_buf     = pu8_buf;
    pst_msg->u32_buf_len = u32_len;

    return STUN_OK;
}

int32_t stun_msg_attr_next(const stun_msg_t *pst_msg, uint32_t *pu32_offset,
                           stun_attr_t *pst_attr)
{
    uint32_t u32_off;
    uint32_t u32_padded;
    const uint8_t *pu8_attr;

    if ((NULL == pst_msg) || (NULL == pu32_offset) || (NULL == pst_attr) ||
        (NULL == pst_msg->pu8_buf))
    {
        return STUN_ERR_PARAM;
    }

    u32_off = *pu32_offset;

    /* 已到属性区末尾 → 正常结束 */
    if ((u32_off + STUN_ATTR_HEADER_BYTES) > (uint32_t)pst_msg->u16_length)
    {
        return STUN_ERR_NOT_FOUND;
    }

    /* 属性头不能跨出属性区 */
    if ((u32_off + STUN_ATTR_HEADER_BYTES) > (uint32_t)pst_msg->u16_length)
    {
        return STUN_ERR_BAD_ATTR;
    }

    pu8_attr = pst_msg->pu8_buf + STUN_HEADER_BYTES + u32_off;

    memset(pst_attr, 0, sizeof(*pst_attr));
    pst_attr->u16_type  = get_u16(pu8_attr + 0);
    pst_attr->u16_len   = get_u16(pu8_attr + 2);
    pst_attr->pu8_value = pu8_attr + STUN_ATTR_HEADER_BYTES;
    pst_attr->u32_value_offset = STUN_HEADER_BYTES + u32_off + STUN_ATTR_HEADER_BYTES;

    /* 值不能跨出属性区 */
    if ((u32_off + STUN_ATTR_HEADER_BYTES + (uint32_t)pst_attr->u16_len) >
        (uint32_t)pst_msg->u16_length)
    {
        return STUN_ERR_BAD_ATTR;
    }

    /* 下一个属性位置：跳过值和 padding */
    u32_padded   = (((uint32_t)pst_attr->u16_len + 3u) & ~3u);
    *pu32_offset = u32_off + STUN_ATTR_HEADER_BYTES + u32_padded;

    return STUN_OK;
}

int32_t stun_msg_find_attr(const stun_msg_t *pst_msg, uint16_t u16_type,
                           stun_attr_t *pst_attr)
{
    uint32_t    u32_off = 0;
    stun_attr_t st_attr;
    int32_t     s32_ret;

    if ((NULL == pst_msg) || (NULL == pst_attr))
    {
        return STUN_ERR_PARAM;
    }

    for (;;)
    {
        s32_ret = stun_msg_attr_next(pst_msg, &u32_off, &st_attr);
        if (STUN_OK != s32_ret)
        {
            return (STUN_ERR_NOT_FOUND == s32_ret) ? STUN_ERR_NOT_FOUND : s32_ret;
        }
        if (st_attr.u16_type == u16_type)
        {
            *pst_attr = st_attr;
            return STUN_OK;
        }
    }
}

/* ================================================================
 * 校验
 * ================================================================ */

int32_t stun_check_fingerprint(const uint8_t *pu8_buf, uint32_t u32_len)
{
    stun_msg_t  st_msg;
    stun_attr_t st_attr;
    int32_t     s32_ret;
    uint32_t    u32_fp_off;     /* FINGERPRINT 属性头的偏移（相对整包）*/
    uint32_t    u32_dummy_len;  /* 临时改 Length 用 */
    uint8_t     au8_tmp[STUN_MAX_PACKET_BYTES];
    uint32_t    u32_expect;
    uint32_t    u32_actual;
    uint16_t    u16_saved;

    if ((NULL == pu8_buf) || (u32_len < STUN_HEADER_BYTES))
    {
        return STUN_ERR_PARAM;
    }
    if (u32_len > STUN_MAX_PACKET_BYTES)
    {
        return STUN_ERR_PARAM;
    }

    s32_ret = stun_msg_parse(pu8_buf, u32_len, &st_msg);
    if (STUN_OK != s32_ret)
    {
        return s32_ret;
    }

    s32_ret = stun_msg_find_attr(&st_msg, STUN_ATTR_FINGERPRINT, &st_attr);
    if (STUN_OK != s32_ret)
    {
        return STUN_ERR_NOT_FOUND;
    }

    if (4u != st_attr.u16_len)
    {
        return STUN_ERR_BAD_FINGERPRINT;
    }

    /* FINGERPRINT 属性头的位置 = 值偏移 - 4 */
    u32_fp_off = st_attr.u32_value_offset - STUN_ATTR_HEADER_BYTES;

    /* ★★ 关键：计算 CRC 时，包头里的 Length 要临时改成
     *     【含 FINGERPRINT 属性自身】的值。
     *     但 CRC 的数据只到 FINGERPRINT 之前 —— 这个不对称是规范故意的。 */
    u32_dummy_len = u32_fp_off - STUN_HEADER_BYTES + STUN_FP_ATTR_BYTES;
    if (u32_dummy_len > 0xFFFFu)
    {
        return STUN_ERR_BAD_FINGERPRINT;
    }

    memcpy(au8_tmp, pu8_buf, u32_fp_off);
    u16_saved = get_u16(au8_tmp + 2);
    put_u16(au8_tmp + 2, (uint16_t)u32_dummy_len);
    (void)u16_saved;    /* 只为可读性保留，实际不需要还原（用的是副本）*/

    u32_expect = fingerprint_value(au8_tmp, u32_fp_off);
    u32_actual = get_u32(st_attr.pu8_value);

    if (u32_expect != u32_actual)
    {
        return STUN_ERR_BAD_FINGERPRINT;
    }

    return STUN_OK;
}

int32_t stun_check_integrity(const uint8_t *pu8_buf, uint32_t u32_len,
                             const uint8_t *pu8_key, uint32_t u32_key_len)
{
    stun_msg_t  st_msg;
    stun_attr_t st_attr;
    int32_t     s32_ret;
    uint32_t    u32_mi_off;     /* MESSAGE-INTEGRITY 属性头的偏移 */
    uint32_t    u32_dummy_len;
    uint8_t     au8_tmp[STUN_MAX_PACKET_BYTES];
    uint8_t     au8_mac[STUN_HMAC_BYTES];

    if ((NULL == pu8_buf) || (NULL == pu8_key) || (0u == u32_key_len))
    {
        return STUN_ERR_PARAM;
    }
    if (u32_len > STUN_MAX_PACKET_BYTES)
    {
        return STUN_ERR_PARAM;
    }

    s32_ret = stun_msg_parse(pu8_buf, u32_len, &st_msg);
    if (STUN_OK != s32_ret)
    {
        return s32_ret;
    }

    s32_ret = stun_msg_find_attr(&st_msg, STUN_ATTR_MESSAGE_INTEGRITY, &st_attr);
    if (STUN_OK != s32_ret)
    {
        return STUN_ERR_NOT_FOUND;
    }

    if (STUN_HMAC_BYTES != st_attr.u16_len)
    {
        return STUN_ERR_BAD_INTEGRITY;
    }

    u32_mi_off = st_attr.u32_value_offset - STUN_ATTR_HEADER_BYTES;

    /* ★★ 关键（90% 的实现第一次写错就在这里）：
     *     HMAC 输入的 Length = (MI 属性偏移 - 20) + 24
     *     —— 即"含 MI 属性自身的 24 字节"，
     *     但参与 HMAC 的【数据】只到 MI 属性之前，不含那 24 字节。
     */
    u32_dummy_len = u32_mi_off - STUN_HEADER_BYTES + STUN_MI_ATTR_BYTES;
    if (u32_dummy_len > 0xFFFFu)
    {
        return STUN_ERR_BAD_INTEGRITY;
    }

    memcpy(au8_tmp, pu8_buf, u32_mi_off);
    put_u16(au8_tmp + 2, (uint16_t)u32_dummy_len);

    stun_hmac_sha1(pu8_key, u32_key_len, au8_tmp, u32_mi_off, au8_mac);

    if (0 != memcmp(au8_mac, st_attr.pu8_value, STUN_HMAC_BYTES))
    {
        return STUN_ERR_BAD_INTEGRITY;
    }

    return STUN_OK;
}

int32_t stun_attr_get_xor_addr(const stun_attr_t *pst_attr,
                               const uint8_t au8_txid[STUN_TXID_BYTES],
                               uint8_t *pu8_ip_out, uint16_t *pu16_port_out,
                               int32_t *ps32_is_ipv6)
{
    uint8_t        u8_family;
    uint16_t       u16_port_xor;
    const uint8_t *pu8_ip_xor;
    uint32_t       u32_ip_len;
    uint32_t       u32_i;
    uint8_t        au8_key[16];

    if ((NULL == pst_attr) || (NULL == au8_txid) || (NULL == pu8_ip_out) ||
        (NULL == pu16_port_out))
    {
        return STUN_ERR_PARAM;
    }

    /* 最小长度：1(保留) + 1(family) + 2(port) + 4(IPv4) = 8 */
    if (pst_attr->u16_len < 8u)
    {
        return STUN_ERR_BAD_ATTR;
    }

    /* ★ 注意偏移：value[0] 是保留字节，value[1] 才是 family */
    u8_family = pst_attr->pu8_value[1];

    if (STUN_FAMILY_IPV4 == u8_family)
    {
        u32_ip_len = 4u;
    }
    else if (STUN_FAMILY_IPV6 == u8_family)
    {
        u32_ip_len = 16u;
    }
    else
    {
        return STUN_ERR_BAD_ATTR;
    }

    if ((uint32_t)pst_attr->u16_len < (4u + u32_ip_len))
    {
        return STUN_ERR_BAD_ATTR;
    }

    /* 异或密钥：magic cookie(4) ‖ txid(12) = 16 字节 */
    put_u32(au8_key + 0, STUN_MAGIC_COOKIE);
    for (u32_i = 0; u32_i < STUN_TXID_BYTES; u32_i++)
    {
        au8_key[4 + u32_i] = au8_txid[u32_i];
    }

    /* 端口：异或 magic cookie 的高 16 位（= 0x2112）*/
    u16_port_xor  = get_u16(pst_attr->pu8_value + 2);
    *pu16_port_out = (uint16_t)(u16_port_xor ^ (uint16_t)(STUN_MAGIC_COOKIE >> 16));

    pu8_ip_xor = pst_attr->pu8_value + 4;
    for (u32_i = 0; u32_i < u32_ip_len; u32_i++)
    {
        pu8_ip_out[u32_i] = (uint8_t)(pu8_ip_xor[u32_i] ^ au8_key[u32_i]);
    }

    if (NULL != ps32_is_ipv6)
    {
        *ps32_is_ipv6 = (STUN_FAMILY_IPV6 == u8_family) ? 1 : 0;
    }

    return STUN_OK;
}

/* ================================================================
 * 构造响应
 * ================================================================ */

/**
 * @brief 追加一个普通属性（自动补 padding）
 * @note  不处理 MESSAGE-INTEGRITY / FINGERPRINT —— 它们要特殊处理 Length
 */
static int32_t append_attr(uint8_t *pu8_out, uint32_t u32_cap,
                           uint32_t *pu32_off, uint16_t u16_type,
                           const uint8_t *pu8_val, uint16_t u16_len)
{
    uint32_t u32_padded = (((uint32_t)u16_len + 3u) & ~3u);

    if ((*pu32_off + STUN_ATTR_HEADER_BYTES + u32_padded) > u32_cap)
    {
        return STUN_ERR_NO_SPACE;
    }

    put_u16(pu8_out + *pu32_off + 0, u16_type);
    put_u16(pu8_out + *pu32_off + 2, u16_len);

    if (u16_len > 0u)
    {
        memcpy(pu8_out + *pu32_off + STUN_ATTR_HEADER_BYTES, pu8_val, u16_len);
    }

    /* padding 必须显式清零 —— 否则可能泄漏栈上的旧数据 */
    if (u32_padded > (uint32_t)u16_len)
    {
        memset(pu8_out + *pu32_off + STUN_ATTR_HEADER_BYTES + u16_len, 0,
               u32_padded - (uint32_t)u16_len);
    }

    *pu32_off += (STUN_ATTR_HEADER_BYTES + u32_padded);
    return STUN_OK;
}

int32_t stun_build_binding_response(const stun_msg_t *pst_req,
                                    const uint8_t *pu8_src_ip,
                                    uint16_t u16_src_port,
                                    const uint8_t *pu8_key, uint32_t u32_key_len,
                                    const char *psz_software,
                                    uint8_t *pu8_out, uint32_t u32_out_cap,
                                    uint32_t *pu32_out_len)
{
    uint32_t u32_off;
    uint32_t u32_i;
    uint8_t  au8_val[32];
    int32_t  s32_ret;
    uint8_t  au8_mac[STUN_HMAC_BYTES];

    if ((NULL == pst_req) || (NULL == pu8_src_ip) || (NULL == pu8_out) ||
        (NULL == pu32_out_len) || (NULL == pst_req->pu8_buf))
    {
        return STUN_ERR_PARAM;
    }

    if (STUN_TYPE_BINDING_REQUEST != pst_req->u16_type)
    {
        return STUN_ERR_NOT_REQUEST;
    }

    if (u32_out_cap < STUN_HEADER_BYTES)
    {
        return STUN_ERR_NO_SPACE;
    }

    memset(pu8_out, 0, u32_out_cap);

    /* ---- 20 字节头 ---- */
    put_u16(pu8_out + 0, STUN_TYPE_BINDING_SUCCESS_RESP);
    put_u16(pu8_out + 2, 0u);                    /* Length 稍后回填 */
    put_u32(pu8_out + 4, STUN_MAGIC_COOKIE);
    /* ★ Transaction ID 原样回显 —— 不回显对端会直接丢弃 */
    for (u32_i = 0; u32_i < STUN_TXID_BYTES; u32_i++)
    {
        pu8_out[8 + u32_i] = pst_req->au8_txid[u32_i];
    }

    u32_off = STUN_HEADER_BYTES;

    /* ---- 属性 ①：XOR-MAPPED-ADDRESS ----
     * 值布局：0x00 | family | port_xor(2) | ip_xor(4)
     * 异或密钥：magic(4) ‖ txid(12) */
    au8_val[0] = 0x00u;
    au8_val[1] = STUN_FAMILY_IPV4;
    put_u16(au8_val + 2,
            (uint16_t)(u16_src_port ^ (uint16_t)(STUN_MAGIC_COOKIE >> 16)));
    au8_val[4] = (uint8_t)(pu8_src_ip[0] ^ 0x21u);
    au8_val[5] = (uint8_t)(pu8_src_ip[1] ^ 0x12u);
    au8_val[6] = (uint8_t)(pu8_src_ip[2] ^ 0xA4u);
    au8_val[7] = (uint8_t)(pu8_src_ip[3] ^ 0x42u);

    s32_ret = append_attr(pu8_out, u32_out_cap, &u32_off,
                          STUN_ATTR_XOR_MAPPED_ADDRESS, au8_val, 8u);
    if (STUN_OK != s32_ret)
    {
        return s32_ret;
    }

    /* ---- 属性 ②：SOFTWARE（可选，仅为调试友好）---- */
    if (NULL != psz_software)
    {
        uint32_t u32_sw_len = (uint32_t)strlen(psz_software);
        if ((u32_sw_len > 0u) && (u32_sw_len <= 0xFFFFu))
        {
            s32_ret = append_attr(pu8_out, u32_out_cap, &u32_off,
                                  STUN_ATTR_SOFTWARE, (const uint8_t *)psz_software,
                                  (uint16_t)u32_sw_len);
            if (STUN_OK != s32_ret)
            {
                return s32_ret;
            }
        }
    }

    /* ---- 属性 ③：MESSAGE-INTEGRITY ----
     * ★★ Length 临时改成 (当前偏移 - 20 + 24)，即含 MI 自身；
     *     但 HMAC 的数据只到 MI 之前。这个不对称是规范故意的。 */
    if ((NULL != pu8_key) && (u32_key_len > 0u))
    {
        uint32_t u32_hmac_len = (u32_off - STUN_HEADER_BYTES) + STUN_MI_ATTR_BYTES;

        if (u32_hmac_len > 0xFFFFu)
        {
            return STUN_ERR_NO_SPACE;
        }
        put_u16(pu8_out + 2, (uint16_t)u32_hmac_len);

        stun_hmac_sha1(pu8_key, u32_key_len, pu8_out, u32_off, au8_mac);

        s32_ret = append_attr(pu8_out, u32_out_cap, &u32_off,
                              STUN_ATTR_MESSAGE_INTEGRITY, au8_mac, STUN_HMAC_BYTES);
        if (STUN_OK != s32_ret)
        {
            return s32_ret;
        }
    }

    /* ---- 属性 ④：FINGERPRINT ----
     * ★ 同上，Length 临时改成 (当前偏移 - 20 + 8)。
     *   ★ MI 必须在 FP 之前，反过来是非法报文。 */
    {
        uint32_t u32_fp_len = (u32_off - STUN_HEADER_BYTES) + STUN_FP_ATTR_BYTES;

        if (u32_fp_len > 0xFFFFu)
        {
            return STUN_ERR_NO_SPACE;
        }
        put_u16(pu8_out + 2, (uint16_t)u32_fp_len);

        au8_val[0] = 0x00u;    /* 占位，下面直接写 CRC 值 */
        (void)au8_val;

        {
            uint32_t u32_fp = fingerprint_value(pu8_out, u32_off);
            uint8_t  au8_fp[4];

            put_u32(au8_fp, u32_fp);
            s32_ret = append_attr(pu8_out, u32_out_cap, &u32_off,
                                  STUN_ATTR_FINGERPRINT, au8_fp, 4u);
            if (STUN_OK != s32_ret)
            {
                return s32_ret;
            }
        }
    }

    /* ---- 回填最终 Length ---- */
    if ((u32_off - STUN_HEADER_BYTES) > 0xFFFFu)
    {
        return STUN_ERR_NO_SPACE;
    }
    put_u16(pu8_out + 2, (uint16_t)(u32_off - STUN_HEADER_BYTES));

    *pu32_out_len = u32_off;
    return STUN_OK;
}