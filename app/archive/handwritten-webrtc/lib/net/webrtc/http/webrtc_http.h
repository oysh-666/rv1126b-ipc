/**
 * @file    webrtc_http.h
 * @brief   极简 HTTP 信令服务（关卡 6）—— 两个路由，够用就行
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== 为什么不用现成的 HTTP 库 ====================
 *
 *   只需要 2 个路由：
 *     POST /api/webrtc/offer     浏览器提交 offer，拿回 answer
 *     GET  /api/webrtc/status    查询会话状态（排障用）
 *
 *   为此引入 libmicrohttpd / mongoose / civetweb 都不划算 ——
 *   几百行就能搞定，而且能完全掌控错误信息（排障时这点很值钱）。
 *
 *   另外还有两个现实考虑：
 *     · 板子是 aarch64 + 极简 rootfs，多加一个库就多一份依赖
 *     · 面试场景下"自己写 HTTP 解析"是加分项（虽然简单，但要能讲清）
 *
 * ==================== ⚠️ 这是【调试用】服务，不是生产 Web 服务 ====================
 *
 *   只支持：
 *     · HTTP/1.1 的 POST / GET
 *     · Content-Length 定长 body（不支持 chunked）
 *     · 单线程 accept（够用：一条 offer 几毫秒就处理完）
 *
 *   不支持（也不需要）：
 *     · HTTPS（信令走局域网，且 SDP 本身不是秘密；
 *       WebRTC 的媒体是 DTLS 加密的 —— 那才是重点）
 *     · keep-alive（每个请求一个连接，WebRTC 信令本来就这么用）
 *     · 分块编码 / 大文件上传
 *
 * ==================== 浏览器为什么能跨域访问 ====================
 *
 *   页面的 URI 与信令服务器不同源（页可能是 file:// 或另一个端口），
 *   所以必须回 CORS 头，否则浏览器的 fetch 会被 CORS 拦下：
 *
 *     Access-Control-Allow-Origin: *
 *     Access-Control-Allow-Headers: Content-Type
 *     Access-Control-Allow-Methods: POST, GET, OPTIONS
 *
 *   ★ 还要处理 OPTIONS 预检（preflight）—— 浏览器对
 *     Content-Type: application/json 的 POST 会先发一个 OPTIONS。
 *     不处理它 → 预检失败 → 真正的 POST 根本不会发出去。
 */

#ifndef WEBRTC_HTTP_H_
#define WEBRTC_HTTP_H_

#include <stdint.h>

#include "webrtc_session.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* ★ 前向声明 —— 避免头文件互相包含（webrtc_server.h 也 include 了
 *   webrtc_session.h，这里是单向依赖：http → server）*/
typedef struct webrtc_server_t webrtc_server_t;

/* ============================ 常量 ============================ */

/** 默认信令端口。★ 避开 554(RTSP) / 8554 / 8889(MediaMTX) 等常用端口 */
#define WEBRTC_HTTP_DEFAULT_PORT    (8080u)

/** 请求体上限（offer SDP 实测约 1~2 KB，留富余防 DoS）*/
/** ⚠️⚠️ HTTP 内部缓冲的尺寸 —— **不要为了"支持更大的静态文件"而改这个值！**
 *
 * ★★ 这是一个**踩过坑**的常量，两个用途必须分开（关卡 10 实测）：
 *
 * 【用途 A：内部缓冲】`WEBRTC_HTTP_MAX_BODY`
 *   · 请求体上限（offer SDP，实测约 7KB）
 *   · 被用作**栈/静态数组**的尺寸：
 *       webrtc_http.c:457   char asz_tmp[]           ← 栈
 *       webrtc_http.c:1353  uint8_t au8_resp[]       ← 栈（★ 危险！）
 *       webrtc_http.c:622   static char asz_body[]   ← 静态
 *   · ⚠️ 我把这个值从 32KB 改到 64KB 时，`au8_resp` 从 36KB 变成 **68KB**，
 *     而 `asz_tmp` 也变成 68KB —— **同一条 HTTP 处理路径上两个 68KB 栈数组**
 *     → **栈溢出** → 进程被信号杀死 → 浏览器侧表现为
 *       `ERR_CONNECTION_RESET`，而 `GET /api/webrtc/status` 仍正常
 *       （★ 症状取决于哪个缓冲被撞，极具迷惑性）
 *
 * 【用途 B：静态文件大小上限】`WEBRTC_HTTP_STATIC_MAX_BYTES`
 *   · 单独一个常量，**只用于 `serve_static()` 的 size 检查**
 *   · 与上面那些栈数组**无关** —— 静态文件是 malloc 出来的
 *     （见 serve_static：`malloc(st_size + 1)`），不需要栈空间
 *
 * ★★ 教训：**一个常量被用在不同性质的地方（栈缓冲尺寸 / 资源上限）时，
 *     改它会同时改动"内存布局"和"业务上限"** ——
 *     而前者是隐蔽的、致命的。
 *     → 拆成两个常量，让"改业务上限"不会碰内存布局。
 */
#define WEBRTC_HTTP_MAX_BODY        (32768u)

/** ★★★ 静态文件大小上限（★ 与 WEBRTC_HTTP_MAX_BODY 解耦，见上面的说明）
 *
 * ⚠️⚠️ 必须大于 `static/index.html` 的实际大小，否则 `GET /` 会 404
 *     （而日志只会说 `Content-Type: ?`，极难猜到是"文件太大"）。
 *
 * ★ 实测踩过（关卡 10）：
 *    加音频统计 UI 后 index.html 长到 **34913 字节**，
 *    而当时上限是 32768 → 超 2145 字节
 *    → `serve_static` 的 size 检查直接 return -1
 *    → 浏览器拿到 404，服务端毫无提示。
 *
 * ★ 取 128KB 的理由：
 *    · 比当前页面（~37KB）留 3.5 倍余量 —— 以后加 UI 不会再来一次
 *    · ⚠️⚠️【关键】这个常量必须与**真正的输出缓冲**同步增长！
 *
 * ★★★ 又踩了一次（同一天，index.html 34913 → 37081 字节）：
 *    我把这个上限提到 131072，**却忘了输出缓冲当时还是固定的
 *    `au8_resp[WEBRTC_HTTP_MAX_BODY + 4096] = 36864` 字节** ——
 *
 *      · 37081 字节的文件 **通过了大小检查**（< 131072）
 *      · 却**装不进 36864 的输出缓冲** → `build_response()` 返回 -1
 *      · → `serve_static` 返回 -1 → 上层发 **404**
 *      · 浏览器报 `ERR_CONTENT_LENGTH_MISMATCH`
 *
 *    ⚠️ 症状像"文件没推上去"，真因是**两个上限脱钩**：
 *       检查放宽了，缓冲没跟上。**"看起来允许" ≠ "真的装得下"。**
 *
 * ★ 修法：`accept_thread` 的输出缓冲已改为 **堆分配**，
 *   尺寸 = 本常量 + 4096 —— 从此改本常量会自动带动缓冲，
 *   不会再脱钩。（堆分配也顺带解掉了 100KB 栈数组的风险。）
 *
 * ⚠️ 改这个值【不会】影响任何栈数组 —— 这正是拆分的目的。
 *    ★ 但它**会**影响 `accept_thread` 的堆分配大小，这是有意为之。*/
#define WEBRTC_HTTP_STATIC_MAX_BYTES    (131072u)

/** 整个请求（含头部）的上限 */
#define WEBRTC_HTTP_MAX_REQUEST     (65536u)

/* ============================ 返回码 ============================ */

#define WEBRTC_HTTP_OK              (0)
#define WEBRTC_HTTP_ERR_PARAM       (-1)
#define WEBRTC_HTTP_ERR_SOCKET      (-2)
#define WEBRTC_HTTP_ERR_BIND        (-3)
#define WEBRTC_HTTP_ERR_THREAD      (-4)

/* ============================ 句柄 ============================ */

typedef struct webrtc_http_t webrtc_http_t;

/* ============================ 生命周期 ============================ */

/**
 * @brief   创建信令服务（绑定端口，不启动线程）
 *
 * @param   u16_port     监听端口（0 = 内核分配）
 * @param   pst_session  WebRTC 会话（★ 生命周期须覆盖 HTTP 服务）
 * @param   psz_static_dir
 *                      静态文件目录（放测试页面的 HTML）。
 *                      ★ 给这个是为了解决一个很现实的麻烦：
 *                        浏览器要用 WebRTC 必须不是 file:// 协议
 *                        （getUserMedia/fetch 在 file:// 下受限），
 *                        所以需要一个 HTTP 服务器把页面伺服出去。
 *                        有了它就不必再额外起 python -m http.server。
 *                      可为 NULL（则只有 API，没有页面）。
 *
 * @return  成功: 句柄; 失败: NULL
 */
webrtc_http_t *webrtc_http_create(uint16_t u16_port,
                                  webrtc_session_t *pst_session,
                                  const char *psz_static_dir);

/**
 * @brief   创建【多会话】信令服务（★ 关卡 8 —— 支持多个浏览器同时观看）
 *
 * @param   u16_port     监听端口（0 = 内核分配）
 * @param   pst_server   多会话服务器（★ 生命周期须覆盖 HTTP 服务）
 * @param   psz_static_dir 静态文件目录，可为 NULL
 *
 * @return  成功: 句柄; 失败: NULL
 *
 * @note    ★ 与 webrtc_http_create 的区别只在【谁处理 offer】：
 *
 *   | | `webrtc_http_create` | `webrtc_http_create_multi` |
 *   |---|---|---|
 *   | 处理方式 | 所有 offer 交给**唯一**的会话 | 每个 offer **分配新会话** |
 *   | 第二个客户端 | **顶掉**第一个 | 与第一个**并存** |
 *   | 用途 | 开发机探针 / 单测 | **正式产品** |
 *
 *   ★ 为什么保留单会话版本：
 *     `tools/net/webrtc/session/webrtc_probe.c`（开发机探针）
 *     不需要多客户端 —— 它根本没有真实码流，多会话没意义。
 *     保留它让探针继续可用，同时避免"为了测试引入一堆复杂度"。
 */
webrtc_http_t *webrtc_http_create_multi(uint16_t u16_port,
                                        webrtc_server_t *pst_server,
                                        const char *psz_static_dir);

/**
 * @brief   销毁（自动 stop）
 */
void webrtc_http_destroy(webrtc_http_t *pst_http);

/**
 * @brief   启动监听线程
 * @return  0: 成功; 负值: 失败
 */
int32_t webrtc_http_start(webrtc_http_t *pst_http);

/**
 * @brief   停止（等线程退出）
 */
int32_t webrtc_http_stop(webrtc_http_t *pst_http);

/**
 * @brief   设置日志回调
 */
typedef void (*webrtc_http_log_fn)(const char *psz_line, void *p_user);

void webrtc_http_set_log(webrtc_http_t *pst_http, webrtc_http_log_fn fn_log,
                         void *p_log_user);

/**
 * @brief   取实际监听端口
 */
uint16_t webrtc_http_get_port(const webrtc_http_t *pst_http);

/* ============================ 纯逻辑（可脱机单测）============================ */

/**
 * @brief   处理一个 HTTP 请求，生成响应
 *
 * @param   pst_http    服务（持有 session 与静态目录）
 * @param   pu8_req     原始请求字节
 * @param   u32_req_len 长度
 * @param   pu8_resp    输出缓冲
 * @param   u32_resp_cap 容量
 * @param   pu32_resp_len 出参：响应长度
 *
 * @return  0 成功；负值失败
 *
 * @note    ★ 与 stun_server_handle_packet 同样的思路：
 *          纯字节进、字节出，不碰 socket → 可以用 strings/printf
 *          在开发机上完整单测，不需要浏览器。
 */
int32_t webrtc_http_handle_request(webrtc_http_t *pst_http,
                                   const uint8_t *pu8_req, uint32_t u32_req_len,
                                   uint8_t *pu8_resp, uint32_t u32_resp_cap,
                                   uint32_t *pu32_resp_len);

#ifdef __cplusplus
}
#endif

#endif /* WEBRTC_HTTP_H_ */
