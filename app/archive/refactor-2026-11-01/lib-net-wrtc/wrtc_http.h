/**
 * @file    wrtc_http.h
 * @brief   WebRTC 信令用的极简 HTTP 服务器（GStreamer 方案）
 * @author  oysh
 * @date    2026-10-09
 *
 * ================================================================
 * 为什么要重写而不复用归档的 webrtc_http.c
 * ================================================================
 *
 *  归档的那份是 1923 行的**单体式**实现 —— `webrtc_http_handle_request`
 *  一个函数里内联了路由、静态文件、JSON 统计、WebRTC 会话调用。
 *  要把"通用 HTTP"从里面剥离出来，等于在 1900 行的函数里做手术。
 *
 *  ★ 而本方案真正需要的 HTTP 能力很小：
 *      · 解析请求行 + 头 + body（按 Content-Length）
 *      · 路由到回调（POST /api/offer → 返回 answer SDP）
 *      · 静态文件（index.html）
 *    ⇒ 重写一份更清晰，且能把已知的坑【在结构上】避开。
 *
 * ================================================================
 * ★★ 刻意避开的两个已知坑（来自归档前的实践）
 * ================================================================
 *
 *  ① 【问题 #15】"POST 大 offer 时 ERR_CONNECTION_RESET"
 *     —— 根因：拿一个**未初始化的栈缓冲**当字符串用，算长度时读到越界，
 *        于是写出了一个荒谬的 Content-Length。
 *
 *     ★ 结构上怎么避开：
 *        · 请求头缓冲 `memset` 清零后再用，且**永远不假定它可当字符串**
 *          （解析用 memchr 限定长度，不靠 '\0'）
 *        · body 单独缓冲，长度**只来自 Content-Length**，与任何字符串操作无关
 *        · 所有长度计算都用显式的 u32_len 变量，不用 strlen
 *
 *  ② 【问题 #17】"静态文件上限与输出缓冲脱钩 → 404 / ERR_CONTENT_LENGTH_MISMATCH"
 *     —— 根因：读文件的缓冲上限与"声称的 Content-Length"取自两个不同的常量，
 *        文件比缓冲大时，声称的长度与实际写出的字节数不一致。
 *
 *     ★ 结构上怎么避开：
 *        · 先 `fstat` 拿**真实大小**，再用它：
 *            - 判断是否超过上限（超了 → 直接 413，不假装成功）
 *            - 分配响应缓冲
 *            - 作为 Content-Length
 *          ⇒ **三个地方共用同一个数字**（`st.st_size`），不可能脱钩
 *
 * ================================================================
 * ★ 关于连接管理：一律 `Connection: close`
 * ================================================================
 *
 *  HTTP/1.1 默认 keep-alive，实现它要处理：
 *    · 请求体没读完就复用连接 → 下一个请求解析错位（极难查）
 *    · 超时与半关闭状态的组合
 *  ⇒ 本服务器明确回 `Connection: close`，每个请求一个连接。
 *    浏览器完全接受（只是多几次 TCP 握手，局域网代价可忽略）。
 *    ★ 这与"相对可靠"的目标一致：**用性能换掉一整类隐蔽 bug**。
 */

#ifndef WRTC_HTTP_H_
#define WRTC_HTTP_H_

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 容量常量 ============================ */

/** 请求头（请求行 + 各头部）缓冲上限。
 *  ★ 够大：Cookie 多的时候头部可以上千字节。*/
#define WRTC_HTTP_HDR_MAX       (16384u)

/** 请求体上限。
 *  ⚠️ 必须远大于 SDP offer —— 归档时的实测记录是
 *     "发送 offer（7560 字节，含 candidate）"（见归档日志）。
 *     ICE candidate 多时还会更大。
 *  ★ 取 128KB：单个 1080p IDR 才 ~100KB，SDP 不可能超过它。*/
#define WRTC_HTTP_BODY_MAX      (131072u)

/** 静态文件上限（超过则返回 413，而不是截断）。*/
#define WRTC_HTTP_FILE_MAX      (4u * 1024u * 1024u)

/** 同时处理的连接数上限（超出则直接关闭新连接）。
 *  ★ 每个连接一个线程 —— 浏览器开页面时通常 2~6 个连接。*/
#define WRTC_HTTP_MAX_CONN      (24u)

/* ============================ 类型 ============================ */

typedef struct wrtc_http_t wrtc_http_t;

/**
 * @brief   路由回调
 * @param   p_user        注册时给的用户指针
 * @param   psz_method    "GET" / "POST"（大写）
 * @param   psz_path      路径（不含查询串），如 "/api/offer"
 * @param   pu8_body      请求体（仅 POST；可能为 NULL）
 * @param   u32_body_len  请求体字节数
 * @param   ppsz_resp     【输出】响应体（**必须 malloc**，由调用方 free）
 * @param   pu32_resp_len 【输出】响应体字节数
 * @param   ppsz_type     【输出】Content-Type（**静态字符串**，不要 free）
 * @return  0: 已处理（用输出的响应）
 *          非 0: 未处理（交给下一个路由 / 静态文件 / 404）
 *
 * @note    ★ 本回调在【连接线程】里执行 —— 不能长时间阻塞，
 *            否则浏览器会超时。若有慢操作（如等待 ICE 收集完成），
 *            要么先返回一个"pending"再让前端轮询，要么把
 *            waiting 逻辑放到别的线程 + 回调里只做非阻塞检查。
 *          ⚠️ 本方案的 create-answer + 等 ICE 完成是**同步等待**
 *            （局域网里通常 <100ms），若实测偏慢需改成异步。
 */
typedef int32_t (*wrtc_http_handler_fn)(void        *p_user,
                                        const char  *psz_method,
                                        const char  *psz_path,
                                        const uint8_t *pu8_body,
                                        uint32_t     u32_body_len,
                                        char       **ppsz_resp,
                                        uint32_t    *pu32_resp_len,
                                        const char **ppsz_type);

/** 日志回调（可空 = 不输出）*/
typedef void (*wrtc_http_log_fn)(void *p_user, const char *psz_fmt, ...);

/* ============================ 接口 ============================ */

/**
 * @brief   创建 HTTP 服务器（不监听）
 * @param   u16_port      监听端口
 * @param   psz_static_dir 静态文件根目录（可空 = 不提供静态文件）
 * @return  NULL: 失败
 */
wrtc_http_t *wrtc_http_create(uint16_t u16_port, const char *psz_static_dir);

/**
 * @brief   启用 HTTPS（必须在 start 之前调用）
 *
 * @param   psz_cert_dir  证书目录（NULL = 默认 `/userdata/wrtc`）。
 *                        目录下已有证书就复用，否则自动生成一张自签的。
 * @param   psz_san       证书的 SAN 标识：传 IP（如 "192.168.0.158"）
 *                        或域名。
 *
 * @return  0: 成功（此后所有连接都走 TLS）; 非 0: 失败
 *
 * @note   ★★ 为什么要这个（而不是让用户在浏览器里点"继续访问"就完了）：
 *            浏览器的 `getUserMedia()` **只在安全上下文里提供**。
 *            用 IP 访问 http:// 时 `navigator.mediaDevices` 直接是
 *            `undefined` —— 不是报错，是**根本不存在这个 API**。
 *            所以不给 HTTPS，iPhone/局域网设备就永远开不了麦。
 *
 *          ★ 自签名证书**也能开麦**："安全上下文"只要求 scheme 是
 *            https，不要求 CA 验证通过。但 **iOS Safari 比桌Chrome 严格**，
 *            它可能连警告页都不给 ⇒ 给 iPhone 用得把证书装成受信任。
 *            证书文件会落在 psz_cert_dir 下，可用
 *            `wrtc_http_get_cert_path()` 取路径提示用户下载。
 */
int32_t wrtc_http_enable_tls(wrtc_http_t *pst_http, const char *psz_cert_dir,
                             const char *psz_san);

/** 取 TLS 证书文件路径（未启用 TLS 时返回 NULL）*/
const char *wrtc_http_get_cert_path(const wrtc_http_t *pst_http);

/**
 * @brief   注册一个路由
 * @param   psz_method  "GET" / "POST"
 * @param   psz_path    精确匹配路径
 * @return  0: 成功; 非 0: 失败（路由表满 / 参数非法）
 */
int32_t wrtc_http_add_route(wrtc_http_t *pst_http, const char *psz_method,
                            const char *psz_path, wrtc_http_handler_fn fn_handle,
                            void *p_user);

/** 设置日志回调（须在 start 之前）*/
void wrtc_http_set_log(wrtc_http_t *pst_http, wrtc_http_log_fn fn_log,
                       void *p_user);

/** 启动监听（起 accept 线程）*/
int32_t wrtc_http_start(wrtc_http_t *pst_http);

/** 停止（关闭监听 fd；已建立的连接线程自行退出）*/
int32_t wrtc_http_stop(wrtc_http_t *pst_http);

/** 销毁（会先 stop）*/
void wrtc_http_destroy(wrtc_http_t *pst_http);

/** 统计（诊断）：返回累计请求数 */
uint64_t wrtc_http_get_request_count(const wrtc_http_t *pst_http);

/** 是否已启用 HTTPS */
int32_t wrtc_http_is_tls(const wrtc_http_t *pst_http);

#ifdef __cplusplus
}
#endif

#endif /* WRTC_HTTP_H_ */
