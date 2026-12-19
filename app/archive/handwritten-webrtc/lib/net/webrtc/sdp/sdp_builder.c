/**
 * @file    sdp_builder.c
 * @brief   SDP 生成与解析实现 —— 关卡 5
 * @author  oysh
 * @date    2026-09-20
 *
 * 设计原则（都为了"少踩坑"）：
 *
 *   ① 【纯文本处理，零网络依赖】 —— 输入 char*，输出 char*。
 *      这样 90% 的逻辑可以在开发机脱机单测，不用起 socket、不用浏览器。
 *
 *   ② 【宽容解析，严格生成】
 *      解析：字段顺序无关、未知字段跳过、CRLF/LF 都收
 *      生成：格式必须精确（CRLF、字段顺序、必需字段一个不少）
 *
 *   ③ 【显式拒绝而非静默兜底】
 *      必需字段缺失（ufrag / fingerprint / H.264 PT）一律报错。
 *      静默用默认值会让问题延迟到"浏览器连不上"才暴露，那时更难查。
 */

#include "sdp_builder.h"

#include <stdarg.h>     /* ★ va_list / va_start —— append_line 用变参 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================ 内部工具 ============================ */

/**
 * @brief 取一行（自动处理 CRLF / LF）
 *
 * @param psz_cursor  当前读取位置（会被推进到下一行开头）
 * @param psz_line    输出缓冲
 * @param u32_cap     缓冲容量
 *
 * @return 1 = 取到一行；0 = 结束
 *
 * @note ★ 必须同时处理 \r\n 和 \n：
 *          Chrome 发 CRLF，但有些实现（包括我们自己的早期版本）发 LF。
 *          只认一种就会出现"最后一行多了 \r"或"整段解析不出来"。
 */
static int32_t next_line(const char **psz_cursor, char *psz_line,
                         uint32_t u32_cap)
{
    const char *p = *psz_cursor;
    uint32_t    u32_i = 0;

    if ((NULL == p) || ('\0' == *p))
    {
        return 0;
    }

    /* 读到 \n 或字符串结尾 */
    while (('\0' != *p) && ('\n' != *p))
    {
        if (u32_i + 1u < u32_cap)
        {
            psz_line[u32_i++] = *p;
        }
        p++;
    }

    /* 吸收 \n */
    if ('\n' == *p)
    {
        p++;
    }

    /* ★ 去掉行尾的 \r —— 这是 CRLF 的残留 */
    if ((u32_i > 0u) && ('\r' == psz_line[u32_i - 1u]))
    {
        u32_i--;
    }

    psz_line[u32_i] = '\0';
    *psz_cursor     = p;

    return 1;
}

/** 跳过前导空格 */
static const char *skip_ws(const char *p)
{
    while ((' ' == *p) || ('\t' == *p))
    {
        p++;
    }
    return p;
}

/**
 * @brief 安全字符串拷贝（保证 NUL 结尾，且不溢出）
 * @return 实际写入的字符数（不含 NUL）
 */
static uint32_t copy_str(char *psz_dst, uint32_t u32_cap, const char *psz_src)
{
    uint32_t u32_i = 0;

    if ((NULL == psz_dst) || (0u == u32_cap))
    {
        return 0u;
    }

    if (NULL == psz_src)
    {
        psz_dst[0] = '\0';
        return 0u;
    }

    while (('\0' != psz_src[u32_i]) && (u32_i + 1u < u32_cap))
    {
        psz_dst[u32_i] = psz_src[u32_i];
        u32_i++;
    }
    psz_dst[u32_i] = '\0';

    return u32_i;
}

/** 拷贝到指定长度或遇到 stop 字符为止（用于从一行里切出一个 token）*/
static uint32_t copy_until(char *psz_dst, uint32_t u32_cap,
                           const char *psz_src, const char *psz_stop_chars)
{
    uint32_t u32_i = 0;

    if ((NULL == psz_dst) || (0u == u32_cap) || (NULL == psz_src))
    {
        return 0u;
    }

    while (('\0' != psz_src[u32_i]) && (u32_i + 1u < u32_cap))
    {
        if (NULL != strchr(psz_stop_chars, psz_src[u32_i]))
        {
            break;
        }
        psz_dst[u32_i] = psz_src[u32_i];
        u32_i++;
    }
    psz_dst[u32_i] = '\0';

    return u32_i;
}

/* ============================ 解析：候选地址 ============================ */

/**
 * @brief 解析一行 a=candidate:
 *
 * 格式（RFC 5245 §15.1）：
 *   candidate:<foundation> <component> <transport> <priority>
 *             <ip> <port> typ <type> [raddr <ip>] [rport <port>] [其他...]
 */
static int32_t parse_candidate(const char *psz_value, sdp_candidate_t *pst_out)
{
    char        asz_buf[SDP_CANDIDATE_MAX * 2u];
    const char *p;
    char       *p_end;
    uint32_t    u32_i;

    if ((NULL == psz_value) || (NULL == pst_out))
    {
        return -1;
    }

    memset(pst_out, 0, sizeof(*pst_out));
    copy_str(asz_buf, sizeof(asz_buf), psz_value);
    p = asz_buf;

    /* ---- foundation ---- */
    p += copy_until(pst_out->asz_foundation,
                    sizeof(pst_out->asz_foundation), p, " ");
    p = skip_ws(p);

    /* ---- component-id ---- */
    pst_out->u32_component_id = (uint32_t)strtoul(p, &p_end, 10);
    p = skip_ws(p_end);

    /* ---- transport ---- */
    p += copy_until(pst_out->asz_transport, sizeof(pst_out->asz_transport),
                    p, " ");
    p = skip_ws(p);

    /* ---- priority ---- */
    pst_out->u32_priority = (uint32_t)strtoul(p, &p_end, 10);
    p = skip_ws(p_end);

    /* ---- ip ---- */
    p += copy_until(pst_out->asz_ip, sizeof(pst_out->asz_ip), p, " ");
    p = skip_ws(p);

    /* ---- port ---- */
    pst_out->u16_port = (uint16_t)strtoul(p, &p_end, 10);
    p = skip_ws(p_end);

    /* ---- "typ" ---- */
    if (0 != strncmp(p, "typ", 3u))
    {
        return -1;
    }
    p = skip_ws(p + 3);

    /* ---- type ---- */
    p += copy_until(pst_out->asz_type, sizeof(pst_out->asz_type), p, " ");
    p = skip_ws(p);

    /* ---- 可选：raddr / rport ---- */
    while ('\0' != *p)
    {
        if (0 == strncmp(p, "raddr", 5u))
        {
            p = skip_ws(p + 5);
            p += copy_until(pst_out->asz_raddr, sizeof(pst_out->asz_raddr), p,
                            " ");
            p = skip_ws(p);
        }
        else if (0 == strncmp(p, "rport", 5u))
        {
            p = skip_ws(p + 5);
            pst_out->u16_rport = (uint16_t)strtoul(p, &p_end, 10);
            p = skip_ws(p_end);
        }
        else
        {
            /* 其他键值对（generation / network-id / tcptype / ...）跳过 */
            u32_i = copy_until(NULL, 0u, p, " ");   /* 计算长度（用 dummy）*/
            if (0u == u32_i)
            {
                break;
            }
            /* 直接推进到下一个空格 */
            while (('\0' != *p) && (' ' != *p))
            {
                p++;
            }
            p = skip_ws(p);
        }
    }

    /* ---- 基本校验 ---- */
    if (('\0' == pst_out->asz_ip[0]) || (0u == pst_out->u16_port))
    {
        return -1;
    }

    return 0;
}

/* ============================ 解析：fmtp 参数 ============================ */

/**
 * @brief 从 a=fmtp 的值里取某个参数
 *
 * 格式：`<PT> key1=val1;key2=val2;...`
 *  例：108 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f
 *
 * @return 1 = 找到；0 = 没有
 */
static int32_t fmtp_get(const char *psz_fmtp, const char *psz_key, char *psz_out,
                        uint32_t u32_cap)
{
    const char *p;
    uint32_t    u32_key_len;

    if ((NULL == psz_fmtp) || (NULL == psz_key) || (NULL == psz_out))
    {
        return 0;
    }

    u32_key_len = (uint32_t)strlen(psz_key);
    p           = psz_fmtp;

    while ('\0' != *p)
    {
        /* 跳过空白和分号 */
        while ((' ' == *p) || (';' == *p))
        {
            p++;
        }

        if (0 == strncmp(p, psz_key, u32_key_len))
        {
            const char *q = p + u32_key_len;
            if ('=' == *q)
            {
                q++;
                (void)copy_until(psz_out, u32_cap, q, ";");
                return 1;
            }
        }

        /* 推进到下一个分号 */
        while (('\0' != *p) && (';' != *p))
        {
            p++;
        }
    }

    return 0;
}

/* ============================ 解析：rtpmap ============================ */

/**
 * @brief 从 a=rtpmap 的值里取编码名与时钟频率
 *
 * 格式：`<PT> <encoding>/<clock>[/<params>]`
 *  例：108 H264/90000
 *
 * @return 1 = 解析成功；0 = 格式不对
 */
static int32_t parse_rtpmap(const char *psz_value, uint8_t *pu8_pt,
                            char *psz_encoding, uint32_t u32_enc_cap,
                            uint32_t *pu32_clock)
{
    const char *p;
    char       *p_end;

    if ((NULL == psz_value) || (NULL == pu8_pt))
    {
        return 0;
    }

    *pu8_pt = (uint8_t)strtoul(psz_value, &p_end, 10);
    p       = skip_ws(p_end);

    /* 编码名 */
    p += copy_until(psz_encoding, u32_enc_cap, p, "/");

    if ('/' != *p)
    {
        return 0;
    }
    p++;

    /* 时钟频率 */
    if (NULL != pu32_clock)
    {
        *pu32_clock = (uint32_t)strtoul(p, &p_end, 10);
    }

    return 1;
}

/* ============================ 解析：offer 主流程 ============================ */

int32_t sdp_parse_offer(const char *psz_sdp, sdp_offer_t *pst_out)
{
    const char *psz_cursor;
    char        asz_line[SDP_LINE_MAX];
    char        asz_value[SDP_LINE_MAX];

    /* ================================================================
     * ★★★ 关卡 10：当前所处的 m= 段类型
     *
     * ⚠️⚠️ 这是一个**必需的**状态，不能用单个 bool 替代 ——
     *   原因见 sdp_builder.h 里 sdp_offer_t 音频字段的长注释。
     *
     *   简言之：Chrome 的 offer 里 **audio 段在 video 段之前**，
     *   而 `a=rtpmap` / `a=ssrc` / `a=fmtp` 这些属性行在各段里
     *   长得**一模一样**（都是 `a=ssrc:<n> ...`）——
     *   不跟踪段归属就会让 audio 的值覆盖 video 的：
     *     · 视频 PT 变成 111（Opus 的）→ 浏览器按未知编码丢弃
     *     · 视频 SSRC 变成浏览器的音频 SSRC → 接收 SRTP 建错
     *   → 画面完全没有，而 ICE/DTLS 全绿（极难定位）
     *
     * ★ 枚举而不是 bool 的理由：将来可能还要处理
     *   `m=application`（DataChannel），那时再加一项即可，
     *   不必再改一轮所有属性的判断。
     *
     * ⚠️ 对只有 video 段的 offer（关塔 9 及之前的所有测试样本），
     *    `en_sec` 的取值在整份 offer 里恒为 SEC_NONE 或 SEC_VIDEO ——
     *    与原逻辑（只有一个 `b_in_video` 且实际未被使用）等价。
     *    **零回归**。
     * ================================================================ */
    typedef enum
    {
        SEC_NONE = 0,   /**< 还没遇到 m= 行（会话级属性）*/
        SEC_AUDIO,      /**< 当前在 m=audio 段 */
        SEC_VIDEO       /**< 当前在 m=video 段 */
    } sdp_section_t;

    sdp_section_t en_sec = SEC_NONE;

    uint32_t    u32_total  = 0;
    char        asz_fid_ssrc[2][16];
    /* ★ FID 也要分段记 —— audio 段不会有 FID，但为将来留位更安全 */
    char        asz_fid_ssrc_audio[2][16];
    uint32_t    u32_fid_count = 0;

    if ((NULL == psz_sdp) || (NULL == pst_out))
    {
        return SDP_ERR_PARAM;
    }

    memset(pst_out, 0, sizeof(*pst_out));
    memset(asz_fid_ssrc, 0, sizeof(asz_fid_ssrc));
    memset(asz_fid_ssrc_audio, 0, sizeof(asz_fid_ssrc_audio));

    /* DoS 防护：超长直接拒 */
    u32_total = (uint32_t)strlen(psz_sdp);
    if (u32_total > SDP_OFFER_MAX_BYTES)
    {
        return SDP_ERR_TOO_BIG;
    }

    psz_cursor = psz_sdp;

    while (next_line(&psz_cursor, asz_line, sizeof(asz_line)))
    {
        /* 空行跳过 */
        if ('\0' == asz_line[0])
        {
            continue;
        }

        /* ---- m= 行：媒体段开始 ---- */
        if (('m' == asz_line[0]) && ('=' == asz_line[1]))
        {
            /* ★★ 关卡 10：更新「当前段类型」——
             *   这是让后面所有媒体级属性知道该往哪写的关键。
             *   一个 offer 可能有多个 m= 段（audio + video + application），
             *   遇到新 m= 就切换状态（见函数开头的长注释）。*/
            if (0 == strncmp(asz_line + 2, "video ", 6u))
            {
                en_sec = SEC_VIDEO;
            }
            else if (0 == strncmp(asz_line + 2, "audio ", 6u))
            {
                en_sec = SEC_AUDIO;
            }
            else
            {
                /* application / text / message ... —— 我们都不处理，
                 * ★ 但必须把状态清成 SEC_NONE：
                 *   否则 application 段里的 a=ssrc 会被误当成 video 的。*/
                en_sec = SEC_NONE;
            }

            if (SEC_VIDEO == en_sec)
            {
                pst_out->b_has_video = 1;

                /* 格式：m=video <port> <proto> <fmt> [<fmt>...] */
                {
                    const char *p = skip_ws(asz_line + 8);  /* "m=video " */
                    char       *p_end;

                    (void)strtoul(p, &p_end, 10);           /* port，忽略 */
                    p = skip_ws(p_end);

                    /* proto */
                    p += copy_until(pst_out->asz_media_proto,
                                    sizeof(pst_out->asz_media_proto), p, " ");
                    p = skip_ws(p);

                    /* ★ 第一个 payload type 先记下 —— 之后若解析到 H.264 的
                     *   rtpmap 会覆盖它。这样保证：优先用 H.264 那个 PT，
                     *   而不是盲取 m= 行的第一个（可能不是 H.264）。 */
                    if ('\0' != *p)
                    {
                        pst_out->u8_payload_type = (uint8_t)strtoul(p, NULL, 10);
                    }
                }
            }
            else if (SEC_AUDIO == en_sec)
            {
                pst_out->b_has_audio = 1;

                /* 格式：m=audio <port> <proto> <fmt> [<fmt>...]
                 *
                 * ⚠️ 与 video 段的处理完全对称 —— 先记下第一个 PT，
                 *    之后若解析到 Opus 的 rtpmap 会覆盖它。
                 *    理由同 video：不能盲取第一个（可能是 63=RED /
                 *    9=G722 / 0=PCMU 等我们不支持的东西）。*/
                {
                    const char *p = skip_ws(asz_line + 8);  /* "m=audio " */
                    char       *p_end;

                    (void)strtoul(p, &p_end, 10);           /* port，忽略 */
                    p = skip_ws(p_end);

                    /* proto —— ★ 音频段单独存：
                     *   注意 offer 里是 "UDP/TLS/RTP/SAVPF"，
                     *   我们用与 video 同一个 proto 字符串校验即可，
                     *   不必单独存一份（answer 两段都用同一个 proto）。*/
                    p = skip_ws(p + copy_until(asz_value,
                                               sizeof(asz_value), p, " "));

                    if ('\0' != *p)
                    {
                        pst_out->u8_audio_payload_type =
                            (uint8_t)strtoul(p, NULL, 10);
                    }
                }
            }
            continue;
        }

        /* 非 "x=" 行跳过 */
        if (('=' != asz_line[1]) || ('\0' == asz_line[0]))
        {
            continue;
        }

        /* =============== 属性行 =============== */
        if (0 != strncmp(asz_line, "a=", 2u))
        {
            continue;
        }

        copy_str(asz_value, sizeof(asz_value), asz_line + 2);

        /* ---------- 会话级属性（不区分是否在 video 段）---------- */

        if (0 == strncmp(asz_value, "ice-ufrag:", 10u))
        {
            copy_str(pst_out->asz_ice_ufrag, sizeof(pst_out->asz_ice_ufrag),
                     skip_ws(asz_value + 10));
            continue;
        }

        if (0 == strncmp(asz_value, "ice-pwd:", 8u))
        {
            copy_str(pst_out->asz_ice_pwd, sizeof(pst_out->asz_ice_pwd),
                     skip_ws(asz_value + 8));
            continue;
        }

        /* a=fingerprint:sha-256 AB:CD:... */
        if (0 == strncmp(asz_value, "fingerprint:", 12u))
        {
            const char *p = skip_ws(asz_value + 12);

            p += copy_until(pst_out->asz_fingerprint_alg,
                            sizeof(pst_out->asz_fingerprint_alg), p, " ");
            p = skip_ws(p);
            copy_str(pst_out->asz_fingerprint,
                     sizeof(pst_out->asz_fingerprint), p);
            continue;
        }

        /* ---------- 媒体级属性 ---------- */

        if (0 == strncmp(asz_value, "setup:", 6u))
        {
            copy_str(pst_out->asz_setup, sizeof(pst_out->asz_setup),
                     skip_ws(asz_value + 6));
            continue;
        }

        if (0 == strncmp(asz_value, "rtcp-mux", 8u))
        {
            pst_out->b_rtcp_mux = 1;
            continue;
        }

        /* ================================================================
         * ★★★ 关卡 10：`a=mid:<token>` —— BUNDLE 组里的段标识
         *
         * ⚠️ 为什么必须解析（以前 answer 里硬编码 mid:0 就行）：
         *
         *   关卡 9 只有 video 段 → `a=group:BUNDLE 0` + `a=mid:0` 天经地义。
         *   关卡 10 有了 audio + video 两段 → BUNDLE 里有两项：
         *
         *       a=group:BUNDLE 0 1        ← 顺序与 m= 行的出现顺序一致
         *       m=audio ...  a=mid:0
         *       m=video ...  a=mid:1
         *
         *   ★ answer 里的 `a=mid` **必须与 offer 里对应段的 mid 一致** ——
         *     否则 Chrome 报 `BUNDLE group has no matching mid`
         *     或不给该段分配传输（表现为"音频段协商成功但收不到包"）。
         *
         * ⚠️ 特别要注意：**audio 段的 mid 可能不是 "0"**。
         *   虽然 Chrome 默认按顺序编号（audio=0, video=1），
         *   但浏览器（或将来加了 DataChannel）可能给任意值。
         *   → 必须从 offer 里读，不能假设。
         * ================================================================ */
        if (0 == strncmp(asz_value, "mid:", 4u))
        {
            const char *p = skip_ws(asz_value + 4);

            if (SEC_AUDIO == en_sec)
            {
                copy_str(pst_out->asz_audio_mid,
                         sizeof(pst_out->asz_audio_mid), p);
            }
            else if (SEC_VIDEO == en_sec)
            {
                copy_str(pst_out->asz_video_mid,
                         sizeof(pst_out->asz_video_mid), p);
            }
            /* SEC_NONE：mid 只应出现在媒体段内，段外忽略 */
            continue;
        }

        /* ================================================================
         * ★★ 关卡 9：`a=extmap:<id> <uri>` —— RTP 头扩展协商
         *
         * 格式（RFC 8285 §5）：
         *   `a=extmap:5 http://www.ietf.org/id/draft-holmer-rmcat-...-01`
         *               ^id  ^uri
         *
         * ⚠️ 要注意两种变体：
         *   ① `a=extmap:<id>/<direction> <uri>`
         *      —— 带方向（sendonly/recvonly/sendrecv/inactive）
         *      ⚠️ ID 后面跟 `/` 时不能当数字解析，否则 strtoul
         *        会把 `/` 当终止符（恰好能工作）但 `id/recvonly` 的
         *        "recvonly" 会被当成 URI 的一部分 —— 必须显式跳过。
         *   ② `a=extmap-allow-mixed`（无参数，不是 extmap）
         *      ⚠️ 它也能被 `strncmp("extmap")` 匹配到！
         *        所以判断必须是 `strncmp(..., "extmap:", 7)` ——
         *        带冒号，才能把 `extmap-allow-mixed` 排除掉。
         *
         * ★ 我们只关心 transport-cc 那一条，其它扩展（mid / abs-send-time /
         *   toffset / video-orientation ...）一律忽略 —— 我们不支持，
         *   也不需要在 answer 里回显（除非要做 BWE 以外的功能）。
         * ================================================================ */
        if (0 == strncmp(asz_value, "extmap:", 7u))
        {
            const char *p = asz_value + 7;
            uint32_t    u32_id;

            /* ---- 解析 ID（十进制）---- */
            u32_id = (uint32_t)strtoul(p, (char **)&p, 10);

            /* ---- 跳过可选的 `/<direction>` ---- */
            if ('/' == *p)
            {
                p++;
                while (('\0' != *p) && (' ' != *p) && ('\t' != *p))
                {
                    p++;    /* 把 sendonly / recvonly / sendrecv / inactive 读掉 */
                }
            }

            p = skip_ws(p);

            /* ★★ ID 合法范围：1~14。
             *   · 0    = 非法（0 表示"没有扩展"）
             *   · 15   = 保留给多字节扩展（RFC 8285 §4.2），不能用
             *   · >15  = 非法
             *   ⚠️ 解析出错（比如 URI 缺失）时 u32_id 会是 0，被这里挡掉。*/
            if ((u32_id >= 1u) && (u32_id <= 14u) && ('\0' != *p))
            {
                /* ---- 判断是不是 transport-cc ----
                 * ★★ 两种 URI 拼法都要认（见 sdp_builder.c 生成处的说明）：
                 *
                 *   ① `.../id/draft-holmer-rmcat-transport-wide-cc-extensions-01`
                 *      （带 `id/`）—— Chrome 历史上用过
                 *   ② `.../draft-holmer-rmcat-transport-wide-cc-extensions-01`
                 *      （不带 `id/`）—— 现在的 Chrome/Firefox/pion 用
                 *
                 *   ★ 判据取共性：**同时包含 "transport-wide-cc" 和扩展名**。
                 *     用 strstr 找关键片段，而不是精确比较整串 ——
                 *     因为前缀有 `www.ietf.org/id/` / `tools.ietf.org/id/`
                 *     / 完全无前缀 等多种变体。
                 *
                 *   ⚠️ 但也不能只找 "transport-cc" —— 那会与
                 *      `http://www.webrtc.org/experiments/rtp-hdrext/transport-cc`
                 *      （旧的实验性 URI，语义不同：那是 goog-remb 时代的东西）
                 *      混淆。所以用更长的 "transport-wide-cc" 当判据。*/
                if (NULL != strstr(p, "transport-wide-cc"))
                {
                    /* ★★ 关卡 10：按段归属写入。
                     *
                     * ⚠️ 为什么两段都要记：BUNDLE 组内 extmap 通常一致，
                     *    但**规范不保证**。若不一致而我们只记一份，
                     *    就会用错 ID → 浏览器读不到 twcc 序号
                     *    → 拥塞控制静默失效（音频照常能听）。
                     *
                     * ★ 取值策略：优先用【视频段】的（因为 GCC 驱动的是视频码率），
                     *    音频发送时若自己有就用自己声明的。
                     *    详见 webrtc_session.c 的取值处。*/
                    if (SEC_AUDIO == en_sec)
                    {
                        pst_out->u8_audio_twcc_ext_id = (uint8_t)u32_id;
                    }
                    else if (SEC_VIDEO == en_sec)
                    {
                        pst_out->u8_twcc_ext_id = (uint8_t)u32_id;
                    }
                    else
                    {
                        /* 会话级 extmap（在第一个 m= 之前）—— 两段共用 */
                        if (0u == pst_out->u8_twcc_ext_id)
                        {
                            pst_out->u8_twcc_ext_id = (uint8_t)u32_id;
                        }
                        if (0u == pst_out->u8_audio_twcc_ext_id)
                        {
                            pst_out->u8_audio_twcc_ext_id = (uint8_t)u32_id;
                        }
                    }

                    copy_str(pst_out->asz_twcc_uri,
                             sizeof(pst_out->asz_twcc_uri), p);
                }
            }

            continue;
        }

        /* ================================================================
         * ★★ 关卡 9：`a=rtcp-fb:<pt> transport-cc`
         *
         * ⚠️ 这只是"声明能力"，与 extmap 是**两个独立条件**。
         *   浏览器两个都看：extmap 决定"怎么写标记"，
         *   rtcp-fb 决定"要不要发这种反馈"。
         *
         * ★ 格式判断要小心：`a=rtcp-fb:108 transport-cc`
         *   → 前半是 pt，后半是类型。我们只需知道"有没有 transport-cc"。
         *   ⚠️ 不要用 `strncmp(asz_value, "rtcp-fb:", 8)` 之后直接 strstr
         *      整个串 —— 因为同一行不会有别的类型，但为了健壮
         *      还是按"pt + 类型"分开看。
         * ================================================================ */
        if (0 == strncmp(asz_value, "rtcp-fb:", 8u))
        {
            const char *p = asz_value + 8;

            /* 跳过 PT */
            while (('\0' != *p) && (' ' != *p) && ('\t' != *p))
            {
                p++;
            }
            p = skip_ws(p);

            /* ★ 判据：以 "transport-cc" 开头。
             *   ⚠️ 用 strncmp 而不是 strstr —— 防止
             *      `goog-remb` 之类的其它类型里恰好含 "transport-cc"
             *      （虽然实际不会，但显式更安全）。*/
            if (0 == strncmp(p, "transport-cc", 12u))
            {
                /* ★★ 关卡 10：两段各自声明都会命中 ——
                 *   video 段声明它才是拥塞控制的前提（见 session 的使用处）。
                 *   这里不区分段也没关系（它只是个 bool），
                 *   但为了排障清晰，只认 video 段的（或会话级）。*/
                if (SEC_AUDIO != en_sec)
                {
                    pst_out->b_rtcp_fb_twcc = 1;
                }
            }

            continue;
        }

        /* a=rtpmap:<PT> <enc>/<clock> */
        if (0 == strncmp(asz_value, "rtpmap:", 7u))
        {
            uint8_t  u8_pt       = 0;
            char     asz_enc[32] = {0};
            uint32_t u32_clock   = 0;

            if (parse_rtpmap(asz_value + 7, &u8_pt, asz_enc, sizeof(asz_enc),
                             &u32_clock))
            {
                /* ★ 只认 H.264。注意大小写：Chrome 用 "H264"，
                 *   有些实现用 "h264" —— 两边都接受。 */
                if ((0 == strcmp(asz_enc, "H264")) ||
                    (0 == strcmp(asz_enc, "h264")))
                {
                    /* ⚠️ 必须在 video 段 —— 否则 audio 段里
                     *   恰好出现 H264 时（不会，但防御）会污染视频 PT */
                    if (SEC_AUDIO != en_sec)
                    {
                        pst_out->u8_payload_type = u8_pt;
                        pst_out->u32_clock_rate  = u32_clock;
                        copy_str(pst_out->asz_encoding,
                                 sizeof(pst_out->asz_encoding), "H264");
                    }
                }
                else if ((0 == strcmp(asz_enc, "opus")) ||
                         (0 == strcmp(asz_enc, "OPUS")))
                {
                    /* ================================================
                     * ★★ 关卡 10：Opus（音频）
                     *
                     * ⚠️ 只在 audio 段内生效 —— 这就是本次加
                     *    段归属检查的核心目的。
                     *
                     * ★ 校验时钟率：RFC 7587 规定 Opus 的 RTP 时钟
                     *    **恒为 48000**。若浏览器给了别的值，说明
                     *    它不遵守规范（理论上不该发生）——
                     *    我们的 RTP 层写死了 48000，会与它不匹配。
                     *    → 记下来并在 session 里报警，但**仍然接受**
                     *      （硬拒会导致整个连接失败，代价太大）。
                     * ================================================ */
                    if (SEC_AUDIO == en_sec)
                    {
                        pst_out->u8_audio_payload_type = u8_pt;
                        pst_out->u32_audio_clock_rate = u32_clock;
                        copy_str(pst_out->asz_audio_encoding,
                                 sizeof(pst_out->asz_audio_encoding), "opus");
                    }
                }
                else if (0 == strcmp(asz_enc, "rtx"))
                {
                    /* ★ rtx 的【payload type】—— 不是 SSRC！
                     *   第一版不做 RTX，这里只是记下以备参考。
                     *   （曾把它错存到 u32_ssrc_rtx 里，导致
                     *      RTX SSRC 字段被污染成一个 PT 值。）
                     *
                     * ⚠️ target-bitrate 音频段也有 rtx（Chrome offer 里
                     *    audio 通常无 rtx，但有些版本有）——
                     *    只在 video 段记，避免覆盖。*/
                    if (SEC_AUDIO != en_sec)
                    {
                        pst_out->u8_payload_type_rtx = u8_pt;
                    }
                }
            }
            continue;
        }

        /* a=fmtp:<PT> <params> —— 只取 H.264 那一条 */
        if (0 == strncmp(asz_value, "fmtp:", 5u))
        {
            const char *p     = skip_ws(asz_value + 5);
            char       *p_end = NULL;
            uint32_t    u32_pt;

            u32_pt = (uint32_t)strtoul(p, &p_end, 10);
            p      = skip_ws(p_end);

            /* ★ 只处理【属于 H.264 PT】的 fmtp 行。
             *   offer 里 rtx/red/ulpfec 也有 fmtp（如 apt=108），
             *   不过滤会把它们的参数混进来。
             *
             * ★★ 关卡 10：再加一道段归属检查 ——
             *   audio 段的 fmtp（如 `a=fmtp:111 minptime=10;useinbandfec=1`）
             *   与视频的**长得一样**，不检查就会被误解析。
             *   虽然 PT 不同已经能过滤掉大部分，但双重保险更安全。*/
            if ((SEC_VIDEO == en_sec) &&
                (0 != pst_out->asz_encoding[0]) &&
                (u32_pt == (uint32_t)pst_out->u8_payload_type))
            {
                char asz_tmp[SDP_FMTP_VALUE_MAX];

                if (fmtp_get(p, "level-asymmetry-allowed", asz_tmp,
                             sizeof(asz_tmp)))
                {
                    pst_out->b_level_asymmetry_allowed =
                        (0 != (int32_t)strtoul(asz_tmp, NULL, 10)) ? 1 : 0;
                }

                if (fmtp_get(p, "packetization-mode", asz_tmp,
                             sizeof(asz_tmp)))
                {
                    pst_out->u32_packetization_mode =
                        (uint32_t)strtoul(asz_tmp, NULL, 10);
                }

                if (fmtp_get(p, "profile-level-id", asz_tmp, sizeof(asz_tmp)))
                {
                    copy_str(pst_out->asz_profile_level_id,
                             sizeof(pst_out->asz_profile_level_id), asz_tmp);
                }
            }
            continue;
        }

        /* a=ssrc-group:FID <ssrc1> <ssrc2> —— ★ 主/RTX 的分组
         *
         * ★ 必须把【两个】token 都读出来：第一个是媒体 SSRC，
         *   第二个是 RTX SSRC。（曾经只读了一个 → RTX SSRC 永远取不到，
         *   结果被误当成 rtx 的 payload type，这是两个完全不同的概念。）*/
        if (0 == strncmp(asz_value, "ssrc-group:FID", 14u))
        {
            const char *p = skip_ws(asz_value + 14);
            /* ★ 用哪个数组取决于当前段。
             * ⚠️ audio 段实际不会有 FID（浏览器不为音频做 RTX），
             *    但**防御性**地分开存 —— 万一有也不会污染视频的 FID。*/
            char (*p_fid)[16] = (SEC_AUDIO == en_sec) ? asz_fid_ssrc_audio
                                                      : asz_fid_ssrc;

            u32_fid_count = 0;
            while ((u32_fid_count < 2u) && ('\0' != *p))
            {
                p += copy_until(p_fid[u32_fid_count],
                                sizeof(p_fid[u32_fid_count]), p, " ");
                p = skip_ws(p);

                if ('\0' == p_fid[u32_fid_count][0])
                {
                    break;
                }
                u32_fid_count++;
            }
            continue;
        }

        /* a=ssrc:<ssrc> <attr>:<value> */
        if (0 == strncmp(asz_value, "ssrc:", 5u))
        {
            const char *p     = asz_value + 5;
            char       *p_end = NULL;
            uint32_t    u32_ssrc;

            u32_ssrc = (uint32_t)strtoul(p, &p_end, 10);
            p        = skip_ws(p_end);

            /* ================================================================
             * ★★★ 关卡 10：按段归属写入（★ 这是本次最关键的一道检查）
             *
             * ⚠️⚠️ 不加这道检查的后果（真实 Chrome offer 必然触发）：
             *
             *   Chrome 的段顺序是 **audio 在前**：
             *       m=audio ...  a=ssrc:1111111 cname:...
             *       m=video ...  a=ssrc:2222222 cname:...
             *
             *   而原代码是：
             *       if (0u == pst_out->u32_ssrc) { pst_out->u32_ssrc = u32_ssrc; }
             *
             *   → audio 的 1111111 先写入并占位
             *   → video 的 2222222 因为"已有值"而被跳过
             *   → `u32_ssrc` **永远是浏览器的音频 SSRC**
             *
             *   ★ 后果链：
             *     `u32_ssrc` 被传去建【接收】SRTP 会话
             *     (dtls_srtp_pair_create_from_dtls 的 u32_ssrc_remote) →
             *     libsrtp 的 ssrc_specific 匹配失败 →
             *     浏览器发来的所有 SRTCP（NACK/PLI/RR）解密报 no_ctx(13)
             *     → **NACK/PLI 全部失效**（画面花屏不恢复）
             *     → 而 RTP 发送、DTLS、SRTP 加密**全部正常**（单向不影响）
             *
             *   ⚠️ 症状极具迷惑性：视频能看、但一丢包就永久花屏；
             *      日志上 srtcp_failed 在涨，看起来像"浏览器不发反馈"。
             *
             * ★ 修法：video 段写 u32_ssrc，audio 段写 u32_audio_ssrc。
             * ================================================================ */
            if (SEC_AUDIO == en_sec)
            {
                if (0u == pst_out->u32_audio_ssrc)
                {
                    pst_out->u32_audio_ssrc = u32_ssrc;
                }

                if (0 == strncmp(p, "cname:", 6u))
                {
                    copy_str(pst_out->asz_audio_cname,
                             sizeof(pst_out->asz_audio_cname),
                             skip_ws(p + 6));
                }
            }
            else if (SEC_VIDEO == en_sec)
            {
                /* ★★ 取媒体 SSRC 的规则（见头文件详解）：
                 *   有 a=ssrc-group:FID 时，媒体 SSRC = FID 里的第一个，
                 *   由下面的「解析后处理」覆盖。
                 *   所以这里"只在没有值时用第一次遇到的 ssrc" ——
                 *   与原逻辑完全一致（只是加了 SEC_VIDEO 门控）。*/
                if (0u == pst_out->u32_ssrc)
                {
                    pst_out->u32_ssrc = u32_ssrc;
                }

                /* cname 顺手记下（调试用） */
                if (0 == strncmp(p, "cname:", 6u))
                {
                    copy_str(pst_out->asz_cname, sizeof(pst_out->asz_cname),
                             skip_ws(p + 6));
                }
            }
            /* SEC_NONE：ssrc 只应出现在媒体段内，段外忽略 */
            continue;
        }

        /* a=candidate:... */
        if (0 == strncmp(asz_value, "candidate:", 10u))
        {
            if (pst_out->u32_candidate_count < SDP_MAX_CANDIDATES)
            {
                sdp_candidate_t st_cand;

                if (0 == parse_candidate(asz_value + 10, &st_cand))
                {
                    pst_out->ast_candidates[pst_out->u32_candidate_count] =
                        st_cand;
                    pst_out->u32_candidate_count++;
                }
            }
            continue;
        }

        /* 其他 a= 行（extmap / rtcp-fb / msid / sendrecv / ...）直接跳过。
         * ★ 这是有意的：Chrome 会加十几行我们不需要的，全部处理没必要。 */
    }

    /* ================================================================
     * 解析后处理：用 FID 修正媒体 SSRC
     *
     * ⚠️ 关卡 10：只处理 **video 段** 的 FID（`asz_fid_ssrc`）——
     *    audio 段的 FID 存在 `asz_fid_ssrc_audio` 里且**不参与**这个修正，
     *    因为它只影响 `u32_ssrc`（视频的接收 SSRC）。
     *    （浏览器不为音频做 RTX，所以 audio 段实际不会有 FID；
     *      分开存纯粹是防御性设计。）
     * ================================================================ */
    if ((u32_fid_count > 0u) && ('\0' != asz_fid_ssrc[0][0]))
    {
        uint32_t u32_fid_ssrc = (uint32_t)strtoul(asz_fid_ssrc[0], NULL, 10);

        if (0u != u32_fid_ssrc)
        {
            pst_out->u32_ssrc = u32_fid_ssrc;

            if ((u32_fid_count > 1u) && ('\0' != asz_fid_ssrc[1][0]))
            {
                pst_out->u32_ssrc_rtx = (uint32_t)strtoul(asz_fid_ssrc[1],
                                                         NULL, 10);
            }
        }
    }

    /* ================================================================
     * 必需字段校验 —— ★ 缺了就明确报错，不要静默兜底
     * ================================================================ */
    if (0 == pst_out->b_has_video)
    {
        return SDP_ERR_NO_VIDEO;
    }

    if (0 == pst_out->asz_encoding[0])
    {
        return SDP_ERR_NO_H264;
    }

    if ('\0' == pst_out->asz_ice_ufrag[0])
    {
        return SDP_ERR_PARSE;   /* 没 ufrag 没法校验 STUN */
    }

    if ('\0' == pst_out->asz_ice_pwd[0])
    {
        return SDP_ERR_PARSE;
    }

    if ('\0' == pst_out->asz_fingerprint[0])
    {
        return SDP_ERR_PARSE;   /* 没指纹没法校验 DTLS，等于放弃防中间人 */
    }

    /* ================================================================
     * ★★ 关卡 10：音频段的兜底与自检
     *
     * ★ 音频【不是必需的】—— 这样设计有两个理由：
     *   ① 纯视频 offer（关卡 9 及之前的所有测试）依然能正常工作，
     *      **零回归**
     *   ② 有些场景（纯监控、不放音）本来就只需要视频
     *
     * ⚠️ 但一旦 offer 里有 audio 段，就要保证取到的值**可用** ——
     *    宁可在这里退回到安全默认值，也不要让上层拿到 0。
     * ================================================================ */
    if (0 != pst_out->b_has_audio)
    {
        /* ---- ① PT 兜底 ----
         * ⚠️ 没解析到 Opus 的 rtpmap 时说明 offer 里没有 opus
         *    （可能有 PCMU/PCMA 但我们不支持）——
         *    这时把 b_has_audio 清成 0，让上层知道"音频不能做"，
         *    而不是拿一个错 PT 去发送（那样浏览器会按未知编码丢弃）。*/
        if ('\0' == pst_out->asz_audio_encoding[0])
        {
            pst_out->b_has_audio = 0;
        }

        /* ---- ② 时钟率自检（★ RFC 7587 要求恒为 48000）----
         * ⚠️ 我们的 RTP 层把时钟硬编码为 48000（RTP_OPUS_CLOCK_HZ）。
         *    若浏览器给的不是 48000，说明它不遵守规范 ——
         *    这会让我们的时间戳增量（960）与它的预期不符。
         *
         * ★ 处理策略：**仍然接受，但强制改成 48000**。
         *   理由：规范明确规定了 48000，我们的行为是对的；
         *   硬拒会让整个连接失败（代价太大）。
         *   ⚠️ 上层（session）会看到这个值 = 48000，
         *     所以如果有异常也无法从返回值看出 ——
         *     所以这里【记一条日志】是唯一的线索。*/
        if ((0u != pst_out->u32_audio_clock_rate) &&
            (48000u != pst_out->u32_audio_clock_rate))
        {
            /* ⚠️ sdp_builder.c 不能用 CAM_LOG（保持模块纯净，便于单测）——
             *   用 fprintf 到 stderr，与 sdp_dump_offer 一致。*/
            (void)fprintf(stderr,
                          "[SDP] ⚠️ 音频 rtpmap 时钟率异常：%u（RFC 7587 "
                          "规定 Opus 恒为 48000）—— 强制按 48000 处理\n",
                          (unsigned)pst_out->u32_audio_clock_rate);
        }
        pst_out->u32_audio_clock_rate = 48000u;

        /* ---- ③ twcc 扩展 ID 兜底 ----
         * ⚠️ BUNDLE 组内 extmap 通常统一，所以 audio 段没声明时
         *    用 video 段的（这在实际中是最常见的情形 —— Chrome
         *    把 extmap 放在每个段的开头，两段都写同样的 ID）。*/
        if (0u == pst_out->u8_audio_twcc_ext_id)
        {
            pst_out->u8_audio_twcc_ext_id = pst_out->u8_twcc_ext_id;
        }
    }

    return SDP_OK;
}

/* ============================ 候选地址过滤 ============================ */

int32_t sdp_is_usable_candidate_ip(const char *psz_ip)
{
    uint32_t u32_a = 0;

    if (NULL == psz_ip)
    {
        return 0;
    }

    /* ---- 0.0.0.0：不是真实地址 ---- */
    if (0 == strcmp(psz_ip, "0.0.0.0"))
    {
        return 0;
    }

    /* ---- IPv6：第一版不支持，直接过滤 ---- */
    if (NULL != strchr(psz_ip, ':'))
    {
        return 0;
    }

    /* ---- 解析到 4 字节整数（顺便校验格式）---- */
    {
        uint32_t u32_i;
        uint32_t u32_octet = 0;
        uint32_t u32_dots  = 0;

        for (u32_i = 0; '\0' != psz_ip[u32_i]; u32_i++)
        {
            char c = psz_ip[u32_i];

            if ((c >= '0') && (c <= '9'))
            {
                u32_octet = (u32_octet * 10u) + (uint32_t)(c - '0');
                if (u32_octet > 255u)
                {
                    return 0;   /* 非法八位组 */
                }
            }
            else if ('.' == c)
            {
                if (u32_dots >= 3u)
                {
                    return 0;
                }
                u32_a = (u32_a << 8) | u32_octet;
                u32_octet = 0;
                u32_dots++;
            }
            else
            {
                return 0;       /* 非法字符 */
            }
        }

        if (3u != u32_dots)
        {
            return 0;           /* 不是 IPv4 点分格式 */
        }
        u32_a = (u32_a << 8) | u32_octet;
    }

    /* ---- 127.0.0.0/8 loopback ---- */
    if (0x7F == (u32_a >> 24))
    {
        return 0;
    }

    /* ---- 169.254.0.0/16 link-local（通常无路由，连了也白连）---- */
    if (0xA9FE == (u32_a >> 16))
    {
        return 0;
    }

    /* ---- 224.0.0.0/4 组播 / 240.0.0.0/4 保留 ---- */
    if ((u32_a >> 28) >= 0xEu)
    {
        return 0;
    }

    return 1;
}

/* ============================ 随机数 ============================ */

/**
 * @brief 取随机字节
 * @note  ★ 用 /dev/urandom 而不是 rand()：
 *          ICE 密码和 SSRC 属于安全相关值（predictable = 可被劫持），
 *          且 rand() 在多线程下不安全（本项目是多线程）。
 *          性能上 /dev/urandom 是内核 CSPRNG，读几个字节的开销可忽略。
 */
static int32_t rand_bytes(uint8_t *pu8_out, uint32_t u32_len)
{
    FILE    *pst_f;
    size_t   sz_got;

    pst_f = fopen("/dev/urandom", "rb");
    if (NULL == pst_f)
    {
        return -1;
    }

    sz_got = fread(pu8_out, 1u, (size_t)u32_len, pst_f);
    (void)fclose(pst_f);

    return ((size_t)u32_len == sz_got) ? 0 : -1;
}

uint32_t sdp_gen_ssrc(void)
{
    uint32_t u32_val = 0;

    if (0 != rand_bytes((uint8_t *)&u32_val, sizeof(u32_val)))
    {
        /* 兜底：拿时间当种子（安全上弱，但总比固定值好）*/
        u32_val = (uint32_t)rand() ^ 0xA5A5A5A5u;
    }

    /* ★ SSRC=0 是 RFC 3550 保留值，必须避开 */
    if (0u == u32_val)
    {
        u32_val = 0x12345678u;
    }

    return u32_val;
}

int32_t sdp_gen_ice_cred(char *psz_out, uint32_t u32_cap, int32_t b_is_pwd)
{
    /* RFC 5245 §15.4 允许的字符：ALPHA / DIGIT / "+" / "/"
     * 用字母数字最安全（不用转义，也不会有分隔符歧义）*/
    static const char sz_alpha[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    uint8_t  au8_rnd[64];
    uint32_t u32_need;
    uint32_t u32_i;

    if ((NULL == psz_out) || (u32_cap < 8u))
    {
        return SDP_ERR_PARAM;
    }

    /* ★ 长度按 RFC 5245 下限：
     *   ufrag ≥ 4，pwd ≥ 22。
     *   这里给 ufrag=8 / pwd=32 比下限宽裕，防止对端实现更严格。 */
    u32_need = (0 != b_is_pwd) ? 32u : 8u;

    if (u32_need + 1u > u32_cap)
    {
        return SDP_ERR_PARAM;
    }

    if (0 != rand_bytes(au8_rnd, u32_need))
    {
        return SDP_ERR_PARAM;
    }

    for (u32_i = 0; u32_i < u32_need; u32_i++)
    {
        psz_out[u32_i] = sz_alpha[au8_rnd[u32_i] % (sizeof(sz_alpha) - 1u)];
    }
    psz_out[u32_need] = '\0';

    return SDP_OK;
}

/* ============================ 生成 answer ============================ */

/**
 * @brief 追加一行（自动补 CRLF）
 * @return 0 成功；-1 缓冲不够
 */
static int32_t append_line(char *psz_out, uint32_t u32_cap, uint32_t *pu32_used,
                           const char *psz_fmt, ...)
    __attribute__((format(printf, 4, 5)));

static int32_t append_line(char *psz_out, uint32_t u32_cap, uint32_t *pu32_used,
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
        return -1;      /* 被截断 */
    }

    *pu32_used += (uint32_t)s32_n;
    return 0;
}

/**
 * @brief ★★ 写 candidate + end-of-candidates（关塔 10 抽出）
 *
 * @return 0 成功；SDP_ERR_TOO_BIG 缓冲不够
 *
 * ★★ 为什么抽成函数（而不是在两处各写一遍）：
 *   这个块必须出现在 answer 的**第一个媒体段**里
 *   （见调用处的长注释：BUNDLE 的第一个 mid 是 transport 宿主）。
 *   "第一个段"是哪一段取决于 `b_enable_audio` ——
 *   → 两个调用点，但**绝不能**两份代码（否则改一处漏一处）。
 *
 * ★ 它只写两行：candidate + end-of-candidates。
 *   ⚠️ 不要往里加 ICE 凭据 —— 那些必须**每段都写**（BUNDLE 要求各段一致），
 *      而 candidate 只属于 transport 一次。语义不同，别混。
 */
static int32_t append_candidates(char *psz_out, uint32_t u32_cap,
                                 uint32_t *pu32_used,
                                 const sdp_answer_params_t *pst_params)
{
    if (0 != append_line(
            psz_out, u32_cap, pu32_used,
            "a=candidate:1 1 udp 2130706431 %s %u typ host\r\n",
            pst_params->psz_candidate_ip,
            (unsigned)pst_params->u16_candidate_port))
    {
        return SDP_ERR_TOO_BIG;
    }

    /* ★ a=end-of-candidates：告诉浏览器"候选给全了，别再等"。
     *   不写 → Chrome 会等 trickle 超时（几秒）才继续 → 建连变慢。
     *   ⚠️ 它也必须与 candidate 同段（否则该段被认为"候选未结束"）。*/
    if (0 != append_line(psz_out, u32_cap, pu32_used,
                         "a=end-of-candidates\r\n"))
    {
        return SDP_ERR_TOO_BIG;
    }

    return SDP_OK;
}

int32_t sdp_build_answer(const sdp_answer_params_t *pst_params, char *psz_out,
                         uint32_t u32_cap)
{
    uint32_t u32_used = 0;
    char     asz_ufrag[64];
    char     asz_pwd[64];
    uint32_t u32_session_id;
    /* ★★ 关卡 10：两段的 mid（从 offer 取或默认 "0"）*/
    char     asz_audio_mid[16];
    char     asz_video_mid[16];

    if ((NULL == pst_params) || (NULL == psz_out) || (0u == u32_cap))
    {
        return SDP_ERR_PARAM;
    }

    /* ---- 必需参数校验 ---- */
    if ((NULL == pst_params->psz_ice_ufrag) ||
        (NULL == pst_params->psz_ice_pwd) ||
        (NULL == pst_params->psz_fingerprint) ||
        (0u == pst_params->u32_ssrc) || (NULL == pst_params->psz_candidate_ip))
    {
        return SDP_ERR_PARAM;
    }

    /* ★ ICE 凭据长度校验 —— 太短会被 Chrome 拒绝（RFC 5245 有下限）
     *   早报错比让 Chrome 报"invalid ice-ufrag"好定位。 */
    if (strlen(pst_params->psz_ice_ufrag) < 4u)
    {
        return SDP_ERR_PARAM;
    }
    if (strlen(pst_params->psz_ice_pwd) < 22u)
    {
        return SDP_ERR_PARAM;
    }

    copy_str(asz_ufrag, sizeof(asz_ufrag), pst_params->psz_ice_ufrag);
    copy_str(asz_pwd, sizeof(asz_pwd), pst_params->psz_ice_pwd);

    /* session id：随便给个非零值即可（我们不做版本协商）*/
    u32_session_id = sdp_gen_ssrc();

    psz_out[0] = '\0';

    /* ================================================================
     * ① 会话级
     *
     * ★ 字段顺序：v/o/s/t 必须在前（RFC 4566 §5）。
     *   但会话级 a= 放在 m= 之前还是之后其实都可以 —— 我们放在前面
     *   更清楚（ICE 凭据是会话级的）。
     * ================================================================ */
    if (0 != append_line(psz_out, u32_cap, &u32_used, "v=0\r\n"))
    {
        return SDP_ERR_TOO_BIG;
    }

    if (0 != append_line(psz_out, u32_cap, &u32_used,
                         "o=- %u 2 IN IP4 127.0.0.1\r\n", u32_session_id))
    {
        return SDP_ERR_TOO_BIG;
    }

    if (0 != append_line(psz_out, u32_cap, &u32_used, "s=-\r\n"))
    {
        return SDP_ERR_TOO_BIG;
    }

    if (0 != append_line(psz_out, u32_cap, &u32_used, "t=0 0\r\n"))
    {
        return SDP_ERR_TOO_BIG;
    }

    /* ================================================================
     * ★★ 关卡 10：BUNDLE 组的 mid 列表
     *
     * ⚠️⚠️ 三个必须一致的约束（任何一个错 Chrome 都报
     *    "BUNDLE group has no matching mid" 或静默不给该段分配传输）：
     *
     *   ① `a=group:BUNDLE` 里的 mid 与各 m= 段内 `a=mid:` 的值一致
     *   ② mid 值与 **offer 里对应段**的值一致（answer 不能自己编）
     *   ③ BUNDLE 列表的顺序与 m= 行出现顺序一致
     *
     * ★ 本项目 answer 的段顺序：**audio 在前、video 在后**
     *   （与 Chrome offer 的顺序相同 —— 减少歧义，
     *     也让"BUNDLE 列表顺序 == m= 顺序"这条约束显然成立）。
     *
     * ⚠️ 但要注意：**video 段的 mid 值本身可能不是 "0"**。
     *   比如 Chrome offer 里 audio=0、video=1 ——
     *   那我们的 BUNDLE 就得写 `BUNDLE 0 1`，
     *   video 段里写 `a=mid:1`。
     *   → 所以必须从 offer 读，不能写死（这正是关卡 10 新增的解析）。
     * ================================================================ */
    {
        const char *psz_a_mid = ((0 != pst_params->b_enable_audio) &&
                                 (NULL != pst_params->psz_audio_mid) &&
                                 ('\0' != pst_params->psz_audio_mid[0]))
                                ? pst_params->psz_audio_mid : "0";
        const char *psz_v_mid = (NULL != pst_params->psz_video_mid &&
                                 ('\0' != pst_params->psz_video_mid[0]))
                                ? pst_params->psz_video_mid : "0";

        copy_str(asz_audio_mid, sizeof(asz_audio_mid), psz_a_mid);
        copy_str(asz_video_mid, sizeof(asz_video_mid), psz_v_mid);

        /* ---- ① 生成 BUNDLE 行 ---- */
        if (0 != pst_params->b_enable_audio)
        {
            /* 两段：BUNDLE <audio_mid> <video_mid>
             *
             * ⚠️ 极端情况：两段 mid 相同（浏览器给了重复的 mid）——
             *    那是非法 offer，但写 `BUNDLE 0 0` 比让某段消失好。
             *    这里不去纠错（上层解析校验更适合做这件事）。*/
            if (0 != append_line(psz_out, u32_cap, &u32_used,
                                 "a=group:BUNDLE %s %s\r\n",
                                 asz_audio_mid, asz_video_mid))
            {
                return SDP_ERR_TOO_BIG;
            }
        }
        else
        {
            if (0 != append_line(psz_out, u32_cap, &u32_used,
                                 "a=group:BUNDLE %s\r\n", asz_video_mid))
            {
                return SDP_ERR_TOO_BIG;
            }
        }
    }

    if (0 != append_line(psz_out, u32_cap, &u32_used,
                         "a=msid-semantic:WMS\r\n"))
    {
        return SDP_ERR_TOO_BIG;
    }

    /* ================================================================
     * ② 音频媒体段（★ 关卡 10 新增；必须在 video 段之前，见上面的顺序约束）
     * ================================================================ */
    if (0 != pst_params->b_enable_audio)
    {
        if (0 != append_line(psz_out, u32_cap, &u32_used,
                             "m=audio 9 UDP/TLS/RTP/SAVPF %u\r\n",
                             (unsigned)pst_params->u8_audio_payload_type))
        {
            return SDP_ERR_TOO_BIG;
        }

        if (0 != append_line(psz_out, u32_cap, &u32_used,
                             "c=IN IP4 0.0.0.0\r\n"))
        {
            return SDP_ERR_TOO_BIG;
        }

        if (0 != append_line(psz_out, u32_cap, &u32_used,
                             "a=rtcp:9 IN IP4 0.0.0.0\r\n"))
        {
            return SDP_ERR_TOO_BIG;
        }

        /* ---- ICE 凭据：与 video 段【相同】（BUNDLE 组共用一个传输）----
         *
         * ★ 为什么可以/必须相同：
         *    BUNDLE 的语义就是"所有段共用一个 ICE/DTLS 传输"。
         *    两段写不同的凭据会让 Chrome 认为它们不是同一个组。
         *    （RFC 8843 §7.3：BUNDLE 组内的 ICE 参数必须一致。）*/
        if (0 != append_line(psz_out, u32_cap, &u32_used,
                             "a=ice-ufrag:%s\r\n", asz_ufrag))
        {
            return SDP_ERR_TOO_BIG;
        }

        if (0 != append_line(psz_out, u32_cap, &u32_used, "a=ice-pwd:%s\r\n",
                             asz_pwd))
        {
            return SDP_ERR_TOO_BIG;
        }

        if (0 != append_line(psz_out, u32_cap, &u32_used,
                             "a=fingerprint:sha-256 %s\r\n",
                             pst_params->psz_fingerprint))
        {
            return SDP_ERR_TOO_BIG;
        }

        /* ★ setup 同 video 段（也是 BUNDLE 组共享的语义）*/
        if (0 != append_line(psz_out, u32_cap, &u32_used,
                             "a=setup:passive\r\n"))
        {
            return SDP_ERR_TOO_BIG;
        }

        if (0 != append_line(psz_out, u32_cap, &u32_used, "a=mid:%s\r\n",
                             asz_audio_mid))
        {
            return SDP_ERR_TOO_BIG;
        }

        /* ---- 方向 ----
         *
         * ⚠️⚠️ `a=sendonly` 与 `a=recvonly` 的语义**从这个设备角度看**：
         *      · sendonly = 我们只发（浏览器的耳机能听到 IPC 的声音）
         *      · recvonly = 我们只收（将来做"对讲"时，浏览器发我们收）
         *      · sendrecv = 双向
         *
         * ★ 本项目第一版：`sendonly`（单向 —— IPC 麦克风 → 浏览器）。
         *   ⚠️ 注意：这**不是**"双向音频" ——
         *      用户最初的需求是"设备在任何场景可访问"，
         *      音频第一版只需"能听见 IPC 的声音"。
         *      将来做对讲时改成 sendrecv 并实现录音回采。*/
        if (0 != append_line(psz_out, u32_cap, &u32_used, "a=sendonly\r\n"))
        {
            return SDP_ERR_TOO_BIG;
        }

        if (0 != append_line(psz_out, u32_cap, &u32_used, "a=rtcp-mux\r\n"))
        {
            return SDP_ERR_TOO_BIG;
        }

        if (0 != append_line(psz_out, u32_cap, &u32_used, "a=rtcp-rsize\r\n"))
        {
            return SDP_ERR_TOO_BIG;
        }

        /* ---- Rtpmap ----
         *
         * ⚠️⚠️ **必须是 opus/48000/2，不是 opus/16000/1**！
         *
         *   · `48000` = **RTP 时钟率**（RFC 7587 §4.1 规定恒为 48000）
         *     —— 不是我们的采集率（16000）
         *   · `/2` = "最多 2 声道"（RFC 7587 §5.1 的规定写法）
         *     —— **即使我们实际发单声道**，这里也必须写 2
         *
         *   ★ 写错的后果（两个都极端难查）：
         *     写 16000 → 浏览器按 16k 解释时间戳 → 我们发的增量 960
         *                 它认为是 960/16000 = 60ms 一帧 →
         *                 **时间轴慢了 3 倍** → 抖动缓冲无限增长
         *     写 1     → 严格的对端会认为单声道协商不一致
         *                 （Chrome 宽容，但规范不这么写）
         *
         *   ★ 与 rtp_opus.h 的 RTP_OPUS_CLOCK_HZ(48000) 是同一个值 ——
         *     两处必须一致，否则时间戳与实际声明不符。*/
        if (0 != append_line(psz_out, u32_cap, &u32_used,
                             "a=rtpmap:%u opus/48000/2\r\n",
                             (unsigned)pst_params->u8_audio_payload_type))
        {
            return SDP_ERR_TOO_BIG;
        }

        /* ================================================================
         * ⚠️ 音频段【不】声明 transport-cc 扩展（方案 B，实测决定）
         *
         * ★★ 这里曾经声明过它 —— 理由是"音频包也带 twcc 序号，
         *    所以 SDP 也要声明，否则浏览器解析与声明不符"。
         *    那个推理本身没错，但**前提后来被推翻了**：
         *    实测发现共用 twcc 序号空间会把视频码率从 6.98 Mbps
         *    压到 1.04 Mbps（详见 webrtc_session.c 里 audio_start 的
         *    长注释，那里有完整的对照数据与根因）。
         *
         * → 现在音频包**不带** twcc 扩展，所以 SDP 也**不该**声明它。
         *   ⚠️ 声明了却不带，会让浏览器认为"这个段的扩展缺失"
         *      → 可能把它算成异常，反而引入新问题。
         *
         * ★ SDP 与实际发包行为必须**严格一致** —— 这是本处唯一的原则。
         * ================================================================ */

        /* ---- fmtp ----
         *
         * ⚠️ 两个参数的作用（RFC 7587 §7）：
         *
         *   · `minptime=10` —— "我接受的最小包时长是 10ms"。
         *       ★ 这是给【接收方】的提示，表明我能处理 10ms 粒度的帧。
         *         我们发送用 20ms（在它的能力范围内）。
         *
         *   · `useinbandfec=1` —— "我【会】在包里带 FEC 数据"。
         *       ★ 这必须与我们编码器的设置一致！
         *         编码器 `AUDIO_OPUS_USE_FEC` 必须为 1（见 opus_encoder.h）。
         *         ⚠️ 若 SDP 说 1 而编码器没开 FEC：
         *            浏览器会依赖 FEC 抗丢包，而实际没有 → 丢包时音质崩。
         *         若 SDP 说 0 而编码器开了 FEC：
         *            白白多花 20~30% 带宽（浏览器不解码那份冗余）。
         *       → **两处必须同步**（这是"跨模块一致性"的一个真实例子）*/
        if (0 != append_line(psz_out, u32_cap, &u32_used,
                             "a=fmtp:%u minptime=10;useinbandfec=1\r\n",
                             (unsigned)pst_params->u8_audio_payload_type))
        {
            return SDP_ERR_TOO_BIG;
        }

        /* ---- SSRC ---- *
         *
         * ★ 音频的 SSRC 与 RTCP 反馈：
         *   音频**不声明** `a=rtcp-fb`（不用 NACK/PLI）——
         *   理由：Opus 有带内 FEC，丢一个 20ms 包听感几乎无影响；
         *   而 20ms 的往返重传（局域网 ~1ms，但互联网 ~50ms）
         *   到达时早过了播放时刻 —— **重传对音频没有意义**。
         *   （这是音频与视频的关键差异：视频丢一个包要等下一帧，
         *     音频丢一个包只是 20ms 的轻微瑕疵。）*/
        {
            const char *psz_msid = (NULL != pst_params->psz_msid)
                                       ? pst_params->psz_msid
                                       : "cam0";
            char        asz_audio_msid[64];

            (void)snprintf(asz_audio_msid, sizeof(asz_audio_msid),
                           "%s-audio", psz_msid);

            if (0 != append_line(psz_out, u32_cap, &u32_used,
                                 "a=ssrc:%u cname:%s\r\n",
                                 pst_params->u32_audio_ssrc,
                                 (NULL != pst_params->psz_cname)
                                     ? pst_params->psz_cname
                                     : "rv1126b"))
            {
                return SDP_ERR_TOO_BIG;
            }

            if (0 != append_line(psz_out, u32_cap, &u32_used,
                                 "a=ssrc:%u msid:%s %s\r\n",
                                 pst_params->u32_audio_ssrc,
                                 asz_audio_msid, asz_audio_msid))
            {
                return SDP_ERR_TOO_BIG;
            }
        }

        /* ================================================================
         * ★★★ 关卡 10：candidate 必须放在【第一个媒体段】（= audio 段）里
         *
         * ⚠️⚠️ 这是一个加了 audio 段之后才暴露的**隐藏假设**，
         *     原代码把 candidate 放在最后（那时只有一个 video 段，
         *     "最后"恰好就是"第一个"）——
         *     而一旦加了 audio 段在前面，candidate 就落到错的位置了。
         *
         * ---- 症状（实测）----
         *   浏览器 `iceConnectionState` 永远停在 **`new`**
         *   （连 `checking` 都没进），`bytesReceived = 0`，
         *   而**设备端一个包都收不到**（`recv_total: 0`）。
         *
         *   ⚠️ 极具迷惑性：DTLS/SRTP/SDP 解析全部正常，
         *      日志里 answer 生成成功、浏览器 setRemoteDescription 也成功，
         *      就是连不上 —— 很容易误判为"网络问题"或"mDNS 问题"。
         *
         * ---- 原因（RFC 8843 §7.3.3）----
         *   `a=group:BUNDLE <mid1> <mid2>` 里**第一个 mid**
         *   所标识的媒体段是 **bundle transport 的宿主**
         *   （bundle-transport 的"主段"）。
         *   ICE 的 candidate / ICE 参数实际属于这个 transport，
         *   所以浏览器**只认第一个段里的 candidate**。
         *
         *   ★ 验证（实测对照）：
         *     candidate 在 video 段 → ice=new，bytes=0        ❌
         *     candidate 在 audio 段 → ice=connected，bytes=831197 ✅
         *     （后者是把同一个 answer 的文本机械搬移得到，
         *       其他字段完全不变 —— 单一变量对照）
         *
         * ---- 为什么放在"第一个段"而不是"每个段都写" ----
         *   两个段都写单个 candidate 也是合法的（浏览器取第一个），
         *   但会让 SDP 冗余、且容易在某次改动后两处不一致。
         *   → 只写在第一个段里，语义最清晰。
         *
         * ⚠️ 注意：ICE 凭据（ufrag/pwd/fingerprint/setup）
         *     在【每一个】段里都要写（BUNDLE 要求各段的这些参数一致）。
         *     candidate 与它们不同 —— 它只属于 transport 一次。
         * ================================================================ */
        /* ★★ 关键：candidate 写在【这里】（第一个媒体段）——
         *    详见 append_candidates() 上方与函数尾部的长注释。*/
        if (SDP_OK != append_candidates(psz_out, u32_cap, &u32_used,
                                        pst_params))
        {
            return SDP_ERR_TOO_BIG;
        }
    }

    /* ================================================================
     * ② 视频媒体段
     * ================================================================ */
    if (0 != append_line(psz_out, u32_cap, &u32_used,
                         "m=video 9 UDP/TLS/RTP/SAVPF %u\r\n",
                         (unsigned)pst_params->u8_payload_type))
    {
        return SDP_ERR_TOO_BIG;
    }

    if (0 != append_line(psz_out, u32_cap, &u32_used, "c=IN IP4 0.0.0.0\r\n"))
    {
        return SDP_ERR_TOO_BIG;
    }

    if (0 != append_line(psz_out, u32_cap, &u32_used,
                         "a=rtcp:9 IN IP4 0.0.0.0\r\n"))
    {
        return SDP_ERR_TOO_BIG;
    }

    /* ---- ICE 凭据（我方）---- */
    if (0 != append_line(psz_out, u32_cap, &u32_used, "a=ice-ufrag:%s\r\n",
                         asz_ufrag))
    {
        return SDP_ERR_TOO_BIG;
    }

    if (0 != append_line(psz_out, u32_cap, &u32_used, "a=ice-pwd:%s\r\n",
                         asz_pwd))
    {
        return SDP_ERR_TOO_BIG;
    }

    /* ★ a=ice-options:trickle 可以先不写（我们不支持 trickle，
     *   所有 candidate 都在这一个 answer 里一次性给全）。
     *   写了但没实现 trickle 反而会让 Chrome 等我们补发。 */

    /* ---- 证书指纹（关卡 3 给的）---- */
    if (0 != append_line(psz_out, u32_cap, &u32_used,
                         "a=fingerprint:sha-256 %s\r\n",
                         pst_params->psz_fingerprint))
    {
        return SDP_ERR_TOO_BIG;
    }

    /* ---- ★ setup:passive —— 我们是 DTLS server ----
     * 浏览器 offer 里是 actpass，我们答 passive：
     *   actpass + passive → 浏览器变 active（发起 ClientHello），我们等
     * 这正是关卡 3 实现的方向（设备被动）。 */
    if (0 != append_line(psz_out, u32_cap, &u32_used, "a=setup:passive\r\n"))
    {
        return SDP_ERR_TOO_BIG;
    }

    if (0 != append_line(psz_out, u32_cap, &u32_used, "a=mid:%s\r\n",
                         asz_video_mid))
    {
        return SDP_ERR_TOO_BIG;
    }

    /* ★ a=sendonly —— 第一版只发不收（单向视频） */
    if (0 != append_line(psz_out, u32_cap, &u32_used, "a=sendonly\r\n"))
    {
        return SDP_ERR_TOO_BIG;
    }

    /* ★ a=rtcp-mux：RTP 和 RTCP 共用端口。
     *   WebRTC 强制要求（Chrome 的 offer 里也一定有）。
     *   不写 → Chrome 可能认为我们是老式实现而拒绝。 */
    if (0 != append_line(psz_out, u32_cap, &u32_used, "a=rtcp-mux\r\n"))
    {
        return SDP_ERR_TOO_BIG;
    }

    if (0 != append_line(psz_out, u32_cap, &u32_used, "a=rtcp-rsize\r\n"))
    {
        return SDP_ERR_TOO_BIG;
    }

    /* ---- rtpmap / fmtp ---- */
    if (0 != append_line(psz_out, u32_cap, &u32_used,
                         "a=rtpmap:%u H264/90000\r\n",
                         (unsigned)pst_params->u8_payload_type))
    {
        return SDP_ERR_TOO_BIG;
    }

    /* ================================================================
     * ★ RTCP 反馈声明 —— ★ 关卡 7 已实现响应逻辑
     *
     * 为什么声明（而不是留空）：
     *   · RFC 4585 规定：只有对方在 SDP 里声明了 rtcp-fb，
     *     才应该发送该类型的反馈。不声明 → 浏览器不会发 PLI →
     *     丢包导致花屏后【没法请求关键帧】，只能等下一个自然 IDR。
     *   · 声明是 WebRTC 的标准做法（MediaMTX / pion 都这样）。
     *
     * ★ 关卡 7 完成后的实际行为（三行全部生效）：
     *     · `ccm fir`  → 浏览器可发 FIR  → 我们插 IDR
     *     · `nack`     → 浏览器可发 NACK → 我们从重传缓冲重发（RTX 关闭时用原 SEQ）
     *     · `nack pli` → 浏览器可发 PLI  → 我们插 IDR（最常用）
     *
     *   弱网下的恢复时间：
     *     丢包 → 浏览器检测到 → 发 NACK/PLI（<50ms）
     *          → 我们重传 / 插 IDR（<100ms）
     *          → 浏览器解码恢复
     *     ≈ 200ms（对比：只靠 GOP 自愈最坏 1000ms）
     *
     * ★★ 关卡 9：现在【也声明 transport-cc】（见下面的 RTP 头扩展段）。
     *    同时【仍然不声明】goog-remb —— 理由见下。
     * ================================================================ */
    if (0 != append_line(psz_out, u32_cap, &u32_used, "a=rtcp-fb:%u ccm fir\r\n",
                         (unsigned)pst_params->u8_payload_type))
    {
        return SDP_ERR_TOO_BIG;
    }

    if (0 != append_line(psz_out, u32_cap, &u32_used, "a=rtcp-fb:%u nack\r\n",
                         (unsigned)pst_params->u8_payload_type))
    {
        return SDP_ERR_TOO_BIG;
    }

    if (0 != append_line(psz_out, u32_cap, &u32_used,
                         "a=rtcp-fb:%u nack pli\r\n",
                         (unsigned)pst_params->u8_payload_type))
    {
        return SDP_ERR_TOO_BIG;
    }

    /* ================================================================
     * ★★ 关卡 9：声明 transport-cc（传输层拥塞控制反馈）
     *
     * ⚠️⚠️ 两个条件必须【同时】满足，浏览器才会开始发 TWCC：
     *
     *   ① `a=rtcp-fb:<pt> transport-cc`
     *      —— 声明"我能处理这种反馈"（浏览器据此决定发不发）
     *
     *   ② `a=extmap:<id> <uri>`
     *      —— 协商 RTP 头扩展的 **ID**
     *         浏览器要看这个才知道往包头的扩展里写"哪个编号的字段"
     *
     *   ★ 少任何一个，浏览器**都不会**发 TWCC ——
     *     而且**没有任何报错**（SDP 依然协商成功，画面正常，
     *     只是没有拥塞控制）。这是最难排查的一类问题。
     *
     * ★ 关于 URI（★★ 关键，容易写错）：
     *
     *   存在**两个** URI，必须用浏览器 offer 里给的那个：
     *
     *   ┌─────────────────────────────────────────────────────────────┐
     *   │ `.../draft-holmer-rmcat-transport-wide-cc-extensions-01`    │
     *   │   Chrome / Firefox / pion 都用这个（**事实标准**）           │
     *   ├─────────────────────────────────────────────────────────────┤
     *   │ `http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-   │
     *   │  cc-extensions-01`                                          │
     *   │   ★ 这是同一个 draft 的**另一个拼法**，也存在               │
     *   └─────────────────────────────────────────────────────────────┘
     *
     *   ⚠️ 两者只差 "www.ietf.org/id/" 这段前缀。Chrome 实际发的是
     *      不带该前缀的变体（即 tools.ietf.org 或纯 draft 名）。
     *      所以我们的 `rtp_parse_twcc_ext_id()` 同时匹配两种写法
     *      （见 rtp_h264.c）。
     *
     *   ★ 这里的 answer 里我们用 **offer 里的原样 URI**（见
     *     sdp_build_answer 的调用方传入）——
     *     RFC 8843 要求 answer 回显 offer 的 URI，
     *     自己"规范化"反而可能让浏览器认为不匹配。
     *
     * ★ 扩展 ID 的选择：
     *   WebRTC 习惯用 **[1, 14]**（1~14 是非保留区）。
     *   Chrome offer 里通常给 3 或 5。
     *   ⚠️ **绝不能选 15** —— 保留给"多字节扩展"（见 rtp_h264.h）。
     *   ★ 我们的做法：优先回显 offer 给的 ID（保证一致），
     *     只有在 offer 没给时才用默认值 RTP_EXT_TWCC_DEFAULT_ID(5)。
     * ================================================================ */
    if (0 != pst_params->b_enable_twcc)
    {
        if (0 != append_line(psz_out, u32_cap, &u32_used,
                             "a=rtcp-fb:%u transport-cc\r\n",
                             (unsigned)pst_params->u8_payload_type))
        {
            return SDP_ERR_TOO_BIG;
        }

        if (0 != append_line(psz_out, u32_cap, &u32_used, "a=extmap:%u %s\r\n",
                             (unsigned)pst_params->u8_twcc_ext_id,
                             pst_params->psz_twcc_uri))
        {
            return SDP_ERR_TOO_BIG;
        }
    }

    /* ---- fmtp ----
     * ★ 三个参数里 packetization-mode=1 是【必需】的：
     *   它表示支持 FU-A 分片。我们的大帧（150KB IDR）必然要分片，
     *   缺了它浏览器会认为只能收单包 → 超过 MTU 的帧全丢。 */
    {
        char asz_sprop[256];

        asz_sprop[0] = '\0';
        if (NULL != pst_params->psz_sprop_parameter_sets)
        {
            (void)snprintf(asz_sprop, sizeof(asz_sprop), ";sprop-parameter-sets=%s",
                           pst_params->psz_sprop_parameter_sets);
        }

        if (0 != append_line(
                psz_out, u32_cap, &u32_used,
                "a=fmtp:%u level-asymmetry-allowed=1;packetization-mode=1;"
                "profile-level-id=%s%s\r\n",
                (unsigned)pst_params->u8_payload_type,
                (NULL != pst_params->psz_profile_level_id)
                    ? pst_params->psz_profile_level_id
                    : "42e01f",
                asz_sprop))
        {
            return SDP_ERR_TOO_BIG;
        }
    }

    /* ---- SSRC ---- */
    {
        const char *psz_msid = (NULL != pst_params->psz_msid)
                                   ? pst_params->psz_msid
                                   : "cam0";

        if (0 != append_line(psz_out, u32_cap, &u32_used,
                             "a=ssrc:%u cname:%s\r\n", pst_params->u32_ssrc,
                             (NULL != pst_params->psz_cname)
                                 ? pst_params->psz_cname
                                 : "rv1126b"))
        {
            return SDP_ERR_TOO_BIG;
        }

        /* ★ a=ssrc:<n> msid:<stream> <track> —— Chrome 靠这个把流关联到
         *   一个 MediaStreamTrack。缺了它 Chrome 可能建不出 track
         *   （连接成功但界面上什么都没有）。 */
        if (0 != append_line(psz_out, u32_cap, &u32_used,
                             "a=ssrc:%u msid:%s %s\r\n", pst_params->u32_ssrc,
                             psz_msid, psz_msid))
        {
            return SDP_ERR_TOO_BIG;
        }
    }

    /* ================================================================
     * ★★★ 关卡 10：candidate 位置取决于"哪个段是第一个"
     *
     * ⚠️⚠️ 这一段是本次排障的核心，务必理解：
     *
     *   RFC 8843 §7.3.3：`a=group:BUNDLE <mid1> <mid2>` 里
     *   **第一个 mid** 标识的媒体段是 **bundle transport 的宿主**。
     *   ICE 的 candidate 属于这个 transport ——
     *   所以浏览器**只读第一个段里的 candidate**。
     *
     *   → 因此它必须写在"第一个段"里：
     *        audio 启用时 → 第一个段是 audio（本 answer 把 audio 放前面）
     *        audio 关闭时 → 第一个段是 video（就是这里）
     *
     * ---- 实测症状（candidate 写在错误段时）----
     *   · 浏览器 `iceConnectionState` 永远停在 **`new`**
     *     （连 `checking` 都不进）
     *   · `bytesReceived = 0`
     *   · ★ 设备端 `recv_total = 0`（一个包都收不到）
     *   · 而 answer 生成成功、setRemoteDescription 也成功
     *   → ⚠️ 极易误判为"网络问题"或"mDNS 问题"
     *
     *   ★ 单一变量对照（实测，把同一个 answer 的文本机械搬移）：
     *       candidate 在 video 段 → ice=new        bytes=0
     *       candidate 在 audio 段 → ice=connected  bytes=831197
     *
     * ---- 为什么原来没这个问题 ----
     *   关卡 9 只有 video 段 → "第一个"就是 video，
     *   而 candidate 写在函数末尾恰好落在 video 段里 —— **巧合正确**。
     *   ★ 加了 audio 段（放前面）后，这个巧合被打破。
     *
     * ★★ 教训：**凡是与"某一段"绑定的字段，都要显式写在那一段的
     *    代码块里**；依赖"写在末尾所以自然落在最后一段"是脆弱的，
     *    结构一变就静默失效。
     * ================================================================ */
    if (0 == pst_params->b_enable_audio)
    {
        if (SDP_OK != append_candidates(psz_out, u32_cap, &u32_used,
                                        pst_params))
        {
            return SDP_ERR_TOO_BIG;
        }
    }

    /* ================================================================
     * ⚠️ 关卡 10：candidate 与 end-of-candidates 已【搬走】——
     *    现在写在【第一个媒体段（audio）】里。
     *
     * ★ 为什么会搬到那里（这是一个只有加多段才暴露的隐藏假设）：
     *    `a=group:BUNDLE <mid1> <mid2>` 的第一个 mid 标识的是
     *    bundle transport 的宿主段，浏览器只认那一段里的 candidate。
     *
     *    ⚠️ 原来的代码把 candidate 写在函数末尾，语义上是
     *       "最后一个 m= 段结束之后" ——
     *       当只有 video 段时，它恰好落在 video 段里（正确）；
     *       加了 audio 段后，它就落到了 video 段（错误）。
     *
     *   ★ 实测症状：`iceConnectionState` 永远停在 `new`，
     *     浏览器 bytesReceived=0，设备端 recv_total=0。
     *     ⚠️ 而 answer 生成成功、setRemoteDescription 也成功 ——
     *        极易误判为网络/mDNS 问题。
     *
     * ★ 教训（值得记住）：**"写在末尾"这种依赖位置巧合的写法，
     *    在结构变化时会静默失效**。凡是与"某一段"绑定的字段，
     *    都应该显式写在那一段的代码块里。
     * ================================================================ */

    return SDP_OK;
}

/* ============================ 调试输出 ============================ */

void sdp_dump_offer(const sdp_offer_t *pst_offer)
{
    uint32_t u32_i;

    if (NULL == pst_offer)
    {
        return;
    }

    (void)printf("================ SDP offer 解析结果 ================\n");
    (void)printf("ICE ufrag   : %s\n", pst_offer->asz_ice_ufrag);
    (void)printf("ICE pwd     : %s (%u 字符)\n", pst_offer->asz_ice_pwd,
                 (unsigned)strlen(pst_offer->asz_ice_pwd));
    (void)printf("指纹算法    : %s\n", pst_offer->asz_fingerprint_alg);
    (void)printf("指纹值      : %s\n", pst_offer->asz_fingerprint);
    (void)printf("setup       : %s\n", pst_offer->asz_setup);
    (void)printf("\n");
    (void)printf("有 video 段 : %s\n", (0 != pst_offer->b_has_video) ? "是" : "否");
    (void)printf("媒体协议    : %s\n", pst_offer->asz_media_proto);
    (void)printf("编码        : %s\n", pst_offer->asz_encoding);
    (void)printf("payload type: %u  ★（建 RTP 包要用这个）\n",
                 (unsigned)pst_offer->u8_payload_type);
    if (0u != pst_offer->u8_payload_type_rtx)
    {
        (void)printf("  rtx PT    : %u\n",
                     (unsigned)pst_offer->u8_payload_type_rtx);
    }
    (void)printf("时钟频率    : %u\n", (unsigned)pst_offer->u32_clock_rate);
    (void)printf("\n");
    (void)printf("packetization-mode    : %u\n",
                 (unsigned)pst_offer->u32_packetization_mode);
    (void)printf("level-asymmetry       : %d\n",
                 (int)pst_offer->b_level_asymmetry_allowed);
    (void)printf("offer 声明 profile    : %s  ★（实测这个值是假的：42e01f，"
                 "真实是 640028）\n",
                 pst_offer->asz_profile_level_id);
    (void)printf("\n");
    (void)printf("★ 对端媒体 SSRC       : %u  （建接收会话要用）\n",
                 pst_offer->u32_ssrc);
    (void)printf("  对端 RTX SSRC       : %u\n", pst_offer->u32_ssrc_rtx);
    (void)printf("  cname               : %s\n", pst_offer->asz_cname);
    (void)printf("rtcp-mux              : %s\n",
                 (0 != pst_offer->b_rtcp_mux) ? "是" : "否");
    (void)printf("\n");
    (void)printf("对端候选地址 %u 个：\n",
                 (unsigned)pst_offer->u32_candidate_count);
    for (u32_i = 0; u32_i < pst_offer->u32_candidate_count; u32_i++)
    {
        const sdp_candidate_t *pst_c = &pst_offer->ast_candidates[u32_i];

        (void)printf("  [%u] %s:%u  typ=%s  proto=%s  comp=%u  prio=%u",
                     (unsigned)u32_i, pst_c->asz_ip, (unsigned)pst_c->u16_port,
                     pst_c->asz_type, pst_c->asz_transport,
                     (unsigned)pst_c->u32_component_id,
                     (unsigned)pst_c->u32_priority);

        if ('\0' != pst_c->asz_raddr[0])
        {
            (void)printf("  raddr=%s:%u", pst_c->asz_raddr,
                         (unsigned)pst_c->u16_rport);
        }

        (void)printf("  %s\n", sdp_is_usable_candidate_ip(pst_c->asz_ip)
                                   ? "✅ 可用"
                                   : "❌ 会被过滤");
    }
    (void)printf("====================================================\n");
    (void)fflush(stdout);
}

const char *sdp_strerror(int32_t s32_ret)
{
    switch (s32_ret)
    {
    case SDP_OK:
        return "ok";
    case SDP_ERR_PARAM:
        return "参数错误（NULL / 容量不足 / ICE 凭据太短 / SSRC=0）";
    case SDP_ERR_PARSE:
        return "SDP 格式不对或缺少必需字段（ufrag/pwd/fingerprint）";
    case SDP_ERR_NO_VIDEO:
        return "SDP 里没有 m=video 段";
    case SDP_ERR_NO_H264:
        return "SDP 里没有 H.264 payload type";
    case SDP_ERR_TOO_BIG:
        return "输出缓冲不够 / 输入 SDP 过大";
    default:
        return "unknown";
    }
}
