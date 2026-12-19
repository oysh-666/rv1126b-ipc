/**
 * @file    http_url.c
 * @brief   URL 百分号编解码（实现）
 * @author  oysh
 * @date    2026-11-01
 *
 * 设计说明见 http_url.h。此处只记一条最关键的历史教训。
 */

#include "lib/net/http/http_url.h"

#include <stddef.h>

/* ============================ 内部工具 ============================ */

/**
 * @brief   单个十六进制字符转数值
 * @return  0..15 = 合法；-1 = 不是十六进制字符（★ 含 '\0'）
 *
 * ★★ 为什么不能用 `strchr("0123456789abcdefABCDEF", c)` 做判断：
 *
 *    `strchr(s, '\0')` 返回的是**指向终止符的指针**，不是 NULL。
 *    于是 `%` 后面跟 '\0'（URL 以 "%" 结尾）或单字符（"%A" 结尾）时，
 *    "是不是十六进制字符"的判断**会通过**，代码接着去读 `p_src[2]`，
 *    越过字符串边界。
 *
 *    实测（AddressSanitizer）：
 *      ==ERROR: AddressSanitizer: stack-buffer-overflow
 *      READ of size 1 at ... in url_decode
 *
 *    这是可以从外部发一个 `GET /api/%` 就触发的路径 —— 不需要认证。
 *
 *    改用返回 -1 的查表函数后：'\0' 天然落在非法分支，
 *    且调用方用 `s32_hi < 0` 短路，绝不会读到 `p_src[2]`。
 */
static int32_t hex_val(char ch)
{
    if ((ch >= '0') && (ch <= '9')) { return (int32_t)(ch - '0'); }
    if ((ch >= 'a') && (ch <= 'f')) { return (int32_t)(ch - 'a') + 10; }
    if ((ch >= 'A') && (ch <= 'F')) { return (int32_t)(ch - 'A') + 10; }

    return -1;
}

/** 是否需要百分号编码（返回 1 = 需要） */
static int32_t need_encode(unsigned char u8_ch)
{
    if (((u8_ch >= 'A') && (u8_ch <= 'Z')) ||
        ((u8_ch >= 'a') && (u8_ch <= 'z')) ||
        ((u8_ch >= '0') && (u8_ch <= '9')))
    {
        return 0;
    }

    switch (u8_ch)
    {
        case '-': case '.': case '_': case '~': case '/':
            return 0;
        default:
            return 1;
    }
}

/* ============================ 对外接口 ============================ */

int32_t http_url_decode(char *psz_str)
{
    char *p_src;
    char *p_dst;

    if (NULL == psz_str)
    {
        return -1;
    }

    p_src = psz_str;
    p_dst = psz_str;

    while ('\0' != *p_src)
    {
        if ('%' == *p_src)
        {
            int32_t s32_hi = hex_val(p_src[1]);

            /* ★ 必须先判断 s32_hi：< 0 时（含 p_src[1] == '\0'）
             *   立刻返回，绝不会读 p_src[2] —— 这就是不越界的关键。*/
            if (s32_hi >= 0)
            {
                int32_t s32_lo = hex_val(p_src[2]);

                if (s32_lo >= 0)
                {
                    char ch_dec = (char)(uint8_t)((s32_hi << 4) | s32_lo);

                    /* ★★ 拒绝 %00：解出 NUL 会让 C 字符串在这里截断，
                     *   于是“检查用的路径”与“open() 打开的路径”不一致 ——
                     *   典型 null-byte injection（`/a%00.txt` 检查看得到
                     *   ".txt"，实际只打开 "/a"）。
                     *   本项目的路径不会含 NUL，拒绝是最安全的默认。*/
                    if ('\0' == ch_dec)
                    {
                        return -1;
                    }

                    *p_dst = ch_dec;
                    p_dst++;
                    p_src += 3;
                    continue;
                }
            }

            return -1;      /* 非法转义 */
        }

        *p_dst = *p_src;
        p_dst++;
        p_src++;
    }

    *p_dst = '\0';

    return 0;
}

int32_t http_url_encode(const char *psz_src, char *psz_dst, uint32_t u32_cap)
{
    static const char asz_hex[] = "0123456789ABCDEF";

    uint32_t u32_used = 0u;

    if ((NULL == psz_src) || (NULL == psz_dst) || (u32_cap < 1u))
    {
        return -1;
    }

    while ('\0' != *psz_src)
    {
        unsigned char u8_ch = (unsigned char)*psz_src;

        if (0 != need_encode(u8_ch))
        {
            /* %XX 需要 3 字节 + 1 字节 '\0' */
            if ((u32_used + 4u) > u32_cap)
            {
                psz_dst[u32_used] = '\0';       /* 保持是合法字符串 */
                return -1;
            }

            psz_dst[u32_used++] = '%';
            psz_dst[u32_used++] = asz_hex[(u8_ch >> 4) & 0x0Fu];
            psz_dst[u32_used++] = asz_hex[u8_ch & 0x0Fu];
        }
        else
        {
            if ((u32_used + 2u) > u32_cap)
            {
                psz_dst[u32_used] = '\0';
                return -1;
            }

            psz_dst[u32_used++] = (char)u8_ch;
        }

        psz_src++;
    }

    psz_dst[u32_used] = '\0';

    return 0;
}
