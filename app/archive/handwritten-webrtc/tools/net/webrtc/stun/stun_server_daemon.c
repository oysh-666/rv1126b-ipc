/* app/tools/stun_server_daemon.c —— 纯 STUN 服务器，给 Python 脚本/Chrome 打
 *
 * 用法：
 *   ./stun_server_daemon [端口] [ICE密码]
 *   ./stun_server_daemon 3478 test-ice-pwd-abcdefghij
 *   ./stun_server_daemon 3478              # 不校验 MI（仅本地调试）
 *
 * 编译：
 *   gcc -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter \
 *       -o /tmp/stun_server_daemon stun_server_daemon.c \
 *       ../lib/net/webrtc/stun/stun_server.c \
 *       ../lib/net/webrtc/stun/stun_message.c \
 *       -I../lib/net/webrtc/stun -lpthread
 *
 * 退出：Ctrl+C（会先优雅 stop 再销毁，不泄漏 socket）
 */

#include "stun_server.h"

#include <signal.h>     /* signal / SIGINT */
#include <stdint.h>     /* uint16_t */
#include <stdio.h>      /* printf */
#include <stdlib.h>     /* atoi */
#include <string.h>     /* strlen */
#include <unistd.h>     /* sleep */

/* ============================ 全局（供信号处理器调用）============================ */

static volatile int32_t g_s32_stop = 0;
static stun_server_t   *g_pst_server = NULL;

static void on_signal(int32_t s32_sig)
{
    (void)s32_sig;
    g_s32_stop = 1;     /* ★ 信号处理器里只设标志，不做别的（异步信号安全）*/
}

static void on_log(const char *psz_line, void *p_user)
{
    (void)p_user;
    printf("[srv] %s\n", psz_line);
    (void)fflush(stdout);
}

int main(int argc, char **argv)
{
    const char *psz_pwd;
    uint16_t    u16_port;
    int32_t     s32_ret;

    u16_port = (argc > 1) ? (uint16_t)atoi(argv[1]) : 3478u;
    psz_pwd  = (argc > 2) ? argv[2] : NULL;

    printf("========================================\n");
    printf(" STUN 服务器（调试用）\n");
    printf("========================================\n");

    /* 绑 0.0.0.0 —— 这样本机任一网卡（含 127.0.0.1）都能收到 */
    g_pst_server = stun_server_create(u16_port, NULL, NULL, NULL);
    if (NULL == g_pst_server)
    {
        printf("create 失败（端口被占？权限不足？<1024 需要 root）\n");
        return 1;
    }

    stun_server_set_log(g_pst_server, on_log, NULL);

    if (NULL != psz_pwd)
    {
        s32_ret = stun_server_set_ice_pwd(g_pst_server, psz_pwd);
        if (0 != s32_ret)
        {
            printf("set_ice_pwd 失败（密码过长？）\n");
            stun_server_destroy(g_pst_server);
            return 1;
        }
        printf("ICE 密码    : %s（%u 字节）\n", psz_pwd,
               (unsigned)strlen(psz_pwd));
        printf("              → 请求的 MESSAGE-INTEGRITY 会被校验\n");
    }
    else
    {
        printf("ICE 密码    : （未设）→ 不校验 MI，仅适合本地调试\n");
    }

    if (0 != stun_server_start(g_pst_server))
    {
        printf("start 失败\n");
        stun_server_destroy(g_pst_server);
        return 1;
    }

    printf("监听端口    : %u\n", (unsigned)stun_server_get_port(g_pst_server));
    printf("等待请求中… Ctrl+C 退出\n");
    printf("========================================\n\n");
    (void)fflush(stdout);

    /* ---- 注册信号，优雅退出 ---- */
    (void)signal(SIGINT, on_signal);
    (void)signal(SIGTERM, on_signal);

    while (0 == g_s32_stop)
    {
        (void)sleep(1);
    }

    printf("\n收到退出信号，正在停止…\n");
    stun_server_destroy(g_pst_server);
    g_pst_server = NULL;
    printf("已退出\n");

    return 0;
}