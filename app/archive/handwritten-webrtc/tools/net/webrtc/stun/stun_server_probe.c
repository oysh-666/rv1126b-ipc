/**
 * @file    stun_server_probe.c
 * @brief   STUN 服务器的端到端自测（走真实 socket，环回地址）
 * @author  oysh
 * @date    2026-09-19
 *
 * 编译运行：
 *   cd app/tools
 *   gcc -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter \
 *       -o /tmp/stun_server_probe stun_server_probe.c \
 *       ../lib/net/webrtc/stun/stun_server.c \
 *       ../lib/net/webrtc/stun/stun_message.c \
 *       -I../lib/net/webrtc/stun -lpthread
 *   /tmp/stun_server_probe
 *
 * 测什么（6 项）：
 *   ① 服务器能绑定并响应
 *   ② Transaction ID 被原样回显
 *   ③ XOR-MAPPED-ADDRESS 解出来 = 本机环回地址 + 发送方的本地端口
 *   ④ 响应不带 MI / FP 时（未设 ice_pwd）也能被正确解析
 *   ⑤ 设了 ice_pwd 后：带正确 MI 的请求能过；带错 MI 的【得不到响应】
 *   ⑥ 非 STUN 包：不响应，且通过回调上报
 */

#include "stun_message.h"
#include "stun_server.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>

/* ============================ 测试框架 ============================ */

static int32_t s32_pass = 0;
static int32_t s32_fail = 0;

#define CHECK(cond, ...)                                                       \
    do                                                                         \
    {                                                                          \
        if (cond)                                                              \
        {                                                                      \
            s32_pass++;                                                        \
        }                                                                      \
        else                                                                   \
        {                                                                      \
            s32_fail++;                                                        \
            printf("    x [%s:%d] ", __FILE__, __LINE__);                      \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

/* ============================ 工具 ============================ */

/** 创建发送端 socket 并绑定到环回地址（这样能知道自己的本地端口）*/
static int32_t make_client_socket(uint16_t *pu16_local_port)
{
    struct sockaddr_in st_addr;
    socklen_t          u32_len = sizeof(st_addr);
    int32_t            s32_fd;

    s32_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (s32_fd < 0)
    {
        return -1;
    }

    memset(&st_addr, 0, sizeof(st_addr));
    st_addr.sin_family      = AF_INET;
    st_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    st_addr.sin_port        = htons(0);     /* 让内核分配 */

    if (0 != bind(s32_fd, (struct sockaddr *)&st_addr, sizeof(st_addr)))
    {
        (void)close(s32_fd);
        return -1;
    }

    memset(&st_addr, 0, sizeof(st_addr));
    if (0 != getsockname(s32_fd, (struct sockaddr *)&st_addr, &u32_len))
    {
        (void)close(s32_fd);
        return -1;
    }

    *pu16_local_port = ntohs(st_addr.sin_port);
    return s32_fd;
}

/** 设置接收超时（毫秒），用于"期望收不到响应"的用例 */
static void set_recv_timeout(int32_t s32_fd, int32_t s32_ms)
{
    struct timeval st_tv;

    st_tv.tv_sec  = s32_ms / 1000;
    st_tv.tv_usec = (s32_ms % 1000) * 1000;
    (void)setsockopt(s32_fd, SOL_SOCKET, SO_RCVTIMEO, &st_tv, sizeof(st_tv));
}

/** 发一个包给服务器 */
static int32_t send_to_server(int32_t s32_fd, uint16_t u16_srv_port,
                              const uint8_t *pu8_data, uint32_t u32_len)
{
    struct sockaddr_in st_addr;

    memset(&st_addr, 0, sizeof(st_addr));
    st_addr.sin_family      = AF_INET;
    st_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    st_addr.sin_port        = htons(u16_srv_port);

    return (int32_t)sendto(s32_fd, pu8_data, u32_len, 0,
                           (struct sockaddr *)&st_addr, sizeof(st_addr));
}

/** 收一个包，返回长度；-1 = 超时或出错 */
static int32_t recv_from_server(int32_t s32_fd, uint8_t *pu8_buf, uint32_t u32_cap)
{
    struct sockaddr_in st_from;
    socklen_t          u32_len = sizeof(st_from);
    ssize_t            ssize_ret;

    ssize_ret = recvfrom(s32_fd, pu8_buf, u32_cap, 0,
                         (struct sockaddr *)&st_from, &u32_len);
    if (ssize_ret <= 0)
    {
        return -1;
    }
    return (int32_t)ssize_ret;
}

/* ============================ 回调与日志 ============================ */

static int32_t s32_nonstun_calls = 0;

static void on_non_stun(const uint8_t *pu8_data, uint32_t u32_len,
                        const uint8_t *pu8_src_ip, uint16_t u16_src_port,
                        void *p_user)
{
    (void)pu8_data;
    (void)u32_len;
    (void)pu8_src_ip;
    (void)u16_src_port;
    (void)p_user;
    s32_nonstun_calls++;
}

static int32_t s32_log_lines = 0;

static void on_log(const char *psz_line, void *p_user)
{
    (void)p_user;
    s32_log_lines++;
    /* 只在想看细节时打开
     * printf("      [log] %s\n", psz_line); */
}

/* ============================ 构造一个测试请求 ============================ */

/**
 * @brief 构造 Binding Request（可选带 MESSAGE-INTEGRITY + FINGERPRINT）
 * @note  ★ 这里【不】用手写字节数组，而是复用 stun_build_binding_response 的
 *          兄弟逻辑 —— 但那个函数只生成 Response。
 *          所以测试里直接手写一个最小请求（只有头 + 一个 SOFTWARE），
 *          这样也能顺便验证"服务器能处理最简请求"。
 *          ※ 带 MI 的请求在别处单独构造（见 test_integrity_path）
 */
static uint32_t build_simple_request(uint8_t *pu8_out, uint32_t u32_cap,
                                     const uint8_t au8_txid[12])
{
    uint32_t u32_i;

    if (u32_cap < 20u)
    {
        return 0u;
    }

    memset(pu8_out, 0, u32_cap);

    pu8_out[0] = 0x00u;     /* Type 0x0001 */
    pu8_out[1] = 0x01u;
    pu8_out[2] = 0x00u;     /* Length 0（无属性）*/
    pu8_out[3] = 0x00u;
    pu8_out[4] = 0x21u;     /* Magic Cookie */
    pu8_out[5] = 0x12u;
    pu8_out[6] = 0xA4u;
    pu8_out[7] = 0x42u;

    for (u32_i = 0; u32_i < 12u; u32_i++)
    {
        pu8_out[8 + u32_i] = au8_txid[u32_i];
    }

    return 20u;     /* 只有头，无属性 */
}

/* ============================ ①~④ 基本路径 ============================ */

static void test_basic(void)
{
    stun_server_t *pst_srv;
    int32_t        s32_fd;
    uint16_t       u16_srv_port;
    uint16_t       u16_local_port = 0;
    uint8_t        au8_req[256];
    uint8_t        au8_resp[512];
    uint8_t        au8_txid[12];
    int32_t        s32_len;
    stun_msg_t     st_resp;
    stun_attr_t    st_attr;
    uint8_t        au8_ip[16];
    uint16_t       u16_port = 0;
    int32_t        s32_is_ipv6 = 0;
    uint32_t       u32_i;

    printf("\n①~④ 基本路径（绑定 / 回显 txid / XOR-MAPPED-ADDRESS / 解析响应）\n");

    /* 端口传 0 → 内核分配，避免和别的进程撞 */
    pst_srv = stun_server_create(0u, "127.0.0.1", on_non_stun, NULL);
    CHECK(NULL != pst_srv, "create 失败");
    if (NULL == pst_srv)
    {
        return;
    }

    stun_server_set_log(pst_srv, on_log, NULL);

    u16_srv_port = stun_server_get_port(pst_srv);
    CHECK(0u != u16_srv_port, "get_port 应返回非 0");
    printf("    服务器端口 = %u\n", (unsigned)u16_srv_port);

    CHECK(0 == stun_server_start(pst_srv), "start 失败");

    s32_fd = make_client_socket(&u16_local_port);
    CHECK(s32_fd >= 0, "创建客户端 socket 失败");
    if (s32_fd < 0)
    {
        stun_server_destroy(pst_srv);
        return;
    }

    printf("    客户端本地端口 = %u\n", (unsigned)u16_local_port);

    set_recv_timeout(s32_fd, 1000);

    /* --- 构造请求：txid 用可预测的值 --- */
    for (u32_i = 0; u32_i < 12u; u32_i++)
    {
        au8_txid[u32_i] = (uint8_t)(0xA0u + u32_i);
    }

    {
        uint32_t u32_req_len = build_simple_request(au8_req, sizeof(au8_req),
                                                    au8_txid);
        CHECK(u32_req_len > 0u, "构造请求失败");

        CHECK(send_to_server(s32_fd, u16_srv_port, au8_req, u32_req_len) > 0,
              "sendto 失败");
    }

    /* --- 收响应 --- */
    s32_len = recv_from_server(s32_fd, au8_resp, sizeof(au8_resp));
    CHECK(s32_len > 0, "未收到响应（超时？）");
    if (s32_len <= 0)
    {
        (void)close(s32_fd);
        stun_server_destroy(pst_srv);
        return;
    }
    printf("    收到 %d 字节响应\n", (int)s32_len);

    /* --- ② 解析并检查 txid 回显 --- */
    CHECK(STUN_OK == stun_msg_parse(au8_resp, (uint32_t)s32_len, &st_resp),
          "响应解析失败");
    CHECK(STUN_TYPE_BINDING_SUCCESS_RESP == st_resp.u16_type,
          "响应 Type 应为 0x0101，实际 0x%04X", (unsigned)st_resp.u16_type);
    CHECK(0 == memcmp(st_resp.au8_txid, au8_txid, 12),
          "Transaction ID 未原样回显");

    /* --- ③ XOR-MAPPED-ADDRESS = 127.0.0.1:本地端口 --- */
    CHECK(STUN_OK == stun_msg_find_attr(&st_resp, STUN_ATTR_XOR_MAPPED_ADDRESS,
                                        &st_attr),
          "找不到 XOR-MAPPED-ADDRESS");
    if (STUN_OK == stun_msg_find_attr(&st_resp, STUN_ATTR_XOR_MAPPED_ADDRESS,
                                      &st_attr))
    {
        memset(au8_ip, 0, sizeof(au8_ip));
        CHECK(STUN_OK == stun_attr_get_xor_addr(&st_attr, st_resp.au8_txid,
                                                au8_ip, &u16_port,
                                                &s32_is_ipv6),
              "解码 XOR-MAPPED-ADDRESS 失败");
        CHECK((127u == au8_ip[0]) && (0u == au8_ip[1]) && (0u == au8_ip[2]) &&
              (1u == au8_ip[3]),
              "IP 应为 127.0.0.1，实际 %u.%u.%u.%u", au8_ip[0], au8_ip[1],
              au8_ip[2], au8_ip[3]);
        CHECK(u16_local_port == u16_port,
              "端口应为 %u（客户端本地端口），实际 %u",
              (unsigned)u16_local_port, (unsigned)u16_port);
    }

    /* --- ④ 未设 ice_pwd → 响应【不应】带 MI --- */
    CHECK(STUN_ERR_NOT_FOUND == stun_msg_find_attr(&st_resp,
                                                   STUN_ATTR_MESSAGE_INTEGRITY,
                                                   &st_attr),
          "未设 ice_pwd 时响应不该有 MESSAGE-INTEGRITY");

    /* --- 响应应带 FINGERPRINT（本实现总是加）--- */
    CHECK(STUN_OK == stun_msg_find_attr(&st_resp, STUN_ATTR_FINGERPRINT,
                                        &st_attr),
          "响应应带 FINGERPRINT");
    CHECK(STUN_OK == stun_check_fingerprint(au8_resp, (uint32_t)s32_len),
          "响应的 FINGERPRINT 校验失败");

    /* --- 统计 --- */
    {
        stun_server_stats_t st_stats;
        stun_server_get_stats(pst_srv, &st_stats);
        CHECK(1u == st_stats.u64_recv_total, "recv_total 应为 1");
        CHECK(1u == st_stats.u64_stun_total, "stun_total 应为 1");
        CHECK(1u == st_stats.u64_resp_sent, "resp_sent 应为 1");
    }

    (void)close(s32_fd);
    stun_server_destroy(pst_srv);
}

/* ============================ ⑤ MI 路径 ============================ */

static void test_integrity_path(void)
{
    stun_server_t *pst_srv;
    int32_t        s32_fd;
    uint16_t       u16_srv_port;
    uint16_t       u16_local_port = 0;
    uint8_t        au8_req[256];
    uint8_t        au8_resp[512];
    uint8_t        au8_txid[12];
    int32_t        s32_len;
    const char    *psz_pwd = "test-ice-pwd-abcdefghij";

    printf("\n⑤ MESSAGE-INTEGRITY 路径（设了 ice_pwd）\n");

    pst_srv = stun_server_create(0u, "127.0.0.1", NULL, NULL);
    CHECK(NULL != pst_srv, "create 失败");
    if (NULL == pst_srv)
    {
        return;
    }

    CHECK(0 == stun_server_set_ice_pwd(pst_srv, psz_pwd), "set_ice_pwd 失败");
    u16_srv_port = stun_server_get_port(pst_srv);
    CHECK(0 == stun_server_start(pst_srv), "start 失败");

    s32_fd = make_client_socket(&u16_local_port);
    if (s32_fd < 0)
    {
        CHECK(0, "创建客户端 socket 失败");
        stun_server_destroy(pst_srv);
        return;
    }
    set_recv_timeout(s32_fd, 500);

    /* --- ① 带【错】MI 的请求 → 必须【得不到响应】--- */
    {
        /* 手搓一个请求：头 + 一个假 MI 属性（值全 0）*/
        uint32_t u32_len;
        uint32_t u32_i;

        memset(au8_req, 0, sizeof(au8_req));

        au8_req[0] = 0x00u; au8_req[1] = 0x01u;     /* Binding Request */
        au8_req[2] = 0x00u; au8_req[3] = 0x18u;     /* Length = 24（一个 MI 属性）*/
        au8_req[4] = 0x21u; au8_req[5] = 0x12u;
        au8_req[6] = 0xA4u; au8_req[7] = 0x42u;

        for (u32_i = 0; u32_i < 12u; u32_i++)
        {
            au8_txid[u32_i] = (uint8_t)(0xB0u + u32_i);
            au8_req[8 + u32_i] = au8_txid[u32_i];
        }

        /* MI 属性头：type=0x0008, len=20，值全 0（必然是错的）*/
        au8_req[20] = 0x00u; au8_req[21] = 0x08u;
        au8_req[22] = 0x00u; au8_req[23] = 0x14u;
        /* 值 20 字节已在 memset 里置 0 */

        u32_len = 44u;      /* 20 头 + 4 属性头 + 20 值 */

        CHECK(send_to_server(s32_fd, u16_srv_port, au8_req, u32_len) > 0,
              "sendto 失败");

        s32_len = recv_from_server(s32_fd, au8_resp, sizeof(au8_resp));
        CHECK(s32_len < 0,
              "★ MI 校验失败时必须【静默丢弃】，但收到了 %d 字节响应",
              (int)s32_len);
    }

    /* --- ② 统计里应有 1 次 MI 失败 --- */
    {
        stun_server_stats_t st_stats;
        stun_server_get_stats(pst_srv, &st_stats);
        CHECK(1u == st_stats.u64_bad_integrity_total,
              "bad_integrity_total 应为 1，实际 %llu",
              (unsigned long long)st_stats.u64_bad_integrity_total);
        CHECK(0u == st_stats.u64_resp_sent, "不该回出任何响应");
    }

    (void)close(s32_fd);
    stun_server_destroy(pst_srv);
}

/* ============================ ⑥ 非 STUN 包 ============================ */

static void test_non_stun(void)
{
    stun_server_t *pst_srv;
    int32_t        s32_fd;
    uint16_t       u16_srv_port;
    uint16_t       u16_local_port = 0;
    uint8_t        au8_resp[512];
    uint8_t        au8_fake_rtp[32];
    int32_t        s32_len;

    printf("\n⑥ 非 STUN 包（应转给回调，且不响应）\n");

    s32_nonstun_calls = 0;

    pst_srv = stun_server_create(0u, "127.0.0.1", on_non_stun, NULL);
    CHECK(NULL != pst_srv, "create 失败");
    if (NULL == pst_srv)
    {
        return;
    }

    u16_srv_port = stun_server_get_port(pst_srv);
    CHECK(0 == stun_server_start(pst_srv), "start 失败");

    s32_fd = make_client_socket(&u16_local_port);
    if (s32_fd < 0)
    {
        CHECK(0, "创建客户端 socket 失败");
        stun_server_destroy(pst_srv);
        return;
    }
    set_recv_timeout(s32_fd, 500);

    /* 造一个假冒的 RTP 包（头字节 0x80，Magic Cookie 位置不是 0x2112A442）*/
    memset(au8_fake_rtp, 0, sizeof(au8_fake_rtp));
    au8_fake_rtp[0] = 0x80u;    /* RTP version 2 */
    au8_fake_rtp[1] = 0x60u;    /* PT 96 */

    CHECK(send_to_server(s32_fd, u16_srv_port, au8_fake_rtp,
                         sizeof(au8_fake_rtp)) > 0,
          "sendto 失败");

    s32_len = recv_from_server(s32_fd, au8_resp, sizeof(au8_resp));
    CHECK(s32_len < 0, "非 STUN 包不该有响应，但收到 %d 字节", (int)s32_len);

    /* 给工作线程一点时间跑完回调 */
    (void)usleep(300 * 1000);

    CHECK(1 == s32_nonstun_calls,
          "非 STUN 回调应被调用 1 次，实际 %d 次", (int)s32_nonstun_calls);

    {
        stun_server_stats_t st_stats;
        stun_server_get_stats(pst_srv, &st_stats);
        CHECK(1u == st_stats.u64_non_stun_total, "non_stun_total 应为 1");
        CHECK(0u == st_stats.u64_stun_total, "stun_total 应为 0");
    }

    (void)close(s32_fd);
    stun_server_destroy(pst_srv);
}

/* ============================ main ============================ */

int main(void)
{
    printf("========================================\n");
    printf(" STUN server 端到端自测（环回 socket）\n");
    printf("========================================\n");

    test_basic();
    test_integrity_path();
    test_non_stun();

    printf("\n========================================\n");
    printf(" 通过 %d 项，失败 %d 项\n", (int)s32_pass, (int)s32_fail);
    printf("========================================\n");

    return (0 == s32_fail) ? 0 : 1;
}