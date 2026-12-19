/**
 * @file    test_http_request.c
 * @brief   HTTP 请求解析 + 响应构造 + 路由单元测试
 * @author  oysh
 * @date    2026-11-01
 *
 * 运行：
 *   sh tools/run_unit_tests.sh http_req
 *
 * ★ 这一组测试存在的直接原因：
 *   旧实现把"解析"和"读 socket"揉在一个 12 参数的函数里，
 *   于是 `url_decode` 那个**栈越界读**从 2026-10-09 一直活到 2026-11-01。
 *   现在解析是纯函数，任何畸形字节都能直接喂进来。
 */

#include "lib/net/http/http_request.h"
#include "lib/net/http/http_response.h"
#include "lib/net/http/http_router.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int32_t g_total  = 0;
static int32_t g_failed = 0;

#define CHECK(cond, ...)                                                    \
    do                                                                      \
    {                                                                       \
        g_total++;                                                          \
        if (!(cond))                                                        \
        {                                                                   \
            g_failed++;                                                     \
            printf("  \033[31mFAIL\033[0m line %d: ", __LINE__);            \
            printf(__VA_ARGS__);                                            \
            printf("\n");                                                   \
        }                                                                   \
        else                                                                \
        {                                                                   \
            printf("  \033[32mok\033[0m   ");                               \
            printf(__VA_ARGS__);                                            \
            printf("\n");                                                   \
        }                                                                   \
    } while (0)

/** 便捷：用字面量头部（含长度）解析 */
static int32_t parse(const char *psz, http_req_t *pst_req)
{
    return http_req_parse_head(psz, (uint32_t)strlen(psz), pst_req);
}

/* ================================================================
 * ① 请求行
 * ================================================================ */

static void test_request_line(void)
{
    http_req_t st_req;

    printf("\n\033[36m① 请求行\033[0m\n");

    CHECK(0 == parse("GET /api/offer HTTP/1.1\r\n"
                     "Host: x\r\n", &st_req),
          "解析 GET /api/offer");
    CHECK(0 == strcmp(st_req.sz_method, "GET"), "method = GET");
    CHECK(0 == strcmp(st_req.sz_path, "/api/offer"), "path = /api/offer");
    CHECK(0 == strcmp(st_req.sz_version, "HTTP/1.1"), "version = HTTP/1.1");

    /* ★ 方法必须大写化：请求里是 post，后面按 "POST" 匹配 */
    CHECK(0 == parse("post /x HTTP/1.1\r\n", &st_req), "解析小写 post");
    CHECK(0 == strcmp(st_req.sz_method, "POST"),
          "★ method 被大写化成 POST");

    /* 没有版本号 → 非法 */
    CHECK(0 != parse("GET /api\r\n", &st_req), "缺版本号 → 非法");
    /* 空方法 */
    CHECK(0 != parse(" /x HTTP/1.1\r\n", &st_req), "空方法 → 非法");
    /* 版本不是 HTTP/ */
    CHECK(0 != parse("GET /x FTP/1.1\r\n", &st_req), "非 HTTP 版本 → 非法");
}

/* ================================================================
 * ② 路径与查询串（本测试的核心之一）
 * ================================================================ */

static void test_path_and_query(void)
{
    http_req_t st_req;

    printf("\n\033[36m② 路径与查询串\033[0m\n");

    /* ★★ 有查询串：path 必须被切干净 */
    CHECK(0 == parse("GET /api/candidates?sid=3&since=10 HTTP/1.1\r\n",
                     &st_req), "解析带查询串的请求");
    CHECK(0 == strcmp(st_req.sz_path, "/api/candidates"),
          "★★ path = /api/candidates（查询串已剥离）");
    CHECK(0 == strcmp(st_req.sz_query, "sid=3&since=10"),
          "★★ query 原样保留 = sid=3&since=10");

    /* 无查询串 */
    CHECK(0 == parse("GET /x HTTP/1.1\r\n", &st_req), "解析无查询串请求");
    CHECK('\0' == st_req.sz_query[0], "query 为空串（不是 NULL）");

    /* 空查询串（只有 '?'）*/
    CHECK(0 == parse("GET /x? HTTP/1.1\r\n", &st_req), "解析只有 '?' 的请求");
    CHECK(0 == strcmp(st_req.sz_path, "/x"), "path = /x");
    CHECK('\0' == st_req.sz_query[0], "只有 '?' 时 query 为空串");

    /* ---- ★★★ 核心：%3F 不能被当成查询串分隔符 ----
     * 必须先切分再解码。反过来的话，`/a%3Fb` 会变成 path="/a" query="b"，
     * 而 open() 打开的是 "/a?b" —— 检查的和打开的就不是同一个东西。*/
    CHECK(0 == parse("GET /a%3Fb=c HTTP/1.1\r\n", &st_req),
          "解析含 %%3F 的路径");
    CHECK(0 == strcmp(st_req.sz_path, "/a?b=c"),
          "★★ %%3F 解码成 '?' 且留在 path 里（不是当分隔符切掉）");
    CHECK('\0' == st_req.sz_query[0],
          "★★ query 仍为空（%%3F 不是真的分隔符）");

    /* ---- 路径解码 ---- */
    CHECK(0 == parse("GET /a%20b HTTP/1.1\r\n", &st_req), "解析 %%20 路径");
    CHECK(0 == strcmp(st_req.sz_path, "/a b"), "%%20 → 空格");

    /* ---- ★★ 非法转义 → 整个请求 400（不是静默保留）---- */
    CHECK(0 != parse("GET /api/% HTTP/1.1\r\n", &st_req),
          "★★ 路径以单个 '%%' 结尾 → 非法（修复前：栈越界读）");
    CHECK(0 != parse("GET /a%00b HTTP/1.1\r\n", &st_req),
          "★★ %%00 → 非法（null-byte injection）");
    CHECK(0 != parse("GET /a%zz HTTP/1.1\r\n", &st_req),
          "非法十六进制 → 非法");

    /* ---- 失败时对象被清零（契约）---- */
    CHECK(0 == st_req.sz_path[0],
          "★★ 解析失败后对象已清零（调用方可安全丢弃）");
}

/* ================================================================
 * ③ 头部表
 * ================================================================ */

static void test_headers(void)
{
    http_req_t st_req;

    printf("\n\033[36m③ 头部表\033[0m\n");

    CHECK(0 == parse("POST /api/offer HTTP/1.1\r\n"
                     "Host: 192.168.0.158:8000\r\n"
                     "Content-Type: application/json\r\n"
                     "Content-Length: 7560\r\n"
                     "Connection: keep-alive\r\n", &st_req),
          "解析 4 个头部");
    CHECK(4u == st_req.u32_hdr_count, "头部计数 = 4");

    /* ★ 名字大小写不敏感 */
    CHECK(NULL != http_req_header(&st_req, "content-length"),
          "查 content-length（全小写）");
    CHECK(NULL != http_req_header(&st_req, "Content-Length"),
          "★ 查 Content-Length（原样大小写）");
    CHECK(NULL != http_req_header(&st_req, "CONTENT-LENGTH"),
          "★ 查 CONTENT-LENGTH（全大写）");

    CHECK(0 == strcmp(http_req_header(&st_req, "host"),
                      "192.168.0.158:8000"),
          "host 值正确");
    CHECK(0 == strcmp(http_req_header(&st_req, "content-type"),
                      "application/json"),
          "content-type 值正确");

    /* 不存在的头 */
    CHECK(NULL == http_req_header(&st_req, "x-not-there"),
          "不存在的头 → NULL");

    /* ★ 冒号后的空格要被跳过 */
    CHECK(0 == parse("GET / HTTP/1.1\r\n"
                     "A:    v1\r\n"
                     "B:\tv2\r\n", &st_req),
          "解析含多空格/制表符的头部");
    CHECK(0 == strcmp(http_req_header(&st_req, "a"), "v1"),
          "★ 跳过冒号后多个空格");
    CHECK(0 == strcmp(http_req_header(&st_req, "b"), "v2"),
          "★ 跳过冒号后制表符");

    /* 没有冒号的行 → 非法 */
    CHECK(0 != parse("GET / HTTP/1.1\r\nbroken line\r\n", &st_req),
          "无冒号的头部行 → 非法");
}

/* ================================================================
 * ④ Content-Length 解析
 * ================================================================ */

static void test_content_length(void)
{
    http_req_t st_req;
    uint32_t   u32_len = 0u;

    printf("\n\033[36m④ Content-Length\033[0m\n");

    CHECK(0 == parse("POST /x HTTP/1.1\r\nContent-Length: 7560\r\n", &st_req),
          "解析含 Content-Length 的请求");
    CHECK(0 == http_req_content_length(&st_req, &u32_len),
          "解析 Content-Length 成功");
    CHECK(7560u == u32_len, "长度 = 7560");

    /* 不存在 → -1（不是错误，等价于 0 字节）*/
    CHECK(0 == parse("GET /x HTTP/1.1\r\n", &st_req), "解析无 CL 的请求");
    CHECK(-1 == http_req_content_length(&st_req, &u32_len),
          "★ 无 Content-Length → -1（与「非法」区分）");
    CHECK(0u == u32_len, "无 CL 时输出被置 0");

    /* 非法 → -2 */
    CHECK(0 == parse("POST /x HTTP/1.1\r\nContent-Length: 12x\r\n", &st_req),
          "解析 CL 含非数字的请求");
    CHECK(-2 == http_req_content_length(&st_req, &u32_len),
          "★★ '12x' → -2（不能猜成 12，否则读少 body 会让下一个请求错位）");

    CHECK(0 == parse("POST /x HTTP/1.1\r\nContent-Length: \r\n", &st_req),
          "解析 CL 为空的请求");
    CHECK(-2 == http_req_content_length(&st_req, &u32_len),
          "空值 → -2");

    CHECK(0 == parse("POST /x HTTP/1.1\r\nContent-Length: 99999999999\r\n",
                     &st_req), "解析超大 CL");
    CHECK(-2 == http_req_content_length(&st_req, &u32_len),
          "超过 32 位 → -2（不静默截断）");

    CHECK(0 == parse("POST /x HTTP/1.1\r\nContent-Length: 0\r\n", &st_req),
          "解析 CL=0");
    CHECK(0 == http_req_content_length(&st_req, &u32_len), "CL=0 合法");
    CHECK(0u == u32_len, "CL=0 → 长度 0");
}

/* ================================================================
 * ⑤ keep-alive 判定
 * ================================================================ */

static void test_keep_alive(void)
{
    http_req_t st_req;

    printf("\n\033[36m⑤ keep-alive 判定\033[0m\n");

    CHECK(0 == parse("GET / HTTP/1.1\r\n", &st_req), "HTTP/1.1 无 Connection");
    CHECK(1 == st_req.b_keep_alive, "★ HTTP/1.1 默认 keep-alive");

    CHECK(0 == parse("GET / HTTP/1.1\r\nConnection: close\r\n", &st_req),
          "HTTP/1.1 + Connection: close");
    CHECK(0 == st_req.b_keep_alive, "★ 显式 close → 不复用");

    CHECK(0 == parse("GET / HTTP/1.1\r\nConnection: CLOSE\r\n", &st_req),
          "Connection: CLOSE（大写）");
    CHECK(0 == st_req.b_keep_alive, "★ 大小写不敏感");

    CHECK(0 == parse("GET / HTTP/1.0\r\n", &st_req), "HTTP/1.0 无 Connection");
    CHECK(0 == st_req.b_keep_alive, "★ HTTP/1.0 默认不复用");

    CHECK(0 == parse("GET / HTTP/1.0\r\nConnection: keep-alive\r\n", &st_req),
          "HTTP/1.0 + keep-alive");
    CHECK(1 == st_req.b_keep_alive, "★ 显式 keep-alive → 复用");
}

/* ================================================================
 * ⑥ 响应构造
 * ================================================================ */

static void test_response(void)
{
    http_resp_t st_resp;
    char        asz_out[HTTP_RESP_HDR_MAX];
    uint32_t    u32_len = 0u;

    printf("\n\033[36m⑥ 响应构造\033[0m\n");

    (void)memset(&st_resp, 0, sizeof(st_resp));
    st_resp.s32_status     = HTTP_STATUS_OK;
    st_resp.psz_content_type = "application/json";
    st_resp.pu8_body       = (const uint8_t *)"{\"a\":1}";
    st_resp.u32_body_len   = 7u;
    st_resp.b_keep_alive   = 1;

    CHECK(0 == http_resp_build(&st_resp, asz_out, sizeof(asz_out), &u32_len),
          "构造 200 响应");
    CHECK(u32_len > 0u, "输出长度 > 0");
    CHECK(NULL != strstr(asz_out, "HTTP/1.1 200 OK"), "★ 状态行 = 200 OK");
    CHECK(NULL != strstr(asz_out, "Content-Length: 7"),
          "★★ Content-Length 与正文长度一致");
    CHECK(NULL != strstr(asz_out, "Connection: keep-alive"),
          "★★ keep-alive 生效（旧实现写死 close）");
    CHECK(NULL != strstr(asz_out, "Content-Type: application/json"),
          "Content-Type 正确");
    CHECK('\r' == asz_out[u32_len - 2u], "★ 以 \\r\\n 结尾");

    /* 长度 0 + body 非 NULL：合法 */
    st_resp.u32_body_len = 0u;
    CHECK(0 == http_resp_build(&st_resp, asz_out, sizeof(asz_out), &u32_len),
          "长度为 0 + body 非 NULL → 合法");

    /* ★★ 长度非 0 + body 为 NULL：必须拒绝 */
    st_resp.pu8_body     = NULL;
    st_resp.u32_body_len = 7u;
    CHECK(0 != http_resp_build(&st_resp, asz_out, sizeof(asz_out), &u32_len),
          "★★ 声称有正文但 body=NULL → 拒绝（否则客户端等到超时）");

    /* 各状态码的 reason */
    CHECK(0 == strcmp(http_status_reason(400), "Bad Request"), "400 reason");
    CHECK(0 == strcmp(http_status_reason(404), "Not Found"), "404 reason");
    CHECK(0 == strcmp(http_status_reason(413), "Payload Too Large"),
          "413 reason");
    CHECK(0 == strcmp(http_status_reason(9999), "Unknown"), "未知码 → Unknown");

    /* 缓冲不足 */
    {
        char asz_tiny[16];

        (void)memset(&st_resp, 0, sizeof(st_resp));
        st_resp.s32_status   = 200;
        st_resp.pu8_body     = (const uint8_t *)"x";
        st_resp.u32_body_len = 1u;
        CHECK(0 != http_resp_build(&st_resp, asz_tiny, sizeof(asz_tiny),
                                   &u32_len),
              "缓冲不足 → -1（不越界写）");
    }
}

/* ================================================================
 * ⑦ 路由
 * ================================================================ */

static int32_t g_last_status = 0;

static int32_t handler_ok(void *p_user, const http_req_t *pst_req,
                          http_resp_t *pst_resp)
{
    (void)p_user;
    (void)pst_req;

    pst_resp->s32_status   = 200;
    pst_resp->pu8_body     = (const uint8_t *)"ok";
    pst_resp->u32_body_len = 2u;

    return 0;
}

static int32_t handler_status(void *p_user, const http_req_t *pst_req,
                              http_resp_t *pst_resp)
{
    g_last_status = (int32_t)(uintptr_t)p_user;
    (void)pst_req;

    pst_resp->s32_status = 200;
    return 0;
}

static int32_t handler_skip(void *p_user, const http_req_t *pst_req,
                            http_resp_t *pst_resp)
{
    (void)p_user;
    (void)pst_req;
    (void)pst_resp;

    return -1;      /* 不处理 */
}

static int32_t handler_echo_param(void *p_user, const http_req_t *pst_req,
                                  http_resp_t *pst_resp)
{
    (void)p_user;

    pst_resp->s32_status = 200;
    /* 把 sid 参数回显到状态码位置（便于断言，不申请内存）*/
    {
        const char *psz = http_req_param(pst_req, "sid");

        g_last_status = (NULL != psz) ? atoi(psz) : -1;
    }

    return 0;
}

static void test_router(void)
{
    http_router_t *pst_r;
    http_req_t     st_req;
    http_resp_t    st_resp;

    printf("\n\033[36m⑦ 路由\033[0m\n");

    pst_r = http_router_create(8u);
    CHECK(NULL != pst_r, "创建路由表");
    if (NULL == pst_r)
    {
        return;
    }

    CHECK(0 == http_router_add(pst_r, "POST", "/api/offer", handler_ok, NULL),
          "注册 POST /api/offer");
    CHECK(0 == http_router_add(pst_r, "GET", "/api/candidate/:sid",
                               handler_echo_param, NULL),
          "★★ 注册带参数的路由 /api/candidate/:sid");
    CHECK(2u == http_router_count(pst_r), "路由数 = 2");

    /* ---- 静态路由 ---- */
    (void)memset(&st_resp, 0, sizeof(st_resp));
    CHECK(0 == parse("POST /api/offer HTTP/1.1\r\n", &st_req), "构造 POST 请求");
    CHECK(0 == http_router_match(pst_r, &st_req, &st_resp),
          "★ 命中 POST /api/offer");

    /* ---- 方法不匹配 ---- */
    (void)memset(&st_resp, 0, sizeof(st_resp));
    CHECK(0 == parse("GET /api/offer HTTP/1.1\r\n", &st_req),
          "构造 GET /api/offer");
    CHECK(-1 == http_router_match(pst_r, &st_req, &st_resp),
          "★ GET 不匹配 POST 路由");

    /* ---- 参数路由 ---- */
    (void)memset(&st_resp, 0, sizeof(st_resp));
    g_last_status = 0;
    CHECK(0 == parse("GET /api/candidate/42?since=10 HTTP/1.1\r\n", &st_req),
          "构造 GET /api/candidate/42?since=10");
    CHECK(0 == http_router_match(pst_r, &st_req, &st_resp),
          "★★ 命中参数路由");
    CHECK(42 == g_last_status,
          "★★ 参数 sid 被捕获为 \"42\"（实际 %d）", g_last_status);
    CHECK(1u == st_req.u32_param_count, "参数计数 = 1");
    CHECK(0 == strcmp(http_req_param(&st_req, "sid"), "42"),
          "★★ http_req_param(sid) == \"42\"");
    CHECK(0 == strcmp(st_req.sz_query, "since=10"),
          "★★ 查询串仍原样保留");

    /* ---- 段数不匹配 ---- */
    (void)memset(&st_resp, 0, sizeof(st_resp));
    CHECK(0 == parse("GET /api/candidate/1/extra HTTP/1.1\r\n", &st_req),
          "构造段数更多的请求");
    CHECK(-1 == http_router_match(pst_r, &st_req, &st_resp),
          "★ 段数不匹配 → 未命中");

    /* ---- 参数不残留 ---- */
    (void)memset(&st_resp, 0, sizeof(st_resp));
    CHECK(0 == parse("GET /api/candidate/7 HTTP/1.1\r\n", &st_req),
          "再次构造参数请求");
    (void)http_router_match(pst_r, &st_req, &st_resp);
    CHECK(1u == st_req.u32_param_count, "参数计数 = 1");

    (void)memset(&st_resp, 0, sizeof(st_resp));
    CHECK(0 == parse("POST /api/offer HTTP/1.1\r\n", &st_req),
          "然后构造一个无参数的请求");
    (void)http_router_match(pst_r, &st_req, &st_resp);
    CHECK(0u == st_req.u32_param_count,
          "★★ 上一个请求的参数被清空（不串参数）");

    /* ---- 注册期冲突检测 ---- */
    CHECK(-2 == http_router_add(pst_r, "GET", "/api/candidate/:id",
                                handler_ok, NULL),
          "★★ 注册 /api/candidate/:id → -2（结构冲突，永远命中不了）");
    CHECK(-2 == http_router_add(pst_r, "POST", "/api/offer",
                                handler_ok, NULL),
          "★★ 重复注册同一路由 → -2");

    /* ---- 回调返回 -1 时，匹配结果也是"未命中" ---- */
    {
        http_router_t *pst_r2 = http_router_create(8u);

        CHECK(NULL != pst_r2, "创建第二个路由表");
        if (NULL != pst_r2)
        {
            (void)memset(&st_resp, 0, sizeof(st_resp));
            g_last_status = 0;

            CHECK(0 == http_router_add(pst_r2, "GET", "/skip",
                                       handler_skip, NULL),
                  "注册一个总是返回 -1 的回调");

            /* ★ 结构相同不能重复注册（否则后者永远命中不了）*/
            CHECK(-2 == http_router_add(pst_r2, "GET", "/skip",
                                        handler_status,
                                        (void *)(uintptr_t)777),
                  "★★ 同 pattern 同方法 → -2（即使回调不同）");

            CHECK(0 == parse("GET /skip HTTP/1.1\r\n", &st_req),
                  "构造 GET /skip");
            CHECK(-1 == http_router_match(pst_r2, &st_req, &st_resp),
                  "★★ 回调返回 -1 → 匹配结果为未命中（交给下层）");
            CHECK(0 == g_last_status,
                  "★ 第二个回调没被调用（它根本没注册进去）");

            http_router_destroy(pst_r2);
        }
    }

    http_router_destroy(pst_r);
    CHECK(1, "销毁路由表（无崩溃/无泄漏 —— ASan 会报）");
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("\n==============================================\n");
    printf("  http_request / http_response / http_router\n");
    printf("==============================================\n");

    test_request_line();
    test_path_and_query();
    test_headers();
    test_content_length();
    test_keep_alive();
    test_response();
    test_router();

    printf("\n----------------------------------------------\n");
    if (0 == g_failed)
    {
        printf("  \033[32m全部通过：%d 项检查\033[0m\n", g_total);
    }
    else
    {
        printf("  \033[31m失败 %d / %d 项\033[0m\n", g_failed, g_total);
    }
    printf("----------------------------------------------\n\n");

    return (0 == g_failed) ? 0 : 1;
}
