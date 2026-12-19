/**
 * @file    test_wrtc_sdp.c
 * @brief   SDP 媒体定位单元测试（★ 宿主机可跑，无 GStreamer）
 * @author  oysh
 * @date    2026-11-01
 *
 * 运行：
 *   sh tools/run_unit_tests.sh sdp
 *
 * ★ 本测试抓到的第一个真问题（已在实现里修掉）：
 *
 *   原实现对每个匹配的 `a=rtpmap:` 都覆盖 `*pu32_pt`，**没有
 *   "找到第一条就停"的短路** ⇒ 同一个媒体段里如果有多个同名编码，
 *   **最后一条**生效。
 *
 *   而真实 Chrome offer 的 video 段里有 **10 条 H264/90000**：
 *       103 (pkt=1, 42001f)   ← 浏览器最优先，也是 answer 里协商的
 *       107 (pkt=0, 42001f)
 *       109 (pkt=1, 42e01f)
 *       115 (pkt=0, 42e01f)
 *       117 (pkt=1, 4d001f)
 *        39 (pkt=0, 4d001f)
 *        41 (pkt=1, f4001f)
 *        43 (pkt=0, f4001f)
 *       119 (pkt=1, 64001f)
 *       121 (pkt=0, 64001f)   ← 原实现选中它（最后一条）
 *
 *   实测证据（修复前，用 docs/webrtc-sdp-抓包/offer.sdp）：
 *       orig(video,H264) -> mline=1 pt=121
 *       orig(audio,opus) -> mline=0 pt=111
 *   而设备实际发出的 answer 是：
 *       m=video 9 UDP/TLS/RTP/SAVPF 103
 *       a=rtpmap:103 H264/90000
 *
 *   ⇒ rtph264pay 被设成 pt=121，但线上协商的是 103。
 *     现在没炸是因为 webrtcbin 在 caps 协商时又把它掰回 103 ——
 *     属于"依赖下游纠错"，不可靠也没人保证。
 *
 *   修法：匹配到第一条就停（`0 == b_found` 短路）。
 *         依据是 RFC 3264 —— SDP 里 payload type 的排列顺序
 *         就是发起方的偏好顺序，第一条 = 对方最想用的。
 */

#include "lib/net/wrtc/wrtc_sdp.h"

/* TWCC 扩展 URI（测试夹具用；与 wrrtc_internal.h 的 WRTC_TWCC_EXT_URI 同值）*/
#define TWCC_URI \
    "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"

#include "offer_fixture.h"

#include <stdio.h>
#include <string.h>

/* ================================================================
 * 测试框架（与项目其它单测一致）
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
 * ① 真实 offer：m-line 定位
 * ================================================================ */

static void test_real_offer_mline(void)
{
    uint32_t u32_ml = 0xFFFFu;
    uint32_t u32_pt = 0xFFFFu;

    printf("\n\033[36m① 真实 offer：m-line 下标\033[0m\n");

    /* ---- video ---- */
    CHECK(0 == wrtc_sdp_find_media(g_psz_offer_sdp, "video", "H264",
                                   &u32_ml, &u32_pt),
          "video/H264 → 返回 0（找到了）");
    CHECK(1u == u32_ml,
          "★★ video 的 m-line = 1（不是 0 —— audio 才在首位）");

    /* ---- audio ---- */
    u32_ml = 0xFFFFu;
    u32_pt = 0xFFFFu;
    CHECK(0 == wrtc_sdp_find_media(g_psz_offer_sdp, "audio", "opus",
                                   &u32_ml, &u32_pt),
          "audio/opus → 返回 0");
    CHECK(0u == u32_ml, "audio 的 m-line = 0");
    CHECK(111u == u32_pt, "★ audio 的 PT = 111（与设备 answer 一致）");
}

/* ================================================================
 * ② 真实 offer：多条 H264 时的 PT 选择（本测试的核心）
 * ================================================================ */

static void test_real_offer_pt(void)
{
    uint32_t u32_ml = 0u;
    uint32_t u32_pt = 0u;

    printf("\n\033[36m② 真实 offer：10 条 H264 里选哪条\033[0m\n");

    CHECK(0 == wrtc_sdp_find_media(g_psz_offer_sdp, "video", "H264",
                                   &u32_ml, &u32_pt),
          "video/H264 → 找到");

    CHECK(103u == u32_pt,
          "★★ PT = 103（第一条 H264 = 浏览器最优先）");
    CHECK(121u != u32_pt,
          "★★ PT ≠ 121（最后一条 —— 修复前的错误返回值）");

    /* ★ 交叉验证：这条断言把"SDP 解析结果"与"设备真实 answer"绑定。
     *   两个证据来自**不同来源**（一个是浏览器发的，一个是设备发的），
     *   它们必须指向同一个 PT —— 否则 rtph264pay 发的包浏览器会丢弃。*/
    CHECK(103u == u32_pt,
          "★★ 与设备 answer 的 m=video ... 103 一致");

    /* ---- 大小写不敏感 ---- */
    u32_pt = 0u;
    CHECK(0 == wrtc_sdp_find_media(g_psz_offer_sdp, "video", "h264",
                                   &u32_ml, &u32_pt),
          "编码名小写 \"h264\" 也能找到");
    CHECK(103u == u32_pt, "小写编码名 → 同样返回 PT 103");

    u32_ml = 0u;
    u32_pt = 0u;
    CHECK(0 == wrtc_sdp_find_media(g_psz_offer_sdp, "audio", "OPUS",
                                   &u32_ml, &u32_pt),
          "编码名大写 \"OPUS\" 也能找到");

    /* ---- ★ 本 offer 里【确实有】H265（PT 49 与 51）----
     * 实测枚举（grep a=rtpmap 得到）：
     *   rtx×20  H264×10  VP9×4  H265×2  AV1×2  red×2
     *   VP8×1  PCMU  PCMA  opus  G722  CN  telephone-event×2
     *   ulpfec  flexfec-03
     * ⇒ 项目若切到 H265 模式，这套协商是能成事的（值得知道）。*/
    u32_ml = 0u;
    u32_pt = 0u;
    CHECK(0 == wrtc_sdp_find_media(g_psz_offer_sdp, "video", "H265",
                                   &u32_ml, &u32_pt),
          "★ video/H265 → 找到（H265 模式可用）");
    CHECK(49u == u32_pt, "★ H265 PT = 49（第一条；后面还有 51）");

    /* ---- 真正不存在的编码 ----
     * ⚠️ 不能用 H265 当负向用例：这个 offer 里**真的有** H265。
     *    测试假设写错会得到一个假失败（看起来像代码 bug），
     *    所以负向选一个真实不存在的名字：H266。*/
    u32_ml = 0u;
    u32_pt = 0u;
    CHECK(0 != wrtc_sdp_find_media(g_psz_offer_sdp, "video", "H266",
                                   &u32_ml, &u32_pt),
          "★ 找不存在的 H266 → 返回非 0");
    CHECK(0 != wrtc_sdp_find_media(g_psz_offer_sdp, "text", "H264",
                                   &u32_ml, &u32_pt),
          "找不存在的媒体类型 text → 返回非 0");
}

/* ================================================================
 * ③ m-line 顺序变化（为什么不能硬编码下标）
 * ================================================================ */

static void test_order_variants(void)
{
    /* video 在首位，audio 在次位 —— 与真实 Chrome 相反的顺序 */
    static const char *const psz_video_first =
        "v=0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 packetization-mode=1\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "a=rtpmap:111 opus/48000/2\r\n";

    uint32_t u32_ml = 0xFFFFu;
    uint32_t u32_pt = 0xFFFFu;

    printf("\n\033[36m③ m-line 顺序变化\033[0m\n");

    CHECK(0 == wrtc_sdp_find_media(psz_video_first, "video", "H264",
                                   &u32_ml, &u32_pt),
          "video 在首位 → 找到");
    CHECK(0u == u32_ml, "★★ video 在首位时 m-line = 0（证明不靠硬编码）");
    CHECK(96u == u32_pt, "PT = 96");

    u32_ml = 0xFFFFu;
    CHECK(0 == wrtc_sdp_find_media(psz_video_first, "audio", "opus",
                                   &u32_ml, &u32_pt),
          "audio 在次位 → 找到");
    CHECK(1u == u32_ml, "★★ audio 在次位时 m-line = 1");
}

/* ================================================================
 * ④ 换行符：LF 与 CRLF 都要能解析
 * ================================================================ */

static void test_eol_variants(void)
{
    static const char *const psz_lf =
        "v=0\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\n"
        "a=rtpmap:111 opus/48000/2\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 103\n"
        "a=rtpmap:103 H264/90000\r\n";        /* ★ 混用：最后一行带 CR */

    uint32_t u32_ml = 0xFFFFu;
    uint32_t u32_pt = 0xFFFFu;

    printf("\n\033[36m④ 换行符 LF / CRLF / 混用\033[0m\n");

    CHECK(0 == wrtc_sdp_find_media(psz_lf, "audio", "opus",
                                   &u32_ml, &u32_pt),
          "★ LF 换行也能解析（SDP 规范要求 CRLF，但不该崩溃）");
    CHECK(0u == u32_ml, "LF：audio m-line = 0");
    CHECK(111u == u32_pt, "LF：audio PT = 111");

    u32_ml = 0xFFFFu;
    u32_pt = 0xFFFFu;
    CHECK(0 == wrtc_sdp_find_media(psz_lf, "video", "H264",
                                   &u32_ml, &u32_pt),
          "★ 同一份 SDP 里混用 LF 与 CRLF 也能解析");
    CHECK(1u == u32_ml, "混用：video m-line = 1");
    CHECK(103u == u32_pt, "混用：video PT = 103");
}

/* ================================================================
 * ⑤ 边界与参数校验
 * ================================================================ */

static void test_edges(void)
{
    uint32_t u32_ml = 0u;
    uint32_t u32_pt = 0u;

    printf("\n\033[36m⑤ 边界与参数校验\033[0m\n");

    /* 媒体行存在但该媒体段里没有目标编码 */
    {
        static const char *const psz_no_codec =
            "v=0\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 103\r\n"
            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
            "a=rtpmap:111 opus/48000/2\r\n";

        u32_ml = 0xFFFFu;
        u32_pt = 0xFFFFu;
        CHECK(0 != wrtc_sdp_find_media(psz_no_codec, "video", "H264",
                                       &u32_ml, &u32_pt),
              "★ video 段里没有 rtpmap → 返回非 0（不能返回上一段的结果）");
    }

    /* rtpmap 出现在 m-line 之前（非法但可能出现的畸形输入）*/
    {
        static const char *const psz_rtpmap_before =
            "v=0\r\n"
            "a=rtpmap:103 H264/90000\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 103\r\n";

        u32_ml = 0xFFFFu;
        u32_pt = 0xFFFFu;
        CHECK(0 != wrtc_sdp_find_media(psz_rtpmap_before, "video", "H264",
                                       &u32_ml, &u32_pt),
              "★ m-line 之前的 rtpmap 不算数（返回非 0）");
    }

    /* 空 SDP */
    CHECK(0 != wrtc_sdp_find_media("", "video", "H264", &u32_ml, &u32_pt),
          "空 SDP → 返回非 0");

    /* 参数校验 */
    printf("      （参数校验）\n");
    CHECK(-2 == wrtc_sdp_find_media(NULL, "video", "H264",
                                    &u32_ml, &u32_pt),
          "NULL sdp → -2");
    CHECK(-2 == wrtc_sdp_find_media(g_psz_offer_sdp, NULL, "H264",
                                    &u32_ml, &u32_pt),
          "NULL media → -2");
    CHECK(-2 == wrtc_sdp_find_media(g_psz_offer_sdp, "video", NULL,
                                    &u32_ml, &u32_pt),
          "NULL encoding → -2");
    CHECK(-2 == wrtc_sdp_find_media(g_psz_offer_sdp, "video", "H264",
                                    NULL, &u32_pt),
          "NULL 出参 index → -2");
    CHECK(-2 == wrtc_sdp_find_media(g_psz_offer_sdp, "video", "H264",
                                    &u32_ml, NULL),
          "NULL 出参 pt → -2");
}

/* ================================================================
 * ⑥ 失败时出参不被污染
 * ================================================================ */

static void test_no_partial_write(void)
{
    uint32_t u32_ml = 0xAAAAAAAAu;
    uint32_t u32_pt = 0xBBBBBBBBu;

    printf("\n\033[36m⑥ 失败时出参不被写入\033[0m\n");

    CHECK(0 != wrtc_sdp_find_media(g_psz_offer_sdp, "video", "H266",
                                   &u32_ml, &u32_pt),
          "找不到 → 返回非 0");
    CHECK(0xAAAAAAAAu == u32_ml,
          "★ 失败时 index 出参保持原值（调用方不会读到垃圾）");
    CHECK(0xBBBBBBBBu == u32_pt,
          "★ 失败时 pt 出参保持原值");
}

/* ================================================================
 * ⑦ IPv6 候选过滤（实测：手机 4G 走 IPv6 导致 RTCP 回程全丢）
 * ================================================================ */

/** 一段含 IPv4 host / IPv6 host / IPv4 srflx / IPv6 srflx / relay 的 answer */
static const char *g_psz_answer_mixed =
    "v=0\r\n"
    "o=- 123 2 IN IP4 127.0.0.1\r\n"
    "s=-\r\n"
    "t=0 0\r\n"
    "a=ice-ufrag:abcd\r\n"
    "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
    "c=IN IP4 0.0.0.0\r\n"
    "a=candidate:1 1 UDP 2015363327 192.168.0.158 5000 typ host\r\n"
    "a=candidate:2 1 UDP 2015363327 "
    "2409:8a28:ec5:5972:c4b2:c1ff:febb:9113 34 typ host\r\n"
    "a=candidate:3 1 UDP 1694498815 117.147.107.9 5000 typ srflx "
    "raddr 192.168.0.158 rport 5000\r\n"
    "a=candidate:4 1 UDP 1694498815 2409:8a28:ec5:5972::1 35 typ srflx\r\n"
    "a=candidate:5 1 UDP 505414143 139.196.177.95 49193 typ relay "
    "raddr 192.168.0.158 rport 54423\r\n"
    "a=end-of-candidates\r\n";

static void test_strip_ipv6(void)
{
    char    ac_out[4096];
    int32_t s32_n;

    printf("\n\033[36m⑦ IPv6 候选过滤\033[0m\n");

    s32_n = wrtc_sdp_strip_ipv6_candidates(g_psz_answer_mixed, ac_out,
                                           (uint32_t)sizeof(ac_out));
    CHECK(s32_n > 0, "返回输出长度（>0）");
    CHECK((int32_t)strlen(ac_out) == s32_n, "返回值 = 实际长度");

    /* ---- 该删的必须删干净 ---- */
    CHECK(NULL == strstr(ac_out, "2409:8a28"), "★ 全局 IPv6 host 候选被删");
    CHECK(NULL == strstr(ac_out, "::1 "), "★ IPv6 srflx 候选被删");
    CHECK(NULL == strstr(ac_out, "typ host\r\n"
                                 "a=candidate:2"),
          "IPv6 那两行整行都没了");

    /* ---- 该留的一个都不能少 ---- */
    CHECK(NULL != strstr(ac_out, "192.168.0.158 5000 typ host"),
          "IPv4 host 保留");
    CHECK(NULL != strstr(ac_out, "117.147.107.9 5000 typ srflx"),
          "★ IPv4 srflx 保留（这是恢复 P2P 的关键）");
    CHECK(NULL != strstr(ac_out, "139.196.177.95 49193 typ relay"),
          "★ relay 保留（纯 v6 网络下的兜底）");
    CHECK(NULL != strstr(ac_out, "a=end-of-candidates"),
          "a=end-of-candidates 保留");
    CHECK(NULL != strstr(ac_out, "a=ice-ufrag:abcd"), "非候选行保留");
    CHECK(NULL != strstr(ac_out, "m=video 9"), "m= 行保留");

    /* ---- 逐字节保真：换行必须是 CRLF，不能被重排 ---- */
    CHECK(NULL != strstr(ac_out, "v=0\r\no=- 123 2 IN IP4 127.0.0.1\r\ns=-\r\n"),
          "★ 其余行逐字节原样保留（含 CRLF）");

    /* ---- 行数校验：共 13 行，删 2 行 ⇒ 11 行 ---- */
    {
        int32_t s32_lines = 0;
        const char *p;

        for (p = ac_out; '\0' != *p; p++)
        {
            if ('\n' == *p)
            {
                s32_lines++;
            }
        }
        CHECK(11 == s32_lines, "只剩 11 行（原 13 行 - 2 行 IPv6）");
    }
}

static void test_strip_ipv6_edges(void)
{
    char    ac_out[512];
    int32_t s32_n;

    printf("\n\033[36m⑧ IPv6 过滤边界\033[0m\n");

    /* ---- 控制组①：没有 IPv6 时应该原样输出（长度不变）---- */
    {
        const char *psz_v4only =
            "v=0\r\n"
            "a=candidate:1 1 UDP 100 1.2.3.4 5000 typ host\r\n";

        s32_n = wrtc_sdp_strip_ipv6_candidates(psz_v4only, ac_out,
                                               (uint32_t)sizeof(ac_out));
        CHECK(s32_n == (int32_t)strlen(psz_v4only),
              "★ 控制组：无 IPv6 ⇒ 长度完全不变");
        CHECK(0 == strcmp(ac_out, psz_v4only),
              "★ 控制组：无 IPv6 ⇒ 内容完全不变");
    }

    /* ---- ★ 关键陷阱：`a=candidate:` 里那个冒号不能当成 IPv6 ---- */
    {
        const char *psz_trap =
            "a=candidate:1 1 UDP 100 1.2.3.4 5000 typ host\r\n";

        s32_n = wrtc_sdp_strip_ipv6_candidates(psz_trap, ac_out,
                                               (uint32_t)sizeof(ac_out));
        CHECK((s32_n > 0) && (NULL != strstr(ac_out, "1.2.3.4")),
              "★ 陷阱：foundation 后面的冒号不算 IPv6");
    }

    /* ---- 空输入 ---- */
    s32_n = wrtc_sdp_strip_ipv6_candidates("", ac_out,
                                           (uint32_t)sizeof(ac_out));
    CHECK(0 == s32_n, "空输入 ⇒ 返回 0");

    /* ---- 参数非法 ---- */
    CHECK(-1 == wrtc_sdp_strip_ipv6_candidates(NULL, ac_out, 16u),
          "NULL 输入 ⇒ -1");
    CHECK(-1 == wrtc_sdp_strip_ipv6_candidates("x", NULL, 16u),
          "NULL 输出 ⇒ -1");
    CHECK(-1 == wrtc_sdp_strip_ipv6_candidates("x", ac_out, 0u),
          "容量 0 ⇒ -1");

    /* ---- 放不下 ---- */
    {
        char ac_tiny[8];

        CHECK(-1 == wrtc_sdp_strip_ipv6_candidates(g_psz_answer_mixed,
                                                   ac_tiny,
                                                   (uint32_t)sizeof(ac_tiny)),
              "缓冲不足 ⇒ -1（不越界）");
    }

    /* ---- 畸形候选行（字段不足）不能误删 ---- */
    {
        const char *psz_bad = "a=candidate:1 1 UDP\r\n";

        s32_n = wrtc_sdp_strip_ipv6_candidates(psz_bad, ac_out,
                                               (uint32_t)sizeof(ac_out));
        CHECK((s32_n > 0) && (NULL != strstr(ac_out, "a=candidate:1")),
              "畸形行（字段不足）原样保留，不误删");
    }
}


/* ================================================================
 * extmap id 解析（RFC 8285：answer 必须沿用 offer 的 id）
 *
 * ★ 这组测试是**故障复盘**：2026-11-02 Firefox 连接失败
 *   "Answer changed id for extmap attribute at level 1
 *    (...) from 7 to 3."
 *   根因是我们把 ext id 写死成 3，而 Firefox offer 里用的是 7。
 *   Chrome 宽容所以一直没暴露。
 * ================================================================ */

static void test_extmap_id(void)
{
    static const char *psz_uri =
        "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01";
    uint32_t u32_id = 0u;

    printf("\n[extmap] 从 offer 读取 TWCC 扩展 id\n");

    /* ---- Chrome 风格：三条 m-line，video 在 index 1，TWCC=3 ---- */
    {
        static const char *psz_sdp =
            "v=0\r\n"
            "o=- 1 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
            "a=extmap:1 urn:ietf:params:rtp-hdrext:ssrc-audio-level\r\n"
            "a=extmap:3 " TWCC_URI "\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
            "a=extmap:3 " TWCC_URI "\r\n"
            "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
            "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n";

        u32_id = 0u;
        CHECK((0 == wrtc_sdp_find_extmap_id(psz_sdp, 1u, psz_uri, &u32_id)) &&
              (3u == u32_id),
              "Chrome offer: video(m-line 1) 的 TWCC id = 3");
    }

    /* ---- ★ Firefox 风格：TWCC=7（这是原始故障数据）---- */
    {
        static const char *psz_sdp =
            "v=0\r\n"
            "o=mozilla...THIS_IS_SDPARTA-99.0 1 0 IN IP4 0.0.0.0\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "m=audio 9 UDP/TLS/RTP/SAVPF 109\r\n"
            "a=extmap:1 urn:ietf:params:rtp-hdrext:ssrc-audio-level\r\n"
            "a=extmap:7 " TWCC_URI "\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 120\r\n"
            "a=extmap:7 " TWCC_URI "\r\n"
            "a=extmap:8 urn:ietf:params:rtp-hdrext:sdes:mid\r\n";

        u32_id = 0u;
        CHECK((0 == wrtc_sdp_find_extmap_id(psz_sdp, 1u, psz_uri, &u32_id)) &&
              (7u == u32_id),
              "★ Firefox offer: TWCC id = 7（写死 3 就是这个 bug）");
    }

    /* ---- 带方向的 extmap：`a=extmap:5/sendonly <uri>` ---- */
    {
        static const char *psz_sdp =
            "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
            "a=extmap:5/sendonly " TWCC_URI "\r\n";

        u32_id = 0u;
        CHECK((0 == wrtc_sdp_find_extmap_id(psz_sdp, 0u, psz_uri, &u32_id)) &&
              (5u == u32_id),
              "支持 `a=extmap:5/sendonly <uri>` 写法");
    }

    /* ---- 只扫目标 m-line：音频段里的 id 不能被误取 ---- */
    {
        static const char *psz_sdp =
            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
            "a=extmap:9 " TWCC_URI "\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
            "a=extmap:2 " TWCC_URI "\r\n";

        u32_id = 0u;
        CHECK((0 == wrtc_sdp_find_extmap_id(psz_sdp, 1u, psz_uri, &u32_id)) &&
              (2u == u32_id),
              "只看 video 段（不误取音频段的 9）");
    }

    /* ---- 对端不支持 TWCC ⇒ 必须返回 -1（不能瞎猜一个 id）---- */
    {
        static const char *psz_sdp =
            "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
            "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n";

        u32_id = 0u;
        CHECK((-1 == wrtc_sdp_find_extmap_id(psz_sdp, 0u, psz_uri, &u32_id)),
              "offer 里没有 TWCC ⇒ 返回 -1（不虚构 id）");
    }

    /* ---- 参数校验 ---- */
    {
        uint32_t u32_dummy = 0u;

        CHECK(-1 == wrtc_sdp_find_extmap_id(NULL, 0u, psz_uri, &u32_dummy),
              "psz_sdp = NULL ⇒ -1");
        CHECK(-1 == wrtc_sdp_find_extmap_id("m=video 0 x\r\n", 0u, NULL,
                                            &u32_dummy),
              "psz_uri = NULL ⇒ -1");
        CHECK(-1 == wrtc_sdp_find_extmap_id("m=video 0 x\r\n", 0u, psz_uri,
                                            NULL),
              "pu32_id = NULL ⇒ -1");
    }
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("\n==============================================\n");
    printf("  wrtc_sdp 单元测试（夹具 = 真实 Chrome offer）\n");
    printf("==============================================\n");

    test_real_offer_mline();
    test_real_offer_pt();
    test_order_variants();
    test_eol_variants();
    test_edges();
    test_no_partial_write();
    test_strip_ipv6();
    test_strip_ipv6_edges();
    test_extmap_id();

    printf("\n----------------------------------------------\n");
    if (0 == g_failed_checks)
    {
        printf("  \033[32m全部通过：%d 项检查\033[0m\n", g_total_checks);
    }
    else
    {
        printf("  \033[31m失败 %d / %d 项\033[0m\n",
               g_failed_checks, g_total_checks);
    }
    printf("----------------------------------------------\n\n");

    return (0 == g_failed_checks) ? 0 : 1;
}
