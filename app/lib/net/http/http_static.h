/**
 * @file    http_static.h
 * @brief   静态文件服务（路径安全 + MIME + 读文件）
 * @author  oysh
 * @date    2026-11-01
 *
 * @par 为什么把它从 #17 那个坑里拆出来
 * 归档前的问题 #17：
 *
 *     "静态文件上限与输出缓冲脱钩 → 404 / ERR_CONTENT_LENGTH_MISMATCH"
 *
 * 根因是"读文件的缓冲上限"与"声称的 Content-Length"取自两个不同常量。
 * 修复的思路是让它们共用同一个来源（`st.st_size`），但**当时这个思路
 * 只存在于注释里**，没有任何东西阻止下一个人再写错一次。
 *
 * ⇒ 本模块把这件事变成**结构**：
 *      `http_static_resolve_path()` 只回答"这个路径安不安全、应该打开哪个文件"
 *      `http_static_open()`          只回答"打开它、告诉我真实大小"
 *      Content-Length 由 `http_static_open()` 填进同一个结构体
 *   调用方拿不到"另一个独立的大小"，于是不可能脱钩。
 *
 * @par 路径安全是纯函数，可以离线把攻击串全过一遍
 * `http_static_resolve_path()` 不碰文件系统 —— 它只做字符串检查。
 * 于是单测可以直接喂 `../../etc/passwd`、`%2e%2e/`、`/a/../../` 等等。
 */

#ifndef HTTP_STATIC_H_
#define HTTP_STATIC_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 拼接后的完整路径上限 */
#define HTTP_STATIC_PATH_MAX    (512u)

/** 允许提供的单文件上限（超过则 413，绝不截断）*/
#define HTTP_STATIC_FILE_MAX    (4u * 1024u * 1024u)

/**
 * @brief   路径安全检查 + 拼接完整路径（**纯函数，不碰文件系统**）
 *
 * @param   psz_root   静态文件根目录（如 "/userdata/wrtc/static"）
 * @param   psz_rel    请求路径（**已经过 URL 解码**，如 "/index.html"）
 * @param   psz_out    【出】拼接结果
 * @param   u32_cap    输出缓冲容量
 *
 * @return   0  安全，`psz_out` 里是完整路径
 * @return  -1  参数非法或缓冲不足
 * @return  -2  **路径穿越**（调用方回 400）
 * @return  -3  请求的是目录（调用方应自行决定补 index.html 或 404）
 *
 * @note    ★★ 检查的是**已解码**的路径。
 *            这一点必须由调用方保证（`http_req_parse_head` 已做）。
 *            若在解码前检查，`%2e%2e` 会绕过 —— 只看原始串的检查
 *            等于没有检查。
 *
 * @note    ★ 拒绝的形态（全部有单测）：
 *            ".."            → 任何位置出现就拒绝（不是只查开头）
 *            "//"            → 双斜杠（某些文件系统语义不同）
 *            以 '/' 结尾      → 目录（返回 -3，不在这里拼 index.html，
 *                              因为"要不要补 index"是**服务策略**不是安全问题）
 *
 * @note    ⚠️ 本函数**不**检查符号链接。若静态目录里放了指向 `/etc` 的
 *            软链，这里拦不住。部署时该目录应只读且归 root 所有。
 */
int32_t http_static_resolve_path(const char *psz_root, const char *psz_rel,
                                 char *psz_out, uint32_t u32_cap);

/**
 * @brief   按扩展名取 Content-Type
 * @return  静态字符串（不要 free）；未知扩展名返回
 *          "application/octet-stream"
 */
const char *http_static_mime(const char *psz_path);

/**
 * @brief   一个已打开的静态文件
 */
typedef struct
{
    int32_t  s32_fd;
    uint64_t u64_size;          /**< ★ 来自 fstat，是**唯一真相** */
    char     sz_mime[64];
} http_static_file_t;

/**
 * @brief   打开静态文件并取其真实大小
 *
 * @param   psz_path   由 `http_static_resolve_path()` 产出的完整路径
 * @param   pst_file   【出】打开结果
 *
 * @return   0  成功
 * @return  -1  打不开 / 不是普通文件 / 参数非法
 * @return  -2  超过 `HTTP_STATIC_FILE_MAX`（调用方回 **413**）
 *
 * @note    ★★ `u64_size` 直接来自 `fstat`，并且**将同时用作**：
 *            ① 上限判断（超过就 -2，不返回截断的 content-length）
 *            ② 调用方构造响应的 Content-Length
 *          ⇒ 结构上不可能出现"声称 8KB 实际只有 4KB"。
 *
 * @note    ★ 用 `O_CLOEXEC`：避免 fd 泄漏到子进程（OTA 升级会 fork）。
 */
int32_t http_static_open(const char *psz_path, http_static_file_t *pst_file);

/**
 * @brief   读文件的一段（供分块发送大文件用）
 * @return  >0 读到的字节数 / 0 EOF / <0 出错
 */
int32_t http_static_read(http_static_file_t *pst_file, uint8_t *pu8_buf,
                         uint32_t u32_cap);

/** 关闭（幂等）*/
void http_static_close(http_static_file_t *pst_file);

#ifdef __cplusplus
}
#endif

#endif /* HTTP_STATIC_H_ */
