/**
 * @file    wrtc_json.h
 * @brief   WebRTC 信令的 JSON 解析与转义（基于 cJSON）
 * @author  oysh
 * @date    2026-11-01
 *
 * @par 为什么要把 JSON 处理单独拆出来
 *
 * 原来 `wrtc_bridge.c` 里有 168 行手写的 `json_get_string()` / `json_escape()`，
 * 跟着 3880 行的 WebRTC 逻辑混在一起 —— **没法单测**。
 * 而它们处理的是**完全来自外部**的数据（浏览器发来的 offer），
 * 是最该有测试的部分。
 *
 * @par 手写实现的三个真实缺陷（不是"理论上可能"）
 *
 * ### ① `strstr` 找 key 会在值内部误命中
 *
 *     {"type":"offer","sdp":"...\"sdp\":\"fake\"..."}
 *                                      ^^^^^^ 定位到这里
 *
 * SDP 是纯文本，`a=x-` 自定义属性里出现 `"sdp"` 这样的字节序列完全可能。
 * 一旦命中值内部，后续解析全错。正确做法是**按 JSON 语法**遍历。
 *
 * ### ② 找不到结束引号时越过缓冲末尾
 *
 *     while ('\0' != *p_end) {
 *         if ('\\' == *p_end) { p_end += 2; continue; }   ← 截断时跨过 '\0'
 *         ...
 *     }
 *
 * 若 JSON 被截断在反斜杠处（`{"sdp":"abc\`），`p_end += 2` 跨过 `'\0'`，
 * 之后继续读**缓冲区之外**的内存。可从外网触发
 * （`POST /api/offer` 的 body 由客户端完全控制）。
 *
 * ### ③ `\uXXXX` 直接丢弃信息
 *
 * 原实现输出 `'?'` 然后 `p_scan += 5`。SDP 目前是 ASCII，
 * 但 JSON 规范允许用 `\uXXXX` 表达任意字符，某些 JS 实现会这么编码。
 *
 * ⇒ 三条都指向同一结论：**自己写 JSON 解析器是错的投资**。
 *   cJSON 已在 `third_party/cjson/`（1.7.14，MIT），用它。
 *
 * @par 前置条件：输入必须是以 '\0' 结尾的 C 字符串
 *
 * `cJSON_Parse()` 内部用 `strlen` 定位结尾。传"长度已知但没有结尾 NUL"
 * 的缓冲进去就是堆越界读。
 *
 * ★ 本项目里这条由 `http_server` 保证：分配 body 时多给 1 字节并在末尾
 *   补 '\0'（见 `http_server.c` 的 ⑤，以及 `http_request.h` 里
 *   `pu8_body` 字段的契约说明）。这个契约**有单测守着**
 *   （`test_http_server.c` 的 `test_server_body_nul_terminated`）。
 */

#ifndef WRTC_JSON_H_
#define WRTC_JSON_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================ 错误码 ============================ */
/*
 * ★ 为什么不只返回 -1（旧实现的写法）：
 *    调用方需要**分情况响应**，而 -1 让所有情况长得一样：
 *      · 语法错 / 不是对象  → 客户端发错东西，应回 400 并说明
 *      · 没有 sdp 字段      → 客户端漏了必需字段，应回 400 并指出字段名
 *      · 值不是字符串       → 客户端构造错了
 *      · 太长               → **服务端**的限制，该大声说出来而不是静默截断
 *    把四种揉成 -1，现场只能看到"offer 处理失败"，得读源码才知道原因。
 */

#define WRTC_JSON_OK            (0)

/** 文本不是合法 JSON（语法错 / 空 / NULL）*/
#define WRTC_JSON_ERR_SYNTAX    (-1)

/** JSON 合法但根节点不是对象（例如是数组或裸字符串）*/
#define WRTC_JSON_ERR_NOT_OBJ   (-2)

/** 参数非法（NULL 指针、cap 太小）*/
#define WRTC_JSON_ERR_PARAM     (-3)

/** 对象里没有这个 key */
#define WRTC_JSON_ERR_NO_KEY    (-4)

/** key 存在但值不是字符串（例如是 number / object / null）*/
#define WRTC_JSON_ERR_NOT_STR   (-5)

/** 字符串太长，装不进调用方的缓冲（**不截断**，直接失败）*/
#define WRTC_JSON_ERR_TOO_LONG  (-6)

/* ============================ 解析句柄 ============================ */

/** 解析后的文档（对调用方不透明，内部是 cJSON 根节点）*/
typedef struct wrtc_json_t wrtc_json_t;

/**
 * @brief   解析一段 JSON 文本
 *
 * @param   psz_text   **必须以 '\0' 结尾**（见文件头的前置条件）
 * @param   ps32_err   【出】失败时的错误码（`WRTC_JSON_ERR_*`）。**可为 NULL**
 *
 * @return  句柄；NULL = 失败（`ps32_err` 给出原因）
 *
 * @note    ★ 只接受**根节点是对象**的文档（我们的信令格式是
 *            `{"sdp":"...","type":"offer"}`）。传 `"[1,2,3]"` 进来
 *            返回 NULL + `WRTC_JSON_ERR_NOT_OBJ`。
 *
 * @note    ★ 错误码走**可选出参**，而不是拆成 `parse` / `parse2` 两个函数 ——
 *            拆两个会让调用点纠结"该用哪个"，而"不关心具体原因"的
 *            调用方只要传 NULL 就行。
 */
wrtc_json_t *wrtc_json_parse(const char *psz_text, int32_t *ps32_err);

/** 释放（允许 NULL；幂等）*/
void wrtc_json_free(wrtc_json_t *pst_json);

/* ============================ 取值 ============================ */

/**
 * @brief   取一个字符串字段
 *
 * @param   pst_json   句柄
 * @param   psz_key    字段名（**大小写敏感** —— JSON 就是大小写敏感的）
 * @param   psz_out    【出】字符串内容（不含 JSON 引号，**已反转义**）
 * @param   st_cap     输出缓冲容量
 *
 * @return  `WRTC_JSON_OK` 或 `WRTC_JSON_ERR_*`
 *
 * @note    ★★ **绝不截断**。装不下就返回 `WRTC_JSON_ERR_TOO_LONG`，
 *            且 `psz_out` 被置成**空串**（而不是被截断的前半段）。
 *
 *            为什么这点重要：手写旧实现用的是
 *            `while (... && (st_used + 1u < st_cap))` —— **静默截断**。
 *            而 SDP 被截断的后果不是"少一行"，是**整份 answer 协商失败**，
 *            而日志里只会看到"收到 offer"，完全指不到长度问题。
 *
 * @note    ★ 空字符串 `""` 是合法值 → 返回 `WRTC_JSON_OK` 且 `psz_out[0] == '\0'`。
 *            "字段不存在"（`ERR_NO_KEY`）和"字段是空串"是**不同**的情况，不合并。
 */
int32_t wrtc_json_get_string(const wrtc_json_t *pst_json, const char *psz_key,
                             char *psz_out, size_t st_cap);

/* ============================ 转义 ============================ */

/**
 * @brief   把任意文本转义成可以放进 JSON 字符串字面量的内容
 *
 * @param   psz_src   源文本（以 '\0' 结尾）
 * @param   psz_dst   【出】转义结果（**不含首尾双引号**）
 * @param   st_cap    输出缓冲容量（含末尾 '\0'）
 *
 * @return  0 成功；-1 失败（缓冲不足，`psz_dst` 置空串）
 *
 * @note    ★★ 与手写旧实现的关键差异：**补全全部 0x01–0x1F 控制字符**。
 *
 *     JSON 规范（RFC 8259 §7）要求 U+0000..U+001F **必须**转义，
 *     而旧实现只处理了 `\r` `\n` `\t` 三个。
 *     剩下的（如 `\b` `\f` 或垂直制表 0x0B）会被**原样写进 JSON**，
 *     产生**非法文档** —— 浏览器 `JSON.parse` 直接抛异常，
 *     表现为"answer 返回 200 但浏览器报解析失败"，
 *     极难关联到"SDP 里混进了一个控制字符"。
 *
 * @note    ★ 不转义 `'`（单引号）和 `/`（斜杠）：
 *            JSON 不要求，且不转义输出更短。SDP 的 `a=` 值里可能有斜杠。
 *
 * @note    ★ 非 ASCII（>= 0x80）**原样保留**：
 *            JSON 字符串允许直接放 UTF-8 字节（RFC 8259 §8.1）。
 *            转成 `\uXXXX` 会让内容膨胀且无收益。
 *            ⚠️ 前提是源文本本身是合法 UTF-8 —— SDP 是 ASCII，成立。
 */
int32_t wrtc_json_escape(const char *psz_src, char *psz_dst, size_t st_cap);

#ifdef __cplusplus
}
#endif

#endif /* WRTC_JSON_H_ */
