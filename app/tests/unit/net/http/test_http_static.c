/**
 * @file    test_http_static.c
 * @brief   静态文件服务单元测试（★ 宿主机可跑，无网络无 GStreamer）
 * @author  oysh
 * @date    2026-11-01
 *
 * 运行：
 *   sh tools/run_unit_tests.sh http_static
 *
 * ★ 本测试的第一价值是**把路径穿越攻击串全过一遍**。
 *   `http_static_resolve_path()` 是纯函数（不碰文件系统），
 *   所以攻击串可以离线穷举 —— 这是把它拆成纯函数的直接收益。
 *
 * ★ 第二价值：验证 `st_size` 是**唯一真相**（问题 #17 的形态）。
 *   旧实现里"读文件缓冲上限"和"声称的 Content-Length"取自两个
 *   不同常量，于是能返回 200 + `Content-Length: 8192`
 *   但只写了 4096 字节 —— 客户端报 ERR_CONTENT_LENGTH_MISMATCH。
 *   现在 `http_static_open()` 把 `st_size` 填进结构体，
 *   调用方拿不到"另一个独立的大小"。
 */

#include "lib/net/http/http_static.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ================================================================
 * 测试框架（与项目其它单测一致）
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
 * 夹具：临时目录
 * ================================================================ */

static char g_asz_tmpdir[256];

/**
 * @brief   建一个临时目录 + 若干文件
 *
 * ★ 用 mkdtemp 而不是固定路径 `/tmp/test_static`：
 *   固定的路径在并发跑测试（或上一次残留）时会互相干扰。
 */
static void make_tmpdir(void)
{
    char    asz_path[512];
    int     fd;
    ssize_t s64_wr;

    (void)snprintf(g_asz_tmpdir, sizeof(g_asz_tmpdir), "/tmp/http_static_XXXXXX");
    if (NULL == mkdtemp(g_asz_tmpdir))
    {
        (void)printf("  \033[31m无法创建临时目录，测试无法继续\033[0m\n");
        (void)exit(1);
    }

    /* index.html —— 29 字节，典型静态文件 */
    (void)snprintf(asz_path, sizeof(asz_path), "%s/index.html", g_asz_tmpdir);
    fd = open(asz_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        static const char asz_body[] = "<html><body>hi</body></html>\n";

        s64_wr = write(fd, asz_body, sizeof(asz_body) - 1u);
        (void)s64_wr;
        (void)close(fd);
    }

    /* app.css */
    (void)snprintf(asz_path, sizeof(asz_path), "%s/app.css", g_asz_tmpdir);
    fd = open(asz_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        static const char asz_body[] = "body{color:red}\n";

        s64_wr = write(fd, asz_body, sizeof(asz_body) - 1u);
        (void)s64_wr;
        (void)close(fd);
    }

    /* 子目录 sub/ 里放一个文件，用来测目录请求 */
    (void)snprintf(asz_path, sizeof(asz_path), "%s/sub", g_asz_tmpdir);
    (void)mkdir(asz_path, 0755);
}

static void rm_tmpdir(void)
{
    char asz_cmd[512];
    int  s32_rc;

    /* ★ 用 system("rm -rf") 是因为目录里有子目录。测试夹具而已，
     *   路径由 mkdtemp 生成（不含空格/特殊字符），不会注入。*/
    (void)snprintf(asz_cmd, sizeof(asz_cmd), "rm -rf '%s'", g_asz_tmpdir);
    s32_rc = system(asz_cmd);
    (void)s32_rc;
}

/* ================================================================
 * ① 路径安全检查（纯函数，攻击串穷举）
 * ================================================================ */

static void test_resolve_path_attacks(void)
{
    /*
     * ★ 断言的是"**绝不能返回 0**"，而不是"必须返回 -2"。
     *
     *   第一版我把断言写成 `-2 == s32_ret`，结果 `"../etc/passwd"`
     *   红了 —— 它不以 '/' 开头，被**更早的参数检查**拦成 -1。
     *
     *   这不是缺陷：HTTP 请求路径语法上必须以 '/' 开头，
     *   `http_req_parse_head()` 已经保证了这一点。这里只是"纵深防御"
     *   的第二道。所以正确的断言是"拒绝"（< 0 且 != -3），
     *   至于是 -1 还是 -2，属于实现细节，不该锁死。
     *
     *   ⚠️ 反过来说：如果哪天有人把 "-1" 改成 "放行"，本断言立刻红。
     */
    static const char *const ap_attacks[] =
    {
        "../etc/passwd",       /* 不以 '/' 开头 -> -1 */
        "/../etc/passwd",      /* -> -2 */
        "/a/../../etc/passwd",
        "/sub/../../../root/.ssh/id_rsa",
        "/..",
        "/a/..",
        "/a/..b",              /* 包含 ".." 但其实是合法文件名 —— 仍拒绝（保守）*/
        "/x..y",
        "//etc/passwd",        /* 双斜杠 */
        "/a//b",
    };
    char    asz_out[HTTP_STATIC_PATH_MAX];
    int32_t s32_i;
    int32_t s32_ret;

    (void)printf("\n[①] 路径穿越攻击串（★ 断言：绝不能放行）\n");

    for (s32_i = 0; s32_i < (int32_t)(sizeof(ap_attacks) /
                                      sizeof(ap_attacks[0])); s32_i++)
    {
        s32_ret = http_static_resolve_path(g_asz_tmpdir, ap_attacks[s32_i],
                                           asz_out, sizeof(asz_out));
        (void)printf("        \"%s\" -> %d\n", ap_attacks[s32_i],
                     (int)s32_ret);
        CHECK(s32_ret < 0, "★ 攻击串被拒绝（返回 0 即为漏洞）");
    }
}

static void test_resolve_path_ok(void)
{
    char    asz_out[HTTP_STATIC_PATH_MAX];
    int32_t s32_ret;

    (void)printf("\n[②] 合法路径\n");

    s32_ret = http_static_resolve_path(g_asz_tmpdir, "/index.html",
                                       asz_out, sizeof(asz_out));
    CHECK(0 == s32_ret, "/index.html 通过");
    CHECK(NULL != strstr(asz_out, "/index.html"),
          "拼接结果以 /index.html 结尾");
    CHECK(0 == strncmp(asz_out, g_asz_tmpdir, strlen(g_asz_tmpdir)),
          "★ 拼接结果以根目录开头");

    /* 根目录末尾带 '/' 时不能拼出 "//index.html" */
    {
        char asz_root_slash[300];

        (void)snprintf(asz_root_slash, sizeof(asz_root_slash), "%s/",
                       g_asz_tmpdir);
        s32_ret = http_static_resolve_path(asz_root_slash, "/app.css",
                                           asz_out, sizeof(asz_out));
        CHECK(0 == s32_ret, "根目录带尾部 '/' 也通过");
        CHECK(NULL == strstr(asz_out, "//"), "★ 不会拼出双斜杠");
    }

    /* 带点的普通文件名 */
    s32_ret = http_static_resolve_path(g_asz_tmpdir, "/a.b.c.js",
                                       asz_out, sizeof(asz_out));
    CHECK(0 == s32_ret, "多段扩展名通过");
}

static void test_resolve_path_errors(void)
{
    char    asz_out[HTTP_STATIC_PATH_MAX];
    int32_t s32_ret;

    (void)printf("\n[③] 参数与边界\n");

    s32_ret = http_static_resolve_path(NULL, "/x", asz_out, sizeof(asz_out));
    CHECK(-1 == s32_ret, "root 为空 -> -1");

    s32_ret = http_static_resolve_path(g_asz_tmpdir, NULL, asz_out,
                                       sizeof(asz_out));
    CHECK(-1 == s32_ret, "rel 为空 -> -1");

    s32_ret = http_static_resolve_path(g_asz_tmpdir, "/x", NULL,
                                       sizeof(asz_out));
    CHECK(-1 == s32_ret, "out 为空 -> -1");

    s32_ret = http_static_resolve_path(g_asz_tmpdir, "/x", asz_out, 1u);
    CHECK(-1 == s32_ret, "缓冲太小 -> -1");

    s32_ret = http_static_resolve_path(g_asz_tmpdir, "x", asz_out,
                                       sizeof(asz_out));
    CHECK(-1 == s32_ret, "★ 不以 '/' 开头 -> -1");

    /* 目录请求 -> -3（不是 -2，也不是 0）*/
    s32_ret = http_static_resolve_path(g_asz_tmpdir, "/sub/", asz_out,
                                       sizeof(asz_out));
    CHECK(-3 == s32_ret, "★ 目录请求 -> -3（策略由调用方定）");

    /* 超长路径 */
    {
        char asz_long[600];

        (void)memset(asz_long, 'a', sizeof(asz_long) - 1u);
        asz_long[0]   = '/';
        asz_long[sizeof(asz_long) - 1u] = '\0';

        s32_ret = http_static_resolve_path(g_asz_tmpdir, asz_long, asz_out,
                                           sizeof(asz_out));
        CHECK(-1 == s32_ret, "超长路径 -> -1（不截断）");
    }
}

/* ================================================================
 * ② MIME
 * ================================================================ */

static void test_mime(void)
{
    (void)printf("\n[④] MIME 推断\n");

    CHECK(0 == strcmp(http_static_mime("/x/index.html"),
                      "text/html; charset=utf-8"), "html");
    CHECK(0 == strcmp(http_static_mime("/x/a.htm"),
                      "text/html; charset=utf-8"), "htm");
    CHECK(0 == strcmp(http_static_mime("/x/a.js"),
                      "application/javascript"), "js");
    CHECK(0 == strcmp(http_static_mime("/x/a.css"), "text/css"), "css");
    CHECK(0 == strcmp(http_static_mime("/x/a.json"), "application/json"),
          "json");
    CHECK(0 == strcmp(http_static_mime("/x/a.png"), "image/png"), "png");
    CHECK(0 == strcmp(http_static_mime("/x/a.jpg"), "image/jpeg"), "jpg");
    CHECK(0 == strcmp(http_static_mime("/x/a.ico"), "image/x-icon"), "ico");

    /* ★ 大小写不敏感（浏览器/CDN 常见 .HTML）*/
    CHECK(0 == strcmp(http_static_mime("/x/A.HTML"),
                      "text/html; charset=utf-8"), "★ .HTML 大写也识别");
    CHECK(0 == strcmp(http_static_mime("/x/A.Js"),
                      "application/javascript"), "★ .Js 混合大小写");

    /* 未知 / 无扩展名 */
    CHECK(0 == strcmp(http_static_mime("/x/a.unknownext"),
                      "application/octet-stream"), "未知扩展名 -> octet-stream");
    CHECK(0 == strcmp(http_static_mime("/x/noext"),
                      "application/octet-stream"), "无扩展名 -> octet-stream");
    CHECK(0 == strcmp(http_static_mime(NULL),
                      "application/octet-stream"), "NULL -> octet-stream");
}

/* ================================================================
 * ③ 打开 / 读取
 * ================================================================ */

static void test_open_read(void)
{
    char               asz_full[HTTP_STATIC_PATH_MAX];
    http_static_file_t st_file;
    uint8_t            au8_buf[256];
    int32_t            s32_ret;
    int32_t            s32_n;

    (void)printf("\n[⑤] 打开与读取\n");

    s32_ret = http_static_resolve_path(g_asz_tmpdir, "/index.html", asz_full,
                                       sizeof(asz_full));
    CHECK(0 == s32_ret, "resolve index.html");

    s32_ret = http_static_open(asz_full, &st_file);
    CHECK(0 == s32_ret, "open index.html");
    CHECK(29u == st_file.u64_size, "★ u64_size == 真实文件大小 29");
    CHECK(0 == strcmp(st_file.sz_mime, "text/html; charset=utf-8"),
          "MIME 已填入");

    s32_n = http_static_read(&st_file, au8_buf, sizeof(au8_buf));
    CHECK(29 == s32_n, "★ 一次读出 29 字节（与 u64_size 一致）");
    CHECK(0 == memcmp(au8_buf, "<html>", 6u), "内容正确");

    s32_n = http_static_read(&st_file, au8_buf, sizeof(au8_buf));
    CHECK(0 == s32_n, "再读 -> 0（EOF）");

    http_static_close(&st_file);
    CHECK(-1 == st_file.s32_fd, "close 后 fd == -1");

    http_static_close(&st_file);        /* 幂等 */
    CHECK(-1 == st_file.s32_fd, "★ close 幂等");

    /* 不存在的文件 */
    s32_ret = http_static_resolve_path(g_asz_tmpdir, "/nope.html", asz_full,
                                       sizeof(asz_full));
    CHECK(0 == s32_ret, "resolve 不存在的文件也返回 0（不碰 FS）");
    s32_ret = http_static_open(asz_full, &st_file);
    CHECK(-1 == s32_ret, "★ open 不存在 -> -1");
    CHECK(-1 == st_file.s32_fd, "失败时 fd == -1（不会误关 stdin）");

    /* 目录不能被 open */
    s32_ret = http_static_resolve_path(g_asz_tmpdir, "/sub", asz_full,
                                       sizeof(asz_full));
    CHECK(0 == s32_ret, "resolve /sub");
    s32_ret = http_static_open(asz_full, &st_file);
    CHECK(-1 == s32_ret, "★ 目录 -> -1（S_ISREG 拦截）");
}

static void test_open_size_limit(void)
{
    char               asz_path[512];
    char               asz_full[HTTP_STATIC_PATH_MAX];
    http_static_file_t st_file;
    int                fd;
    int                s32_trunc;
    int32_t            s32_ret;

    (void)printf("\n[⑥] ★ 大小上限（问题 #17 的形态）\n");

    /* 造一个刚好超限的文件：4 MB + 1 字节。
     * ★ 用 ftruncate 造稀疏文件，不真写 4MB，快且省空间。*/
    (void)snprintf(asz_path, sizeof(asz_path), "%s/big.bin", g_asz_tmpdir);
    fd = open(asz_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0, "创建 big.bin");
    if (fd >= 0)
    {
        s32_trunc = ftruncate(fd, (off_t)HTTP_STATIC_FILE_MAX + 1);
        (void)s32_trunc;
        (void)close(fd);
    }

    s32_ret = http_static_resolve_path(g_asz_tmpdir, "/big.bin", asz_full,
                                       sizeof(asz_full));
    CHECK(0 == s32_ret, "resolve big.bin");

    s32_ret = http_static_open(asz_full, &st_file);
    CHECK(-2 == s32_ret, "★ 超限 -> -2（调用方回 413，不是 200+短 body）");
    CHECK(-1 == st_file.s32_fd, "★ 超限时 fd 已关（无泄漏）");

    /* 刚好等于上限的文件必须能过 */
    (void)snprintf(asz_path, sizeof(asz_path), "%s/exact.bin", g_asz_tmpdir);
    fd = open(asz_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        s32_trunc = ftruncate(fd, (off_t)HTTP_STATIC_FILE_MAX);
        (void)s32_trunc;
        (void)close(fd);
    }

    s32_ret = http_static_resolve_path(g_asz_tmpdir, "/exact.bin", asz_full,
                                       sizeof(asz_full));
    s32_ret = http_static_open(asz_full, &st_file);
    CHECK(0 == s32_ret, "★ 恰好等于上限 -> 0（边界包含）");
    CHECK((uint64_t)HTTP_STATIC_FILE_MAX == st_file.u64_size,
          "u64_size == 上限");
    http_static_close(&st_file);
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    (void)printf("================================================\n");
    (void)printf("  http_static 单元测试\n");
    (void)printf("================================================\n");

    make_tmpdir();

    test_resolve_path_attacks();
    test_resolve_path_ok();
    test_resolve_path_errors();
    test_mime();
    test_open_read();
    test_open_size_limit();

    rm_tmpdir();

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
