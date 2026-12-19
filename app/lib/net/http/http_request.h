/**
 * @file    http_request.h
 * @brief   HTTP/1.1 请求解析（纯函数，宿主机可单测）
 * @author  oysh
 * @date    2026-11-01
 *
 * @par 为什么要一个"请求对象"，而不是一堆 out 参数
 * 旧实现的长这样：
 *
 *     static int32_t read_request(http_conn_t *conn, char *hdr, uint32_t cap,
 *                                 uint32_t *hdr_len, uint8_t *body,
 *                                 uint32_t body_cap, uint32_t *body_len,
 *                                 char *method, uint32_t method_cap,
 *                                 char *path, uint32_t path_cap);
 *
 * 12 个参数、6 个 in/out 指针。加任何东西（查询串、头部表、
 * Content-Type）都要再改一次签名和所有调用点。
 *
 * 更糟的是它**把解析和 I/O 混在一起**：想测"`/api/%` 会不会崩"，
 * 只能真的起一个 socket 连上去。结果是这个函数从来没被测过 ——
 * 而它正是那个越界读所在的位置。
 *
 * ⇒ 拆成两半：
 *      · 本模块：**已经读进内存的头部文本** → `http_req_t`（纯函数）
 *      · 调用方：负责"读到 \r\n\r\n 为止"和"按 Content-Length 读 body"
 *    这样解析逻辑可以离线喂任意畸形输入。
 *
 * @par 契约定死：解析失败时对象保持全零
 * `http_req_parse_head()` 失败时不会留下半解析状态。调用方可以：
 *
 *     if (0 != http_req_parse_head(...)) { 直接回 400，不要读 pst_req; }
 *
 * 不需要"先检查某个字段非空"这种防御。
 */

#ifndef HTTP_REQUEST_H_
#define HTTP_REQUEST_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================ 容量常量 ============================ */
/*
 * ★ 全部是固定数组，不做动态增长 —— 嵌入式上"解析一个请求"不该有 malloc。
 *   溢出策略是**截断**（不是失败），因为超长头部/超长路径本身不是攻击
 *   （攻击是"试图溢出到相邻内存"），截断后匹配不到路由就是 404，安全。
 */

#define HTTP_REQ_METHOD_MAX     (8u)     /**< "OPTIONS" 是最长的常用方法 */
#define HTTP_REQ_PATH_MAX       (128u)
#define HTTP_REQ_QUERY_MAX      (256u)   /**< trickle 的 ?sid=3&since=10 很短 */
#define HTTP_REQ_VERSION_MAX    (16u)    /**< "HTTP/1.1" */
#define HTTP_REQ_MAX_HEADERS    (24u)
#define HTTP_REQ_HDR_NAME_MAX   (32u)
#define HTTP_REQ_HDR_VAL_MAX    (256u)   /**< User-Agent 通常 <200 */
#define HTTP_REQ_MAX_PARAMS     (8u)     /**< 路径参数，本项目的用例是 1 个 */

/* ============================ 类型 ============================ */

/** 一个请求头（名字已**小写化**，便于大小写不敏感查找）*/
typedef struct
{
    char sz_name[HTTP_REQ_HDR_NAME_MAX];
    char sz_value[HTTP_REQ_HDR_VAL_MAX];
} http_header_t;

/** 一个路径参数（由路由器从 ":name" 模式里提取）*/
typedef struct
{
    char sz_name[HTTP_REQ_HDR_NAME_MAX];    /**< 不带冒号，如 "sid" */
    char sz_value[HTTP_REQ_PATH_MAX];
} http_param_t;

/**
 * @brief   一个已解析的请求
 *
 * ⚠️ `pu8_body` **不拥有内存** —— 它指向调用方的读缓冲。
 *    调用方要保证该缓冲在请求处理期间有效（本项目的用法是
 *    连接线程里的堆缓冲，处理完才释放，天然满足）。
 *
 * ★★★ `pu8_body[u32_body_len]` **保证是 '\0'**（当 `pu8_body` 非 NULL 时）。
 *
 *    这条保证来自 `http_server`（它分配预算 1 字节并补 NUL），
 *    写在这里是因为**使用方最需要知道**：handler 里写
 *
 *        cJSON_Parse((const char *)pst_req->pu8_body);
 *        strstr((const char *)pst_req->pu8_body, "sdp");
 *
 *    都是合法的。没有这条保证，上面两行就是**堆越界读** ——
 *    而越界读的症状是“偶尔解析失败 / 偶尔拿到垃圾”，极难定位。
 *
 *    ⚠️ 但 `u32_body_len` 仍是**真实长度**（不含那个 NUL）。
 *       不要用 `strlen()` 当长度 —— body 里可能有 '\0'（二进制）。
 */
typedef struct
{
    char     sz_method[HTTP_REQ_METHOD_MAX];   /**< 已**大写化** */
    char     sz_path[HTTP_REQ_PATH_MAX];       /**< 已解码、已去查询串 */
    char     sz_query[HTTP_REQ_QUERY_MAX];     /**< 原始查询串（不含 '?'），无则 "" */
    char     sz_version[HTTP_REQ_VERSION_MAX]; /**< "HTTP/1.1" */

    http_header_t ast_hdr[HTTP_REQ_MAX_HEADERS];
    uint32_t      u32_hdr_count;

    http_param_t  ast_param[HTTP_REQ_MAX_PARAMS];   /**< 由 http_router_match 填 */
    uint32_t      u32_param_count;

    const uint8_t *pu8_body;        /**< 不拥有；可为 NULL。★ 非 NULL 时 body[len] == '\0' */
    uint32_t       u32_body_len;    /**< **真实**字节数（不含末尾那个 '\0'）*/

    int32_t        b_keep_alive;    /**< 1 = 连接可复用 */
} http_req_t;

/* ============================ 解析 ============================ */

/**
 * @brief   解析请求行 + 请求头（**不含 body**）
 *
 * @param   psz_head  头部文本，从请求行开始，到 `\r\n\r\n` **之前**结束
 * @param   u32_len   `psz_head` 的有效长度
 *                    ★ 单位是字节，**不要求以 '\\0' 结尾** ——
 *                      实测过"把未初始化的栈缓冲当字符串用"导致的
 *                      Content-Length 荒谬值（归档前的问题 #15）
 * @param   pst_req   【出】解析结果（失败时被清零）
 *
 * @return   0  成功
 * @return  -1  请求格式非法（调用方回 **400**）
 *
 * @note    ★ 本函数是**纯函数**：不碰 socket、不 malloc、不写日志。
 *            所以可以直接喂喂 `"/api/%"` 这种畸形输入做单测。
 *
 * @note    ★ 处理顺序（**不能颠倒**）：
 *            ① 先按 '?' 切分 path 与 query
 *            ② 再对 path 做百分号解码
 *            因为 `%3F` 解码后是 '?'，如果先解码再切分，
 *            一个编码过的 '?' 就会把路径切断 —— 路径穿越检查于是
 *            看到的是"上半段"，`open()` 打开的是"下半段"。
 *
 * @note    ★ `Content-Length` 不在这里读 body，但可以通过
 *            `http_req_header(pst_req, "content-length")` 取到，
 *            由调用方决定读多少。超出上限的判断也在调用方
 *            （因为它才知道自己的缓冲多大）。
 */
int32_t http_req_parse_head(const char *psz_head, uint32_t u32_len,
                            http_req_t *pst_req);

/**
 * @brief   取请求头（**名字大小写不敏感**）
 * @return  值的指针；不存在返回 NULL
 *          ⚠️ 返回的是内部缓冲，不要 free，也不要跨请求保存。
 */
const char *http_req_header(const http_req_t *pst_req, const char *psz_name);

/**
 * @brief   取路径参数（由 `http_router_match` 填充）
 * @return  值的指针；不存在返回 NULL
 */
const char *http_req_param(const http_req_t *pst_req, const char *psz_name);

/**
 * @brief   把 Content-Length 解析成整数
 * @param   pu32_out   【出】长度
 * @return   0  存在且合法
 * @return  -1  不存在（等价于 0，由调用方决定）
 * @return  -2  存在但不是纯数字（调用方应回 **400**）
 *
 * @note    ★ 必须区分"不存在"与"非法"：
 *            不存在的 POST 当成 0 字节 body 处理是对的；
 *            但 `Content-Length: 12x` 是畸形请求，猜一个数字
 *            比直接拒绝更危险（可能少读/多读，导致下一个请求错位）。
 */
int32_t http_req_content_length(const http_req_t *pst_req, uint32_t *pu32_out);

#ifdef __cplusplus
}
#endif

#endif /* HTTP_REQUEST_H_ */
