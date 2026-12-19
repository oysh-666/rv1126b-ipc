/**
 * @file    wrtc_json.c
 * @brief   WebRTC 信令的 JSON 解析与转义（实现）
 * @author  oysh
 * @date    2026-11-01
 *
 * 设计理由（为什么用 cJSON、为什么错误码分级、为什么不截断）
 * 见 wrtc_json.h。
 */

#include "lib/net/wrtc/wrtc_json.h"

#include <stdlib.h>
#include <string.h>

#include "third_party/cjson/cJSON.h"

/* ============================ 句柄 ============================ */

/**
 * @brief   对调用方不透明的句柄 —— 内部就是一个 cJSON 根节点
 *
 * ★ 为什么要包一层而不是直接把 `cJSON*` 暴露出去：
 *    1. 调用方就不必 include cJSON 头（依赖面收窄到本文件）；
 *    2. 将来换库（不太可能，但）只改这里；
 *    3. `const wrtc_json_t *` 让"取值不改文档"在类型层面就成立
 *       —— cJSON 的 API 大多是 `cJSON*`（非 const），
 *          直接暴露的话调用方一不小心就会改到文档。
 */
struct wrtc_json_t
{
    cJSON *pst_root;
};

/* ============================ 解析 ============================ */

wrtc_json_t *wrtc_json_parse(const char *psz_text, int32_t *ps32_err)
{
    wrtc_json_t *pst_json;
    cJSON       *pst_root;

    if (NULL != ps32_err)
    {
        *ps32_err = WRTC_JSON_ERR_SYNTAX;    /* 先给最可能的值 */
    }

    if (NULL == psz_text)
    {
        return NULL;
    }

    /*
     * ⚠️ `cJSON_Parse()` 内部会 `strlen()` —— 调用方必须保证
     *    `psz_text` 以 '\0' 结尾。见头文件的前置条件说明。
     *
     * ★ 不用 `cJSON_ParseWithLength()` 的原因：
     *   它的可用性取决于 cJSON 版本（1.7.14 有），但既然我们的
     *   契约已经保证 NUL 结尾，用 `Parse` 语义更直白。
     *   ⚠️ 若将来 body 契约变了（不再补 NUL），这里必须改成
     *      `cJSON_ParseWithLength(text, len)` —— 那时是**必须**改，
     *      否则回到越界读。
     */
    pst_root = cJSON_Parse(psz_text);
    if (NULL == pst_root)
    {
        return NULL;
    }

    /* ★ 只接受对象。信令格式是 {"sdp":..., "type":...}。
     *   传 "[1,2,3]" 或 "\"text\"" 进来说明客户端构造错了，
     *   继续下去只会在取值时得到一堆 NO_KEY，反而更难定位。*/
    if (0 == cJSON_IsObject(pst_root))
    {
        cJSON_Delete(pst_root);

        if (NULL != ps32_err)
        {
            *ps32_err = WRTC_JSON_ERR_NOT_OBJ;
        }
        return NULL;
    }

    pst_json = (wrtc_json_t *)calloc(1u, sizeof(*pst_json));
    if (NULL == pst_json)
    {
        /* ★ 分配失败也走 SYNTAX 错误码？不行 —— 那会误导。
         *   但 `wrtc_json_t` 只有 8 字节，在板子上几乎不可能失败；
         *   且调用方对"解析失败"的处理（回 400）在这里也算合理
         *   （它确实没能拿到可用的文档）。
         *   ⚠️ 诚实记录：这里没有单独的 OOM 错误码，因为分不出
         *      额外一个枚举值带来的收益小于复杂度。*/
        cJSON_Delete(pst_root);
        return NULL;
    }

    pst_json->pst_root = pst_root;

    if (NULL != ps32_err)
    {
        *ps32_err = WRTC_JSON_OK;
    }

    return pst_json;
}

void wrtc_json_free(wrtc_json_t *pst_json)
{
    if (NULL == pst_json)
    {
        return;
    }

    /* ★ `cJSON_Delete(NULL)` 是安全的（cJSON 内部有判空），
     *   但显式判断更清楚，也不依赖上游实现细节。*/
    if (NULL != pst_json->pst_root)
    {
        cJSON_Delete(pst_json->pst_root);
        pst_json->pst_root = NULL;
    }

    free(pst_json);

    return;
}

/* ============================ 取值 ============================ */

int32_t wrtc_json_get_string(const wrtc_json_t *pst_json, const char *psz_key,
                             char *psz_out, size_t st_cap)
{
    const cJSON *pst_item;
    size_t       st_len;

    if ((NULL == pst_json) || (NULL == pst_json->pst_root) ||
        (NULL == psz_key) || (NULL == psz_out) || (st_cap < 1u))
    {
        return WRTC_JSON_ERR_PARAM;
    }

    /* ★ 一开始就置空串：任何失败路径上 psz_out 都是"空的"而不是
     *   "上一次的内容"或"半截内容"。调用方即使忽略返回值也不会
     *   拿到脏数据（会拿到空串，明显不对）。
     *
     *   ⚠️ 这比"只在成功时写"更安全：后者在调用方忘记检查返回值时
     *      会读到**未初始化**的栈缓冲。*/
    psz_out[0] = '\0';

    /* ★ `cJSON_GetObjectItemCaseSensitive()` 而不是
     *   `cJSON_GetObjectItem()`：后者在 cJSON 里默认也是大小写敏感的，
     *   但显式写出来是为了让读者不必去查 cJSON 的默认行为。
     *   JSON 规范（RFC 8259）规定 key 大小写敏感，所以这是正确语义。*/
    pst_item = cJSON_GetObjectItemCaseSensitive(pst_json->pst_root, psz_key);
    if (NULL == pst_item)
    {
        return WRTC_JSON_ERR_NO_KEY;
    }

    /* ★ 用 `cJSON_IsString()` 而不是直接读 `->valuestring`：
     *   若 key 存在但值是 number/object/null，`valuestring` 是 NULL，
     *   直接 strcpy 会崩。还要区分"类型不对"和"没有 key" —— 见错误码。*/
    if (0 == cJSON_IsString(pst_item))
    {
        return WRTC_JSON_ERR_NOT_STR;
    }

    if (NULL == pst_item->valuestring)
    {
        /* ⚠️ 理论上 `cJSON_IsString()` 为真时 valuestring 非空，
         *    但 cJSON 的 `cJSON_CreateString(NULL)` 会造出
         *    type=String 且 valuestring=NULL 的节点。
         *    这只可能来自我们自己的构造代码，但防御一下成本为零。*/
        return WRTC_JSON_ERR_NOT_STR;
    }

    st_len = strlen(pst_item->valuestring);

    /* ★★ 绝不截断。见头文件里"为什么这点重要"的说明。
     *    st_cap 含末尾 '\0' ⇒ 需要 st_len + 1 字节。*/
    if ((st_len + 1u) > st_cap)
    {
        return WRTC_JSON_ERR_TOO_LONG;
    }

    (void)memcpy(psz_out, pst_item->valuestring, st_len + 1u);

    return WRTC_JSON_OK;
}

/* ============================ 转义 ============================ */

int32_t wrtc_json_escape(const char *psz_src, char *psz_dst, size_t st_cap)
{
    size_t st_used = 0u;

    if ((NULL == psz_src) || (NULL == psz_dst) || (st_cap < 1u))
    {
        return -1;
    }

    psz_dst[0] = '\0';

    while ('\0' != *psz_src)
    {
        const char *psz_rep = NULL;
        char        asz_hex[8];
        char        ch = *psz_src;

        switch (ch)
        {
        case '"':  psz_rep = "\\\""; break;
        case '\\': psz_rep = "\\\\"; break;
        case '\b': psz_rep = "\\b";  break;
        case '\f': psz_rep = "\\f";  break;
        case '\n': psz_rep = "\\n";  break;
        case '\r': psz_rep = "\\r";  break;
        case '\t': psz_rep = "\\t";  break;

        default:
            /*
             * ★★ RFC 8259 §7：U+0000–U+001F 必须转义。
             *
             * 上面已经覆盖了 5 个有短写法的（\b \f \n \r \t）。
             * 剩下的控制字符**必须**写成 \u00XX，否则生成的 JSON
             * 是非法文档 —— 浏览器 JSON.parse 抛异常，
             * 表现为"answer 返回 200 但浏览器报解析失败"。
             *
             * ⚠️ 这是手写旧实现漏掉的部分（它只处理了 \r \n \t）。
             */
            if ((unsigned char)ch < 0x20u)
            {
                static const char ac_hex[] = "0123456789abcdef";

                asz_hex[0] = '\\';
                asz_hex[1] = 'u';
                asz_hex[2] = '0';
                asz_hex[3] = '0';
                asz_hex[4] = ac_hex[((unsigned char)ch >> 4) & 0x0Fu];
                asz_hex[5] = ac_hex[(unsigned char)ch & 0x0Fu];
                asz_hex[6] = '\0';

                psz_rep = asz_hex;
            }
            break;
        }

        if (NULL != psz_rep)
        {
            size_t st_n = strlen(psz_rep);

            if ((st_used + st_n + 1u) > st_cap)
            {
                psz_dst[0] = '\0';      /* ★ 不返回半截结果 */
                return -1;
            }
            (void)memcpy(psz_dst + st_used, psz_rep, st_n);
            st_used += st_n;
        }
        else
        {
            if ((st_used + 2u) > st_cap)
            {
                psz_dst[0] = '\0';
                return -1;
            }
            psz_dst[st_used++] = ch;
        }

        psz_src++;
    }

    psz_dst[st_used] = '\0';

    return 0;
}
