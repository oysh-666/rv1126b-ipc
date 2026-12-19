/**
 * @file    http_response.h
 * @brief   HTTP/1.1 响应构造（纯函数，宿主机可单测）
 * @author  oysh
 * @date    2026-11-01
 *
 * @par 为什么把它从 socket 里拆出来
 * 旧实现是一步做完的：
 *
 *     static int32_t send_response(http_conn_t *conn, int32_t code,
 *                                  const char *reason, const char *type,
 *                                  const uint8_t *body, uint32_t len);
 *
 * 后果有两条：
 *   ① 想验证"Content-Length 是否等于实际正文长度"，只能真的发出去再抓包；
 *   ② 头部里 `Connection: close` 是**写死**的，于是 keep-alive 做不了。
 *
 * ⇒ 拆成：`build()` 纯函数生成字节 → 调用方 `conn_write()`。
 *    keep-alive 变成 `pst_resp->b_keep_alive` 一个字段。
 *
 * @par 关于 Content-Length 的唯一真相
 * 归档前的问题 #17 是"声称的长度与实际写出的字节数来自两个不同常量"。
 * 本模块**结构上不可能**犯：头部里的数字和正文长度都取自
 * `pst_resp->u32_body_len`，只有一个来源。
 */

#ifndef HTTP_RESPONSE_H_
#define HTTP_RESPONSE_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 响应头部缓冲建议大小。
 *  ★ 够用：状态行 + Content-Type + Content-Length + 少量扩展头。
 *    不含 body —— body 由调用方单独写（可以是大文件，不该复制一遍）。*/
#define HTTP_RESP_HDR_MAX   (512u)

/** 常见状态码 */
typedef enum
{
    HTTP_STATUS_OK                = 200,
    HTTP_STATUS_NO_CONTENT        = 204,
    HTTP_STATUS_BAD_REQUEST       = 400,
    HTTP_STATUS_NOT_FOUND         = 404,
    HTTP_STATUS_METHOD_NOT_ALLOWED = 405,
    HTTP_STATUS_PAYLOAD_TOO_LARGE = 413,
    HTTP_STATUS_INTERNAL_ERROR    = 500,
    HTTP_STATUS_NOT_IMPLEMENTED   = 501,
    HTTP_STATUS_UNAVAILABLE       = 503
} http_status_t;

/**
 * @brief   一个待发送的响应（描述，不是字节）
 *
 * ⚠️ 默认情况下 `pu8_body` **不拥有内存** —— 调用方负责其生命周期。
 *    这样 handler 可以直接指到自己栈上的缓冲，不必为了“迎合接口”
 *    去 malloc 一次再让库 free（旧接口就是这么要求的，很别扭）。
 *
 * ★ 但“完全不支持托管”也会出问题，见 `b_own_body`。
 */
typedef struct
{
    int32_t        s32_status;        /**< 0 = 当成 200 */
    const char    *psz_content_type;  /**< NULL = application/octet-stream */
    const uint8_t *pu8_body;          /**< 可为 NULL（长度须为 0）*/
    uint32_t       u32_body_len;
    int32_t        b_keep_alive;      /**< 1 = 复用连接 */

    /**
     * @brief 1 = 发送完成后由 `http_conn_send_response()` 执行
     *        `free((void *)pu8_body)`
     *
     * @par 为什么需要这个字段（不是“为了兼容旧接口”的倒退）
     * 大响应的 body 必须**堆分配**：
     *   · answer SDP 约 7.5 KB，JSON body 拼完 8 KB 上下
     *   · 静态文件最大 4 MB
     * 这些都不适合放栈上。而“谁分配谁释放”在**跨层**时就断了：
     * 分配发生在 handler（wrtc_bridge.c），释放必须在发送之后
     * （http_conn.c）—— 中间隔着 http_server.c。
     *
     * 没有这个字段时只有两种选择，都不行：
     *   ① handler 自己 free → 是在发送**之前** free，悬垂指针
     *   ② 每处发送成功后手工 free → 有 N 处发送就有 N 个遗漏点，
     *      而且“发送失败”分支上必然会漏
     *
     * ⇒ 用一个显式字段把“所有权转移”写进**类型**里。默认 0（不托管）
     *   保证“栈缓冲”这个常见情形不需要额外动作。
     *
     * @note ⚠️ 置为 1 时 `pu8_body` 必须是 `malloc`/`calloc`/`strdup`
     *          分配的**非 const 内存**。用栈地址或字符串字面量会立刻崩溃。
     * @note ★ 即使 `http_conn_send_response()` 发送失败，也会 free ——
     *          “所有权已经转出去了”就该由接收方善后。
     */
    int32_t        b_own_body;
} http_resp_t;

/**
 * @brief   把响应状态码翻译成 reason phrase
 * @return  静态字符串（不要 free）；未知状态码返回 "Unknown"
 */
const char *http_status_reason(int32_t s32_status);

/**
 * @brief   构造响应头部字节（状态行 + 各头部 + 空行）
 *
 * @param   pst_resp  响应描述
 * @param   psz_out   【出】输出缓冲（**不写 '\0' 依赖**，按返回长度用）
 * @param   u32_cap   缓冲容量
 * @param   pu32_len  【出】实际写入的字节数
 *
 * @return   0  成功
 * @return  -1  参数非法或缓冲不足
 *
 * @note    ★ 纯函数：不碰 socket、不 malloc、不写日志。
 *          ⇒ 单测可以直接验证"Content-Length 恰好等于正文长度"。
 *
 * @note    ★★ 本函数**不校验** `pu8_body` 与 `u32_body_len` 的配对，
 *            因为"长度为 0 + body 非 NULL"是合法的（空响应体）。
 *            但反过来"长度为非 0 + body 为 NULL"会生成一个
 *            声称有正文却没有的响应 —— 调用方必须自己保证。
 *            这里返回 -1 拦住它，避免发出一个客户端会一直等待的响应。
 */
int32_t http_resp_build(const http_resp_t *pst_resp, char *psz_out,
                        uint32_t u32_cap, uint32_t *pu32_len);

#ifdef __cplusplus
}
#endif

#endif /* HTTP_RESPONSE_H_ */
