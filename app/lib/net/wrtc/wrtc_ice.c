/**
 * @file    wrtc_ice.c
 * @brief   STUN / TURN 配置的实现
 * @author  oysh
 * @date    2026-11-01
 *
 * 设计与三个坑的说明见 wrtc_ice.h。
 */

#define _GNU_SOURCE

#include "lib/net/wrtc/wrtc_ice.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "lib/log/cam_log.h"

/** URL 缓冲上限
 *  ★ GStreamer 的 `turn://timestamp:user:pass@host:port` 形式（临时凭证）
 *    会比较长（base64 后的密码）。256 对常规场景足够，超了会被截断**报错**
 *    而不是静默截断（截断后的 URL 会解析失败且原因难查）。*/
#define WRTC_ICE_URL_MAX        (256)

/**
 * @brief 判断 host 部分是不是一个 IPv4/IPv6 字面量
 *
 * @return 1 = 是 IP；0 = 是域名（需要 DNS）
 *
 * ★ 为什么要判这个：板子没有 `/etc/resolv.conf`（实测），
 *   填域名会 getaddrinfo 失败 → **没有任何 candidate 报错**，
 *   只是少了 srflx。这种"配了却静默失效"最难查。
 */
static int32_t ice_host_is_ip(const char *psz_host, size_t sz_len)
{
    size_t  i;
    int32_t dots = 0;
    int32_t digits = 0;

    if ((NULL == psz_host) || (0u == sz_len))
    {
        return 0;
    }

    /* IPv6 字面量：含 ':' 且被 [] 包住，或者裸的多冒号 */
    {
        int32_t colons = 0;
        for (i = 0u; i < sz_len; i++)
        {
            if (':' == psz_host[i]) { colons++; }
        }
        if (colons >= 2)
        {
            return 1;       /* 当作 IPv6 */
        }
    }

    /* IPv4：只允许数字和点 */
    for (i = 0u; i < sz_len; i++)
    {
        if ('.' == psz_host[i])
        {
            dots++;
        }
        else if ((psz_host[i] >= '0') && (psz_host[i] <= '9'))
        {
            digits++;
        }
        else
        {
            return 0;       /* 出现字母/连字符 ⇒ 域名 */
        }
    }

    return ((3 == dots) && (digits > 0)) ? 1 : 0;
}

/**
 * @brief 从 URL 里取出 host 部分（跳过 scheme、userinfo、端口）
 *
 * @param psz_url   完整 URL
 * @param psz_out   出参
 * @param u32_cap   出参容量
 * @return 0 = 成功；-1 = 无法提取
 *
 * ★ 手写解析而不是 `g_uri_parse()`：
 *   这里的输入格式很窄（我们自己拼的 URL），而且要在**不依赖 GLib 错误
 *   处理**的情况下给出明确失败；用 g_uri 反而要多引一层。
 */
static int32_t ice_url_extract_host(const char *psz_url,
                                    char *psz_out, uint32_t u32_cap)
{
    const char *p = psz_url;
    const char *p_start;
    size_t      sz_len;

    if ((NULL == psz_url) || (NULL == psz_out) || (u32_cap < 2u))
    {
        return -1;
    }

    /* 跳过 scheme:// */
    {
        const char *p_scheme_end = strstr(p, "://");
        if (NULL != p_scheme_end)
        {
            p = p_scheme_end + 3;
        }
    }

    /* 跳过 userinfo@ */
    {
        const char *p_at = strchr(p, '@');
        const char *p_slash = strchr(p, '/');
        if ((NULL != p_at) && ((NULL == p_slash) || (p_at < p_slash)))
        {
            p = p_at + 1;
        }
    }

    /* IPv6 的 [::1]:port */
    if ('[' == *p)
    {
        p_start = p + 1;
        {
            const char *p_close = strchr(p_start, ']');
            if (NULL == p_close)
            {
                return -1;
            }
            sz_len = (size_t)(p_close - p_start);
        }
    }
    else
    {
        const char *p_end;

        p_start = p;
        p_end   = p;
        while ((('\0' != *p_end) && (':' != *p_end) && ('/' != *p_end)))
        {
            p_end++;
        }
        sz_len = (size_t)(p_end - p_start);
    }

    if ((0u == sz_len) || (sz_len >= (size_t)u32_cap))
    {
        return -1;
    }

    (void)memcpy(psz_out, p_start, sz_len);
    psz_out[sz_len] = '\0';

    return 0;
}

/**
 * @brief 把配置里的 URL 规范化成 GStreamer 接受的格式
 *
 * @param psz_in    用户填的值（可省略 scheme）
 * @param psz_out   出参
 * @param u32_cap   出参容量
 * @param psz_scheme 期望的 scheme（"stun" / "turn"）
 * @return 0 = 成功；-1 = 太长 / 非法
 *
 * ★ 允许省略 scheme 的理由：命令行里让用户写 `stun://` 很容易漏，
 *   而漏了之后 GStreamer 会直接拒绝（返回 FALSE 或 GObject warning），
 *   现象是"配了没生效"。这里帮用户补上，失败也能给出明确原因。
 */
static int32_t ice_url_normalize(const char *psz_in, char *psz_out,
                                 uint32_t u32_cap, const char *psz_scheme)
{
    int32_t s32_n;

    if ((NULL == psz_in) || ('\0' == psz_in[0]))
    {
        return -1;
    }

    if (NULL != strstr(psz_in, "://"))
    {
        s32_n = snprintf(psz_out, u32_cap, "%s", psz_in);
    }
    else
    {
        s32_n = snprintf(psz_out, u32_cap, "%s://%s", psz_scheme, psz_in);
    }

    /* ★ 必须检查返回值：截断后的 URL 会解析失败，
     *   而报错信息只会说"格式不对"，看不出是"太长了"。*/
    if ((s32_n < 0) || ((uint32_t)s32_n >= u32_cap))
    {
        return -1;
    }

    return 0;
}

/**
 * @brief 把 URL 里的密码替换成 `***`（日志用）
 *
 * @param psz_url    原始 URL
 * @param psz_out    出参
 * @param u32_cap    出参容量
 *
 * ★★ **绝对不能直接打印 TURN URL**：
 *    `turn://user:s3cret@host:3478` 里的密码是明文，一旦进日志就泄漏了。
 *    而日志经常被整份发给别人排查（本项目的 `docs/问题排查记录.md`
 *    就是靠贴日志工作的）。
 *
 * ★ 做法：找到 `user:pass@`，保留 username，把 pass 换成 `***`。
 *   用户名保留是为了排查"是不是账号配错了"。
 */
static void ice_url_mask(const char *psz_url, char *psz_out, uint32_t u32_cap)
{
    const char *p_scheme_end;
    const char *p_at;
    const char *p_colon;

    if ((NULL == psz_url) || (NULL == psz_out) || (u32_cap < 4u))
    {
        return;
    }

    p_scheme_end = strstr(psz_url, "://");
    if (NULL == p_scheme_end)
    {
        (void)snprintf(psz_out, u32_cap, "%s", psz_url);
        return;
    }
    p_scheme_end += 3;

    p_at = strchr(p_scheme_end, '@');
    if (NULL == p_at)
    {
        /* 没有 userinfo（例如 stun://host:port）⇒ 原样输出 */
        (void)snprintf(psz_out, u32_cap, "%s", psz_url);
        return;
    }

    p_colon = memchr(p_scheme_end, ':', (size_t)(p_at - p_scheme_end));
    if (NULL == p_colon)
    {
        /* 有 @ 但没有密码部分 */
        (void)snprintf(psz_out, u32_cap, "%s", psz_url);
        return;
    }

    /* scheme://user : *** @rest */
    (void)snprintf(psz_out, u32_cap, "%.*s:***%s",
                   (int32_t)(p_colon - psz_url), psz_url, p_at);

    return;
}

/**
 * @brief 检查板上有没有可用的 DNS 解析配置
 *
 * @return 1 = 有（/etc/resolv.conf 存在且含 nameserver）；0 = 没有
 *
 * ★ 这是实测踩到的：本板 `/etc/resolv.conf` **不存在**，
 *   于是 `stun://stun.l.google.com:3478` 会静默失败。
 *   宁可启动时吵一次，也不要让人对着"配了没生效"查半天。
 */
static int32_t ice_dns_available(void)
{
    FILE *p_file;
    char  ac_buf[256];
    int32_t b_has_ns = 0;

    p_file = fopen("/etc/resolv.conf", "r");
    if (NULL == p_file)
    {
        return 0;
    }

    while (NULL != fgets(ac_buf, (int)sizeof(ac_buf), p_file))
    {
        if (0 == strncmp(ac_buf, "nameserver", 10u))
        {
            b_has_ns = 1;
            break;
        }
    }

    (void)fclose(p_file);

    return b_has_ns;
}

/**
 * @brief 从 STUN/TURN URL 里取端口
 *
 * @return 端口号；没写端口时返回默认值（STUN/TURN 都是 3478）
 *
 * ★ 默认 3478 是 RFC 5389 (STUN) 与 RFC 5766 (TURN) 的注册端口。
 *   用户省略端口时必须按这个算，否则"同地址同端口"的冗余判断会漏掉
 *   最常见的那种写法：`stun://1.2.3.4` 与 `turn://u:p@1.2.3.4`。
 */
static int32_t ice_url_extract_port(const char *psz_url)
{
    const char *p;
    const char *p_colon = NULL;
    int32_t     s32_port = 0;
    int32_t     b_v6    = 0;

    if (NULL == psz_url)
    {
        return 3478;
    }

    p = strstr(psz_url, "://");
    p = (NULL != p) ? (p + 3) : psz_url;

    /* 跳过 userinfo@ */
    {
        const char *p_at = strchr(p, '@');
        const char *p_slash = strchr(p, '/');
        if ((NULL != p_at) && ((NULL == p_slash) || (p_at < p_slash)))
        {
            p = p_at + 1;
        }
    }

    /* IPv6：[::1]:3478 —— 只有 ']' 之后的冒号才是端口分隔符 */
    if ('[' == *p)
    {
        const char *p_close = strchr(p, ']');
        if (NULL == p_close)
        {
            return 3478;
        }
        b_v6 = 1;
        p = p_close + 1;
    }

    for (; ('\0' != *p) && ('/' != *p) && ('?' != *p); p++)
    {
        if (':' == *p)
        {
            p_colon = p + 1;
        }
    }

    if ((NULL == p_colon) || ('\0' == *p_colon))
    {
        /* ★ 没写端口：IPv6 也没写时默认 3478；
         *   IPv4 没写同样默认 3478。b_v6 只用于可读性，行为一致。*/
        (void)b_v6;
        return 3478;
    }

    while (('\0' != *p_colon) && ('/' != *p_colon) && ('?' != *p_colon))
    {
        if ((*p_colon < '0') || (*p_colon > '9'))
        {
            return 3478;                /* 非数字，交给上层报格式错 */
        }
        s32_port = (s32_port * 10) + (int32_t)(*p_colon - '0');
        p_colon++;
    }

    return (0 < s32_port) ? s32_port : 3478;
}

/**
 * @brief 启动期检查配置是否"看起来能用"
 *
 * 见 wrtc_ice.h 的说明。这里只做**静态可判断**的检查，
 * 真正能不能连要到板端实测。
 */
int32_t wrtc_ice_check_cfg(const wrtc_bridge_cfg_t *pst_cfg)
{
    int32_t b_need_dns = 0;
    char    asz_host[128];
    char    asz_url[WRTC_ICE_URL_MAX];
    char    asz_stun_host[128] = { 0 };
    char    asz_turn_host[128] = { 0 };
    int32_t s32_stun_port = 0;
    int32_t s32_turn_port = 0;
    int32_t b_has_stun = 0;
    int32_t b_has_turn = 0;
    int32_t s32_problems = 0;

    if (NULL == pst_cfg)
    {
        return -1;
    }

    /* ---- STUN ---- */
    if ((NULL != pst_cfg->psz_stun_server) &&
        ('\0' != pst_cfg->psz_stun_server[0]))
    {
        char asz_masked[WRTC_ICE_URL_MAX];

        if (0 != ice_url_normalize(pst_cfg->psz_stun_server, asz_url,
                                   sizeof(asz_url), "stun"))
        {
            CAM_LOG_ERR("[wrtc] !! STUN URL too long or invalid");
            s32_problems++;
        }
        else
        {
            ice_url_mask(asz_url, asz_masked, sizeof(asz_masked));
            CAM_LOG("[wrtc] STUN: %s", asz_masked);
            b_has_stun = 1;

            if ((0 == ice_url_extract_host(asz_url, asz_host,
                                           sizeof(asz_host))) &&
                (0 == ice_host_is_ip(asz_host, strlen(asz_host))))
            {
                b_need_dns = 1;
            }
            (void)snprintf(asz_stun_host, sizeof(asz_stun_host), "%s",
                           asz_host);
            s32_stun_port = ice_url_extract_port(asz_url);
        }
    }

    /* ---- TURN ---- */
    if ((NULL != pst_cfg->psz_turn_server) &&
        ('\0' != pst_cfg->psz_turn_server[0]))
    {
        char asz_masked[WRTC_ICE_URL_MAX];

        if (0 != ice_url_normalize(pst_cfg->psz_turn_server, asz_url,
                                   sizeof(asz_url), "turn"))
        {
            CAM_LOG_ERR("[wrtc] !! TURN URL too long or invalid");
            s32_problems++;
        }
        else
        {
            ice_url_mask(asz_url, asz_masked, sizeof(asz_masked));
            CAM_LOG("[wrtc] TURN: %s (password masked)", asz_masked);
            b_has_turn = 1;
            (void)ice_url_extract_host(asz_url, asz_turn_host,
                                       sizeof(asz_turn_host));
            s32_turn_port = ice_url_extract_port(asz_url);

            /* ★ TURN 没有 userinfo 通常意味着服务器不需要认证，
             *   但也可能是**忘了写** —— 提一句，不阻断。*/
            if (NULL == strchr(asz_url, '@'))
            {
                CAM_LOG("[wrtc]   note: TURN URL has no user:pass@ "
                        "-- fine only if the server allows anonymous");
            }

            if ((0 == ice_url_extract_host(asz_url, asz_host,
                                           sizeof(asz_host))) &&
                (0 == ice_host_is_ip(asz_host, strlen(asz_host))))
            {
                b_need_dns = 1;
            }
        }
    }

    /* ---- relay-only 与 TURN 的自相矛盾 ---- */
    if (0 != pst_cfg->b_ice_relay_only)
    {
        if ((NULL == pst_cfg->psz_turn_server) ||
            ('\0' == pst_cfg->psz_turn_server[0]))
        {
            CAM_LOG_ERR("[wrtc] !! ice-relay-only=ON but no TURN configured");
            CAM_LOG("[wrtc]    => would produce ZERO candidates and never connect");
            CAM_LOG("[wrtc]    => will fall back to 'all' policy");
            s32_problems++;
        }
        else
        {
            CAM_LOG("[wrtc] ICE policy: RELAY-only "
                    "(media MUST go through TURN -- good for verifying TURN)");
        }
    }

    /* ---- STUN 与 TURN 指向同一服务器：冗余，且**大幅拖慢**协商 ----
     *
     * ★★ 这是一个实测出来的 12 倍性能差，必须警告。
     *
     *    TURN 服务器（coturn 等）**本身就会响应 STUN Binding Request**，
     *    所以 `--webrtc-turn turn://...:3478` 一个就够了，
     *    srflx 候选照样能拿到（实测 `{host:9, srflx:3, relay:1}` 完全一致）。
     *
     *    但若同时再配 `--webrtc-stun stun://同一地址:同一端口`，
     *    libnice 会对**同一个 socket 地址**发起两套独立的 STUN 事务，
     *    其中一套要等完 STUN 重传退避（250+500+1000+2000ms 累计），
     *    ICE gathering 因此卡到 ~2.2 秒。
     *
     *    实测（RV1126B + GStreamer 1.24.13 + coturn 4.5.2）：
     *        STUN + TURN : 2187 / 2237 / 2564 ms   candidates {host:9, srflx:3, relay:1}
     *        只 TURN     :  163 /  165 /  183 / 199 ms   candidates {host:9, srflx:3, relay:1}
     *
     *    ⇒ 候选一模一样，耗时差 12 倍。用户侧感受就是"点了开始要等好几秒才出画面"。
     */
    if ((0 != b_has_stun) && (0 != b_has_turn) &&
        (0 == strcmp(asz_stun_host, asz_turn_host)) &&
        (s32_stun_port == s32_turn_port))
    {
        CAM_LOG_ERR("[wrtc] !! STUN and TURN point to the SAME %s:%d",
                asz_stun_host, s32_stun_port);
        CAM_LOG("[wrtc]    => redundant: TURN servers also answer STUN,");
        CAM_LOG("[wrtc]       so srflx candidates are produced either way.");
        CAM_LOG("[wrtc]    => keeping both costs ~2s of extra ICE gathering");
        CAM_LOG("[wrtc]       (measured 2.2s vs 0.17s, same candidate set).");
        CAM_LOG("[wrtc]    Fix: drop --webrtc-stun, keep only --webrtc-turn.");
        s32_problems++;
    }

    /* ---- DNS 依赖 ---- */
    if (0 != b_need_dns)
    {
        if (0 == ice_dns_available())
        {
            CAM_LOG_ERR("[wrtc] !! STUN/TURN uses a HOSTNAME but this board has no");
            CAM_LOG("[wrtc]    /etc/resolv.conf  => DNS resolution will FAIL,");
            CAM_LOG("[wrtc]    and you will silently get NO srflx/relay candidate.");
            CAM_LOG("[wrtc]    Fix: use an IP address in --webrtc-stun/--webrtc-turn,");
            CAM_LOG("[wrtc]    or provide /etc/resolv.conf with a nameserver.");
            s32_problems++;
        }
    }

    if (0 == s32_problems)
    {
        CAM_LOG("[wrtc] ICE config: OK (local/LAN mode if nothing above)");
    }

    return (0 == s32_problems) ? 0 : -1;
}

/**
 * @brief 把 STUN/TURN 应用到单个 webrtcbin
 *
 * ⚠️ 每个会话都要调（webrtcbin 是每会话实例）。
 */
int32_t wrtc_ice_configure(GstElement *pst_webrtc,
                           const wrtc_bridge_cfg_t *pst_cfg)
{
    char    asz_url[WRTC_ICE_URL_MAX];
    char    asz_masked[WRTC_ICE_URL_MAX];
    int32_t b_have_stun;
    int32_t b_have_turn;

    if ((NULL == pst_webrtc) || (NULL == pst_cfg))
    {
        return -1;
    }

    b_have_stun = ((NULL != pst_cfg->psz_stun_server) &&
                   ('\0' != pst_cfg->psz_stun_server[0])) ? 1 : 0;
    b_have_turn = ((NULL != pst_cfg->psz_turn_server) &&
                   ('\0' != pst_cfg->psz_turn_server[0])) ? 1 : 0;

    /* ---- 完全没配：局域网直连模式（保持历史行为，一个字都不改）---- */
    if ((0 == b_have_stun) && (0 == b_have_turn))
    {
        if (0 != pst_cfg->b_ice_relay_only)
        {
            CAM_LOG_ERR("[wrtc] !! relay-only requested but no TURN *and* no STUN");
            CAM_LOG("[wrtc]    => ignored, keeping ice-transport-policy=all");
        }
        return 0;
    }

    /* ---- STUN ---- */
    if (0 != b_have_stun)
    {
        if (0 != ice_url_normalize(pst_cfg->psz_stun_server, asz_url,
                                   sizeof(asz_url), "stun"))
        {
            CAM_LOG_ERR("[wrtc] !! STUN URL invalid/too long, skipped");
        }
        else
        {
            /* ★ GStreamer 1.22+ 里 `stun-server` 与 `ice-transport-policy`
             *   是两件事：默认 policy=all 时设了就会用，无需额外开关。
             *   实测本板：Default: 0, "all"。*/
            g_object_set(pst_webrtc, "stun-server", asz_url, NULL);
            ice_url_mask(asz_url, asz_masked, sizeof(asz_masked));
            CAM_LOG("[wrtc] ICE: stun-server = %s", asz_masked);
        }
    }

    /* ---- TURN ---- */
    if (0 != b_have_turn)
    {
        if (0 != ice_url_normalize(pst_cfg->psz_turn_server, asz_url,
                                   sizeof(asz_url), "turn"))
        {
            CAM_LOG_ERR("[wrtc] !! TURN URL invalid/too long, skipped");
            b_have_turn = 0;
        }
        else
        {
            gboolean b_ret = FALSE;

            /* ★ 用 action signal `add-turn-server` 而不是 `turn-server` 属性：
             *   属性只能设一个，信号可以加多个，且返回 gboolean
             *   （格式错会返回 FALSE —— 这比属性的静默失败好排查得多）。
             *   ⚠️ 这个信号的返回值**必须**检查：
             *      返回 FALSE 时 TURN 根本没生效，而 ICE 仍会继续
             *      （只是永远拿不到 relay candidate）。*/
            g_signal_emit_by_name(pst_webrtc, "add-turn-server", asz_url,
                                  &b_ret);

            ice_url_mask(asz_url, asz_masked, sizeof(asz_masked));
            if (0 != b_ret)
            {
                CAM_LOG("[wrtc] ICE: turn-server added = %s (password masked)",
                        asz_masked);
            }
            else
            {
                CAM_LOG_ERR("[wrtc] !! add-turn-server REJECTED: %s", asz_masked);
                CAM_LOG("[wrtc]    check the turn:// URL format;"
                        " special chars in password must be URL-escaped");
                b_have_turn = 0;
            }
        }
    }

    /* ---- ICE 传输策略 ----
     *
     * ★★ relay 只有"有 TURN"时才有意义。
     *    配成 relay 却没有 TURN ⇒ libnice 一个 candidate 都产不出来 ⇒
     *    **永远连不上**（连局域网内都不行）。
     *    这是最容易让人查错方向的配置错误，所以这里主动兜住。*/
    if (0 != pst_cfg->b_ice_relay_only)
    {
        if (0 != b_have_turn)
        {
            /* GstWebRTCICETransportPolicy: 0=all, 1=relay */
            g_object_set(pst_webrtc, "ice-transport-policy", 1, NULL);
            CAM_LOG("[wrtc] ICE: policy = relay-only (TURN mandatory)");
        }
        else
        {
            g_object_set(pst_webrtc, "ice-transport-policy", 0, NULL);
            CAM_LOG("[wrtc] ICE: relay-only ignored (no working TURN),"
                    " policy = all");
        }
    }
    else
    {
        /* 显式置 all：防止上一处误设为 relay 后残留
         * （本函数每次会话都调，显式赋值最省心）。*/
        g_object_set(pst_webrtc, "ice-transport-policy", 0, NULL);
    }

    return 0;
}
