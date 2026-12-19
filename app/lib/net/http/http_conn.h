/**
 * @file    http_conn.h
 * @brief   一条连接的传输抽象（明文 socket / TLS 统一）
 * @author  oysh
 * @date    2026-11-01
 *
 * @par 为什么需要这一层
 * 旧实现的注释写得很清楚，这个抽象是**踩出来的**：
 *
 *     发送有 3 处、接收有 2 处，分散写 `if (tls) SSL_write else send`
 *     必然漏一处 —— 而漏掉的那处会表现为"HTTPS 下某个响应卡住/空响应"，
 *     极难查（因为其它路径都正常）。
 *     集中在 conn_send/conn_recv 里就只可能错一次。
 *
 * @par 但它比旧实现多走了一步：TLS 通过**函数指针表**注入
 * 旧的 `http_conn_t` 直接持有 `wrtc_tls_conn_t`，于是 HTTP 层
 * **硬依赖** OpenSSL 与 wrtc_tls。
 *
 * 现在改成：
 *
 *     http_conn_t { fd, p_tls_io, p_tls, p_user }
 *     http_tls_io_t { read / write / close }   ← 三个函数指针
 *
 * ⇒ `lib/net/http/` 里**一行 OpenSSL 都没有**。
 *   要测 HTTP 层就传 NULL（明文）；要跑 HTTPS 就把 TLS 实现注进来。
 *
 * 这不只是"解耦好看" —— 它让连接层可以**用内存管道测**：
 * 造一个 fake tls_io 把数据往缓冲里读写，不用真的开 socket。
 */

#ifndef HTTP_CONN_H_
#define HTTP_CONN_H_

#include <stdint.h>

#include "lib/net/http/http_response.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================ TLS 注入接口 ============================ */

/**
 * @brief   TLS 层的三个操作（明文时整个表为 NULL）
 *
 * @note    语义必须与 POSIX `read`/`write` 对齐：
 *            · 返回 > 0：实际字节数
 *            · 返回 0：对端**干净关闭**（★ 不是错误）
 *            · 返回 < 0：出错（errno 由实现设置）
 *
 *          ⚠️ `read` 返回 0 必须是"对端关闭"而不是"暂时没数据" ——
 *             HTTP 的 keep-alive 循环靠这个判断何时退出。
 *             OpenSSL 的 SSL_read 返回 0 时要用 SSL_get_error 区分，
 *             已有的 `http_tls_read()` 已经处理过这件事。
 *
 * @note    ★ 用**具名** struct 而不是匿名 typedef：
 *            具名才能前向声明。`http_tls.h` 里的
 *            `http_tls_default_io()` 返回 `const struct http_tls_io *` ——
 *            那个文件**不能** include 本文件（会绕成循环：
 *            http_conn.h → http_tls.h → http_conn.h）。
 */
struct http_tls_io
{
    /** 读：>0 字节数 / 0 对端关闭 / <0 出错 */
    int32_t (*read_fn)(void *p_ctx, uint8_t *pu8_buf, uint32_t u32_cap);
    /** 写：>0 字节数 / <0 出错（**必须处理短写**，见 http_conn_write）*/
    int32_t (*write_fn)(void *p_ctx, const uint8_t *pu8_data, uint32_t u32_len);
    /** 关闭 TLS 会话（不关 fd —— fd 由连接层自己关）*/
    void    (*close_fn)(void *p_ctx);
};

typedef struct http_tls_io http_tls_io_t;

/* ============================ 连接 ============================ */

/**
 * @brief   一条连接
 *
 * ⚠️ 生命周期由 `http_server` 的连接线程持有，本结构在栈上即可：
 *       `http_conn_t st_conn; http_conn_init(&st_conn, fd);`
 *    它持有**资源**（fd、TLS 会话）但不拥有自身内存。
 */
typedef struct
{
    int32_t           s32_fd;
    const http_tls_io_t *pst_tls_io;   /**< NULL = 明文连接 */
    void             *p_tls_ctx;       /**< 交给 tls_io 的上下文 */
    int32_t           b_open;
} http_conn_t;

/**
 * @brief   初始化一条明文连接
 * @param   pst_conn  待初始化（会被清零）
 * @param   s32_fd    已 connected 的 socket
 */
void http_conn_init(http_conn_t *pst_conn, int32_t s32_fd);

/**
 * @brief   挂上 TLS 层
 * @param   p_tls_ctx   传给 read/write/close 的上下文
 * @param   pst_tls_io  三个函数指针（**不得为 NULL**）
 *
 * @note    ★ 由调用方在**握手成功之后**才调用。握手本身
 *            不在这里做 —— 那是 TLS 模块的事，而且握手失败时
 *            我们只想关掉连接，不想走正常的收发路径。
 */
void http_conn_attach_tls(http_conn_t *pst_conn, void *p_tls_ctx,
                          const http_tls_io_t *pst_tls_io);

/**
 * @brief   从连接读（语义同 recv）
 * @return  >0 字节数 / 0 对端关闭 / <0 出错
 */
int32_t http_conn_read(http_conn_t *pst_conn, uint8_t *pu8_buf,
                       uint32_t u32_cap);

/**
 * @brief   往连接写**全部**字节（内部处理短写）
 * @return  0: 全部写完; -1: 出错（含超时）
 *
 * @note    ★★ 不能只 `write()` 一次就认为发完了：
 *            大响应（7.5 KB 的 SDP answer）在 TCP 缓冲紧张时必然短写。
 *            归档前"Content-Length 与实际不符"那类问题，
 *            一部分就是只写了一次。
 *          ★ TLS 下同理：SSL_write 也可能短写（虽然少见）。
 */
int32_t http_conn_write(http_conn_t *pst_conn, const uint8_t *pu8_data,
                        uint32_t u32_len);

/**
 * @brief   关闭连接（先 TLS 后 fd）
 *
 * @note    ★★ 顺序不能反：
 *            先 `close(fd)` 再 `tls_close()`，那个关闭动作会往
 *            **已失效的 fd** 写 close_notify。
 *            轻则 errno=EBADF 刷日志；重则 fd 号已被别的连接复用，
 *            把 close_notify 写到**别人的连接**上。
 *            fd 复用在高并发下是真实存在的，不能侥幸。
 *
 * @note    幂等：重复调用安全。
 */
void http_conn_close(http_conn_t *pst_conn);

/**
 * @brief   设置读写超时（秒）
 * @return  0: 成功; -1: 失败
 *
 * @note    ★ 必须在 **TLS 握手之前** 设好：
 *            TLS 握手是阻塞的，没有超时的话，一个只连不发数据的
 *            客户端（端口扫描器、探活脚本）会把线程永久占住 ——
 *            连接数涨满后整个服务就"卡死"（表现为新页面打不开）。
 *            这类"资源被静默占满"极难查，必须在结构上设防。
 */
int32_t http_conn_set_timeout(http_conn_t *pst_conn, uint32_t u32_sec);

/**
 * @brief   发一个响应（头部 + 正文）
 * @param   pst_conn   连接
 * @param   pst_resp   响应描述（头部由 `http_resp_build` 序列化）
 * @return  0: 成功; -1: 失败
 *
 * @note    头部与正文**分两次写** —— 正文可能是大文件（静态文件可达 4MB），
 *          不该为了“一次写完”把它复制到临时缓冲。
 */
int32_t http_conn_send_response(http_conn_t *pst_conn,
                                const http_resp_t *pst_resp);

#ifdef __cplusplus
}
#endif

#endif /* HTTP_CONN_H_ */
