/**
 * @file    http_conn.c
 * @brief   一条连接的传输抽象（实现）
 * @author  oysh
 * @date    2026-11-01
 *
 * 设计理由（为什么用函数指针注入 TLS、为什么关闭顺序不能反）见 http_conn.h。
 */

#define _GNU_SOURCE

#include "lib/net/http/http_conn.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

/* ============================ 内部 ============================ */

/**
 * @brief   底层读（明文/TLS 统一入口）
 *
 * ★★ 这是"只可能错一次"的那一处 —— 所有读取都走这里。
 */
static int32_t conn_read_raw(http_conn_t *pst_conn, uint8_t *pu8_buf,
                             uint32_t u32_cap)
{
    if (NULL != pst_conn->pst_tls_io)
    {
        return pst_conn->pst_tls_io->read_fn(pst_conn->p_tls_ctx, pu8_buf,
                                             u32_cap);
    }

    return (int32_t)recv(pst_conn->s32_fd, pu8_buf, (size_t)u32_cap, 0);
}

/**
 * @brief   底层写（明文/TLS 统一入口）
 */
static int32_t conn_write_raw(http_conn_t *pst_conn, const uint8_t *pu8_data,
                              uint32_t u32_len)
{
    if (NULL != pst_conn->pst_tls_io)
    {
        return pst_conn->pst_tls_io->write_fn(pst_conn->p_tls_ctx, pu8_data,
                                              u32_len);
    }

    /* ★ MSG_NOSIGNAL：对端已关闭时不要用 SIGPIPE 杀掉整个进程。
     *   多线程服务里收到 SIGPIPE 会让整个进程死掉 —— 一个走掉的
     *   浏览器就足以让摄像头停止工作。*/
    return (int32_t)send(pst_conn->s32_fd, pu8_data, (size_t)u32_len,
                         MSG_NOSIGNAL);
}

/* ============================ 对外接口 ============================ */

void http_conn_init(http_conn_t *pst_conn, int32_t s32_fd)
{
    if (NULL == pst_conn)
    {
        return;
    }

    (void)memset(pst_conn, 0, sizeof(*pst_conn));
    pst_conn->s32_fd    = s32_fd;
    pst_conn->pst_tls_io = NULL;
    pst_conn->p_tls_ctx  = NULL;
    pst_conn->b_open     = 1;
}

void http_conn_attach_tls(http_conn_t *pst_conn, void *p_tls_ctx,
                          const http_tls_io_t *pst_tls_io)
{
    if ((NULL == pst_conn) || (NULL == pst_tls_io))
    {
        return;
    }

    /* ★ 三个函数指针必须全部非空：缺一个会在运行期空指针崩溃，
     *   而崩溃点在"某个特定分支"上，极难复现。*/
    if ((NULL == pst_tls_io->read_fn) || (NULL == pst_tls_io->write_fn) ||
        (NULL == pst_tls_io->close_fn))
    {
        return;
    }

    pst_conn->pst_tls_io = pst_tls_io;
    pst_conn->p_tls_ctx  = p_tls_ctx;
}

int32_t http_conn_read(http_conn_t *pst_conn, uint8_t *pu8_buf,
                       uint32_t u32_cap)
{
    if ((NULL == pst_conn) || (NULL == pu8_buf) || (0u == u32_cap) ||
        (0 == pst_conn->b_open))
    {
        return -1;
    }

    return conn_read_raw(pst_conn, pu8_buf, u32_cap);
}

int32_t http_conn_write(http_conn_t *pst_conn, const uint8_t *pu8_data,
                        uint32_t u32_len)
{
    uint32_t u32_sent = 0u;

    if ((NULL == pst_conn) || (0 == pst_conn->b_open))
    {
        return -1;
    }
    if ((0u == u32_len) || (NULL == pu8_data))
    {
        return 0;       /* 没东西要写也算成功 */
    }

    /* ★★ 循环直到写完 —— 短写是常态，不是异常 */
    while (u32_sent < u32_len)
    {
        int32_t s32_n = conn_write_raw(pst_conn, pu8_data + u32_sent,
                                       u32_len - u32_sent);

        if (s32_n > 0)
        {
            u32_sent += (uint32_t)s32_n;
            continue;
        }

        if ((s32_n < 0) && (EINTR == errno))
        {
            continue;   /* 被信号打断：重试 */
        }

        return -1;      /* 对端关闭 / 超时 / 出错 */
    }

    return 0;
}

void http_conn_close(http_conn_t *pst_conn)
{
    if (NULL == pst_conn)
    {
        return;
    }

    if (0 == pst_conn->b_open)
    {
        return;         /* 幂等 */
    }

    /* ★★ 顺序：先关 TLS 层，再关 fd。
     *    反过来的话 TLS 关闭动作会往一个已失效的 fd 写 close_notify ——
     *    fd 号可能已被别的连接复用，close_notify 就写到别人连接上了。*/
    if ((NULL != pst_conn->pst_tls_io) && (NULL != pst_conn->pst_tls_io->close_fn))
    {
        pst_conn->pst_tls_io->close_fn(pst_conn->p_tls_ctx);
    }
    pst_conn->pst_tls_io = NULL;
    pst_conn->p_tls_ctx  = NULL;

    if (pst_conn->s32_fd >= 0)
    {
        /* ★ 先 shutdown 再 close：让另一端的 recv 立刻收到 EOF，
         *   而不是等我们这边 close 后它才发现。*/
        (void)shutdown(pst_conn->s32_fd, SHUT_RDWR);
        (void)close(pst_conn->s32_fd);
        pst_conn->s32_fd = -1;
    }

    pst_conn->b_open = 0;
}

int32_t http_conn_set_timeout(http_conn_t *pst_conn, uint32_t u32_sec)
{
    struct timeval st_tv;

    if ((NULL == pst_conn) || (pst_conn->s32_fd < 0))
    {
        return -1;
    }

    st_tv.tv_sec  = (time_t)u32_sec;
    st_tv.tv_usec = 0;

    if (0 != setsockopt(pst_conn->s32_fd, SOL_SOCKET, SO_RCVTIMEO, &st_tv,
                        sizeof(st_tv)))
    {
        return -1;
    }
    if (0 != setsockopt(pst_conn->s32_fd, SOL_SOCKET, SO_SNDTIMEO, &st_tv,
                        sizeof(st_tv)))
    {
        return -1;
    }

    return 0;
}

int32_t http_conn_send_response(http_conn_t *pst_conn,
                                const http_resp_t *pst_resp)
{
    char     asz_hdr[HTTP_RESP_HDR_MAX];
    uint32_t u32_hdr_len = 0u;
    int32_t  s32_ret     = 0;

    if ((NULL == pst_conn) || (NULL == pst_resp))
    {
        return -1;
    }

    /*
     * ★★ 关于 `b_own_body` 的释放位置：
     *
     *   不能"成功就 free、失败就 return" —— 那样发送失败时
     *   调用方（handler）已经返回、不再持有指针，就**永久泄漏**。
     *   所有权一旦转进来，不管发没发出去都由本函数善后。
     *
     * ⚠️ 但也不能直接在中间 free —— body 在下面还要用。
     *    ⇒ 统一走末尾的 `release` 标签。
     */
    if (0 != http_resp_build(pst_resp, asz_hdr, sizeof(asz_hdr), &u32_hdr_len))
    {
        s32_ret = -1;
        goto release;
    }

    if (0 != http_conn_write(pst_conn, (const uint8_t *)asz_hdr, u32_hdr_len))
    {
        s32_ret = -1;
        goto release;
    }

    if ((pst_resp->u32_body_len > 0u) && (NULL != pst_resp->pu8_body))
    {
        if (0 != http_conn_write(pst_conn, pst_resp->pu8_body,
                                 pst_resp->u32_body_len))
        {
            s32_ret = -1;
            goto release;
        }
    }

release:
    /*
     * ★ 只在 `b_own_body` 为真时 free —— 默认是 0，
     *   所以"指向栈缓冲"的常见情形完全不受影响。
     *
     * ⚠️ `pu8_body` 是 const 指针，free 需要 cast。这不是在破坏
     *    const 正确性：`b_own_body == 1` 本身就是"这内存归你"的
     *    契约声明，调用方承诺它不是真正的只读内存。
     */
    if (0 != pst_resp->b_own_body)
    {
        free((void *)pst_resp->pu8_body);
    }

    return s32_ret;
}
