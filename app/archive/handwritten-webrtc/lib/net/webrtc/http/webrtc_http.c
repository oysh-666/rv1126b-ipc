/**
 * @file    webrtc_http.c
 * @brief   极简 HTTP 信令服务实现（关卡 6）
 * @author  oysh
 * @date    2026-09-20
 *
 * 线程模型：
 *   accept 线程：poll(listen_fd) → accept → 【同步处理完整个请求】→ close
 *
 *   ★ 为什么同步处理（不用线程池）：
 *     信令请求极短（解析 SDP 是内存操作，微秒级），
 *     而且一次只有一个浏览器连。线程池是过度设计。
 *
 *   ⚠️ 但要注意：handle_offer 会调 DTLS 相关的东西吗？
 *     不会 —— 它只解析 SDP 并生成 answer（纯内存操作），
 *     DTLS 握手发生在 UDP 那侧（webrtc_session 的收包线程）。
 *     所以这里同步处理是安全的，不会卡住多久。
 */

#define _GNU_SOURCE

#include "webrtc_http.h"

#include "cam_log.h"
#include "dtls_session.h"   /* ★ DTLS_FINGERPRINT_STR_MAX ——
                              *   webrtc_session.h 只 include 了 sdp_builder.h，
                              *   这个常量定义在 dtls_session.h。*/
#include "sdp_builder.h"
#include "webrtc_server.h"  /* ★ 多会话模式（关卡 8）*/

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/* ============================ 内部常量 ============================ */

#define POLL_TIMEOUT_MS     (200)
#define STATIC_PATH_MAX     (512u)

/* ============================ 结构 ============================ */

struct webrtc_http_t
{
    int32_t           s32_listen_fd;
    uint16_t          u16_port;

    /* ================================================================
     * ★★ 两种模式（二选一）—— 关卡 8 支持多客户端时引入
     *
     * ① 单会话模式：`pst_session` 非空，`pst_server` 为空
     *      用于：开发机探针（webrtc_probe.c）、单元测试
     *      行为：所有 offer 都交给这【唯一】的会话
     *            （第二个 offer 会重置它 —— 也就是旧的"顶掉"行为）
     *
     * ② 多会话模式：`pst_server` 非空，`pst_session` 为空
     *      用于：正式产品（media_pipeline）
     *      行为：每个 offer 分配【新会话】（独立端口）
     *            → 多个浏览器可同时观看
     *
     * ★ 为什么用两个指针而不是"一个 void* + 一个类型标志"：
     *   类型安全 + 编译期能查出误用（-Wall 会拦下传错类型）。
     * ================================================================ */
    webrtc_session_t *pst_session;
    webrtc_server_t  *pst_server;

    char              asz_static_dir[STATIC_PATH_MAX];

    pthread_t         th_accept;
    atomic_int        s32_running;
    atomic_int        s32_should_stop;

    webrtc_http_log_fn fn_log;
    void              *p_log_user;

    /* ---- 统计 ---- */
    atomic_ullong     u64_requests;
    atomic_ullong     u64_offer_ok;
    atomic_ullong     u64_offer_failed;
};

/* ============================ 日志 ============================ */

static void http_log(webrtc_http_t *pst_http, const char *psz_fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void http_log(webrtc_http_t *pst_http, const char *psz_fmt, ...)
{
    char    asz_line[320];
    va_list st_ap;

    va_start(st_ap, psz_fmt);
    (void)vsnprintf(asz_line, sizeof(asz_line), psz_fmt, st_ap);
    va_end(st_ap);

    if ((NULL != pst_http) && (NULL != pst_http->fn_log))
    {
        pst_http->fn_log(asz_line, pst_http->p_log_user);
    }
    else
    {
        CAM_LOG("[http] %s", asz_line);
    }
}

/* ============================ HTTP 响应构造 ============================ */

/**
 * @brief 追加一段文本到输出缓冲
 * @return 0 成功；-1 缓冲不足
 */
static int32_t append(char *psz_out, uint32_t u32_cap, uint32_t *pu32_used,
                      const char *psz_fmt, ...)
    __attribute__((format(printf, 4, 5)));

static int32_t append(char *psz_out, uint32_t u32_cap, uint32_t *pu32_used,
                      const char *psz_fmt, ...)
{
    va_list st_ap;
    int32_t s32_n;

    if (*pu32_used >= u32_cap)
    {
        return -1;
    }

    va_start(st_ap, psz_fmt);
    s32_n = vsnprintf(psz_out + *pu32_used, (size_t)(u32_cap - *pu32_used),
                      psz_fmt, st_ap);
    va_end(st_ap);

    if (s32_n < 0)
    {
        return -1;
    }
    if ((uint32_t)s32_n >= (u32_cap - *pu32_used))
    {
        return -1;
    }

    *pu32_used += (uint32_t)s32_n;
    return 0;
}

/** HTTP 状态码 → 原因短语 */
static const char *status_text(int32_t s32_code)
{
    switch (s32_code)
    {
    case 200:
        return "OK";
    case 204:
        return "No Content";
    case 400:
        return "Bad Request";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 413:
        return "Payload Too Large";
    case 415:
        return "Unsupported Media Type";
    case 500:
        return "Internal Server Error";
    default:
        return "Unknown";
    }
}

/**
 * @brief 生成一个 HTTP 响应（含 CORS 头）
 *
 * ★ CORS 头是必须的：页面的源（http://ip:8080 或 file://）
 *   与信令服务器不一定同源，缺了这些头浏览器会在 fetch 处拦下，
 *   而报错信息（CORS policy）完全指向不了服务器。
 */
static int32_t build_response(char *psz_out, uint32_t u32_cap,
                              uint32_t *pu32_used, int32_t s32_code,
                              const char *psz_content_type,
                              const char *psz_body, uint32_t u32_body_len)
{
    if (0 != append(psz_out, u32_cap, pu32_used, "HTTP/1.1 %d %s\r\n",
                    s32_code, status_text(s32_code)))
    {
        return -1;
    }

    /* ---- CORS：缺了浏览器会拦下 ---- */
    if (0 != append(psz_out, u32_cap, pu32_used,
                    "Access-Control-Allow-Origin: *\r\n"))
    {
        return -1;
    }
    if (0 != append(psz_out, u32_cap, pu32_used,
                    "Access-Control-Allow-Methods: POST, GET, OPTIONS\r\n"))
    {
        return -1;
    }
    if (0 != append(psz_out, u32_cap, pu32_used,
                    "Access-Control-Allow-Headers: Content-Type\r\n"))
    {
        return -1;
    }
    if (0 != append(psz_out, u32_cap, pu32_used,
                    "Access-Control-Max-Age: 86400\r\n"))
    {
        return -1;
    }

    /* ---- 内容 ---- */
    if (0 != append(psz_out, u32_cap, pu32_used,
                    "Content-Type: %s\r\n",
                    (NULL != psz_content_type) ? psz_content_type
                                               : "text/plain; charset=utf-8"))
    {
        return -1;
    }

    if (0 != append(psz_out, u32_cap, pu32_used, "Content-Length: %u\r\n",
                    (unsigned)u32_body_len))
    {
        return -1;
    }

    /* ★ Connection: close —— 我们用"一个请求一个连接"的最简模型，
     *   明确告诉客户端不要复用（否则浏览器可能等我们保持连接）。*/
    if (0 != append(psz_out, u32_cap, pu32_used, "Connection: close\r\n\r\n"))
    {
        return -1;
    }

    /* ---- body ---- */
    if (u32_body_len > 0u)
    {
        if ((*pu32_used + u32_body_len) > u32_cap)
        {
            return -1;
        }
        memcpy(psz_out + *pu32_used, psz_body, u32_body_len);
        *pu32_used += u32_body_len;
    }

    return 0;
}

/** 便捷：生成 JSON 错误响应 */
static int32_t build_json_error(char *psz_out, uint32_t u32_cap,
                                uint32_t *pu32_used, int32_t s32_code,
                                const char *psz_msg)
{
    char asz_body[512];

    (void)snprintf(asz_body, sizeof(asz_body),
                   "{\"ok\":false,\"error\":\"%s\"}", psz_msg);

    return build_response(psz_out, u32_cap, pu32_used, s32_code,
                          "application/json", asz_body,
                          (uint32_t)strlen(asz_body));
}

/* ============================ HTTP 请求解析 ============================ */

/**
 * @brief JSON 字符串转义（把 " 和 \ 和换行转义）
 *
 * ★ 必需：SDP 里有 CRLF（\r\n），直接塞进 JSON 字符串会让 JSON 非法。
 *   JSON 规范要求控制字符必须转义。
 */
static uint32_t json_escape(char *psz_out, uint32_t u32_cap,
                            const char *psz_in)
{
    uint32_t u32_i = 0;
    uint32_t u32_o = 0;

    while (('\0' != psz_in[u32_i]) && (u32_o + 3u < u32_cap))
    {
        char c = psz_in[u32_i];

        switch (c)
        {
        case '"':
            psz_out[u32_o++] = '\\';
            psz_out[u32_o++] = '"';
            break;
        case '\\':
            psz_out[u32_o++] = '\\';
            psz_out[u32_o++] = '\\';
            break;
        case '\r':
            psz_out[u32_o++] = '\\';
            psz_out[u32_o++] = 'r';
            break;
        case '\n':
            psz_out[u32_o++] = '\\';
            psz_out[u32_o++] = 'n';
            break;
        case '\t':
            psz_out[u32_o++] = '\\';
            psz_out[u32_o++] = 't';
            break;
        default:
            psz_out[u32_o++] = c;
            break;
        }
        u32_i++;
    }

    psz_out[u32_o] = '\0';
    return u32_o;
}

/**
 * @brief JSON 字符串反转义（把 \r \n \" \\ 还原）
 *
 * ★ 浏览器发来的是 JSON，SDP 里的 CRLF 是 \r\n【转义形式】。
 *   不反转义直接喂给 SDP 解析器 → 整段被当成一行 → 解析失败。
 */
static uint32_t json_unescape(char *psz_out, uint32_t u32_cap,
                              const char *psz_in)
{
    uint32_t u32_i = 0;
    uint32_t u32_o = 0;

    while (('\0' != psz_in[u32_i]) && (u32_o + 1u < u32_cap))
    {
        if (('\\' == psz_in[u32_i]) && ('\0' != psz_in[u32_i + 1u]))
        {
            char c = psz_in[u32_i + 1u];

            switch (c)
            {
            case 'r':
                psz_out[u32_o++] = '\r';
                break;
            case 'n':
                psz_out[u32_o++] = '\n';
                break;
            case 't':
                psz_out[u32_o++] = '\t';
                break;
            case '"':
                psz_out[u32_o++] = '"';
                break;
            case '\\':
                psz_out[u32_o++] = '\\';
                break;
            case '/':
                psz_out[u32_o++] = '/';
                break;
            default:
                /* 不认识的转义 → 原样保留反斜杠与字符 */
                if (u32_o + 2u < u32_cap)
                {
                    psz_out[u32_o++] = '\\';
                    psz_out[u32_o++] = c;
                }
                break;
            }
            u32_i += 2u;
        }
        else
        {
            psz_out[u32_o++] = psz_in[u32_i++];
        }
    }

    psz_out[u32_o] = '\0';
    return u32_o;
}

/**
 * @brief 从 JSON 里取某个字符串字段的值（极简实现，够用即可）
 *
 * @param psz_json   JSON 文本
 * @param psz_key    字段名（不含引号）
 * @param psz_out    输出（已反转义）
 * @param u32_cap    容量
 * @return 1 找到；0 没找到
 *
 * ★ 为什么不引一个 JSON 库：
 *   我们只需要取一个字符串字段。写 40 行搞定，引库要多一份依赖。
 *   ⚠️ 局限：不处理嵌套对象、不处理转义后的引号出现在 key 名里。
 *      对"浏览器发来的 offer"这个受控输入足够了。
 */
static int32_t json_get_string(const char *psz_json, const char *psz_key,
                               char *psz_out, uint32_t u32_cap)
{
    char        asz_pattern[128];
    const char *p;
    char       *p_out_start = psz_out;
    uint32_t    u32_o       = 0;

    (void)snprintf(asz_pattern, sizeof(asz_pattern), "\"%s\"", psz_key);

    p = strstr(psz_json, asz_pattern);
    if (NULL == p)
    {
        return 0;
    }

    p += strlen(asz_pattern);

    /* 跳过空白和冒号 */
    while ((' ' == *p) || ('\t' == *p))
    {
        p++;
    }
    if (':' != *p)
    {
        return 0;
    }
    p++;

    while ((' ' == *p) || ('\t' == *p))
    {
        p++;
    }

    if ('"' != *p)
    {
        return 0;
    }
    p++;

    /* 找结束引号（跳过转义的）*/
    while (('\0' != *p) && (u32_o + 1u < u32_cap))
    {
        if (('\\' == *p) && ('\0' != p[1]))
        {
            p_out_start[u32_o++] = *p++;
            p_out_start[u32_o++] = *p++;
            continue;
        }
        if ('"' == *p)
        {
            break;
        }
        p_out_start[u32_o++] = *p++;
    }
    p_out_start[u32_o] = '\0';

    /* ★ 反转义：JSON 里的 \r\n 是两字符，SDP 需要真正的 CRLF */
    if (NULL != strchr(p_out_start, '\\'))
    {
        char asz_tmp[WEBRTC_HTTP_MAX_BODY];

        (void)json_unescape(asz_tmp, sizeof(asz_tmp), p_out_start);
        (void)snprintf(psz_out, u32_cap, "%s", asz_tmp);
    }

    return 1;
}

/* ============================ 静态文件 ============================ */

/**
 * @brief 根据 URI 猜 Content-Type
 */
static const char *guess_content_type(const char *psz_path)
{
    const char *psz_dot = strrchr(psz_path, '.');

    if (NULL == psz_dot)
    {
        return "application/octet-stream";
    }

    if (0 == strcmp(psz_dot, ".html"))
    {
        return "text/html; charset=utf-8";
    }
    if (0 == strcmp(psz_dot, ".js"))
    {
        return "application/javascript; charset=utf-8";
    }
    if (0 == strcmp(psz_dot, ".css"))
    {
        return "text/css; charset=utf-8";
    }
    if (0 == strcmp(psz_dot, ".json"))
    {
        return "application/json; charset=utf-8";
    }
    if (0 == strcmp(psz_dot, ".png"))
    {
        return "image/png";
    }
    if (0 == strcmp(psz_dot, ".ico"))
    {
        return "image/x-icon";
    }

    return "application/octet-stream";
}

/**
 * @brief 读静态文件并生成响应
 * @return 0 成功；-1 文件不存在/读失败（调用方回 404）
 *
 * ★ 安全检查：拒绝 URI 里含 ".." —— 否则可以读 /etc/passwd。
 *   虽然这是局域网调试服务，但没有理由留这种洞。
 */
static int32_t serve_static(webrtc_http_t *pst_http, const char *psz_uri,
                            char *psz_out, uint32_t u32_cap,
                            uint32_t *pu32_used)
{
    char        asz_path[STATIC_PATH_MAX * 2u];
    char       *psz_body;
    struct stat st_stat;
    FILE       *pst_f;
    size_t      sz_read;
    int32_t     s32_ret;
    const char *psz_use_uri;

    if (('\0' == pst_http->asz_static_dir[0]) || (NULL == psz_uri))
    {
        return -1;
    }

    /* ★ 防目录穿越 */
    if (NULL != strstr(psz_uri, ".."))
    {
        http_log(pst_http, "⚠️ 拒绝可疑 URI（含 ..）：%s", psz_uri);
        return -1;
    }

    /* "/" → "/index.html" */
    psz_use_uri = ('\0' == psz_uri[1]) ? "/index.html" : psz_uri;

    (void)snprintf(asz_path, sizeof(asz_path), "%s%s",
                   pst_http->asz_static_dir, psz_use_uri);

    if (0 != stat(asz_path, &st_stat))
    {
        /* ⚠️ 加日志（原来静默 return -1）——
         *    "文件不存在"与"路径拼错"都表现为 404，
         *    没有日志时只能靠猜。*/
        http_log(pst_http, "⚠️ 静态文件不存在：%s", asz_path);
        return -1;
    }
    if (!S_ISREG(st_stat.st_mode))
    {
        http_log(pst_http, "⚠️ 静态路径不是普通文件：%s", asz_path);
        return -1;
    }
    /* ★★★ 关卡 10：用【静态文件专用】的上限，不是 WEBRTC_HTTP_MAX_BODY
     *
     * ⚠️⚠️ 这两个值必须分开（详见 webrtc_http.h 里两个常量的说明）：
     *    · `WEBRTC_HTTP_MAX_BODY` 同时是几处**栈/静态数组**的尺寸 ——
     *      改它会改变内存布局（实测：从 32KB 改到 64KB 让
     *      `au8_resp`/`asz_tmp` 各变成 68KB 栈数组 → **栈溢出** →
     *      进程被杀 → 浏览器 `ERR_CONNECTION_RESET`）
     *    · `WEBRTC_HTTP_STATIC_MAX_BYTES` 只用于本函数的 size 检查 ——
     *      静态文件是 **malloc** 的（见下面 `malloc(st_size + 1)`），
     *      与栈无关，可以放心调大
     *
     * ★ 所以：**"想支持更大的静态文件" 应该改后者，绝不能改前者**。*/
    if ((st_stat.st_size <= 0) ||
        (st_stat.st_size > (off_t)WEBRTC_HTTP_STATIC_MAX_BYTES))
    {
        /* ★ 这条日志是"事后补丁" —— 当时 index.html 涨到 34913 字节
         *   超过上限，服务端静默 404，浏览器侧完全看不出原因。
         *   ⚠️ 把"大小超限"与"文件不存在"区分开，下次一眼能定位。*/
        http_log(pst_http,
                 "❌ 静态文件大小超限或不合法：%s（%lld 字节，上限 %u）"
                 " —— 请调大 WEBRTC_HTTP_STATIC_MAX_BYTES",
                 asz_path, (long long)st_stat.st_size,
                 (unsigned)WEBRTC_HTTP_STATIC_MAX_BYTES);
        return -1;
    }

    psz_body = (char *)malloc((size_t)st_stat.st_size + 1u);
    if (NULL == psz_body)
    {
        return -1;
    }

    pst_f = fopen(asz_path, "rb");
    if (NULL == pst_f)
    {
        free(psz_body);
        return -1;
    }

    sz_read = fread(psz_body, 1u, (size_t)st_stat.st_size, pst_f);
    (void)fclose(pst_f);

    if (sz_read != (size_t)st_stat.st_size)
    {
        free(psz_body);
        return -1;
    }

    s32_ret = build_response(psz_out, u32_cap, pu32_used, 200,
                             guess_content_type(asz_path), psz_body,
                             (uint32_t)sz_read);

    free(psz_body);
    return s32_ret;
}

/* ============================ 请求处理（核心）============================ */

int32_t webrtc_http_handle_request(webrtc_http_t *pst_http,
                                   const uint8_t *pu8_req, uint32_t u32_req_len,
                                   uint8_t *pu8_resp, uint32_t u32_resp_cap,
                                   uint32_t *pu32_resp_len)
{
    /* ================================================================
     * ★ 这些缓冲必须 static（不是栈上）
     *
     * 加起来约 170 KB —— 放栈上太危险。
     *
     * ★ 用 static 安全的前提：【同一时刻只有一个请求在处理】——
     *   这正是我们的模型（accept 线程**串行**同步处理，无并发）：
     *   `accept_thread` 收到一个连接就处理完再 accept 下一个。
     *
     * ⚠️⚠️ 注意本函数【接收的响应缓冲】已经改成堆分配了
     *    （见 accept_thread）—— 那是**每请求**独立的，不需要 static。
     *    而这里的 static 缓冲是**解析工作区**（请求行/头/body/转义），
     *    生命周期只在单次调用内，所以共用一份是安全的。
     *
     * ⚠️ 如果将来改成线程池（并发处理请求），这里必须改成
     *    每线程一份（`__thread`）或堆分配 + 加锁 ——
     *    否则两个请求会**互相踩工作区**，症状是随机的解析错误。
     * ================================================================ */
    static char asz_req[WEBRTC_HTTP_MAX_REQUEST];
    static char asz_body[WEBRTC_HTTP_MAX_BODY];
    static char asz_offer[WEBRTC_HTTP_MAX_BODY];
    static char asz_escaped[WEBRTC_HTTP_MAX_BODY + 4096u];

    char        asz_method[16];
    char        asz_uri[512];
    char        asz_answer[SDP_ANSWER_BUF_BYTES];
    char       *p_body_start;
    char       *p_hdr_end;
    uint32_t    u32_used = 0;
    int32_t     s32_ret;
    int32_t     s32_matched;
    const char *psz_ct;

    if ((NULL == pst_http) || (NULL == pu8_req) || (NULL == pu8_resp) ||
        (NULL == pu32_resp_len))
    {
        return WEBRTC_HTTP_ERR_PARAM;
    }

    *pu32_resp_len = 0u;

    if ((0u == u32_req_len) || (u32_req_len >= sizeof(asz_req)))
    {
        (void)build_json_error((char *)pu8_resp, u32_resp_cap, &u32_used, 413,
                               "request too large or empty");
        *pu32_resp_len = u32_used;
        return 0;
    }

    /* ---- 拷成 NUL 结尾（方便用字符串函数）---- */
    memcpy(asz_req, pu8_req, u32_req_len);
    asz_req[u32_req_len] = '\0';

    /* ---- 解析请求行：METHOD URI VERSION ---- */
    /* ★★ 这里踩过一个坑，值得记：
     *   sscanf 的返回值是【成功赋值的说明符个数】，不是"全部匹配"。
     *   格式串里只有 2 个转换（%15s %511s），所以最多返回 2。
     *   曾写成 `if (3 != sscanf(...))` → 恒为真 → 【所有请求】都报
     *   "malformed request line"，连 curl 都进不来。
     *
     *   ⚠️ 而且症状有迷惑性：日志里【连一行 [http] 都没打】，
     *      看起来像"请求根本没到服务端"，实际是解析第一步就返回了。
     *
     *   正确写法：拿实际匹配数去比较（>= 2 即可，HTTP 版本可以不看）。*/
    s32_matched = sscanf(asz_req, "%15s %511s", asz_method, asz_uri);
    if (s32_matched < 2)
    {
        (void)build_json_error((char *)pu8_resp, u32_resp_cap, &u32_used, 400,
                               "malformed request line");
        *pu32_resp_len = u32_used;
        return 0;
    }

    /* ---- 找 body 起点 ---- */
    p_hdr_end = strstr(asz_req, "\r\n\r\n");
    if (NULL == p_hdr_end)
    {
        p_hdr_end = strstr(asz_req, "\n\n");
        if (NULL != p_hdr_end)
        {
            p_body_start = p_hdr_end + 2;
        }
        else
        {
            p_body_start = asz_req + u32_req_len;   /* 没 body */
        }
    }
    else
    {
        p_body_start = p_hdr_end + 4;
    }

    if (p_body_start > (asz_req + u32_req_len))
    {
        p_body_start = asz_req + u32_req_len;
    }

    /* ---- Content-Type（诊断用）---- */
    psz_ct = "?";
    {
        const char *p = strcasestr(asz_req, "Content-Type:");

        if (NULL != p)
        {
            p += 13;
            while ((' ' == *p) || ('\t' == *p))
            {
                p++;
            }
            psz_ct = p;
        }
    }

    (void)atomic_fetch_add(&pst_http->u64_requests, 1u);

    http_log(pst_http, "%s %s (Content-Type: %.40s)",
             asz_method, asz_uri, psz_ct);

    /* ================================================================
     * ★ OPTIONS 预检（preflight）
     *
     * 浏览器对 Content-Type: application/json 的 POST 会【先】发 OPTIONS。
     * 不响应它 → 预检失败 → 真正的 POST 根本不会发出。
     * 症状是服务器日志里【只有 OPTIONS，没有 POST】—— 很容易误判为
     * "浏览器没发请求"。
     * ================================================================ */
    if (0 == strcmp(asz_method, "OPTIONS"))
    {
        (void)build_response((char *)pu8_resp, u32_resp_cap, &u32_used, 204,
                             NULL, NULL, 0u);
        *pu32_resp_len = u32_used;
        return 0;
    }

    /* ================================================================
     * POST /api/webrtc/offer —— 核心路由
     * ================================================================ */
    if (0 == strcmp(asz_method, "POST"))
    {
        if (0 != strcmp(asz_uri, "/api/webrtc/offer"))
        {
            (void)build_json_error((char *)pu8_resp, u32_resp_cap, &u32_used,
                                   404, "no such POST route");
            *pu32_resp_len = u32_used;
            return 0;
        }

        /* ---- 取 body ---- */
        if ('\0' == *p_body_start)
        {
            (void)build_json_error((char *)pu8_resp, u32_resp_cap, &u32_used,
                                   400, "empty body");
            *pu32_resp_len = u32_used;
            return 0;
        }

        (void)snprintf(asz_body, sizeof(asz_body), "%s", p_body_start);

        /* ---- 从 JSON 里取 "sdp" 字段 ---- */
        asz_offer[0] = '\0';
        if (0 == json_get_string(asz_body, "sdp", asz_offer,
                                 sizeof(asz_offer)))
        {
            /* ★ 容错：也接受 body 直接就是裸 SDP（不用 JSON 包）
             *   这样用 curl 手工测试更方便。*/
            if (0 == strncmp(asz_body, "v=", 2u))
            {
                (void)snprintf(asz_offer, sizeof(asz_offer), "%s", asz_body);
                http_log(pst_http, "（body 是裸 SDP，非 JSON）");
            }
            else
            {
                (void)build_json_error((char *)pu8_resp, u32_resp_cap,
                                       &u32_used, 400,
                                       "missing \"sdp\" field in JSON body");
                *pu32_resp_len = u32_used;
                return 0;
            }
        }

        http_log(pst_http, "收到 offer（%u 字节，首行: %.60s）",
                 (unsigned)strlen(asz_offer), asz_offer);

        /* ================================================================
         * ★★ 关键分叉：单会话 vs 多会话（关卡 8）
         *
         * 单会话模式（探针）：
         *   所有 offer 交给同一个会话 —— 第二个会【重置】它
         *   （这是关卡 6/7 的行为，探针不需要多客户端）
         *
         * 多会话模式（产品）：
         *   每个 offer 分配【新会话】（独立 UDP 端口）
         *   → 多个浏览器可同时观看，互不干扰
         *
         * ⚠️ 多会话模式下【不能】复用已有会话：
         *    HTTP 层无法识别客户端身份（无 cookie/session id），
         *    "刷新页面"与"新客户端"在服务端看来完全一样。
         *    如果复用，就退化成"顶掉"（那正是要修的问题）。
         *    所以：新 offer 一律开新会话，旧会话靠【空闲超时】回收。
         * ================================================================ */
        {
            webrtc_session_t *pst_target;

            if (NULL != pst_http->pst_server)
            {
                char asz_err[128];

                asz_err[0] = '\0';
                pst_target = webrtc_server_acquire(pst_http->pst_server,
                                                   asz_err, sizeof(asz_err));
                if (NULL == pst_target)
                {
                    /* ★ 返回 503（服务不可用）而不是 400 ——
                     *   这不是客户端的错，是设备侧槽位/端口不足。*/
                    char asz_msg[192];

                    (void)atomic_fetch_add(&pst_http->u64_offer_failed, 1u);
                    (void)snprintf(asz_msg, sizeof(asz_msg),
                                   "设备繁忙，无法分配会话：%s", asz_err);
                    (void)build_json_error((char *)pu8_resp, u32_resp_cap,
                                           &u32_used, 503, asz_msg);
                    *pu32_resp_len = u32_used;
                    http_log(pst_http, "❌ %s", asz_msg);
                    return 0;
                }
            }
            else
            {
                pst_target = pst_http->pst_session;
            }

            /* ---- ★ 交给目标会话处理（解析 offer + 生成 answer）---- */
            s32_ret = webrtc_session_handle_offer(pst_target, asz_offer,
                                                  asz_answer,
                                                  sizeof(asz_answer));
        }

        if (0 != s32_ret)
        {
            char asz_msg[128];

            (void)atomic_fetch_add(&pst_http->u64_offer_failed, 1u);
            (void)snprintf(asz_msg, sizeof(asz_msg),
                           "handle_offer failed (code %d)", s32_ret);
            (void)build_json_error((char *)pu8_resp, u32_resp_cap, &u32_used,
                                   400, asz_msg);
            *pu32_resp_len = u32_used;
            return 0;
        }

        (void)atomic_fetch_add(&pst_http->u64_offer_ok, 1u);

        /* ---- 返回 answer（JSON 转义！SDP 里有 CRLF）---- */
        json_escape(asz_escaped, sizeof(asz_escaped), asz_answer);

        {
            uint32_t u32_body_used = 0u;
            char    *psz_body      = (char *)malloc(
                strlen(asz_escaped) + 256u);

            if (NULL == psz_body)
            {
                (void)build_json_error((char *)pu8_resp, u32_resp_cap,
                                       &u32_used, 500, "out of memory");
                *pu32_resp_len = u32_used;
                return 0;
            }

            (void)snprintf(psz_body, strlen(asz_escaped) + 256u,
                           "{\"ok\":true,\"sdp\":\"%s\"}", asz_escaped);

            u32_body_used = (uint32_t)strlen(psz_body);

            s32_ret = build_response((char *)pu8_resp, u32_resp_cap, &u32_used,
                                     200, "application/json", psz_body,
                                     u32_body_used);
            free(psz_body);

            if (0 != s32_ret)
            {
                /* 响应缓冲不够 —— 这不应该发生（answer 才 800 字节）*/
                http_log(pst_http, "❌ 响应缓冲不足（answer %u 字节）",
                         (unsigned)strlen(asz_answer));
                return WEBRTC_HTTP_ERR_PARAM;
            }
        }

        *pu32_resp_len = u32_used;
        http_log(pst_http, "✅ 已回 answer（%u 字节响应，"
                           "现在等浏览器发 DTLS）",
                 (unsigned)u32_used);
        return 0;
    }

    /* ================================================================
     * GET /api/webrtc/status —— 排障用
     * ================================================================ */
    if (0 == strcmp(asz_method, "GET"))
    {
        if (0 == strcmp(asz_uri, "/api/webrtc/status"))
        {
            webrtc_session_stats_t st_stats;
            webrtc_state_t         en_state;
            char                   asz_fp[DTLS_FINGERPRINT_STR_MAX];
            char                   asz_st[1280];   /* ★ 不叫 asz_body ——
                                                   *   外层已有一个同名变量，
                                                   *   -Wshadow 会拦下 */
            /* ⚠️ 这个尺寸【不是随便取的】，必须够装整个 JSON：
             *
             *   ★ 实测踩过：加降噪字段（ns_frames/ns_bypass）后
             *     编译直接报 -Wformat-truncation：
             *       directive output truncated writing 13 bytes
             *       into a region of size 0
             *
             *   ⚠️ 这个告警**不是误报** —— 1024 字节确实装不下了。
             *      （GCC 能证明会截断时才报；报"region of size 0"
             *        意味着在某些参数取值下剩余空间为 0。）
             *
             *   ★ 修法是【给它一个可证明够用的边界】：
             *     当前 JSON 约 1100 字节（含所有 NACK/TWCC/降噪字段），
             *     取 1280 留 ~16% 余量。
             *   ⚠️ 以后再往此 JSON 加字段，这里【必须同步扩】——
             *      否则又是同一个报错（这是好事：编译器会拦住我们）。*/

            /* ============================================================
             * ★ 多会话模式：汇总所有活跃会话
             *
             * ★★ 为什么必须汇总（而不是只看某一个）：
             *    用户排障时问的是"整体在发生什么"——
             *    "还有几个客户端在连？总共发了多少帧？"
             *    只看一路会漏掉另一路的问题。
             *
             * ⚠️ 这个分支也不能少：多会话模式下 pst_http->pst_session
             *    是 NULL，直接解引用会崩。
             * ============================================================ */
            if (NULL != pst_http->pst_server)
            {
                webrtc_server_aggregate_t st_agg;
                webrtc_server_stats_t     st_srv;

                (void)webrtc_server_get_aggregate(pst_http->pst_server,
                                                  &st_agg);
                (void)webrtc_server_get_stats(pst_http->pst_server, &st_srv);

                st_stats = st_agg.st_sum;

                /* 状态字符串：按客户端数+第一个客户端的状态给个摘要 */
                if (0u == st_agg.u32_clients)
                {
                    en_state = WEBRTC_STATE_IDLE;
                }
                else
                {
                    en_state = st_agg.ast_clients[0].en_state;
                }

                asz_fp[0] = '\0';
                (void)webrtc_server_get_fingerprint(pst_http->pst_server,
                                                    asz_fp, sizeof(asz_fp));

                /* 用一个宽松的缓冲：汇总数据 + 每路摘要 */
                {
                    char    *psz_body;
                    size_t   sz_cap = 4096u;
                    uint32_t u32_k;

                    psz_body = (char *)malloc(sz_cap);
                    if (NULL != psz_body)
                    {
                        int32_t s32_n;

                        s32_n = snprintf(
                            psz_body, sz_cap,
                            "{"
                            "\"ok\":true,"
                            "\"mode\":\"multi\","
                            "\"clients\":%u,"
                            "\"max_clients\":%u,"
                            "\"free_slots\":%u,"
                            "\"created\":%llu,"
                            "\"expired\":%llu,"
                            "\"state\":\"%s\","
                            "\"fingerprint\":\"%s\",",
                            (unsigned)st_agg.u32_clients,
                            (unsigned)WEBRTC_SERVER_MAX_CLIENTS,
                            (unsigned)st_srv.u32_free_slots,
                            (unsigned long long)st_srv.u64_created,
                            (unsigned long long)st_srv.u64_expired,
                            webrtc_session_state_str(en_state), asz_fp);

                        /* ---- 每路摘要 ---- */
                        for (u32_k = 0u; (u32_k < st_agg.u32_clients) &&
                                        (s32_n > 0) &&
                                        ((size_t)s32_n < sz_cap); u32_k++)
                        {
                            int32_t s32_m = snprintf(
                                &psz_body[s32_n], sz_cap - (size_t)s32_n,
                                "\"c%u\":{\"port\":%u,\"state\":\"%s\","
                                "\"frames\":%u,\"packets\":%u,"
                                "\"recv\":%u},",
                                (unsigned)u32_k,
                                (unsigned)st_agg.ast_clients[u32_k].u16_port,
                                webrtc_session_state_str(
                                    st_agg.ast_clients[u32_k].en_state),
                                (unsigned)st_agg.ast_clients[u32_k].u32_frames,
                                (unsigned)st_agg.ast_clients[u32_k].u32_packets,
                                (unsigned)
                                    st_agg.ast_clients[u32_k].u32_recv_total);
                            if ((s32_m <= 0) ||
                                ((size_t)(s32_n + s32_m) >= sz_cap))
                            {
                                break;
                            }
                            s32_n += s32_m;
                        }

                        if ((s32_n > 0) && ((size_t)s32_n < sz_cap - 512u))
                        {
                            (void)snprintf(
                                &psz_body[s32_n], sz_cap - (size_t)s32_n,
                                "\"stats\":{"
                                "\"offer_received\":%llu,"
                                "\"offer_parse_failed\":%llu,"
                                "\"recv_total\":%llu,"
                                "\"recv_stun\":%llu,"
                                "\"recv_dtls\":%llu,"
                                "\"recv_srtp\":%llu,"
                                "\"recv_icmp_errors\":%llu,"
                                "\"dtls_ok\":%llu,"
                                "\"dtls_failed\":%llu,"
                                "\"frames_sent\":%llu,"
                                "\"frames_dropped_no_key\":%llu,"
                                "\"packets_sent\":%llu,"
                                "\"bytes_sent\":%llu,"
                                "\"send_errors\":%llu,"
                                "\"recv_srtcp\":%llu,"
                                "\"rtcp_pli\":%llu,"
                                "\"rtcp_fir\":%llu,"
                                "\"rtcp_nack_blocks\":%llu,"
                                "\"rtcp_rr\":%llu,"
                                "\"nack_requested\":%llu,"
                                "\"nack_retransmitted\":%llu,"
                                "\"nack_miss\":%llu,"
                                "\"idr_requested\":%llu,"
                                /* ★★ 关卡 9：拥塞控制（GCC）+ pacing 排障字段
                                 *
                                 *  ⚠️ 这段是 **multi 模式**（每客户端独立会话）
                                 *     的那份 JSON —— 上面 `c0` 那个才是。
                                 *     它取的是【第一个活跃会话】的统计
                                 *     （多客户端时只展示一个，够排障用）。
                                 *
                                 *  ⚠️ 改 status 字段时**两处都要改**！
                                 *     这里曾经只改了单会话那份 → 板子跑 multi
                                 *     → 新字段完全看不到（二进制是对的，白折腾一轮）。*/
                                "\"gcc_bps\":%u,"
                                "\"gcc_recv_bps\":%u,"
                                "\"gcc_loss_permille\":%u,"
                                "\"gcc_state\":%d,"
                                "\"gcc_estimate_us\":%lld,"
                                "\"gcc_thresh_us\":%lld,"
                                "\"gcc_over\":%llu,"
                                "\"gcc_under\":%llu,"
                                "\"gcc_bps_changes\":%llu,"
                                "\"twcc_feedback\":%llu,"
                                "\"twcc_bad\":%llu,"
                                "\"twcc_pkts_ok\":%llu,"
                                "\"twcc_pkts_lost\":%llu,"
                                "\"send_hist_miss\":%llu,"
                                "\"pacer_dropped\":%llu,"
                                "\"pacer_send_errors\":%llu,"
                                "\"pacer_queue\":%u,"
                                /* ★ NACK 缓冲诊断（10 0% 未命中问题排查）*/
                                "\"nackbuf_stored\":%llu,"
                                "\"nackbuf_evicted\":%llu,"
                                "\"nackbuf_hit\":%llu,"
                                "\"nackbuf_slots\":%u,"
                                "\"nackbuf_miss_never\":%llu,"
                                "\"nackbuf_miss_old\":%llu,"
                                "\"nackbuf_miss_new\":%llu,"
                                "\"nackbuf_miss_len\":%llu,"
                                "\"nackbuf_miss_slot_seq\":%u,"
                                "\"last_sent_seq\":%u,"
                                "\"last_nack_req_seq\":%u,"
                                "\"nack_seq_gap_peak\":%u,"
                                "\"fake_loss_dropped\":%llu,"
                                /* ★★★ 关卡 10：降噪诊断（⚠️ 本文件【两处】都要改！）
                                 *
                                 * ⚠️⚠️ 我在这里踩了【第二次】同一个坑：
                                 *
                                 *   本文件有**两处**统计 JSON 输出：
                                 *     · ~1105 行：multi 模式的 per-client 段（本处）
                                 *     · ~1250 行：单会话模式那段
                                 *   我先只改了单会话那份，而板子实际跑的是 multi
                                 *   ⇒ 字段一直不出现（外部读到 None），
                                 *      看上去像"接口没生效"，实际是漏改一处。
                                 *
                                 *   ★ 而同文件上方约 56 行的老注释早就写着：
                                 *       "这里曾经只改了单会话那份 → 板子跑 multi …"
                                 *     —— 说明这类“一对多重复代码”靠记性必然出错。
                                 *     修任何统计字段时，**先 grep 字段名确认有几处**。
                                 *
                                 * ★ 判读：
                                 *   · ns_frames 持续增长 ⇒ 降噪真的在处理 ✅
                                 *   · ns_frames 停在 0    ⇒ 降噪未启用（或未创建）❌*/
                                "\"ns_frames\":%llu,"
                                "\"ns_bypass\":%llu"
                                "}}",
                                (unsigned long long)st_stats.u64_offer_received,
                                (unsigned long long)
                                    st_stats.u64_offer_parse_failed,
                                (unsigned long long)st_stats.u64_recv_total,
                                (unsigned long long)st_stats.u64_recv_stun,
                                (unsigned long long)st_stats.u64_recv_dtls,
                                (unsigned long long)st_stats.u64_recv_srtp,
                                (unsigned long long)
                                    st_stats.u64_recv_icmp_errors,
                                (unsigned long long)st_stats.u64_dtls_ok,
                                (unsigned long long)st_stats.u64_dtls_failed,
                                (unsigned long long)st_stats.u64_frames_sent,
                                (unsigned long long)
                                    st_stats.u64_frames_dropped_no_key,
                                (unsigned long long)st_stats.u64_packets_sent,
                                (unsigned long long)st_stats.u64_bytes_sent,
                                (unsigned long long)st_stats.u64_send_errors,
                                (unsigned long long)st_stats.u64_recv_srtcp,
                                (unsigned long long)st_stats.u64_rtcp_pli,
                                (unsigned long long)st_stats.u64_rtcp_fir,
                                (unsigned long long)
                                    st_stats.u64_rtcp_nack_blocks,
                                (unsigned long long)st_stats.u64_rtcp_rr,
                                (unsigned long long)st_stats.u64_nack_requested,
                                (unsigned long long)
                                    st_stats.u64_nack_retransmitted,
                                (unsigned long long)st_stats.u64_nack_miss,
                                (unsigned long long)st_stats.u64_idr_requested,
                                /* ★ 关卡 9：GCC + pacing */
                                (unsigned)st_stats.u32_gcc_bps,
                                (unsigned)st_stats.u32_gcc_recv_bps,
                                (unsigned)st_stats.u32_gcc_loss_permille,
                                (int)st_stats.s32_gcc_state,
                                (long long)st_stats.s64_gcc_estimate_us,
                                (long long)st_stats.s64_gcc_thresh_us,
                                (unsigned long long)st_stats.u64_gcc_over_count,
                                (unsigned long long)st_stats.u64_gcc_under_count,
                                (unsigned long long)st_stats.u64_gcc_bps_changes,
                                (unsigned long long)st_stats.u64_twcc_feedback,
                                (unsigned long long)st_stats.u64_twcc_bad,
                                (unsigned long long)
                                    st_stats.u64_twcc_packets_ok,
                                (unsigned long long)
                                    st_stats.u64_twcc_packets_lost,
                                (unsigned long long)
                                    st_stats.u64_gcc_send_hist_miss,
                                (unsigned long long)st_stats.u64_pacer_dropped,
                                (unsigned long long)st_stats.u64_pacer_send_errors,
                                (unsigned)st_stats.u32_pacer_queue_len,
                                (unsigned long long)st_stats.u64_nack_buf_stored,
                                (unsigned long long)st_stats.u64_nack_buf_evicted,
                                (unsigned long long)st_stats.u64_nack_buf_hit,
                                (unsigned)st_stats.u32_nack_buf_slots,
                                (unsigned long long)st_stats.u64_nack_buf_miss_never,
                                (unsigned long long)st_stats.u64_nack_buf_miss_old,
                                (unsigned long long)st_stats.u64_nack_buf_miss_new,
                                (unsigned long long)st_stats.u64_nack_buf_miss_len,
                                (unsigned)st_stats.u32_nack_buf_miss_slot_seq,
                                (unsigned)st_stats.u32_last_sent_seq,
                                (unsigned)st_stats.u32_last_nack_req_seq,
                                (unsigned)st_stats.u32_nack_seq_gap_peak,
                                (unsigned long long)st_stats.u64_fake_loss_dropped,
                                /* ★ 降噪（与上面的格式串【必须成对】——
                                 *   增删字段时两边一起改，否则
                                 *   -Wformat 会报参数个数不匹配）*/
                                (unsigned long long)st_stats.u64_ns_frames,
                                (unsigned long long)st_stats.u64_ns_bypass);
                        }

                        (void)build_response((char *)pu8_resp, u32_resp_cap,
                                             &u32_used, 200,
                                             "application/json", psz_body,
                                             (uint32_t)strlen(psz_body));
                        free(psz_body);
                        *pu32_resp_len = u32_used;
                        return 0;
                    }
                }
            }

            /* ---- 单会话模式（原有逻辑）---- */
            en_state = webrtc_session_get_state(pst_http->pst_session);
            (void)webrtc_session_get_stats(pst_http->pst_session, &st_stats);
            asz_fp[0] = '\0';
            (void)webrtc_session_get_fingerprint(pst_http->pst_session, asz_fp,
                                                 sizeof(asz_fp));

            (void)snprintf(
                asz_st, sizeof(asz_st),
                "{"
                "\"ok\":true,"
                "\"mode\":\"single\","
                "\"state\":\"%s\","
                "\"fingerprint\":\"%s\","
                "\"stats\":{"
                "\"offer_received\":%llu,"
                "\"offer_parse_failed\":%llu,"
                "\"recv_total\":%llu,"
                "\"recv_stun\":%llu,"
                "\"recv_dtls\":%llu,"
                "\"recv_srtp\":%llu,"
                "\"recv_icmp_errors\":%llu,"
                "\"dtls_ok\":%llu,"
                "\"dtls_failed\":%llu,"
                "\"frames_sent\":%llu,"
                "\"frames_dropped_no_key\":%llu,"
                "\"packets_sent\":%llu,"
                "\"bytes_sent\":%llu,"
                "\"send_errors\":%llu,"
                "\"recv_srtcp\":%llu,"
                "\"rtcp_pli\":%llu,"
                "\"rtcp_fir\":%llu,"
                "\"rtcp_nack_blocks\":%llu,"
                "\"rtcp_rr\":%llu,"
                "\"nack_requested\":%llu,"
                "\"nack_retransmitted\":%llu,"
                "\"nack_miss\":%llu,"
                "\"idr_requested\":%llu,"
                /* ★★ 关卡 9：拥塞控制（GCC）+ pacing 的排障字段 */
                "\"gcc_bps\":%u,"
                "\"gcc_recv_bps\":%u,"
                "\"gcc_loss_permille\":%u,"
                "\"gcc_state\":%d,"
                "\"gcc_estimate_us\":%lld,"
                "\"gcc_thresh_us\":%lld,"
                "\"gcc_over\":%llu,"
                "\"gcc_under\":%llu,"
                "\"gcc_bps_changes\":%llu,"
                "\"twcc_feedback\":%llu,"
                "\"twcc_bad\":%llu,"
                "\"twcc_pkts_ok\":%llu,"
                "\"twcc_pkts_lost\":%llu,"
                "\"send_hist_miss\":%llu,"
                "\"pacer_dropped\":%llu,"
                "\"pacer_send_errors\":%llu,"
                "\"pacer_queue\":%u,"
                "\"nackbuf_stored\":%llu,"
                "\"nackbuf_evicted\":%llu,"
                "\"nackbuf_hit\":%llu,"
                "\"nackbuf_slots\":%u,"
                "\"nackbuf_miss_never\":%llu,"
                "\"nackbuf_miss_old\":%llu,"
                "\"nackbuf_miss_new\":%llu,"
                "\"nackbuf_miss_len\":%llu,"
                "\"nackbuf_miss_slot_seq\":%u,"
                "\"last_sent_seq\":%u,"
                "\"last_nack_req_seq\":%u,"
                "\"nack_seq_gap_peak\":%u,"
                "\"fake_loss_dropped\":%llu,"
                /* ★★ 关卡 10：降噪诊断（★ 用于从外部验证降噪是否真在工作）
                 *
                 * ⚠️ 为什么要暴露这两个字段：
                 *   实测踩过 —— 调用方 memset 配置结构后漏填
                 *      s32_denoise_on（默认 0 = 关闭），降噪被**静默跳过**，
                 *      而初始化日志照打"已就绪"。用户反馈"跟之前基本没区别"，
                 *      从日志完全看不出来。
                 *
                 *   ★ 判读方法：
                 *     · ns_frames 持续增长  ⇒ 降噪真的在处理 ✅
                 *     · ns_frames 停在 0     ⇒ 降噪未启用（或未创建）❌
                 *     · ns_bypass 在涨而 ns_frames 不动 ⇒ 处于启动期跳帧
                 *       （正常，前 500ms；若一直如此则不正常）*/
                "\"ns_frames\":%llu,"
                "\"ns_bypass\":%llu"
                "}}",
                webrtc_session_state_str(en_state), asz_fp,
                (unsigned long long)st_stats.u64_offer_received,
                (unsigned long long)st_stats.u64_offer_parse_failed,
                (unsigned long long)st_stats.u64_recv_total,
                (unsigned long long)st_stats.u64_recv_stun,
                (unsigned long long)st_stats.u64_recv_dtls,
                (unsigned long long)st_stats.u64_recv_srtp,
                (unsigned long long)st_stats.u64_recv_icmp_errors,
                (unsigned long long)st_stats.u64_dtls_ok,
                (unsigned long long)st_stats.u64_dtls_failed,
                (unsigned long long)st_stats.u64_frames_sent,
                (unsigned long long)st_stats.u64_frames_dropped_no_key,
                (unsigned long long)st_stats.u64_packets_sent,
                (unsigned long long)st_stats.u64_bytes_sent,
                (unsigned long long)st_stats.u64_send_errors,
                (unsigned long long)st_stats.u64_recv_srtcp,
                (unsigned long long)st_stats.u64_rtcp_pli,
                (unsigned long long)st_stats.u64_rtcp_fir,
                (unsigned long long)st_stats.u64_rtcp_nack_blocks,
                (unsigned long long)st_stats.u64_rtcp_rr,
                (unsigned long long)st_stats.u64_nack_requested,
                (unsigned long long)st_stats.u64_nack_retransmitted,
                (unsigned long long)st_stats.u64_nack_miss,
                (unsigned long long)st_stats.u64_idr_requested,
                /* ★ 关卡 9：GCC + pacing */
                (unsigned)st_stats.u32_gcc_bps,
                (unsigned)st_stats.u32_gcc_recv_bps,
                (unsigned)st_stats.u32_gcc_loss_permille,
                (int)st_stats.s32_gcc_state,
                (long long)st_stats.s64_gcc_estimate_us,
                (long long)st_stats.s64_gcc_thresh_us,
                (unsigned long long)st_stats.u64_gcc_over_count,
                (unsigned long long)st_stats.u64_gcc_under_count,
                (unsigned long long)st_stats.u64_gcc_bps_changes,
                (unsigned long long)st_stats.u64_twcc_feedback,
                (unsigned long long)st_stats.u64_twcc_bad,
                (unsigned long long)st_stats.u64_twcc_packets_ok,
                (unsigned long long)st_stats.u64_twcc_packets_lost,
                (unsigned long long)st_stats.u64_gcc_send_hist_miss,
                (unsigned long long)st_stats.u64_pacer_dropped,
                (unsigned long long)st_stats.u64_pacer_send_errors,
                (unsigned)st_stats.u32_pacer_queue_len,
                /* ★ NACK 缓冲诊断（100% 未命中问题排查）*/
                (unsigned long long)st_stats.u64_nack_buf_stored,
                (unsigned long long)st_stats.u64_nack_buf_evicted,
                (unsigned long long)st_stats.u64_nack_buf_hit,
                (unsigned)st_stats.u32_nack_buf_slots,
                (unsigned long long)st_stats.u64_nack_buf_miss_never,
                (unsigned long long)st_stats.u64_nack_buf_miss_old,
                (unsigned long long)st_stats.u64_nack_buf_miss_new,
                (unsigned long long)st_stats.u64_nack_buf_miss_len,
                (unsigned)st_stats.u32_nack_buf_miss_slot_seq,
                (unsigned)st_stats.u32_last_sent_seq,
                (unsigned)st_stats.u32_last_nack_req_seq,
                (unsigned)st_stats.u32_nack_seq_gap_peak,
                (unsigned long long)st_stats.u64_fake_loss_dropped,
                /* ★★ 关卡 10：降噪（见上面 JSON 字段处的长注释）*/
                (unsigned long long)st_stats.u64_ns_frames,
                (unsigned long long)st_stats.u64_ns_bypass);

            (void)build_response((char *)pu8_resp, u32_resp_cap, &u32_used,
                                 200, "application/json", asz_st,
                                 (uint32_t)strlen(asz_st));
            *pu32_resp_len = u32_used;
            return 0;
        }

        /* ---- 静态文件（测试页面）---- */
        if (0 == serve_static(pst_http, asz_uri, (char *)pu8_resp, u32_resp_cap,
                              &u32_used))
        {
            *pu32_resp_len = u32_used;
            return 0;
        }

        (void)build_json_error((char *)pu8_resp, u32_resp_cap, &u32_used, 404,
                               "not found");
        *pu32_resp_len = u32_used;
        return 0;
    }

    /* ---- 其他方法 ---- */
    (void)build_json_error((char *)pu8_resp, u32_resp_cap, &u32_used, 405,
                           "method not allowed");
    *pu32_resp_len = u32_used;

    return 0;
}

/* ============================ accept 线程 ============================ */

static void *accept_thread(void *p_arg)
{
    webrtc_http_t *pst_http = (webrtc_http_t *)p_arg;
    char           asz_thread_name[16];

    (void)snprintf(asz_thread_name, sizeof(asz_thread_name), "wrtc_http");
    (void)pthread_setname_np(pthread_self(), asz_thread_name);

    http_log(pst_http, "信令服务已启动：http://0.0.0.0:%u",
             (unsigned)pst_http->u16_port);
    http_log(pst_http, "  POST /api/webrtc/offer    ← 浏览器提交 offer");
    http_log(pst_http, "  GET  /api/webrtc/status   ← 查询状态（排障）");
    if ('\0' != pst_http->asz_static_dir[0])
    {
        http_log(pst_http, "  GET  /                    ← 静态目录 %s",
                 pst_http->asz_static_dir);
    }

    while (0 != atomic_load(&pst_http->s32_running))
    {
        struct pollfd st_pfd;
        int32_t       s32_ret;

        st_pfd.fd      = pst_http->s32_listen_fd;
        st_pfd.events  = POLLIN;
        st_pfd.revents = 0;

        s32_ret = poll(&st_pfd, 1u, POLL_TIMEOUT_MS);
        if (s32_ret < 0)
        {
            if (EINTR == errno)
            {
                continue;
            }
            http_log(pst_http, "poll 出错：%s", strerror(errno));
            break;
        }
        if (0 == s32_ret)
        {
            continue;
        }

        {
            struct sockaddr_in st_cli;
            socklen_t          sz_cli = (socklen_t)sizeof(st_cli);
            int32_t            s32_cli_fd;
            uint32_t           u32_resp_len = 0u;
            ssize_t            ssize_recv;
            char               asz_ip[INET_ADDRSTRLEN];

            /* ================================================================
             * ★★★ 关卡 10：请求/响应缓冲改为【堆分配】
             *
             * ⚠️⚠️ 原来这里是两个**栈数组**：
             *
             *     uint8_t au8_req[WEBRTC_HTTP_MAX_REQUEST];         -- 64KB
             *     uint8_t au8_resp[WEBRTC_HTTP_MAX_BODY + 4096u];   -- 36KB
             *
             *     ⇒ 单次请求在栈上摊开 **100KB**
             *
             * ---- 为什么必须改 ----
             *
             * 真正的触发器不是"栈太大"，而是**响应缓冲上限与实际
             * 业务上限不一致**：
             *
             *   · `serve_static()` 的大小检查允许
             *     `WEBRTC_HTTP_STATIC_MAX_BYTES` = **131072** 字节
             *   · 但真正的输出缓冲只有 `au8_resp` = **36864** 字节
             *
             *   ⇒ 一个 37KB 的 index.html **通过了大小检查**，
             *     却**装不进输出缓冲** → `build_response()` 返回 -1
             *     → `serve_static` 返回 -1 → 上层发 **404**
             *
             * ★ 实测症状（就是本次踩的）：
             *     index.html 从 34913 长到 **37081** 字节
             *     （加了音频统计 UI）→ 浏览器
             *     `GET /` 报 `ERR_CONTENT_LENGTH_MISMATCH` + 404，
             *     而文件明明存在、大小也"在上限内"。
             *     ⚠️ 表面看像"文件没推上去"，真因是**两个上限脱钩**。
             *
             * ---- 修法 ----
             * 不再用固定大小的栈数组，而是**按需堆分配**，且尺寸
             * 明确对齐两个真实上限：
             *
             *   au8_req  ← WEBRTC_HTTP_MAX_REQUEST     (64KB，请求体上限)
             *   au8_resp ← STATIC_MAX_BYTES + 4KB      (静态文件 + HTTP 头)
             *
             * ★ 这样"改业务上限"只改常量，缓冲自动跟着走，
             *   不会再出现"检查放宽了、缓冲没跟上"的脱钩。
             *
             * ⚠️ 堆分配必须处理失败路径 —— 见下面所有 `goto cleanup`。
             *    绝不 `malloc` 之后直接假设成功（嵌入式内存紧张，
             *    这里一次要 135KB，失败是**真实可能**的）。
             * ================================================================ */
            uint8_t *pu8_req  = NULL;
            uint8_t *pu8_resp = NULL;

            s32_cli_fd = accept(pst_http->s32_listen_fd,
                               (struct sockaddr *)&st_cli, &sz_cli);
            if (s32_cli_fd < 0)
            {
                if ((EAGAIN == errno) || (EWOULDBLOCK == errno))
                {
                    continue;
                }
                http_log(pst_http, "accept 出错：%s", strerror(errno));
                continue;
            }

            (void)inet_ntop(AF_INET, &st_cli.sin_addr, asz_ip, sizeof(asz_ip));

            /* ★ 分配请求/响应缓冲 —— 失败就直接关连接，不影响服务 */
            pu8_req = (uint8_t *)malloc(WEBRTC_HTTP_MAX_REQUEST);
            if (NULL == pu8_req)
            {
                http_log(pst_http, "❌ 请求缓冲分配失败（%u 字节）",
                         (unsigned)WEBRTC_HTTP_MAX_REQUEST);
                (void)close(s32_cli_fd);
                continue;
            }

            /* ★ +4096：留给 HTTP 响应头（状态行 + 若干 header）*/
            pu8_resp = (uint8_t *)malloc(
                (size_t)WEBRTC_HTTP_STATIC_MAX_BYTES + 4096u);
            if (NULL == pu8_resp)
            {
                http_log(pst_http, "❌ 响应缓冲分配失败（%u 字节）",
                         (unsigned)WEBRTC_HTTP_STATIC_MAX_BYTES + 4096u);
                free(pu8_req);
                (void)close(s32_cli_fd);
                continue;
            }

            /* ================================================================
             * ★★★ 关卡 10：收请求 —— 修掉一个会【崩进程】的真 bug
             *
             * ⚠️⚠️ 原代码（坑就在这两行）：
             *
             *     ssize_recv = recv(s32_cli_fd, au8_req, sizeof(au8_req), 0);
             *     char *p_len = strcasestr((char *)au8_req, "Content-Length:");
             *
             * ⚠️ `au8_req` 是**未初始化的 64KB 栈数组**，
             *    `recv` 只填前 N 字节，**不会补 '\0'**。
             *    然后就拿它当 C 字符串去 `strcasestr` / `strstr` ——
             *    于是这两个函数会在 `au8_req[N]` **之后**继续扫描，
             *    直到碰巧遇到一个 0 字节。
             *
             * ★ 后果取决于那后面是什么（**未初始化的栈垃圾**）：
             *    · 可能"碰巧"找到一段看起来像 `Content-Length:` 的内容
             *      → `strtoul` 出一个巨大的值 → 下面的补收 `recv` 越界写
             *      → **栈破坏 → SIGSEGV → 进程死**
             *    · 也可能撞到栈保护页 → 直接段错误
             *
             * ---- 实测症状（这一条极难推断）----
             *   · `GET /` ✅ 正常（无 body，不走 Content-Length 分支）
             *   · `GET /api/webrtc/status` ✅ 正常
             *   · `POST /api/webrtc/offer` ❌ 浏览器报
             *     `net::ERR_CONNECTION_RESET`（服务端崩溃，无响应）
             *   · ★ 用 Python 发**小 offer**（900 字节）✅ **成功**
             *     → 因为一次 recv 就收全，尾部恰好落在未被踩的位置
             *   · ★ 浏览器发 **7560 字节** ❌ 崩
             *     → TCP 分片，第一个 recv 只拿到头部几百字节，
             *       后面的"垃圾区"里被解析出伪造的 Content-Length
             *
             *   ⚠️ "小请求成功、大请求崩" 这个模式极容易误判为
             *      "栈不够"或"缓冲太小"，而真因是**没做 NUL 结尾**。
             *
             * ---- 修法 ----
             *   ① `recv` 之后**显式补 '\0'**（留 1 字节空间）
             *   ② 循环收，直到"头部完整 + body 收满 Content-Length"
             *   ③ 每次解析前都保证有 NUL 结尾
             * ================================================================ */
            ssize_recv = recv(s32_cli_fd, pu8_req,
                              WEBRTC_HTTP_MAX_REQUEST - 1u, 0);
            if (ssize_recv > 0)
            {
                /* ① 立刻补 NUL —— 之后任何字符串操作都安全 */
                pu8_req[ssize_recv] = '\0';

                /* ② 看头部是否已完整（用 memmem 而不是 strstr ——
                 *    虽然已补 NUL，但用长度受限的查找更稳）。*/
                {
                    uint32_t u32_want = 0u;
                    int32_t  b_have_len = 0;
                    char    *p_len = strcasestr((char *)pu8_req,
                                                "Content-Length:");
                    char    *p_hdr_end = strstr((char *)pu8_req, "\r\n\r\n");

                    if (NULL != p_len)
                    {
                        u32_want   = (uint32_t)strtoul(p_len + 15, NULL, 10);
                        b_have_len = 1;
                    }

                    /* ③ 循环把剩余部分收完（头部没齐 / body 没齐都要继续）
                     *
                     * ⚠️ 必须有上限，否则恶意客户端发一个
                     *    Content-Length: 999999999 就能让我们无限等待。*/
                    {
                        int32_t s32_guard = 0;

                        while (s32_guard < 64)
                        {
                            uint32_t u32_have;

                            s32_guard++;

                            /* 头部还没收全 → 继续收 */
                            if (NULL == p_hdr_end)
                            {
                                if (ssize_recv >=
                                    (ssize_t)(WEBRTC_HTTP_MAX_REQUEST - 1u))
                                {
                                    break;  /* 缓冲满，放弃 */
                                }
                            }
                            else
                            {
                                u32_have = (uint32_t)ssize_recv -
                                           (uint32_t)(p_hdr_end + 4 -
                                                      (char *)pu8_req);

                                /* ★ body 已收满（或无 body）→ 完成 */
                                if ((0 == b_have_len) || (u32_have >= u32_want))
                                {
                                    break;
                                }

                                /* ⚠️ 声明的 body 超过缓冲能力 → 放弃
                                 *    （不能让它把我们拖死）*/
                                if (u32_want > (WEBRTC_HTTP_MAX_REQUEST - 8u))
                                {
                                    http_log(pst_http,
                                             "⚠️ Content-Length %u 超过缓冲 "
                                             "%u —— 拒绝",
                                             (unsigned)u32_want,
                                             (unsigned)WEBRTC_HTTP_MAX_REQUEST);
                                    break;
                                }
                            }

                            {
                                ssize_t ssize_more = recv(
                                    s32_cli_fd,
                                    pu8_req + ssize_recv,
                                    (size_t)WEBRTC_HTTP_MAX_REQUEST - 1u -
                                        (size_t)ssize_recv,
                                    0);

                                if (ssize_more <= 0)
                                {
                                    break;      /* EOF / 错误 / 无更多数据 */
                                }

                                ssize_recv += ssize_more;
                                pu8_req[ssize_recv] = '\0';   /* ★ 再补 NUL */

                                /* 重新定位（位置可能变了）*/
                                p_hdr_end = strstr((char *)pu8_req, "\r\n\r\n");
                            }
                        }
                    }
                }

                (void)webrtc_http_handle_request(
                    pst_http, pu8_req, (uint32_t)ssize_recv,
                    pu8_resp,
                    (uint32_t)WEBRTC_HTTP_STATIC_MAX_BYTES + 4096u,
                    &u32_resp_len);

                if (u32_resp_len > 0u)
                {
                    ssize_t ssize_sent = 0;
                    uint32_t u32_sent_total = 0u;

                    /* ★ 必须循环写完 —— HTTP 响应可能超过一次 send 的量
                     *   （answer 有 800 字节，加上头约 1.5 KB）
                     *   不循环的话 Python/浏览器会收到截断的响应。*/
                    while (u32_sent_total < u32_resp_len)
                    {
                        ssize_sent = send(s32_cli_fd,
                                          pu8_resp + u32_sent_total,
                                          u32_resp_len - u32_sent_total,
                                          MSG_NOSIGNAL);
                        if (ssize_sent <= 0)
                        {
                            if (EINTR == errno)
                            {
                                continue;
                            }
                            http_log(pst_http,
                                     "send 失败（%s:%u）：%s", asz_ip,
                                     (unsigned)ntohs(st_cli.sin_port),
                                     strerror(errno));
                            break;
                        }
                        u32_sent_total += (uint32_t)ssize_sent;
                    }
                }
            }
            else if (ssize_recv < 0)
            {
                if (EINTR != errno)
                {
                    http_log(pst_http, "recv 出错（%s）：%s", asz_ip,
                             strerror(errno));
                }
            }

            /* ★ 释放堆缓冲 —— 每个请求一次，务必在所有出口都走到 */
            free(pu8_resp);
            free(pu8_req);

            (void)close(s32_cli_fd);
        }
    }

    http_log(pst_http, "信令服务已停止（请求 %llu，offer 成功 %llu / 失败 %llu）",
             (unsigned long long)atomic_load(&pst_http->u64_requests),
             (unsigned long long)atomic_load(&pst_http->u64_offer_ok),
             (unsigned long long)atomic_load(&pst_http->u64_offer_failed));

    return NULL;
}

/* ============================ 生命周期 ============================ */

/**
 * @brief 公共初始化：分配结构 + 绑端口 + listen
 *
 * @param u16_port       监听端口
 * @param psz_static_dir 静态目录
 *
 * @return 成功: 句柄（pst_session / pst_server 由调用方填）; 失败: NULL
 *
 * @note ★ 抽出公共部分是因为现在有【两种模式】（单会话 / 多会话），
 *          它们的 socket 建立逻辑完全相同，只有"谁来处理 offer"不同。
 *          重复一遍容易改漏（比如只改了一处 bind 的 backlog）。
 */
static webrtc_http_t *http_alloc_and_listen(uint16_t u16_port,
                                            const char *psz_static_dir)
{
    webrtc_http_t      *pst_http;
    struct sockaddr_in  st_addr;
    int32_t             s32_on = 1;

    pst_http = (webrtc_http_t *)calloc(1, sizeof(*pst_http));
    if (NULL == pst_http)
    {
        return NULL;
    }

    pst_http->s32_listen_fd = -1;

    if (NULL != psz_static_dir)
    {
        (void)snprintf(pst_http->asz_static_dir,
                       sizeof(pst_http->asz_static_dir), "%s", psz_static_dir);
    }

    pst_http->s32_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (pst_http->s32_listen_fd < 0)
    {
        free(pst_http);
        return NULL;
    }

    (void)setsockopt(pst_http->s32_listen_fd, SOL_SOCKET, SO_REUSEADDR,
                     &s32_on, (socklen_t)sizeof(s32_on));

    memset(&st_addr, 0, sizeof(st_addr));
    st_addr.sin_family      = AF_INET;
    st_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    st_addr.sin_port        = htons(u16_port);

    if (0 != bind(pst_http->s32_listen_fd, (struct sockaddr *)&st_addr,
                  (socklen_t)sizeof(st_addr)))
    {
        http_log(pst_http, "bind :%u 失败：%s", (unsigned)u16_port,
                 strerror(errno));
        (void)close(pst_http->s32_listen_fd);
        free(pst_http);
        return NULL;
    }

    if (0 != listen(pst_http->s32_listen_fd, 8))
    {
        http_log(pst_http, "listen 失败：%s", strerror(errno));
        (void)close(pst_http->s32_listen_fd);
        free(pst_http);
        return NULL;
    }

    /* 查实际端口（传 0 时内核分配）*/
    {
        struct sockaddr_in st_actual;
        socklen_t          sz_len = (socklen_t)sizeof(st_actual);

        memset(&st_actual, 0, sizeof(st_actual));
        if (0 == getsockname(pst_http->s32_listen_fd,
                             (struct sockaddr *)&st_actual, &sz_len))
        {
            pst_http->u16_port = ntohs(st_actual.sin_port);
        }
        else
        {
            pst_http->u16_port = u16_port;
        }
    }

    return pst_http;
}

webrtc_http_t *webrtc_http_create(uint16_t u16_port,
                                  webrtc_session_t *pst_session,
                                  const char *psz_static_dir)
{
    webrtc_http_t *pst_http;

    if (NULL == pst_session)
    {
        return NULL;
    }

    pst_http = http_alloc_and_listen(u16_port, psz_static_dir);
    if (NULL == pst_http)
    {
        return NULL;
    }

    /* ★ 单会话模式：所有 offer 都交给这唯一的会话 */
    pst_http->pst_session = pst_session;

    return pst_http;
}

webrtc_http_t *webrtc_http_create_multi(uint16_t u16_port,
                                        webrtc_server_t *pst_server,
                                        const char *psz_static_dir)
{
    webrtc_http_t *pst_http;

    if (NULL == pst_server)
    {
        return NULL;
    }

    pst_http = http_alloc_and_listen(u16_port, psz_static_dir);
    if (NULL == pst_http)
    {
        return NULL;
    }

    /* ★★ 多会话模式：每个 offer 分配一个新会话（独立端口）
     *    → 多个浏览器可同时观看（这是关卡 8 的核心改动）*/
    pst_http->pst_server = pst_server;

    return pst_http;
}


void webrtc_http_destroy(webrtc_http_t *pst_http)
{
    if (NULL == pst_http)
    {
        return;
    }

    (void)webrtc_http_stop(pst_http);

    if (pst_http->s32_listen_fd >= 0)
    {
        (void)close(pst_http->s32_listen_fd);
        pst_http->s32_listen_fd = -1;
    }

    free(pst_http);
}

void webrtc_http_set_log(webrtc_http_t *pst_http, webrtc_http_log_fn fn_log,
                         void *p_log_user)
{
    if (NULL == pst_http)
    {
        return;
    }

    pst_http->fn_log     = fn_log;
    pst_http->p_log_user = p_log_user;
}

uint16_t webrtc_http_get_port(const webrtc_http_t *pst_http)
{
    return (NULL != pst_http) ? pst_http->u16_port : 0u;
}

int32_t webrtc_http_start(webrtc_http_t *pst_http)
{
    if (NULL == pst_http)
    {
        return WEBRTC_HTTP_ERR_PARAM;
    }

    if (0 != atomic_load(&pst_http->s32_running))
    {
        return 0;       /* 已启动 */
    }

    atomic_store(&pst_http->s32_should_stop, 0);
    atomic_store(&pst_http->s32_running, 1);

    if (0 != pthread_create(&pst_http->th_accept, NULL, accept_thread,
                            pst_http))
    {
        atomic_store(&pst_http->s32_running, 0);
        return WEBRTC_HTTP_ERR_THREAD;
    }

    return 0;
}

int32_t webrtc_http_stop(webrtc_http_t *pst_http)
{
    if (NULL == pst_http)
    {
        return WEBRTC_HTTP_ERR_PARAM;
    }

    if (0 == atomic_load(&pst_http->s32_running))
    {
        return 0;
    }

    atomic_store(&pst_http->s32_should_stop, 1);
    atomic_store(&pst_http->s32_running, 0);

    (void)pthread_join(pst_http->th_accept, NULL);

    return 0;
}
