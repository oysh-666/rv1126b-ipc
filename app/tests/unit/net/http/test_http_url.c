/**
 * @file    test_http_url.c
 * @brief   URL 百分号编解码单元测试（★ 宿主机可跑，无网络无 GStreamer）
 * @author  oysh
 * @date    2026-11-01
 *
 * 运行：
 *   sh tools/run_unit_tests.sh http_url
 *
 * ★ 本测试的第一价值是**复现一个已修复的越界读**。
 *   修复前的 url_decode 用 `strchr("0123..ABCDEF", c)` 判断十六进制字符，
 *   而 `strchr(s, '\0')` 返回指向终止符的**非 NULL 指针** ⇒ 判断通过
 *   ⇒ 读 `p_src[2]` 越过字符串边界。
 *
 *   实测（修复前，ASan）：
 *     ==ERROR: AddressSanitizer: stack-buffer-overflow
 *     READ of size 1 at ... in url_decode
 *
 *   这个路径的触发方式极简单：`GET /api/%`（不用认证）。
 *   所以本测试用例 3、4 必须在 ASan 下也不能崩 —— 它们就是那个 bug。
 *
 * ★ 为什么值得为 60 行函数写 100 行测试：
 *   它是唯一被**外部输入直接驱动**的解析器。同样的输入来自任何能连
 *   8000 端口的机器，不存在"内部调用不会传错"这种侥幸。
 */

#include "lib/net/http/http_url.h"

#include <stdio.h>
#include <string.h>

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

/** 就地解码一个可写副本，返回 (http_url_decode 的返回值) */
static int32_t decode_copy(const char *psz_src, char *psz_out,
                           uint32_t u32_cap)
{
    (void)snprintf(psz_out, u32_cap, "%s", psz_src);

    return http_url_decode(psz_out);
}

/* ================================================================
 * ① 正常解码
 * ================================================================ */

static void test_decode_normal(void)
{
    char asz_buf[128];

    printf("\n\033[36m① 正常解码\033[0m\n");

    CHECK(0 == decode_copy("/api/offer", asz_buf, sizeof(asz_buf)),
          "无转义的路径 → 返回 0");
    CHECK(0 == strcmp(asz_buf, "/api/offer"), "无转义的路径 → 原样保留");

    CHECK(0 == decode_copy("/a%20b", asz_buf, sizeof(asz_buf)),
          "%20 → 返回 0");
    CHECK(0 == strcmp(asz_buf, "/a b"), "%20 解成空格");

    CHECK(0 == decode_copy("/%2Flog", asz_buf, sizeof(asz_buf)),
          "%2F（大写）→ 返回 0");
    CHECK(0 == strcmp(asz_buf, "//log"), "%2F 解成 '/'");

    CHECK(0 == decode_copy("/%2flog", asz_buf, sizeof(asz_buf)),
          "%2f（小写）→ 返回 0");
    CHECK(0 == strcmp(asz_buf, "//log"), "小写十六进制等价于大写");

    /* ★ 越过检查的经典形态：解码后才是 ".." → 下游必须在解码【之后】查 */
    CHECK(0 == decode_copy("/%2e%2e/etc", asz_buf, sizeof(asz_buf)),
          "%2e%2e → 返回 0");
    CHECK(0 == strcmp(asz_buf, "/../etc"),
          "★ %2e%2e 解成 '..' —— 穿越检查必须在解码之后做");

    CHECK(0 == decode_copy("", asz_buf, sizeof(asz_buf)), "空串 → 返回 0");
    CHECK('\0' == asz_buf[0], "空串 → 输出空串");

    /* UTF-8 多字节：中文"中" = E4 B8 AD */
    CHECK(0 == decode_copy("/%E4%B8%AD", asz_buf, sizeof(asz_buf)),
          "UTF-8 三字节 → 返回 0");
    CHECK(3u == strlen(asz_buf + 1), "★ %E4%B8%AD 解成 3 字节（不是 1 个字符）");
    CHECK((char)0xE4 == asz_buf[1], "首字节 = 0xE4");
}

/* ================================================================
 * ② 非法转义必须报错（不能静默原样保留）
 * ================================================================ */

static void test_decode_invalid(void)
{
    char asz_buf[64];

    printf("\n\033[36m② 非法转义 → -1\033[0m\n");

    /* ---- ★★ 下面三条是【修复前的越界读】----
     * 修复前：strchr 把 '\0' 当成合法十六进制字符 ⇒ 判断通过
     *         ⇒ 读 p_src[2] 越界。ASan 下这三条会直接 abort。*/
    CHECK(0 != decode_copy("/api/%", asz_buf, sizeof(asz_buf)),
          "★★ 以单个 '%' 结尾 → 报错（修复前：栈越界读）");
    CHECK(0 != decode_copy("/x/%A", asz_buf, sizeof(asz_buf)),
          "★★ 只有一个十六进制位 '%A' → 报错（修复前：栈越界读）");
    CHECK(0 != decode_copy("%", asz_buf, sizeof(asz_buf)),
          "★★ 仅一个 '%' → 报错（修复前：栈越界读）");

    CHECK(0 != decode_copy("/a%zzb", asz_buf, sizeof(asz_buf)),
          "%zz（非十六进制）→ 报错");
    CHECK(0 != decode_copy("/a%-1b", asz_buf, sizeof(asz_buf)),
          "%-1 → 报错");
    CHECK(0 != decode_copy("/a%2", asz_buf, sizeof(asz_buf)),
          "%2（只有一位）→ 报错");
    CHECK(0 != decode_copy("/a%2Gb", asz_buf, sizeof(asz_buf)),
          "%2G（第二位非法）→ 报错");

    /* ---- null-byte injection ---- */
    CHECK(0 != decode_copy("/a%00.txt", asz_buf, sizeof(asz_buf)),
          "★★ %00 → 报错（否则路径在 NUL 处截断，检查与 open 不一致）");

    CHECK(-1 == http_url_decode(NULL), "NULL 指针 → 报错（不崩）");
}

/* ================================================================
 * ③ 编码
 * ================================================================ */

static void test_encode(void)
{
    char asz_buf[128];

    printf("\n\033[36m③ 编码\033[0m\n");

    CHECK(0 == http_url_encode("/api/offer", asz_buf, sizeof(asz_buf)),
          "全合法字符 → 返回 0");
    CHECK(0 == strcmp(asz_buf, "/api/offer"),
          "合法字符（含 '/'）不被编码");

    CHECK(0 == http_url_encode("/a b", asz_buf, sizeof(asz_buf)),
          "空格 → 返回 0");
    CHECK(0 == strcmp(asz_buf, "/a%20b"), "空格 → %20");

    CHECK(0 == http_url_encode("/a+b", asz_buf, sizeof(asz_buf)),
          "'+' → 返回 0");
    CHECK(0 == strcmp(asz_buf, "/a%2Bb"), "★ '+' 编码为 %2B（不是 %20）");

    CHECK(0 == http_url_encode("/a?b=1", asz_buf, sizeof(asz_buf)),
          "查询分隔符 → 返回 0");
    CHECK(0 == strcmp(asz_buf, "/a%3Fb%3D1"), "? 和 = 都被编码");

    CHECK(0 == http_url_encode("", asz_buf, sizeof(asz_buf)), "空串 → 返回 0");
    CHECK('\0' == asz_buf[0], "空串 → 输出空串");

    /* ---- 缓冲不足：必须返回 -1 且不越界，且输出仍是合法字符串 ---- */
    {
        char asz_small[6];

        (void)memset(asz_small, (int)0xAA, sizeof(asz_small));
        CHECK(0 != http_url_encode("/a b c", asz_small, sizeof(asz_small)),
              "★★ 缓冲不足 → 返回 -1");
        CHECK('\0' == asz_small[sizeof(asz_small) - 1u],
              "★★ 缓冲不足时仍补了 '\\0'（不越界写）");
    }
}

/* ================================================================
 * ④ 往返：decode(encode(x)) == x
 * ================================================================ */

static void test_roundtrip(void)
{
    static const char *const apasz_cases[] = {
        "/api/offer",
        "/a b/c",
        "/a+b?c=d&e=f",
        "/snapshot.jpg",
        "/%2e%2e",              /* 已经像转义序列的原文 */
        "/a b%c",
    };

    uint32_t u32_i;

    printf("\n\033[36m④ 往返 decode(encode(x)) == x\033[0m\n");

    for (u32_i = 0u; u32_i < (uint32_t)(sizeof(apasz_cases) /
                                        sizeof(apasz_cases[0])); u32_i++)
    {
        char asz_enc[256];
        char asz_dec[256];
        char asz_msg[160];

        (void)snprintf(asz_msg, sizeof(asz_msg), "往返: \"%s\"",
                       apasz_cases[u32_i]);

        if (0 != http_url_encode(apasz_cases[u32_i], asz_enc,
                                 sizeof(asz_enc)))
        {
            CHECK(0, asz_msg);
            continue;
        }

        if (0 != decode_copy(asz_enc, asz_dec, sizeof(asz_dec)))
        {
            CHECK(0, asz_msg);
            continue;
        }

        CHECK(0 == strcmp(asz_dec, apasz_cases[u32_i]), asz_msg);
    }
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("\n==============================================\n");
    printf("  http_url 单元测试\n");
    printf("==============================================\n");

    test_decode_normal();
    test_decode_invalid();
    test_encode();
    test_roundtrip();

    printf("\n----------------------------------------------\n");
    if (0 == g_failed_checks)
    {
        printf("  \033[32m全部通过：%d 项检查\033[0m\n", g_total_checks);
    }
    else
    {
        printf("  \033[31m失败 %d / %d 项\033[0m\n",
               g_failed_checks, g_total_checks);
    }
    printf("----------------------------------------------\n\n");

    return (0 == g_failed_checks) ? 0 : 1;
}
