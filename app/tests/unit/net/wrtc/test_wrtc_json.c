/**
 * @file    test_wrtc_json.c
 * @brief   wrtc_json 单元测试（★ 宿主机可跑，无 GStreamer）
 * @author  oysh
 * @date    2026-11-01
 *
 * 运行：
 *   sh tools/run_unit_tests.sh wrtc_json
 *
 * ★ 本套件的价值不在"cJSON 能不能解析 JSON"（那是 cJSON 的测试），
 *   而在**证明手写旧实现的三个缺陷都被堵住了**：
 *
 *   ① `strstr` 会在值内部误命中 key  ← 用例 [②]
 *   ② 截断输入会越界读              ← 用例 [③]（ASan 下才看得出）
 *   ③ `\uXXXX` 丢信息               ← 用例 [④]
 *
 *   再加一条本实现自己的约束：
 *   ④ **绝不静默截断**长字符串        ← 用例 [⑤]
 */

#include "lib/net/wrtc/wrtc_json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ★ 夹具与"独立构造器"：
 *   `g_psz_offer_sdp` 是真实抓包的 7558 字节 SDP；
 *   cJSON 用来**构造**测试输入（见 build_real_offer_json 的说明）。*/
#include "third_party/cjson/cJSON.h"
#include "tests/unit/net/wrtc/offer_fixture.h"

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
 * ① 基本解析
 * ================================================================ */

static void test_basic(void)
{
    static const char asz_json[] =
        "{\"sdp\":\"v=0\\r\\no=- 1 2 IN IP4 127.0.0.1\\r\\n\","
        "\"type\":\"offer\"}";
    wrtc_json_t *pst_json;
    char         asz_out[256];
    int32_t      s32_err = 0;
    int32_t      s32_ret;

    (void)printf("\n[①] 基本解析与取值\n");

    pst_json = wrtc_json_parse(asz_json, &s32_err);
    CHECK(NULL != pst_json, "解析成功");
    CHECK(WRTC_JSON_OK == s32_err, "错误码 == OK");
    if (NULL == pst_json)
    {
        return;
    }

    s32_ret = wrtc_json_get_string(pst_json, "sdp", asz_out, sizeof(asz_out));
    CHECK(WRTC_JSON_OK == s32_ret, "取 sdp 成功");
    CHECK(0 == strcmp(asz_out, "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\n"),
          "★ 反转义正确（\\r\\n -> CRLF）");

    s32_ret = wrtc_json_get_string(pst_json, "type", asz_out, sizeof(asz_out));
    CHECK(WRTC_JSON_OK == s32_ret, "取 type 成功");
    CHECK(0 == strcmp(asz_out, "offer"), "type == offer");

    /* 不存在的 key */
    s32_ret = wrtc_json_get_string(pst_json, "nope", asz_out, sizeof(asz_out));
    CHECK(WRTC_JSON_ERR_NO_KEY == s32_ret, "不存在的 key -> ERR_NO_KEY");
    CHECK('\0' == asz_out[0], "★ 失败时输出被置空串（不残留上一次内容）");

    /* 大小写敏感 */
    s32_ret = wrtc_json_get_string(pst_json, "SDP", asz_out, sizeof(asz_out));
    CHECK(WRTC_JSON_ERR_NO_KEY == s32_ret, "★ key 大小写敏感（SDP != sdp）");

    wrtc_json_free(pst_json);
}

/* ================================================================
 * ② 值内部出现 key 名的同名文本 —— 手写 strstr 版的致命区
 * ================================================================ */

static void test_key_inside_value(void)
{
    /*
     * 构造一个 SDP，它的**内容里**出现 `"sdp":"FAKE"` 这个字节序列。
     * 手写实现 strstr(json, "\"sdp\"") 会命中这里，
     * 然后从 FAKE 开始解析 —— 拿到错误的 sdp。
     *
     * ★ 这不是臆想的场景：SDP 是纯文本，`a=x-` 自定义属性可以放任意内容。
     *   而且攻击者**故意**构造这种 offer 就能让设备解析出错误的 SDP。
     */
    static const char asz_json[] =
        "{\"type\":\"offer\","
        "\"sdp\":\"v=0\\r\\na=x-note:\\\"sdp\\\":\\\"FAKE\\\"\\r\\n\"}";
    wrtc_json_t *pst_json;
    char         asz_out[256];
    int32_t      s32_ret;

    (void)printf("\n[②] ★ key 名出现在值内部（手写 strstr 版会误命中）\n");

    pst_json = wrtc_json_parse(asz_json, NULL);
    CHECK(NULL != pst_json, "解析成功");
    if (NULL == pst_json)
    {
        return;
    }

    s32_ret = wrtc_json_get_string(pst_json, "sdp", asz_out, sizeof(asz_out));
    CHECK(WRTC_JSON_OK == s32_ret, "取 sdp 成功");
    CHECK(NULL != strstr(asz_out, "FAKE"),
          "★★ 取到的是**真正的值**（里面含 FAKE 字样），不是被误定位的片段");
    CHECK(NULL != strstr(asz_out, "a=x-note:"),
          "★★ 值完整（从 v=0 开头）");

    wrtc_json_free(pst_json);
}

/* ================================================================
 * ③ 畸形输入 —— 不崩、不越界
 * ================================================================ */

static void test_malformed(void)
{
    /* ★ 这一条是手写实现会**越界读**的形态：
     *   反斜杠正好在字符串末尾被截断。
     *   手写版 `p_end += 2` 会跨过 '\0' 继续读缓冲外内存。
     *
     *   ⚠️ 本用例在普通构建下"看起来通过"，只有 ASan/LSan 构建
     *      才能看出越界。所以必须两种构建都跑。*/
    static const char asz_truncated_backslash[] = "{\"sdp\":\"abc\\";
    static const char asz_no_close_quote[]      = "{\"sdp\":\"abc";
    static const char asz_not_json[]            = "hello world";
    static const char asz_empty[]               = "";
    static const char asz_array[]               = "[1,2,3]";
    static const char asz_bare_string[]         = "\"just a string\"";
    static const char asz_nested_bad[]          = "{\"a\":{\"b\":}}";
    int32_t           s32_err;
    wrtc_json_t      *pst_json;

    (void)printf("\n[③] 畸形输入（不崩、不越界）\n");

    pst_json = wrtc_json_parse(asz_truncated_backslash, &s32_err);
    CHECK(NULL == pst_json, "★ 反斜杠处截断 -> NULL（ASan 下无越界）");
    CHECK(WRTC_JSON_ERR_SYNTAX == s32_err, "截断 -> ERR_SYNTAX");

    pst_json = wrtc_json_parse(asz_no_close_quote, &s32_err);
    CHECK(NULL == pst_json, "引号未闭合 -> NULL");
    wrtc_json_free(pst_json);

    pst_json = wrtc_json_parse(asz_not_json, &s32_err);
    CHECK(NULL == pst_json, "非 JSON -> NULL");
    CHECK(WRTC_JSON_ERR_SYNTAX == s32_err, "非 JSON -> ERR_SYNTAX");

    pst_json = wrtc_json_parse(asz_empty, &s32_err);
    CHECK(NULL == pst_json, "空串 -> NULL");
    CHECK(WRTC_JSON_ERR_SYNTAX == s32_err, "空串 -> ERR_SYNTAX");

    pst_json = wrtc_json_parse(NULL, &s32_err);
    CHECK(NULL == pst_json, "NULL -> NULL");
    CHECK(WRTC_JSON_ERR_SYNTAX == s32_err, "NULL -> ERR_SYNTAX");

    /* ★ 合法 JSON 但根不是对象 */
    pst_json = wrtc_json_parse(asz_array, &s32_err);
    CHECK(NULL == pst_json, "★ 数组根 -> NULL");
    CHECK(WRTC_JSON_ERR_NOT_OBJ == s32_err, "★ -> ERR_NOT_OBJ（区分于语法错）");

    pst_json = wrtc_json_parse(asz_bare_string, &s32_err);
    CHECK(NULL == pst_json, "★ 裸字符串根 -> NULL");
    CHECK(WRTC_JSON_ERR_NOT_OBJ == s32_err, "-> ERR_NOT_OBJ");

    pst_json = wrtc_json_parse(asz_nested_bad, &s32_err);
    CHECK(NULL == pst_json, "嵌套语法错 -> NULL");

    /* free(NULL) 幂等 */
    wrtc_json_free(NULL);
    CHECK(1, "★ free(NULL) 安全");
}

/* ================================================================
 * ④ \uXXXX 正确解码（手写实现会丢成 '?'）
 * ================================================================ */

static void test_unicode_escape(void)
{
    /* "sdp": "A\u00e9B" —— \u00e9 是 é（UTF-8 两字节 0xC3 0xA9）*/
    static const char asz_json[] = "{\"sdp\":\"A\\u00e9B\"}";
    wrtc_json_t *pst_json;
    char         asz_out[64];
    int32_t      s32_ret;

    (void)printf("\n[④] \\uXXXX 解码（手写版会丢成 '?'）\n");

    pst_json = wrtc_json_parse(asz_json, NULL);
    CHECK(NULL != pst_json, "解析成功");
    if (NULL == pst_json)
    {
        return;
    }

    s32_ret = wrtc_json_get_string(pst_json, "sdp", asz_out, sizeof(asz_out));
    CHECK(WRTC_JSON_OK == s32_ret, "取 sdp 成功");
    CHECK(0 == strcmp(asz_out, "A\xC3\xA9" "B"),
          "★★ \\u00e9 正确解码为 UTF-8 é（不是 '?'）");

    wrtc_json_free(pst_json);

    /* 纯 ASCII 的 \u0041 = 'A' */
    pst_json = wrtc_json_parse("{\"k\":\"\\u0041\\u0042\"}", NULL);
    if (NULL != pst_json)
    {
        s32_ret = wrtc_json_get_string(pst_json, "k", asz_out, sizeof(asz_out));
        CHECK(WRTC_JSON_OK == s32_ret, "取 k 成功");
        CHECK(0 == strcmp(asz_out, "AB"), "★ \\u0041\\u0042 -> AB");
        wrtc_json_free(pst_json);
    }
}

/* ================================================================
 * ⑤ 绝不静默截断
 * ================================================================ */

static void test_no_truncation(void)
{
    char         asz_small[8];
    wrtc_json_t *pst_json;
    int32_t      s32_ret;

    (void)printf("\n[⑤] ★ 绝不静默截断\n");

    pst_json = wrtc_json_parse("{\"sdp\":\"0123456789ABCDEF\"}", NULL);
    CHECK(NULL != pst_json, "解析成功");
    if (NULL == pst_json)
    {
        return;
    }

    /* 缓冲只有 8 字节，值有 16 字节 ⇒ 必须失败而不是装 7 字节 */
    s32_ret = wrtc_json_get_string(pst_json, "sdp", asz_small,
                                   sizeof(asz_small));
    CHECK(WRTC_JSON_ERR_TOO_LONG == s32_ret,
          "★★ 装不下 -> ERR_TOO_LONG（不是静默装一半）");
    CHECK('\0' == asz_small[0],
          "★★ 失败时输出是空串（不是被截断的前半段）");

    /* 刚好装下（16 字节值 + 1 字节 NUL = 17）*/
    {
        char asz_exact[17];

        s32_ret = wrtc_json_get_string(pst_json, "sdp", asz_exact,
                                       sizeof(asz_exact));
        CHECK(WRTC_JSON_OK == s32_ret, "恰好装下 -> OK（边界包含）");
        CHECK(0 == strcmp(asz_exact, "0123456789ABCDEF"), "内容完整");
    }

    /* 差 1 字节 */
    {
        char asz_one_short[16];

        s32_ret = wrtc_json_get_string(pst_json, "sdp", asz_one_short,
                                       sizeof(asz_one_short));
        CHECK(WRTC_JSON_ERR_TOO_LONG == s32_ret, "差 1 字节 -> TOO_LONG");
    }

    wrtc_json_free(pst_json);
}

/* ================================================================
 * ⑥ 空串 vs 不存在（不能合并）
 * ================================================================ */

static void test_empty_vs_missing(void)
{
    wrtc_json_t *pst_json;
    char         asz_out[32];
    int32_t      s32_ret;

    (void)printf("\n[⑥] 空串 与 不存在 是不同情况\n");

    pst_json = wrtc_json_parse("{\"empty\":\"\",\"nullv\":null,\"num\":42}",
                               NULL);
    CHECK(NULL != pst_json, "解析成功");
    if (NULL == pst_json)
    {
        return;
    }

    s32_ret = wrtc_json_get_string(pst_json, "empty", asz_out, sizeof(asz_out));
    CHECK(WRTC_JSON_OK == s32_ret, "★ 空串 -> OK（不是 NO_KEY）");
    CHECK('\0' == asz_out[0], "★ 空串内容为空");

    s32_ret = wrtc_json_get_string(pst_json, "nullv", asz_out, sizeof(asz_out));
    CHECK(WRTC_JSON_ERR_NOT_STR == s32_ret, "null 值 -> ERR_NOT_STR");

    s32_ret = wrtc_json_get_string(pst_json, "num", asz_out, sizeof(asz_out));
    CHECK(WRTC_JSON_ERR_NOT_STR == s32_ret, "★ number 值 -> ERR_NOT_STR");

    /* 参数防御 */
    s32_ret = wrtc_json_get_string(NULL, "x", asz_out, sizeof(asz_out));
    CHECK(WRTC_JSON_ERR_PARAM == s32_ret, "json=NULL -> ERR_PARAM");

    s32_ret = wrtc_json_get_string(pst_json, NULL, asz_out, sizeof(asz_out));
    CHECK(WRTC_JSON_ERR_PARAM == s32_ret, "key=NULL -> ERR_PARAM");

    s32_ret = wrtc_json_get_string(pst_json, "empty", NULL, 32u);
    CHECK(WRTC_JSON_ERR_PARAM == s32_ret, "out=NULL -> ERR_PARAM");

    s32_ret = wrtc_json_get_string(pst_json, "empty", asz_out, 0u);
    CHECK(WRTC_JSON_ERR_PARAM == s32_ret, "cap=0 -> ERR_PARAM");

    wrtc_json_free(pst_json);
}

/* ================================================================
 * ⑦ 真实 offer 夹具（7.5KB，Chrome 实际发的）
 * ================================================================ */

/**
 * @brief   用 **cJSON** 构造 `{"sdp":"<真实SDP>","type":"offer"}`
 *
 * @par 为什么不用自己的 `wrtc_json_escape()` 来构造
 *
 * 那样会形成"自己造、自己解"的闭环 ——
 * 若 escape 和 parse 有**对称的错误**（例如两边都把 `\r` 当成普通字符），
 * 往返测试依然通过，而真实浏览器发来的数据会解析失败。
 *
 * ⇒ 用 **cJSON**（第三方库，不是被测代码）构造输入，
 *   保证"输入"这一侧是独立可信的。
 *
 * @par 为什么不用 `http-exchange.json` 里的原始 body
 *
 * 那个文件的 `request` 字段已经是**解析后的对象**（`{type, sdp}`），
 * 不是浏览器发出的原始 JSON 字节。要还原只能重新序列化，
 * 那又回到了"谁序列化"的问题。用 cJSON 序列化是同等可信的。
 *
 * @return  malloc 出来的 JSON 文本（调用方 free）；失败返回 NULL
 */
static char *build_real_offer_json(void)
{
    cJSON *pst_root;
    char  *psz_text;

    pst_root = cJSON_CreateObject();
    if (NULL == pst_root)
    {
        return NULL;
    }

    cJSON_AddStringToObject(pst_root, "sdp", g_psz_offer_sdp);
    cJSON_AddStringToObject(pst_root, "type", "offer");

    psz_text = cJSON_PrintUnformatted(pst_root);
    cJSON_Delete(pst_root);

    return psz_text;
}

static void test_real_offer(void)
{
    wrtc_json_t *pst_json;
    char        *psz_offer_json;
    /* ★ 真实 offer 有 7.5 KB，取出来需要这么大的缓冲 */
    static char  asz_sdp[16384];
    int32_t      s32_ret;
    int32_t      s32_err = 0;

    (void)printf("\n[⑦] ★ 真实 Chrome offer（SDP %u 字节）\n",
                 (unsigned)strlen(g_psz_offer_sdp));

    psz_offer_json = build_real_offer_json();
    CHECK(NULL != psz_offer_json, "用 cJSON 构造出 offer JSON");
    if (NULL == psz_offer_json)
    {
        return;
    }

    pst_json = wrtc_json_parse(psz_offer_json, &s32_err);
    CHECK(NULL != pst_json, "★ 解析真实 offer JSON");
    if (NULL == pst_json)
    {
        free(psz_offer_json);
        return;
    }

    s32_ret = wrtc_json_get_string(pst_json, "sdp", asz_sdp, sizeof(asz_sdp));
    CHECK(WRTC_JSON_OK == s32_ret, "取 sdp 成功");
    CHECK(strlen(asz_sdp) == strlen(g_psz_offer_sdp),
          "★★ SDP 长度与原始夹具**完全一致**（7558）");
    CHECK(0 == memcmp(asz_sdp, g_psz_offer_sdp, strlen(g_psz_offer_sdp)),
          "★★ SDP 内容与原始夹具**逐字节相同**");
    CHECK(NULL != strstr(asz_sdp, "m=video"), "含 m=video");
    CHECK(NULL != strstr(asz_sdp, "\r\n"), "★ 换行是 CRLF（反转义正确）");

    s32_ret = wrtc_json_get_string(pst_json, "type", asz_sdp, sizeof(asz_sdp));
    CHECK(WRTC_JSON_OK == s32_ret, "取 type 成功");
    CHECK(0 == strcmp(asz_sdp, "offer"), "type == offer");

    wrtc_json_free(pst_json);
    free(psz_offer_json);
}

/* ================================================================
 * ⑧ 转义
 * ================================================================ */

static void test_escape(void)
{
    char    asz_out[256];
    int32_t s32_ret;

    (void)printf("\n[⑧] JSON 转义\n");

    /* 引号与反斜杠 */
    s32_ret = wrtc_json_escape("a\"b\\c", asz_out, sizeof(asz_out));
    CHECK(0 == s32_ret, "转义成功");
    CHECK(0 == strcmp(asz_out, "a\\\"b\\\\c"), "★ \" -> \\\" 且 \\ -> \\\\");

    /* CRLF（SDP 的主要情形）*/
    s32_ret = wrtc_json_escape("v=0\r\ns=x\r\n", asz_out, sizeof(asz_out));
    CHECK(0 == s32_ret, "CRLF 转义成功");
    CHECK(0 == strcmp(asz_out, "v=0\\r\\ns=x\\r\\n"), "★ \\r\\n 各自转义");

    /* ★★ 控制字符（手写旧实现漏掉的）
     * 0x01 -> \u0001，0x1F -> \u001f */
    {
        char asz_src[4];

        asz_src[0] = (char)0x01;
        asz_src[1] = (char)0x1F;
        asz_src[2] = '\0';

        s32_ret = wrtc_json_escape(asz_src, asz_out, sizeof(asz_out));
        CHECK(0 == s32_ret, "控制字符转义成功");
        CHECK(0 == strcmp(asz_out, "\\u0001\\u001f"),
              "★★ 0x01/0x1F -> \\u0001/\\u001f（旧实现会原样输出=非法 JSON）");
    }

    /* \b \f（有短写法）*/
    s32_ret = wrtc_json_escape("\b\f", asz_out, sizeof(asz_out));
    CHECK(0 == s32_ret, "\\b \\f 转义成功");
    CHECK(0 == strcmp(asz_out, "\\b\\f"), "★ \\b \\f 用短写法");

    /* 非 ASCII 原样保留 */
    s32_ret = wrtc_json_escape("a\xC3\xA9" "b", asz_out, sizeof(asz_out));
    CHECK(0 == s32_ret, "UTF-8 转义成功");
    CHECK(0 == strcmp(asz_out, "a\xC3\xA9" "b"),
          "★ 非 ASCII 原样保留（JSON 允许直接放 UTF-8）");

    /* 不转义斜杠与单引号 */
    s32_ret = wrtc_json_escape("a/b'c", asz_out, sizeof(asz_out));
    CHECK(0 == s32_ret, "斜杠/单引号转义成功");
    CHECK(0 == strcmp(asz_out, "a/b'c"), "★ 不转义 / 和 '");

    /* 缓冲不足 */
    {
        char asz_small[4];

        s32_ret = wrtc_json_escape("abcdef", asz_small, sizeof(asz_small));
        CHECK(-1 == s32_ret, "缓冲不足 -> -1");
        CHECK('\0' == asz_small[0], "★ 失败时置空串");
    }

    /* 空串 */
    s32_ret = wrtc_json_escape("", asz_out, sizeof(asz_out));
    CHECK(0 == s32_ret, "空串转义成功");
    CHECK('\0' == asz_out[0], "空串 -> 空串");

    /* 参数 */
    CHECK(-1 == wrtc_json_escape(NULL, asz_out, sizeof(asz_out)),
          "src=NULL -> -1");
    CHECK(-1 == wrtc_json_escape("x", NULL, 8u), "dst=NULL -> -1");
    CHECK(-1 == wrtc_json_escape("x", asz_out, 0u), "cap=0 -> -1");
}

/* ================================================================
 * ⑨ 转义 -> 解析 往返
 * ================================================================ */

static void test_roundtrip(void)
{
    /* 一段含各种需要转义字符的文本 */
    static const char asz_src[] = "a\"b\\c\r\nd\te\001f";
    char              asz_esc[256];
    char              asz_json[320];
    char              asz_back[256];
    wrtc_json_t      *pst_json;
    int32_t           s32_ret;

    (void)printf("\n[⑨] 转义 -> 解析 往返一致\n");

    s32_ret = wrtc_json_escape(asz_src, asz_esc, sizeof(asz_esc));
    CHECK(0 == s32_ret, "转义成功");
    if (0 != s32_ret)
    {
        return;
    }

    (void)snprintf(asz_json, sizeof(asz_json), "{\"sdp\":\"%s\"}", asz_esc);

    pst_json = wrtc_json_parse(asz_json, NULL);
    CHECK(NULL != pst_json, "★ 自己转义出的 JSON 能被自己解析（往返闭环）");
    if (NULL == pst_json)
    {
        return;
    }

    s32_ret = wrtc_json_get_string(pst_json, "sdp", asz_back, sizeof(asz_back));
    CHECK(WRTC_JSON_OK == s32_ret, "取回成功");
    CHECK(0 == strcmp(asz_src, asz_back),
          "★★ 往返后与原文本**逐字节相同**（含控制字符）");

    wrtc_json_free(pst_json);
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    (void)printf("================================================\n");
    (void)printf("  wrtc_json 单元测试\n");
    (void)printf("================================================\n");

    test_basic();
    test_key_inside_value();
    test_malformed();
    test_unicode_escape();
    test_no_truncation();
    test_empty_vs_missing();
    test_real_offer();
    test_escape();
    test_roundtrip();

    (void)printf("\n------------------------------------------------\n");
    if (0 == g_failed_checks)
    {
        (void)printf("  \033[32m全部通过：%d 项检查\033[0m\n",
                     (int)g_total_checks);
    }
    else
    {
        (void)printf("  \033[31m%d/%d 项失败\033[0m\n",
                     (int)g_failed_checks, (int)g_total_checks);
    }
    (void)printf("------------------------------------------------\n");

    return (0 == g_failed_checks) ? 0 : 1;
}
