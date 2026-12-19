/**
 * @file    ota_md5.c
 * @brief   MD5（RFC 1321）实现
 * @author  oysh
 * @date    2026-09-23
 *
 * 算法本身是公开标准（RFC 1321），此处不逐行解释 ——
 * 只在"与参考实现的差异处"和"容易写错的地方"加注释。
 */

#include "lib/ota/ota_md5.h"

#include <stdio.h>
#include <string.h>

/*==================================================================
 * 常量与轮函数
 *==================================================================*/

/* 每轮左移位数表（RFC 1321 规定）*/
static const uint8_t gau8_md5_shift[64] =
{
     7, 12, 17, 22,  7, 12, 17, 22,  7, 12, 17, 22,  7, 12, 17, 22,
     5,  9, 14, 20,  5,  9, 14, 20,  5,  9, 14, 20,  5,  9, 14, 20,
     4, 11, 16, 23,  4, 11, 16, 23,  4, 11, 16, 23,  4, 11, 16, 23,
     6, 10, 15, 21,  6, 10, 15, 21,  6, 10, 15, 21,  6, 10, 15, 21,
};

/* 正弦表：floor(abs(sin(i+1)) * 2^32)，i = 0..63 */
static const uint32_t gau32_md5_k[64] =
{
    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
    0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
    0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
    0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
    0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
    0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
    0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
    0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
    0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
    0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
    0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
    0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
    0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
    0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
    0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
    0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u,
};

#define MD5_ROTL(x, n) (((x) << (n)) | ((x) >> (32u - (n))))

/**
 * @brief   处理一个 64 字节分组，更新中间状态
 * @note    消息字按【小端】读取（RFC 1321 §3.4），
 *          这是最容易写成大端的地方。
 */
static void md5_transform(uint32_t au32_state[4], const uint8_t au8_block[64])
{
    uint32_t au32_w[16];
    uint32_t u32_a = au32_state[0];
    uint32_t u32_b = au32_state[1];
    uint32_t u32_c = au32_state[2];
    uint32_t u32_d = au32_state[3];
    uint32_t u32_f;
    uint32_t u32_g;
    uint32_t u32_tmp;
    uint32_t u32_i;

    /* 取 16 个 32 位字（小端）*/
    for (u32_i = 0u; u32_i < 16u; u32_i++)
    {
        au32_w[u32_i] = (uint32_t)au8_block[u32_i * 4u] |
                        ((uint32_t)au8_block[u32_i * 4u + 1u] << 8) |
                        ((uint32_t)au8_block[u32_i * 4u + 2u] << 16) |
                        ((uint32_t)au8_block[u32_i * 4u + 3u] << 24);
    }

    for (u32_i = 0u; u32_i < 64u; u32_i++)
    {
        if (u32_i < 16u)
        {
            u32_f = (u32_b & u32_c) | (~u32_b & u32_d);
            u32_g = u32_i;
        }
        else if (u32_i < 32u)
        {
            u32_f = (u32_d & u32_b) | (~u32_d & u32_c);
            u32_g = (5u * u32_i + 1u) & 15u;
        }
        else if (u32_i < 48u)
        {
            u32_f = u32_b ^ u32_c ^ u32_d;
            u32_g = (3u * u32_i + 5u) & 15u;
        }
        else
        {
            u32_f = u32_c ^ (u32_b | ~u32_d);
            u32_g = (7u * u32_i) & 15u;
        }

        u32_tmp = u32_d;
        u32_d   = u32_c;
        u32_c   = u32_b;

        /* ★ 这里必须全部用 uint32_t 运算：md5 的加法是"模 2^32"，
         *   若混入 int 提升会在某些编译器上产生有符号溢出（UB）。*/
        u32_b = u32_b + MD5_ROTL(u32_a + u32_f + gau32_md5_k[u32_i] +
                                 au32_w[u32_g],
                                 gau8_md5_shift[u32_i]);
        u32_a = u32_tmp;
    }

    au32_state[0] += u32_a;
    au32_state[1] += u32_b;
    au32_state[2] += u32_c;
    au32_state[3] += u32_d;

    return;
}

/*==================================================================
 * 流式接口
 *==================================================================*/

void ota_md5_init(ota_md5_ctx_t *pst_ctx)
{
    if (NULL == pst_ctx)
    {
        return;
    }

    /* RFC 1321 §3.3 规定的初值（就是那些常数的字面意义）*/
    pst_ctx->au32_state[0] = 0x67452301u;
    pst_ctx->au32_state[1] = 0xefcdab89u;
    pst_ctx->au32_state[2] = 0x98badcfeu;
    pst_ctx->au32_state[3] = 0x10325476u;
    pst_ctx->u64_bit_count = 0u;

    return;
}

void ota_md5_update(ota_md5_ctx_t *pst_ctx, const uint8_t *pu8_data,
                    size_t st_len)
{
    size_t st_fill;     /* 缓冲里已有的字节数 */
    size_t st_need;     /* 填满当前分组还差多少字节 */
    size_t st_src;      /* 输入中已被消费的字节数 */
    size_t st_tail;     /* 剩余的不足一个分组的字节数 */

    if ((NULL == pst_ctx) || ((NULL == pu8_data) && (0u != st_len)))
    {
        return;
    }

    /* 缓冲里已有的字节数由 bit_count 推出，不必额外存一个字段
     * （少一个字段 = 少一处可能忘记同步的状态）*/
    st_fill = (size_t)((pst_ctx->u64_bit_count >> 3u) & 0x3fu);
    pst_ctx->u64_bit_count += (uint64_t)st_len << 3u;

    st_src = 0u;

    /* ---- 步骤 1：先补齐缓冲里的半成品分组 ----
     * ★★ 这段必须和步骤 3 分开写。我第一版把"缓冲写入位置"和
     *    "输入已消费位置"用同一个变量表示，结果 buff 为空
     *    （st_fill=0）且输入不足一组时，写出了 au8_buffer[64]
     *    —— 越界 20 字节。两个位置在"补齐"与"不补齐"两条路径上
     *    取值不同，必须用不同变量，靠命名区分。*/
    if (0u != st_fill)
    {
        st_need = 64u - st_fill;

        if (st_len < st_need)
        {
            /* 连一个分组都填不满：全存进缓冲就直接返回，
             * 不做 transform（攒够一组再算）*/
            (void)memcpy(&pst_ctx->au8_buffer[st_fill], pu8_data, st_len);
            return;
        }

        (void)memcpy(&pst_ctx->au8_buffer[st_fill], pu8_data, st_need);
        md5_transform(pst_ctx->au32_state, pst_ctx->au8_buffer);
        st_src = st_need;
    }

    /* ---- 步骤 2：整分组就地处理 ----
     * 直接用调用方的指针，不经内部缓冲（少一次 64 字节拷贝）*/
    while ((st_len - st_src) >= 64u)
    {
        md5_transform(pst_ctx->au32_state, &pu8_data[st_src]);
        st_src += 64u;
    }

    /* ---- 步骤 3：尾部不足一组，存入缓冲 ----
     * ★ 走到这里缓冲必定是空的（要么本来空，要么步骤 1 已 transform），
     *   所以固定从 au8_buffer[0] 开始写，不需要 st_fill。*/
    st_tail = st_len - st_src;
    if (0u != st_tail)
    {
        (void)memcpy(pst_ctx->au8_buffer, &pu8_data[st_src], st_tail);
    }

    return;
}

void ota_md5_final(ota_md5_ctx_t *pst_ctx, uint8_t au8_digest[16])
{
    uint8_t  au8_bits[8];
    size_t   st_idx;
    size_t   st_pad_len;
    uint64_t u64_bit_count;
    uint32_t u32_i;

    if ((NULL == pst_ctx) || (NULL == au8_digest))
    {
        return;
    }

    u64_bit_count = pst_ctx->u64_bit_count;

    /* 长度按【小端】附加（RFC 1321 §3.2）*/
    for (u32_i = 0u; u32_i < 8u; u32_i++)
    {
        au8_bits[u32_i] = (uint8_t)(u64_bit_count >> (u32_i * 8u));
    }

    /* 填充：0x80 后跟若干 0，使得"填充后长度 ≡ 56 (mod 64)"，
     * 再附加 8 字节长度 → 整体是 64 的整数倍 */
    st_idx = (size_t)((u64_bit_count >> 3u) & 0x3fu);
    st_pad_len = (st_idx < 56u) ? (56u - st_idx) : (120u - st_idx);

    {
        /* 填充字节：首字节 0x80，其余 0 */
        static const uint8_t au8_pad[64] = { 0x80u };

        ota_md5_update(pst_ctx, au8_pad, st_pad_len);
    }
    ota_md5_update(pst_ctx, au8_bits, 8u);

    /* 输出摘要：小端排列 */
    for (u32_i = 0u; u32_i < 4u; u32_i++)
    {
        au8_digest[u32_i * 4u]      = (uint8_t)(pst_ctx->au32_state[u32_i]);
        au8_digest[u32_i * 4u + 1u] = (uint8_t)(pst_ctx->au32_state[u32_i] >> 8);
        au8_digest[u32_i * 4u + 2u] = (uint8_t)(pst_ctx->au32_state[u32_i] >> 16);
        au8_digest[u32_i * 4u + 3u] = (uint8_t)(pst_ctx->au32_state[u32_i] >> 24);
    }

    return;
}

void ota_md5_buffer(const uint8_t *pu8_data, size_t st_len,
                    uint8_t au8_digest[16])
{
    ota_md5_ctx_t st_ctx;

    ota_md5_init(&st_ctx);
    ota_md5_update(&st_ctx, pu8_data, st_len);
    ota_md5_final(&st_ctx, au8_digest);

    return;
}

/*==================================================================
 * 文件接口
 *==================================================================*/

/**
 * @brief   流式算文件的某个区间的 MD5
 * @return  0 成功；-1 失败
 */
static int32_t md5_file_range_internal(const char *str_path,
                                       uint64_t    u64_offset,
                                       uint64_t    u64_len,
                                       uint8_t     au8_digest[16])
{
    /* ★ 用 stdio 而非 read：stdio 自带缓冲，
     *   4KB 的 read 会产生大量 syscall（400MB 文件 = 10 万次）。
     *   用 256KB 的 fread 缓冲把 syscall 降到千级。*/
    uint8_t    au8_buf[256u * 1024u];
    FILE      *pst_file;
    ota_md5_ctx_t st_ctx;
    uint64_t   u64_left;

    if ((NULL == str_path) || (NULL == au8_digest))
    {
        return -1;
    }

    pst_file = fopen(str_path, "rb");
    if (NULL == pst_file)
    {
        return -1;
    }

    if (0u != u64_offset)
    {
        /* 大文件必须用 fseeko（off_t 64 位），fseek 的 long 在 32 位
         * 工具链上只有 4G 上限，且 -D_FILE_OFFSET_BITS=64 时行为依赖库实现 */
        if (0 != fseeko(pst_file, (off_t)u64_offset, SEEK_SET))
        {
            (void)fclose(pst_file);
            return -1;
        }
    }

    ota_md5_init(&st_ctx);

    u64_left = u64_len;
    while (u64_left > 0u)
    {
        size_t st_want = (u64_left < sizeof(au8_buf))
                       ? (size_t)u64_left : sizeof(au8_buf);
        size_t st_got  = fread(au8_buf, 1u, st_want, pst_file);

        if (0u == st_got)
        {
            /* 短读：文件比声明的区间小 → 报错而不是静默算半个
             * ★ 静默算半个会产生"MD5 不匹配"的错误结论，
             *   让人去查镜像而实际是文件被截断。*/
            (void)fclose(pst_file);
            return -1;
        }

        ota_md5_update(&st_ctx, au8_buf, st_got);
        u64_left -= st_got;
    }

    (void)fclose(pst_file);
    ota_md5_final(&st_ctx, au8_digest);

    return 0;
}

int32_t ota_md5_file(const char *str_path, uint8_t au8_digest[16])
{
    FILE   *pst_file;
    off_t   s64_size;

    if ((NULL == str_path) || (NULL == au8_digest))
    {
        return -1;
    }

    /* 先取长度，再复用区间实现 */
    pst_file = fopen(str_path, "rb");
    if (NULL == pst_file)
    {
        return -1;
    }
    if (0 != fseeko(pst_file, 0, SEEK_END))
    {
        (void)fclose(pst_file);
        return -1;
    }
    s64_size = ftello(pst_file);
    (void)fclose(pst_file);

    if (s64_size < 0)
    {
        return -1;
    }

    return md5_file_range_internal(str_path, 0u, (uint64_t)s64_size,
                                   au8_digest);
}

int32_t ota_md5_file_range(const char *str_path, uint64_t u64_offset,
                           uint64_t u64_len, uint8_t au8_digest[16])
{
    return md5_file_range_internal(str_path, u64_offset, u64_len, au8_digest);
}

/*==================================================================
 * hex 转换
 *==================================================================*/

void ota_md5_to_hex(const uint8_t au8_digest[16], char str_hex[33])
{
    static const char ac_hex[] = "0123456789abcdef";
    uint32_t u32_i;

    if ((NULL == au8_digest) || (NULL == str_hex))
    {
        return;
    }

    for (u32_i = 0u; u32_i < 16u; u32_i++)
    {
        str_hex[u32_i * 2u]      = ac_hex[au8_digest[u32_i] >> 4u];
        str_hex[u32_i * 2u + 1u] = ac_hex[au8_digest[u32_i] & 0x0fu];
    }
    str_hex[32] = '\0';

    return;
}

int32_t ota_md5_from_hex(const char *str_hex, uint8_t au8_digest[16])
{
    uint32_t u32_i;

    if ((NULL == str_hex) || (NULL == au8_digest))
    {
        return -1;
    }

    for (u32_i = 0u; u32_i < 16u; u32_i++)
    {
        uint8_t u8_hi;
        uint8_t u8_lo;
        char    c_hi = str_hex[u32_i * 2u];
        char    c_lo = str_hex[u32_i * 2u + 1u];

        if (('\0' == c_hi) || ('\0' == c_lo))
        {
            return -1;
        }

        if ((c_hi >= '0') && (c_hi <= '9'))      { u8_hi = (uint8_t)(c_hi - '0'); }
        else if ((c_hi >= 'a') && (c_hi <= 'f'))  { u8_hi = (uint8_t)(c_hi - 'a' + 10); }
        else if ((c_hi >= 'A') && (c_hi <= 'F'))  { u8_hi = (uint8_t)(c_hi - 'A' + 10); }
        else                                      { return -1; }

        if ((c_lo >= '0') && (c_lo <= '9'))      { u8_lo = (uint8_t)(c_lo - '0'); }
        else if ((c_lo >= 'a') && (c_lo <= 'f'))  { u8_lo = (uint8_t)(c_lo - 'a' + 10); }
        else if ((c_lo >= 'A') && (c_lo <= 'F'))  { u8_lo = (uint8_t)(c_lo - 'A' + 10); }
        else                                      { return -1; }

        au8_digest[u32_i] = (uint8_t)((u8_hi << 4u) | u8_lo);
    }

    /* ★ 检查第 33 个字符必须是 '\0'：否则 "abc...(32位)...xyz" 这种
     *   超长串会被当合法值接受（如果调用方用的是 strncmp 就会出错）*/
    if ('\0' != str_hex[32])
    {
        return -1;
    }

    return 0;
}
