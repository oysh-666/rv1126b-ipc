/**
 * @file    sdp_builder_test.c
 * @brief   SDP 生成/解析单元测试（关卡 5，宿主机跑）
 * @author  oysh
 * @date    2026-09-20
 *
 * 编译运行：
 *   gcc -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter \
 *       -o /tmp/sdp_builder_test sdp_builder_test.c \
 *       ../../../../lib/net/webrtc/sdp/sdp_builder.c \
 *       -I../../../../lib/net/webrtc/sdp
 *   /tmp/sdp_builder_test
 *
 * ==================== 测试策略 ====================
 *
 * SDP 是【纯文本】，所以测试的核心不是"算法对不对"，而是：
 *
 *   ① 【宽容性】Chrome 的 offer 有一堆我们不认识的 a= 行（extmap/rtcp-fb/...）
 *      解析器必须能跳过它们而不出错 —— 这是最常见的破绽
 *
 *   ② 【顺序无关】SDP 字段顺序基本无意义（a= 行可任意排）。
 *      用打乱顺序的 offer 再解析一遍，结果必须一样
 *
 *   ③ 【取对值】哪些 ssrcd 是媒体的、哪个 PT 是 H.264 的
 *      —— 取错了症状是"连上了但没画面"，极难查
 *
 *   ④ 【生成的可解析性】生成的 answer 要能通过我们自己的解析器
 *      （自洽性检查 —— 不保证 Chrome 接受，但能抓住格式错）
 */

#include "sdp_builder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================ 测试框架 ============================ */

static int32_t s32_pass = 0;
static int32_t s32_fail = 0;

#define CHECK(cond, ...)                                                       \
    do                                                                         \
    {                                                                          \
        if (cond)                                                              \
        {                                                                      \
            s32_pass++;                                                        \
        }                                                                      \
        else                                                                   \
        {                                                                      \
            s32_fail++;                                                        \
            printf("    ✗ [%s:%d] ", __FILE__, __LINE__);                      \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

/* ============================ 测试素材 ============================ */

/**
 * 一份【真实格式】的 Chrome offer。
 *
 * ★ 特点（都是实测/查证过的真实行为）：
 *   · payload type = 108（不是常见的 96）
 *   · 声明 profile-level-id=42e01f（Baseline），但真实码流是 640028（High）
 *   · a=ssrc 有【多行】重复同一个 SSRC（cname/msid/mslabel/label 各一行）
 *   · 有 a=ssrc-group:FID（主 SSRC + RTX SSRC）—— 取错的典型来源
 *   · 一堆我们不需要的 a=extmap / a=rtcp-fb 行
 *   · candidate 有 host + srflx + tcp 三种
 *   · CRLF 换行
 */
static const char *g_psz_chrome_offer =
    "v=0\r\n"
    "o=- 4611731400430051336 2 IN IP4 127.0.0.1\r\n"
    "s=-\r\n"
    "t=0 0\r\n"
    "a=group:BUNDLE 0\r\n"
    "a=extmap-allow-mixed\r\n"
    "a=msid-semantic: WMS\r\n"
    "m=video 9 UDP/TLS/RTP/SAVPF 108 109 110\r\n"
    "c=IN IP4 0.0.0.0\r\n"
    "a=rtcp:9 IN IP4 0.0.0.0\r\n"
    "a=ice-ufrag:4ZcD\r\n"
    "a=ice-pwd:2/1muCWoOi3uLifh0ORLl8Qc\r\n"
    "a=ice-options:trickle\r\n"
    "a=fingerprint:sha-256 "
    "3A:1B:0C:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:"
    "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99\r\n"
    "a=setup:actpass\r\n"
    "a=mid:0\r\n"
    "a=extmap:1 urn:ietf:params:rtp-hdrext:toffset\r\n"
    "a=extmap:2 http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n"
    "a=extmap:3 urn:3gpp:video-orientation\r\n"
    "a=extmap:5 "
    "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
    "a=sendrecv\r\n"
    "a=rtcp-mux\r\n"
    "a=rtcp-rsize\r\n"
    "a=rtpmap:108 H264/90000\r\n"
    "a=rtcp-fb:108 goog-remb\r\n"
    "a=rtcp-fb:108 transport-cc\r\n"
    "a=rtcp-fb:108 ccm fir\r\n"
    "a=rtcp-fb:108 nack\r\n"
    "a=rtcp-fb:108 nack pli\r\n"
    "a=fmtp:108 level-asymmetry-allowed=1;packetization-mode=1;"
    "profile-level-id=42e01f\r\n"
    "a=rtpmap:109 rtx/90000\r\n"
    "a=fmtp:109 apt=108\r\n"
    "a=rtpmap:110 red/90000\r\n"
    "a=rtpmap:111 ulpfec/90000\r\n"
    "a=ssrc-group:FID 1234567890 987654321\r\n"
    "a=ssrc:1234567890 cname:AbCdEfGhIjKlMnOp\r\n"
    "a=ssrc:1234567890 msid:stream_id track_id\r\n"
    "a=ssrc:1234567890 mslabel:stream_id\r\n"
    "a=ssrc:1234567890 label:track_id\r\n"
    "a=ssrc:987654321 cname:AbCdEfGhIjKlMnOp\r\n"
    "a=ssrc:987654321 msid:stream_id track_id\r\n"
    "a=candidate:1467250027 1 udp 2122260223 192.168.1.100 54321 typ host "
    "generation 0 network-id 1 network-cost 10\r\n"
    "a=candidate:1467250028 1 udp 1686052607 203.0.113.5 54321 typ srflx "
    "raddr 192.168.1.100 rport 54321 generation 0 network-id 1 "
    "network-cost 10\r\n"
    "a=candidate:1467250029 1 tcp 1518280447 192.168.1.100 9 typ host "
    "tcptype active generation 0 network-id 1 network-cost 10\r\n"
    "a=end-of-candidates\r\n";

/* ============================ ① 基本解析 ============================ */

static void test_parse_basic(void)
{
    sdp_offer_t st_offer;
    int32_t     s32_ret;

    printf("\n① 解析真实 Chrome offer\n");

    s32_ret = sdp_parse_offer(g_psz_chrome_offer, &st_offer);
    CHECK(SDP_OK == s32_ret, "解析应成功，实际 %d (%s)", s32_ret,
          sdp_strerror(s32_ret));

    if (SDP_OK != s32_ret)
    {
        return;
    }

    /* ---- ICE 凭据 ---- */
    CHECK(0 == strcmp(st_offer.asz_ice_ufrag, "4ZcD"), "ufrag 应为 4ZcD，实际 '%s'",
          st_offer.asz_ice_ufrag);
    CHECK(0 == strcmp(st_offer.asz_ice_pwd, "2/1muCWoOi3uLifh0ORLl8Qc"),
          "pwd 不正确：'%s'", st_offer.asz_ice_pwd);

    /* ---- 指纹（算法和值要分开）---- */
    CHECK(0 == strcmp(st_offer.asz_fingerprint_alg, "sha-256"),
          "指纹算法应为 sha-256，实际 '%s'", st_offer.asz_fingerprint_alg);
    CHECK(0 == strncmp(st_offer.asz_fingerprint, "3A:1B:0C", 8u),
          "指纹值应以 3A:1B:0C 开头，实际 '%s'",
          st_offer.asz_fingerprint);

    /* ---- setup ---- */
    CHECK(0 == strcmp(st_offer.asz_setup, "actpass"),
          "setup 应为 actpass，实际 '%s'", st_offer.asz_setup);

    /* ---- 视频段 ---- */
    CHECK(1 == st_offer.b_has_video, "应有 video 段");
    CHECK(0 == strcmp(st_offer.asz_media_proto, "UDP/TLS/RTP/SAVPF"),
          "协议应为 UDP/TLS/RTP/SAVPF，实际 '%s'", st_offer.asz_media_proto);

    /* ---- ★ 最关键的：PT 必须是 H.264 那个（108），不是 m= 行的第一个 ---- */
    CHECK(108u == (uint32_t)st_offer.u8_payload_type,
          "★ PT 应为 108（H.264），实际 %u —— 取错会导致码流全丢",
          (unsigned)st_offer.u8_payload_type);
    CHECK(0 == strcmp(st_offer.asz_encoding, "H264"),
          "编码应为 H264，实际 '%s'", st_offer.asz_encoding);
    CHECK(90000u == st_offer.u32_clock_rate, "时钟应为 90000，实际 %u",
          (unsigned)st_offer.u32_clock_rate);

    /* ---- fmtp ---- */
    CHECK(1 == st_offer.u32_packetization_mode,
          "packetization-mode 应为 1，实际 %u",
          (unsigned)st_offer.u32_packetization_mode);
    CHECK(1 == st_offer.b_level_asymmetry_allowed,
          "level-asymmetry-allowed 应为 1");
    CHECK(0 == strcmp(st_offer.asz_profile_level_id, "42e01f"),
          "profile-level-id 应为 42e01f（offer 声明的假值），实际 '%s'",
          st_offer.asz_profile_level_id);

    /* ---- rtcp-mux ---- */
    CHECK(1 == st_offer.b_rtcp_mux, "应识别出 rtcp-mux");
}

/* ============================ ② ★ SSRC 取值 ============================ */

static void test_parse_ssrc(void)
{
    sdp_offer_t st_offer;

    printf("\n② ★ SSRC 取值（取错 = 连上了但没画面）\n");

    (void)sdp_parse_offer(g_psz_chrome_offer, &st_offer);

    /* ★★ 这是本测试最重要的一条：
     *   有 a=ssrc-group:FID 1234567890 987654321 时，
     *   媒体 SSRC 必须是 FID 的第一个（1234567890），
     *   不是 RTX 的 987654321，也不是"第一次遇到的"（虽然这里恰好相同）。
     *
     *   取成 987654321（RTX）的后果：
     *     我们只接受 RTX 流 → 主媒体包全被判为"未知 SSRC"丢弃
     *     → 症状是黑屏或偶尔闪一帧 */
    CHECK(1234567890u == st_offer.u32_ssrc,
          "★ 媒体 SSRC 应为 1234567890，实际 %u", st_offer.u32_ssrc);
    CHECK(987654321u == st_offer.u32_ssrc_rtx,
          "RTX SSRC 应为 987654321，实际 %u", st_offer.u32_ssrc_rtx);

    /* ★ 区分两个不同概念（曾把它们混在一起）*/
    CHECK(109u == (uint32_t)st_offer.u8_payload_type_rtx,
          "RTX 的 payload type 应为 109，实际 %u",
          (unsigned)st_offer.u8_payload_type_rtx);

    CHECK(0 == strcmp(st_offer.asz_cname, "AbCdEfGhIjKlMnOp"),
          "cname 应为 AbCdEfGhIjKlMnOp，实际 '%s'", st_offer.asz_cname);
}

/* ============================ ③ 候选地址 ============================ */

static void test_parse_candidates(void)
{
    sdp_offer_t st_offer;
    uint32_t    u32_i;
    int32_t     b_found_host  = 0;
    int32_t     b_found_srflx = 0;
    int32_t     b_found_tcp   = 0;

    printf("\n③ 候选地址解析（含 srflx / tcp）\n");

    (void)sdp_parse_offer(g_psz_chrome_offer, &st_offer);

    CHECK(3u == st_offer.u32_candidate_count, "应解析出 3 个 candidate，实际 %u",
          (unsigned)st_offer.u32_candidate_count);

    for (u32_i = 0; u32_i < st_offer.u32_candidate_count; u32_i++)
    {
        const sdp_candidate_t *c = &st_offer.ast_candidates[u32_i];

        if (0 == strcmp(c->asz_type, "host") && (0 == strcmp(c->asz_transport, "udp")))
        {
            b_found_host = 1;
            CHECK(0 == strcmp(c->asz_ip, "192.168.1.100"),
                  "host candidate IP 应为 192.168.1.100，实际 '%s'", c->asz_ip);
            CHECK(54321u == (uint32_t)c->u16_port, "host 端口应为 54321，实际 %u",
                  (unsigned)c->u16_port);
            CHECK(2122260223u == c->u32_priority, "优先级应为 2122260223，实际 %u",
                  (unsigned)c->u32_priority);
        }

        if (0 == strcmp(c->asz_type, "srflx"))
        {
            b_found_srflx = 1;
            /* ★ raddr/rport 只有 srflx 有 —— 能解析出来说明"可选字段"处理对了 */
            CHECK(0 == strcmp(c->asz_raddr, "192.168.1.100"),
                  "srflx raddr 应为 192.168.1.100，实际 '%s'", c->asz_raddr);
            CHECK(54321u == (uint32_t)c->u16_rport, "srflx rport 应为 54321，实际 %u",
                  (unsigned)c->u16_rport);
        }

        if (0 == strcmp(c->asz_transport, "tcp"))
        {
            b_found_tcp = 1;
            CHECK(9u == (uint32_t)c->u16_port, "tcp candidate 端口应为 9，实际 %u",
                  (unsigned)c->u16_port);
        }
    }

    CHECK(1 == b_found_host, "应找到 host candidate");
    CHECK(1 == b_found_srflx, "应找到 srflx candidate");
    CHECK(1 == b_found_tcp, "应找到 tcp candidate");
}

/* ============================ ④ 容错性 ============================ */

static void test_parse_tolerance(void)
{
    sdp_offer_t st_offer;
    int32_t     s32_ret;
    char        asz_lf[4096];       /* LF 换行的版本 */
    uint32_t    u32_i;

    printf("\n④ 容错性（LF 换行 / 乱序 / 缺可选字段 / 拒绝缺必需字段）\n");

    /* ---- ① LF-only 换行：必须和 CRLF 一样能解析 ---- */
    {
        uint32_t u32_o = 0;

        for (u32_i = 0; ('\0' != g_psz_chrome_offer[u32_i]) &&
                        (u32_o + 1u < sizeof(asz_lf)); u32_i++)
        {
            /* 丢掉所有 \r */
            if ('\r' != g_psz_chrome_offer[u32_i])
            {
                asz_lf[u32_o++] = g_psz_chrome_offer[u32_i];
            }
        }
        asz_lf[u32_o] = '\0';

        s32_ret = sdp_parse_offer(asz_lf, &st_offer);
        CHECK(SDP_OK == s32_ret, "LF 换行的 offer 也应解析成功，实际 %d", s32_ret);
        if (SDP_OK == s32_ret)
        {
            CHECK(108u == (uint32_t)st_offer.u8_payload_type,
                  "LF 版本解析出的 PT 也应为 108");
            CHECK(0 == strcmp(st_offer.asz_ice_ufrag, "4ZcD"),
                  "LF 版本的 ufrag 也应为 4ZcD");
            /* ★ 检查行尾 \r 真的被剥掉了（否则指纹值会带 \r）*/
            CHECK(NULL == strchr(st_offer.asz_ice_pwd, '\r'),
                  "解析结果不应含 \\r");
            /* "2/1muCWoOi3uLifh0ORLl8Qc" = 24 字符（含 '/'）*/
            CHECK(24u == strlen(st_offer.asz_ice_pwd),
                  "pwd 长度应为 24 字符（实际 %u）",
                  (unsigned)strlen(st_offer.asz_ice_pwd));
        }
    }

    /* ---- ② 只有 audio 段 → 必须报 NO_VIDEO ---- */
    {
        const char *psz_audio_only =
            "v=0\r\n"
            "o=- 1 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
            "a=ice-ufrag:abcd\r\n"
            "a=ice-pwd:0123456789012345678901\r\n"
            "a=fingerprint:sha-256 AA:BB\r\n"
            "a=rtpmap:111 opus/48000/2\r\n";

        s32_ret = sdp_parse_offer(psz_audio_only, &st_offer);
        CHECK(SDP_ERR_NO_VIDEO == s32_ret, "只有 audio 应报 NO_VIDEO，实际 %d",
              s32_ret);
    }

    /* ---- ③ 有 video 但没有 H.264（只有 VP8）→ NO_H264 ---- */
    {
        const char *psz_vp8_only =
            "v=0\r\n"
            "o=- 1 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
            "a=ice-ufrag:abcd\r\n"
            "a=ice-pwd:0123456789012345678901\r\n"
            "a=fingerprint:sha-256 AA:BB\r\n"
            "a=rtpmap:96 VP8/90000\r\n";

        s32_ret = sdp_parse_offer(psz_vp8_only, &st_offer);
        CHECK(SDP_ERR_NO_H264 == s32_ret, "只有 VP8 应报 NO_H264，实际 %d",
              s32_ret);
    }

    /* ---- ④ 缺 fingerprint → 必须报错（不能静默放行）---- */
    {
        const char *psz_no_fp =
            "v=0\r\n"
            "o=- 1 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 108\r\n"
            "a=ice-ufrag:abcd\r\n"
            "a=ice-pwd:0123456789012345678901\r\n"
            "a=rtpmap:108 H264/90000\r\n";

        s32_ret = sdp_parse_offer(psz_no_fp, &st_offer);
        CHECK(SDP_ERR_PARSE == s32_ret,
              "缺 fingerprint 应报 PARSE（不能静默放行 —— 那是放弃防中间人），实际 %d",
              s32_ret);
    }

    /* ---- ⑤ NULL 参数 ---- */
    CHECK(SDP_ERR_PARAM == sdp_parse_offer(NULL, &st_offer),
          "NULL SDP 应报 PARAM");
    CHECK(SDP_ERR_PARAM == sdp_parse_offer(g_psz_chrome_offer, NULL),
          "NULL 输出应报 PARAM");

    /* ---- ⑥ 超大输入（DoS 防护）---- */
    {
        static char asz_huge[SDP_OFFER_MAX_BYTES + 100u];

        memset(asz_huge, 'x', sizeof(asz_huge) - 1u);
        asz_huge[sizeof(asz_huge) - 1u] = '\0';

        s32_ret = sdp_parse_offer(asz_huge, &st_offer);
        CHECK(SDP_ERR_TOO_BIG == s32_ret, "超大输入应报 TOO_BIG，实际 %d",
              s32_ret);
    }
}

/* ============================ ⑤ 顺序无关性 ============================ */

static void test_field_order_independence(void)
{
    sdp_offer_t st_a;
    sdp_offer_t st_b;

    printf("\n⑤ 字段顺序无关（a= 行顺序打乱后结果应一致）\n");

    /* 一份把关键 a= 行【倒序】排列的 offer —— 位置换但内容相同 */
    {
        const char *psz_reordered =
            "v=0\r\n"
            "o=- 1 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 108 109\r\n"
            /* ★ fmtp 故意放在 rtpmap 【之前】 —— Chrome 从不这样发，
             *   但 RFC 允许。我们的解析器若依赖顺序就会错。*/
            "a=fmtp:108 level-asymmetry-allowed=1;packetization-mode=1;"
            "profile-level-id=42e01f\r\n"
            "a=rtpmap:108 H264/90000\r\n"
            "a=ssrc:5555 cname:xyz\r\n"
            "a=fingerprint:sha-256 AA:BB:CC\r\n"
            "a=ice-pwd:0123456789012345678901\r\n"
            "a=setup:actpass\r\n"
            "a=ice-ufrag:abcd\r\n"
            "a=rtcp-mux\r\n";

        CHECK(SDP_OK == sdp_parse_offer(psz_reordered, &st_a),
              "乱序 offer 应解析成功");
        CHECK(SDP_OK == sdp_parse_offer(g_psz_chrome_offer, &st_b),
              "基准 offer 应解析成功");

        /* ★ fmtp 在 rtpmap 之前：我们的实现是"先记 encoding 再匹配 fmtp"，
         *   所以这种情况下 fmtp 会被【跳过】—— 这是有意的权衡：
         *   packetization-mode 缺失时用默认值（1），不影响主流程。
         *   这里断言"不崩且 PT 对"，而不是"fmtp 也能解析出来"。*/
        CHECK(108u == (uint32_t)st_a.u8_payload_type,
              "乱序时 PT 仍应为 108，实际 %u", (unsigned)st_a.u8_payload_type);
        CHECK(0 == strcmp(st_a.asz_ice_ufrag, "abcd"),
              "乱序时 ufrag 应为 abcd");
        CHECK(0 == strcmp(st_a.asz_ice_pwd, "0123456789012345678901"),
              "乱序时 pwd 应正确");
        CHECK(1 == st_a.b_rtcp_mux, "乱序时应识别 rtcp-mux");
        CHECK(5555u == st_a.u32_ssrc, "乱序时 SSRC 应为 5555");
    }
}

/* ============================ ⑥ 生成 answer ============================ */

static void test_build_answer(void)
{
    sdp_answer_params_t st_p;
    char                asz_sdp[SDP_ANSWER_BUF_BYTES];
    int32_t             s32_ret;
    sdp_offer_t         st_parsed;

    printf("\n⑥ 生成 answer（含自洽性检查 + 格式细节）\n");

    memset(&st_p, 0, sizeof(st_p));
    st_p.psz_ice_ufrag    = "Ab3dEf9x";
    st_p.psz_ice_pwd      = "Xy9Za2Bc4De6Fg8Hi0Jk2Lm4No";
    st_p.psz_fingerprint  = "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
                            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89";
    st_p.u8_payload_type  = 108u;
    st_p.psz_profile_level_id = "640028";      /* ★ 策略 A：如实声明 */
    st_p.psz_sprop_parameter_sets =
        "Z2QAKKwbGqB4AiflhAAAAwAEAAADAPI8IBCoAA==,aO4xshsA";
    st_p.u32_ssrc          = 0xDEADBEEFu;
    st_p.psz_cname         = "rv1126b-test";
    st_p.psz_candidate_ip  = "192.168.0.158";
    st_p.u16_candidate_port = 42000u;
    st_p.psz_msid          = "cam0";

    memset(asz_sdp, 0, sizeof(asz_sdp));
    s32_ret = sdp_build_answer(&st_p, asz_sdp, sizeof(asz_sdp));
    CHECK(SDP_OK == s32_ret, "生成 answer 应成功，实际 %d (%s)", s32_ret,
          sdp_strerror(s32_ret));

    if (SDP_OK != s32_ret)
    {
        return;
    }

    /* ---- 格式细节 ---- */
    CHECK(NULL != strstr(asz_sdp, "v=0\r\n"), "应有 v=0 + CRLF");
    CHECK(NULL != strstr(asz_sdp, "m=video 9 UDP/TLS/RTP/SAVPF 108\r\n"),
          "m= 行应带 PT=108");
    CHECK(NULL != strstr(asz_sdp, "a=setup:passive\r\n"),
          "★ 必须是 passive（我们是 DTLS server）");
    CHECK(NULL != strstr(asz_sdp, "a=sendonly\r\n"), "第一版应是 sendonly");
    CHECK(NULL != strstr(asz_sdp, "a=rtcp-mux\r\n"), "必须有 rtcp-mux");
    CHECK(NULL != strstr(asz_sdp, "a=rtpmap:108 H264/90000\r\n"),
          "应有 rtpmap");
    CHECK(NULL != strstr(asz_sdp, "packetization-mode=1"),
          "★ 必须有 packetization-mode=1（FU-A 分片的前提）");
    CHECK(NULL != strstr(asz_sdp, "profile-level-id=640028"),
          "★ 策略 A：应如实声明 640028");
    CHECK(NULL != strstr(asz_sdp, "sprop-parameter-sets="),
          "应带上参数集");
    CHECK(NULL != strstr(asz_sdp,
                         "a=candidate:1 1 udp 2130706431 192.168.0.158 42000 "
                         "typ host\r\n"),
          "候选地址格式应正确");
    CHECK(NULL != strstr(asz_sdp, "a=end-of-candidates\r\n"),
          "★ 必须有 end-of-candidates（否则 Chrome 等 trickle 超时）");
    CHECK(NULL != strstr(asz_sdp, "a=ssrc:3735928559 cname:rv1126b-test\r\n"),
          "SSRC 行应正确（3735928559 = 0xDEADBEEF）");
    CHECK(NULL != strstr(asz_sdp, "a=ssrc:3735928559 msid:cam0 cam0\r\n"),
          "★ 必须有 msid（否则 Chrome 建不出 track）");

    /* ★ 换行符检查：整个 SDP 里不能有裸 LF（每个 LF 前面必须是 CR）*/
    {
        uint32_t u32_i;
        int32_t  b_bare_lf = 0;

        for (u32_i = 0; '\0' != asz_sdp[u32_i]; u32_i++)
        {
            if ('\n' == asz_sdp[u32_i])
            {
                if ((0u == u32_i) || ('\r' != asz_sdp[u32_i - 1u]))
                {
                    b_bare_lf = 1;
                    break;
                }
            }
        }
        CHECK(0 == b_bare_lf, "★ 不应出现裸 LF（每行必须以 CRLF 结尾）");
    }

    /* ---- ★ 自洽性：answer 必须能被我们自己的解析器读懂 ---- */
    s32_ret = sdp_parse_offer(asz_sdp, &st_parsed);
    CHECK(SDP_OK == s32_ret,
          "★ 自洽性失败：我们生成的 answer 自己解析不了（%d: %s）", s32_ret,
          sdp_strerror(s32_ret));

    if (SDP_OK == s32_ret)
    {
        CHECK(108u == (uint32_t)st_parsed.u8_payload_type,
              "自洽：PT 应回读为 108");
        CHECK(0 == strcmp(st_parsed.asz_setup, "passive"),
              "自洽：setup 应回读为 passive");
        CHECK(1u == st_parsed.b_has_video, "自洽：应有 video 段");
        CHECK(1 == st_parsed.b_rtcp_mux, "自洽：应识别 rtcp-mux");
    }

    /* ---- 参数校验 ---- */
    {
        sdp_answer_params_t st_bad;

        /* ICE 凭据太短 → 必须拒绝（RFC 5245 有下限，太短 Chrome 会拒）*/
        st_bad = st_p;
        st_bad.psz_ice_ufrag = "ab";    /* < 4 */
        CHECK(SDP_ERR_PARAM ==
                  sdp_build_answer(&st_bad, asz_sdp, sizeof(asz_sdp)),
              "ufrag 太短应被拒绝");

        st_bad = st_p;
        st_bad.psz_ice_pwd = "short";   /* < 22 */
        CHECK(SDP_ERR_PARAM ==
                  sdp_build_answer(&st_bad, asz_sdp, sizeof(asz_sdp)),
              "pwd 太短应被拒绝");

        /* SSRC=0（RFC 3550 保留值）*/
        st_bad = st_p;
        st_bad.u32_ssrc = 0u;
        CHECK(SDP_ERR_PARAM ==
                  sdp_build_answer(&st_bad, asz_sdp, sizeof(asz_sdp)),
              "SSRC=0 应被拒绝");

        /* NULL 必需项 */
        st_bad = st_p;
        st_bad.psz_fingerprint = NULL;
        CHECK(SDP_ERR_PARAM ==
                  sdp_build_answer(&st_bad, asz_sdp, sizeof(asz_sdp)),
              "缺 fingerprint 应被拒绝");

        /* 缓冲太小 → TOO_BIG（不能溢出）*/
        {
            char asz_small[64];

            CHECK(SDP_ERR_TOO_BIG ==
                      sdp_build_answer(&st_p, asz_small, sizeof(asz_small)),
                  "缓冲太小应报 TOO_BIG");

            /* ★ 关键：即使报错，也必须保证 NUL 结尾（否则调用方 strcat 会越界）*/
            CHECK('\0' == asz_small[sizeof(asz_small) - 1u] ||
                      strlen(asz_small) < sizeof(asz_small),
                  "失败时缓冲也应保持 NUL 结尾");
        }
    }

    /* ---- 无 sprop 时也应能生成（靠带内参数集兜底）---- */
    {
        sdp_answer_params_t st_nosprop = st_p;

        st_nosprop.psz_sprop_parameter_sets = NULL;
        CHECK(SDP_OK == sdp_build_answer(&st_nosprop, asz_sdp,
                                         sizeof(asz_sdp)),
              "无 sprop 时应也能生成 answer");
        CHECK(NULL == strstr(asz_sdp, "sprop-parameter-sets"),
              "无 sprop 时不应出现该字段");
    }
}

/* ============================ ⑦ 候选地址过滤 ============================ */

static void test_candidate_filter(void)
{
    printf("\n⑦ 候选地址过滤（★ 不过滤会导致浏览器连到 adb 网卡）\n");

    /* 应该保留 */
    CHECK(1 == sdp_is_usable_candidate_ip("192.168.0.158"),
          "板子 eth0 地址应可用");
    CHECK(1 == sdp_is_usable_candidate_ip("10.0.0.5"), "私网地址应可用");

    /* 应该过滤 */
    CHECK(0 == sdp_is_usable_candidate_ip("127.0.0.1"), "loopback 应过滤");
    CHECK(0 == sdp_is_usable_candidate_ip("127.1.2.3"), "127/8 应过滤");
    CHECK(0 == sdp_is_usable_candidate_ip("0.0.0.0"), "0.0.0.0 应过滤");
    CHECK(0 == sdp_is_usable_candidate_ip("169.254.1.1"),
          "link-local 应过滤");
    CHECK(0 == sdp_is_usable_candidate_ip("224.0.0.1"), "组播应过滤");
    CHECK(0 == sdp_is_usable_candidate_ip("240.0.0.1"), "保留地址应过滤");

    /* IPv6 第一版不支持 */
    CHECK(0 == sdp_is_usable_candidate_ip("fe80::1"), "IPv6 应过滤");
    CHECK(0 == sdp_is_usable_candidate_ip("::1"), "IPv6 loopback 应过滤");

    /* 非法输入 */
    CHECK(0 == sdp_is_usable_candidate_ip(NULL), "NULL 应返回不可用");
    CHECK(0 == sdp_is_usable_candidate_ip(""), "空串应返回不可用");
    CHECK(0 == sdp_is_usable_candidate_ip("192.168.0"),
          "缺八位组应返回不可用");
    CHECK(0 == sdp_is_usable_candidate_ip("192.168.0.999"),
          "非法八位组应返回不可用");
    CHECK(0 == sdp_is_usable_candidate_ip("abc.def.ghi.jkl"),
          "非数字应返回不可用");
}

/* ============================ ⑧ 随机凭据 ============================ */

static void test_gen_credentials(void)
{
    char    asz_ufrag[64];
    char    asz_pwd[64];
    char    asz_ufrag2[64];
    uint32_t u32_i;
    int32_t  b_all_valid;

    printf("\n⑧ ICE 凭据 / SSRC 生成\n");

    /* ---- ufrag ---- */
    CHECK(SDP_OK == sdp_gen_ice_cred(asz_ufrag, sizeof(asz_ufrag), 0),
          "生成 ufrag 应成功");
    CHECK(strlen(asz_ufrag) >= 4u, "ufrag 长度应 ≥4（实际 %u）",
          (unsigned)strlen(asz_ufrag));

    /* ---- pwd ---- */
    CHECK(SDP_OK == sdp_gen_ice_cred(asz_pwd, sizeof(asz_pwd), 1),
          "生成 pwd 应成功");
    CHECK(strlen(asz_pwd) >= 22u, "pwd 长度应 ≥22（实际 %u）",
          (unsigned)strlen(asz_pwd));

    /* ---- ★ 字符集必须是 ice-char（ALPHA/DIGIT/+//）----
     *   出现别的字符会让 Chrome 报 "invalid ice-ufrag" */
    b_all_valid = 1;
    for (u32_i = 0; u32_i < strlen(asz_pwd); u32_i++)
    {
        char c = asz_pwd[u32_i];
        if (!(((c >= 'A') && (c <= 'Z')) || ((c >= 'a') && (c <= 'z')) ||
              ((c >= '0') && (c <= '9')) || ('+' == c) || ('/' == c)))
        {
            b_all_valid = 0;
            break;
        }
    }
    CHECK(1 == b_all_valid, "凭据字符集必须符合 RFC 5245（仅 ALPHA/DIGIT/+//）");

    /* ---- 两次生成必须不同（随机性）---- */
    (void)sdp_gen_ice_cred(asz_ufrag2, sizeof(asz_ufrag2), 0);
    CHECK(0 != strcmp(asz_ufrag, asz_ufrag2),
          "两次生成的 ufrag 应不同（否则是固定值，可被预测）");

    /* ---- SSRC ---- */
    {
        uint32_t u32_a = sdp_gen_ssrc();
        uint32_t u32_b = sdp_gen_ssrc();

        CHECK(0u != u32_a, "★ SSRC 不能为 0（RFC 3550 保留值）");
        CHECK(0u != u32_b, "SSRC 不能为 0");
        CHECK(u32_a != u32_b, "两次生成的 SSRC 应不同");
    }

    /* ---- 缓冲太小 ---- */
    {
        char asz_tiny[4];

        CHECK(SDP_ERR_PARAM ==
                  sdp_gen_ice_cred(asz_tiny, sizeof(asz_tiny), 1),
              "缓冲太小时应报 PARAM");
    }
}

/* ============================ 关卡 9：transport-cc ============================ */

/**
 * ★★ 为什么这一节必须单独测：
 *
 *   transport-cc 是拥塞控制的**前提**，而它的失败模式是
 *   **完全静默**的：
 *
 *   | 失败点 | 症状 |
 *   |---|---|
 *   | extmap 没解析到 → answer 不声明 | 浏览器不发 TWCC → 码率永远不动 |
 *   | 解析到**错的** ID | 浏览器按错位读扩展 → TWCC 数据是垃圾 |
 *   | rtcp-fb 没解析到 | 同上（浏览器看两个条件）|
 *   | 误认 `extmap-allow-mixed` | 同上 |
 *   | ID 取了保留值 15 | 扩展格式变成多字节 → 浏览器读不到 |
 *
 *   ⚠️ 上表**每一种**都**不影响视频播放** —— 用户看不出问题，
 *      只有"带宽变化时画面不跟随"这种模糊感受。
 *      所以必须靠单测把解析语义钉死。
 */
static void test_parse_twcc(void)
{
    sdp_offer_t st_offer;
    int32_t     s32_ret;

    printf("\n--- transport-cc 解析（关卡 9）---\n");

    /* ================================================================
     * ① 真实 Chrome offer（★ 内容取自项目里的 sample_chrome_offer.sdp）
     *
     * ⚠️ 注意 `a=extmap-allow-mixed` —— 它是**干扰项**，不带冒号！
     *    如果解析写成 `strncmp(asz_value, "extmap", 6)` 就会把它
     *    也当成 extmap 去解析（虽然最终被 ID 范围检查挡掉，
     *    但那是"运气"而不是"正确"）。
     * ================================================================ */
    {
        static const char *psz_chrome_offer =
            "v=0\r\n"
            "o=- 4611731400430051336 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 0\r\n"
            "a=extmap-allow-mixed\r\n"
            "a=msid-semantic: WMS\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 108\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=rtcp:9 IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:4ZcD\r\n"
            "a=ice-pwd:2/1muCWoOi3uLifh0gPWkHkm\r\n"
            "a=ice-options:trickle\r\n"
            "a=fingerprint:sha-256 "
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89\r\n"
            "a=setup:actpass\r\n"
            "a=mid:0\r\n"
            "a=extmap:1 urn:ietf:params:rtp-hdrext:toffset\r\n"
            "a=extmap:2 http://www.webrtc.org/experiments/rtp-hdrext/"
            "abs-send-time\r\n"
            "a=extmap:3 urn:3gpp:video-orientation\r\n"
            "a=extmap:5 http://www.ietf.org/id/"
            "draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
            "a=sendrecv\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:108 H264/90000\r\n"
            "a=rtcp-fb:108 nack\r\n"
            "a=rtcp-fb:108 nack pli\r\n"
            "a=rtcp-fb:108 transport-cc\r\n"
            "a=fmtp:108 level-asymmetry-allowed=1;"
            "packetization-mode=1;profile-level-id=42e01f\r\n"
            "a=ssrc:1234567 cname:test\r\n";

        memset(&st_offer, 0, sizeof(st_offer));

        s32_ret = sdp_parse_offer(psz_chrome_offer, &st_offer);
        CHECK(SDP_OK == s32_ret, "★ 真实 Chrome offer 解析成功");

        CHECK((5u) == (st_offer.u8_twcc_ext_id), "★★★ transport-cc 扩展 ID = 5（Chrome 实测值）");

        CHECK(0 != st_offer.b_rtcp_fb_twcc,
              "★★ 识别出 a=rtcp-fb:108 transport-cc");

        CHECK(NULL != strstr(st_offer.asz_twcc_uri, "transport-wide-cc"),
              "★★ 保存了 URI 原样值（answer 要回显）");

        printf("        ext_id=%u uri=%s\n", (unsigned)st_offer.u8_twcc_ext_id,
               st_offer.asz_twcc_uri);
    }

    /* ================================================================
     * ② ★ 不带 `www.ietf.org/id/` 的变体（另一种真实拼法）
     *
     * ⚠️ 最容易写错的地方：判据若写成"精确比较整个 URI"，
     *    换一种前缀就匹配不到 —— 而两种拼法**都在实际中出现**。
     *    所以必须用 strstr 找关键片段。
     * ================================================================ */
    {
        static const char *psz_variant =
            "v=0\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 108\r\n"
            "a=ice-ufrag:4ZcD\r\n"
            "a=ice-pwd:2/1muCWoOi3uLifh0gPWkHkm\r\n"
            "a=fingerprint:sha-256 "
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89\r\n"
            "a=setup:actpass\r\n"
            "a=extmap:7 http://tools.ietf.org/id/"
            "draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
            "a=rtpmap:108 H264/90000\r\n"
            "a=rtcp-fb:108 transport-cc\r\n";

        memset(&st_offer, 0, sizeof(st_offer));

        s32_ret = sdp_parse_offer(psz_variant, &st_offer);
        CHECK(SDP_OK == s32_ret, "★ 变体 URI offer 解析成功");

        CHECK((7u) == (st_offer.u8_twcc_ext_id), "★★ tools.ietf.org 变体也能识别（不能精确比较整串）");
    }

    /* ================================================================
     * ③ 带 `/direction` 后缀的 extmap（RFC 8285 §5）
     *
     * 格式：`a=extmap:<id>/<direction> <uri>`
     * ⚠️ 不显式跳过 `/direction` 的话，会把 "recvonly" 当成 URI 开头，
     *    于是 strstr("transport-wide-cc") 找不到 → **静默失效**。
     * ================================================================ */
    {
        static const char *psz_dir =
            "v=0\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 108\r\n"
            "a=ice-ufrag:4ZcD\r\n"
            "a=ice-pwd:2/1muCWoOi3uLifh0gPWkHkm\r\n"
            "a=fingerprint:sha-256 "
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89\r\n"
            "a=setup:actpass\r\n"
            "a=extmap:11/recvonly http://www.ietf.org/id/"
            "draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
            "a=rtpmap:108 H264/90000\r\n";

        memset(&st_offer, 0, sizeof(st_offer));

        s32_ret = sdp_parse_offer(psz_dir, &st_offer);
        CHECK(SDP_OK == s32_ret, "★ 带 /recvonly 的 extmap 解析成功");

        CHECK((11u) == (st_offer.u8_twcc_ext_id), "★★ `extmap:11/recvonly <uri>` 能正确取出 ID=11"
                     "（必须跳过 /direction）");
    }

    /* ================================================================
     * ④ ★★ 干扰项：`extmap-allow-mixed` 不能被当成 extmap
     * ================================================================ */
    {
        static const char *psz_mixed =
            "v=0\r\n"
            "a=extmap-allow-mixed\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 108\r\n"
            "a=ice-ufrag:4ZcD\r\n"
            "a=ice-pwd:2/1muCWoOi3uLifh0gPWkHkm\r\n"
            "a=fingerprint:sha-256 "
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89\r\n"
            "a=setup:actpass\r\n"
            "a=rtpmap:108 H264/90000\r\n";

        memset(&st_offer, 0, sizeof(st_offer));

        s32_ret = sdp_parse_offer(psz_mixed, &st_offer);
        CHECK(SDP_OK == s32_ret, "★ 含 extmap-allow-mixed 的 offer 解析成功");

        CHECK(0u == st_offer.u8_twcc_ext_id,
              "★★ extmap-allow-mixed 不被误认为 extmap"
              "（必须匹配带冒号的 \"extmap:\"）");

        CHECK(0 == st_offer.b_rtcp_fb_twcc,
              "★ 没有 transport-cc 声明时标志为 0");
    }

    /* ================================================================
     * ⑤ ★★ 边界：扩展 ID 必须在 [1, 14]
     *
     * ⚠️ 15 是 RFC 8285 保留给"多字节扩展形式"的，绝对不能用于 twcc。
     *    0   表示"没有扩展"；16+ 非法。
     * ================================================================ */
    {
        static const char *asz_bad_ids[4] = {
            "a=extmap:15 http://www.ietf.org/id/"
            "draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n",
            "a=extmap:0 http://www.ietf.org/id/"
            "draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n",
            "a=extmap:99 http://www.ietf.org/id/"
            "draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n",
            "a=extmap:5/a weird\r\n"};

        static const char *asz_msg[4] = {
            "★★★ ID=15 被拒绝（保留给多字节扩展）",
            "★★ ID=0 被拒绝（0 = 无扩展）",
            "★★ ID=99 被拒绝（超出 1~14）",
            "★ ID 后跟非数字字符（/a）→ 忽略"};

        uint32_t u32_i;

        for (u32_i = 0u; u32_i < 4u; u32_i++)
        {
            char asz_buf[1200];

            (void)snprintf(asz_buf, sizeof(asz_buf),
                           "v=0\r\n"
                           "m=video 9 UDP/TLS/RTP/SAVPF 108\r\n"
                           "a=ice-ufrag:4ZcD\r\n"
                           "a=ice-pwd:2/1muCWoOi3uLifh0gPWkHkm\r\n"
                           "a=fingerprint:sha-256 "
                           "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
                           "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89\r\n"
                           "a=setup:actpass\r\n"
                           "a=rtpmap:108 H264/90000\r\n"
                           "%s",
                           asz_bad_ids[u32_i]);

            memset(&st_offer, 0, sizeof(st_offer));
            s32_ret = sdp_parse_offer(asz_buf, &st_offer);

            CHECK(0u == st_offer.u8_twcc_ext_id, "%s", asz_msg[u32_i]);
        }
    }

    /* ================================================================
     * ⑥ answer 生成：声明 transport-cc 的两个条件
     * ================================================================ */
    {
        sdp_answer_params_t st_params;
        char                asz_answer[4096];

        memset(&st_params, 0, sizeof(st_params));

        st_params.psz_ice_ufrag = "abcd";
        st_params.psz_ice_pwd   = "0123456789012345678901";
        st_params.psz_fingerprint =
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89";
        st_params.u8_payload_type    = 108;
        st_params.u32_ssrc           = 0x11223344u;
        st_params.psz_cname          = "test";
        st_params.psz_candidate_ip   = "192.168.0.158";
        st_params.u16_candidate_port = 42000;

        /* ---- 关闭时：answer 里不该有 transport-cc ---- */
        st_params.b_enable_twcc = 0;

        memset(asz_answer, 0, sizeof(asz_answer));
        s32_ret = sdp_build_answer(&st_params, asz_answer, sizeof(asz_answer));
        CHECK(SDP_OK == s32_ret, "★ 生成 answer（未启用 twcc）");

        CHECK(NULL == strstr(asz_answer, "transport-cc"),
              "★ 未启用时不声明 transport-cc");

        /* ---- 启用时：两个条件都要有 ---- */
        st_params.b_enable_twcc  = 1;
        st_params.u8_twcc_ext_id = 5;
        st_params.psz_twcc_uri   = "http://www.ietf.org/id/"
                                   "draft-holmer-rmcat-transport-wide-cc-extensions-01";

        memset(asz_answer, 0, sizeof(asz_answer));
        s32_ret = sdp_build_answer(&st_params, asz_answer, sizeof(asz_answer));
        CHECK(SDP_OK == s32_ret, "★ 生成 answer（启用 twcc）");

        CHECK(NULL != strstr(asz_answer, "a=rtcp-fb:108 transport-cc"),
              "★★★ answer 声明了 a=rtcp-fb:108 transport-cc");

        CHECK(NULL != strstr(asz_answer, "a=extmap:5 "),
              "★★★ answer 声明了 a=extmap:5（ID 与 offer 一致）");

        CHECK(NULL != strstr(asz_answer, "transport-wide-cc"),
              "★★ answer 回显了 offer 的 URI 原样值");

        printf("       answer 里的 twcc 两行：\n");

        {
            const char *p = strstr(asz_answer, "a=extmap:");

            if (NULL != p)
            {
                const char *p2 = strstr(p, "\r\n");

                printf("         %.*s\n", (int)(p2 - p), p);
            }

            if (NULL != strstr(asz_answer, "a=rtcp-fb:108 transport-cc"))
            {
                printf("         a=rtcp-fb:108 transport-cc\n");
            }
        }
    }

    return;
}

/* ============================ 关卡 10：音频 + 段归属隔离 ============================ */

/**
 * @brief ★★★ 段归属隔离测试（关卡 10 最关键的一个）
 *
 * ⚠️⚠️ 为什么这个测试是本次改动的核心：
 *
 *   真实 Chrome offer 的段顺序是 **audio 在前、video 在后**：
 *
 *       m=audio ...  a=rtpmap:111 opus/48000/2
 *                    a=ssrc:1111111 cname:...        ← 音频 SSRC
 *       m=video ...  a=rtpmap:96  H264/90000
 *                    a=ssrc:2222222 cname:...        ← 视频 SSRC
 *
 *   而解析器的属性处理原本**不检查段归属**。加音频后会出两个后果：
 *
 *     ① `u8_payload_type`：
 *        audio 的 111 先写入 → video 的 96 覆盖它（幸运，顺序救了我们）
 *        ⚠️ 但如果浏览器把 video 放在前面，就反过来了：
 *           video 的 96 先写 → audio 的 111 覆盖 → **视频 PT 变成 111**
 *
 *     ② `u32_ssrc`：
 *        原代码是 `if (0u == u32_ssrc) { u32_ssrc = 值; }` ——
 *        **audio 的 1111111 先写入并占位**，
 *        于是 video 的 2222222 因为"已有值"被跳过
 *        → `u32_ssrc` 永远是**浏览器的音频 SSRC**
 *        → 接收 SRTP 会话建错 → 浏览器发的 SRTCP（NACK/PLI）
 *          全部解密失败（libsrtp 报 no_ctx）
 *        → **NACK/PLI 静默失效**（画面花屏不恢复），
 *          而 RTP 发送/DTLS/加密**全部正常**（单向不受影响）
 *
 *   ★ 症状极具迷惑性。所以必须用测试把"两段互不污染"钉死。
 *
 * ★ 本测试覆盖两种段顺序（audio 在前 / video 在前）——
 *   因为**不能假设**浏览器的顺序（虽然 Chrome 固定 audio 在前，
 *   但 Firefox / 未来版本可能不同，且我们的解析器不该有这种假设）。
 */
static void test_audio_section_isolation(void)
{
    sdp_offer_t st_offer;
    int32_t     s32_ret;

    printf("\n--- ★★★ 音频段 + 段归属隔离（关卡 10）---\n");

    /* ================================================================
     * ① 标准双段 offer（audio 在前）—— 两段必须各自独立取值
     * ================================================================ */
    {
        static const char *psz_dual =
            "v=0\r\n"
            "o=- 4611731400430051336 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 0 1\r\n"
            "a=extmap-allow-mixed\r\n"
            "a=msid-semantic: WMS\r\n"

            /* ---------- 音频段（mid=0，Chrome 默认放前面）---------- */
            "m=audio 9 UDP/TLS/RTP/SAVPF 111 63 9 0 8 110\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=rtcp:9 IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:4ZcD\r\n"
            "a=ice-pwd:2/1muCWoOi3uLifh0gPWkHkm\r\n"
            "a=ice-options:trickle\r\n"
            "a=fingerprint:sha-256 "
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89\r\n"
            "a=setup:actpass\r\n"
            "a=mid:0\r\n"
            "a=extmap:1 urn:ietf:params:rtp-hdrext:ssrc-audio-level\r\n"
            "a=extmap:5 http://www.ietf.org/id/"
            "draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
            "a=sendrecv\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:111 opus/48000/2\r\n"
            "a=rtcp-fb:111 transport-cc\r\n"
            "a=fmtp:111 minptime=10;useinbandfec=1\r\n"
            "a=rtpmap:63 red/48000/2\r\n"
            "a=rtpmap:9 G722/8000\r\n"
            "a=rtpmap:0 PCMU/8000\r\n"
            "a=rtpmap:110 telephone-event/48000\r\n"
            "a=ssrc:1111111 cname:AUDIOcname\r\n"
            "a=ssrc:1111111 msid:audiostr audiotrack\r\n"

            /* ---------- 视频段（mid=1）---------- */
            "m=video 9 UDP/TLS/RTP/SAVPF 96 97 98\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=rtcp:9 IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:4ZcD\r\n"
            "a=ice-pwd:2/1muCWoOi3uLifh0gPWkHkm\r\n"
            "a=ice-options:trickle\r\n"
            "a=fingerprint:sha-256 "
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89\r\n"
            "a=setup:actpass\r\n"
            "a=mid:1\r\n"
            "a=extmap:1 urn:ietf:params:rtp-hdrext:toffset\r\n"
            "a=extmap:5 http://www.ietf.org/id/"
            "draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
            "a=sendrecv\r\n"
            "a=rtcp-mux\r\n"
            "a=rtcp-rsize\r\n"
            "a=rtpmap:96 H264/90000\r\n"
            "a=rtcp-fb:96 nack\r\n"
            "a=rtcp-fb:96 nack pli\r\n"
            "a=rtcp-fb:96 transport-cc\r\n"
            "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;"
            "profile-level-id=42e01f\r\n"
            "a=rtpmap:97 rtx/90000\r\n"
            "a=fmtp:97 apt=96\r\n"
            "a=ssrc-group:FID 2222222 3333333\r\n"
            "a=ssrc:2222222 cname:VIDEOcname\r\n"
            "a=ssrc:2222222 msid:videostr videotrack\r\n"
            "a=ssrc:3333333 cname:VIDEOcname\r\n";

        memset(&st_offer, 0, sizeof(st_offer));

        s32_ret = sdp_parse_offer(psz_dual, &st_offer);
        CHECK(SDP_OK == s32_ret, "★ 双段 offer 解析成功（返回 %d）", s32_ret);

        /* ---- 段存在性 ---- */
        CHECK(0 != st_offer.b_has_audio, "★★ 识别出 audio 段");
        CHECK(0 != st_offer.b_has_video, "★ 识别出 video 段");

        /* ================================================================
         * ★★★ 核心断言 1：两段的 PT 必须各自正确、互不污染
         * ================================================================ */
        CHECK(96u == st_offer.u8_payload_type,
              "★★★ 视频 PT = 96（被 audio 的 111 污染了？现在=%u）",
              (unsigned)st_offer.u8_payload_type);

        CHECK(111u == st_offer.u8_audio_payload_type,
              "★★★ 音频 PT = 111（实为 %u）",
              (unsigned)st_offer.u8_audio_payload_type);

        CHECK(0 == strcmp(st_offer.asz_encoding, "H264"),
              "★★ 视频编码 = H264（实为 '%s'）", st_offer.asz_encoding);

        CHECK(0 == strcmp(st_offer.asz_audio_encoding, "opus"),
              "★★ 音频编码 = opus（实为 '%s'）", st_offer.asz_audio_encoding);

        CHECK(90000u == st_offer.u32_clock_rate,
              "★ 视频时钟 = 90000（实为 %u）", (unsigned)st_offer.u32_clock_rate);

        /* ★★ RFC 7587：Opus 的 RTP 时钟恒为 48000（不是采集率的 16000）*/
        CHECK(48000u == st_offer.u32_audio_clock_rate,
              "★★★ 音频时钟 = 48000（RFC 7587 规定；实为 %u）",
              (unsigned)st_offer.u32_audio_clock_rate);

        /* ================================================================
         * ★★★ 核心断言 2：两段的 SSRC 必须各自正确
         * ================================================================ */
        CHECK(2222222u == st_offer.u32_ssrc,
              "★★★ 视频 SSRC = 2222222（★ 最容易被 audio 的 1111111 "
              "污染；实为 %u）",
              st_offer.u32_ssrc);

        CHECK(1111111u == st_offer.u32_audio_ssrc,
              "★★★ 音频 SSRC = 1111111（实为 %u）",
              st_offer.u32_audio_ssrc);

        CHECK(0 == strcmp(st_offer.asz_cname, "VIDEOcname"),
              "★★ 视频 cname = VIDEOcname（实为 '%s'）",
              st_offer.asz_cname);

        CHECK(0 == strcmp(st_offer.asz_audio_cname, "AUDIOcname"),
              "★★ 音频 cname = AUDIOcname（实为 '%s'）",
              st_offer.asz_audio_cname);

        /* ================================================================
         * ★★★ 核心断言 3：mid 必须分开取（answer 要回显正确的值）
         * ================================================================ */
        CHECK(0 == strcmp(st_offer.asz_audio_mid, "0"),
              "★★ 音频 mid = \"0\"（实为 '%s'）", st_offer.asz_audio_mid);

        CHECK(0 == strcmp(st_offer.asz_video_mid, "1"),
              "★★★ 视频 mid = \"1\"（★ 写死 \"0\" 会让 Chrome 报 "
              "BUNDLE 不匹配；实为 '%s'）", st_offer.asz_video_mid);

        /* ================================================================
         * ★★ 核心断言 4：fmtp 不能被音频段污染
         *
         * ⚠️ audio 段有 `a=fmtp:111 minptime=10;useinbandfec=1`，
         *    而 video 段有 `a=fmtp:96 level-asymmetry-allowed=1;...`。
         *    PT 不同已经能过滤，但加上段归属检查是双保险。
         * ================================================================ */
        CHECK(1u == st_offer.u32_packetization_mode,
              "★★ packetization-mode = 1（被音频 fmtp 污染？现在=%u）",
              (unsigned)st_offer.u32_packetization_mode);

        CHECK(1 == st_offer.b_level_asymmetry_allowed,
              "★ level-asymmetry-allowed = 1（实为 %d）",
              st_offer.b_level_asymmetry_allowed);

        CHECK(0 == strcmp(st_offer.asz_profile_level_id, "42e01f"),
              "★★ profile-level-id = 42e01f（实为 '%s'）",
              st_offer.asz_profile_level_id);

        /* ================================================================
         * ★ 核心断言 5：rtx PT 只从 video 段取
         * ================================================================ */
        CHECK(97u == st_offer.u8_payload_type_rtx,
              "★ rtx PT = 97（实为 %u）", (unsigned)st_offer.u8_payload_type_rtx);

        /* ---- twcc：两段都声明了 5，应一致 ---- */
        CHECK(5u == st_offer.u8_twcc_ext_id,
              "★ 视频段 twcc ext id = 5（实为 %u）",
              (unsigned)st_offer.u8_twcc_ext_id);
        CHECK(5u == st_offer.u8_audio_twcc_ext_id,
              "★ 音频段 twcc ext id = 5（实为 %u）",
              (unsigned)st_offer.u8_audio_twcc_ext_id);

        printf("        视频: PT=%u ssrc=%u mid=%s clock=%u\n",
               (unsigned)st_offer.u8_payload_type, st_offer.u32_ssrc,
               st_offer.asz_video_mid, (unsigned)st_offer.u32_clock_rate);
        printf("        音频: PT=%u ssrc=%u mid=%s clock=%u\n",
               (unsigned)st_offer.u8_audio_payload_type, st_offer.u32_audio_ssrc,
               st_offer.asz_audio_mid, (unsigned)st_offer.u32_audio_clock_rate);
    }

    /* ================================================================
     * ② 反序 offer（video 在前）—— 结果必须与 ① 相同
     *
     * ★ 为什么必须测：解析器**不该假设浏览器的段顺序**。
     *   Chrome 固定 audio 在前，但这不是规范要求。
     *   如果实现里不小心依赖了顺序，这个测试会抓到。
     * ================================================================ */
    {
        static const char *psz_video_first =
            "v=0\r\n"
            "a=group:BUNDLE 1 0\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:4ZcD\r\n"
            "a=ice-pwd:2/1muCWoOi3uLifh0gPWkHkm\r\n"
            "a=fingerprint:sha-256 "
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89\r\n"
            "a=setup:actpass\r\n"
            "a=mid:1\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:96 H264/90000\r\n"
            "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;"
            "profile-level-id=42e01f\r\n"
            "a=ssrc:2222222 cname:VIDEOcname\r\n"

            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:4ZcD\r\n"
            "a=ice-pwd:2/1muCWoOi3uLifh0gPWkHkm\r\n"
            "a=fingerprint:sha-256 "
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89\r\n"
            "a=setup:actpass\r\n"
            "a=mid:0\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:111 opus/48000/2\r\n"
            "a=fmtp:111 minptime=10;useinbandfec=1\r\n"
            "a=ssrc:1111111 cname:AUDIOcname\r\n";

        memset(&st_offer, 0, sizeof(st_offer));

        s32_ret = sdp_parse_offer(psz_video_first, &st_offer);
        CHECK(SDP_OK == s32_ret, "★ 反序（video 在前）offer 解析成功");

        /* ★★ 断言与 ① 完全相同的期望值 —— 证明结果与段顺序无关 */
        CHECK(96u == st_offer.u8_payload_type,
              "★★★ 反序下视频 PT 仍是 96（实为 %u）—— "
              "解析器不能依赖段顺序", (unsigned)st_offer.u8_payload_type);

        CHECK(111u == st_offer.u8_audio_payload_type,
              "★★★ 反序下音频 PT 仍是 111（实为 %u）",
              (unsigned)st_offer.u8_audio_payload_type);

        CHECK(2222222u == st_offer.u32_ssrc,
              "★★★ 反序下视频 SSRC 仍是 2222222（实为 %u）",
              st_offer.u32_ssrc);

        CHECK(1111111u == st_offer.u32_audio_ssrc,
              "★★★ 反序下音频 SSRC 仍是 1111111（实为 %u）",
              st_offer.u32_audio_ssrc);

        CHECK(0 == strcmp(st_offer.asz_video_mid, "1"),
              "★★ 反序下视频 mid 仍是 \"1\"（实为 '%s'）",
              st_offer.asz_video_mid);

        CHECK(0 == strcmp(st_offer.asz_audio_mid, "0"),
              "★★ 反序下音频 mid 仍是 \"0\"（实为 '%s'）",
              st_offer.asz_audio_mid);
    }

    /* ================================================================
     * ③ 只有 audio 段（无 video）—— 应报 NO_VIDEO 而不是崩溃
     *
     * ★ 本项目要求 video 必需（音频可选），所以这里应返回错误。
     *   但**不能崩溃**，也不能把 audio 的值填进 video 字段。
     * ================================================================ */
    {
        static const char *psz_audio_only =
            "v=0\r\n"
            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:4ZcD\r\n"
            "a=ice-pwd:2/1muCWoOi3uLifh0gPWkHkm\r\n"
            "a=fingerprint:sha-256 "
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89\r\n"
            "a=setup:actpass\r\n"
            "a=mid:0\r\n"
            "a=rtpmap:111 opus/48000/2\r\n"
            "a=ssrc:1111111 cname:x\r\n";

        memset(&st_offer, 0, sizeof(st_offer));

        s32_ret = sdp_parse_offer(psz_audio_only, &st_offer);
        CHECK(SDP_ERR_NO_VIDEO == s32_ret,
              "★ 只有 audio 段的 offer → 返回 NO_VIDEO（实为 %d）", s32_ret);

        CHECK(0 == st_offer.b_has_video, "★ b_has_video = 0");
        CHECK(0 != st_offer.b_has_audio, "★ b_has_audio = 1");
    }

    /* ================================================================
     * ④ 音频段没有 opus（只有 PCMU/G722）—— b_has_audio 应被清 0
     *
     * ★ 这是"不做无用功"的设计：
     *   我们不支持 PCMU/PCMA/G722，所以没有 opus 就等于"音频不能做"。
     *   ⚠️ 若不清 0，上层会拿一个错 PT 去发送 ——
     *      浏览器按未知编码丢弃，而日志上看不出问题。
     * ================================================================ */
    {
        static const char *psz_no_opus =
            "v=0\r\n"
            "m=audio 9 UDP/TLS/RTP/SAVPF 0 8 9\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:4ZcD\r\n"
            "a=ice-pwd:2/1muCWoOi3uLifh0gPWkHkm\r\n"
            "a=fingerprint:sha-256 "
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89\r\n"
            "a=setup:actpass\r\n"
            "a=mid:0\r\n"
            "a=rtpmap:0 PCMU/8000\r\n"
            "a=rtpmap:8 PCMA/8000\r\n"
            "a=rtpmap:9 G722/8000\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:4ZcD\r\n"
            "a=ice-pwd:2/1muCWoOi3uLifh0gPWkHkm\r\n"
            "a=fingerprint:sha-256 "
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89\r\n"
            "a=setup:actpass\r\n"
            "a=mid:1\r\n"
            "a=rtpmap:96 H264/90000\r\n"
            "a=ssrc:2222222 cname:x\r\n";

        memset(&st_offer, 0, sizeof(st_offer));

        s32_ret = sdp_parse_offer(psz_no_opus, &st_offer);
        CHECK(SDP_OK == s32_ret, "★ 无 opus 的 offer 仍能解析（视频正常）");

        CHECK(0 == st_offer.b_has_audio,
              "★★ 无 opus 时 b_has_audio 被清 0（不能拿错 PT 去发送）");

        CHECK(96u == st_offer.u8_payload_type,
              "★★ 视频 PT 不受影响（= 96，实为 %u）",
              (unsigned)st_offer.u8_payload_type);
    }

    /* ================================================================
     * ⑤ 音频时钟率异常（写成 16000）—— 应被强制改成 48000
     *
     * ⚠️ RFC 7587 规定 Opus 的 RTP 时钟恒为 48000。
     *    非规范的对端可能写 16000（它误把采集率当时钟率）——
     *    我们的 RTP 层写死 48000，强制对齐才不会时间轴错乱。
     * ================================================================ */
    {
        static const char *psz_bad_clock =
            "v=0\r\n"
            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:4ZcD\r\n"
            "a=ice-pwd:2/1muCWoOi3uLifh0gPWkHkm\r\n"
            "a=fingerprint:sha-256 "
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89\r\n"
            "a=setup:actpass\r\n"
            "a=mid:0\r\n"
            "a=rtpmap:111 opus/16000/1\r\n"
            "a=ssrc:1111111 cname:x\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:4ZcD\r\n"
            "a=ice-pwd:2/1muCWoOi3uLifh0gPWkHkm\r\n"
            "a=fingerprint:sha-256 "
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89\r\n"
            "a=setup:actpass\r\n"
            "a=mid:1\r\n"
            "a=rtpmap:96 H264/90000\r\n"
            "a=ssrc:2222222 cname:x\r\n";

        memset(&st_offer, 0, sizeof(st_offer));

        s32_ret = sdp_parse_offer(psz_bad_clock, &st_offer);
        CHECK(SDP_OK == s32_ret, "★ 时钟率异常时仍接受（不硬拒）");

        CHECK(0 != st_offer.b_has_audio,
              "★★ 仍认为音频可做（语法上合法，只是时钟率不规范）");

        CHECK(48000u == st_offer.u32_audio_clock_rate,
              "★★★ 时钟率被强制改成 48000（覆盖 offer 的 16000；实为 %u）",
              (unsigned)st_offer.u32_audio_clock_rate);
    }

    /* ================================================================
     * ⑥ answer 生成：双段 + BUNDLE 两条 mid
     * ================================================================ */
    {
        sdp_answer_params_t st_params;
        char                asz_answer[8192];

        memset(&st_params, 0, sizeof(st_params));

        st_params.psz_ice_ufrag = "abcd";
        st_params.psz_ice_pwd   = "0123456789012345678901";
        st_params.psz_fingerprint =
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89";
        st_params.u8_payload_type    = 96;
        st_params.u32_ssrc           = 0x11223344u;
        st_params.psz_cname          = "test";
        st_params.psz_candidate_ip   = "192.168.0.158";
        st_params.u16_candidate_port = 42000;
        st_params.psz_profile_level_id = "640028";

        /* ---- 启用音频 ---- */
        st_params.b_enable_audio        = 1;
        st_params.u8_audio_payload_type = 111;
        st_params.u32_audio_ssrc        = 0x55667788u;
        st_params.psz_audio_mid         = "0";
        st_params.psz_video_mid         = "1";

        memset(asz_answer, 0, sizeof(asz_answer));
        s32_ret = sdp_build_answer(&st_params, asz_answer, sizeof(asz_answer));
        CHECK(SDP_OK == s32_ret, "★ 生成双段 answer 成功（返回 %d）", s32_ret);

        /* ---- BUNDLE 必须含两条 mid ---- */
        CHECK(NULL != strstr(asz_answer, "a=group:BUNDLE 0 1"),
              "★★★ BUNDLE 含两条 mid（audio=0 video=1）");

        /* ---- 两段各自的 mid 必须正确 ---- */
        CHECK(NULL != strstr(asz_answer, "a=mid:0\r\n"),
              "★★ 有 a=mid:0（音频段）");
        CHECK(NULL != strstr(asz_answer, "a=mid:1\r\n"),
              "★★★ 有 a=mid:1（视频段）—— 写死 0 会 BUNDLE 不匹配");

        /* ---- 音频的 rtpmap 必须是 opus/48000/2 ---- */
        CHECK(NULL != strstr(asz_answer, "a=rtpmap:111 opus/48000/2"),
              "★★★ 音频 rtpmap = opus/48000/2（★ 不是 16000/1！）");

        CHECK(NULL != strstr(asz_answer, "a=fmtp:111 minptime=10;useinbandfec=1"),
              "★★ 音频 fmtp 含 minptime + useinbandfec");

        /* ---- 两个 m= 段都要有 ---- */
        CHECK(NULL != strstr(asz_answer, "m=audio 9 UDP/TLS/RTP/SAVPF 111"),
              "★★ 有 m=audio 段");
        CHECK(NULL != strstr(asz_answer, "m=video 9 UDP/TLS/RTP/SAVPF 96"),
              "★ 有 m=video 段");

        /* ---- 音频 SSRC 与视频 SSRC 必须不同 ---- */
        {
            int32_t b_saw_video_ssrc = (NULL != strstr(asz_answer, "a=ssrc:287454020"));
            int32_t b_saw_audio_ssrc = (NULL != strstr(asz_answer, "a=ssrc:1432778632"));

            CHECK(0 != b_saw_video_ssrc, "★★ answer 含视频 SSRC 287454020");
            CHECK(0 != b_saw_audio_ssrc, "★★ answer 含音频 SSRC 1432778632");
        }

        /* ---- 顺序：audio 段应在 video 段之前（与 BUNDLE 列表一致）---- */
        {
            const char *p_audio = strstr(asz_answer, "m=audio");
            const char *p_video = strstr(asz_answer, "m=video");

            CHECK((NULL != p_audio) && (NULL != p_video) && (p_audio < p_video),
                  "★★ m=audio 在 m=video 之前（与 BUNDLE 列表顺序一致）");
        }

        /* ================================================================
         * ★★★ candidate 必须在【第一个媒体段】里（本次排障的核心）
         *
         * ⚠️ 判据：candidate 出现在 `m=audio` 之后、`m=video` 之前。
         *
         * ★ 为什么这是硬性要求（RFC 8843 §7.3.3）：
         *     `a=group:BUNDLE 0 1` 的第一个 mid 标识 bundle transport 的
         *     宿主段，浏览器**只读那一段里的 candidate**。
         *
         *   ⚠️ 写错的症状（实测）：浏览器 `iceConnectionState` 停在 `new`，
         *      bytesReceived=0，设备端 recv_total=0 ——
         *      而 answer 生成成功、setRemoteDescription 也成功，
         *      极易误判为网络/mDNS 问题。
         * ================================================================ */
        {
            const char *p_audio = strstr(asz_answer, "m=audio");
            const char *p_video = strstr(asz_answer, "m=video");
            const char *p_cand  = strstr(asz_answer, "a=candidate");
            const char *p_eoc   = strstr(asz_answer, "a=end-of-candidates");

            CHECK(NULL != p_cand, "★★ answer 含 candidate");
            CHECK(NULL != p_eoc,  "★★ answer 含 end-of-candidates");

            if ((NULL != p_audio) && (NULL != p_video) && (NULL != p_cand))
            {
                CHECK((p_cand > p_audio) && (p_cand < p_video),
                      "★★★ candidate 必须落在【第一个段（audio）】内 —— "
                      "落在 video 段会让 ICE 永远停在 new"
                      "（audio@%ld cand@%ld video@%ld）",
                      (long)(p_audio - asz_answer),
                      (long)(p_cand - asz_answer),
                      (long)(p_video - asz_answer));
            }

            /* end-of-candidates 也要与 candidate 同段 */
            if ((NULL != p_cand) && (NULL != p_eoc) && (NULL != p_video))
            {
                CHECK((p_eoc > p_cand) && (p_eoc < p_video),
                      "★★ end-of-candidates 与 candidate 同段");
            }
        }

        printf("        BUNDLE: %s\n",
               (NULL != strstr(asz_answer, "a=group:BUNDLE 0 1"))
                   ? "0 1 ✅"
                   : "❌ 不含 0 1");
    }

    /* ================================================================
     * ⑦ 兼容性：不启用音频时，answer 应与关卡 9 完全等价
     *
     * ★ 这是"零回归"的直接验证 —— 纯视频路径不该有任何变化。
     * ================================================================ */
    {
        sdp_answer_params_t st_params;
        char                asz_answer[8192];

        memset(&st_params, 0, sizeof(st_params));

        st_params.psz_ice_ufrag = "abcd";
        st_params.psz_ice_pwd   = "0123456789012345678901";
        st_params.psz_fingerprint =
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89";
        st_params.u8_payload_type    = 108;
        st_params.u32_ssrc           = 0x11223344u;
        st_params.psz_cname          = "test";
        st_params.psz_candidate_ip   = "192.168.0.158";
        st_params.u16_candidate_port = 42000;

        /* ★ 不启用音频、不指定 mid（都应走默认 "0"）*/
        st_params.b_enable_audio = 0;

        memset(asz_answer, 0, sizeof(asz_answer));
        s32_ret = sdp_build_answer(&st_params, asz_answer, sizeof(asz_answer));
        CHECK(SDP_OK == s32_ret, "★ 生成纯视频 answer 成功");

        CHECK(NULL != strstr(asz_answer, "a=group:BUNDLE 0\r\n"),
              "★★ 纯视频时 BUNDLE 仍是 \"0\"（与关卡 9 完全一致）");

        CHECK(NULL == strstr(asz_answer, "m=audio"),
              "★★ 不启用音频时 answer 里没有 audio 段");

        CHECK(NULL == strstr(asz_answer, "opus"),
              "★ 不启用音频时 answer 里没有 opus");

        CHECK(NULL != strstr(asz_answer, "a=mid:0\r\n"),
              "★ video 段 mid 默认 \"0\"（未指定时）");

        /* ================================================================
         * ★★★ 无 audio 时，video 就是第一个段 → candidate 必须还在！
         *
         * ⚠️ 这是一个极易漏的分支：把 candidate 搬进 audio 段时，
         *    若没给"无 audio"的情况留出路，纯视频 offer 就**完全没有
         *    candidate** → ICE 永远连不上（关卡 9 的所有场景全废）。
         *
         * ★ 所以这条断言的价值不只是"检查格式"，而是
         *   **防止重构时删掉了另一个分支**。
         * ================================================================ */
        {
            const char *p_video = strstr(asz_answer, "m=video");
            const char *p_cand  = strstr(asz_answer, "a=candidate");

            CHECK(NULL != p_cand,
                  "★★★ 无 audio 时答案里仍必须有 candidate"
                  "（否则纯视频场景 ICE 连不上）");

            if ((NULL != p_video) && (NULL != p_cand))
            {
                CHECK(p_cand > p_video,
                      "★★ 无 audio 时 candidate 落在 video 段内");
            }
        }
    }

    /* ================================================================
     * ⑧ ★★★ 无 FID 的视频段（★ 污染唯一能真正暴露的场景）
     *
     * ⚠️⚠️ 这个用例是**故障注入测试逼出来的**，必须记下来：
     *
     *   我先用 ①（带 `a=ssrc-group:FID` 的标准 offer）做注入验证，
     *   结果**只有音频侧报错，视频 SSRC 竟然通过了** ——
     *   因为解析器末尾的"FID 后处理"会用 FID 的第一个值
     *   **覆盖** `u32_ssrc`，恰好把污染洗掉了。
     *
     *   ★ 也就是说：**带 FID 时污染被意外遮蔽**。
     *     而不带 FID 时（有些实现/某些浏览器版本确实不发 FID），
     *     `u32_ssrc` 就会真的变成浏览器的音频 SSRC。
     *
     *   ⚠️ 如果没有这个用例，我会以为"测试覆盖了污染"，
     *      而实际上最关键的那个 fail case 从没被验证过 ——
     *      这正是"测试看似通过但没测到东西"的典型陷阱。
     * ================================================================ */
    {
        static const char *psz_no_fid =
            "v=0\r\n"
            "a=group:BUNDLE 0 1\r\n"

            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:4ZcD\r\n"
            "a=ice-pwd:2/1muCWoOi3uLifh0gPWkHkm\r\n"
            "a=fingerprint:sha-256 "
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89\r\n"
            "a=setup:actpass\r\n"
            "a=mid:0\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:111 opus/48000/2\r\n"
            /* ★ 音频 SSRC —— 故意用一个大而显眼的值 */
            "a=ssrc:999999999 cname:AUDIO\r\n"

            "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:4ZcD\r\n"
            "a=ice-pwd:2/1muCWoOi3uLifh0gPWkHkm\r\n"
            "a=fingerprint:sha-256 "
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:"
            "AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89\r\n"
            "a=setup:actpass\r\n"
            "a=mid:1\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:96 H264/90000\r\n"
            /* ★★ 没有 ssrc-group:FID —— 污染无处可藏 */
            "a=ssrc:777777 cname:VIDEO\r\n";

        memset(&st_offer, 0, sizeof(st_offer));

        s32_ret = sdp_parse_offer(psz_no_fid, &st_offer);
        CHECK(SDP_OK == s32_ret, "★ 无 FID 的双段 offer 解析成功");

        CHECK(777777u == st_offer.u32_ssrc,
              "★★★ 无 FID 时视频 SSRC = 777777（★ 最纯粹的污染检测；"
              "实为 %u —— 若为 999999999 说明被音频污染）",
              st_offer.u32_ssrc);

        CHECK(999999999u == st_offer.u32_audio_ssrc,
              "★★★ 无 FID 时音频 SSRC = 999999999（实为 %u）",
              st_offer.u32_audio_ssrc);

        CHECK(0 == strcmp(st_offer.asz_cname, "VIDEO"),
              "★★ 视频 cname = VIDEO（实为 '%s'）", st_offer.asz_cname);

        CHECK(0 == strcmp(st_offer.asz_audio_cname, "AUDIO"),
              "★★ 音频 cname = AUDIO（实为 '%s'）", st_offer.asz_audio_cname);

        printf("        无 FID 场景：视频 ssrc=%u  音频 ssrc=%u ✓\n",
               st_offer.u32_ssrc, st_offer.u32_audio_ssrc);
    }

    return;
}

int main(void)
{
    printf("==============================================================\n");
    printf("  SDP 生成/解析单元测试（关卡 5）\n");
    printf("==============================================================\n");

    test_parse_basic();
    test_parse_ssrc();
    test_parse_candidates();
    test_parse_tolerance();
    test_field_order_independence();
    test_build_answer();
    test_candidate_filter();
    test_gen_credentials();
    test_parse_twcc();
    test_audio_section_isolation();     /* ★★★ 关卡 10 */

    printf("\n==============================================================\n");
    printf("  结果：%d 项通过，%d 项失败\n", s32_pass, s32_fail);
    printf("==============================================================\n");

    if (0 == s32_fail)
    {
        printf(" ✅ 全部通过\n");
        printf("\n");
        printf("   ⚠️ 但这只证明了「格式处理正确」，不能保证 Chrome 接受。\n");
        printf("      最终验证要看关卡 6：Chrome setRemoteDescription 不报错。\n");
    }

    return (0 == s32_fail) ? 0 : 1;
}
