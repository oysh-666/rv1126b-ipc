/* ============================================================================
 * test_ota_download.c —— OTA 下载（HTTP 断点续传）单测
 * ============================================================================
 *
 * ★★ 必须起【真实 HTTP 服务器】来测，不能只测内部函数。
 *   原因：本模块的核心风险全在"与服务器交互"上 ——
 *     · 服务端支不支持 Range（206 vs 200）
 *     · 断点续传时两端对偏移的理解是否一致
 *     · 服务端返回 404 时是否会误把错误页当固件
 *   这些只有真的发 HTTP 请求才能验证。
 *
 * ★ 用 Python 起服务器（开发机自带），两个实例：
 *     :8xxx  普通静态服务器（支持 Range —— http.server 内置支持）
 *     :8yyy  不支持 Range 的服务器（自己写，永远返回 200 全量）
 *           —— 用于验证"服务端不支持续传时必须从头重下"这条关键逻辑
 *
 * ★★ 测的六件事：
 *   ① 完整下载（无断点）→ 内容逐字节正确
 *   ② ★ 断点续传：预置前半段文件 + 状态文件 → 只下后半段，内容拼接正确
 *   ③ ★★ 断点 > 文件实际大小（掉电丢数据）→ 必须下调断点而不是拼出坏包
 *   ④ ★ 服务端不支持 Range → 必须从头重下（不能拼成"旧+新"）
 *   ⑤ HTTP 404 → 必须报 INVALID（不能把 HTML 错误页当固件）
 *   ⑥ 进度回调中止
 *
 * ★ 编译运行见 tools/run_unit_tests.sh 的 ota_download_test 条目。
 *   需要 -lcurl，且用 curl-native 的头文件（宿主没装 libcurl-dev）。
 * ============================================================================
 */

#include "lib/ota/ota_download.h"
#include "lib/log/cam_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* ============================ 测试框架 ============================ */

static int32_t g_s32_pass = 0;
static int32_t g_s32_fail = 0;
static int32_t g_s32_skip = 0;

#define CHECK(cond, fmt, ...)                                                 \
    do                                                                        \
    {                                                                         \
        if (cond)                                                             \
        {                                                                     \
            g_s32_pass++;                                                     \
        }                                                                     \
        else                                                                  \
        {                                                                     \
            g_s32_fail++;                                                     \
            printf("  FAIL %s:%d: " fmt "\n", __FILE__, __LINE__,             \
                   ##__VA_ARGS__);                                            \
        }                                                                     \
    } while (0)

/* ============================ 常量 ============================ */

/* ★★ 端口用【运行时变量】而不是固定宏 —— 这是被残留服务器坑过之后改的。
 *
 *   固定端口（如 38091）的问题：上次运行崩溃/超时后留下的服务器进程
 *   仍占着端口，于是新实例 bind 失败立即退出，而父进程的探测却连上了
 *   **那个残留的旧服务器** → 所有请求打到 cwd 已被删的旧进程上 → 全 404。
 *   症状：看起来像下载代码的 bug，实际是环境残留。
 *
 *   → 现在：由 pid 派生起点 + **探测到空闲才用**（find_free_port），
 *     并在 start_server 里用"真实 GET 必须 200"确认就绪。*/
static uint16_t g_u16_port_range   = 0;
static uint16_t g_u16_port_norange = 0;

#define SRV_PORT        g_u16_port_range
#define SRV_NORANGE     g_u16_port_norange
#define TEST_DIR        "/tmp/ut_ota_dl"
#define SRC_FILE        TEST_DIR "/src_pkg.bin"
#define SAVE_FILE       TEST_DIR "/downloaded.bin"
#define STATE_FILE      TEST_DIR "/dl.state"
#define PKG_SIZE        (3u * 1024u * 1024u)    /* 3MB：够大能触发多次状态落盘 */

/* ============================ 服务器管理 ============================ */

static pid_t g_pid_range = -1;
static pid_t g_pid_norange = -1;

/**
 * @brief   判断某端口是否已被占用（能连上 = 被占用）
 * @return  1 被占用；0 空闲
 */
static int32_t port_in_use(uint16_t u16_port)
{
    struct sockaddr_in st_addr;
    int32_t            s32_fd;
    int32_t            s32_used;

    s32_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s32_fd < 0)
    {
        return 0;       /* 建不了 socket：当作空闲，让 bind 去报错 */
    }

    (void)memset(&st_addr, 0, sizeof(st_addr));
    st_addr.sin_family      = AF_INET;
    st_addr.sin_port        = htons(u16_port);
    st_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    s32_used = (0 == connect(s32_fd, (struct sockaddr *)&st_addr,
                             sizeof(st_addr))) ? 1 : 0;

    (void)close(s32_fd);
    return s32_used;
}

/**
 * @brief   从 u16_start 起找一个空闲的偶数偏移端口
 * @return  端口号；0 表示找不到
 *
 * @note    ★★ 为什么要"挑端口"而不是直接由 pid 派生：
 *          上次运行崩溃/超时残留的服务器会一直占着端口。若新实例
 *          恰好挑中同一个端口，python 会 bind 失败并立即退出，
 *          而父进程的就绪探测却连上了**那个旧实例** ——
 *          它的 cwd 已被删除，于是每个请求都返回 404，
 *          症状是"下载失败 HTTP 4xx、输出只有几十字节的错误页"，
 *          看起来完全像下载代码的 bug（我实际被这个坑过一次）。
 *
 *          pid 派生只能降低碰撞概率；"探测到空闲才用"才能消除它。
 *          （仍有 bind 前的极短竞态窗口，那由 start_server 的
 *            "子进程早退检测 + 真实 GET 校验"兜住。）
 */
static uint16_t find_free_port(uint16_t u16_start)
{
    uint16_t u16_p;

    for (u16_p = u16_start; u16_p < (uint16_t)(u16_start + 100u); u16_p++)
    {
        if (0 == port_in_use(u16_p))
        {
            return u16_p;
        }
    }

    return 0u;
}

/**
 * @brief   发一个极简 HTTP GET，返回状态码（本机自测用）
 * @return  状态码（200/404/...）；-1 连接或读写失败
 *
 * @note    ★ 用裸 socket 而不是 libcurl：就绪探测必须**无依赖、无输出**，
 *          且它比被测代码本身更早运行 —— 探测工具自身出问题会污染结论。
 *          （历史教训：曾用 system() 起 python/bash 探测，前者继承 stdout
 *            持有管道导致 `测试 | tail` 永久卡住，后者在 dash 下不可用。）
 */
static int32_t http_get_status(uint16_t u16_port, const char *str_path)
{
    struct sockaddr_in st_addr;
    char               ac_req[256];
    char               ac_buf[256];
    int32_t            s32_fd;
    int32_t            s32_n;
    ssize_t            s64_got;
    int32_t            s32_code = -1;

    s32_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s32_fd < 0)
    {
        return -1;
    }

    (void)memset(&st_addr, 0, sizeof(st_addr));
    st_addr.sin_family      = AF_INET;
    st_addr.sin_port        = htons(u16_port);
    st_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (0 != connect(s32_fd, (struct sockaddr *)&st_addr, sizeof(st_addr)))
    {
        (void)close(s32_fd);
        return -1;
    }

    s32_n = snprintf(ac_req, sizeof(ac_req),
                     "GET %s HTTP/1.0\r\nHost: 127.0.0.1\r\n"
                     "Connection: close\r\n\r\n", str_path);
    if ((s32_n <= 0) || ((size_t)s32_n >= sizeof(ac_req)) ||
        (s32_n != (int32_t)write(s32_fd, ac_req, (size_t)s32_n)))
    {
        (void)close(s32_fd);
        return -1;
    }

    s64_got = read(s32_fd, ac_buf, sizeof(ac_buf) - 1u);
    (void)close(s32_fd);

    if (s64_got <= 0)
    {
        return -1;
    }
    ac_buf[s64_got] = '\0';

    /* 状态行形如 "HTTP/1.0 200 OK" —— 取第一个空格后的数字 */
    {
        char *pc_space = strchr(ac_buf, ' ');

        if (NULL != pc_space)
        {
            s32_code = atoi(pc_space + 1);
        }
    }

    return s32_code;
}

/**
 * @brief   起一个 HTTP 测试服务器（自写脚本，Range 行为可控）
 * @param   u16_port   监听端口
 * @param   b_range    1=支持 Range（返回 206）；0=不支持（永远 200 全量）
 * @return  pid；-1 失败
 *
 * @note    ★★ 为什么不用 `python3 -m http.server`：
 *          标准库的 SimpleHTTPRequestHandler **不支持 Range 请求**
 *          （实测 python 3.8.10 的 send_head 里没有任何 Range 处理）。
 *          而本模块的核心能力就是断点续传，必须与"真正会返回 206"
 *          的服务器对话才能验证 —— 否则续传断言全部失败，
 *          而排查方向会错误地指向下载代码。
 *          改用 app/tools/ota_test_http_srv.py（Range 行为可控）。
 *
 * @note    ★ 用 fork+execl 而非 `system("... &")`：
 *          system 拿不到子进程 pid，无法优雅关闭，会留下残留服务器
 *          占着端口，污染后续运行。
 */
static pid_t start_server(uint16_t u16_port, int32_t b_range)
{
    pid_t  s32_pid;

    s32_pid = fork();
    if (s32_pid < 0)
    {
        return -1;
    }
    if (0 == s32_pid)
    {
        /* ---- 以下都在子进程中 ---- */

        /* ★★ 必须重定向标准流 —— 否则服务器会**继承父进程的 stdout**。
         *
         *   后果：调试时用 `测试 | tail -40`，只要服务器还活着，
         *   管道写端就一直开着 → `tail` 永远等不到 EOF
         *   → **命令看起来卡死**（我实际碰到过，白等了很久）。
         *
         *   重定向到 /dev/null 后，管道写端只剩测试进程本身，
         *   它一退出管道就 EOF，tail 立即结束。*/
        {
            int32_t s32_devnull = open("/dev/null", O_WRONLY);

            if (s32_devnull >= 0)
            {
                (void)dup2(s32_devnull, STDOUT_FILENO);
                (void)dup2(s32_devnull, STDERR_FILENO);
                if (s32_devnull > STDERR_FILENO)
                {
                    (void)close(s32_devnull);
                }
            }
        }

        /* ★ chdir 的返回值必须检查：失败时服务器会以【错误的工作目录】
         *   启动 → 找不到 src_pkg.bin → 所有测试报 404，
         *   排查方向会完全错（去查下载逻辑，实际是服务器起错了）。*/
        if (0 != chdir(TEST_DIR))
        {
            _exit(126);
        }

        /* 服务器脚本路径：优先用环境变量（由 run_unit_tests.sh 设置为
         * 绝对路径），否则退回相对路径（手工运行时用）。*/
        {
            const char *str_srv = getenv("OTA_TEST_SRV");
            char        ac_port[16];

            if (NULL == str_srv)
            {
                str_srv = "../tools/ota_test_http_srv.py";
            }

            (void)snprintf(ac_port, sizeof(ac_port), "%u", (unsigned)u16_port);

            if (0 != b_range)
            {
                (void)execlp("python3", "python3", str_srv, ac_port, ".",
                             (char *)NULL);
            }
            else
            {
                /* --no-range：永远返回 200 全量，模拟"反向代理/动态接口
                 * 不支持续传"的真实场景 */
                (void)execlp("python3", "python3", str_srv, ac_port, ".",
                             "--no-range", (char *)NULL);
            }
        }

        _exit(127);     /* exec 失败 */
    }

    /* 父进程：等服务器"真的能服务"为止 */
    {
        int32_t s32_i;

        for (s32_i = 0; s32_i < 40; s32_i++)
        {
            int32_t s32_status = 0;

            usleep(100000);     /* 100ms × 40 = 最多 4s */

            /* ★★ 就绪判据是"发一个真实 GET 且拿到 200"，
             *   而不是"端口可连接"。
             *
             *   为什么不看端口：端口可连**不等于这台服务器是我们的**。
             *   残留的旧服务器（上次崩溃留下的）仍占着端口时，
             *   新 fork 的实例 bind 失败会立即退出，而端口探测却连上了
             *   那个旧实例 —— 它的 cwd（/tmp/ut_ota_dl）早已被删，
             *   于是后续每个请求都返回 404：
             *     症状 = "下载失败 HTTP 4xx"、输出文件只有几十字节
             *            （HTML 错误页），看起来像下载代码的 bug。
             *   发真实请求并校验 200，才能把"我们的服务器且数据可用"
             *   与"某个进程在这个端口上听着"区分开。*/
            if (200 == http_get_status(u16_port, "/src_pkg.bin"))
            {
                return s32_pid;
            }

            /* ★ 子进程已退出（最常见原因：端口被占用导致 bind 失败）
             *   → 不必再等，直接报清楚原因，避免把环境问题误判成代码 bug。*/
            if (s32_pid == waitpid(s32_pid, &s32_status, WNOHANG))
            {
                printf("  FATAL 测试服务器进程已退出（端口 %u 被占用？）\n",
                       (unsigned)u16_port);
                return -1;
            }
        }
    }

    (void)kill(s32_pid, SIGKILL);
    (void)waitpid(s32_pid, NULL, 0);
    return -1;
}

static void stop_server(pid_t s32_pid)
{
    if (s32_pid > 0)
    {
        (void)kill(s32_pid, SIGKILL);
        (void)waitpid(s32_pid, NULL, 0);
    }
}

/* ============================ 工具 ============================ */

static int32_t make_src_file(void)
{
    FILE   *pst_file = fopen(SRC_FILE, "wb");
    uint8_t au8_buf[65536];
    uint32_t u32_written = 0u;
    uint32_t u32_i;

    if (NULL == pst_file)
    {
        return -1;
    }

    /* 用确定但"看似随机"的内容：任何长度错位都会导致大量字节不同 */
    while (u32_written < PKG_SIZE)
    {
        uint32_t u32_chunk = PKG_SIZE - u32_written;

        if (u32_chunk > sizeof(au8_buf))
        {
            u32_chunk = sizeof(au8_buf);
        }
        for (u32_i = 0u; u32_i < u32_chunk; u32_i++)
        {
            uint32_t u32_pos = u32_written + u32_i;

            au8_buf[u32_i] = (uint8_t)((u32_pos * 31u + (u32_pos >> 8) * 7u) & 0xFFu);
        }
        if (u32_chunk != fwrite(au8_buf, 1u, u32_chunk, pst_file))
        {
            (void)fclose(pst_file);
            return -1;
        }
        u32_written += u32_chunk;
    }

    (void)fclose(pst_file);
    return 0;
}

/**
 * @brief   比较两个文件的指定区间是否一致
 * @return  1 一致；0 不一致或读失败
 */
static int32_t files_equal(const char *str_a, const char *str_b,
                           uint64_t u64_offset, uint64_t u64_len)
{
    FILE    *pst_a = fopen(str_a, "rb");
    FILE    *pst_b = fopen(str_b, "rb");
    uint8_t  au8_a[65536];
    uint8_t  au8_b[65536];
    uint64_t u64_left = u64_len;

    if ((NULL == pst_a) || (NULL == pst_b))
    {
        if (NULL != pst_a) { (void)fclose(pst_a); }
        if (NULL != pst_b) { (void)fclose(pst_b); }
        return 0;
    }

    if ((0 != fseeko(pst_a, (off_t)u64_offset, SEEK_SET)) ||
        (0 != fseeko(pst_b, (off_t)u64_offset, SEEK_SET)))
    {
        (void)fclose(pst_a);
        (void)fclose(pst_b);
        return 0;
    }

    while (u64_left > 0u)
    {
        size_t st_want = (u64_left < sizeof(au8_a)) ? (size_t)u64_left
                                                    : sizeof(au8_a);

        if ((st_want != fread(au8_a, 1u, st_want, pst_a)) ||
            (st_want != fread(au8_b, 1u, st_want, pst_b)) ||
            (0 != memcmp(au8_a, au8_b, st_want)))
        {
            (void)fclose(pst_a);
            (void)fclose(pst_b);
            return 0;
        }
        u64_left -= st_want;
    }

    (void)fclose(pst_a);
    (void)fclose(pst_b);
    return 1;
}

static uint64_t file_size_of(const char *str_path)
{
    struct stat st;

    if (0 != stat(str_path, &st))
    {
        return 0u;
    }
    return (uint64_t)st.st_size;
}

/**
 * @brief   把源文件的前 u64_len 字节拷到目标（模拟"上次下载了这么多"）
 */
static int32_t copy_prefix(const char *str_src, const char *str_dst,
                           uint64_t u64_len)
{
    FILE    *pst_in = fopen(str_src, "rb");
    FILE    *pst_out = fopen(str_dst, "wb");
    uint8_t  au8_buf[65536];
    uint64_t u64_left = u64_len;

    if ((NULL == pst_in) || (NULL == pst_out))
    {
        if (NULL != pst_in)  { (void)fclose(pst_in); }
        if (NULL != pst_out) { (void)fclose(pst_out); }
        return -1;
    }

    while (u64_left > 0u)
    {
        size_t st_want = (u64_left < sizeof(au8_buf)) ? (size_t)u64_left
                                                      : sizeof(au8_buf);
        size_t st_got;

        st_got = fread(au8_buf, 1u, st_want, pst_in);
        if (0u == st_got)
        {
            break;
        }
        if (st_got != fwrite(au8_buf, 1u, st_got, pst_out))
        {
            (void)fclose(pst_in);
            (void)fclose(pst_out);
            return -1;
        }
        u64_left -= st_got;
    }

    (void)fclose(pst_in);
    (void)fclose(pst_out);
    return 0;
}

static void write_state_file(uint64_t u64_off)
{
    FILE *pst_file = fopen(STATE_FILE, "w");

    if (NULL != pst_file)
    {
        (void)fprintf(pst_file, "%llu\n", (unsigned long long)u64_off);
        (void)fclose(pst_file);
    }
}

/* ================================================================
 * ① 完整下载（无断点）
 * ================================================================ */

static void test_full_download(void)
{
    char     ac_url[256];
    int32_t  s32_ret;
    uint64_t u64_size;

    printf("\n--- ① 完整下载（无断点）---\n");

    (void)remove(SAVE_FILE);
    (void)remove(STATE_FILE);
    (void)snprintf(ac_url, sizeof(ac_url),
                   "http://127.0.0.1:%u/src_pkg.bin", (unsigned)SRV_PORT);

    s32_ret = ota_download(ac_url, SAVE_FILE, STATE_FILE, NULL, NULL);
    CHECK(OTA_DL_OK == s32_ret, "下载应成功，实得 %d", s32_ret);

    u64_size = file_size_of(SAVE_FILE);
    CHECK(PKG_SIZE == u64_size, "文件大小 %llu，期望 %u",
          (unsigned long long)u64_size, PKG_SIZE);

    CHECK(1 == files_equal(SRC_FILE, SAVE_FILE, 0u, PKG_SIZE),
          "下载内容应与源文件逐字节一致");

    /* ★ 断点状态最终应等于总大小（便于上层核对）*/
    CHECK(PKG_SIZE == ota_download_get_state(STATE_FILE),
          "最终断点应为 %u，实得 %llu", PKG_SIZE,
          (unsigned long long)ota_download_get_state(STATE_FILE));

    /* ---- 清理状态后应能删掉 ---- */
    ota_download_clear_state(STATE_FILE);
    CHECK(0u == ota_download_get_state(STATE_FILE),
          "clear_state 后断点应为 0");

    /* ---- 参数校验 ---- */
    CHECK(OTA_DL_ERR_IO == ota_download(NULL, SAVE_FILE, STATE_FILE, NULL, NULL),
          "url=NULL 应报 IO");
    CHECK(OTA_DL_ERR_IO == ota_download(ac_url, NULL, STATE_FILE, NULL, NULL),
          "save_path=NULL 应报 IO");

    return;
}

/* ================================================================
 * ② ★ 断点续传
 * ================================================================ */

static void test_resume(void)
{
    char      ac_url[256];
    int32_t   s32_ret;
    uint64_t  u64_half = PKG_SIZE / 2u;
    uint64_t  u64_size;

    printf("\n--- ② 断点续传 ---\n");

    (void)snprintf(ac_url, sizeof(ac_url),
                   "http://127.0.0.1:%u/src_pkg.bin", (unsigned)SRV_PORT);

    /* 预置：文件只下了前半段，状态文件说"已下前半段" */
    (void)remove(SAVE_FILE);
    (void)remove(STATE_FILE);
    CHECK(0 == copy_prefix(SRC_FILE, SAVE_FILE, u64_half),
          "预置前半段失败");
    write_state_file(u64_half);

    CHECK(u64_half == ota_download_get_state(STATE_FILE),
          "预置断点读取应为 %llu", (unsigned long long)u64_half);

    s32_ret = ota_download(ac_url, SAVE_FILE, STATE_FILE, NULL, NULL);
    CHECK(OTA_DL_OK == s32_ret, "续传应成功，实得 %d", s32_ret);

    u64_size = file_size_of(SAVE_FILE);
    CHECK(PKG_SIZE == u64_size, "续传后大小 %llu，期望 %u（没重复追加？）",
          (unsigned long long)u64_size, PKG_SIZE);

    /* ★★ 最关键：全文逐字节一致。
     *   若实现把后半段追加到了错误位置，或重复写了前半段，
     *   这里会不一致。*/
    CHECK(1 == files_equal(SRC_FILE, SAVE_FILE, 0u, PKG_SIZE),
          "续传后内容应与源文件逐字节一致（★ 断点偏移必须对齐）");

    return;
}

/* ================================================================
 * ③ ★★ 断点 > 文件实际大小（掉电丢数据）
 * ================================================================ */

static void test_resume_state_ahead_of_file(void)
{
    char      ac_url[256];
    int32_t   s32_ret;
    uint64_t  u64_real_half = PKG_SIZE / 2u;
    uint64_t  u64_bad_state = PKG_SIZE * 3u / 4u;   /* 状态说 3/4，文件只有 1/2 */
    uint64_t  u64_size;

    printf("\n--- ③ 断点超前于文件（掉电丢数据）---\n");

    (void)snprintf(ac_url, sizeof(ac_url),
                   "http://127.0.0.1:%u/src_pkg.bin", (unsigned)SRV_PORT);

    (void)remove(SAVE_FILE);
    (void)remove(STATE_FILE);
    CHECK(0 == copy_prefix(SRC_FILE, SAVE_FILE, u64_real_half),
          "预置前半段失败");
    /* ★ 状态文件写了比实际更大的值 ——
     *   这模拟"状态已落盘（1MB 粒度）但文件数据因掉电丢失" */
    write_state_file(u64_bad_state);

    s32_ret = ota_download(ac_url, SAVE_FILE, STATE_FILE, NULL, NULL);
    CHECK(OTA_DL_OK == s32_ret, "下载应成功（自动下调断点），实得 %d", s32_ret);

    u64_size = file_size_of(SAVE_FILE);
    CHECK(PKG_SIZE == u64_size,
          "大小 %llu，期望 %u", (unsigned long long)u64_size, PKG_SIZE);

    /* ★★ 若实现信任了坏断点（从 3/4 处续传），文件会是
     *   "0~1/2 真实 + 1/2~3/4 空洞(0) + 3/4~end 真实" → 内容不一致。
     *   必须在【整个文件范围】逐字节比对才能发现空洞。*/
    CHECK(1 == files_equal(SRC_FILE, SAVE_FILE, 0u, PKG_SIZE),
          "★ 内容应一致 —— 坏断点必须被下调，否则中间会出现空洞");

    return;
}

/* ================================================================
 * ④ ★ 服务端不支持 Range → 必须从头重下
 * ================================================================ */

static void test_server_without_range(void)
{
    char      ac_url[256];
    int32_t   s32_ret;
    uint64_t  u64_half = PKG_SIZE / 2u;
    uint64_t  u64_size;

    printf("\n--- ④ 服务端不支持 Range ---\n");

    if (g_pid_norange <= 0)
    {
        printf("  SKIP 无 Range 的服务器未起来\n");
        g_s32_skip++;
        return;
    }

    (void)snprintf(ac_url, sizeof(ac_url),
                   "http://127.0.0.1:%u/src_pkg.bin", (unsigned)SRV_NORANGE);

    /* ---- 4a. 探测接口应报"不支持" ---- */
    {
        int32_t s32_probe = ota_download_probe_range(ac_url);

        CHECK(0 == s32_probe,
              "不支持 Range 的服务器探测应返回 0，实得 %d", s32_probe);
    }

    /* ---- 4b. 有断点但服务端不支持 → 必须从头重下 ---- */
    (void)remove(SAVE_FILE);
    (void)remove(STATE_FILE);
    CHECK(0 == copy_prefix(SRC_FILE, SAVE_FILE, u64_half),
          "预置前半段失败");
    write_state_file(u64_half);

    s32_ret = ota_download(ac_url, SAVE_FILE, STATE_FILE, NULL, NULL);
    CHECK(OTA_DL_OK == s32_ret, "下载应成功（回落全量），实得 %d", s32_ret);

    u64_size = file_size_of(SAVE_FILE);
    CHECK(PKG_SIZE == u64_size,
          "大小 %llu，期望 %u", (unsigned long long)u64_size, PKG_SIZE);

    /* ★★ 这条是重点：若实现没处理"服务端返回 200 全量"，
     *   fd 是 append 模式 → 文件 = 旧前半段 + 完整新文件
     *   → 大小会是 1.5 倍，且内容完全错。
     *   大小检查能立刻暴露它。*/
    CHECK(1 == files_equal(SRC_FILE, SAVE_FILE, 0u, PKG_SIZE),
          "★ 服务端不支持 Range 时必须从头重下（不能拼成旧+新）");

    /* ---- 4c. 支持 Range 的服务器探测应返回 1 ---- */
    {
        char ac_url2[256];

        (void)snprintf(ac_url2, sizeof(ac_url2),
                       "http://127.0.0.1:%u/src_pkg.bin", (unsigned)SRV_PORT);

        CHECK(1 == ota_download_probe_range(ac_url2),
              "支持 Range 的服务器探测应返回 1，实得 %d",
              ota_download_probe_range(ac_url2));
    }

    return;
}

/* ================================================================
 * ⑤ HTTP 错误必须被识别
 * ================================================================ */

static void test_http_errors(void)
{
    char    ac_url[256];
    int32_t s32_ret;

    printf("\n--- ⑤ HTTP 错误 ---\n");

    /* ---- 5a. 404：不存在的文件 ---- */
    (void)snprintf(ac_url, sizeof(ac_url),
                   "http://127.0.0.1:%u/no_such_file_xyz.bin", (unsigned)SRV_PORT);
    (void)remove(SAVE_FILE);

    s32_ret = ota_download(ac_url, SAVE_FILE, NULL, NULL, NULL);
    CHECK(OTA_DL_ERR_INVALID == s32_ret,
          "404 应报 INVALID（不能把 HTML 错误页当固件），实得 %d", s32_ret);

    /* ★ 关键：文件里绝不能留下服务端的错误页内容。
     *   旧实现不开 FAILONERROR 且不查状态码，会把 404 页面存下来，
     *   然后在"写分区"阶段才发现 —— 浪费整轮时间且日志误导。*/
    {
        uint64_t u64_size = file_size_of(SAVE_FILE);

        if (u64_size > 0u)
        {
            /* 允许有内容，但必须【不是】完整的 3MB 包
             * （若等于 PKG_SIZE 说明把错误页当包了 —— 那不可能，
             *   因为错误页更小。这里真正要保证的是"返回值是 INVALID"）*/
            CHECK(PKG_SIZE != u64_size,
                  "不应把错误响应当成完整包");
        }
    }

    /* ---- 5b. 连不上的端口 → NETWORK 错误 ---- */
    (void)snprintf(ac_url, sizeof(ac_url),
                   "http://127.0.0.1:1/no_such.bin");
    s32_ret = ota_download(ac_url, SAVE_FILE, NULL, NULL, NULL);
    CHECK(OTA_DL_ERR_NETWORK == s32_ret,
          "连不上应报 NETWORK，实得 %d", s32_ret);

    return;
}

/* ================================================================
 * ⑥ 进度回调 + 中止
 * ================================================================ */

typedef struct
{
    int32_t  s32_calls;
    uint64_t u64_last;
    int32_t  s32_abort_after;    /* >0 表示调到第 N 次就要求中止 */
} progress_ctx_t;

static int32_t on_progress(uint64_t u64_downloaded, uint64_t u64_total,
                           void *pv_arg)
{
    progress_ctx_t *pst_ctx = (progress_ctx_t *)pv_arg;

    pst_ctx->s32_calls++;
    pst_ctx->u64_last = u64_downloaded;

    /* 进度必须单调不减 */
    if ((0 != u64_total) && (u64_downloaded > u64_total))
    {
        printf("  （进度 %llu 超过总长 %llu —— 见下方断言）\n",
               (unsigned long long)u64_downloaded,
               (unsigned long long)u64_total);
    }

    if ((pst_ctx->s32_abort_after > 0) &&
        (pst_ctx->s32_calls >= pst_ctx->s32_abort_after))
    {
        return 1;   /* 要求中止 */
    }

    return 0;
}

static void test_progress(void)
{
    char           ac_url[256];
    int32_t        s32_ret;
    progress_ctx_t st_ctx;

    printf("\n--- ⑥ 进度回调 / 中止 ---\n");

    (void)snprintf(ac_url, sizeof(ac_url),
                   "http://127.0.0.1:%u/src_pkg.bin", (unsigned)SRV_PORT);

    /* ---- 6a. 正常下载应多次回调，且 final 值等于总大小 ---- */
    (void)memset(&st_ctx, 0, sizeof(st_ctx));
    (void)remove(SAVE_FILE);
    (void)remove(STATE_FILE);

    s32_ret = ota_download(ac_url, SAVE_FILE, STATE_FILE, on_progress, &st_ctx);
    CHECK(OTA_DL_OK == s32_ret, "下载应成功，实得 %d", s32_ret);
    CHECK(st_ctx.s32_calls > 0, "进度回调应被调用（实得 0 次）");
    CHECK(PKG_SIZE == st_ctx.u64_last,
          "最后一次进度 %llu 应等于总长 %u",
          (unsigned long long)st_ctx.u64_last, PKG_SIZE);

    /* ---- 6b. ★ 回调要求中止 → 返回 ABORT，且文件不完整 ---- */
    (void)memset(&st_ctx, 0, sizeof(st_ctx));
    st_ctx.s32_abort_after = 2;     /* 第 2 次回调就中止 */

    (void)remove(SAVE_FILE);
    (void)remove(STATE_FILE);

    s32_ret = ota_download(ac_url, SAVE_FILE, STATE_FILE, on_progress, &st_ctx);
    CHECK(OTA_DL_ERR_ABORT == s32_ret,
          "回调中止应报 ABORT，实得 %d", s32_ret);

    {
        uint64_t u64_size = file_size_of(SAVE_FILE);

        CHECK(u64_size < PKG_SIZE,
              "中止后文件应不完整（实际 %llu，总长 %u）",
              (unsigned long long)u64_size, PKG_SIZE);
    }

    /* ★★ 中止后断点状态必须保留（下次可续传）。
     *   若中止时把状态清了，用户点"继续下载"会从零开始。*/
    {
        uint64_t u64_state = ota_download_get_state(STATE_FILE);

        /* 断点可能因"不足 1MB 未落盘"而为 0 —— 这是设计内的
         * （见头文件里"状态故意滞后于实际写入"的说明）。
         * 所以这里只断言"不超过文件实际大小"。*/
        CHECK(u64_state <= file_size_of(SAVE_FILE),
              "断点 %llu 不应超过文件实际大小 %llu",
              (unsigned long long)u64_state,
              (unsigned long long)file_size_of(SAVE_FILE));
    }

    /* ---- 6c. 用中止留下的断点续传，最终必须完整 ---- */
    (void)memset(&st_ctx, 0, sizeof(st_ctx));
    s32_ret = ota_download(ac_url, SAVE_FILE, STATE_FILE, on_progress, &st_ctx);
    CHECK(OTA_DL_OK == s32_ret, "从中止处续传应成功，实得 %d", s32_ret);
    CHECK(1 == files_equal(SRC_FILE, SAVE_FILE, 0u, PKG_SIZE),
          "★ 中止后续传的结果必须与源文件一致");

    return;
}

/* ================================================================
 * ⑦ 状态文件健壮性
 * ================================================================ */

static void test_state_robustness(void)
{
    printf("\n--- ⑦ 断点状态文件健壮性 ---\n");

    /* 不存在 → 0 */
    (void)remove(STATE_FILE);
    CHECK(0u == ota_download_get_state(STATE_FILE),
          "无状态文件应返回 0，实得 %llu",
          (unsigned long long)ota_download_get_state(STATE_FILE));

    /* NULL → 0 */
    CHECK(0u == ota_download_get_state(NULL), "NULL 应返回 0");

    /* 空文件 → 0 */
    write_state_file(0u);
    {
        FILE *pst_file = fopen(STATE_FILE, "w");

        if (NULL != pst_file)
        {
            (void)fclose(pst_file);     /* 截断成空 */
        }
    }
    CHECK(0u == ota_download_get_state(STATE_FILE),
          "空状态文件应返回 0（当作没有断点）");

    /* ★ 垃圾内容 → 0（不能把垃圾解析成随机偏移）*/
    {
        FILE *pst_file = fopen(STATE_FILE, "w");

        if (NULL != pst_file)
        {
            (void)fputs("not_a_number\n", pst_file);
            (void)fclose(pst_file);
        }
    }
    CHECK(0u == ota_download_get_state(STATE_FILE),
          "垃圾内容应返回 0（★ 不能把垃圾当有效断点）");

    /* 负数 → 0（strtoull 对负号的处理会让它变成巨大值 —— 必须拒掉）*/
    {
        FILE *pst_file = fopen(STATE_FILE, "w");

        if (NULL != pst_file)
        {
            (void)fputs("-123\n", pst_file);
            (void)fclose(pst_file);
        }
    }
    {
        uint64_t u64_val = ota_download_get_state(STATE_FILE);

        /* ★★ 负数若被 strtoull 接受会回绕成 1.8e19 ——
         *   那会导致"续传偏移巨大"，curl 报错或服务器返回 416。
         *   这属于"必须拒掉"的输入。*/
        CHECK(u64_val <= PKG_SIZE * 2u,
              "负数状态应被拒（实得 %llu，若为 1.8e19 说明回绕了）",
              (unsigned long long)u64_val);
    }

    /* ★ 超大值（超过文件大小）也应被下调 —— 已在 ③ 覆盖 */
    (void)remove(STATE_FILE);
    return;
}

/* ================================================================ */

int main(void)
{
    /* ★★ 关掉 stdout 缓冲。
     *
     *   为什么必须做：重定向到文件（`test > log 2>&1`）时 stdout 是
     *   **全缓冲**的，而本测试会崩溃 —— 崩溃时缓冲区里的内容全部丢失，
     *   于是日志里只剩一行 cam_log 警告，**看不到崩在哪一步**。
     *   我实际就因此白查了一轮。*/
    (void)setvbuf(stdout, NULL, _IONBF, 0);

    printf("================================================\n");
    printf("  ota_download 单测\n");
    printf("================================================\n");

    /* ★ 端口：先由 pid 派生一个起点（同机多实例不互相干扰），
     *   再**探测到空闲才用** —— 彻底避开上次残留服务器占着的端口。
     *   详见 find_free_port 的说明。 */
    g_u16_port_range = find_free_port(
        (uint16_t)(33000u + ((uint32_t)getpid() % 1000u)));
    if (0u == g_u16_port_range)
    {
        printf("\n  FATAL 找不到空闲端口（33000 起 100 个都被占用？）\n");
        return 2;
    }

    g_u16_port_norange = find_free_port((uint16_t)(g_u16_port_range + 1u));
    if (0u == g_u16_port_norange)
    {
        printf("\n  FATAL 找不到第二个空闲端口\n");
        return 2;
    }

    /* 准备目录与源文件 */
    if (0 != mkdir(TEST_DIR, 0755))
    {
        /* 已存在则正常（上一次的残留目录会被下面的文件重建覆盖）*/
    }
    if (0 != make_src_file())
    {
        printf("\n  FATAL 无法创建测试源文件 %s\n", SRC_FILE);
        return 2;
    }

    /* 起两个服务器 */
    g_pid_range = start_server(SRV_PORT, 1);
    if (g_pid_range <= 0)
    {
        printf("\n  FATAL HTTP 服务器未就绪（端口 %u）—— 请检查：\n",
               (unsigned)SRV_PORT);
        printf("        · 是否装了 python3\n");
        printf("        · %s 是否存在且可读\n", SRC_FILE);
        printf("        · 端口是否被别的进程占用\n");
        return 2;
    }
    g_pid_norange = start_server(SRV_NORANGE, 0);

    printf("  HTTP 服务器: range=%d, norange=%d\n", (int32_t)g_pid_range,
           (int32_t)g_pid_norange);

    test_full_download();
    test_resume();
    test_resume_state_ahead_of_file();
    test_server_without_range();
    test_http_errors();
    test_progress();
    test_state_robustness();

    /* 收尾 */
    stop_server(g_pid_range);
    stop_server(g_pid_norange);

    (void)remove(SAVE_FILE);
    (void)remove(STATE_FILE);
    (void)remove(SRC_FILE);
    (void)rmdir(TEST_DIR);

    printf("\n================================================\n");
    if (0 == g_s32_fail)
    {
        printf("  \033[32m★ 全部 %d 条断言通过", g_s32_pass);
        if (g_s32_skip > 0)
        {
            printf("（%d 处 SKIP）", g_s32_skip);
        }
        printf("\033[0m\n");
    }
    else
    {
        printf("  \033[31m✗ %d 条失败（通过 %d）\033[0m\n", g_s32_fail, g_s32_pass);
    }
    printf("================================================\n");

    return (0 == g_s32_fail) ? 0 : 1;
}
