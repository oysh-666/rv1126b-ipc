/**
 * @file    rtsp_protocol.c
 * @brief   RTSP 纯协议层：请求解析 / 响应构造 / SDP / base64
 * @author  oysh
 * @date    2026-09-18
 *
 * ★ 本文件的函数全部是【纯函数】：不碰 socket、不取任何锁、
 *   不读全局状态。输入什么就输出什么，因此可以脱离网络单独单测 ——
 *   这也正是把它从 rtsp_server.c 拆出来的理由：
 *   协议解析的 bug（比如那个 sscanf %*s 的坑）本该由单测拦住，
 *   而不是等客户端连不上时才发现。
 */

#define _GNU_SOURCE

#include "lib/net/rtsp/rtsp_internal.h"
#include "lib/log/cam_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ================================================================
 * base64（SDP 的 sprop-parameter-sets 需要）
 * ================================================================ */

int32_t rtsp_base64_encode(const uint8_t *pu8_input, uint32_t u32_input_size,
                           char *str_output, uint32_t u32_output_capacity)
{
    static const char s_au8_table[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint32_t u32_in = 0u;
    uint32_t u32_out = 0u;

    if ((NULL == pu8_input) || (NULL == str_output))
    {
        return -1;
    }

    while ((u32_in + 3u <= u32_input_size) &&
           (u32_out + 4u < u32_output_capacity))
    {
        uint32_t u32_value = ((uint32_t)pu8_input[u32_in] << 16) |
                             ((uint32_t)pu8_input[u32_in + 1u] << 8) |
                             (uint32_t)pu8_input[u32_in + 2u];

        str_output[u32_out++] = s_au8_table[(u32_value >> 18) & 0x3Fu];
        str_output[u32_out++] = s_au8_table[(u32_value >> 12) & 0x3Fu];
        str_output[u32_out++] = s_au8_table[(u32_value >> 6) & 0x3Fu];
        str_output[u32_out++] = s_au8_table[u32_value & 0x3Fu];
        u32_in += 3u;
    }

    if ((u32_input_size - u32_in) > 0u)
    {
        uint32_t u32_remain = u32_input_size - u32_in;
        uint32_t u32_value = (uint32_t)pu8_input[u32_in] << 16;

        if (u32_remain > 1u)
        {
            u32_value |= (uint32_t)pu8_input[u32_in + 1u] << 8;
        }

        if (u32_out + 4u < u32_output_capacity)
        {
            str_output[u32_out++] = s_au8_table[(u32_value >> 18) & 0x3Fu];
            str_output[u32_out++] = s_au8_table[(u32_value >> 12) & 0x3Fu];
            str_output[u32_out++] = (u32_remain > 1u)
                                  ? s_au8_table[(u32_value >> 6) & 0x3Fu] : '=';
            str_output[u32_out++] = '=';
        }
    }

    str_output[u32_out] = '\0';

    return (int32_t)u32_out;
}

/* ================================================================
 * 请求解析
 * ================================================================ */

/**
 * @brief   解析请求行（METHOD url RTSP/x.y）
 * @return  0: 成功; -1: 格式非法
 */
static int32_t parse_request_line(const char *str_line,
                                  rtsp_request_t *pst_out_request)
{
    char    str_method[RTSP_METHOD_NAME_BYTES] = { 0 };
    char    str_url[RTSP_MAX_PATH_BYTES] = { 0 };
    char    str_version[16] = { 0 };
    int32_t s32_matched;

    /* ★ 这里曾用 "%31s %127s %*s" 并判断返回值 == 3，是错的：
     *   sscanf 的返回值是【成功赋值的项数】，而 %*s 是抑制赋值
     *   （星号表示"解析但不存储"），不计入返回值 ——
     *   所以成功时只返回 2，导致每个请求都被判为 malformed、
     *   连接被关，客户端表现为反复重连（日志里端口号递增）。
     *   现改为解析三个变量并判断 >= 2，同时容忍版本号缺失。
     * ★ 宽度必须与缓冲区严格对应（%15s ↔ 16 字节），写大了就是栈溢出。 */
    s32_matched = sscanf(str_line, "%15s %127s %15s",
                         str_method, str_url, str_version);

    if (s32_matched < 2)
    {
        CAM_LOG("malformed request line (matched=%d): %s", s32_matched, str_line);
        return -1;
    }

    /* 记下原始方法名，供 unknown method 时定位 */
    (void)snprintf(pst_out_request->method_name,
                   sizeof(pst_out_request->method_name), "%s", str_method);

    if (0 == strcmp(str_method, "OPTIONS"))
    {
        pst_out_request->method = RTSP_METHOD_OPTIONS;
    }
    else if (0 == strcmp(str_method, "DESCRIBE"))
    {
        pst_out_request->method = RTSP_METHOD_DESCRIBE;
    }
    else if (0 == strcmp(str_method, "SETUP"))
    {
        pst_out_request->method = RTSP_METHOD_SETUP;
    }
    else if (0 == strcmp(str_method, "PLAY"))
    {
        pst_out_request->method = RTSP_METHOD_PLAY;
    }
    else if (0 == strcmp(str_method, "PAUSE"))
    {
        pst_out_request->method = RTSP_METHOD_PAUSE;
    }
    else if (0 == strcmp(str_method, "TEARDOWN"))
    {
        pst_out_request->method = RTSP_METHOD_TEARDOWN;
    }
    else if (0 == strcmp(str_method, "GET_PARAMETER"))
    {
        pst_out_request->method = RTSP_METHOD_GET_PARAMETER;
    }
    else if (0 == strcmp(str_method, "SET_PARAMETER"))
    {
        pst_out_request->method = RTSP_METHOD_SET_PARAMETER;
    }
    else
    {
        pst_out_request->method = RTSP_METHOD_UNKNOWN;
    }

    /* 只保留 URL 的路径部分：rtsp://ip:port/cam/main → /cam/main */
    {
        const char *pstr_path = strstr(str_url, "rtsp://");

        if (NULL != pstr_path)
        {
            pstr_path = strchr(pstr_path + 7, '/');
            if (NULL != pstr_path)
            {
                (void)snprintf(pst_out_request->url,
                               sizeof(pst_out_request->url), "%s", pstr_path);
            }
        }
        else
        {
            (void)snprintf(pst_out_request->url,
                           sizeof(pst_out_request->url), "%s", str_url);
        }
    }

    return 0;
}

/**
 * @brief   解析 Session 头（值可能带前导空格）
 */
static void parse_session_header(const char *str_line,
                                 rtsp_request_t *pst_out_request)
{
    const char *pstr_session;

    /* ★ 必须限定长度：str_line 是整行缓冲，session_id 只有 24 字节。
     *   直接 "%s" 会被编译器判为可能截断（-Wformat-truncation）。*/
    (void)snprintf(pst_out_request->session_id,
                   sizeof(pst_out_request->session_id), "%.*s",
                   (int32_t)(sizeof(pst_out_request->session_id) - 1u),
                   str_line + 8);

    /* 去掉可能的前导空格。
     * ★ 搬运长度是 strlen(...) + 1，即"含尾部 '\0'" ——
     *   若写成 strlen(...) 从下标 1 开始搬，会漏掉终止符；
     *   这里用指针跳过空格再整体搬，语义最直接。 */
    pstr_session = pst_out_request->session_id;

    while (' ' == *pstr_session)
    {
        pstr_session++;
    }

    if (pstr_session != pst_out_request->session_id)
    {
        (void)memmove(pst_out_request->session_id, pstr_session,
                      strlen(pstr_session) + 1u);
    }

    return;
}

/**
 * @brief   解析 Transport 头（只认 TCP 交织的 interleaved=N-M）
 * @note    若客户端只要 UDP，这里不会设 interleaved_has_channel，
 *          上层据此回 461，让客户端改用 TCP（VLC/ffmpeg 都会自动降级）。
 */
static void parse_transport_header(const char *str_line,
                                   rtsp_request_t *pst_out_request)
{
    const char *pstr_interleaved = strstr(str_line, "interleaved=");

    if (NULL != pstr_interleaved)
    {
        int32_t s32_rtp_channel = 0;
        int32_t s32_rtcp_channel = 0;

        if (2 == sscanf(pstr_interleaved + 12, "%d-%d",
                        &s32_rtp_channel, &s32_rtcp_channel))
        {
            pst_out_request->interleaved_rtp_channel  = s32_rtp_channel;
            pst_out_request->interleaved_has_channel  = 1;
        }
    }

    return;
}

int32_t rtsp_protocol_parse_request(const char *str_request,
                                    rtsp_request_t *pst_out_request)
{
    char        str_line[512];
    const char *pstr_cursor;
    int32_t     s32_line_index = 0;

    if ((NULL == str_request) || (NULL == pst_out_request))
    {
        return -1;
    }

    (void)memset(pst_out_request, 0, sizeof(*pst_out_request));

    /* ★ 默认值必须在 memset 之后设：
     *   range_* 用 -1 表示"未指定"，因为 0 是合法起点（npt=0-）。
     *   memset 会把它们清成 0，所以必须显式盖回去。*/
    pst_out_request->range_start_sec = -1.0;
    pst_out_request->range_end_sec   = -1.0;
    pst_out_request->interleaved_rtp_channel = -1;

    pstr_cursor = str_request;

    while ('\0' != *pstr_cursor)
    {
        const char *pstr_eol;
        size_t      st_line_bytes;

        pstr_eol = strstr(pstr_cursor, "\r\n");
        if (NULL == pstr_eol)
        {
            break;
        }

        st_line_bytes = (size_t)(pstr_eol - pstr_cursor);
        if (st_line_bytes >= sizeof(str_line))
        {
            st_line_bytes = sizeof(str_line) - 1u;
        }

        (void)memcpy(str_line, pstr_cursor, st_line_bytes);
        str_line[st_line_bytes] = '\0';

        if (0 == s32_line_index)
        {
            if (0 != parse_request_line(str_line, pst_out_request))
            {
                return -1;
            }
        }
        else if (0 == strncasecmp(str_line, "CSeq:", 5))
        {
            pst_out_request->cseq = atoi(str_line + 5);
        }
        else if (0 == strncasecmp(str_line, "Session:", 8))
        {
            parse_session_header(str_line, pst_out_request);
        }
        else if (0 == strncasecmp(str_line, "Transport:", 10))
        {
            parse_transport_header(str_line, pst_out_request);
        }
        else if (0 == strncasecmp(str_line, "Range:", 6))
        {
            /* 时间回放：Range: npt=start[-end]（RFC 2326 §12.29）
             *
             * ★★ 必须跳过冒号后的【前导空格】——踩过这个坑：
             *    HTTP 风格头的值前通常有空格（"Range: npt=30-"），
             *    直接把 str_line+6 交给解析器会因首字符是 ' '
             *    而认不出 "npt="，于是 has_range 恒为 0、
             *    npt 恒为 0 —— 症状是"拖进度条没反应，永远从头播"，
             *    而且解析器不报错（它按"不认识的单位"静默忽略）。
             *
             * ★ 解析失败（返回 0）按"没有 Range"处理 ——
             *   RFC 允许服务器忽略不支持的 Range 单位（如 clock=）。*/
            const char *str_value = str_line + 6;

            while ((' ' == *str_value) || ('\t' == *str_value))
            {
                str_value++;
            }

            if (0 >= rtsp_playback_parse_range(str_value, pst_out_request))
            {
                pst_out_request->has_range = 0;
            }
        }
        else
        {
            /* 其它头忽略 */
        }

        pstr_cursor = pstr_eol + 2;
        s32_line_index++;
    }

    return 0;
}

/* ================================================================
 * 参数集提取
 * ================================================================ */

int32_t rtsp_protocol_extract_parameter_set(const uint8_t *pu8_data,
                                            uint32_t u32_size,
                                            uint8_t *pu8_sps,
                                            uint32_t *pu32_sps_size,
                                            uint8_t *pu8_pps,
                                            uint32_t *pu32_pps_size)
{
    /* 委托给 rtp 模块里已验证的扫描器：那边处理了 3/4 字节起始码、
     * 以及"IDR 帧 = SPS+PPS+IDR 且 IDR 在中间"这类边界。
     * 这里只负责把结果搬进调用方的缓冲。 */
    uint8_t  au8_sps[RTSP_PARAMETER_SET_BYTES];
    uint8_t  au8_pps[RTSP_PARAMETER_SET_BYTES];
    uint32_t u32_sps_found = sizeof(au8_sps);
    uint32_t u32_pps_found = sizeof(au8_pps);

    if ((NULL == pu8_data) || (NULL == pu8_sps) || (NULL == pu8_pps) ||
        (NULL == pu32_sps_size) || (NULL == pu32_pps_size))
    {
        return -1;
    }

    /* ★ rtp_extract_sps_pps 的约定是【0 = 成功】（见其文档与单测）：
     *      0  → 找到了 SPS 和 PPS（已写入出参）
     *     -2  → 本帧不含参数集（正常：只有关键帧才带）
     *     -1  → 参数非法
     *   所以"非 0"才是没拿到，此时返回 0（本帧不含）。*/
    if (0 != rtp_extract_sps_pps(pu8_data, u32_size,
                                 au8_sps, &u32_sps_found,
                                 au8_pps, &u32_pps_found))
    {
        return 0;       /* 本帧不含参数集（-2）或参数非法（-1）*/
    }

    if ((u32_sps_found > *pu32_sps_size) || (u32_pps_found > *pu32_pps_size))
    {
        CAM_LOG("parameter set too large: sps=%u/%u pps=%u/%u",
                u32_sps_found, *pu32_sps_size, u32_pps_found, *pu32_pps_size);
        return -1;
    }

    (void)memcpy(pu8_sps, au8_sps, u32_sps_found);
    (void)memcpy(pu8_pps, au8_pps, u32_pps_found);
    *pu32_sps_size = u32_sps_found;
    *pu32_pps_size = u32_pps_found;

    return 1;
}

/* ================================================================
 * SDP 构造
 * ================================================================ */

int32_t rtsp_protocol_build_sdp(const rtsp_server_t *pst_server,
                                const rtsp_client_t *pst_client,
                                char *str_sdp, uint32_t u32_capacity)
{
    char           str_sps_base64[256];
    char           str_pps_base64[256];
    uint8_t        au8_sps[RTSP_PARAMETER_SET_BYTES];
    uint8_t        au8_pps[RTSP_PARAMETER_SET_BYTES];
    uint32_t       u32_sps_size = sizeof(au8_sps);
    uint32_t       u32_pps_size = sizeof(au8_pps);
    int32_t        s32_has_parameter_set = 0;

    if ((NULL == pst_server) || (NULL == pst_client) || (NULL == str_sdp))
    {
        return -1;
    }

    str_sps_base64[0] = '\0';
    str_pps_base64[0] = '\0';

    /* ---- 取参数集：SDP 必须带 sprop-parameter-sets，
     *      否则客户端无法初始化解码器（表现为连上但无画面）----
     *
     * ★ 缓存为空时【现场扫队列】：服务端是完全被动的，没有客户端时
     *   不碰队列，所以 DESCRIBE 之前可能从未扫过码流。
     *   而队列里始终保留着最近若干帧（约 1 秒），GOP 通常也是 1 秒，
     *   因此其中几乎必然含有关键帧（SPS/PPS 只随关键帧出现）。
     *
     * ★ 这里【不持锁】：本函数只从 handle_describe 被调用，而参数集
     *   的唯一写入者 rtsp_session_cache_parameter_set() 也只从
     *   rtsp_session_scan_queue_for_parameter_set() 进来、后者同样只从
     *   本函数进来 —— 读写都在 epoll 线程上，不存在并发。
     *   （原先的「加锁 → 解锁 → 扫队列 → 重新加锁」只是为了绕开
     *     锁序问题，而它绕的是一个根本不存在的并发场景。）*/
    if ((0u == pst_server->sps_size) || (0u == pst_server->pps_size))
    {
        (void)rtsp_session_scan_queue_for_parameter_set(
            (rtsp_server_t *)pst_server);
    }

    if ((0u != pst_server->sps_size) && (0u != pst_server->pps_size) &&
        (pst_server->sps_size <= u32_sps_size) &&
        (pst_server->pps_size <= u32_pps_size))
    {
        (void)memcpy(au8_sps, pst_server->sps_data, pst_server->sps_size);
        u32_sps_size = pst_server->sps_size;
        (void)memcpy(au8_pps, pst_server->pps_data, pst_server->pps_size);
        u32_pps_size = pst_server->pps_size;
        s32_has_parameter_set = 1;
    }

    if (0 == s32_has_parameter_set)
    {
        CAM_LOG("no parameter set found in queue - SDP will lack SPS/PPS;"
                " client may fail to decode"
                " (normal if no keyframe has arrived yet)");
    }
    else
    {
        (void)rtsp_base64_encode(au8_sps, u32_sps_size,
                                 str_sps_base64, sizeof(str_sps_base64));
        (void)rtsp_base64_encode(au8_pps, u32_pps_size,
                                 str_pps_base64, sizeof(str_pps_base64));
    }

    /* ★ a=control:trackN 必须显式给出：客户端（VLC）靠它拼 SETUP 的 URL。
     *   缺失时表现为"ffmpeg 能拉流但 VLC 播不了"。 */
    (void)snprintf(str_sdp, u32_capacity,
                   "v=0\r\n"
                   "o=- %u %u IN IP4 0.0.0.0\r\n"
                   "s=%s\r\n"
                   "t=0 0\r\n"
                   "m=video 0 RTP/AVP 96\r\n"
                   "a=rtpmap:96 %s/%u\r\n"
                   "a=fmtp:96 packetization-mode=1;sprop-parameter-sets=%s,%s\r\n"
                   "a=control:track%u\r\n",
                   (uint32_t)getpid(), (uint32_t)(uintptr_t)pst_client,
                   (0 != pst_server->is_h265) ? "H.265 stream" : "H.264 stream",
                   (0 != pst_server->is_h265) ? "H265" : "H264",
                   RTSP_RTP_CLOCK_HZ,
                   str_sps_base64, str_pps_base64, RTSP_TRACK_VIDEO);

    return 0;
}

/* ================================================================
 * 响应构造
 *
 * ★ 为什么要抽这一层（原实现的病根）：
 *   十几处调用点各自手写 snprintf 拼响应，于是
 *     ① 每条都要重复 CSeq/Session/结束空行，漏一个就是协议错；
 *     ② 每处都能自由选择"怎么发" —— 而有几处用了不持锁的
 *        rtsp_send_text()，与发送线程的 RTP 包交错（详见
 *        rtsp_internal.h 里统一响应层的说明）。
 *   把"信封格式"收敛成一个纯函数后，① 由函数保证，② 由
 *   rtsp_reply_send() 保证（它必然持锁）。
 * ================================================================ */

int32_t rtsp_reply_build(char *str_buf, size_t st_cap,
                         const char *str_session_id, int32_t s32_cseq,
                         int32_t s32_code, const char *str_reason,
                         const char *str_extra, const char *str_body)
{
    int32_t s32_used = 0;
    int32_t s32_n;

    if ((NULL == str_buf) || (0u == st_cap) || (NULL == str_reason))
    {
        return -1;
    }

    /* ---- ① 状态行 + CSeq ----
     * ★ CSeq 必须回显：客户端按它匹配"响应属于哪个请求"，
     *   缺了会让客户端一直等（实测 ffmpeg 报
     *   "CSeq 4 expected, 0 received" 就是这类症状）。*/
    s32_n = snprintf(str_buf, st_cap, "RTSP/1.0 %d %s\r\nCSeq: %d\r\n",
                     (int)s32_code, str_reason, (int)s32_cseq);
    if ((s32_n < 0) || ((size_t)s32_n >= st_cap))
    {
        return -1;
    }
    s32_used = s32_n;

    /* ---- ② 可选 Session（在附加头之前，协议约定）----
     * ★ 空串视为"没有会话"：SETUP 之前的 OPTIONS / DESCRIBE 还没有
     *   session_id，若照发就变成 `Session: ` 这种空值头 ——
     *   部分客户端（VLC）会把它当成"会话 ID 为空"并反复重试。*/
    if ((NULL != str_session_id) && ('\0' != str_session_id[0]))
    {
        s32_n = snprintf(&str_buf[s32_used], st_cap - (size_t)s32_used,
                         "Session: %s\r\n", str_session_id);
        if ((s32_n < 0) || ((size_t)s32_n >= (st_cap - (size_t)s32_used)))
        {
            return -1;
        }
        s32_used += s32_n;
    }

    /* ---- ③ 可选附加头（调用方保证每行以 \r\n 结尾）---- */
    if (NULL != str_extra)
    {
        s32_n = snprintf(&str_buf[s32_used], st_cap - (size_t)s32_used,
                         "%s", str_extra);
        if ((s32_n < 0) || ((size_t)s32_n >= (st_cap - (size_t)s32_used)))
        {
            return -1;
        }
        s32_used += s32_n;
    }

    /* ---- ④ 结束空行 ----
     * ★★ 它是"头区结束"的标记，位置【不能】放在正文之后：
     *    若把正文拼进 str_extra，就会出现
     *        Content-Length: 227\r\nv=0\r\n...
     *    正文被并进头区、空行落到整个响应末尾 ——
     *    客户端按 Content-Length 等正文会一直等到超时。
     *    所以正文必须作为独立参数（str_body）传进来。*/
    s32_n = snprintf(&str_buf[s32_used], st_cap - (size_t)s32_used, "\r\n");
    if ((s32_n < 0) || ((size_t)s32_n >= (st_cap - (size_t)s32_used)))
    {
        return -1;
    }
    s32_used += s32_n;

    /* ---- ⑤ 可选正文（紧跟在空行之后，不以 \r\n 结尾）---- */
    if (NULL != str_body)
    {
        s32_n = snprintf(&str_buf[s32_used], st_cap - (size_t)s32_used,
                         "%s", str_body);
        if ((s32_n < 0) || ((size_t)s32_n >= (st_cap - (size_t)s32_used)))
        {
            return -1;
        }
        s32_used += s32_n;
    }

    return s32_used;
}

/* ================================================================
 * 接收侧：帧边界解析
 * ================================================================ */

rtsp_frame_kind_e rtsp_frame_extract(const uint8_t *pu8_buf,
                                     uint32_t u32_available,
                                     uint32_t *pu32_frame_bytes,
                                     uint32_t *pu32_channel)
{
    if ((NULL == pu8_buf) || (NULL == pu32_frame_bytes) ||
        (NULL == pu32_channel))
    {
        return RTSP_FRAME_NONE;
    }

    *pu32_frame_bytes = 0u;
    *pu32_channel     = 0u;

    if (0u == u32_available)
    {
        return RTSP_FRAME_NONE;
    }

    /* ---- 情况一：TCP 交织帧（客户端反向发来的 RTCP Receiver Report）----
     *
     * ★★ 这是本模块最容易踩的坑：
     *      '$' <channel:1> <length_hi:1> <length_lo:1> <payload:length>
     *    它是纯二进制，结尾【没有】\r\n\r\n。若按文本请求去 strstr，
     *    会找不到边界而永久堆积在缓冲里；等后面真实的 RTSP 请求
     *    （VLC 的 GET_PARAMETER 心跳）到来时，strstr 会在缓冲末尾
     *    找到 \r\n\r\n，却把【开头的二进制垃圾】一并交给解析器，
     *    于是首行被当成请求行 → 方法名乱码 → 报 unsupported method；
     *    且消费长度算错 → 后续所有请求连环错位。
     *    现象：一批 unsupported method 挤在同一毫秒 + 客户端十几秒后放弃。
     *
     *    正确做法就是这里：按 length 字段整帧跳过。*/
    if (RTSP_INTERLEAVED_MAGIC == pu8_buf[0])
    {
        uint32_t u32_payload_bytes;

        if (u32_available < RTSP_INTERLEAVED_HEADER_BYTES)
        {
            return RTSP_FRAME_NONE;     /* 帧头还没收全，等下次 recv */
        }

        *pu32_channel     = (uint32_t)pu8_buf[1];
        u32_payload_bytes = ((uint32_t)pu8_buf[2] << 8) | (uint32_t)pu8_buf[3];

        /* ★ 空载荷帧（payload = 0）也必须当成"一帧"返回，
         *   让调用方能推进 4 字节 —— 否则游标不前进会死循环。
         *   （调用方会把它记为异常并打日志。）*/
        *pu32_frame_bytes = RTSP_INTERLEAVED_HEADER_BYTES + u32_payload_bytes;

        if (u32_available < *pu32_frame_bytes)
        {
            return RTSP_FRAME_NONE;     /* 载荷还没收全 */
        }

        return RTSP_FRAME_INTERLEAVED;
    }

    /* ---- 情况二：普通文本请求，以 \r\n\r\n 结尾 ----
     *
     * ★ 自己按长度扫描而【不用】 strstr：strstr 需要 NUL 终止符，
     *   一旦缓冲里混入二进制（理论上不该有，但防御性地不依赖它），
     *   或缓冲未及时补 NUL，就会越界或提前停止。*/
    {
        uint32_t u32_index;

        for (u32_index = 0u; (u32_index + 4u) <= u32_available; u32_index++)
        {
            if ((0x0D == pu8_buf[u32_index]) &&
                (0x0A == pu8_buf[u32_index + 1u]) &&
                (0x0D == pu8_buf[u32_index + 2u]) &&
                (0x0A == pu8_buf[u32_index + 3u]))
            {
                *pu32_frame_bytes = u32_index + 4u;
                return RTSP_FRAME_TEXT;
            }
        }

        return RTSP_FRAME_NONE;         /* 半包，等下次 recv */
    }
}
