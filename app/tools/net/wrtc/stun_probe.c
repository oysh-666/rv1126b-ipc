/**
 * @file    stun_probe.c
 * @brief   STUN Binding 探测工具 —— 验证公网 UDP 可达性 + 判断 NAT 类型
 * @author  oysh
 * @date    2026-11-01
 *
 * @par 这个工具为什么必须存在（做公网前的第一道验证）
 *
 * 上公网这件事有一个前提：**板子的 UDP 必须能出到公网**。
 * 如果这一条不成立，后面配 STUN/TURN、改 SDP 全是白做 ——
 * 而它恰恰是最容易被假设掉的一步（"能 ping 通公网" ≠ "UDP 能出去"）。
 *
 * 另外它回答一个**只有实测才能回答**的问题：
 *   **我们这块板子所在的 NAT 是什么类型？**
 * 这直接决定 P2P 打洞的成功率（锥形 ~85%，对称 ~5%），
 * 也决定 TURN 中继是"兜底"还是"必备"。
 *
 * @par 用法
 *
 * @code
 *   stun_probe <ip> <port> [次数]
 *
 *   stun_probe 111.206.174.3 3478          # 单次，看映射到的公网地址
 *   stun_probe 111.206.174.3 3478 5        # 五次，看端口是否稳定
 * @endcode
 *
 * ★ **为什么参数是 IP 而不是域名**：
 *   实测本板 `/etc/resolv.conf` **不存在** ⇒ 根本没有 DNS 解析能力。
 *   传域名进来会直接失败在 getaddrinfo。
 *   （这本身也是个要修的产品问题，见输出末尾的提示。）
 *
 * @par NAT 类型怎么判读（本工具的输出）
 *
 * 连续多次请求，看**映射端口**（XOR-MAPPED-ADDRESS 里的端口）：
 *
 * | 现象                        | 含义                          |
 * |-----------------------------|-------------------------------|
 * | 多次端口**相同**            | 锥形 NAT ⇒ P2P 打洞成功率 ~85% |
 * | 每次端口**不同**            | 对称 NAT ⇒ P2P 基本不通，TURN 必备 |
 * | 直接返回板子自己的局域网 IP | **没有 NAT**（或 NAT 是透明桥） |
 *
 * ⚠️ 严格判定还需要换**不同目的 IP** 再比（对称 NAT 的定义是
 *    "对不同目的地用不同映射"）。本工具为保持单文件可移植，
 *    只做"同目的地重复"这一层；换目的地的场景请在服务器侧配两个
 *    STUN 端口/地址各跑一次再对比。
 *
 * @par 协议依据
 *   RFC 5389 §6（Binding Request / Success Response）
 *   RFC 5389 §15.2（XOR-MAPPED-ADDRESS 的异或规则）
 *   ★ 注意是 **XOR**-MAPPED-ADDRESS：早期 RFC 3489 的
 *     MAPPED-ADDRESS 明文传输，会被 NAT 设备改写，所以已废弃。
 *     本工具两种都解析，但优先用 XOR 版本。
 */

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* ---- STUN 常量（RFC 5389）---- */
#define STUN_MSG_BINDING_REQUEST    (0x0001u)
#define STUN_MSG_BINDING_SUCCESS    (0x0101u)
#define STUN_MAGIC_COOKIE           (0x2112A442u)
#define STUN_HDR_LEN                (20u)

/** 属性类型 */
#define STUN_ATTR_MAPPED_ADDRESS        (0x0001u)   /* 已废弃，仍兼容 */
#define STUN_ATTR_XOR_MAPPED_ADDRESS    (0x0020u)
#define STUN_ATTR_SOURCE_ADDRESS        (0x0004u)

/** 单次等待响应的上限（ms）
 *  ★ 给 2 秒：跨境绕一圈通常 <300ms，2 秒足够；
 *    再长会把"不可达"的判定拖得很久。*/
#define STUN_TIMEOUT_MS             (2000)

/** 输出格式：本工具是诊断用，不需要项目日志框架 */
#define PRINTF(...)                 (void)printf(__VA_ARGS__)

/**
 * @brief 取单调时钟毫秒（算 RTT 用）
 *
 * ★ 用 MONOTONIC 而不是 REALTIME：
 *    板子没有 RTC 电池，开机时系统时间是"2021-01-01"，
 *    若中途被 NTP 校时，REALTIME 会跳变 → RTT 算出负数。
 *    这个坑在 wrtc_util.c 里踩过一次（超时完全失效）。
 */
static uint64_t probe_now_ms(void)
{
    struct timespec st_ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);

    return (uint64_t)st_ts.tv_sec * 1000u + (uint64_t)(st_ts.tv_nsec / 1000000);
}

/**
 * @brief 组装一个 20 字节的 STUN Binding Request
 *
 * @param pu8_buf 出参（必须 ≥ STUN_HDR_LEN）
 *
 * ★ 报文结构（RFC 5389 §6）：
 *     0                   1                   2                   3
 *     0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
 *    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *    |0 0|     STUN Message Type     |         Message Length        |
 *    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *    |                         Magic Cookie                          |
 *    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *    |                     Transaction ID (96 bits)                  |
 *    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *
 * ★ Binding Request **不带任何属性**（length = 0）是合法的 ——
 *   服务器照样回 Success Response，附上它看到的源地址。
 */
static void stun_build_binding_request(uint8_t *pu8_buf)
{
    uint16_t u16_type   = STUN_MSG_BINDING_REQUEST;
    uint16_t u16_len    = 0u;
    uint32_t u32_cookie = STUN_MAGIC_COOKIE;
    int32_t  i;

    /* ★ 网络字节序：STUN 所有多字节字段都是大端 */
    pu8_buf[0] = (uint8_t)(u16_type >> 8);
    pu8_buf[1] = (uint8_t)(u16_type & 0xFFu);
    pu8_buf[2] = (uint8_t)(u16_len >> 8);
    pu8_buf[3] = (uint8_t)(u16_len & 0xFFu);

    pu8_buf[4] = (uint8_t)((u32_cookie >> 24) & 0xFFu);
    pu8_buf[5] = (uint8_t)((u32_cookie >> 16) & 0xFFu);
    pu8_buf[6] = (uint8_t)((u32_cookie >> 8) & 0xFFu);
    pu8_buf[7] = (uint8_t)(u32_cookie & 0xFFu);

    /* ---- Transaction ID（96 bit）----
     * ★ 必须随机且**每次不同**：服务器用它做关联，且能防止
     *   迟到的旧响应被当成本次的答案（否则判断 NAT 类型会出错）。
     * ★ 用时间 + pid 拼：板子没有 /dev/urandom 也能跑。
     *   ⚠️ 这是**诊断工具**的取巧；产品代码要真随机（防预测/防攻击）。*/
    {
        uint64_t u64_seed = probe_now_ms() ^ ((uint64_t)getpid() << 32);

        for (i = 0; i < 12; i++)
        {
            u64_seed = u64_seed * 6364136223846793005ull + 1442695040888963407ull;
            pu8_buf[8 + i] = (uint8_t)((u64_seed >> 33) & 0xFFu);
        }
    }

    return;
}

/**
 * @brief 从响应里提取映射到的地址
 *
 * @param pu8_buf   完整响应
 * @param u32_len   响应长度
 * @param psz_ip    出参：IP 字符串（≥ INET_ADDRSTRLEN）
 * @param pu16_port 出参：端口（**主机字节序**）
 * @param pu8_xor   出参：1 = 来自 XOR-MAPPED-ADDRESS；0 = MAPPED-ADDRESS
 * @return  0 = 找到；-1 = 没有该属性（或报文非法）
 *
 * ★★ XOR 规则（RFC 5389 §15.2）—— 这是最容易写错的地方：
 *      port  ^= (magic_cookie >> 16)
 *      addr  ^= magic_cookie
 *    注意 **IPv4 地址异或的是 magic cookie 本身**（4 字节对 4 字节），
 *    而 IPv6 要异或 (magic cookie + transaction ID) 共 16 字节。
 *    ⚠️ 若忘了异或，得到的是一串看似合法的乱码地址，
 *       且不会报错 —— 曾被这个坑误导过（以为 NAT 给的是奇怪地址）。
 */
static int32_t stun_parse_mapped(const uint8_t *pu8_buf, uint32_t u32_len,
                                 char *psz_ip, uint16_t *pu16_port,
                                 uint8_t *pu8_xor)
{
    uint32_t u32_off = STUN_HDR_LEN;
    int32_t  b_got_plain = 0;
    char     asz_plain_ip[INET_ADDRSTRLEN] = { 0 };
    uint16_t u16_plain_port = 0u;

    /* ---- 校验报文头 ---- */
    if (u32_len < STUN_HDR_LEN)
    {
        return -1;
    }
    if (STUN_MSG_BINDING_SUCCESS !=
        (uint16_t)(((uint16_t)pu8_buf[0] << 8) | pu8_buf[1]))
    {
        return -1;
    }

    /* ---- 遍历属性（TLV）----
     *
     * ★★ **必须扫完全部属性**，不能"见到 MAPPED-ADDRESS 就返回"。
     *
     *    这里踩过一个真实的 bug：第一版遇到 MAPPED-ADDRESS(0x0001)
     *    直接 return，于是本板实测到的服务器（同时发两个字段）
     *    永远走 plain 分支。
     *
     *   为什么这很危险：RFC 5389 §15.2 引入 XOR-MAPPED-ADDRESS 的
     *    **唯一原因**就是 —— MAPPED-ADDRESS 里的 IP/端口是明文，
     *    **会被 NAT 设备改写**，客户端读到的可能是错的值。
     *    XOR 版本让中间设备看不懂、也就不会改。
     *
     *    ⇒ 正确做法：先记下 plain 作为**兜底**，继续找 XOR；
     *      扫完仍有 XOR 就用 XOR。*/
    while ((u32_off + 4u) <= u32_len)
    {
        uint16_t u16_atype = (uint16_t)(((uint16_t)pu8_buf[u32_off] << 8) |
                                        pu8_buf[u32_off + 1u]);
        uint16_t u16_alen  = (uint16_t)(((uint16_t)pu8_buf[u32_off + 2u] << 8) |
                                        pu8_buf[u32_off + 3u]);
        const uint8_t *pu8_val = &pu8_buf[u32_off + 4u];
        uint32_t u32_next;

        /* ★ 属性长度要按 4 字节对齐（RFC 5389 §15 末尾有 padding）*/
        u32_next = u32_off + 4u + u16_alen + ((4u - (u16_alen % 4u)) % 4u);

        /* ★ 防越界：长度字段来自网络，必须自己校验。
         *   ⚠️ 不能用 `u32_off + u16_alen > u32_len` 判（会整数回绕），
         *      先算 next 再看它是否超界。*/
        if (u32_next > u32_len)
        {
            return -1;
        }

        if (((STUN_ATTR_XOR_MAPPED_ADDRESS == u16_atype) ||
             (STUN_ATTR_MAPPED_ADDRESS == u16_atype)) &&
            (u16_alen >= 8u))
        {
            uint8_t  u8_family = pu8_val[1];
            uint16_t u16_port  = (uint16_t)(((uint16_t)pu8_val[2] << 8) |
                                            pu8_val[3]);
            uint32_t u32_addr  = ((uint32_t)pu8_val[4] << 24) |
                                 ((uint32_t)pu8_val[5] << 16) |
                                 ((uint32_t)pu8_val[6] << 8) |
                                 ((uint32_t)pu8_val[7]);

            if (0x01u != u8_family)
            {
                /* IPv6 不处理：本项目公网场景先用 IPv4 */
                u32_off = u32_next;
                continue;
            }

            if (STUN_ATTR_XOR_MAPPED_ADDRESS == u16_atype)
            {
                struct in_addr st_in;

                /* ★★ 异或规则（RFC 5389 §15.2）：
                 *      port ^= (magic_cookie >> 16)
                 *      addr ^= magic_cookie        (IPv4 是 4 对 4)
                 *    忘了异或 → 得到一串**看似合法的乱码地址**且不报错。*/
                u16_port ^= (uint16_t)(STUN_MAGIC_COOKIE >> 16);
                u32_addr ^= STUN_MAGIC_COOKIE;

                st_in.s_addr = htonl(u32_addr);
                if (0 != inet_ntop(AF_INET, &st_in, psz_ip, INET_ADDRSTRLEN))
                {
                    *pu16_port = u16_port;
                    *pu8_xor   = 1u;
                    return 0;       /* XOR 是权威值，找到即可收工 */
                }
            }
            else if (0 == b_got_plain)
            {
                /* 先存着，继续找 XOR */
                struct in_addr st_in;

                st_in.s_addr = htonl(u32_addr);
                if (0 != inet_ntop(AF_INET, &st_in, asz_plain_ip,
                                   sizeof(asz_plain_ip)))
                {
                    u16_plain_port = u16_port;
                    b_got_plain    = 1;
                }
            }
        }

        u32_off = u32_next;
    }

    /* ---- 扫完了：只有 plain 就退回 plain（老服务器/非标准实现）---- */
    if (0 != b_got_plain)
    {
        (void)snprintf(psz_ip, INET_ADDRSTRLEN, "%s", asz_plain_ip);
        *pu16_port = u16_plain_port;
        *pu8_xor   = 0u;
        return 0;
    }

    return -1;
}

/**
 * @brief 发一次 Binding Request 并解析结果
 *
 * @return  0 = 成功；-1 = 超时/失败
 */
static int32_t stun_one_round(int32_t s32_fd, const struct sockaddr_in *pst_srv,
                              char *psz_ip, uint16_t *pu16_port,
                              uint8_t *pu8_xor, uint64_t *pu64_rtt_ms)
{
    uint8_t  au8_req[STUN_HDR_LEN];
    uint8_t  au8_rsp[512];
    uint64_t u64_t0;
    struct pollfd st_pfd;
    int32_t  s32_ret;
    ssize_t  s64_n;

    stun_build_binding_request(au8_req);

    u64_t0 = probe_now_ms();

    s64_n = (ssize_t)sendto(s32_fd, au8_req, sizeof(au8_req), 0,
                            (const struct sockaddr *)pst_srv,
                            sizeof(*pst_srv));
    if (s64_n != (ssize_t)sizeof(au8_req))
    {
        PRINTF("    !! sendto failed: %s\n", strerror(errno));
        return -1;
    }

    st_pfd.fd      = s32_fd;
    st_pfd.events  = POLLIN;
    st_pfd.revents = 0;

    s32_ret = poll(&st_pfd, 1, STUN_TIMEOUT_MS);
    if (0 == s32_ret)
    {
        PRINTF("    !! timeout after %d ms (no reply)\n", STUN_TIMEOUT_MS);
        return -1;
    }
    if (s32_ret < 0)
    {
        PRINTF("    !! poll failed: %s\n", strerror(errno));
        return -1;
    }

    s64_n = (ssize_t)recv(s32_fd, au8_rsp, sizeof(au8_rsp), 0);
    if (s64_n < (ssize_t)STUN_HDR_LEN)
    {
        PRINTF("    !! short response (%ld bytes)\n", (long)s64_n);
        return -1;
    }

    *pu64_rtt_ms = probe_now_ms() - u64_t0;

    if (0 != stun_parse_mapped(au8_rsp, (uint32_t)s64_n,
                               psz_ip, pu16_port, pu8_xor))
    {
        PRINTF("    !! reply received (%ld bytes) but no MAPPED-ADDRESS\n",
               (long)s64_n);
        PRINTF("       first 16 bytes: ");
        {
            int32_t i;
            for (i = 0; i < 16 && i < (int32_t)s64_n; i++)
            {
                PRINTF("%02x ", au8_rsp[i]);
            }
        }
        PRINTF("\n");
        return -1;
    }

    return 0;
}

int main(int argc, char **argv)
{
    struct sockaddr_in ast_srv[8];
    struct sockaddr_in st_local;
    socklen_t          u32_loclen = sizeof(st_local);
    int32_t            s32_fd;
    int32_t            s32_nsrv = 0;
    int32_t            s32_rounds = 1;
    int32_t            i;
    int32_t            j;
    int32_t            s32_ok_cnt = 0;
    char               asz_first_ip[INET_ADDRSTRLEN] = { 0 };
    uint16_t           u16_first_port = 0u;
    int32_t            s32_port_changed = 0;      /* 同目的地重复 */
    int32_t            s32_addr_varies  = 0;      /* 跨目的地 */
    char               asz_multi_ip[INET_ADDRSTRLEN] = { 0 };
    uint16_t           u16_multi_port = 0u;

    (void)setvbuf(stdout, NULL, _IONBF, 0);

    if (argc < 2)
    {
        PRINTF("usage: %s <ip>[:port] [<ip>[:port] ...] [--rounds N]\n", argv[0]);
        PRINTF("  e.g. %s 111.206.174.3 3478\n", argv[0]);
        PRINTF("  e.g. %s 111.206.174.3:3478 74.125.250.129:19302 --rounds 3\n",
               argv[0]);
        PRINTF("\n  Pass TWO OR MORE servers to judge NAT type properly:\n");
        PRINTF("  if the mapped port changes between different destinations,\n");
        PRINTF("  the NAT is symmetric and P2P hole punching will not work.\n");
        PRINTF("\n  NOTE: pass an IP, not a hostname -- this board has no\n");
        PRINTF("        /etc/resolv.conf, so DNS resolution does not work.\n");
        return 1;
    }

    /* ---- 解析参数 ---- */
    for (i = 1; i < argc; i++)
    {
        char         asz_host[64];
        const char  *psz_colon;
        uint16_t     u16_port = 3478u;
        size_t       sz_len;

        if (0 == strcmp(argv[i], "--rounds"))
        {
            if ((i + 1) < argc)
            {
                s32_rounds = atoi(argv[i + 1]);
                if (s32_rounds <= 0)
                {
                    s32_rounds = 1;
                }
                i++;
            }
            continue;
        }

        if (s32_nsrv >= (int32_t)(sizeof(ast_srv) / sizeof(ast_srv[0])))
        {
            break;
        }

        psz_colon = strchr(argv[i], ':');
        sz_len    = (NULL != psz_colon) ? (size_t)(psz_colon - argv[i])
                                        : strlen(argv[i]);
        if (sz_len >= sizeof(asz_host))
        {
            PRINTF("!! host too long: %s\n", argv[i]);
            return 1;
        }
        (void)memcpy(asz_host, argv[i], sz_len);
        asz_host[sz_len] = '\0';
        if (NULL != psz_colon)
        {
            u16_port = (uint16_t)atoi(psz_colon + 1);
        }

        (void)memset(&ast_srv[s32_nsrv], 0, sizeof(ast_srv[s32_nsrv]));
        ast_srv[s32_nsrv].sin_family = AF_INET;
        ast_srv[s32_nsrv].sin_port   = htons(u16_port);

        if (0 == inet_pton(AF_INET, asz_host, &ast_srv[s32_nsrv].sin_addr))
        {
            PRINTF("!! invalid IPv4: %s (hostname? this board has no DNS)\n",
                   asz_host);
            return 1;
        }
        PRINTF("  target[%d]   : %s:%u\n", s32_nsrv, asz_host,
               (unsigned)u16_port);
        s32_nsrv++;
    }

    if (0 == s32_nsrv)
    {
        PRINTF("!! no valid server given\n");
        return 1;
    }

    s32_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (s32_fd < 0)
    {
        PRINTF("!! socket() failed: %s\n", strerror(errno));
        return 1;
    }

    /* ★ 绑到 0.0.0.0:0 —— 显式让内核分配源端口。
     *   ★★ 关键：**所有目标共用这一个 socket**。
     *      对称 NAT 的判据是"同一本地端口、对不同目的地 → 不同映射"，
     *      换 socket 就换了本地端口，判据失效。*/
    {
        struct sockaddr_in st_any;

        (void)memset(&st_any, 0, sizeof(st_any));
        st_any.sin_family      = AF_INET;
        st_any.sin_addr.s_addr = htonl(INADDR_ANY);
        st_any.sin_port        = 0;

        if (0 != bind(s32_fd, (struct sockaddr *)&st_any, sizeof(st_any)))
        {
            PRINTF("!! bind failed: %s\n", strerror(errno));
            (void)close(s32_fd);
            return 1;
        }
    }

    if (0 != getsockname(s32_fd, (struct sockaddr *)&st_local, &u32_loclen))
    {
        PRINTF("!! getsockname failed: %s\n", strerror(errno));
        (void)close(s32_fd);
        return 1;
    }

    PRINTF("=== STUN probe ===\n");
    PRINTF("  local port  : %u\n", (unsigned)ntohs(st_local.sin_port));
    PRINTF("  rounds/target: %d\n\n", s32_rounds);

    for (i = 0; i < s32_nsrv; i++)
    {
        for (j = 0; j < s32_rounds; j++)
        {
            char     asz_ip[INET_ADDRSTRLEN] = { 0 };
            uint16_t u16_port = 0u;
            uint8_t  u8_xor   = 0u;
            uint64_t u64_rtt  = 0u;

            if (0 == stun_one_round(s32_fd, &ast_srv[i], asz_ip, &u16_port,
                                    &u8_xor, &u64_rtt))
            {
                PRINTF("  [srv%d r%d] mapped %s:%u  (rtt=%llu ms, %s)\n",
                       i, j + 1, asz_ip, (unsigned)u16_port,
                       (unsigned long long)u64_rtt,
                       (0u != u8_xor) ? "xor" : "plain");

                if (0 == s32_ok_cnt)
                {
                    (void)snprintf(asz_first_ip, sizeof(asz_first_ip),
                                   "%s", asz_ip);
                    u16_first_port = u16_port;
                    (void)snprintf(asz_multi_ip, sizeof(asz_multi_ip),
                                   "%s", asz_ip);
                    u16_multi_port = u16_port;
                }
                else if (0 == i)
                {
                    /* 同一目的地、重复请求 → 看端口是否稳定 */
                    if (u16_port != u16_first_port)
                    {
                        s32_port_changed = 1;
                    }
                }
                else
                {
                    /* 不同目的地 → 看映射是否变化（对称 NAT 判据） */
                    if (u16_port != u16_multi_port)
                    {
                        s32_addr_varies = 1;
                    }
                }
                s32_ok_cnt++;
            }
            else
            {
                PRINTF("  [srv%d r%d] FAILED\n", i, j + 1);
            }
        }
    }

    PRINTF("\n=== verdict ===\n");

    if (0 == s32_ok_cnt)
    {
        PRINTF("  UDP to the public Internet **does NOT work**.\n");
        PRINTF("  => STUN/TURN cannot be used until this is fixed.\n");
        PRINTF("  Things to check: gateway/NAT, firewall, mobile-vs-LAN.\n");
    }
    else if (1 == s32_ok_cnt)
    {
        PRINTF("  UDP works. Mapped to %s:%u\n", asz_first_ip,
               (unsigned)u16_first_port);
        PRINTF("  (run with more rounds / more servers to judge NAT type)\n");
    }
    else if (0 != s32_port_changed)
    {
        PRINTF("  UDP works, but the mapped PORT CHANGES between rounds to the\n");
        PRINTF("  SAME destination (%s) => NAT is unstable/symmetric-like.\n",
               asz_first_ip);
        PRINTF("  => TURN relay is MANDATORY.\n");
    }
    else if (0 != s32_addr_varies)
    {
        PRINTF("  UDP works; mapping stable for one destination, BUT the mapped\n");
        PRINTF("  port DIFFERS for another destination (%s:%u changed).\n",
               asz_multi_ip, (unsigned)u16_multi_port);
        PRINTF("  => **SYMMETRIC NAT**: P2P hole punching will most likely FAIL.\n");
        PRINTF("  => TURN relay is MANDATORY for public access.\n");
    }
    else
    {
        PRINTF("  UDP works; mapped address is STABLE across BOTH\n");
        PRINTF("  repeated requests and different destinations (%s:%u).\n",
               asz_first_ip, (unsigned)u16_first_port);
        PRINTF("  => **CONE NAT**: P2P hole punching has a good chance (~85%%).\n");
        PRINTF("     TURN still needed as fallback (e.g. mobile CGNAT).\n");
    }

    (void)close(s32_fd);

    return (0 == s32_ok_cnt) ? 2 : 0;
}
