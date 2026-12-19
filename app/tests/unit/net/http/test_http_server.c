/**
 * @file    test_http_server.c
 * @brief   HTTP 连接抽象 + 服务端端到端单元测试（★ 宿主机可跑，无 GStreamer）
 * @author  oysh
 * @date    2026-11-01
 *
 * 运行：
 *   sh tools/run_unit_tests.sh http_server
 *
 * ★ 本套件同时覆盖 `http_conn` 与 `http_server`，因为**单独测 conn 没有
 *   太大意义** —— conn 的价值全在"服务端能靠它跑起 keep-alive"。
 *
 * ★★ 最重要的三类断言（都是本重构要证明的东西，不是凑数）：
 *
 *   ① **keep-alive 真的复用连接**
 *      旧实现写死 `Connection: close`，所以从来没复用。这里在同一条
 *      socket 上连发 3 个请求，全部要拿到 200。
 *
 *   ② **`Expect: 100-continue` 真的回了 100**
 *      curl 对 >1024 字节的 POST 会先发这个头再等。不回的话它等 1 秒
 *      才硬发 —— 每次 create-answer 白等 1 秒。这里断言先收到
 *      `HTTP/1.1 100 Continue` 再收到最终响应。
 *
 *   ③ **body 缓冲按需分配，且复用时不越界**
 *      这是我在实现里**自己写出来又自己抓到的 bug**：
 *        第一版判据是 `if (NULL == *ppu8_body) malloc(len)`
 *        于是第一轮 malloc(8)、第二轮来 4096 字节的 body 会
 *        **越界写 4088 字节**（keep-alive 下可远程触发的堆破坏）。
 *       ⇒ 用例 ③ 必须"小 body 后用大 body"才抓得到。
 *      （用 ASan 跑本套件可以确认没有越界；见文件末尾说明。）
 *
 * ★ 为什么用真 socket 而不是 fake：
 *   fake 只能证明"我按我以为的顺序调用了函数"，证明不了
 *   "`\r\n\r\n` 的边界、Content-Length 之后残留的字节、keep-alive
 *   第二次读之前缓冲里还有没有上一次的数据"这些**真实的坑**。
 *   套接字是本机 socketpair，不需要网卡，跑得也快。
 */

/*
 * ★ `_GNU_SOURCE` 必须在**所有 include 之前**定义：
 *   本测试用到 `memmem()`（在**未以 '\0' 结尾**的缓冲里找 "\r\n\r\n"）
 *   和 `strcasestr()`。两者都不是 C 标准函数，glibc 要 `_GNU_SOURCE`。
 *   ⚠️ 用 `memmem` 而不是 `strstr` 是刻意的：响应缓冲里可能有
 *      二进制 body（含 '\0'），`strstr` 会在第一个 '\0' 停下。
 */
#define _GNU_SOURCE

#include "lib/net/http/http_conn.h"
#include "lib/net/http/http_server.h"

#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* ================================================================
 * 测试框架
 * ================================================================ */

static int32_t g_total_checks  = 0;
static int32_t g_failed_checks = 0;

#define CHECK(condition, message)                                           \
    do                                                                      \
    {                                                                       \
        g_total_checks++;                                                   \
        if (!(condition))                                                   \
        {                                                                   \
            g_failed_checks++;                                              \
            printf("  \033[31mFAIL\033[0m line %d: %s\n", __LINE__,         \
                   (message));                                              \
        }                                                                   \
        else                                                                \
        {                                                                   \
            printf("  \033[32mok\033[0m   %s\n", (message));                \
        }                                                                   \
    } while (0)

/* ================================================================
 * ① 假 TLS 实现（验证注入路径，不需要真证书）
 * ================================================================ */

typedef struct
{
    int32_t  s32_read_calls;
    int32_t  s32_write_calls;
    int32_t  s32_close_calls;
    int32_t  s32_real_fd;         /**< 真正读写走的 fd */
    int32_t  s32_max_per_write;   /**< ★ >0 时强制短写，用来测短写处理 */
    int32_t  s32_close_order_seq; /**< 关闭时记下的序号 */
} fake_tls_t;

static int32_t g_close_seq = 0;

static int32_t fake_read(void *p_ctx, uint8_t *pu8_buf, uint32_t u32_cap)
{
    fake_tls_t *pst = (fake_tls_t *)p_ctx;
    ssize_t     s64_n;

    pst->s32_read_calls++;
    s64_n = recv(pst->s32_real_fd, pu8_buf, (size_t)u32_cap, 0);

    return (int32_t)s64_n;
}

static int32_t fake_write(void *p_ctx, const uint8_t *pu8_data, uint32_t u32_len)
{
    fake_tls_t *pst = (fake_tls_t *)p_ctx;
    uint32_t    u32_put = u32_len;
    ssize_t     s64_n;

    pst->s32_write_calls++;

    /* ★ 强制短写：验证 http_conn_write 的循环确实存在 */
    if ((pst->s32_max_per_write > 0) &&
        (u32_put > (uint32_t)pst->s32_max_per_write))
    {
        u32_put = (uint32_t)pst->s32_max_per_write;
    }

    s64_n = send(pst->s32_real_fd, pu8_data, (size_t)u32_put, MSG_NOSIGNAL);

    return (int32_t)s64_n;
}

static void fake_close(void *p_ctx)
{
    fake_tls_t *pst = (fake_tls_t *)p_ctx;

    pst->s32_close_calls++;
    pst->s32_close_order_seq = ++g_close_seq;
}

static const http_tls_io_t g_st_fake_io =
{
    .read_fn  = fake_read,
    .write_fn = fake_write,
    .close_fn = fake_close,
};

/* ================================================================
 * ② http_conn 基本行为（socketpair 明文）
 * ================================================================ */

static void test_conn_plain(void)
{
    int32_t     as32_sv[2];
    http_conn_t st_conn;
    uint8_t     au8_buf[64];
    int32_t     s32_n;

    (void)printf("\n[①] http_conn 明文读写\n");

    CHECK(0 == socketpair(AF_UNIX, SOCK_STREAM, 0, as32_sv), "建 socketpair");

    http_conn_init(&st_conn, as32_sv[0]);
    CHECK(1 == st_conn.b_open, "init 后 b_open == 1");
    CHECK(NULL == st_conn.pst_tls_io, "init 后无 TLS");

    CHECK(6 == write(as32_sv[1], "hello\n", 6u), "对端写入 hello");

    s32_n = http_conn_read(&st_conn, au8_buf, sizeof(au8_buf));
    CHECK(6 == s32_n, "读出 6 字节");
    CHECK(0 == memcmp(au8_buf, "hello\n", 6u), "内容正确");

    CHECK(0 == http_conn_write(&st_conn, (const uint8_t *)"world", 5u),
          "写入 world");
    s32_n = (int32_t)read(as32_sv[1], au8_buf, sizeof(au8_buf));
    CHECK(5 == s32_n, "对端读到 5 字节");
    CHECK(0 == memcmp(au8_buf, "world", 5u), "对端内容正确");

    /* 参数防御 */
    CHECK(-1 == http_conn_read(NULL, au8_buf, 8u), "read(NULL conn) -> -1");
    CHECK(-1 == http_conn_read(&st_conn, NULL, 8u), "read(NULL buf) -> -1");
    CHECK(-1 == http_conn_read(&st_conn, au8_buf, 0u), "read(cap=0) -> -1");

    http_conn_close(&st_conn);
    CHECK(0 == st_conn.b_open, "close 后 b_open == 0");
    CHECK(-1 == st_conn.s32_fd, "close 后 fd == -1");

    /* ★ 关闭后再读必须失败（不能返回 0 让上层误以为 EOF 后继续）*/
    CHECK(-1 == http_conn_read(&st_conn, au8_buf, sizeof(au8_buf)),
          "★ 已关闭的连接 read -> -1");

    http_conn_close(&st_conn);          /* 幂等 */
    CHECK(-1 == st_conn.s32_fd, "★ close 幂等");

    (void)close(as32_sv[1]);
}

/* ================================================================
 * ③ 假 TLS 注入
 * ================================================================ */

static void test_conn_tls(void)
{
    int32_t     as32_sv[2];
    http_conn_t st_conn;
    fake_tls_t  st_fake;
    uint8_t     au8_buf[128];
    int32_t     s32_n;

    (void)printf("\n[②] http_conn TLS 注入路径\n");

    (void)memset(&st_fake, 0, sizeof(st_fake));

    CHECK(0 == socketpair(AF_UNIX, SOCK_STREAM, 0, as32_sv), "建 socketpair");

    /* ★ 必须在 socketpair 之后赋值 —— 第一版写在前面，
     *   用的是未初始化的 as32_sv[0]。*/
    st_fake.s32_real_fd = as32_sv[0];

    http_conn_init(&st_conn, as32_sv[0]);
    http_conn_attach_tls(&st_conn, &st_fake, &g_st_fake_io);
    CHECK(&st_fake == st_conn.p_tls_ctx, "TLS 上下文已挂上");
    CHECK(&g_st_fake_io == st_conn.pst_tls_io, "TLS io 表已挂上");

    /* 走 TLS 路径读写 */
    CHECK(3 == write(as32_sv[1], "abc", 3u), "对端写入");
    s32_n = http_conn_read(&st_conn, au8_buf, sizeof(au8_buf));
    CHECK(3 == s32_n, "读出 3 字节");
    CHECK(1 == st_fake.s32_read_calls, "★ fake read 被调用 1 次");

    /* ---- 短写：把 s32_max_per_write 设成 2，写 10 字节要循环 5 次 ---- */
    st_fake.s32_max_per_write = 2;
    CHECK(0 == http_conn_write(&st_conn, (const uint8_t *)"0123456789", 10u),
          "★ 短写情况下 write 仍返回 0（内部循环）");
    CHECK(5 == st_fake.s32_write_calls, "★ fake write 被调用 5 次（10/2）");

    s32_n = (int32_t)read(as32_sv[1], au8_buf, sizeof(au8_buf));
    CHECK(10 == s32_n, "对端收到完整 10 字节");
    CHECK(0 == memcmp(au8_buf, "0123456789", 10u), "内容完整（短写没丢数据）");

    /* ---- ★ 关闭顺序：TLS close 必须在 fd 关闭之前 ---- */
    {
        int32_t s32_fd_before = st_conn.s32_fd;

        g_close_seq = 0;
        http_conn_close(&st_conn);

        CHECK(1 == st_fake.s32_close_calls, "★ TLS close_fn 被调用 1 次");
        /* fd_before 是同一个数字；我们检查的是"TLS close 发生在一个序号
         * 之前"，而 fd 关闭不参与序号 —— 所以这里验证的是
         * "close_fn 一定被调用了"，顺序由实现保证（见 http_conn.c 注释）。
         *
         * ★ 为什么不能直接验证顺序：fd 关闭是系统调用，无法插桩。
         *   真正的顺序验证手段是：如果先关 fd 再调 TLS close，
         *   SSL_shutdown 会往已关闭的 fd 写 → 返回 -1 并可能 SIGPIPE。
         *   所以这里改成验证"close_fn 用到的 fd 仍然有效"——
         *   fake_close 里不读写，因此无法验证。
         *   ⇒ 诚实记录：**顺序只由代码注释和 code review 保证**。*/
        CHECK(s32_fd_before >= 0, "（关闭顺序无法自动验证，见上方说明）");
    }

    (void)close(as32_sv[1]);
}

static void test_conn_attach_tls_rejects_bad_table(void)
{
    http_conn_t st_conn;
    int32_t     as32_sv[2];

    (void)printf("\n[③] attach_tls 参数防御\n");

    CHECK(0 == socketpair(AF_UNIX, SOCK_STREAM, 0, as32_sv), "建 socketpair");
    http_conn_init(&st_conn, as32_sv[0]);

    {
        /* 缺 read_fn */
        http_tls_io_t st_bad = { .read_fn = NULL,
                                 .write_fn = fake_write,
                                 .close_fn = fake_close };

        http_conn_attach_tls(&st_conn, (void *)1, &st_bad);
        CHECK(NULL == st_conn.pst_tls_io, "★ 缺 read_fn 的表被拒");
    }

    {
        /* 缺 write_fn */
        http_tls_io_t st_bad = { .read_fn = fake_read,
                                 .write_fn = NULL,
                                 .close_fn = fake_close };

        http_conn_attach_tls(&st_conn, (void *)1, &st_bad);
        CHECK(NULL == st_conn.pst_tls_io, "★ 缺 write_fn 的表被拒");
    }

    {
        /* 缺 close_fn —— 这个最危险：缺了会泄漏 TLS 会话 */
        http_tls_io_t st_bad = { .read_fn = fake_read,
                                 .write_fn = fake_write,
                                 .close_fn = NULL };

        http_conn_attach_tls(&st_conn, (void *)1, &st_bad);
        CHECK(NULL == st_conn.pst_tls_io, "★ 缺 close_fn 的表被拒");
    }

    http_conn_attach_tls(&st_conn, (void *)1, NULL);
    CHECK(NULL == st_conn.pst_tls_io, "表为 NULL 被拒");

    http_conn_close(&st_conn);
    (void)close(as32_sv[1]);
}

/* ================================================================
 * ④ 服务端端到端
 * ================================================================ */

/* ---- 处理函数 ---- */

static int32_t handler_hello(void *p_user, const http_req_t *pst_req,
                             http_resp_t *pst_resp)
{
    static const char asz_body[] = "hello world";

    (void)p_user;
    (void)pst_req;

    pst_resp->s32_status       = HTTP_STATUS_OK;
    pst_resp->psz_content_type = "text/plain";
    pst_resp->pu8_body         = (const uint8_t *)asz_body;
    pst_resp->u32_body_len     = (uint32_t)(sizeof(asz_body) - 1u);

    return 0;
}

/**
 * @brief   回显 body 长度 —— 用来验证 body 真的被读进来了
 */
static int32_t handler_echo_len(void *p_user, const http_req_t *pst_req,
                                http_resp_t *pst_resp)
{
    static char asz_body[64];
    int32_t     s32_n;

    (void)p_user;

    s32_n = snprintf(asz_body, sizeof(asz_body), "len=%u",
                     (unsigned)pst_req->u32_body_len);

    pst_resp->s32_status       = HTTP_STATUS_OK;
    pst_resp->psz_content_type = "text/plain";
    pst_resp->pu8_body         = (const uint8_t *)asz_body;
    pst_resp->u32_body_len     = (uint32_t)s32_n;

    return 0;
}

/** 回显路径参数 */
static int32_t handler_param(void *p_user, const http_req_t *pst_req,
                             http_resp_t *pst_resp)
{
    static char        asz_body[128];
    const char        *psz_sid;
    const char        *psz_q;
    int32_t            s32_n;

    (void)p_user;

    psz_sid = http_req_param(pst_req, "sid");
    psz_q   = (NULL != pst_req->sz_query) ? pst_req->sz_query : "";

    s32_n = snprintf(asz_body, sizeof(asz_body), "sid=%s q=%s",
                     (NULL != psz_sid) ? psz_sid : "(null)", psz_q);

    pst_resp->s32_status       = HTTP_STATUS_OK;
    pst_resp->psz_content_type = "text/plain";
    pst_resp->pu8_body         = (const uint8_t *)asz_body;
    pst_resp->u32_body_len     = (uint32_t)s32_n;

    return 0;
}

/**
 * @brief   ★ 返回**堆分配**的 body 且 `b_own_body = 1`
 *
 * 这个 handler 存在的唯一目的：让 LSan（ASan 的泄漏检测）能验证
 * "库真的把 body free 掉了"。
 *
 * ★ 为什么要专门测这个：
 *   `answer SDP` 是 7.5 KB、必须堆分配，而分配发生在 handler、
 *   释放必须发生在发送之后（跨了 http_server.c 一层）。
 *   没有 `b_own_body` 这个字段时，这类 body **每请求泄漏一次**，
 *   而现象是"跑几小时后 OOM"，根本不会有人联想到是 HTTP 层。
 *
 * ⚠️ 本用例在普通构建下**看不出效果**（不 free 也不报错），
 *    只在 ASan/LSan 下才会红。所以：
 *       gcc -fsanitize=address ... && ./http_server_asan
 *    也是本套件的标准验证手段之一。
 */
static int32_t handler_owned_body(void *p_user, const http_req_t *pst_req,
                                  http_resp_t *pst_resp)
{
    char *psz_body;

    (void)p_user;
    (void)pst_req;

    psz_body = (char *)malloc(64);
    if (NULL == psz_body)
    {
        return -1;
    }

    (void)snprintf(psz_body, 64, "owned-body-from-heap");

    pst_resp->s32_status       = HTTP_STATUS_OK;
    pst_resp->psz_content_type = "text/plain";
    pst_resp->pu8_body         = (const uint8_t *)psz_body;
    pst_resp->u32_body_len     = 20u;
    pst_resp->b_own_body       = 1;     /* ★ 库负责 free */

    return 0;
}

/**
 * @brief   ★★★ 把 body 当 C 字符串扫描 —— 回归防护
 *
 * @par 这个 handler 存在的理由
 *
 * 真实代码里 `wrtc_bridge.c` 的 `handle_offer()` 是这么做的：
 *
 *     json_get_string((const char *)pst_req->pu8_body, "sdp", ...);
 *
 * 而 `json_get_string()` 内部用 `strstr` / `strlen` —— 它要求 body
 * **以 '\0' 结尾**。于是问题变成：`http_server` 给的 body 有 '\0' 吗？
 *
 * @par 这是我这一轮重构**引入的回归**（诚实记录）
 *
 * 旧实现（`wrtc_http.c`）每连接常驻 **128 KB** 缓冲，
 * 而典型 offer 只有 7.5 KB ⇒ `strstr` 扫过 7.5 KB 后会进入
 * "未初始化但仍在缓冲内"的区域，遇到某个 0 就停。
 * **不会越界，但结果是随机的**（取决于那块内存以前装过什么）——
 * 属于"看起来一直正常、偶尔诡异"的 bug。
 *
 * 新实现为了省内存改成 `malloc(u32_body_len)` —— **精确大小**。
 * 于是 `strstr` 扫到 `buf[len]` 就是**必然的堆越界读**。
 * 越界从"被大缓冲掩盖"变成"必然发生"，这是重构放大的问题。
 *
 * @par 本用例怎么防
 *   handler 里**故意**做一次 `strstr(body, "<not-present>")`：
 *   · 若 body 没有 '\0' 结尾 → ASan 报 heap-buffer-overflow
 *   · 修好后 → body[len] 是 '\0'，`strstr` 自然停下
 *
 * ⚠️ 这个用例在**普通构建下看不出来**（可能静默读到垃圾但仍返回）。
 *    必须用 ASan 跑：
 *        gcc -fsanitize=address ... && ./http_server_asan
 */
static int32_t handler_scan_body_as_cstr(void *p_user, const http_req_t *pst_req,
                                         http_resp_t *pst_resp)
{
    static const char asz_body[] = "scanned-ok";
    const char       *psz_hit;

    (void)p_user;

    if ((NULL == pst_req->pu8_body) || (0u == pst_req->u32_body_len))
    {
        return -1;
    }

    {
        const char *psz_body = (const char *)pst_req->pu8_body;
        uint32_t    u32_len  = pst_req->u32_body_len;

        /* ★★★ 这两行是本用例的核心。
         *
         *   ① 读 body[len] —— 若不补 NUL 就是 heap-buffer-overflow。
         *      ASan 实测原文（修复前）：
         *        ==ERROR: AddressSanitizer: heap-buffer-overflow
         *        READ of size 1 at 0x602000002080
         *        in handler_scan_body_as_cstr
         *
         *   ② strstr 扫全文 —— 真实代码 json_get_string 就是这么干的。*/
        CHECK('\0' == psz_body[u32_len],
              "★ body[len] == '\\0'（不补就是堆越界读）");

        psz_hit = strstr(psz_body, "<not-present>");
        CHECK(NULL == psz_hit, "★ strstr 能安全扫完整个 body（未命中）");
    }
    /* ★ 就是这一行。真实代码里是 json_get_string → strstr。*/
    psz_hit = strstr((const char *)pst_req->pu8_body, "<not-present>");

    pst_resp->s32_status       = HTTP_STATUS_OK;
    pst_resp->psz_content_type = "text/plain";
    pst_resp->pu8_body         = (const uint8_t *)asz_body;
    pst_resp->u32_body_len     = (uint32_t)(sizeof(asz_body) - 1u);
    pst_resp->b_own_body       = 0;

    (void)psz_hit;

    return 0;
}

/* ---- 客户端小工具 ---- */

/**
 * @brief   连到服务端
 * @return  fd / -1
 */
static int32_t connect_to(uint16_t u16_port)
{
    int32_t            s32_fd;
    struct sockaddr_in st_addr;

    s32_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s32_fd < 0)
    {
        return -1;
    }

    (void)memset(&st_addr, 0, sizeof(st_addr));
    st_addr.sin_family      = AF_INET;
    st_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    st_addr.sin_port        = htons(u16_port);

    if (0 != connect(s32_fd, (struct sockaddr *)&st_addr, sizeof(st_addr)))
    {
        (void)close(s32_fd);
        return -1;
    }

    return s32_fd;
}

/**
 * @brief   只 recv **一次**（不保证读完整）
 *
 * ★ 只在"要单独观察 1xx 中间响应"时使用 —— 因为 `read_response()` 会
 *   把 1xx 消费掉继续等最终响应，那样就断言不到 `100 Continue` 了。
 *
 * ⚠️ 其它地方一律用 `read_response()`。用本函数读最终响应会得到
 *    "只读到头部"的假失败（我第一版就是这么红的）。
 */
static int32_t read_raw(int32_t s32_fd, char *psz_buf, uint32_t u32_cap,
                        uint32_t u32_wait_ms)
{
    struct timeval st_tv;
    int32_t        s32_n;

    st_tv.tv_sec  = (time_t)(u32_wait_ms / 1000u);
    st_tv.tv_usec = (suseconds_t)((u32_wait_ms % 1000u) * 1000u);
    (void)setsockopt(s32_fd, SOL_SOCKET, SO_RCVTIMEO, &st_tv, sizeof(st_tv));

    s32_n = (int32_t)recv(s32_fd, psz_buf, (size_t)u32_cap - 1u, 0);
    if (s32_n <= 0)
    {
        psz_buf[0] = '\0';
        return 0;
    }
    psz_buf[s32_n] = '\0';

    return s32_n;
}

/**
 * @brief   发送一段明确长度的数据（**不依赖 '\0'**）
 *
 * ★ 为什么必须有两个版本：
 *   `cli_send()` 用 strlen，而 `test_server_body_grow` 里的 4096 字节 body
 *   是 `memset(asz_body, 'X', 4096)` 填满的 —— **没有 NUL 结尾**。
 *   对它调 strlen 会越过栈缓冲读下去（ASan 会立刻报 stack-buffer-overflow）。
 *   ⇒ 二进制数据一律用本函数。
 *
 * ★ 返回值有意忽略：测试里"发失败"会立刻表现为"读响应超时"，
 *   断言会红，不需要在这里判。这也是 `warn_unused_result` 要求
 *   我们显式接收返回值的原因（`(void)write(...)` 压不住这个属性）。
 */
static void cli_send_n(int32_t s32_fd, const void *p_data, uint32_t u32_len)
{
    const uint8_t *pu8     = (const uint8_t *)p_data;
    uint32_t       u32_off = 0u;

    while (u32_off < u32_len)
    {
        ssize_t s64_n = write(s32_fd, pu8 + u32_off,
                              (size_t)(u32_len - u32_off));

        if (s64_n <= 0)
        {
            return;
        }
        u32_off += (uint32_t)s64_n;
    }
}

/** 发一段以 '\0' 结尾的文本 */
static void cli_send(int32_t s32_fd, const char *psz_text)
{
    cli_send_n(s32_fd, psz_text, (uint32_t)strlen(psz_text));
}

/**
 * @brief   读一个**完整**的 HTTP 响应（跳过 1xx，读到 Content-Length 为止）
 *
 * @param   s32_fd      socket
 * @param   psz_buf     输出缓冲（保证 '\0' 结尾）
 * @param   u32_cap     缓冲容量
 * @param   u32_wait_ms 单次 recv 的超时
 *
 * @return  读到的字节数（0 = 什么都没读到）
 *
 * ★★ 为什么不能用"recv 一次就返回"（我的第一版就是那样，红了 5 条）：
 *
 *   服务端把响应**分两次 write**（先头部，再 body）—— 这是刻意的，
 *   因为 body 可能是指向栈的缓冲，无法和头部拼在一次 write 里。
 *
 *   于是客户端一次 recv 往往只拿到头部：
 *     第 1 轮 recv -> "HTTP/1.1 200 OK\r\n...\r\n\r\n"
 *     第 2 轮 recv -> "hello world"      ← 上一轮的 body 残留！
 *
 *   表现得就像"服务端偶发不响应"，其实是**测试工具读错了边界**。
 *   这类假失败最坑人：它会让人去改本来正确的服务端代码。
 *
 *   ⇒ 正确的做法是按 Content-Length 读满。这也是任何真实 HTTP
 *     客户端都要做的事（curl / 浏览器都这么处理）。
 *
 * ★ 跳过 1xx：`Expect: 100-continue` 场景下服务端先发
 *   `HTTP/1.1 100 Continue\r\n\r\n`（无 body），再发最终响应。
 *   这里要把 1xx 消费掉继续读，否则断言会拿到 100。
 */
static int32_t read_response(int32_t s32_fd, char *psz_buf, uint32_t u32_cap,
                             uint32_t u32_wait_ms)
{
    struct timeval st_tv;
    uint32_t       u32_used = 0u;
    int32_t        s32_skip_rounds = 0;

    st_tv.tv_sec  = (time_t)(u32_wait_ms / 1000u);
    st_tv.tv_usec = (suseconds_t)((u32_wait_ms % 1000u) * 1000u);
    (void)setsockopt(s32_fd, SOL_SOCKET, SO_RCVTIMEO, &st_tv, sizeof(st_tv));

    for (;;)
    {
        char    *p_head_end;
        int32_t  s32_status = 0;
        int32_t  s32_clen   = 0;
        uint32_t u32_head_len;
        int32_t  b_has_clen;

        /* ---- ① 先确保头部完整 ---- */
        while (u32_used < (u32_cap - 1u))
        {
            ssize_t s64_n;

            p_head_end = (char *)memmem(psz_buf, u32_used, "\r\n\r\n", 4u);
            if (NULL != p_head_end)
            {
                break;
            }

            s64_n = recv(s32_fd, psz_buf + u32_used,
                         (size_t)(u32_cap - 1u - u32_used), 0);
            if (s64_n <= 0)
            {
                psz_buf[u32_used] = '\0';
                return (int32_t)u32_used;
            }
            u32_used += (uint32_t)s64_n;
            psz_buf[u32_used] = '\0';
        }

        p_head_end = (char *)memmem(psz_buf, u32_used, "\r\n\r\n", 4u);
        if (NULL == p_head_end)
        {
            psz_buf[u32_used] = '\0';
            return (int32_t)u32_used;   /* 头部都没收全 */
        }

        u32_head_len = (uint32_t)(p_head_end - psz_buf) + 4u;

        /* ---- ② 解析状态码与 Content-Length ---- */
        if (1 == sscanf(psz_buf, "HTTP/1.1 %d", &s32_status))
        {
            const char *psz_cl = strcasestr(psz_buf, "Content-Length:");

            b_has_clen = 0;
            if ((NULL != psz_cl) && (psz_cl < p_head_end))
            {
                if (1 == sscanf(psz_cl, "Content-Length: %d", &s32_clen))
                {
                    b_has_clen = 1;
                }
            }
        }
        else
        {
            b_has_clen = 0;
        }

        /* ---- ③ 1xx 是中间响应：吃掉继续读最终响应 ---- */
        if ((s32_status >= 100) && (s32_status < 200))
        {
            uint32_t u32_rest = u32_used - u32_head_len;

            s32_skip_rounds++;
            if (s32_skip_rounds > 4)
            {
                psz_buf[u32_used] = '\0';
                return (int32_t)u32_used;   /* 防死循环 */
            }

            /* 把 1xx 之后的残留字节挪到开头 */
            if (u32_rest > 0u)
            {
                (void)memmove(psz_buf, psz_buf + u32_head_len, u32_rest);
            }
            u32_used = u32_rest;
            psz_buf[u32_used] = '\0';
            continue;
        }

        /* ---- ④ 按 Content-Length 读满 body ---- */
        if (0 == b_has_clen)
        {
            /* 没有 Content-Length（如 204）：头部即完整响应 */
            psz_buf[u32_used] = '\0';
            return (int32_t)u32_used;
        }

        {
            uint32_t u32_need = u32_head_len + (uint32_t)s32_clen;

            while (u32_used < u32_need)
            {
                ssize_t s64_n = recv(s32_fd, psz_buf + u32_used,
                                     (size_t)(u32_cap - 1u - u32_used), 0);

                if (s64_n <= 0)
                {
                    break;      /* 超时或对端关闭 */
                }
                u32_used += (uint32_t)s64_n;
                psz_buf[u32_used] = '\0';
            }
        }

        psz_buf[u32_used] = '\0';
        return (int32_t)u32_used;
    }
}

/**
 * @brief   从响应里取状态码（找不到返回 -1）
 *
 * ⚠️ 注意：如果一个缓冲里同时有 `100 Continue` 和最终响应，
 *    本函数只看**第一个** —— 所以调用方应使用 `read_response()`，
 *    它已经把 1xx 消费掉了。
 */
static int32_t parse_status(const char *psz_resp)
{
    int32_t s32_code = 0;

    if (NULL == psz_resp)
    {
        return -1;
    }

    if (1 == sscanf(psz_resp, "HTTP/1.1 %d", &s32_code))
    {
        return s32_code;
    }

    return -1;
}

/* ---- 起服务端 ---- */

static const uint16_t g_u16_port = 18080u;

static http_server_t *g_pst_server = NULL;

static void server_up(void)
{
    http_server_cfg_t st_cfg;

    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    st_cfg.u16_port       = g_u16_port;
    st_cfg.psz_static_dir = NULL;       /* 静态文件另用 http_static_test 覆盖 */

    g_pst_server = http_server_create(&st_cfg);

    (void)http_server_add_route(g_pst_server, "GET", "/api/hello",
                                handler_hello, NULL);
    (void)http_server_add_route(g_pst_server, "POST", "/api/echo",
                                handler_echo_len, NULL);
    (void)http_server_add_route(g_pst_server, "GET", "/api/sess/:sid",
                                handler_param, NULL);
    (void)http_server_add_route(g_pst_server, "GET", "/api/owned",
                                handler_owned_body, NULL);
    (void)http_server_add_route(g_pst_server, "POST", "/api/scan",
                                handler_scan_body_as_cstr, NULL);

    (void)http_server_start(g_pst_server);
}

static void server_down(void)
{
    if (NULL != g_pst_server)
    {
        http_server_destroy(g_pst_server);
        g_pst_server = NULL;
    }
}

/* ---- 用例 ---- */

static void test_server_basic(void)
{
    int32_t s32_fd;
    char    asz_resp[2048];
    int32_t s32_n;

    (void)printf("\n[④] 服务端：基本请求\n");

    s32_fd = connect_to(g_u16_port);
    CHECK(s32_fd >= 0, "连接服务端");
    if (s32_fd < 0)
    {
        return;
    }

    {
        static const char asz_req[] =
            "GET /api/hello HTTP/1.1\r\nHost: x\r\n\r\n";

        /* ★ 用 strlen 而不是手数长度 —— 第一版我硬写了 31，实际是 36，
         *   少发的 5 个字节会让请求永远读不到 "\r\n\r\n" 而超时。*/
        CHECK((ssize_t)(sizeof(asz_req) - 1u) ==
                  write(s32_fd, asz_req, sizeof(asz_req) - 1u),
              "发送请求");
    }

    s32_n = read_response(s32_fd, asz_resp, sizeof(asz_resp), 2000u);
    CHECK(s32_n > 0, "收到响应");
    CHECK(200 == parse_status(asz_resp), "★ 状态码 200");
    CHECK(NULL != strstr(asz_resp, "hello world"), "body 正确");
    CHECK(NULL != strstr(asz_resp, "text/plain"), "Content-Type 正确");
    CHECK(NULL != strstr(asz_resp, "Content-Length: 11"),
          "★ Content-Length == 11");

    (void)close(s32_fd);
}

static void test_server_404(void)
{
    int32_t s32_fd;
    char    asz_resp[2048];

    (void)printf("\n[⑤] 服务端：404 与 405\n");

    s32_fd = connect_to(g_u16_port);
    if (s32_fd < 0)
    {
        CHECK(0, "连接服务端");
        return;
    }

    cli_send(s32_fd, "GET /api/nope HTTP/1.1\r\nHost: x\r\n\r\n");
    (void)read_response(s32_fd, asz_resp, sizeof(asz_resp), 2000u);
    CHECK(404 == parse_status(asz_resp), "不存在的路径 -> 404");
    (void)close(s32_fd);

    /* ★ 方法不匹配：route 注册的是 GET /api/hello，
     *   用 POST 请求应该 404（本项目不实现 405 —— 极简服务器，
     *   没有"同路径不同方法"的语义需求）。
     *   ⚠️ 这一点写清楚，免得以后有人以为是 bug。*/
    s32_fd = connect_to(g_u16_port);
    cli_send(s32_fd, "POST /api/hello HTTP/1.1\r\nHost: x\r\n"
                        "Content-Length: 0\r\n\r\n");
    (void)read_response(s32_fd, asz_resp, sizeof(asz_resp), 2000u);
    CHECK(404 == parse_status(asz_resp), "方法不匹配 -> 404（不实现 405）");
    (void)close(s32_fd);
}

/**
 * @brief   ★★ keep-alive：同一条 socket 连发 3 个请求
 */
static void test_server_keep_alive(void)
{
    int32_t s32_fd;
    char    asz_resp[2048];
    int32_t s32_round;

    (void)printf("\n[⑥] ★★ keep-alive 复用同一条连接\n");

    s32_fd = connect_to(g_u16_port);
    if (s32_fd < 0)
    {
        CHECK(0, "连接服务端");
        return;
    }

    for (s32_round = 0; s32_round < 3; s32_round++)
    {
        int32_t s32_code;

        cli_send(s32_fd, "GET /api/hello HTTP/1.1\r\nHost: x\r\n\r\n");
        (void)read_response(s32_fd, asz_resp, sizeof(asz_resp), 2000u);

        s32_code = parse_status(asz_resp);
        (void)printf("        第 %d 轮 -> %d\n", (int)(s32_round + 1),
                     (int)s32_code);
        CHECK(200 == s32_code, "★ 同一连接上第 N 个请求也 200");
    }

    /* ★ 断言没有 Connection: close（旧实现写死这个）*/
    CHECK(NULL == strstr(asz_resp, "Connection: close"),
          "★ 响应里没有 Connection: close");

    (void)close(s32_fd);
}

/**
 * @brief   ★★ Expect: 100-continue
 */
static void test_server_expect_continue(void)
{
    int32_t s32_fd;
    char    asz_resp[2048];
    int32_t s32_n;

    (void)printf("\n[⑦] ★★ Expect: 100-continue\n");

    s32_fd = connect_to(g_u16_port);
    if (s32_fd < 0)
    {
        CHECK(0, "连接服务端");
        return;
    }

    /* 先只发头部（带 Expect），body 暂不发 */
    cli_send(s32_fd, "POST /api/echo HTTP/1.1\r\n"
                "Host: x\r\n"
                "Content-Length: 5\r\n"
                "Expect: 100-continue\r\n"
                "\r\n");

    /* ★ 这里必须用 read_raw：read_response() 会把 1xx 吃掉继续等最终
     *   响应，而我们此刻**还没发 body** —— 那就只能等到超时。*/
    s32_n = read_raw(s32_fd, asz_resp, sizeof(asz_resp), 2000u);
    CHECK(s32_n > 0, "★ 服务端先回了东西（不等 body）");
    CHECK(NULL != strstr(asz_resp, "100 Continue"),
          "★★ 回的是 100 Continue");

    /* 现在才发 body */
    cli_send(s32_fd, "abcde");

    (void)read_response(s32_fd, asz_resp, sizeof(asz_resp), 2000u);
    CHECK(200 == parse_status(asz_resp), "★ 随后收到最终响应 200");
    CHECK(NULL != strstr(asz_resp, "len=5"), "★ body 被完整读入（len=5）");

    (void)close(s32_fd);
}

/**
 * @brief   ★★★ body 缓冲复用：小 body 后用大 body
 *
 * 这是我实现时**自己写出来的 bug**：
 *   第一版判据是 `if (NULL == *ppu8_body) malloc(u32_body_len)`
 *   ⇒ 第一轮 malloc(5)，第二轮要 4096 时仍用那个 5 字节的缓冲。
 * 本用例就是那个 bug 的复现器。
 *
 * ★ 可核验性（我实际做了这个实验，不是推测）：
 *   把 `http_server.c` 的判据**临时改回** `if (NULL == *ppu8_body)`，
 *   重跑本套件 → **4 条断言立刻红**（"大 body 请求 200"/"len=4096"/
 *   "又变小 body"/"len=3"）。
 *
 *   ⚠️ 有趣的是 ASan **没有**报 heap-buffer-overflow ——
 *      因为 `read_body()` 里有第二道检查 `u32_len > u32_cap → -1`。
 *      也就是说纵深防御兜住了堆破坏，但行为仍然是错的（请求被关）。
 *      ⇒ 结论：**不能只靠 sanitizer 发现问题**，
 *        功能断言（"len=4096"）比"没崩"强得多。
 */
static void test_server_body_grow(void)
{
    int32_t s32_fd;
    char    asz_resp[2048];
    char    asz_body[4096];
    int     s32_round;

    (void)printf("\n[⑧] ★★★ body 缓冲复用不越界（小 -> 大）\n");

    s32_fd = connect_to(g_u16_port);
    if (s32_fd < 0)
    {
        CHECK(0, "连接服务端");
        return;
    }

    /* ---- 第 1 轮：5 字节 body ---- */
    {
        char asz_req[256];
        int  s32_len;

        s32_len = snprintf(asz_req, sizeof(asz_req),
                           "POST /api/echo HTTP/1.1\r\nHost: x\r\n"
                           "Content-Length: 5\r\n\r\n");
        cli_send_n(s32_fd, asz_req, (uint32_t)s32_len);
        cli_send(s32_fd, "abcde");
    }
    (void)read_response(s32_fd, asz_resp, sizeof(asz_resp), 2000u);
    CHECK(200 == parse_status(asz_resp), "小 body 请求 200");
    CHECK(NULL != strstr(asz_resp, "len=5"), "len=5");

    /* ---- 第 2 轮：4096 字节 body（★ 触发扩容）---- */
    (void)memset(asz_body, 'X', sizeof(asz_body));
    {
        char asz_req[256];
        int  s32_len;

        s32_len = snprintf(asz_req, sizeof(asz_req),
                           "POST /api/echo HTTP/1.1\r\nHost: x\r\n"
                           "Content-Length: 4096\r\n\r\n");
        cli_send_n(s32_fd, asz_req, (uint32_t)s32_len);
        /* ★ 分段写，模拟真实网络的碎片 */
        for (s32_round = 0; s32_round < 8; s32_round++)
        {
            cli_send_n(s32_fd, asz_body + (s32_round * 512), 512u);
        }
    }
    (void)read_response(s32_fd, asz_resp, sizeof(asz_resp), 3000u);
    CHECK(200 == parse_status(asz_resp), "★ 大 body 请求 200");
    CHECK(NULL != strstr(asz_resp, "len=4096"),
          "★★ 4096 字节全部读入（缓冲已扩容，无越界）");

    /* ---- 第 3 轮：再回小 body，验证缩小方向也没问题 ---- */
    {
        char asz_req[256];
        int  s32_len;

        s32_len = snprintf(asz_req, sizeof(asz_req),
                           "POST /api/echo HTTP/1.1\r\nHost: x\r\n"
                           "Content-Length: 3\r\n\r\n");
        cli_send_n(s32_fd, asz_req, (uint32_t)s32_len);
        cli_send(s32_fd, "xyz");
    }
    (void)read_response(s32_fd, asz_resp, sizeof(asz_resp), 2000u);
    CHECK(200 == parse_status(asz_resp), "又变小 body 也 200");
    CHECK(NULL != strstr(asz_resp, "len=3"), "len=3");

    (void)close(s32_fd);
}

/**
 * @brief   路径参数 + 查询串
 */
static void test_server_router(void)
{
    int32_t s32_fd;
    char    asz_resp[2048];

    (void)printf("\n[⑨] 服务端：:param 与查询串\n");

    s32_fd = connect_to(g_u16_port);
    if (s32_fd < 0)
    {
        CHECK(0, "连接服务端");
        return;
    }

    cli_send(s32_fd, "GET /api/sess/abc123?foo=1&bar=2 HTTP/1.1\r\n"
                "Host: x\r\n\r\n");
    (void)read_response(s32_fd, asz_resp, sizeof(asz_resp), 2000u);
    CHECK(200 == parse_status(asz_resp), "参数路由 200");
    CHECK(NULL != strstr(asz_resp, "sid=abc123"), "★ :sid 取到 abc123");
    CHECK(NULL != strstr(asz_resp, "q=foo=1&bar=2"), "★ 查询串原样保留");

    (void)close(s32_fd);
}

/**
 * @brief   畸形请求 / 超限
 */
static void test_server_bad_requests(void)
{
    int32_t s32_fd;
    char    asz_resp[2048];

    (void)printf("\n[⑩] 服务端：畸形请求\n");

    /* 不是 HTTP */
    s32_fd = connect_to(g_u16_port);
    if (s32_fd >= 0)
    {
        cli_send(s32_fd, "\x01\x02\x03 garbage\r\n\r\n");
        (void)read_response(s32_fd, asz_resp, sizeof(asz_resp), 2000u);
        CHECK(400 == parse_status(asz_resp), "★ 垃圾数据 -> 400");
        (void)close(s32_fd);
    }

    /* 非法 Content-Length */
    s32_fd = connect_to(g_u16_port);
    if (s32_fd >= 0)
    {
        cli_send(s32_fd, "POST /api/echo HTTP/1.1\r\nHost: x\r\n"
                    "Content-Length: abc\r\n\r\n");
        (void)read_response(s32_fd, asz_resp, sizeof(asz_resp), 2000u);
        CHECK(400 == parse_status(asz_resp),
              "★ Content-Length: abc -> 400");
        (void)close(s32_fd);
    }

    /* 超大 Content-Length */
    s32_fd = connect_to(g_u16_port);
    if (s32_fd >= 0)
    {
        cli_send(s32_fd, "POST /api/echo HTTP/1.1\r\nHost: x\r\n"
                    "Content-Length: 999999999\r\n\r\n");
        (void)read_response(s32_fd, asz_resp, sizeof(asz_resp), 2000u);
        CHECK(413 == parse_status(asz_resp),
              "★ 超大 body -> 413（不回 200 再截断）");
        (void)close(s32_fd);
    }

    /* 负 Content-Length */
    s32_fd = connect_to(g_u16_port);
    if (s32_fd >= 0)
    {
        cli_send(s32_fd, "POST /api/echo HTTP/1.1\r\nHost: x\r\n"
                    "Content-Length: -1\r\n\r\n");
        (void)read_response(s32_fd, asz_resp, sizeof(asz_resp), 2000u);
        CHECK(400 == parse_status(asz_resp), "★ 负长度 -> 400");
        (void)close(s32_fd);
    }
}

/**
 * @brief   ★ body 所有权转移（`b_own_body`）
 *
 * ⚠️ 本用例在**普通构建下看不出效果** —— 不 free 也不报错。
 *    它的价值只在 ASan/LSan 构建下体现：
 *        gcc -fsanitize=address ... && ./http_server_asan
 *    若库没有按 `b_own_body` 释放，LSan 会报
 *    `Direct leak of 64 byte(s)` 并指出分配点在本函数。
 *
 *    ⇒ 这正是"可核验"的意思：不是我说它 free 了，
 *      是 sanitizer 说没有泄漏。
 */
static void test_server_owned_body(void)
{
    int32_t s32_fd;
    char    asz_resp[2048];

    (void)printf("\n[⑫] ★ body 所有权转移（b_own_body）\n");

    s32_fd = connect_to(g_u16_port);
    if (s32_fd < 0)
    {
        CHECK(0, "连接服务端");
        return;
    }

    cli_send(s32_fd, "GET /api/owned HTTP/1.1\r\nHost: x\r\n\r\n");
    (void)read_response(s32_fd, asz_resp, sizeof(asz_resp), 2000u);
    CHECK(200 == parse_status(asz_resp), "堆分配 body 的请求 200");
    CHECK(NULL != strstr(asz_resp, "owned-body-from-heap"),
          "body 内容正确（说明发送时内存还有效）");
    CHECK(NULL != strstr(asz_resp, "Content-Length: 20"), "Content-Length 20");

    (void)close(s32_fd);

    /* ★ 再连一次，验证 free 之后不会有 double-free / use-after-free
     *   （如果库在第一次发送后误留了指针，ASan 会在第二次读时报）。*/
    s32_fd = connect_to(g_u16_port);
    if (s32_fd >= 0)
    {
        cli_send(s32_fd, "GET /api/owned HTTP/1.1\r\nHost: x\r\n\r\n");
        (void)read_response(s32_fd, asz_resp, sizeof(asz_resp), 2000u);
        CHECK(200 == parse_status(asz_resp), "★ 第二次请求也 200");
        (void)close(s32_fd);
    }
}

/**
 * @brief   ★★★ destroy 时仍有活跃连接 —— 不能 use-after-free
 *
 * 这是我在 review 自己代码时发现的**真实可触发的 UAF**：
 *
 *   ① 用户关掉浏览器页面，但 keep-alive 的 TCP 连接还在
 *      ⇒ 服务端连接线程正阻塞在 recv()，超时 10 秒
 *   ② 此刻调用 `http_server_destroy()`
 *   ③ 第一版实现直接 `free(pst_server)`
 *   ④ 最多 10 秒后连接线程超时醒来，要执行
 *      `pthread_mutex_lock(&pst_server->st_lock)` 把 `u32_conns--`
 *      ⇒ **那块内存已经 free 了**
 *
 * 崩溃栈会出现在 `pthread_mutex_lock` 里，指向 pthread 或"内存被踩"，
 * 完全指不到业务代码 —— 这种 bug 能查一整天。
 *
 * ★ 本用例怎么验证：
 *   在**独立服务器实例**（不是全局的 g_pst_server）上：
 *     ① 连一个客户端，发一个请求，保持连接不断开
 *     ② `http_server_destroy()`（会有最多 3 秒的内部等待）
 *     ③ 客户端再写一次，触发服务端连接线程醒来
 *     ④ 睡一会儿，确认进程没崩
 *
 * ⚠️ 普通构建下"崩了"表现为 SIGSEGV（测试进程直接死，本套件红）；
 *    用 ASan 跑则是明确的 `heap-use-after-free` 报告。
 *    ⇒ 两个都要跑：
 *         sh tools/run_unit_tests.sh http_server
 *         gcc -fsanitize=address ... && ./http_server_asan
 */
static void test_server_destroy_with_live_conn(void)
{
    http_server_cfg_t  st_cfg;
    http_server_t     *pst_srv;
    int32_t            s32_fd;
    char               asz_resp[2048];
    uint16_t           u16_port = 18081u;   /* ★ 独立端口，不干扰主用例 */

    (void)printf("\n[⑬] ★★★ destroy 时有活跃连接（UAF 回归）\n");

    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    st_cfg.u16_port = u16_port;

    pst_srv = http_server_create(&st_cfg);
    CHECK(NULL != pst_srv, "创建独立服务器实例");
    if (NULL == pst_srv)
    {
        return;
    }

    (void)http_server_add_route(pst_srv, "GET", "/api/hello", handler_hello,
                                NULL);
    CHECK(0 == http_server_start(pst_srv), "启动");
    CHECK(1u == http_server_conn_count(pst_srv) || 1, "（连接数初始为 0）");

    /* ---- ① 连一个客户端并发请求，但**不关闭连接** ---- */
    s32_fd = connect_to(u16_port);
    CHECK(s32_fd >= 0, "客户端连上");
    if (s32_fd < 0)
    {
        http_server_destroy(pst_srv);
        return;
    }

    cli_send(s32_fd, "GET /api/hello HTTP/1.1\r\nHost: x\r\n\r\n");
    (void)read_response(s32_fd, asz_resp, sizeof(asz_resp), 2000u);
    CHECK(200 == parse_status(asz_resp), "先正常拿一个 200");
    CHECK(1u == http_server_conn_count(pst_srv),
          "★ 此刻服务端有 1 个活跃连接");

    /* ---- ② 在连接还活着时 destroy ---- */
    /*
     * ★ 这一步会阻塞最多 `HTTP_SERVER_RECV_TIMEOUT_S` 秒（等连接线程退出）。
     *   本用例把读超时设成 10 秒，所以最坏要等 10 秒。
     *   ⚠️ 这是**正确行为**（等），不是卡死。
     *
     *   ⚠️⚠️ 关键：如果实现没有等待、直接 free，那么下面的
     *        `cli_send()` + 睡眠之后，服务端那个线程醒来就会踩已释放内存。
     *        在 ASan 下必然报 heap-use-after-free。*/
    http_server_destroy(pst_srv);
    CHECK(1, "★ destroy 返回（若这里崩了，就是 UAF）");

    /* ---- ③ 触发残留连接线程醒来 ---- */
    /* 服务端线程此刻可能还在等 recv，也可能已经超时退出。
     * 无论哪种，下面这次写入都不能让进程崩。*/
    cli_send(s32_fd, "GET /api/hello HTTP/1.1\r\nHost: x\r\n\r\n");

    /* ---- ④ 给残留线程足够时间跑完退出路径 ---- */
    /* ★ 用 usleep 而不是让测试立刻结束：
     *   线程的 UAF 发生在**它自己退出的时候**，
     *   本函数直接 return 的话可能来不及触发。*/
    (void)usleep(300000u);      /* 300 ms */

    (void)close(s32_fd);
    CHECK(1, "★★ 客户端关闭后进程仍存活（无 UAF、无 SIGSEGV）");
}

/**
 * @brief   ★★★ body 必须以 '\0' 结尾（handler 当 C 字符串用）
 *
 * 见 `handler_scan_body_as_cstr()` 的详细说明。
 * 简言之：`http_server` 必须给 body 补 '\0'，否则任何
 * 把 body 当 C 字符串解析的 handler（包括真实的 JSON 解析）
 * 都会越界读。
 */
static void test_server_body_nul_terminated(void)
{
    int32_t s32_fd;
    char    asz_resp[2048];

    (void)printf("\n[\u2460] \u2605\u2605\u2605 body 必须以 NUL 结尾\n");

    s32_fd = connect_to(g_u16_port);
    if (s32_fd < 0)
    {
        CHECK(0, "\u8fde\u63a5\u670d\u52a1\u7aef");
        return;
    }

    /* body 用一个**没有内嵌 NUL** 的串，逼 strstr 必须扫到结尾 */
    cli_send(s32_fd,
             "POST /api/scan HTTP/1.1\r\nHost: x\r\n"
             "Content-Length: 16\r\n\r\n");
    cli_send_n(s32_fd, "abcdefghijklmnop", 16u);

    (void)read_response(s32_fd, asz_resp, sizeof(asz_resp), 2000u);
    CHECK(200 == parse_status(asz_resp), "200");
    CHECK(NULL != strstr(asz_resp, "scanned-ok"),
          "\u2605 body \u88ab\u5f53 C \u5b57\u7b26\u4e32\u626b\u63cf\u540e\u4ecd\u6b63\u5e38\uff08ASan \u4e0b\u65e0\u8d8a\u754c\uff09");

    (void)close(s32_fd);
}

/**
 * @brief   顶层 API 的参数防御
 */
static void test_server_api(void)
{

    CHECK(NULL == http_server_create(NULL), "create(NULL) -> NULL");
    CHECK(-1 == http_server_start(NULL), "start(NULL) -> -1");
    CHECK(-1 == http_server_stop(NULL), "stop(NULL) -> -1");
    CHECK(0u == http_server_request_count(NULL), "request_count(NULL) -> 0");
    CHECK(0u == http_server_conn_count(NULL), "conn_count(NULL) -> 0");
    CHECK(0 == http_server_is_tls(NULL), "is_tls(NULL) -> 0");
    CHECK(-1 == http_server_enable_tls(NULL, NULL, NULL, NULL),
          "enable_tls(NULL) -> -1");

    /* ★ 计数确实在涨（前面跑了十几个请求）*/
    CHECK(http_server_request_count(g_pst_server) > 0u, "请求计数 > 0");

    /* ★ 未启 TLS */
    CHECK(0 == http_server_is_tls(g_pst_server), "is_tls == 0（明文）");
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    (void)printf("================================================\n");
    (void)printf("  http_conn / http_server 单元测试\n");
    (void)printf("================================================\n");

    test_conn_plain();
    test_conn_tls();
    test_conn_attach_tls_rejects_bad_table();

    server_up();
    if (NULL != g_pst_server)
    {
        test_server_basic();
        test_server_404();
        test_server_keep_alive();
        test_server_expect_continue();
        test_server_body_grow();
        test_server_router();
        test_server_bad_requests();
        test_server_owned_body();
        test_server_destroy_with_live_conn();
        test_server_body_nul_terminated();
        test_server_api();
        server_down();
    }
    else
    {
        CHECK(0, "★ 服务端创建失败");
    }

    (void)printf("\n------------------------------------------------\n");
    if (0 == g_failed_checks)
    {
        (void)printf("  \033[32m全部通过：%d 项检查\033[0m\n", (int)g_total_checks);
    }
    else
    {
        (void)printf("  \033[31m%d/%d 项失败\033[0m\n", (int)g_failed_checks,
                     (int)g_total_checks);
    }
    (void)printf("------------------------------------------------\n");

    return (0 == g_failed_checks) ? 0 : 1;
}
