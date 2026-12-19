/**
 * @file    http_request.c
 * @brief   HTTP/1.1 请求解析（实现）
 * @author  oysh
 * @date    2026-11-01
 *
 * 设计理由（为什么对象化、为什么处理顺序不能颠倒）见 http_request.h。
 */

#include "lib/net/http/http_request.h"
#include "lib/net/http/http_url.h"

#include <stddef.h>
#include <string.h>
#include <strings.h>

/* ============================ 内部工具 ============================ */

/**
 * @brief   安全拷贝字符串（保证 '\0' 结尾，超长截断）
 * @return  实际拷贝的字节数（不含 '\0'）
 */
static uint32_t copy_trunc(char *psz_dst, uint32_t u32_cap,
                           const char *psz_src, uint32_t u32_len)
{
    uint32_t u32_n = u32_len;

    if ((NULL == psz_dst) || (NULL == psz_src) || (u32_cap < 1u))
    {
        return 0u;
    }

    if (u32_n > (u32_cap - 1u))
    {
        u32_n = u32_cap - 1u;       /* 截断，不报错 */
    }

    (void)memcpy(psz_dst, psz_src, (size_t)u32_n);
    psz_dst[u32_n] = '\0';

    return u32_n;
}

/** ASCII 大写化（就地）*/
static void to_upper(char *psz_str)
{
    while ('\0' != *psz_str)
    {
        if ((*psz_str >= 'a') && (*psz_str <= 'z'))
        {
            *psz_str = (char)(*psz_str - 'a' + 'A');
        }
        psz_str++;
    }
}

/** ASCII 小写化（就地）*/
static void to_lower(char *psz_str)
{
    while ('\0' != *psz_str)
    {
        if ((*psz_str >= 'A') && (*psz_str <= 'Z'))
        {
            *psz_str = (char)(*psz_str - 'A' + 'a');
        }
        psz_str++;
    }
}


/**
 * @brief   解析请求行：`METHOD SP PATH SP VERSION`
 * @return  0: 成功; -1: 非法
 */
static int32_t parse_request_line(const char *p_line, uint32_t u32_len,
                                  http_req_t *pst_req)
{
    const char *p_sp1;
    const char *p_sp2;
    uint32_t    u32_path_len;
    uint32_t    u32_qmark;

    p_sp1 = (const char *)memchr(p_line, ' ', u32_len);
    if (NULL == p_sp1)
    {
        return -1;
    }

    p_sp2 = (const char *)memchr(p_sp1 + 1, ' ',
                                 u32_len - (uint32_t)(p_sp1 + 1 - p_line));
    if (NULL == p_sp2)
    {
        return -1;
    }

    /* ---- METHOD ---- */
    if (0u == (uint32_t)(p_sp1 - p_line))
    {
        return -1;      /* 空方法 */
    }
    (void)copy_trunc(pst_req->sz_method, sizeof(pst_req->sz_method),
                     p_line, (uint32_t)(p_sp1 - p_line));
    to_upper(pst_req->sz_method);

    /* ---- PATH（含可能的查询串）---- */
    u32_path_len = (uint32_t)(p_sp2 - (p_sp1 + 1));

    /* ★★ 第一步：先按 '?' 切分。
     *    必须在 url_decode **之前** —— 否则 %3F 解出的 '?' 会把路径切断，
     *    而路径穿越检查与 open() 看到的会是不同的两段。*/
    u32_qmark = u32_path_len;
    {
        const char *p_q = (const char *)memchr(p_sp1 + 1, '?', u32_path_len);

        if (NULL != p_q)
        {
            u32_qmark = (uint32_t)(p_q - (p_sp1 + 1));
        }
    }

    (void)copy_trunc(pst_req->sz_path, sizeof(pst_req->sz_path),
                     p_sp1 + 1, u32_qmark);

    if (u32_qmark < u32_path_len)
    {
        (void)copy_trunc(pst_req->sz_query, sizeof(pst_req->sz_query),
                         p_sp1 + 1 + u32_qmark + 1u,
                         u32_path_len - u32_qmark - 1u);
    }
    /* else: memset 已保证 sz_query 为 "" */

    /* ---- 第二步：再解码 path ---- */
    if (0 != http_url_decode(pst_req->sz_path))
    {
        return -1;      /* 非法转义（含 %00）→ 调用方回 400 */
    }

    /* ---- VERSION ---- */
    (void)copy_trunc(pst_req->sz_version, sizeof(pst_req->sz_version),
                     p_sp2 + 1,
                     u32_len - (uint32_t)(p_sp2 + 1 - p_line));

    if (0 != strncmp(pst_req->sz_version, "HTTP/", 5u))
    {
        return -1;
    }

    return 0;
}

/**
 * @brief   解析一行请求头，写入 ast_hdr[]
 * @return  0: 成功（或该行被忽略）; -1: 非法
 */
static int32_t parse_header_line(const char *p_line, uint32_t u32_len,
                                 http_req_t *pst_req)
{
    const char *p_colon;
    const char *p_val;
    uint32_t    u32_val_len;
    http_header_t *pst_hdr;

    p_colon = (const char *)memchr(p_line, ':', u32_len);
    if (NULL == p_colon)
    {
        return -1;      /* 没有冒号的行不是合法头部 */
    }

    /* 头部过多：★ 静默丢弃（不报错）。
     * 攻击者塞 1000 个头部只会让对方自己拿不到想要的头，
     * 而不是让我们 400 —— 拒绝服务应该靠连接数上限，不靠这里。*/
    if (pst_req->u32_hdr_count >= HTTP_REQ_MAX_HEADERS)
    {
        return 0;
    }

    pst_hdr = &pst_req->ast_hdr[pst_req->u32_hdr_count];

    (void)copy_trunc(pst_hdr->sz_name, sizeof(pst_hdr->sz_name),
                     p_line, (uint32_t)(p_colon - p_line));
    to_lower(pst_hdr->sz_name);

    /* 跳过冒号后的空格/制表符（RFC 7230 允许，且现实里常见）*/
    p_val = p_colon + 1;
    while ((p_val < (p_line + u32_len)) &&
           ((' ' == *p_val) || ('\t' == *p_val)))
    {
        p_val++;
    }

    u32_val_len = (uint32_t)((p_line + u32_len) - p_val);

    /* 去掉行尾的 '\r'（若调用方把 CR 带进来了）*/
    while ((u32_val_len > 0u) &&
           ((p_val[u32_val_len - 1u] == '\r') ||
            (p_val[u32_val_len - 1u] == ' ')))
    {
        u32_val_len--;
    }

    (void)copy_trunc(pst_hdr->sz_value, sizeof(pst_hdr->sz_value),
                     p_val, u32_val_len);

    pst_req->u32_hdr_count++;

    return 0;
}

/* ============================ 对外接口 ============================ */

int32_t http_req_parse_head(const char *psz_head, uint32_t u32_len,
                            http_req_t *pst_req)
{
    const char *p_scan;
    const char *p_end;
    int32_t     b_first = 1;

    if ((NULL == psz_head) || (NULL == pst_req) || (0u == u32_len))
    {
        return -1;
    }

    /* ★ 先清零：失败时对象保持全零，调用方可以不用检查就能安全丢弃 */
    (void)memset(pst_req, 0, sizeof(*pst_req));

    p_scan = psz_head;
    p_end  = psz_head + u32_len;

    while (p_scan < p_end)
    {
        const char *p_eol;
        uint32_t    u32_line_len;

        p_eol = (const char *)memchr(p_scan, '\n', (size_t)(p_end - p_scan));
        if (NULL == p_eol)
        {
            /* 最后一行没有 '\n'：按"到 p_end 为止"处理 */
            p_eol = p_end;
        }

        u32_line_len = (uint32_t)(p_eol - p_scan);

        /* 去掉行尾 '\r'（CRLF 的正常情况）*/
        if ((u32_line_len > 0u) && (p_scan[u32_line_len - 1u] == '\r'))
        {
            u32_line_len--;
        }

        if (0u == u32_line_len)
        {
            /* 空行 = 头部结束（调用方通常不会把它传进来，防御性处理）*/
            break;
        }

        if (0 != b_first)
        {
            b_first = 0;
            if (0 != parse_request_line(p_scan, u32_line_len, pst_req))
            {
                (void)memset(pst_req, 0, sizeof(*pst_req));
                return -1;
            }
        }
        else
        {
            if (0 != parse_header_line(p_scan, u32_line_len, pst_req))
            {
                (void)memset(pst_req, 0, sizeof(*pst_req));
                return -1;
            }
        }

        p_scan = (p_eol < p_end) ? (p_eol + 1) : p_end;
    }

    /* 连请求行都没有 */
    if (0 != b_first)
    {
        return -1;
    }

    /* ---- keep-alive 判定 ----
     * HTTP/1.1 默认复用；`Connection: close` 才关。
     * HTTP/1.0 相反（默认关，除非显式 keep-alive）。*/
    {
        const char *psz_conn = http_req_header(pst_req, "connection");

        if (NULL != psz_conn)
        {
            if (0 == strcasecmp(psz_conn, "close"))
            {
                pst_req->b_keep_alive = 0;
            }
            else if (0 == strcasecmp(psz_conn, "keep-alive"))
            {
                pst_req->b_keep_alive = 1;
            }
            else
            {
                pst_req->b_keep_alive =
                    (0 == strncmp(pst_req->sz_version, "HTTP/1.1", 8u)) ? 1 : 0;
            }
        }
        else
        {
            pst_req->b_keep_alive =
                (0 == strncmp(pst_req->sz_version, "HTTP/1.1", 8u)) ? 1 : 0;
        }
    }

    return 0;
}

const char *http_req_header(const http_req_t *pst_req, const char *psz_name)
{
    char     asz_lower[HTTP_REQ_HDR_NAME_MAX];
    uint32_t u32_i;

    if ((NULL == pst_req) || (NULL == psz_name))
    {
        return NULL;
    }

    (void)copy_trunc(asz_lower, sizeof(asz_lower), psz_name,
                     (uint32_t)strlen(psz_name));
    to_lower(asz_lower);

    for (u32_i = 0u; u32_i < pst_req->u32_hdr_count; u32_i++)
    {
        if (0 == strcmp(pst_req->ast_hdr[u32_i].sz_name, asz_lower))
        {
            return pst_req->ast_hdr[u32_i].sz_value;
        }
    }

    return NULL;
}

const char *http_req_param(const http_req_t *pst_req, const char *psz_name)
{
    uint32_t u32_i;

    if ((NULL == pst_req) || (NULL == psz_name))
    {
        return NULL;
    }

    for (u32_i = 0u; u32_i < pst_req->u32_param_count; u32_i++)
    {
        if (0 == strcmp(pst_req->ast_param[u32_i].sz_name, psz_name))
        {
            return pst_req->ast_param[u32_i].sz_value;
        }
    }

    return NULL;
}

int32_t http_req_content_length(const http_req_t *pst_req, uint32_t *pu32_out)
{
    const char *psz_val;
    uint64_t    u64_acc = 0u;
    int32_t     b_digit = 0;

    if ((NULL == pst_req) || (NULL == pu32_out))
    {
        return -2;
    }

    *pu32_out = 0u;

    psz_val = http_req_header(pst_req, "content-length");
    if (NULL == psz_val)
    {
        return -1;      /* 不存在 */
    }

    /* ★ 逐字符解析，遇到非数字就报错。
     *   不用 strtoul 的原因：它会静默接受 "12abc" → 12，
     *   而少读 body 会让**下一个请求**从中间开始解析 —— 错位。*/
    while ('\0' != *psz_val)
    {
        char ch = *psz_val;

        if ((ch < '0') || (ch > '9'))
        {
            return -2;
        }

        u64_acc = (u64_acc * 10u) + (uint64_t)(ch - '0');
        if (u64_acc > 0xFFFFFFFFu)
        {
            return -2;      /* 溢出 */
        }

        b_digit = 1;
        psz_val++;
    }

    if (0 == b_digit)
    {
        return -2;          /* "Content-Length: " 空值 */
    }

    *pu32_out = (uint32_t)u64_acc;

    return 0;
}
