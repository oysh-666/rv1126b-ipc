/**
 * @file    http_response.c
 * @brief   HTTP/1.1 响应构造（实现）
 * @author  oysh
 * @date    2026-11-01
 *
 * 设计理由见 http_response.h。
 */

#include "lib/net/http/http_response.h"

#include <stddef.h>
#include <stdio.h>

const char *http_status_reason(int32_t s32_status)
{
    switch (s32_status)
    {
        case 200: return "OK";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 413: return "Payload Too Large";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 503: return "Service Unavailable";
        default:  return "Unknown";
    }
}

int32_t http_resp_build(const http_resp_t *pst_resp, char *psz_out,
                        uint32_t u32_cap, uint32_t *pu32_len)
{
    int32_t  s32_status;
    const char *psz_type;
    const char *psz_reason;
    int32_t  s32_n;

    if ((NULL == pst_resp) || (NULL == psz_out) || (NULL == pu32_len) ||
        (0u == u32_cap))
    {
        return -1;
    }

    *pu32_len = 0u;

    s32_status = (0 == pst_resp->s32_status) ? 200 : pst_resp->s32_status;
    psz_type   = (NULL != pst_resp->psz_content_type)
                     ? pst_resp->psz_content_type
                     : "application/octet-stream";
    psz_reason = http_status_reason(s32_status);

    /* ★★ 拦住"声称有正文却没有"的组合 —— 客户端会一直等到超时。
     *    反过来（长度 0 + body 非 NULL）是合法的，不拦。*/
    if ((pst_resp->u32_body_len > 0u) && (NULL == pst_resp->pu8_body))
    {
        return -1;
    }

    s32_n = snprintf(psz_out, (size_t)u32_cap,
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %u\r\n"
                     "Cache-Control: no-store\r\n"
                     "Connection: %s\r\n"
                     "\r\n",
                     (int)s32_status, psz_reason, psz_type,
                     (unsigned)pst_resp->u32_body_len,
                     (0 != pst_resp->b_keep_alive) ? "keep-alive" : "close");

    if ((s32_n <= 0) || ((uint32_t)s32_n >= u32_cap))
    {
        return -1;      /* 缓冲不足（Content-Type 过长时会走到这里）*/
    }

    *pu32_len = (uint32_t)s32_n;

    return 0;
}
