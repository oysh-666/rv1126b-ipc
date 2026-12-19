/**
 * @file    http_static.c
 * @brief   静态文件服务（实现）
 * @author  oysh
 * @date    2026-11-01
 *
 * 设计理由（为什么把路径检查做成纯函数、为什么 st_size 是唯一真相）
 * 见 http_static.h。
 */

#define _GNU_SOURCE

#include "lib/net/http/http_static.h"

#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* ============================ 路径检查 ============================ */

int32_t http_static_resolve_path(const char *psz_root, const char *psz_rel,
                                 char *psz_out, uint32_t u32_cap)
{
    size_t   st_root;
    size_t   st_rel;
    uint32_t u32_i;

    if ((NULL == psz_root) || (NULL == psz_rel) || (NULL == psz_out) ||
        (u32_cap < 2u) || ('\0' == *psz_root))
    {
        return -1;
    }

    /* 请求路径必须以 '/' 开头（HTTP 语法保证，防御性检查）*/
    if ('/' != psz_rel[0])
    {
        return -1;
    }

    /* ★★ 路径穿越：查**任何位置**的 ".."，不是只查开头。
     *    只查开头的话 `/a/../../etc/passwd` 能过。
     *
     *    ⚠️ 这里查的是**已解码**的路径。调用方必须先解码再调本函数，
     *       否则 `%2e%2e` 会绕过。*/
    if (NULL != strstr(psz_rel, ".."))
    {
        return -2;
    }

    /* ★ 双斜杠：不同文件系统语义可能不同（`//a` 在 POSIX 里是
     *   implementation-defined）。直接拒绝，避免歧义。*/
    for (u32_i = 0u; psz_rel[u32_i] != '\0'; u32_i++)
    {
        if (('/' == psz_rel[u32_i]) && ('/' == psz_rel[u32_i + 1u]))
        {
            return -2;
        }
    }

    /* ★ 以 '/' 结尾 = 目录请求。
     *   这里**不**自动补 index.html —— "要不要补"是服务策略，
     *   不是安全问题。返回 -3 让调用方决定。*/
    st_rel = strlen(psz_rel);
    if ((st_rel > 1u) && ('/' == psz_rel[st_rel - 1u]))
    {
        return -3;
    }

    /* ---- 拼接 ---- */
    st_root = strlen(psz_root);

    /* 根目录末尾的 '/' 要去掉，避免 `//index.html` */
    while ((st_root > 1u) && ('/' == psz_root[st_root - 1u]))
    {
        st_root--;
    }

    if ((st_root + st_rel + 1u) > (size_t)u32_cap)
    {
        return -1;      /* 缓冲不足 */
    }

    (void)memcpy(psz_out, psz_root, st_root);
    (void)memcpy(psz_out + st_root, psz_rel, st_rel + 1u);

    return 0;
}

/* ============================ MIME ============================ */

const char *http_static_mime(const char *psz_path)
{
    const char *psz_dot;

    if (NULL == psz_path)
    {
        return "application/octet-stream";
    }

    psz_dot = strrchr(psz_path, '.');
    if (NULL == psz_dot)
    {
        return "application/octet-stream";
    }

    if (0 == strcasecmp(psz_dot, ".html")) { return "text/html; charset=utf-8"; }
    if (0 == strcasecmp(psz_dot, ".htm"))  { return "text/html; charset=utf-8"; }
    if (0 == strcasecmp(psz_dot, ".js"))   { return "application/javascript"; }
    if (0 == strcasecmp(psz_dot, ".css"))  { return "text/css"; }
    if (0 == strcasecmp(psz_dot, ".json")) { return "application/json"; }
    if (0 == strcasecmp(psz_dot, ".txt"))  { return "text/plain; charset=utf-8"; }
    if (0 == strcasecmp(psz_dot, ".png"))  { return "image/png"; }
    if (0 == strcasecmp(psz_dot, ".jpg"))  { return "image/jpeg"; }
    if (0 == strcasecmp(psz_dot, ".jpeg")) { return "image/jpeg"; }
    if (0 == strcasecmp(psz_dot, ".ico"))  { return "image/x-icon"; }
    if (0 == strcasecmp(psz_dot, ".svg"))  { return "image/svg+xml"; }
    if (0 == strcasecmp(psz_dot, ".crt"))  { return "application/x-x509-ca-cert"; }
    if (0 == strcasecmp(psz_dot, ".pem"))  { return "application/x-x509-ca-cert"; }
    if (0 == strcasecmp(psz_dot, ".wasm")) { return "application/wasm"; }

    return "application/octet-stream";
}

/* ============================ 打开与读取 ============================ */

int32_t http_static_open(const char *psz_path, http_static_file_t *pst_file)
{
    struct stat st_stat;
    const char *psz_mime;

    if ((NULL == psz_path) || (NULL == pst_file))
    {
        return -1;
    }

    (void)memset(pst_file, 0, sizeof(*pst_file));
    pst_file->s32_fd = -1;

    pst_file->s32_fd = open(psz_path, O_RDONLY | O_CLOEXEC);
    if (pst_file->s32_fd < 0)
    {
        return -1;
    }

    if (0 != fstat(pst_file->s32_fd, &st_stat))
    {
        (void)close(pst_file->s32_fd);
        pst_file->s32_fd = -1;
        return -1;
    }

    if (!S_ISREG(st_stat.st_mode))
    {
        (void)close(pst_file->s32_fd);
        pst_file->s32_fd = -1;
        return -1;      /* 目录 / 设备 / FIFO 都不服务 */
    }

    /* ★★ 上限判断用的是 `st_size`，而它将同时成为 Content-Length。
     *    ⇒ 三个地方共用同一个数字，不可能脱钩（问题 #17）。*/
    if ((uint64_t)st_stat.st_size > (uint64_t)HTTP_STATIC_FILE_MAX)
    {
        (void)close(pst_file->s32_fd);
        pst_file->s32_fd = -1;
        return -2;      /* 调用方回 413 —— 不返回截断的长度 */
    }

    pst_file->u64_size = (uint64_t)st_stat.st_size;

    psz_mime = http_static_mime(psz_path);
    (void)snprintf(pst_file->sz_mime, sizeof(pst_file->sz_mime), "%s",
                   psz_mime);

    return 0;
}

int32_t http_static_read(http_static_file_t *pst_file, uint8_t *pu8_buf,
                         uint32_t u32_cap)
{
    ssize_t s64_n;

    if ((NULL == pst_file) || (NULL == pu8_buf) || (0u == u32_cap) ||
        (pst_file->s32_fd < 0))
    {
        return -1;
    }

    s64_n = read(pst_file->s32_fd, pu8_buf, (size_t)u32_cap);
    if (s64_n < 0)
    {
        return -1;
    }

    return (int32_t)s64_n;
}

void http_static_close(http_static_file_t *pst_file)
{
    if (NULL == pst_file)
    {
        return;
    }

    if (pst_file->s32_fd >= 0)
    {
        (void)close(pst_file->s32_fd);
        pst_file->s32_fd = -1;
    }

    pst_file->u64_size = 0u;
    pst_file->sz_mime[0] = '\0';
}
