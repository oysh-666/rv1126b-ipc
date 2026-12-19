/**
 * @file    http_server.h
 * @brief   极简 HTTP/1.1 服务端（accept 循环 + 每连接线程）
 * @author  oysh
 * @date    2026-11-01
 *
 * @par 与旧版 `wrtc_http` 的差别
 * | 项 | 旧 | 新 |
 * |---|---|---|
 * | 请求解析 | 12 参数函数，揉进 socket 读 | `http_req_parse_head()` 纯函数 |
 * | 路由 | `strcmp` 精确匹配 | `:param` + 查询串 |
 * | 响应 | 处理器返回 `malloc` 的缓冲 | `http_resp_t`，可指栈 |
 * | 连接 | **写死** `Connection: close` | keep-alive 循环 |
 * | body 缓冲 | 每连接常驻 128 KB | 按 Content-Length 按需分配 |
 * | `Expect: 100-continue` | 未处理（curl 白等 1 秒） | 已处理 |
 * | TLS | 硬依赖 `wrtc_tls` | 函数指针注入 |
 *
 * @par 线程模型（**没有改**，这是刻意的）
 * thread-per-connection。24 个连接上限，每连接约 16 KB 栈。
 *
 * 为什么不改 epoll：
 *   · 连接数上限 24，线程模型的调度开销可忽略；
 *   · 处理器里有**阻塞操作**（`create-answer` + 等 ICE 收集，实测 ~600ms）。
 *     epoll 下这种阻塞会卡住整个事件循环 —— 要么全改异步状态机，
 *     要么给每个慢请求再开线程。后者等于退回线程模型，还多了一层复杂度。
 *   ⇒ 保持线程模型。**这不是保守，是因为工作负载本来就不适合 epoll**。
 *
 * @par 硬约束（不许为了"通用"让步）
 *   · 单请求 body ≤ `HTTP_SERVER_BODY_MAX`（128 KB）
 *   · 并发 ≤ `HTTP_SERVER_MAX_CONN`（24）
 *   · 每连接读超时 10 秒（否则半个连接能永久占住线程）
 *   · keep-alive 最多复用 `HTTP_SERVER_KEEPALIVE_MAX` 次，
 *     之后主动关（防止一个连接永久占用）
 */

#ifndef HTTP_SERVER_H_
#define HTTP_SERVER_H_

#include <stdint.h>

#include "lib/net/http/http_conn.h"
#include "lib/net/http/http_request.h"
#include "lib/net/http/http_response.h"
#include "lib/net/http/http_router.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================ 容量常量 ============================ */

/** 请求头缓冲（够放 Cookie 很多的浏览器请求）*/
#define HTTP_SERVER_HDR_MAX         (16384u)

/** 单请求 body 上限。★ 实际最大的 body 是 7.5 KB 的 SDP offer。
 *  128 KB 是**防御上限**，不是典型值 —— 现在按需分配，
 *  只有真的来了大 body 才占这么多内存。*/
#define HTTP_SERVER_BODY_MAX        (131072u)

/** 并发连接上限（超出直接 503 或关闭）*/
#define HTTP_SERVER_MAX_CONN        (24u)

/** 每连接读写超时（秒）*/
#define HTTP_SERVER_RECV_TIMEOUT_S  (10u)

/** keep-alive 最多复用次数。
 *  ★ 为什么要有上限：一个客户端可以无限复用同一条连接，
 *    长期占住一个线程名额。2048 次 ≈ 浏览器连续用几分钟。*/
#define HTTP_SERVER_KEEPALIVE_MAX   (2048u)

/** 静态文件根目录路径缓冲 */
#define HTTP_SERVER_ROOT_MAX        (256u)

/* ============================ 类型 ============================ */

typedef struct http_server_t http_server_t;

/** 日志回调（可空）*/
typedef void (*http_server_log_fn)(void *p_user, const char *psz_msg);

/**
 * @brief   服务端配置
 *
 * ★ 用结构体而不是 6 个参数，理由与 `http_req_t` 相同：
 *   加一项不用改所有调用点。
 */
typedef struct
{
    uint16_t            u16_port;
    const char         *psz_static_dir;   /**< NULL = 不提供静态文件 */
    http_server_log_fn  fn_log;           /**< 可空 */
    void               *p_log_user;
} http_server_cfg_t;

/**
 * @brief   创建服务端（不监听）
 * @return  NULL: 失败
 */
http_server_t *http_server_create(const http_server_cfg_t *pst_cfg);

/**
 * @brief   注册一条路由
 * @return   0  成功
 * @return  -2  与新路由结构冲突（见 `http_router_add`）
 * @return  其它 非 0 失败
 */
int32_t http_server_add_route(http_server_t *pst_server, const char *psz_method,
                              const char *psz_pattern,
                              http_handler_fn fn_handle, void *p_user);

/**
 * @brief   启用 HTTPS（**必须在 start 之前**）
 *
 * @param   p_fn_accept  "接受一个 TLS 连接" 的工厂函数。
 *                       签名：`void *(*)(int32_t fd, void *p_user)`，
 *                       返回 TLS 会话上下文（NULL = 握手失败）；
 *                       同时把 `pst_tls_io` 填好。
 * @param   p_user       传给工厂函数的用户指针（通常是 TLS 配置对象）
 * @param   pst_tls_io   三个函数指针（read/write/close）
 *
 * @return  0  成功; 非 0 失败
 *
 * @note    ★★ 为什么用工厂函数而不是直接传 `wrtc_tls_t*`：
 *            这样 `lib/net/http/` **完全不 include OpenSSL**。
 *            测试时传一个 memory 实现就能跑 HTTPS 路径，
 *            不必生成真证书。
 *
 * @note    ⚠️ 必须在 start 之前调用。start 之后再改会让
 *            "已建立连接走明文、新连接走 TLS"的状态混乱。
 */
int32_t http_server_enable_tls(http_server_t *pst_server,
                               void *(*p_fn_accept)(int32_t s32_fd,
                                                    void *p_user),
                               void *p_user,
                               const http_tls_io_t *pst_tls_io);

/** 启动监听（起 accept 线程）*/
int32_t http_server_start(http_server_t *pst_server);

/** 停止（关闭 listen fd + join accept 线程；活跃连接自行超时退出）*/
int32_t http_server_stop(http_server_t *pst_server);

/** 销毁（会先 stop）*/
void http_server_destroy(http_server_t *pst_server);

/** 累计请求数（诊断）*/
uint64_t http_server_request_count(const http_server_t *pst_server);

/** 当前活跃连接数（诊断）*/
uint32_t http_server_conn_count(const http_server_t *pst_server);

/** 是否已启用 TLS */
int32_t http_server_is_tls(const http_server_t *pst_server);

#ifdef __cplusplus
}
#endif

#endif /* HTTP_SERVER_H_ */
