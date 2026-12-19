/**
 * @file    http_probe.c
 * @brief   宿主机探针：起一个真实的 HTTP 服务器，验证解析层行为
 * @author  oysh
 * @date    2026-11-01
 *
 * ★ 为什么需要它（而不是只有单元测试）：
 *    `http_url_test` 只证明"函数本身正确"。而"请求怎么进来、
 *    错误怎么变成状态码、连接怎么关闭"是另一个层面 ——
 *    只有在真的收 TCP 字节时才会暴露。
 *
 *    例：修复前的越界读，单元测试写不出来（因为函数是 static），
 *    而这里 `curl --path-as-is http://127.0.0.1:PORT/api/%` 一发就能打中。
 *
 * ★ 2026-11-01 重构：已从 `wrtc_http` 迁到 `lib/net/http/http_server`。
 *   ⇒ 本探针现在验证的是**生产代码本身**，而不是一份平行的旧实现。
 *     这一点很重要：如果探针跑的是另一套代码，那它绿了也不能说明
 *     生产路径没问题。
 *
 * 用法：
 *   gcc -std=gnu11 -Wall -Wextra -Werror -g -fsanitize=address \
 *       -I. tools/net/http/http_probe.c \
 *       lib/net/http/http_server.c lib/net/http/http_conn.c \
 *       lib/net/http/http_request.c lib/net/http/http_response.c \
 *       lib/net/http/http_router.c lib/net/http/http_url.c \
 *       lib/net/http/http_static.c \
 *       -o /tmp/http_probe -lpthread
 *   /tmp/http_probe 18080 &
 *   curl --path-as-is 'http://127.0.0.1:18080/api/%'    # 期望 400
 *
 * ⚠️ 不再需要 `-lssl -lcrypto`：http_server 通过函数指针注入 TLS，
 *    明文探针完全不碰 OpenSSL。
 */

#include "lib/net/http/http_server.h"
#include "lib/net/http/http_request.h"
#include "lib/net/http/http_response.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define PROBE_STATIC_DIR    "/tmp/http_probe_static"

/**
 * @brief   回显请求的处理器：把 method / path / body 长度带回响应里
 *
 * ★ 用 `static` 缓冲而不是 malloc：
 *   `http_resp_t` 默认**不拥有** body（`b_own_body = 0`），
 *   所以指向静态存储是完全合法的，而且省掉一次分配/释放。
 *   ⇒ 这正是新接口比旧接口"要求 handler 必须 malloc"更好的地方。
 *
 * ⚠️ 但 `static` 只在"单线程顺序处理"时安全。本探针一次只跑一个 curl，
 *    所以可以。**生产代码不要这么写** —— 那是 24 个连接线程并发。
 */
static int32_t handle_echo(void *p_user, const http_req_t *pst_req,
                           http_resp_t *pst_resp)
{
    static char asz_buf[512];
    int32_t     s32_n;

    (void)p_user;

    s32_n = snprintf(asz_buf, sizeof(asz_buf),
                     "method=%s\npath=%s\nbody_len=%u\n",
                     pst_req->sz_method, pst_req->sz_path,
                     (unsigned)pst_req->u32_body_len);
    if (s32_n <= 0)
    {
        return -1;
    }

    pst_resp->s32_status       = HTTP_STATUS_OK;
    pst_resp->psz_content_type = "text/plain";
    pst_resp->pu8_body         = (const uint8_t *)asz_buf;
    pst_resp->u32_body_len     = (uint32_t)s32_n;
    pst_resp->b_own_body       = 0;     /* 静态存储：库不要 free */

    return 0;
}

int main(int argc, char **argv)
{
    uint16_t           u16_port = 18080u;
    http_server_t     *pst_server;
    http_server_cfg_t  st_cfg;

    if (argc > 1)
    {
        u16_port = (uint16_t)atoi(argv[1]);
    }

    (void)mkdir(PROBE_STATIC_DIR, 0755);

    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    st_cfg.u16_port       = u16_port;
    st_cfg.psz_static_dir = PROBE_STATIC_DIR;

    pst_server = http_server_create(&st_cfg);
    if (NULL == pst_server)
    {
        (void)fprintf(stderr, "create failed\n");
        return 1;
    }

    if (0 != http_server_add_route(pst_server, "POST", "/api/offer",
                                   handle_echo, NULL))
    {
        (void)fprintf(stderr, "add_route failed\n");
        http_server_destroy(pst_server);
        return 1;
    }

    if (0 != http_server_start(pst_server))
    {
        (void)fprintf(stderr, "start failed (port busy?)\n");
        http_server_destroy(pst_server);
        return 1;
    }

    (void)printf("listening on :%u\n", (unsigned)u16_port);
    (void)fflush(stdout);

    /* 跑 20 秒足够脚本发完所有 curl 用例 */
    (void)sleep(20u);

    http_server_destroy(pst_server);

    return 0;
}
