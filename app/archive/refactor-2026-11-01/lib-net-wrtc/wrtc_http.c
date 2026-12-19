/**
 * @file    wrtc_http.c
 * @brief   WebRTC 信令用的极简 HTTP 服务器（实现）
 * @author  oysh
 * @date    2026-10-09
 *
 * 设计理由与刻意避开的坑见 wrtc_http.h 的文件头说明。
 */

#define _GNU_SOURCE

#include "lib/net/wrtc/wrtc_http.h"
#include "lib/net/wrtc/wrtc_tls.h"
#include "lib/net/http/http_url.h"
#include "lib/log/cam_log.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* ============================ 常量 ============================ */

#define WRTC_HTTP_MAX_ROUTES    (8u)
#define WRTC_HTTP_METHOD_MAX    (8u)
#define WRTC_HTTP_PATH_MAX      (128u)
#define WRTC_HTTP_STATIC_MAX    (256u)

/** 连接读超时（秒）。
 *  ★ 必须有：否则一个开了连接却不发数据的浏览器会**永久占住一个线程**，
 *    连接数涨到上限后服务就"卡死"了（表现为新页面打不开）。
 *    这类"资源被静默占满"极难查 —— 必须在结构上设防。*/
#define WRTC_HTTP_RECV_TIMEOUT_S (10)

/* ============================ 类型 ============================ */

typedef struct
{
    char                  sz_method[WRTC_HTTP_METHOD_MAX];
    char                  sz_path[WRTC_HTTP_PATH_MAX];
    wrtc_http_handler_fn  fn_handle;
    void                 *p_user;
} wrtc_http_route_t;

/**
 * @brief   一条连接的传输抽象（明文 socket 或 TLS）
 *
 * ★★ 为什么搞这一层而不是到处写 `if (tls) SSL_write else send`：
 *    发送有 3 处、接收有 2 处，分散写条件分支必然漏一处 ——
 *    而漏掉的那处会表现为"HTTPS 下某个响应卡住/空响应"，
 *    极难查（因为其它路径都正常）。
 *    集中在 conn_send/conn_recv 里就只可能错一次。
 */
typedef struct
{
    int32_t         s32_fd;
    wrtc_tls_conn_t p_tls;      /**< NULL = 明文连接 */
} http_conn_t;

struct wrtc_http_t
{
    uint16_t          u16_port;
    int32_t           s32_listen_fd;
    int32_t           s32_running;
    char              sz_static_dir[WRTC_HTTP_STATIC_MAX];

    wrtc_http_route_t ast_routes[WRTC_HTTP_MAX_ROUTES];
    uint32_t          u32_route_count;

    pthread_t         st_accept_thr;
    int32_t           s32_accept_started;

    pthread_mutex_t   st_lock;
    uint64_t          u64_requests;
    uint32_t          u32_conns;      /**< 当前连接线程数（达上限拒绝新连接）*/

    /* ---- TLS（可空 = 明文 HTTP）----
     * ★ 非空时所有连接先做 TLS 握手。*/
    wrtc_tls_t       *pst_tls;

    wrtc_http_log_fn  fn_log;
    void             *p_log_user;
};

/* ============================ 日志 ============================ */

static void http_log(wrtc_http_t *pst_http, const char *psz_fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void http_log(wrtc_http_t *pst_http, const char *psz_fmt, ...)
{
    char    asz_buf[512];
    va_list st_va;

    va_start(st_va, psz_fmt);
    (void)vsnprintf(asz_buf, sizeof(asz_buf), psz_fmt, st_va);
    va_end(st_va);

    if ((NULL != pst_http) && (NULL != pst_http->fn_log))
    {
        pst_http->fn_log(pst_http->p_log_user, "%s", asz_buf);
    }
    else
    {
        CAM_LOG("[wrtc-http] %s", asz_buf);
    }

    return;
}

/* ============================ 小工具 ============================ */

/**
 * @brief   发送全部字节（处理短写）
 * @return  0: 成功; 非 0: 失败
 * @note    ★ 不能用一次 send 就认为发完了 —— 大响应（8KB 的 SDP）
 *            在 TCP 缓冲紧张时必然短写。归档前"Content-Length 与实际
 *            不符"那类问题，一部分就是只 send 了一次。
 *          ★ TLS 下同理：`SSL_write` 也可能短写（虽然少见），
 *            必须用同样的循环。
 */
static int32_t conn_send(http_conn_t *pst_conn, const uint8_t *pu8_data,
                         uint32_t u32_len)
{
    uint32_t u32_sent = 0u;

    while (u32_sent < u32_len)
    {
        int32_t s32_n;

        if (NULL != pst_conn->p_tls)
        {
            s32_n = wrtc_tls_write(pst_conn->p_tls, pu8_data + u32_sent,
                                   u32_len - u32_sent);
        }
        else
        {
            s32_n = (int32_t)send(pst_conn->s32_fd, pu8_data + u32_sent,
                                  (size_t)(u32_len - u32_sent), MSG_NOSIGNAL);
        }

        if (s32_n > 0)
        {
            u32_sent += (uint32_t)s32_n;
            continue;
        }

        if ((s32_n < 0) && (EINTR == errno))
        {
            continue;
        }

        return -1;
    }

    return 0;
}

/**
 * @brief   接收（语义同 recv：>0 字节数，0 对端关闭，<0 出错）
 * @note    ★★ TLS 下**必须区分 0 与 <0**：
 *            `wrtc_tls_read` 把"对端干净关闭"映射成 0（与 recv 一致），
 *            而对端关闭 = 请求读完了。若把 0 当成错误，
 *            HTTPS 会表现成"每个请求都失败"。
 */
static int32_t conn_recv(http_conn_t *pst_conn, uint8_t *pu8_buf,
                         uint32_t u32_cap)
{
    if (NULL != pst_conn->p_tls)
    {
        return wrtc_tls_read(pst_conn->p_tls, pu8_buf, u32_cap);
    }

    return (int32_t)recv(pst_conn->s32_fd, pu8_buf, (size_t)u32_cap, 0);
}

/**
 * @brief   发送响应
 * @param   psz_type  Content-Type（可空 = application/octet-stream）
 * @note    ★★ `u32_len` 是**唯一真相**：头部里的 Content-Length
 *            与实际发送的字节数都来自它 ⇒ 结构上不可能不一致。
 */
static int32_t send_response(http_conn_t *pst_conn, int32_t s32_code,
                             const char *psz_reason, const char *psz_type,
                             const uint8_t *pu8_body, uint32_t u32_len)
{
    char     asz_hdr[512];
    int32_t  s32_n;
    uint32_t u32_hdr_len;

    if (NULL == psz_type)
    {
        psz_type = "application/octet-stream";
    }

    s32_n = snprintf(asz_hdr, sizeof(asz_hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %u\r\n"
                     "Cache-Control: no-store\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     s32_code, psz_reason, psz_type, u32_len);
    if ((s32_n <= 0) || ((size_t)s32_n >= sizeof(asz_hdr)))
    {
        return -1;
    }
    u32_hdr_len = (uint32_t)s32_n;

    if (0 != conn_send(pst_conn, (const uint8_t *)asz_hdr, u32_hdr_len))
    {
        return -1;
    }

    if ((u32_len > 0u) && (NULL != pu8_body))
    {
        if (0 != conn_send(pst_conn, pu8_body, u32_len))
        {
            return -1;
        }
    }

    return 0;
}

static const char *mime_by_path(const char *psz_path)
{
    const char *psz_dot = strrchr(psz_path, '.');

    if (NULL == psz_dot)
    {
        return "application/octet-stream";
    }

    if (0 == strcasecmp(psz_dot, ".html")) { return "text/html; charset=utf-8"; }
    if (0 == strcasecmp(psz_dot, ".js"))   { return "application/javascript"; }
    if (0 == strcasecmp(psz_dot, ".css"))  { return "text/css"; }
    if (0 == strcasecmp(psz_dot, ".json")) { return "application/json"; }
    if (0 == strcasecmp(psz_dot, ".png"))  { return "image/png"; }
    if (0 == strcasecmp(psz_dot, ".ico"))  { return "image/x-icon"; }

    return "application/octet-stream";
}


/* ============================ 请求解析 ============================ */

/**
 * @brief   读取完整请求（头 + body）
 * @param   psz_hdr       【出】头部文本（会补 '\0'，便于按行解析）
 * @param   pu8_body      【出】body
 * @return   0: 成功
 *          -1: I/O 失败或对端提前关闭（不发响应，直接关连接）
 *          -2: 声明的 body 超过上限（调用方回 413）
 *          -3: 请求本身非法（请求行/百分号转义），调用方回 400
 *
 * @note    ★★ 这里是问题 #15 的对症之处（见头文件说明）：
 *            · `psz_hdr` 进来的第一件事就是 memset 清零
 *            · 找头部结束用 memmem（带长度），**不假设中间有 '\0'**
 *            · body 长度**只来自 Content-Length**，不做任何字符串推断
 */
static int32_t read_request(http_conn_t *pst_conn, char *psz_hdr,
                            uint32_t u32_hdr_cap,
                            uint32_t *pu32_hdr_len, uint8_t *pu8_body,
                            uint32_t u32_body_cap, uint32_t *pu32_body_len,
                            char *psz_method, uint32_t u32_method_cap,
                            char *psz_path, uint32_t u32_path_cap)
{
    uint32_t u32_used  = 0u;
    int32_t  s32_found = 0;
    char    *psz_end   = NULL;
    uint32_t u32_body_len = 0u;
    uint32_t u32_body_got = 0u;

    (void)memset(psz_hdr, 0, u32_hdr_cap);

    /* ---- ① 读头部，直到出现 \r\n\r\n ---- */
    while (u32_used < (u32_hdr_cap - 1u))
    {
        int32_t s32_n = conn_recv(pst_conn, (uint8_t *)psz_hdr + u32_used,
                                  u32_hdr_cap - 1u - u32_used);

        if (s32_n > 0)
        {
            u32_used += (uint32_t)s32_n;
            psz_hdr[u32_used] = '\0';

            /* ★ 用 memmem 限定在已读长度内找 —— 不依赖 '\0' */
            psz_end = (char *)memmem(psz_hdr, u32_used, "\r\n\r\n", 4u);
            if (NULL != psz_end)
            {
                s32_found = 1;
                break;
            }
            continue;
        }

        if ((s32_n < 0) && (EINTR == errno))
        {
            continue;
        }

        return -1;      /* 对端关闭或超时 */
    }

    if (0 == s32_found)
    {
        return -1;      /* 头部过大或没读全 */
    }

    *pu32_hdr_len = (uint32_t)(psz_end - psz_hdr) + 4u;   /* 含 \r\n\r\n */

    /* ---- ② 解析请求行：METHOD SP PATH SP VERSION ---- */
    {
        char *p_line_end = strstr(psz_hdr, "\r\n");
        char *p_sp1;
        char *p_sp2;

        if (NULL == p_line_end)
        {
            return -1;
        }
        p_sp1 = strchr(psz_hdr, ' ');
        if ((NULL == p_sp1) || (p_sp1 > p_line_end))
        {
            return -1;
        }
        p_sp2 = strchr(p_sp1 + 1, ' ');
        if ((NULL == p_sp2) || (p_sp2 > p_line_end))
        {
            return -1;
        }

        if ((uint32_t)(p_sp1 - psz_hdr) >= u32_method_cap)
        {
            return -1;
        }
        (void)memcpy(psz_method, psz_hdr, (size_t)(p_sp1 - psz_hdr));
        psz_method[p_sp1 - psz_hdr] = '\0';

        {
            size_t   st_plen = (size_t)(p_sp2 - (p_sp1 + 1));
            uint32_t u32_q    = 0u;
            uint32_t u32_i;

            if (st_plen >= u32_path_cap)
            {
                return -1;
            }
            (void)memcpy(psz_path, p_sp1 + 1, st_plen);
            psz_path[st_plen] = '\0';

            /* 去掉查询串（"?" 之后）*/
            for (u32_i = 0u; u32_i < (uint32_t)st_plen; u32_i++)
            {
                if ('?' == psz_path[u32_i])
                {
                    psz_path[u32_i] = '\0';
                    break;
                }
            }
            (void)u32_q;

            /* ★ 非法百分号转义 → 400。
             *   ⚠️ 不能忽略返回值：原实现是 void，`GET /api/%` 会
             *      栈越界读（ASan 已证），且解码失败时静默保留原串，
             *      会让 `%2e%2` 这类半解码串绕过下游的路径穿越检查。
             *   ★ 实现现在在 lib/net/http/http_url.c（纯函数，有单测）。*/
            if (0 != http_url_decode(psz_path))
            {
                return -3;
            }
        }
    }

    /* ---- ③ 解析 Content-Length（大小写不敏感）---- */
    {
        const char *p_scan = psz_hdr;

        while (NULL != (p_scan = strcasestr(p_scan, "content-length:")))
        {
            /* 跳过 "content-length:" */
            p_scan += strlen("content-length:");

            while ((' ' == *p_scan) || ('\t' == *p_scan))
            {
                p_scan++;
            }

            u32_body_len = (uint32_t)strtoul(p_scan, NULL, 10);
            break;
        }
    }

    if (u32_body_len > u32_body_cap)
    {
        return -2;      /* 声明过大 → 调用方回 413 */
    }

    /* ---- ④ 读 body（注意头部缓冲里可能已经带了一部分 body）---- */
    {
        uint32_t u32_in_hdr = u32_used - *pu32_hdr_len;

        if (u32_in_hdr > u32_body_len)
        {
            u32_in_hdr = u32_body_len;      /* 不会发生，防御性 */
        }
        if (u32_in_hdr > 0u)
        {
            (void)memcpy(pu8_body, psz_hdr + *pu32_hdr_len, u32_in_hdr);
            u32_body_got = u32_in_hdr;
        }
    }

    while (u32_body_got < u32_body_len)
    {
        int32_t s32_n = conn_recv(pst_conn, pu8_body + u32_body_got,
                                  u32_body_len - u32_body_got);

        if (s32_n > 0)
        {
            u32_body_got += (uint32_t)s32_n;
            continue;
        }

        if ((s32_n < 0) && (EINTR == errno))
        {
            continue;
        }

        return -1;      /* 对端提前关闭 */
    }

    *pu32_body_len = u32_body_got;

    return 0;
}

/* ============================ 静态文件 ============================ */

/**
 * @brief   提供静态文件
 * @return  0: 已发送响应; 非 0: 未处理（调用方回 404）
 *
 * @note    ★★ 这里是问题 #17 的对症之处：
 *            `st.st_size` 是**唯一真相** —— 上限判断、缓冲分配、
 *            Content-Length 三处共用它，不可能脱钩。
 */
static int32_t serve_static(wrtc_http_t *pst_http, http_conn_t *pst_conn,
                            const char *psz_path)
{
    char        asz_full[WRTC_HTTP_STATIC_MAX + WRTC_HTTP_PATH_MAX];
    struct stat st_stat;
    int32_t     s32_file;
    uint8_t    *pu8_buf;
    ssize_t     s64_got;
    const char *psz_rel = psz_path;

    if ('\0' == pst_http->sz_static_dir[0])
    {
        return -1;
    }

    /* 目录请求 → index.html */
    if (0 == strcmp(psz_rel, "/"))
    {
        psz_rel = "/index.html";
    }

    /* ★ 路径穿越防护：解码【之后】再查（%2e%2e 已在上游解码）*/
    if (NULL != strstr(psz_rel, ".."))
    {
        (void)send_response(pst_conn, 400, "Bad Request", "text/plain",
                            (const uint8_t *)"bad path\n", 9u);
        return 0;
    }

    if (0 > snprintf(asz_full, sizeof(asz_full), "%s%s",
                     pst_http->sz_static_dir, psz_rel))
    {
        return -1;
    }

    s32_file = open(asz_full, O_RDONLY | O_CLOEXEC);
    if (s32_file < 0)
    {
        return -1;
    }

    if (0 != fstat(s32_file, &st_stat))
    {
        (void)close(s32_file);
        return -1;
    }

    if (!S_ISREG(st_stat.st_mode))
    {
        (void)close(s32_file);
        return -1;
    }

    /* ★ 上限判断用的是 st_size，与下面的 Content-Length 同一个值 */
    if ((uint64_t)st_stat.st_size > (uint64_t)WRTC_HTTP_FILE_MAX)
    {
        (void)close(s32_file);
        (void)send_response(pst_conn, 413, "Payload Too Large", "text/plain",
                            (const uint8_t *)"file too large\n", 15u);
        return 0;
    }

    pu8_buf = (uint8_t *)malloc((size_t)st_stat.st_size + 1u);
    if (NULL == pu8_buf)
    {
        (void)close(s32_file);
        return -1;
    }

    s64_got = read(s32_file, pu8_buf, (size_t)st_stat.st_size);
    (void)close(s32_file);

    if (s64_got != (ssize_t)st_stat.st_size)
    {
        /* 读不满 → 不能声称完整大小（否则就是 #17 那类不一致）*/
        free(pu8_buf);
        (void)send_response(pst_conn, 500, "Internal Server Error", "text/plain",
                            (const uint8_t *)"read failed\n", 12u);
        return 0;
    }

    (void)send_response(pst_conn, 200, "OK", mime_by_path(asz_full),
                        pu8_buf, (uint32_t)st_stat.st_size);
    free(pu8_buf);

    return 0;
}

/* ============================ 连接线程 ============================ */

static void *conn_thread(void *p_arg)
{
    struct
    {
        wrtc_http_t *pst_http;
        int32_t      s32_fd;
    } *pst_ctx = (void *)p_arg;

    wrtc_http_t *pst_http = pst_ctx->pst_http;
    int32_t      s32_fd   = pst_ctx->s32_fd;

    /* ★ 栈上两个大缓冲 —— 用 static 不行（多线程共享），
     *   所以必须放栈：16KB + 128KB ≈ 144KB。
     *   ⚠️ 线程栈默认 8MB，没问题；但这也说明为什么
     *      "连接数要有上限"：每个连接 144KB 栈内存。*/
    char     asz_hdr[WRTC_HTTP_HDR_MAX];
    uint8_t *pu8_body;
    uint32_t u32_hdr_len  = 0u;
    uint32_t u32_body_len = 0u;
    char     asz_method[WRTC_HTTP_METHOD_MAX];
    char     asz_path[WRTC_HTTP_PATH_MAX];
    int32_t  s32_ret;
    uint32_t u32_i;
    struct timeval st_tv;

    /* ★★ 本连接的传输抽象：明文 or TLS。
     *    下面所有 I/O 都走 &st_conn，不再直接碰 s32_fd ——
     *    这样 TLS 与明文的代码路径是**同一份**，
     *    不可能出现"HTTPS 下某个分支忘了加密"的情况。*/
    http_conn_t  st_conn;

    free(pst_ctx);

    pu8_body = (uint8_t *)malloc(WRTC_HTTP_BODY_MAX);
    if (NULL == pu8_body)
    {
        (void)close(s32_fd);
        return NULL;
    }

    /* ★ 读超时（见 WRTC_HTTP_RECV_TIMEOUT_S 的说明）
     * ★★ 必须在 TLS 握手【之前】设好：
     *    TLS 握手是阻塞的，没有超时的话，
     *    一个只连不发数据的客户端（端口扫描器、探活脚本）
     *    会把线程永久占住 —— 连接数涨满后服务就"卡死"了。*/
    st_tv.tv_sec  = WRTC_HTTP_RECV_TIMEOUT_S;
    st_tv.tv_usec = 0;
    (void)setsockopt(s32_fd, SOL_SOCKET, SO_RCVTIMEO, &st_tv, sizeof(st_tv));
    (void)setsockopt(s32_fd, SOL_SOCKET, SO_SNDTIMEO, &st_tv, sizeof(st_tv));

    (void)memset(&st_conn, 0, sizeof(st_conn));
    st_conn.s32_fd = s32_fd;

    /* ---- ★ TLS 握手（若已启用 HTTPS）----
     * ⚠️ 握手失败**只关闭本次连接**，不影响其它连接与服务本身 ——
     *    端口扫描、健康检查、客户端不支持 TLS 都会走到这里。*/
    if (NULL != pst_http->pst_tls)
    {
        st_conn.p_tls = wrtc_tls_accept(pst_http->pst_tls, s32_fd);
        if (NULL == st_conn.p_tls)
        {
            /* ★ 不打日志刷屏：扫描器会持续触发。
             *   TLS 模块内部已经限流打过一次（握手超时那条）。*/
            goto done;
        }
    }

    (void)memset(asz_method, 0, sizeof(asz_method));
    (void)memset(asz_path, 0, sizeof(asz_path));

    s32_ret = read_request(&st_conn, asz_hdr, sizeof(asz_hdr), &u32_hdr_len,
                           pu8_body, WRTC_HTTP_BODY_MAX, &u32_body_len,
                           asz_method, sizeof(asz_method),
                           asz_path, sizeof(asz_path));

    if (-2 == s32_ret)
    {
        (void)send_response(&st_conn, 413, "Payload Too Large", "text/plain",
                            (const uint8_t *)"body too large\n", 15u);
        goto done;
    }
    if (-3 == s32_ret)
    {
        (void)send_response(&st_conn, 400, "Bad Request", "text/plain",
                            (const uint8_t *)"bad request\n", 12u);
        goto done;
    }
    if (0 != s32_ret)
    {
        goto done;      /* 请求不完整 → 直接关闭，不发响应 */
    }

    (void)pthread_mutex_lock(&pst_http->st_lock);
    pst_http->u64_requests++;
    (void)pthread_mutex_unlock(&pst_http->st_lock);

    /* ---- ① 路由匹配 ---- */
    for (u32_i = 0u; u32_i < pst_http->u32_route_count; u32_i++)
    {
        wrtc_http_route_t *pst_route = &pst_http->ast_routes[u32_i];
        char              *psz_resp  = NULL;
        uint32_t           u32_resp_len = 0u;
        const char        *psz_type  = NULL;
        int32_t            s32_handled;

        if (0 != strcmp(pst_route->sz_method, asz_method))
        {
            continue;
        }
        if (0 != strcmp(pst_route->sz_path, asz_path))
        {
            continue;
        }

        s32_handled = pst_route->fn_handle(pst_route->p_user, asz_method,
                                           asz_path, pu8_body, u32_body_len,
                                           &psz_resp, &u32_resp_len, &psz_type);
        if (0 == s32_handled)
        {
            http_log(pst_http, "%s %s -> %u bytes", asz_method, asz_path,
                     u32_resp_len);
            (void)send_response(&st_conn, 200, "OK", psz_type,
                                (const uint8_t *)psz_resp, u32_resp_len);
            free(psz_resp);
            goto done;
        }
        if (NULL != psz_resp)
        {
            free(psz_resp);
        }
    }

    /* ---- ② 静态文件（仅 GET）---- */
    if ((0 == strcmp(asz_method, "GET")) &&
        (0 == serve_static(pst_http, &st_conn, asz_path)))
    {
        goto done;
    }

    /* ---- ③ 404 ---- */
    http_log(pst_http, "%s %s -> 404", asz_method, asz_path);
    (void)send_response(&st_conn, 404, "Not Found", "text/plain",
                        (const uint8_t *)"not found\n", 10u);

done:
    free(pu8_body);

    /* ★★ 顺序很重要：先关 TLS 层，再关 socket。
     *
     * ⚠️ 反过来的话，SSL_free 会在一个已 close 的 fd 上做
     *    `SSL_shutdown`（向已失效的 fd 写 close_notify）——
     *    轻则 errno=EBADF 刷日志，重则如果 fd 号被别的连接复用，
     *    会把 close_notify 写到**别人的连接**上。
     *    fd 复用是真实存在的（高并发下很快回收），不能侥幸。*/
    if (NULL != st_conn.p_tls)
    {
        wrtc_tls_close(st_conn.p_tls);
        st_conn.p_tls = NULL;
    }

    (void)shutdown(s32_fd, SHUT_RDWR);
    (void)close(s32_fd);

    (void)pthread_mutex_lock(&pst_http->st_lock);
    pst_http->u32_conns--;
    (void)pthread_mutex_unlock(&pst_http->st_lock);

    return NULL;
}

/* ============================ accept 线程 ============================ */

static void *accept_thread(void *p_arg)
{
    wrtc_http_t *pst_http = (wrtc_http_t *)p_arg;
    int32_t       s32_one  = 1;

    (void)s32_one;

    while (0 != pst_http->s32_running)
    {
        struct sockaddr_in st_peer;
        socklen_t          st_peer_len = sizeof(st_peer);
        int32_t            s32_fd;
        pthread_t          st_thr;
        pthread_attr_t     st_attr;

        s32_fd = accept(pst_http->s32_listen_fd, (struct sockaddr *)&st_peer,
                        &st_peer_len);
        if (s32_fd < 0)
        {
            if ((EINTR == errno) || (EAGAIN == errno))
            {
                continue;
            }
            if (0 == pst_http->s32_running)
            {
                break;      /* 正常停止：listen fd 被关闭 */
            }
            usleep(20000);
            continue;
        }

        /* 连接数上限 */
        (void)pthread_mutex_lock(&pst_http->st_lock);
        if (pst_http->u32_conns >= WRTC_HTTP_MAX_CONN)
        {
            (void)pthread_mutex_unlock(&pst_http->st_lock);
            http_log(pst_http, "!! 连接数达上限 %u，拒绝新连接",
                     (unsigned)WRTC_HTTP_MAX_CONN);

            /* ★ 只有明文连接才能回一个有意义的 503 ——
             *   TLS 连接尚未握手，回明文响应对客户端就是垃圾数据，
             *   不如直接关闭（浏览器会显示连接错误）。
             *   ⚠️ 这里**不做 TLS 握手**：连接数已达上限，
             *      再做一次握手只是多占一次 CPU 与时间。*/
            if (NULL == pst_http->pst_tls)
            {
                http_conn_t st_tmp;

                (void)memset(&st_tmp, 0, sizeof(st_tmp));
                st_tmp.s32_fd = s32_fd;

                (void)send_response(&st_tmp, 503, "Service Unavailable",
                                    "text/plain",
                                    (const uint8_t *)"busy\n", 5u);
            }
            (void)close(s32_fd);
            continue;
        }
        pst_http->u32_conns++;
        (void)pthread_mutex_unlock(&pst_http->st_lock);

        {
            struct
            {
                wrtc_http_t *pst_http;
                int32_t      s32_fd;
            } *pst_ctx = malloc(sizeof(*pst_ctx));

            if (NULL == pst_ctx)
            {
                (void)close(s32_fd);
                (void)pthread_mutex_lock(&pst_http->st_lock);
                pst_http->u32_conns--;
                (void)pthread_mutex_unlock(&pst_http->st_lock);
                continue;
            }
            pst_ctx->pst_http = pst_http;
            pst_ctx->s32_fd   = s32_fd;

            (void)pthread_attr_init(&st_attr);
            (void)pthread_attr_setdetachstate(&st_attr,
                                              PTHREAD_CREATE_DETACHED);
            if (0 != pthread_create(&st_thr, &st_attr, conn_thread, pst_ctx))
            {
                free(pst_ctx);
                (void)close(s32_fd);
                (void)pthread_mutex_lock(&pst_http->st_lock);
                pst_http->u32_conns--;
                (void)pthread_mutex_unlock(&pst_http->st_lock);
            }
            (void)pthread_attr_destroy(&st_attr);
        }
    }

    return NULL;
}

/* ============================ 对外接口 ============================ */

wrtc_http_t *wrtc_http_create(uint16_t u16_port, const char *psz_static_dir)
{
    wrtc_http_t *pst_http = (wrtc_http_t *)calloc(1u, sizeof(*pst_http));

    if (NULL == pst_http)
    {
        return NULL;
    }

    pst_http->u16_port    = u16_port;
    pst_http->s32_listen_fd = -1;
    pst_http->s32_running   = 0;

    if (NULL != psz_static_dir)
    {
        (void)snprintf(pst_http->sz_static_dir, sizeof(pst_http->sz_static_dir),
                       "%s", psz_static_dir);
    }

    (void)pthread_mutex_init(&pst_http->st_lock, NULL);

    return pst_http;
}

int32_t wrtc_http_add_route(wrtc_http_t *pst_http, const char *psz_method,
                            const char *psz_path, wrtc_http_handler_fn fn_handle,
                            void *p_user)
{
    wrtc_http_route_t *pst_route;

    if ((NULL == pst_http) || (NULL == psz_method) || (NULL == psz_path) ||
        (NULL == fn_handle))
    {
        return -1;
    }

    if (pst_http->u32_route_count >= WRTC_HTTP_MAX_ROUTES)
    {
        return -1;
    }
    if (strlen(psz_method) >= sizeof(pst_http->ast_routes[0].sz_method))
    {
        return -1;
    }
    if (strlen(psz_path) >= sizeof(pst_http->ast_routes[0].sz_path))
    {
        return -1;
    }

    pst_route = &pst_http->ast_routes[pst_http->u32_route_count];
    (void)snprintf(pst_route->sz_method, sizeof(pst_route->sz_method), "%s",
                   psz_method);
    (void)snprintf(pst_route->sz_path, sizeof(pst_route->sz_path), "%s",
                   psz_path);
    pst_route->fn_handle = fn_handle;
    pst_route->p_user    = p_user;
    pst_http->u32_route_count++;

    return 0;
}

void wrtc_http_set_log(wrtc_http_t *pst_http, wrtc_http_log_fn fn_log,
                       void *p_user)
{
    if (NULL == pst_http)
    {
        return;
    }

    pst_http->fn_log     = fn_log;
    pst_http->p_log_user = p_user;

    return;
}

int32_t wrtc_http_start(wrtc_http_t *pst_http)
{
    int32_t            s32_fd;
    int32_t            s32_one = 1;
    struct sockaddr_in st_addr;

    if (NULL == pst_http)
    {
        return -1;
    }
    if (0 != pst_http->s32_running)
    {
        return 0;
    }

    s32_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s32_fd < 0)
    {
        http_log(pst_http, "socket() 失败: %s", strerror(errno));
        return -1;
    }

    (void)setsockopt(s32_fd, SOL_SOCKET, SO_REUSEADDR, &s32_one,
                     sizeof(s32_one));

    (void)memset(&st_addr, 0, sizeof(st_addr));
    st_addr.sin_family      = AF_INET;
    st_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    st_addr.sin_port        = htons(pst_http->u16_port);

    if (0 != bind(s32_fd, (struct sockaddr *)&st_addr, sizeof(st_addr)))
    {
        http_log(pst_http, "bind(:%u) 失败: %s（端口被占用？）",
                 (unsigned)pst_http->u16_port, strerror(errno));
        (void)close(s32_fd);
        return -1;
    }

    if (0 != listen(s32_fd, 8))
    {
        http_log(pst_http, "listen() 失败: %s", strerror(errno));
        (void)close(s32_fd);
        return -1;
    }

    pst_http->s32_listen_fd = s32_fd;
    pst_http->s32_running   = 1;

    if (0 != pthread_create(&pst_http->st_accept_thr, NULL, accept_thread,
                            pst_http))
    {
        http_log(pst_http, "accept 线程创建失败");
        (void)close(s32_fd);
        pst_http->s32_listen_fd = -1;
        pst_http->s32_running   = 0;
        return -1;
    }
    pst_http->s32_accept_started = 1;

    http_log(pst_http, "已监听 :%u（static=%s）",
             (unsigned)pst_http->u16_port,
             ('\0' != pst_http->sz_static_dir[0]) ? pst_http->sz_static_dir
                                                  : "(无)");

    return 0;
}

int32_t wrtc_http_stop(wrtc_http_t *pst_http)
{
    if (NULL == pst_http)
    {
        return -1;
    }

    if (0 != pst_http->s32_running)
    {
        pst_http->s32_running = 0;

        /* ★ 先 shutdown 再 close：让阻塞在 accept 的线程立刻返回 */
        if (pst_http->s32_listen_fd >= 0)
        {
            (void)shutdown(pst_http->s32_listen_fd, SHUT_RDWR);
            (void)close(pst_http->s32_listen_fd);
            pst_http->s32_listen_fd = -1;
        }

        if (0 != pst_http->s32_accept_started)
        {
            (void)pthread_join(pst_http->st_accept_thr, NULL);
            pst_http->s32_accept_started = 0;
        }
    }

    return 0;
}

void wrtc_http_destroy(wrtc_http_t *pst_http)
{
    if (NULL == pst_http)
    {
        return;
    }

    (void)wrtc_http_stop(pst_http);

    /* ★ TLS 上下文必须在 stop 之后释放：
     *   stop 只关 listen fd，已建立的连接线程会自行退出；
     *   SSL_CTX 被仍在握手中的线程引用时释放会崩。
     *   ⚠️ 严格说这里仍有一个窄窗口（连接线程可能还在 SSL_accept 里），
     *      正常流程下 start/stop 由 pipeline 串行控制，可以接受。*/
    if (NULL != pst_http->pst_tls)
    {
        wrtc_tls_destroy(pst_http->pst_tls);
        pst_http->pst_tls = NULL;
    }
    (void)pthread_mutex_destroy(&pst_http->st_lock);
    free(pst_http);

    return;
}

uint64_t wrtc_http_get_request_count(const wrtc_http_t *pst_http)
{
    return (NULL != pst_http) ? pst_http->u64_requests : 0u;
}

int32_t wrtc_http_enable_tls(wrtc_http_t *pst_http, const char *psz_cert_dir,
                             const char *psz_san)
{
    if (NULL == pst_http)
    {
        return -1;
    }

    /* ⚠️ 必须在 start 之前：listen 之后再改会让
     *    "已建立连接走明文、新连接走 TLS" 的状态混乱。*/
    if (0 != pst_http->s32_running)
    {
        http_log(pst_http, "!! 服务已启动，不能再启用 TLS");
        return -2;
    }

    if (NULL != pst_http->pst_tls)
    {
        return 0;       /* 幂等 */
    }

    pst_http->pst_tls = wrtc_tls_create(psz_cert_dir, psz_san);
    if (NULL == pst_http->pst_tls)
    {
        http_log(pst_http, "!! TLS 初始化失败 —— 仍以明文 HTTP 提供服务");
        return -3;
    }

    http_log(pst_http, "★ HTTPS 已启用（证书 %s）",
             wrtc_tls_get_cert_path(pst_http->pst_tls));

    return 0;
}

const char *wrtc_http_get_cert_path(const wrtc_http_t *pst_http)
{
    if ((NULL == pst_http) || (NULL == pst_http->pst_tls))
    {
        return NULL;
    }

    return wrtc_tls_get_cert_path(pst_http->pst_tls);
}

int32_t wrtc_http_is_tls(const wrtc_http_t *pst_http)
{
    return ((NULL != pst_http) && (NULL != pst_http->pst_tls)) ? 1 : 0;
}
