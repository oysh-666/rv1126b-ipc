/**
 * @file    wrtc_sdp.c
 * @brief   SDP 文本查询（实现）
 * @author  oysh
 * @date    2026-11-01
 *
 * 为什么单独成文件、以及"多条同名编码取哪条"的规则见 wrtc_sdp.h。
 */

#include "lib/net/wrtc/wrtc_sdp.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

int32_t wrtc_sdp_find_media(const char *psz_sdp, const char *psz_media,
                            const char *psz_encoding, uint32_t *pu32_index,
                            uint32_t *pu32_pt)
{
    const char *p_scan;
    uint32_t    u32_mline      = 0u;
    uint32_t    u32_want_index = 0u;   /**< 目标 m-line 下标（先存本地）*/
    int32_t     b_in_want      = 0;
    int32_t     b_found        = 0;

    if ((NULL == psz_sdp) || (NULL == psz_media) || (NULL == psz_encoding) ||
        (NULL == pu32_index) || (NULL == pu32_pt) ||
        ('\0' == *psz_media) || ('\0' == *psz_encoding))
    {
        return -2;
    }

    p_scan = psz_sdp;

    while ('\0' != *p_scan)
    {
        const char *p_eol = strstr(p_scan, "\n");
        size_t      st_len;

        if (NULL == p_eol)
        {
            p_eol = p_scan + strlen(p_scan);
        }
        st_len = (size_t)(p_eol - p_scan);

        /* ★ 去掉行尾的 '\r'：真实 offer 是 CRLF，而我们的比较用固定
         *   长度，'\r' 留在末尾会让最后一个字段永远比不中。*/
        if ((st_len > 0u) && ('\r' == p_scan[st_len - 1u]))
        {
            st_len--;
        }

        if ((st_len >= 2u) && ('m' == p_scan[0]) && ('=' == p_scan[1]))
        {
            /* 进入新的 m-line：上一个目标段已经找到就直接收工 */
            if ((0 != b_in_want) && (0 != b_found))
            {
                break;
            }

            b_in_want = 0;
            b_found   = 0;

            /* "m=video 9 UDP/TLS/RTP/SAVPF 96 97 ..." */
            {
                const char *p_sp = (const char *)memchr(p_scan, ' ', st_len);

                if (NULL != p_sp)
                {
                    size_t st_mlen = (size_t)(p_sp - (p_scan + 2u));

                    if ((strlen(psz_media) == st_mlen) &&
                        (0 == strncmp(p_scan + 2u, psz_media, st_mlen)))
                    {
                        b_in_want      = 1;
                        u32_want_index = u32_mline;
                    }
                }
            }

            u32_mline++;
        }
        else if ((0 != b_in_want) && (0 == b_found) &&
                 (st_len >= 10u) && (0 == strncmp(p_scan, "a=rtpmap:", 9u)))
        {
            /* "a=rtpmap:103 H264/90000" */
            const char *p       = p_scan + 9u;
            uint32_t    u32_pt  = (uint32_t)strtoul(p, (char **)&p, 10);
            const char *p_enc   = NULL;
            size_t      st_enc  = 0u;

            while ((p < p_eol) && ((' ' == *p) || ('\t' == *p)))
            {
                p++;
            }

            {
                const char *p_slash = (const char *)memchr(p, '/',
                                                           (size_t)(p_eol - p));

                if (NULL != p_slash)
                {
                    p_enc  = p;
                    st_enc = (size_t)(p_slash - p);
                }
            }

            if ((NULL != p_enc) && (st_enc == strlen(psz_encoding)) &&
                (0 == strncasecmp(p_enc, psz_encoding, st_enc)))
            {
                /* ★★ 取**第一条**就够了（b_found 置位后本段不再匹配）：
                 *    SDP 里 payload type 的排列顺序就是发起方的偏好顺序
                 *    （RFC 3264）。取最后一条会选中对方**最不优先**的编码。
                 *    ⚠️ 原实现没有 `0 == b_found` 这个条件 ⇒ 最后一个匹配
                 *       生效。真实 Chrome offer 有 10 条 H264，于是它返回
                 *       121（最后一条）而不是 103（第一条）。详见单测。*/
                *pu32_pt = u32_pt;
                b_found  = 1;
            }
        }

        p_scan = ('\0' != *p_eol) ? (p_eol + 1) : p_eol;
    }

    if ((0 != b_in_want) && (0 != b_found))
    {
        /* ★ 两个出参**只在成功时**一起写。
         *   否则失败时 index 已经被写了、pt 还是旧值，
         *   调用方一旦先读 index 再判返回值就会用到“半有效”的脏数据。
         *   现在契约简单到可以背下来：
         *       返回 0  → 两个出参都有效
         *       返回非 0 → 两个出参都没动过
         */
        *pu32_index = u32_want_index;

        return 0;
    }

    return -1;
}

/* ============================ IPv6 候选过滤 ============================ */

/**
 * @brief   判断一条 `a=candidate:` 行的传输地址是不是 IPv6
 *
 * @param   p_line  行首（指向 `a=`，可含尾部 CR/LF）
 * @param   sz_len  该行长度（不含 CR/LF 更好，含也能处理）
 *
 * @return  1 = 是 IPv6 候选（应删除）；0 = 不是（IPv4 或其他行）
 *
 * @par candidate 行格式（RFC 5245 §15.1）
 * @code
 *   a=candidate:<foundation> <component> <transport> <priority>
 *                <connection-address> <port> typ <type> [raddr ...] [rport ...]
 *                 ↑ 第 5 个字段，就是这个候选的地址
 * @endcode
 *
 * @par 判断依据
 * IPv6 地址**必然含冒号**，IPv4 地址（点分十进制）不含，
 * mDNS 名（`xxx.local`）也不含。所以"第 5 字段里有没有 ':'"
 * 就足以区分 —— 不需要 inet_pton，也不需要处理 `[]` 包裹。
 *
 * @note  ⚠️ 不能用"整行含冒号"判断：`a=candidate:1 1 UDP ...` 里
 *          foundation 后面那个冒号人人都有，会把 IPv4 候选全删光。
 *          必须**先跳过 4 个字段**再看。
 */
static int32_t sdp_line_is_ipv6_candidate(const char *p_line, size_t sz_len)
{
    const char *p     = p_line;
    const char *p_end = p_line + sz_len;
    uint32_t    u32_field;

    /* `a=candidate:` 前缀，10 字节 */
    if (sz_len < 10u)
    {
        return 0;
    }
    if (0 != strncmp(p_line, "a=candidate:", 12u > sz_len ? sz_len : 12u))
    {
        return 0;
    }

    p = p_line + 12;                /* 跳过 "a=candidate:" */

    /* ★★ 要跳 **4** 个字段才到地址，不是 3：
     *      `a=candidate:` 后面紧跟的是 **foundation**，然后才是
     *      component-id / transport / priority / connection-address。
     *    ⚠️ 这里我第一次写成 3，于是停在 **priority** 上 ——
     *       它是纯数字、永远不含冒号 ⇒ 一个 IPv6 都删不掉，
     *       而单测里"IPv6 应被删"那 4 项全部报红。 */
    for (u32_field = 0u; u32_field < 4u; u32_field++)
    {
        while ((p < p_end) && (' ' != *p))
        {
            p++;
        }
        if (p >= p_end)
        {
            return 0;               /* 字段不足 ⇒ 不是标准候选行，别动它 */
        }
        p++;                        /* 跳过分隔空格 */
    }

    /* 现在 p 指向 connection-address */
    while ((p < p_end) && (' ' != *p) && ('\r' != *p) && ('\n' != *p))
    {
        if (':' == *p)
        {
            return 1;               /* 含冒号 ⇒ IPv6 */
        }
        p++;
    }

    return 0;
}

int32_t wrtc_sdp_strip_ipv6_candidates(const char *psz_in, char *psz_out,
                                       uint32_t u32_cap)
{
    const char *p_in;
    char       *p_out;
    uint32_t    u32_used = 0u;

    if ((NULL == psz_in) || (NULL == psz_out) || (0u == u32_cap))
    {
        return -1;
    }

    p_in  = psz_in;
    p_out = psz_out;

    while ('\0' != *p_in)
    {
        const char *p_eol = strchr(p_in, '\n');
        size_t      sz_len;

        if (NULL != p_eol)
        {
            sz_len = (size_t)(p_eol - p_in) + 1u;   /* 含 '\n' */
        }
        else
        {
            sz_len = strlen(p_in);
        }

        if (0 == sdp_line_is_ipv6_candidate(p_in, sz_len))
        {
            /* ★ 保留整行，**逐字节原样拷贝**（含 CRLF）。
             *   SDP 的换行必须是 CRLF，重排/裁剪会把对端解析器搞坏。*/
            if ((u32_used + (uint32_t)sz_len) >= u32_cap)
            {
                return -1;          /* 放不下（理论上不会：删行只变短）*/
            }
            (void)memcpy(p_out + u32_used, p_in, sz_len);
            u32_used += (uint32_t)sz_len;
        }

        p_in = (NULL != p_eol) ? (p_eol + 1) : (p_in + sz_len);
    }

    p_out[u32_used] = '\0';

    return (int32_t)u32_used;
}


/* ================================================================
 * extmap id 解析（RFC 8285 / WebRTC SDP 规则）
 * ================================================================ */

/**
 * @brief   从 offer 的指定 m-line 段里读出某个 URI 对应的 extmap id
 *
 * @par 为什么必须做这件事（Firefox 实测）
 * @code
 *   Firefox offer:  a=extmap:7 http://www.ietf.org/id/draft-holmer-rmcat-...
 *   我们写死的 :  a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-...
 *   → Firefox: "Answer changed id for extmap attribute at level 1 (...)
 *               from 7 to 3."  然后**整个会话中止**
 * @endcode
 * RFC 8285 规定 answer 必须沿用 offer 的 id。Chrome 宽容（按 answer 的来），
 * 所以写死 3 时在 Chrome 上一切正常 —— 换 Firefox 才暴露。
 *
 * @par 解析规则
 *   · 只扫 `u32_mline` 指定的那一段（`m=` 到下一个 `m=` 或文件尾）
 *   · 支持两种写法：
 *       `a=extmap:3 <uri>`
 *       `a=extmap:3/sendonly <uri>`     ← 带方向
 *   · URI 精确匹配（大小写敏感，RFC 规定 URI 区分大小写）
 */
int32_t wrtc_sdp_find_extmap_id(const char *psz_sdp, uint32_t u32_mline,
                                const char *psz_uri, uint32_t *pu32_id)
{
    const char *p_scan;
    uint32_t    u32_cur_mline = 0u;
    int32_t     b_in_want     = 0;
    size_t      st_uri_len;

    if ((NULL == psz_sdp) || (NULL == psz_uri) || (NULL == pu32_id) ||
        ('\0' == *psz_uri))
    {
        return -1;
    }

    st_uri_len = strlen(psz_uri);
    p_scan     = psz_sdp;

    while ('\0' != *p_scan)
    {
        const char *p_eol = strstr(p_scan, "\n");
        size_t      st_len;

        if (NULL == p_eol)
        {
            p_eol = p_scan + strlen(p_scan);
        }
        st_len = (size_t)(p_eol - p_scan);

        /* ★ 去掉行尾 '\r' —— 真实 SDP 是 CRLF */
        if ((st_len > 0u) && ('\r' == p_scan[st_len - 1u]))
        {
            st_len--;
        }

        /* ---- m= 行：切换段 ---- */
        if ((st_len >= 2u) && ('m' == p_scan[0]) && ('=' == p_scan[1]))
        {
            if ((0 != b_in_want) && (u32_cur_mline == u32_mline))
            {
                /* 目标段已结束且没找到 ⇒ 不用再扫了 */
                break;
            }
            b_in_want = (u32_cur_mline == u32_mline) ? 1 : 0;
            u32_cur_mline++;
        }
        /* ---- a=extmap: 行：在目标段内才解析 ---- */
        else if ((0 != b_in_want) && (st_len > 9u) &&
                 (0 == strncmp(p_scan, "a=extmap:", 9u)))
        {
            const char *p_num  = p_scan + 9u;
            const char *p_end  = p_scan + st_len;
            uint32_t    u32_id = 0u;
            int32_t     b_ok   = 0;

            /* 读十进制 id（1~255） */
            while ((p_num < p_end) && (*p_num >= '0') && (*p_num <= '9'))
            {
                u32_id = (u32_id * 10u) + (uint32_t)(*p_num - '0');
                p_num++;
                b_ok = 1;
            }

            /* 可选方向：`/sendonly` 等 —— 跳过到空格 */
            while ((p_num < p_end) && (' ' != *p_num))
            {
                p_num++;
            }
            /* 跳过空白 */
            while ((p_num < p_end) && (' ' == *p_num))
            {
                p_num++;
            }

            if (0 == b_ok)
            {
                /* 没有数字 ⇒ 行格式不对，跳过 */
            }
            else if (((size_t)(p_end - p_num) == st_uri_len) &&
                     (0 == strncmp(p_num, psz_uri, st_uri_len)))
            {
                *pu32_id = u32_id;
                return 0;
            }
            else
            {
                /* URI 不匹配，继续扫下一条 */
            }
        }
        else
        {
            /* 其他行，忽略 */
        }

        p_scan = (NULL != p_eol) ? (p_eol + 1) : p_scan + st_len;
    }

    return -1;
}
