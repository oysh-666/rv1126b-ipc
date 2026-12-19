/**
 * @file    http_router.h
 * @brief   HTTP 路由表（支持 :param 路径参数，宿主机可单测）
 * @author  oysh
 * @date    2026-11-01
 *
 * @par 为什么必须换掉旧的路由
 * 旧实现只有两句：
 *
 *     if (0 != strcmp(pst_route->sz_method, asz_method)) { continue; }
 *     if (0 != strcmp(pst_route->sz_path, asz_path))     { continue; }
 *
 * 于是 `GET /api/candidates?sid=3&since=10` **写不出来** ——
 * 查询串在上游被丢弃，路径只能精确匹配。
 *
 * 而 trickle ICE 正需要这个接口：
 *     前端每 200 ms 拉一次增量 candidate
 *     GET /api/candidates?sid=3&since=10
 *
 * ⇒ 本模块做两件事：
 *    · `:name` 形式的路径参数捕获（比字符串切割更不容易错位）
 *    · 把查询串**原样保留**给应用层自己解析
 *
 * @par 为什么用 `:name` 而不是正则
 * 正则引擎是几千行代码 + 回溯风险，而我们需要的能力只是
 * "按 '/' 分段比较，某一段以 ':' 开头就当作参数捕获"。
 * 用 60 行写清楚比引一个库可靠。
 *
 * @par 匹配优先级
 * 按**注册顺序**匹配，第一个命中即停。所以：
 *     先注册 `/api/candidate/latest`（静态）
 *     后注册 `/api/candidate/:sid`  （带参数）
 * 否则 `latest` 会被当成 `sid` 的值。这个顺序要求写进了本注释，
 * 也在 `http_router_add` 里做了"静态段优先"的**注册期检查**（见实现）。
 */

#ifndef HTTP_ROUTER_H_
#define HTTP_ROUTER_H_

#include <stdint.h>

#include "lib/net/http/http_request.h"
#include "lib/net/http/http_response.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 路由回调。
 *
 * @param   p_user     注册时给的用户指针
 * @param   pst_req    已解析的请求（`http_req_param()` 可取路径参数）
 * @param   pst_resp   【出】填响应描述（不需要自己序列化）
 *
 * @return   0  已处理，库负责发送 `pst_resp`
 * @return   1  已自行处理（未来"流式响应"用），库不再发送
 * @return  -1  不处理，继续找下一个路由
 *
 * @note    与旧接口相比有两处关键变化：
 *          ① 不再要求 `malloc` 响应体 —— `pst_resp->pu8_body` 可以指向
 *             栈缓冲，库不会 free 它。旧接口要求 malloc 再让库 free，
 *             逼着调用方"为了迎合接口"多做一次分配。
 *          ② 不再传 method/path/body/length 四个独立参数 —— 都在
 *             `pst_req` 里，加字段不用改签名。
 */
typedef int32_t (*http_handler_fn)(void *p_user,
                                   const http_req_t  *pst_req,
                                   http_resp_t       *pst_resp);

typedef struct http_router_t http_router_t;

/**
 * @brief   创建路由表
 * @param   u32_max_routes  最多注册多少条（本项目现在用 2~4 条）
 * @return  NULL: 失败
 */
http_router_t *http_router_create(uint32_t u32_max_routes);

void http_router_destroy(http_router_t *pst_router);

/**
 * @brief   注册一条路由
 *
 * @param   psz_method   "GET" / "POST"（内部会大写化）
 * @param   psz_pattern  路径模式，支持 `:name` 段，如：
 *                         "/api/offer"
 *                         "/api/candidate/:sid"
 * @param   fn_handle    回调
 * @param   p_user       传给回调的用户指针
 *
 * @return   0  成功
 * @return  -1  参数非法 / 表满
 * @return  -2  与已注册路由**冲突**（见下）
 *
 * @note    ★★ 冲突判定（注册期就拦住，而不是等运行时错配）：
 *            · 同一 (method, 逐段结构相同) 的重复注册 → -2
 *              例如两次注册 `/api/candidate/:sid` 与 `/api/candidate/:id`
 *              这两者匹配集合完全相同，后者永远不可能被命中。
 *            ⇒ 直接拒绝，避免"改个参数名就静默失效"。
 *
 * @note    ⚠️ **静态段应比参数段先注册**。
 *            `/api/x/latest` 与 `/api/x/:id`：若后者先注册，
 *            请求 `/api/x/latest` 会命中 `:id`（id="latest"）。
 *            本模块不自动重排（自动重排会让"注册顺序"变得不可预测），
 *            而是在实现里给出运行期日志提示。
 */
int32_t http_router_add(http_router_t *pst_router, const char *psz_method,
                        const char *psz_pattern, http_handler_fn fn_handle,
                        void *p_user);

/**
 * @brief   按 `pst_req` 的方法与路径匹配，命中则调用回调
 *
 * @param   pst_router  路由表
 * @param   pst_req     请求（**非 const**：命中后会写入 ast_param[]）
 * @param   pst_resp    【出】命中时由回调填写
 *
 * @return   0   命中并已填 `pst_resp`（调用方发送它）
 * @return   1   命中但回调要求"自行处理"（调用方不再发送）
 * @return  -1   没有路由命中（调用方走静态文件 / 404）
 *
 * @note    ★ 每次匹配前会**清空** `pst_req->ast_param[]`，
 *          所以同一个 req 在同一连接上复用多次也不会串参数。
 */
int32_t http_router_match(http_router_t *pst_router, http_req_t *pst_req,
                          http_resp_t *pst_resp);

/** 已注册的路由条数（诊断用）*/
uint32_t http_router_count(const http_router_t *pst_router);

#ifdef __cplusplus
}
#endif

#endif /* HTTP_ROUTER_H_ */
