/**
 * @file    test_cjson_smoke.c
 * @brief   cJSON vendoring 冒烟测试（★ 宿主机可跑）
 * @author  oysh
 * @date    2026-11-01
 *
 * 运行：
 *   sh tools/run_unit_tests.sh cjson
 *
 * ★ 这个测试不测 cJSON 本身（它有上游测试套件），只测**我们要用的那几条路径**
 *   在 vendored 副本里确实工作 —— 也就是"抄进来的这份能不能用"。
 *
 * ★★ 为什么重点测 `\r\n` 反转义：
 *    SDP 是 CRLF 分隔的文本，塞进 JSON 时换行必然是 `\r\n`（两个转义序列）。
 *    原来手写的 json_get_string 手工处理这个，而 `\uXXXX` 只做"按 '?' 占位"。
 *    换 cJSON 后这两件事应该都由库正确处理 —— 本测试就是验证这一点。
 */

#include "third_party/cjson/cJSON.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int32_t g_total  = 0;
static int32_t g_failed = 0;

/* ★ 可变参数版（带诊断数值时用得上）。
 * ⚠️ 消息里不要出现 '%' 字面量，会被当格式说明符。*/
#define CHECK(cond, fmt, ...)                                               \
    do                                                                      \
    {                                                                       \
        g_total++;                                                          \
        if (!(cond))                                                        \
        {                                                                   \
            g_failed++;                                                     \
            printf("  \033[31mFAIL\033[0m line %d: " fmt "\n",              \
                   __LINE__, ##__VA_ARGS__);                                \
        }                                                                   \
        else                                                                \
        {                                                                   \
            printf("  \033[32mok\033[0m   " fmt "\n", ##__VA_ARGS__);      \
        }                                                                   \
    } while (0)

/* ================================================================
 * ① 版本与基本解析
 * ================================================================ */

static void test_version_and_parse(void)
{
    cJSON *pst_root;
    cJSON *pst_item;

    printf("\n\033[36m① 版本与基本解析\033[0m\n");

    CHECK((CJSON_VERSION_MAJOR == 1) && (CJSON_VERSION_MINOR == 7),
          "版本为 1.7.x");

    pst_root = cJSON_Parse("{\"sdp\":\"v=0\",\"type\":\"offer\"}");
    CHECK(NULL != pst_root, "解析一个最小 offer JSON");

    if (NULL != pst_root)
    {
        pst_item = cJSON_GetObjectItemCaseSensitive(pst_root, "sdp");
        CHECK(cJSON_IsString(pst_item) &&
              (0 == strcmp(pst_item->valuestring, "v=0")),
              "取 sdp 字段 == \"v=0\"");

        pst_item = cJSON_GetObjectItemCaseSensitive(pst_root, "type");
        CHECK(cJSON_IsString(pst_item) &&
              (0 == strcmp(pst_item->valuestring, "offer")),
              "取 type 字段 == \"offer\"");

        cJSON_Delete(pst_root);
    }
}

/* ================================================================
 * ② SDP 的 CRLF 反转义（本测试的核心）
 * ================================================================ */

static void test_crlf_unescape(void)
{
    /* 这是浏览器真实发来的形态：SDP 的每个换行都是 \r\n 两个转义字符 */
    static const char *const psz_json =
        "{\"sdp\":\"v=0\\r\\nm=video 9 UDP/TLS/RTP/SAVPF 103\\r\\n\","
        "\"type\":\"offer\"}";

    static const char *const psz_expect =
        "v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 103\r\n";

    cJSON *pst_root = cJSON_Parse(psz_json);

    printf("\n\033[36m② SDP 的 CRLF 反转义\033[0m\n");

    CHECK(NULL != pst_root, "解析含 \\r\\n 转义的 offer");
    if (NULL != pst_root)
    {
        cJSON *pst_sdp = cJSON_GetObjectItemCaseSensitive(pst_root, "sdp");

        CHECK(cJSON_IsString(pst_sdp), "sdp 是字符串");
        if (cJSON_IsString(pst_sdp))
        {
            CHECK(0 == strcmp(pst_sdp->valuestring, psz_expect),
                  "★★ \\r\\n 正确反转义成 CRLF（长度 %zu）",
                  strlen(pst_sdp->valuestring));
            CHECK(strlen(pst_sdp->valuestring) == strlen(psz_expect),
                  "★★ 长度精确匹配（%zu == %zu）",
                  strlen(pst_sdp->valuestring), strlen(psz_expect));
        }
        cJSON_Delete(pst_root);
    }
}

/* ================================================================
 * ③ \uXXXX：手写实现只会打 '?'
 * ================================================================ */

static void test_unicode_escape(void)
{
    /* "中文" 的 \u 形式 */
    cJSON *pst_root = cJSON_Parse("{\"n\":\"\\u4e2d\\u6587\"}");
    cJSON *pst_n;

    printf("\n\033[36m③ \\uXXXX 处理（原手写实现只打 '?'）\033[0m\n");

    CHECK(NULL != pst_root, "解析含 \\uXXXX 的 JSON");
    if (NULL != pst_root)
    {
        pst_n = cJSON_GetObjectItemCaseSensitive(pst_root, "n");
        CHECK(cJSON_IsString(pst_n), "n 是字符串");
        if (cJSON_IsString(pst_n))
        {
            /* ★ cJSON 把 \u4e2d\u6587 转成 UTF-8 的 6 字节 */
            CHECK(strlen(pst_n->valuestring) == 6u,
                  "★★ \\u4e2d\\u6587 -> 6 字节 UTF-8（不是 \"??\"）");
            CHECK((unsigned char)pst_n->valuestring[0] == 0xE4u,
                  "首字节 = 0xE4（UTF-8 中文起始字节）");
            CHECK(0 != strcmp(pst_n->valuestring, "??"),
                  "★★ 不等于 \"??\" —— 原手写实现会得到这个");
        }
        cJSON_Delete(pst_root);
    }
}

/* ================================================================
 * ④ 生成 answer JSON（转义回去）
 * ================================================================ */

static void test_print_answer(void)
{
    cJSON *pst_root = cJSON_CreateObject();
    char  *psz_out;
    cJSON *pst_rt;

    printf("\n\033[36m④ 生成 answer JSON\033[0m\n");

    CHECK(NULL != pst_root, "创建空对象");
    if (NULL == pst_root)
    {
        return;
    }

    /* 故意塞含 CRLF、引号、反斜杠的内容 —— 转义必须正确 */
    CHECK(NULL != cJSON_AddStringToObject(pst_root, "sdp",
                                          "v=0\r\na=\"x\"\r\n\\end"),
          "AddStringToObject 成功");

    psz_out = cJSON_PrintUnformatted(pst_root);
    CHECK(NULL != psz_out, "PrintUnformatted 成功");

    if (NULL != psz_out)
    {
        /* 打印出来里不能有裸 CR/LF（JSON 里必须是转义形式）*/
        CHECK(NULL == strchr(psz_out, '\n'),
              "★★ 输出里没有裸 '\\n'（已转义成 \\\\n）");
        CHECK(NULL == strchr(psz_out, '\r'),
              "★★ 输出里没有裸 '\\r'（已转义成 \\\\r）");

        /* 往返：再解析回来，内容必须一致 */
        pst_rt = cJSON_Parse(psz_out);
        CHECK(NULL != pst_rt, "★★ 能重新解析自己生成的 JSON（往返一致）");
        if (NULL != pst_rt)
        {
            cJSON *pst_sdp = cJSON_GetObjectItemCaseSensitive(pst_rt, "sdp");

            CHECK(cJSON_IsString(pst_sdp) &&
                  (0 == strcmp(pst_sdp->valuestring,
                               "v=0\r\na=\"x\"\r\n\\end")),
                  "★★ 往返后内容逐字节一致");
            cJSON_Delete(pst_rt);
        }

        cJSON_free(psz_out);
    }

    cJSON_Delete(pst_root);
}

/* ================================================================
 * ⑤ 错误处理
 * ================================================================ */

static void test_invalid(void)
{
    printf("\n\033[36m⑤ 非法输入\033[0m\n");

    CHECK(NULL == cJSON_Parse("{not json}"), "非法 JSON -> NULL（不崩）");
    CHECK(NULL == cJSON_Parse(""), "空串 -> NULL");
    CHECK(NULL == cJSON_Parse(NULL), "NULL -> NULL");

    /* 缺字段：GetObjectItem 返回 NULL，调用方必须自己判 */
    {
        cJSON *pst_root = cJSON_Parse("{\"a\":1}");

        CHECK(NULL != pst_root, "解析 {\"a\":1}");
        if (NULL != pst_root)
        {
            CHECK(NULL == cJSON_GetObjectItemCaseSensitive(pst_root, "sdp"),
                  "★ 缺字段时返回 NULL（不会返回空串）");
            cJSON_Delete(pst_root);
        }
    }
}

/* ================================================================
 * ⑥ 数组（trickle 之后要用）
 * ================================================================ */

static void test_array(void)
{
    cJSON *pst_root = cJSON_Parse(
        "{\"candidates\":[\"c1 a\",\"c2 b\"],\"n\":2}");

    printf("\n\033[36m⑥ 数组（trickle 的 candidate 列表用）\033[0m\n");

    CHECK(NULL != pst_root, "解析含数组的 JSON");
    if (NULL != pst_root)
    {
        cJSON *pst_arr = cJSON_GetObjectItemCaseSensitive(pst_root,
                                                          "candidates");

        CHECK(cJSON_IsArray(pst_arr), "candidates 是数组");
        if (cJSON_IsArray(pst_arr))
        {
            CHECK(cJSON_GetArraySize(pst_arr) == 2, "数组长度 = 2");
            CHECK(0 == strcmp(cJSON_GetArrayItem(pst_arr, 0)->valuestring,
                              "c1 a"),
                  "第 0 项 == \"c1 a\"");
            CHECK(0 == strcmp(cJSON_GetArrayItem(pst_arr, 1)->valuestring,
                              "c2 b"),
                  "第 1 项 == \"c2 b\"");
        }
        cJSON_Delete(pst_root);
    }
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("\n==============================================\n");
    printf("  cJSON vendoring 冒烟测试\n");
    printf("==============================================\n");

    test_version_and_parse();
    test_crlf_unescape();
    test_unicode_escape();
    test_print_answer();
    test_invalid();
    test_array();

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
