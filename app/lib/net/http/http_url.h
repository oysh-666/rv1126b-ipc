/**
 * @file    http_url.h
 * @brief   URL 百分号编解码（纯函数，宿主机可单测）
 * @author  oysh
 * @date    2026-11-01
 *
 * @par 为什么单独成文件
 * 这两个函数是 HTTP 层里**唯一零依赖**的部分（只用到 string.h），
 * 也就最适合做确定性单测。以前它们埋在 wrtc_http.c 里是 `static`，
 * 想测只能整套服务器起来，于是从来没人测过 —— 结果就是下面这个
 * 越界读一直躺在生产路径上。
 *
 * @par 解出来的字节可能不是合法 UTF-8
 * 本模块只做 %XX 到字节的机械映射，**不做字符集校验**。
 * 调用方若要把结果当文本用（日志、文件名），需自行验证；
 * 若只做路径匹配（本项目的用法），原始字节即可。
 */

#ifndef HTTP_URL_H_
#define HTTP_URL_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief   就地百分比解码
 * @param   psz_str  【in/out】待解码字符串，解码结果就地覆盖
 * @return  0  成功
 * @return  -1 出现非法转义（"%zz"、结尾单个 "%"、"%A"，或 "%00"）
 *
 * @note    ★ 输出长度 ≤ 输入长度，所以就地覆盖安全，无需额外缓冲。
 *          ★★ 非法转义必须**报错**而不是"原样保留"：
 *            原样保留会让 `%2e%2` 这类半解码串穿到下游，
 *            把路径穿越检查变成可绕过的 —— 校验点一旦能被绕过，
 *            就等于没有校验。
 *          ★★ `%00` 也归入非法：解出 NUL 会让 C 字符串在此截断，
 *            “检查时的路径”与“open() 打开的路径”于是不一致
 *            （null-byte injection）。
 */
int32_t http_url_decode(char *psz_str);

/**
 * @brief   百分比编码（把不安全字符转成 %XX）
 * @param   psz_src   源字符串（以 '\0' 结尾）
 * @param   psz_dst   【出】目标缓冲，总是补 '\0'
 * @param   u32_cap   目标缓冲容量（含 '\0'）
 * @return  0  成功
 * @return  -1 缓冲不足（**不会写越界**，已写入部分仍是合法字符串）
 *
 * @note    保留字符集（RFC 3986 unreserved + 路径分隔）：
 *            A-Z a-z 0-9 - . _ ~ /
 *          其余一律编码。
 *          ★ 保留 '/' 是因为本项目的用途是路径，不是查询参数值；
 *            若将来要编码查询值，另加一个变体，不要改这里的语义。
 */
int32_t http_url_encode(const char *psz_src, char *psz_dst, uint32_t u32_cap);

#ifdef __cplusplus
}
#endif

#endif /* HTTP_URL_H_ */
