/**
 * @file    http_server.c
 * @brief   极简 HTTP/1.1 服务端（实现）
 * @author  oysh
 * @date    2026-11-01
 *
 * 设计理由（为什么保持 thread-per-conn、各项硬约束的来历）
 * 见 http_server.h。
 */

#define _GNU_SOURCE

#include "lib/net/http/http_server.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "lib/net/http/http_static.h"

/* ============================ 内部类型 ============================ */

struct http_server_t
{
    uint16_t       u16_port;
    int32_t        s32_listen_fd;
    volatile int32_t s32_running;
    char           sz_static_dir[HTTP_SERVER_ROOT_MAX];

    http_router_t *pst_router;

    pthread_t      st_accept_thr;
    int32_t        s32_accept_started;

    pthread_mutex_t st_lock;
    uint64_t        u64_requests;
    uint32_t        u32_conns;          /**< 活跃连接线程数 */

    /**
     * @brief 活跃连接的 fd 表（-1 = 空闲槽）
     *
     * ★★★ 这个表存在的**唯一理由**：让 `stop()` 能把还阻塞在 `recv()`
     *      的连接线程**立刻**叫醒。
     *
     * 没有它时的窘境：
     *   keep-alive 的空闲连接正阻塞在 recv（超时 10 秒）。
     *   `stop()` 只能关 listen fd —— 对那些已建立的连接毫无作用。
     *   于是 `destroy()` 必须**等满 10 秒**才能安全 free，
     *   否则连接线程醒来会踩已释放内存。
     *
     *   等 10 秒不可接受（关机/重启要卡 10 秒），
     *   不等就是 use-after-free（ASan 实测会报 heap-use-after-free）。
     *
     * 有了它：`stop()` 遍历这张表调 `shutdown(fd, SHUT_RDWR)` ，
     *   `recv()` 立刻返回 0 ⇒ 连接线程马上走 REQ_CLOSE 退出
     *   ⇒ 等待通常只需几毫秒。
     *
     * ⚠️ 只 `shutdown` **不** `close`：
     *   fd 的所有权仍归连接线程，由它自己 close。
     *   两边都 close 会导致 fd 被提前释放并被别的连接复用 ——
     *   那是最难查的一类 bug。
     */
    int32_t         as32_conn_fd[HTTP_SERVER_MAX_CONN];

    /* ---- TLS（可空）---- */
    void *(*p_fn_accept)(int32_t s32_fd, void *p_user);
    void                *p_tls_user;
    const http_tls_io_t *pst_tls_io;

    http_server_log_fn   fn_log;
    void                *p_log_user;
};

/** 传给连接线程的上下文 */
typedef struct
{
    http_server_t *pst_server;
    int32_t        s32_fd;
} conn_ctx_t;

/* ============================ 日志 ============================ */

static void srv_log(http_server_t *pst_server, const char *psz_fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void srv_log(http_server_t *pst_server, const char *psz_fmt, ...)
{
    char    asz_buf[512];
    va_list st_va;

    if ((NULL == pst_server) || (NULL == pst_server->fn_log))
    {
        return;
    }

    va_start(st_va, psz_fmt);
    (void)vsnprintf(asz_buf, sizeof(asz_buf), psz_fmt, st_va);
    va_end(st_va);

    pst_server->fn_log(pst_server->p_log_user, asz_buf);
}

/* ============================ 请求读取 ============================ */

/**
 * @brief   读到 `\r\n\r\n` 为止，返回头部**不含**空行的部分
 *
 * @param   pst_conn   连接
 * @param   psz_buf    【出】头部文本（不含 "\r\n\r\n"）
 * @param   u32_cap    缓冲容量
 * @param   pu32_len   【出】头部有效长度
 * @param   pu8_tail   【出】指向缓冲里"已读过头部但还没消费"的 body 起始
 * @param   pu32_tail  【出】那个 tail 的字节数
 *
 * @return   0  成功
 * @return  -1  I/O 失败 / 对端关闭 / 头部超限
 * @return  -2  超时（**与 -1 区分**：keep-alive 空闲超时是正常的，
 *                 不该打错误日志）
 */
static int32_t read_head(http_conn_t *pst_conn, char *psz_buf, uint32_t u32_cap,
                         uint32_t *pu32_len, uint8_t **ppu8_tail,
                         uint32_t *pu32_tail)
{
    uint32_t u32_used = 0u;

    *pu32_len  = 0u;
    *ppu8_tail = NULL;
    *pu32_tail = 0u;

    while (u32_used < (u32_cap - 1u))
    {
        int32_t     s32_n;
        char       *p_end;
        uint32_t    u32_head_len;

        s32_n = http_conn_read(pst_conn, (uint8_t *)psz_buf + u32_used,
                               u32_cap - 1u - u32_used);

        if (s32_n > 0)
        {
            u32_used += (uint32_t)s32_n;
            psz_buf[u32_used] = '\0';

            /* ★ 用 memmem 限定在已读长度内找 —— 不依赖 '\0'
             *   （问题 #15 的教训：把未初始化缓冲当字符串用）。*/
            p_end = (char *)memmem(psz_buf, u32_used, "\r\n\r\n", 4u);
            if (NULL != p_end)
            {
                u32_head_len = (uint32_t)(p_end - psz_buf);
                *pu32_len    = u32_head_len;

                /* 头部之后可能已经带了一部分 body */
                *ppu8_tail = (uint8_t *)(p_end + 4);
                *pu32_tail = u32_used - u32_head_len - 4u;

                return 0;
            }
            continue;
        }

        if (0 == s32_n)
        {
            return -1;      /* 对端干净关闭 */
        }

        if (EINTR == errno)
        {
            continue;
        }

        if ((EAGAIN == errno) || (EWOULDBLOCK == errno))
        {
            return -2;      /* 超时（keep-alive 空闲）*/
        }

        return -1;
    }

    return -1;      /* 头部超过 u32_cap：不是合法 HTTP */
}

/**
 * @brief   读完 body
 *
 * @param   pu8_buf    【出】body 缓冲（**本函数不分配**，由调用方按需给）
 * @param   u32_cap    pu8_buf 的容量
 * @param   u32_len    需要读到的字节数
 * @param   pu8_in_hdr 已经随头部读进来的那部分（可空）
 * @param   u32_in_hdr 那部分的长度
 *
 * @return   0 成功; -1 失败（含长度不足）
 */
static int32_t read_body(http_conn_t *pst_conn, uint8_t *pu8_buf,
                         uint32_t u32_cap, uint32_t u32_len,
                         const uint8_t *pu8_in_hdr, uint32_t u32_in_hdr)
{
    uint32_t u32_got = 0u;

    if (0u == u32_len)
    {
        return 0;
    }
    if (u32_len > u32_cap)
    {
        return -1;
    }

    if ((NULL != pu8_in_hdr) && (u32_in_hdr > 0u))
    {
        if (u32_in_hdr > u32_len)
        {
            u32_in_hdr = u32_len;
        }
        (void)memcpy(pu8_buf, pu8_in_hdr, u32_in_hdr);
        u32_got = u32_in_hdr;
    }

    while (u32_got < u32_len)
    {
        int32_t s32_n = http_conn_read(pst_conn, pu8_buf + u32_got,
                                       u32_len - u32_got);

        if (s32_n > 0)
        {
            u32_got += (uint32_t)s32_n;
            continue;
        }

        if ((s32_n < 0) && (EINTR == errno))
        {
            continue;
        }

        return -1;      /* 对端提前关闭 */
    }

    return 0;
}

/* ============================ 静态文件 ============================ */

/**
 * @brief   尝试用静态文件回应
 * @return   0  已处理（响应已发）
 * @return  -1  不处理（让调用方回 404）
 */
static int32_t serve_static(http_server_t *pst_server, http_conn_t *pst_conn,
                            const http_req_t *pst_req, int32_t b_keep_alive)
{
    char                asz_full[HTTP_STATIC_PATH_MAX];
    const char         *psz_rel = pst_req->sz_path;
    http_static_file_t  st_file;
    http_resp_t         st_resp;
    int32_t             s32_ret;
    uint8_t            *pu8_buf = NULL;

    if ('\0' == pst_server->sz_static_dir[0])
    {
        return -1;
    }

    /* 目录请求 → index.html（**策略**，不属于路径安全检查）*/
    if (0 == strcmp(psz_rel, "/"))
    {
        psz_rel = "/index.html";
    }

    s32_ret = http_static_resolve_path(pst_server->sz_static_dir, psz_rel,
                                       asz_full, sizeof(asz_full));
    if (-2 == s32_ret)
    {
        static const char asz_bad[] = "bad path\n";

        (void)memset(&st_resp, 0, sizeof(st_resp));
        st_resp.s32_status       = HTTP_STATUS_BAD_REQUEST;
        st_resp.psz_content_type = "text/plain";
        st_resp.pu8_body         = (const uint8_t *)asz_bad;
        st_resp.u32_body_len     = (uint32_t)(sizeof(asz_bad) - 1u);
        st_resp.b_keep_alive     = b_keep_alive;
        (void)http_conn_send_response(pst_conn, &st_resp);
        return 0;
    }
    if (0 != s32_ret)
    {
        return -1;      /* 目录或路径不合法 → 交给 404 */
    }

    s32_ret = http_static_open(asz_full, &st_file);
    if (-2 == s32_ret)
    {
        static const char asz_big[] = "file too large\n";

        (void)memset(&st_resp, 0, sizeof(st_resp));
        st_resp.s32_status       = HTTP_STATUS_PAYLOAD_TOO_LARGE;
        st_resp.psz_content_type = "text/plain";
        st_resp.pu8_body         = (const uint8_t *)asz_big;
        st_resp.u32_body_len     = (uint32_t)(sizeof(asz_big) - 1u);
        st_resp.b_keep_alive     = b_keep_alive;
        (void)http_conn_send_response(pst_conn, &st_resp);
        return 0;
    }
    if (0 != s32_ret)
    {
        return -1;      /* 打不开 → 404 */
    }

    /* ★★ 一次性读进内存再发。
     *   为什么不流式：上限 4 MB，而典型静态文件是 29 KB 的 index.html。
     *   流式要多一套分块发送逻辑（且注意 keep-alive 下必须精确发完
     *   Content-Length 声明的字节数，否则下一个请求会错位）。
     *   ⇒ 为了 4 MB 的极端情况引入这个风险不值得。
     *   ⚠️ 如果将来真有大文件（视频），应另写 `Range` + 分块接口。*/
    pu8_buf = (uint8_t *)malloc((size_t)st_file.u64_size + 1u);
    if (NULL == pu8_buf)
    {
        http_static_close(&st_file);
        return -1;
    }

    {
        uint32_t u32_have = 0u;

        while (u32_have < (uint32_t)st_file.u64_size)
        {
            int32_t s32_n = http_static_read(&st_file, pu8_buf + u32_have,
                                             (uint32_t)st_file.u64_size -
                                                 u32_have);

            if (s32_n <= 0)
            {
                /* ★ 读不满 → 不能声称完整大小（问题 #17 的形态）*/
                free(pu8_buf);
                http_static_close(&st_file);

                (void)memset(&st_resp, 0, sizeof(st_resp));
                st_resp.s32_status       = HTTP_STATUS_INTERNAL_ERROR;
                st_resp.psz_content_type = "text/plain";
                st_resp.pu8_body         = (const uint8_t *)"read failed\n";
                st_resp.u32_body_len     = 12u;
                st_resp.b_keep_alive     = 0;   /* 状态异常：不复用 */
                (void)http_conn_send_response(pst_conn, &st_resp);
                return 0;
            }
            u32_have += (uint32_t)s32_n;
        }
    }

    (void)memset(&st_resp, 0, sizeof(st_resp));
    st_resp.s32_status       = HTTP_STATUS_OK;
    st_resp.psz_content_type = st_file.sz_mime;
    st_resp.pu8_body         = pu8_buf;
    st_resp.u32_body_len     = (uint32_t)st_file.u64_size;  /* ★ 来自 fstat */
    st_resp.b_keep_alive     = b_keep_alive;

    (void)http_conn_send_response(pst_conn, &st_resp);

    free(pu8_buf);
    http_static_close(&st_file);

    return 0;
}

/* ============================ 单请求处理 ============================ */

/** 处理结果 */
typedef enum
{
    REQ_CLOSE = 0,      /**< 关闭连接 */
    REQ_KEEP  = 1       /**< 继续复用 */
} req_result_t;

/**
 * @brief   读一个请求 → 派发 → 发响应
 *
 * @param   ppu8_body  【出】body 缓冲（跨请求复用）
 * @param   pu32_body_cap  【出】当前缓冲**实际容量**
 *
 * @return  REQ_KEEP / REQ_CLOSE
 *
 * @note    ★★ 必须单独记容量。我第一版只判断 `NULL == *ppu8_body`，
 *            于是第一轮 malloc(7.5KB)、第二轮来 128KB 的 body 时会
 *            **越界写 120KB**。keep-alive 下这是可远程触发的堆破坏。
 *            缓冲复用的正确判据是"要的比现有的大才重分配"。
 */
static req_result_t handle_one(http_server_t *pst_server,
                               http_conn_t *pst_conn, char *psz_hdr,
                               uint8_t **ppu8_body, uint32_t *pu32_body_cap)
{
    uint32_t    u32_hdr_len = 0u;
    uint8_t    *pu8_tail    = NULL;
    uint32_t    u32_tail    = 0u;
    http_req_t  st_req;
    http_resp_t st_resp;
    int32_t     s32_ret;
    uint32_t    u32_body_len = 0u;
    int32_t     b_keep;

    (void)memset(&st_resp, 0, sizeof(st_resp));

    /* ---- ① 读头部 ---- */
    s32_ret = read_head(pst_conn, psz_hdr, HTTP_SERVER_HDR_MAX, &u32_hdr_len,
                        &pu8_tail, &u32_tail);
    if (-2 == s32_ret)
    {
        return REQ_CLOSE;   /* keep-alive 空闲超时：正常退出 */
    }
    if (0 != s32_ret)
    {
        return REQ_CLOSE;
    }

    /* ---- ② 解析 ---- */
    if (0 != http_req_parse_head(psz_hdr, u32_hdr_len, &st_req))
    {
        /* ★ 畸形请求 → 400 并**关连接**（不知道对端状态，不复用）*/
        static const char asz_bad[] = "bad request\n";

        st_resp.s32_status       = HTTP_STATUS_BAD_REQUEST;
        st_resp.psz_content_type = "text/plain";
        st_resp.pu8_body         = (const uint8_t *)asz_bad;
        st_resp.u32_body_len     = (uint32_t)(sizeof(asz_bad) - 1u);
        st_resp.b_keep_alive     = 0;
        (void)http_conn_send_response(pst_conn, &st_resp);

        return REQ_CLOSE;
    }

    (void)pthread_mutex_lock(&pst_server->st_lock);
    pst_server->u64_requests++;
    (void)pthread_mutex_unlock(&pst_server->st_lock);

    /* ---- ③ Content-Length ---- */
    s32_ret = http_req_content_length(&st_req, &u32_body_len);
    if (-2 == s32_ret)
    {
        static const char asz_bad[] = "bad content-length\n";

        st_resp.s32_status       = HTTP_STATUS_BAD_REQUEST;
        st_resp.psz_content_type = "text/plain";
        st_resp.pu8_body         = (const uint8_t *)asz_bad;
        st_resp.u32_body_len     = (uint32_t)(sizeof(asz_bad) - 1u);
        st_resp.b_keep_alive     = 0;
        (void)http_conn_send_response(pst_conn, &st_resp);
        return REQ_CLOSE;
    }

    if (u32_body_len > HTTP_SERVER_BODY_MAX)
    {
        static const char asz_big[] = "body too large\n";

        st_resp.s32_status       = HTTP_STATUS_PAYLOAD_TOO_LARGE;
        st_resp.psz_content_type = "text/plain";
        st_resp.pu8_body         = (const uint8_t *)asz_big;
        st_resp.u32_body_len     = (uint32_t)(sizeof(asz_big) - 1u);
        st_resp.b_keep_alive     = 0;
        (void)http_conn_send_response(pst_conn, &st_resp);
        return REQ_CLOSE;
    }

    b_keep = st_req.b_keep_alive;

    /* ---- ④ ★ Expect: 100-continue ----
     * curl 对 body > 1024 字节的 POST **默认**发这个头，然后等服务端回
     * `100 Continue` 才发 body。不回的话它会等 **1 秒**再硬发。
     * 我们的 offer 是 7.5 KB ⇒ 不处理的话每次 POST 白等 1 秒。
     *
     * ★ 只回 "100 Continue"，不是最终响应。之后正常读 body 再回最终响应。*/
    if (NULL != http_req_header(&st_req, "expect"))
    {
        static const char asz_cont[] = "HTTP/1.1 100 Continue\r\n\r\n";

        if (0 != http_conn_write(pst_conn, (const uint8_t *)asz_cont,
                                 (uint32_t)(sizeof(asz_cont) - 1u)))
        {
            return REQ_CLOSE;
        }
    }

    /* ---- ⑤ 按需分配 body 缓冲 ----
     * ★ 旧实现是**每连接常驻 128 KB**（24 连接 = 3 MB）。
     *   改成按 Content-Length 分配：典型 offer 7.5 KB。
     *   ⚠️ 上限仍是 HTTP_SERVER_BODY_MAX（已在上面拦过）。
     *
     * ★★★ 多分配 1 字节、且在末尾补 '\0' —— 这不是"以防万一"，是**契约**：
     *
     *   `handle_offer()` 把 body 强转成 `const char *` 交给 JSON 解析，
     *   而 JSON 解析（无论手写的 `strstr` 还是 cJSON 的 `cJSON_Parse`）
     *   **都要求以 '\0' 结尾**。不补就是堆越界读。
     *
     *   实测（ASan，读 body[len]）：
     *     ==ERROR: AddressSanitizer: heap-buffer-overflow
     *     READ of size 1 at 0x602000002080   ← 正好是"缓冲末尾 + 16"
     *
     *   ⚠️ 旧实现（每连接常驻 128 KB）**掩盖**了这个缺陷：
     *      `strstr` 扫过 7.5 KB 后进入"未初始化但仍在缓冲内"的区域，
     *      遇到某个 0 就停 —— 不越界，但结果是**随机的**。
     *      改成精确分配后，越界从"被掩盖"变成"必然发生"。
     *      ⇒ 重构把隐藏问题变成显性问题，这是好事，但必须一并修掉。*/
    if (u32_body_len > 0u)
    {
        /* ★★ 复用判据 = "现有容量够不够"，不是 "指针空不空"。
         *    见本函数头部的说明。
         *    ⚠️ 判据里的 +1 不能省：缓冲要装下 body **再加一个 '\0'**。*/
        if ((NULL == *ppu8_body) || ((u32_body_len + 1u) > *pu32_body_cap))
        {
            free(*ppu8_body);
            *ppu8_body     = (uint8_t *)malloc((size_t)u32_body_len + 1u);
            *pu32_body_cap = u32_body_len + 1u;

            if (NULL == *ppu8_body)
            {
                *pu32_body_cap = 0u;
                return REQ_CLOSE;
            }
        }

        if (0 != read_body(pst_conn, *ppu8_body, *pu32_body_cap, u32_body_len,
                           pu8_tail, u32_tail))
        {
            return REQ_CLOSE;
        }

        /* ★★★ 补 NUL。必须在 read_body **之后** —— 写在之前会被覆盖。*/
        (*ppu8_body)[u32_body_len] = '\0';

        st_req.pu8_body    = *ppu8_body;
        st_req.u32_body_len = u32_body_len;
    }
    else
    {
        st_req.pu8_body    = NULL;
        st_req.u32_body_len = 0u;
    }

    /* ---- ⑥ 路由 ----
     * ⚠️ router 会写入 st_req.ast_param[]，所以传非 const。*/
    s32_ret = http_router_match(pst_server->pst_router, &st_req, &st_resp);
    if (0 == s32_ret)
    {
        /* 命中。★ handler 可能没设 b_keep_alive，这里补上 */
        st_resp.b_keep_alive = b_keep;
        (void)http_conn_send_response(pst_conn, &st_resp);
        return (0 != b_keep) ? REQ_KEEP : REQ_CLOSE;
    }
    if (1 == s32_ret)
    {
        /* handler 自行处理了响应（流式），不再发 */
        return (0 != b_keep) ? REQ_KEEP : REQ_CLOSE;
    }

    /* ---- ⑦ 静态文件（仅 GET）---- */
    if (0 == strcmp(st_req.sz_method, "GET"))
    {
        if (0 == serve_static(pst_server, pst_conn, &st_req, b_keep))
        {
            return (0 != b_keep) ? REQ_KEEP : REQ_CLOSE;
        }
    }

    /* ---- ⑧ 404 ---- */
    {
        static const char asz_404[] = "not found\n";

        st_resp.s32_status       = HTTP_STATUS_NOT_FOUND;
        st_resp.psz_content_type = "text/plain";
        st_resp.pu8_body         = (const uint8_t *)asz_404;
        st_resp.u32_body_len     = (uint32_t)(sizeof(asz_404) - 1u);
        st_resp.b_keep_alive     = b_keep;
        (void)http_conn_send_response(pst_conn, &st_resp);
    }

    return (0 != b_keep) ? REQ_KEEP : REQ_CLOSE;
}

/* ============================ 连接线程 ============================ */

/**
 * @brief   连接线程的**唯一**退出点：计数递减 + 释放 fd 槽
 *
 * ★★ 为什么必须收敛成一个函数：
 *    `conn_thread` 有 3 个返回点（头部缓冲 malloc 失败、TLS 握手失败、
 *    正常结束）。第一版在三处各写了一遍 `u32_conns--`；
 *    加 `as32_conn_fd[]` 之后就得改三处，而**漏掉任何一处**的后果是：
 *      · u32_conns 不减 → stop/destroy 永远等不到 0 → 白等 10 秒
 *      · 槽不清 → 槽泄漏 → 24 次之后再也叫不醒任何连接
 *    “同一个动作写 N 遍”正是 UAF/泄漏的温床。收敛成一处后漏不了。
 *
 * @note    ⚠️ 必须在 `http_conn_close()` **之后**调用 ——
 *            若先清槽再 close，`stop()` 有可能在这一瞬完成遍历，
 *            拿到一个即将被 close 的 fd 去 shutdown。
 */
static void conn_release(http_server_t *pst_server, int32_t s32_fd)
{
    uint32_t u32_slot;

    (void)pthread_mutex_lock(&pst_server->st_lock);

    for (u32_slot = 0u; u32_slot < HTTP_SERVER_MAX_CONN; u32_slot++)
    {
        if (pst_server->as32_conn_fd[u32_slot] == s32_fd)
        {
            pst_server->as32_conn_fd[u32_slot] = -1;
            break;
        }
    }

    if (0u != pst_server->u32_conns)
    {
        pst_server->u32_conns--;
    }

    (void)pthread_mutex_unlock(&pst_server->st_lock);
}

static void *conn_thread(void *p_arg)
{
    conn_ctx_t   *pst_ctx    = (conn_ctx_t *)p_arg;
    http_server_t *pst_server = pst_ctx->pst_server;
    int32_t       s32_fd     = pst_ctx->s32_fd;
    http_conn_t   st_conn;
    char         *psz_hdr;
    uint8_t      *pu8_body = NULL;
    uint32_t      u32_body_cap = 0u;
    uint32_t      u32_loops = 0u;
    int32_t       b_alive = 1;

    free(pst_ctx);

    /* ★ 头部缓冲放堆而不是栈：16 KB 在 24 个线程上是 384 KB 栈，
     *   而线程栈默认 8 MB —— 放栈也不会爆，但堆更明确（也便于
     *   未来改成"每线程复用一个池"）。*/
    psz_hdr = (char *)malloc(HTTP_SERVER_HDR_MAX);
    if (NULL == psz_hdr)
    {
        (void)close(s32_fd);
        conn_release(pst_server, s32_fd);
        return NULL;
    }

    http_conn_init(&st_conn, s32_fd);

    /* ★★ 超时必须在 TLS 握手【之前】设 —— 握手是阻塞的，
     *    没有超时的话一个只连不发数据的客户端能永久占住线程。*/
    (void)http_conn_set_timeout(&st_conn, HTTP_SERVER_RECV_TIMEOUT_S);

    /* ---- TLS 握手 ---- */
    if (NULL != pst_server->p_fn_accept)
    {
        void *p_tls_ctx = pst_server->p_fn_accept(s32_fd,
                                                  pst_server->p_tls_user);

        if (NULL == p_tls_ctx)
        {
            /* ★ 不打日志刷屏：端口扫描器会持续触发。
             *   TLS 模块内部已经限流打过一次。*/
            http_conn_close(&st_conn);
            free(psz_hdr);
            conn_release(pst_server, s32_fd);
            return NULL;
        }

        http_conn_attach_tls(&st_conn, p_tls_ctx, pst_server->pst_tls_io);
    }

    /* ---- keep-alive 循环 ---- */
    while (0 != b_alive)
    {
        if (REQ_KEEP != handle_one(pst_server, &st_conn, psz_hdr, &pu8_body,
                                   &u32_body_cap))
        {
            b_alive = 0;
        }

        u32_loops++;
        if (u32_loops >= HTTP_SERVER_KEEPALIVE_MAX)
        {
            srv_log(pst_server, "keep-alive limit reached (%u requests)"
                                " - closing",
                    (unsigned)HTTP_SERVER_KEEPALIVE_MAX);
            b_alive = 0;
        }
    }

    free(pu8_body);
    http_conn_close(&st_conn);
    free(psz_hdr);

    conn_release(pst_server, s32_fd);

    return NULL;
}

/* ============================ accept 线程 ============================ */

static void *accept_thread(void *p_arg)
{
    http_server_t *pst_server = (http_server_t *)p_arg;

    while (0 != pst_server->s32_running)
    {
        struct sockaddr_in st_peer;
        socklen_t          st_peer_len = sizeof(st_peer);
        int32_t            s32_fd;
        pthread_t          st_thr;
        pthread_attr_t     st_attr;
        conn_ctx_t        *pst_ctx;

        s32_fd = accept(pst_server->s32_listen_fd,
                        (struct sockaddr *)&st_peer, &st_peer_len);
        if (s32_fd < 0)
        {
            if ((EINTR == errno) || (EAGAIN == errno))
            {
                continue;
            }
            if (0 == pst_server->s32_running)
            {
                break;      /* 正常停止：listen fd 被关 */
            }
            (void)usleep(20000);
            continue;
        }

        /* ---- 连接数上限 + 分配 fd 槽 ----
         * ★ 槽和 u32_conns 必须在**同一把锁**里一起分配：
         *   分成两次加锁的话，两个 accept 可能抢到同一个空槽。*/
        (void)pthread_mutex_lock(&pst_server->st_lock);
        if (pst_server->u32_conns >= HTTP_SERVER_MAX_CONN)
        {
            (void)pthread_mutex_unlock(&pst_server->st_lock);

            srv_log(pst_server, "!! connection limit reached (%u) -"
                                " rejecting new connection",
                    (unsigned)HTTP_SERVER_MAX_CONN);

            /* ★ 只有明文连接才能回一个**有意义**的 503 ——
             *   TLS 连接尚未握手，回明文响应对客户端就是垃圾数据。
             *   ⚠️ 这里**不做 TLS 握手**：已到上限，再握手只是多占 CPU。*/
            if (NULL == pst_server->p_fn_accept)
            {
                static const char asz_busy[] =
                    "HTTP/1.1 503 Service Unavailable\r\n"
                    "Content-Type: text/plain\r\n"
                    "Content-Length: 5\r\n"
                    "Connection: close\r\n"
                    "\r\n"
                    "busy\n";

                (void)send(s32_fd, asz_busy, sizeof(asz_busy) - 1u,
                           MSG_NOSIGNAL);
            }
            (void)close(s32_fd);
            continue;
        }
        pst_server->u32_conns++;

        /* ★ 占用一个 fd 槽，供 stop() 主动 shutdown */
        {
            uint32_t u32_slot;
            int32_t  b_got_slot = 0;

            for (u32_slot = 0u; u32_slot < HTTP_SERVER_MAX_CONN; u32_slot++)
            {
                if (pst_server->as32_conn_fd[u32_slot] < 0)
                {
                    pst_server->as32_conn_fd[u32_slot] = s32_fd;
                    b_got_slot = 1;
                    break;
                }
            }

            /* 理论上不会发生（u32_conns < MAX_CONN 时必有空槽）。
             * 防御性处理：拿不到槽就正常服务，只是 stop() 叫不醒它。*/
            if (0 == b_got_slot)
            {
                srv_log(pst_server,
                        "! no free fd slot (conns=%u) - this connection"
                        " cannot be woken by stop()",
                        (unsigned)pst_server->u32_conns);
            }
        }
        (void)pthread_mutex_unlock(&pst_server->st_lock);

        /* ---- 起连接线程 ---- */
        pst_ctx = (conn_ctx_t *)malloc(sizeof(*pst_ctx));
        if (NULL == pst_ctx)
        {
            (void)close(s32_fd);
            conn_release(pst_server, s32_fd);
            continue;
        }
        pst_ctx->pst_server = pst_server;
        pst_ctx->s32_fd     = s32_fd;

        (void)pthread_attr_init(&st_attr);
        (void)pthread_attr_setdetachstate(&st_attr, PTHREAD_CREATE_DETACHED);

        if (0 != pthread_create(&st_thr, &st_attr, conn_thread, pst_ctx))
        {
            free(pst_ctx);
            (void)close(s32_fd);
            conn_release(pst_server, s32_fd);
        }

        (void)pthread_attr_destroy(&st_attr);
    }

    return NULL;
}

/* ============================ 对外接口 ============================ */

http_server_t *http_server_create(const http_server_cfg_t *pst_cfg)
{
    http_server_t *pst_server;

    if (NULL == pst_cfg)
    {
        return NULL;
    }

    pst_server = (http_server_t *)calloc(1u, sizeof(*pst_server));
    if (NULL == pst_server)
    {
        return NULL;
    }

    pst_server->pst_router = http_router_create(8u);
    if (NULL == pst_server->pst_router)
    {
        free(pst_server);
        return NULL;
    }

    pst_server->u16_port      = pst_cfg->u16_port;
    pst_server->s32_listen_fd = -1;
    pst_server->fn_log        = pst_cfg->fn_log;
    pst_server->p_log_user    = pst_cfg->p_log_user;

    /* ★★ fd 槽必须显式初始化成 -1。
     *   `calloc` 出来是 **0**，而 0 是**合法的 fd**（stdin）——
     *   不初始化的话，`stop()` 会去 `shutdown(0, SHUT_RDWR)`，
     *   试图关掉进程自己的标准输入。
     *   更糟的是这会在"设备上找不到明显表现"的情况下
     *   静默破坏后续所有读 stdin 的逻辑。*/
    {
        uint32_t u32_i;

        for (u32_i = 0u; u32_i < HTTP_SERVER_MAX_CONN; u32_i++)
        {
            pst_server->as32_conn_fd[u32_i] = -1;
        }
    }

    if (NULL != pst_cfg->psz_static_dir)
    {
        (void)snprintf(pst_server->sz_static_dir,
                       sizeof(pst_server->sz_static_dir), "%s",
                       pst_cfg->psz_static_dir);
    }

    (void)pthread_mutex_init(&pst_server->st_lock, NULL);

    return pst_server;
}

int32_t http_server_add_route(http_server_t *pst_server, const char *psz_method,
                              const char *psz_pattern,
                              http_handler_fn fn_handle, void *p_user)
{
    if (NULL == pst_server)
    {
        return -1;
    }

    return http_router_add(pst_server->pst_router, psz_method, psz_pattern,
                           fn_handle, p_user);
}

int32_t http_server_enable_tls(http_server_t *pst_server,
                               void *(*p_fn_accept)(int32_t s32_fd,
                                                    void *p_user),
                               void *p_user,
                               const http_tls_io_t *pst_tls_io)
{
    if ((NULL == pst_server) || (NULL == p_fn_accept) ||
        (NULL == pst_tls_io))
    {
        return -1;
    }

    /* ⚠️ 必须在 start 之前：listen 之后再改会让
     *    "已建立连接走明文、新连接走 TLS"的状态混乱。*/
    if (0 != pst_server->s32_running)
    {
        srv_log(pst_server, "!! server already started - cannot enable TLS");
        return -2;
    }

    pst_server->p_fn_accept = p_fn_accept;
    pst_server->p_tls_user  = p_user;
    pst_server->pst_tls_io  = pst_tls_io;

    return 0;
}

int32_t http_server_start(http_server_t *pst_server)
{
    int32_t            s32_fd;
    int32_t            s32_one = 1;
    struct sockaddr_in st_addr;

    if (NULL == pst_server)
    {
        return -1;
    }
    if (0 != pst_server->s32_running)
    {
        return 0;
    }

    s32_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s32_fd < 0)
    {
        srv_log(pst_server, "socket() failed: %s", strerror(errno));
        return -1;
    }

    (void)setsockopt(s32_fd, SOL_SOCKET, SO_REUSEADDR, &s32_one,
                     sizeof(s32_one));

    (void)memset(&st_addr, 0, sizeof(st_addr));
    st_addr.sin_family      = AF_INET;
    st_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    st_addr.sin_port        = htons(pst_server->u16_port);

    if (0 != bind(s32_fd, (struct sockaddr *)&st_addr, sizeof(st_addr)))
    {
        srv_log(pst_server, "bind(:%u) failed: %s",
                (unsigned)pst_server->u16_port, strerror(errno));
        (void)close(s32_fd);
        return -1;
    }

    if (0 != listen(s32_fd, 8))
    {
        srv_log(pst_server, "listen() failed: %s", strerror(errno));
        (void)close(s32_fd);
        return -1;
    }

    pst_server->s32_listen_fd = s32_fd;
    pst_server->s32_running   = 1;

    if (0 != pthread_create(&pst_server->st_accept_thr, NULL, accept_thread,
                            pst_server))
    {
        srv_log(pst_server, "accept thread creation failed");
        (void)close(s32_fd);
        pst_server->s32_listen_fd = -1;
        pst_server->s32_running   = 0;
        return -1;
    }
    pst_server->s32_accept_started = 1;

    srv_log(pst_server, "listening on :%u (static=%s)",
            (unsigned)pst_server->u16_port,
            ('\0' != pst_server->sz_static_dir[0]) ? pst_server->sz_static_dir
                                                   : "(none)");

    return 0;
}

int32_t http_server_stop(http_server_t *pst_server)
{
    if (NULL == pst_server)
    {
        return -1;
    }

    if (0 == pst_server->s32_running)
    {
        return 0;
    }

    pst_server->s32_running = 0;

    /* ★ 先 shutdown 再 close：让阻塞在 accept 的线程立刻返回 */
    if (pst_server->s32_listen_fd >= 0)
    {
        (void)shutdown(pst_server->s32_listen_fd, SHUT_RDWR);
        (void)close(pst_server->s32_listen_fd);
        pst_server->s32_listen_fd = -1;
    }

    if (0 != pst_server->s32_accept_started)
    {
        (void)pthread_join(pst_server->st_accept_thr, NULL);
        pst_server->s32_accept_started = 0;
    }

    /* ══════════════════════════════════════════════════════════════════
     * ★★★ 叫醒所有**已建立**的连接线程
     *
     *   关掉 listen fd 只解决"不再有新连接"，对已经连着的连接毫无作用：
     *   它们正阻塞在 `recv()`，要等满 `HTTP_SERVER_RECV_TIMEOUT_S`（10 秒）
     *   才会醒来。而 `destroy()` 必须等它们退出才能 free（否则 UAF）。
     *
     *   ⇒ 主动 `shutdown(fd, SHUT_RDWR)`：`recv()` 立刻返回 0，
     *     连接线程看到"对端关闭"就正常走退出路径，通常几毫秒内完成。
     *
     *   ⚠️ 只 shutdown，**不 close** —— fd 的所有权仍归连接线程。
     *      两边都 close 会让 fd 号被提前释放并被新连接复用，
     *      于是旧线程可能 close 掉别人的 fd，这类 bug 极难定位。
     *
     *   ⚠️ TLS 连接同样适用：底层 socket 被 shutdown 后，
     *      `SSL_read` 会返回 0 或错误，`http_tls_read` 把它归成
     *      "对端关闭/出错"，连接线程照样正常退出。
     *
     *   ⚠️ 加锁遍历：`conn_release()` 会同时改这张表。
     *      锁只持有很短（24 个整数 + 24 次系统调用），不影响 accept。
     * ══════════════════════════════════════════════════════════════════ */
    {
        uint32_t u32_i;
        uint32_t u32_woken = 0u;

        (void)pthread_mutex_lock(&pst_server->st_lock);
        for (u32_i = 0u; u32_i < HTTP_SERVER_MAX_CONN; u32_i++)
        {
            if (pst_server->as32_conn_fd[u32_i] >= 0)
            {
                (void)shutdown(pst_server->as32_conn_fd[u32_i], SHUT_RDWR);
                u32_woken++;
            }
        }
        (void)pthread_mutex_unlock(&pst_server->st_lock);

        if (0u != u32_woken)
        {
            srv_log(pst_server, "stop: woke %u blocked connection(s)",
                    (unsigned)u32_woken);
        }
    }

    return 0;
}

void http_server_destroy(http_server_t *pst_server)
{
    uint32_t u32_waited_ms = 0u;

    if (NULL == pst_server)
    {
        return;
    }

    (void)http_server_stop(pst_server);

    /* ══════════════════════════════════════════════════════════════════
     * ★★★ 这里原来有一个**真实可触发的 use-after-free**，必须在 free 之前
     *      等所有连接线程退出。我第一版的注释写了"已知限制"就放过了，
     *      但推演一遍就知道它会在现场发生：
     *
     *   场景（每天都会出现）：
     *      ① 用户关掉浏览器页面 —— 但 TCP 连接是 keep-alive 的，
     *         **没有关闭**，服务端连接线程正阻塞在 recv()，
     *         带 `HTTP_SERVER_RECV_TIMEOUT_S`(10 秒) 的读超时。
     *      ② 此刻调用 stop() + destroy()（关服务 / 重启 /
     *         或者用户在网页上点了"停止推流"）。
     *      ③ destroy() 直接 `free(pst_server)`。
     *      ④ 最多 10 秒后连接线程 recv 超时返回 → 它要执行
     *         `pthread_mutex_lock(&pst_server->st_lock)` 来把
     *         `u32_conns--` —— **而那块内存已经 free 了**。
     *
     *    后果不是"偶尔崩"，而是"关机时有一定概率崩，且崩溃栈里
     *    出现的是 pthread_mutex_lock 而不是任何业务代码" ——
     *    这种栈会让人去怀疑 pthread 或者内存被踩，方向完全错。
     *
     * ★ 为什么选择"等 + 最坏情况故意泄漏"而不是引用计数：
     *   引用计数需要连接线程在**每一处**返回路径上都减引用，
     *   而 conn_thread 有 4 个 return 点（含 3 个错误分支）——
     *   漏一个就退回 UAF。等待方案只有一处，漏不了。
     *
     *   最坏情况（客户端死连、10 秒超时还没到）故意**不 free**：
     *   泄漏几百字节的服务器结构体，远好于随机崩溃。
     *   而且 destroy 只在进程退出 / 停止服务时调用，泄漏不会累积。
     * ══════════════════════════════════════════════════════════════════ */
    while (u32_waited_ms < (HTTP_SERVER_RECV_TIMEOUT_S * 1000u))
    {
        uint32_t u32_left;

        (void)pthread_mutex_lock(&pst_server->st_lock);
        u32_left = pst_server->u32_conns;
        (void)pthread_mutex_unlock(&pst_server->st_lock);

        if (0u == u32_left)
        {
            break;
        }

        (void)usleep(50000);    /* 50 ms */
        u32_waited_ms += 50u;
    }

    /* ★ 再确认一次（带锁读）。上面的循环退出只有两个原因：
     *   conns 归零、或者等满了超时。这里把"最终值"带锁取出来，
     *   避免用无锁读的过期值做决定。*/
    (void)pthread_mutex_lock(&pst_server->st_lock);
    {
        uint32_t u32_left = pst_server->u32_conns;

        (void)pthread_mutex_unlock(&pst_server->st_lock);

        if (0u != u32_left)
        {
            /* ★ 故意不 free：宁泄漏，不 UAF。
             *
             * ⚠️ 这一步之后**不能再碰路由表以外的任何字段** ——
             *    连接线程随时可能醒来并访问 st_lock / u32_conns。
             *    因为内存故意没释放，这些都是合法的写操作，
             *    所以这里其实仍然安全；但为了不给后来者埋坑，
             *    只做"销毁路由表"这一件与连接线程无关的事。
             *
             * ⚠️ 日志可能打不出来：`fn_log` 的回调是调用方提供的，
             *    而调用方可能已经释放了 `p_log_user`。本项目的
             *    `wrtc_bridge` 没有设日志回调（fn_log == NULL），
             *    所以 srv_log 会直接返回，不会 UAF。*/
            srv_log(pst_server,
                    "!! destroy with %u connection thread(s) still alive"
                    " (waited %u ms) - leaking this object on purpose"
                    " to avoid use-after-free",
                    (unsigned)u32_left, (unsigned)u32_waited_ms);

            if (NULL != pst_server->pst_router)
            {
                http_router_destroy(pst_server->pst_router);
                pst_server->pst_router = NULL;
            }

            return;     /* ← 不 free，也不销毁 mutex */
        }
    }

    if (NULL != pst_server->pst_router)
    {
        http_router_destroy(pst_server->pst_router);
        pst_server->pst_router = NULL;
    }

    (void)pthread_mutex_destroy(&pst_server->st_lock);
    free(pst_server);
}

uint64_t http_server_request_count(const http_server_t *pst_server)
{
    return (NULL != pst_server) ? pst_server->u64_requests : 0u;
}

uint32_t http_server_conn_count(const http_server_t *pst_server)
{
    return (NULL != pst_server) ? pst_server->u32_conns : 0u;
}

int32_t http_server_is_tls(const http_server_t *pst_server)
{
    return ((NULL != pst_server) && (NULL != pst_server->p_fn_accept)) ? 1 : 0;
}
