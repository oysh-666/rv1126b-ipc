/**
 * @file    stun_server.c
 * @brief   STUN 服务器实现（UDP socket + 分流）
 * @author  oysh
 * @date    2026-09-19
 *
 * 结构：
 *   stun_server_handle_packet()  纯逻辑，可脱离 socket 单测
 *   worker_thread()              socket 循环（poll + recvfrom + sendto）
 *
 * ⚠️ 线程模型：stun_server_handle_packet() 会被工作线程调用。
 *    如果外部也要调用它（比如单测），要保证不并发。
 */

#include "stun_server.h"

#include "stun_message.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h> 
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

/* ============================ 内部结构 ============================ */

/** poll 的超时（毫秒）。★ 用它而不是阻塞 recvfrom —— 否则 stop 时无法中断 */
#define STUN_POLL_TIMEOUT_MS    (200)

/** 响应缓冲大小。响应 = 20 头 + 8(XMA) + ~32(SW) + 24(MI) + 8(FP) ≈ 92 */
#define STUN_RESP_BUF_BYTES     (256)

/** 本模块上报的 SOFTWARE 值（Wireshark 里能看见，方便调试）*/
#define STUN_SOFTWARE_NAME      "rv1126b-ipc/0.1"

struct stun_server_t
{
    int32_t  s32_fd;                /**< UDP socket，-1 = 未创建 */
    uint16_t u16_port;              /**< 实际绑定端口 */

    pthread_t th_worker;
    volatile int32_t b_running;     /**< 工作线程的运行标志 */
    int32_t  b_started;

    char     asz_ice_pwd[STUN_SRV_MAX_PWD_BYTES];
    uint32_t u32_ice_pwd_len;       /**< 0 = 不做 MI 校验/签名 */

    stun_recv_fn       fn_recv;
    void              *p_recv_user;

    stun_server_log_fn fn_log;
    void              *p_log_user;

    stun_server_stats_t st_stats;
};

/* ============================ 日志 ============================ */

static void srv_log(stun_server_t *pst_server, const char *psz_fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void srv_log(stun_server_t *pst_server, const char *psz_fmt, ...)
{
    char    asz_line[256];
    va_list st_ap;

    if ((NULL == pst_server) || (NULL == pst_server->fn_log))
    {
        return;
    }

    va_start(st_ap, psz_fmt);
    (void)vsnprintf(asz_line, sizeof(asz_line), psz_fmt, st_ap);
    va_end(st_ap);

    pst_server->fn_log(asz_line, pst_server->p_log_user);
}

/* ============================ sockaddr 工具 ============================ */

/**
 * @brief 从 sockaddr_storage 提取 IP 与端口
 * @param[out] pu8_ip_out   IPv4 写 4 字节，IPv6 写 16 字节
 * @return 0: 成功; -1: 不支持的地址族
 */
static int32_t sockaddr_to_ip_port(const struct sockaddr_storage *pst_ss,
                                   uint8_t *pu8_ip_out, uint16_t *pu16_port_out)
{
    if (AF_INET == pst_ss->ss_family)
    {
        const struct sockaddr_in *pst_in = (const struct sockaddr_in *)pst_ss;
        memcpy(pu8_ip_out, &pst_in->sin_addr, 4);
        *pu16_port_out = ntohs(pst_in->sin_port);
        return 0;
    }

    if (AF_INET6 == pst_ss->ss_family)
    {
        const struct sockaddr_in6 *pst_in6 = (const struct sockaddr_in6 *)pst_ss;
        memcpy(pu8_ip_out, &pst_in6->sin6_addr, 16);
        *pu16_port_out = ntohs(pst_in6->sin6_port);
        return 0;
    }

    return -1;
}

/* ============================ 生命周期 ============================ */

stun_server_t *stun_server_create(uint16_t u16_port, const char *psz_bind_ip,
                                  stun_recv_fn fn_recv, void *p_recv_user)
{
    stun_server_t     *pst_server;
    struct sockaddr_in st_addr;
    int32_t            s32_on = 1;

    pst_server = (stun_server_t *)calloc(1, sizeof(*pst_server));
    if (NULL == pst_server)
    {
        return NULL;
    }

    pst_server->s32_fd      = -1;
    pst_server->fn_recv     = fn_recv;
    pst_server->p_recv_user = p_recv_user;

    pst_server->s32_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (pst_server->s32_fd < 0)
    {
        free(pst_server);
        return NULL;
    }

    /* 允许快速重启（否则 TIME_WAIT 期间绑不上）*/
    (void)setsockopt(pst_server->s32_fd, SOL_SOCKET, SO_REUSEADDR, &s32_on,
                     sizeof(s32_on));

    memset(&st_addr, 0, sizeof(st_addr));
    st_addr.sin_family = AF_INET;
    st_addr.sin_port   = htons(u16_port);

    if ((NULL != psz_bind_ip) && ('\0' != psz_bind_ip[0]))
    {
        if (1 != inet_pton(AF_INET, psz_bind_ip, &st_addr.sin_addr))
        {
            (void)close(pst_server->s32_fd);
            free(pst_server);
            return NULL;
        }
    }
    else
    {
        st_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    }

    if (0 != bind(pst_server->s32_fd, (struct sockaddr *)&st_addr,
                  sizeof(st_addr)))
    {
        (void)close(pst_server->s32_fd);
        free(pst_server);
        return NULL;
    }

    /* 查实际端口（创建时传 0 的情况下内核会分配）*/
    {
        struct sockaddr_in st_actual;
        socklen_t          u32_len = sizeof(st_actual);

        memset(&st_actual, 0, sizeof(st_actual));
        if (0 == getsockname(pst_server->s32_fd, (struct sockaddr *)&st_actual,
                             &u32_len))
        {
            pst_server->u16_port = ntohs(st_actual.sin_port);
        }
        else
        {
            pst_server->u16_port = u16_port;
        }
    }

    return pst_server;
}

void stun_server_destroy(stun_server_t *pst_server)
{
    if (NULL == pst_server)
    {
        return;
    }

    (void)stun_server_stop(pst_server);

    if (pst_server->s32_fd >= 0)
    {
        (void)close(pst_server->s32_fd);
        pst_server->s32_fd = -1;
    }

    free(pst_server);
}

void stun_server_set_log(stun_server_t *pst_server, stun_server_log_fn fn_log,
                         void *p_log_user)
{
    if (NULL == pst_server)
    {
        return;
    }

    if (0 != pst_server->b_started)
    {
        /* 运行中换日志回调没有意义且不安全 */
        return;
    }

    pst_server->fn_log     = fn_log;
    pst_server->p_log_user = p_log_user;
}

int32_t stun_server_set_ice_pwd(stun_server_t *pst_server, const char *psz_pwd)
{
    uint32_t u32_len;

    if (NULL == pst_server)
    {
        return -1;
    }

    /* 运行中改密钥会让"正在处理的包"用错 key */
    if (0 != pst_server->b_started)
    {
        return -1;
    }

    if ((NULL == psz_pwd) || ('\0' == psz_pwd[0]))
    {
        pst_server->u32_ice_pwd_len = 0;
        pst_server->asz_ice_pwd[0]  = '\0';
        return 0;
    }

    u32_len = (uint32_t)strlen(psz_pwd);
    if (u32_len >= STUN_SRV_MAX_PWD_BYTES)
    {
        return -1;
    }

    memcpy(pst_server->asz_ice_pwd, psz_pwd, u32_len);
    pst_server->asz_ice_pwd[u32_len] = '\0';
    pst_server->u32_ice_pwd_len      = u32_len;

    return 0;
}

uint16_t stun_server_get_port(const stun_server_t *pst_server)
{
    return (NULL == pst_server) ? 0u : pst_server->u16_port;
}

int32_t stun_server_get_stats(const stun_server_t *pst_server,
                              stun_server_stats_t *pst_stats)
{
    if ((NULL == pst_server) || (NULL == pst_stats))
    {
        return -1;
    }

    *pst_stats = pst_server->st_stats;
    return 0;
}

/* ============================ 包处理（纯逻辑）============================ */

int32_t stun_server_handle_packet(stun_server_t *pst_server,
                                  const uint8_t *pu8_in, uint32_t u32_in_len,
                                  const uint8_t *pu8_src_ip,
                                  uint16_t u16_src_port,
                                  uint8_t *pu8_out, uint32_t u32_out_cap,
                                  uint32_t *pu32_out_len)
{
    stun_msg_t st_msg;
    int32_t    s32_ret;

    if ((NULL == pst_server) || (NULL == pu8_in) || (NULL == pu8_src_ip) ||
        (NULL == pu8_out) || (NULL == pu32_out_len))
    {
        return STUN_ERR_PARAM;
    }

    *pu32_out_len = 0u;
    pst_server->st_stats.u64_recv_total++;

    /* ---- ① 是不是 STUN？---- */
    if (0 == stun_msg_is_stun(pu8_in, u32_in_len))
    {
        pst_server->st_stats.u64_non_stun_total++;
        return STUN_SRV_NOT_STUN;    /* ← 调用方转给媒体层 */
    }

    pst_server->st_stats.u64_stun_total++;

    /* ---- ② 解析 ---- */
    s32_ret = stun_msg_parse(pu8_in, u32_in_len, &st_msg);
    if (STUN_OK != s32_ret)
    {
        srv_log(pst_server, "STUN parse failed: %d", (int)s32_ret);
        return s32_ret;
    }

    /* ---- ③ 只处理 Binding Request ---- */
    if (STUN_TYPE_BINDING_REQUEST != st_msg.u16_type)
    {
        pst_server->st_stats.u64_not_binding_total++;
        srv_log(pst_server, "STUN type 0x%04X not a Binding Request",
                (unsigned)st_msg.u16_type);
        return STUN_ERR_NOT_REQUEST;
    }

    /* ---- ④ MESSAGE-INTEGRITY 校验（安全关键）----
     * ★ 校验失败必须【静默丢弃】，绝不能响应 ——
     *   否则等于给攻击者一个反射放大器和"这个端口有人"的探测器。 */
    if (pst_server->u32_ice_pwd_len > 0u)
    {
        s32_ret = stun_check_integrity(pu8_in, u32_in_len,
                                       (const uint8_t *)pst_server->asz_ice_pwd,
                                       pst_server->u32_ice_pwd_len);
        if (STUN_OK != s32_ret)
        {
            pst_server->st_stats.u64_bad_integrity_total++;
            srv_log(pst_server, "STUN MI check failed: %d (dropped silently)",
                    (int)s32_ret);
            return STUN_ERR_BAD_INTEGRITY;   /* 不响应 */
        }
    }

    /* ---- ⑤ 构造响应 ---- */
    s32_ret = stun_build_binding_response(
        &st_msg, pu8_src_ip, u16_src_port,
        (pst_server->u32_ice_pwd_len > 0u)
            ? (const uint8_t *)pst_server->asz_ice_pwd
            : NULL,
        pst_server->u32_ice_pwd_len,
        STUN_SOFTWARE_NAME, pu8_out, u32_out_cap, pu32_out_len);

    if (STUN_OK != s32_ret)
    {
        pst_server->st_stats.u64_resp_failed_total++;
        srv_log(pst_server, "build response failed: %d", (int)s32_ret);
        return s32_ret;
    }

    return STUN_OK;
}

/* ============================ socket 循环 ============================ */

static void *worker_thread(void *p_arg)
{
    stun_server_t         *pst_server = (stun_server_t *)p_arg;
    uint8_t                au8_in[STUN_MAX_PACKET_BYTES];
    uint8_t                au8_out[STUN_RESP_BUF_BYTES];
    struct sockaddr_storage st_src;
    struct pollfd          st_pfd;
    uint8_t                au8_ip[16];
    uint16_t               u16_src_port;
    socklen_t              u32_src_len;
    uint32_t               u32_out_len;
    ssize_t                ssize_recv;
    int32_t                s32_ret;

    srv_log(pst_server, "stun worker started on port %u",
            (unsigned)pst_server->u16_port);

    while (0 != pst_server->b_running)
    {
        st_pfd.fd      = pst_server->s32_fd;
        st_pfd.events  = POLLIN;
        st_pfd.revents = 0;

        /* ★ 带超时的 poll，而不是阻塞 recvfrom ——
         *   否则 stop() 无法中断，只能等下一个包来（可能永远不来）。 */
        s32_ret = poll(&st_pfd, 1, STUN_POLL_TIMEOUT_MS);
        if (s32_ret < 0)
        {
            if (EINTR == errno)
            {
                continue;
            }
            srv_log(pst_server, "poll failed: %s", strerror(errno));
            break;
        }
        if (0 == s32_ret)
        {
            continue;       /* 超时，回去检查 b_running */
        }
        if (0 == (st_pfd.revents & POLLIN))
        {
            continue;
        }

        u32_src_len = (socklen_t)sizeof(st_src);
        memset(&st_src, 0, sizeof(st_src));
        ssize_recv = recvfrom(pst_server->s32_fd, au8_in, sizeof(au8_in), 0,
                              (struct sockaddr *)&st_src, &u32_src_len);
        if (ssize_recv <= 0)
        {
            continue;       /* EAGAIN/EINTR 或对端复位，继续 */
        }

        if (0 != sockaddr_to_ip_port(&st_src, au8_ip, &u16_src_port))
        {
            continue;       /* 不支持的地址族 */
        }

        u32_out_len = 0u;
        s32_ret = stun_server_handle_packet(pst_server, au8_in,
                                            (uint32_t)ssize_recv, au8_ip,
                                            u16_src_port, au8_out,
                                            sizeof(au8_out), &u32_out_len);

        if (STUN_SRV_NOT_STUN == s32_ret)
        {
            /* 不归我管 → 交给上层（关卡 6 用来喂 SRTP）*/
            if (NULL != pst_server->fn_recv)
            {
                pst_server->fn_recv(au8_in, (uint32_t)ssize_recv, au8_ip,
                                    u16_src_port, pst_server->p_recv_user);
            }
            continue;
        }

        if (STUN_OK != s32_ret)
        {
            /* 是 STUN 包但处理失败 → 静默丢弃，不响应 */
            continue;
        }

        if (0u == u32_out_len)
        {
            continue;
        }

        if (sendto(pst_server->s32_fd, au8_out, u32_out_len, 0,
                   (const struct sockaddr *)&st_src, u32_src_len) < 0)
        {
            pst_server->st_stats.u64_resp_failed_total++;
            srv_log(pst_server, "sendto failed: %s", strerror(errno));
            continue;
        }

        pst_server->st_stats.u64_resp_sent++;
    }

    srv_log(pst_server, "stun worker stopped");
    return NULL;
}

int32_t stun_server_start(stun_server_t *pst_server)
{
    if (NULL == pst_server)
    {
        return -1;
    }

    if (0 != pst_server->b_started)
    {
        return -1;      /* 已在运行 */
    }

    pst_server->b_running = 1;

    if (0 != pthread_create(&pst_server->th_worker, NULL, worker_thread,
                            pst_server))
    {
        pst_server->b_running = 0;
        return -1;
    }

    pst_server->b_started = 1;
    return 0;
}

int32_t stun_server_stop(stun_server_t *pst_server)
{
    if (NULL == pst_server)
    {
        return -1;
    }

    if (0 == pst_server->b_started)
    {
        return 0;       /* 没启动，不算错误 */
    }

    pst_server->b_running = 0;
    (void)pthread_join(pst_server->th_worker, NULL);
    pst_server->b_started = 0;

    return 0;
}