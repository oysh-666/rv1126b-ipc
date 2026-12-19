/**
 * @file    test_rtsp_protocol.c
 * @brief   RTSP 纯协议层单测（★ 宿主机运行，不需要板子）
 * @author  oysh
 * @date    2026-10-14
 *
 * ================================================================
 * 覆盖什么
 * ================================================================
 *
 *   ① rtsp_reply_build()    响应信封构造
 *                           （状态行 / CSeq / Session / 附加头 / 结束空行）
 *   ② rtsp_frame_extract()  接收侧帧边界解析
 *                           （文本请求 vs TCP 交织帧 vs 半包）
 *
 * ================================================================
 * 为什么这两个函数值得单测
 * ================================================================
 *
 * 它们是本模块【最容易出错、且最难现场定位】的两处：
 *
 *   · 响应漏了 CSeq 或结束空行 → 客户端一直等，服务端日志毫无异常；
 *   · 交织帧被误当文本解析   → "一批 unsupported method 挤在同一毫秒"，
 *                              且消费长度错位导致后续请求连环失败。
 *
 * 两者原先都埋在 epoll 线程的大函数里，只能靠真客户端连上来验证。
 * 抽成纯函数后（重构 2026-10），可以在宿主机上穷举边界。
 *
 * ★ 本文件只依赖 libc —— 不碰 socket、不碰线程。
 *
 * 编译 / 运行：app/tools/build.sh rtsp
 */

#include "lib/net/rtsp/rtsp_internal.h"

#include <stdio.h>
#include <string.h>

/* ================================================================
 * 链接桩
 * ================================================================
 *
 * ★ 本单测只链接 rtsp_protocol.c（纯协议层），不链接 rtsp_session.c /
 *   rtsp_server.c（它们要 socket、epoll、线程）。
 *   但 rtsp_protocol.c 里的 rtsp_protocol_build_sdp() 会调用下面这个
 *   函数（缓存为空时现场扫队列补参数集）—— 那是运行时行为，
 *   与本次要测的两个纯函数无关，所以给个空实现满足链接即可。
 *
 * ⚠️ 若将来有人把 build_sdp 也纳入单测，需要把这个桩换成真实逻辑
 *    （或改为链接 rtsp_session.c）。
 */
int32_t rtsp_session_scan_queue_for_parameter_set(rtsp_server_t *pst_server)
{
    (void)pst_server;
    return 0;       /* 0 = 队列中暂无关键帧（与真实实现的"没找到"一致）*/
}

/* ================================================================
 * 测试框架（与 lib/ 下其它单测保持同一风格）
 * ================================================================ */

static int32_t g_checks = 0;
static int32_t g_failures = 0;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        g_checks++;                                                         \
        if (!(cond)) {                                                      \
            printf("    ✗ %s   (line %d)\n", (msg), __LINE__);              \
            g_failures++;                                                   \
        }                                                                   \
    } while (0)

/* ================================================================
 * ① 响应构造
 * ================================================================ */

static void test_reply_envelope(void)
{
    char    astr_buf[RTSP_REPLY_BYTES_MAX];
    int32_t s32_len;

    printf("\n① 响应信封：状态行 → CSeq → [Session] → [附加头] → 空行\n");

    /* ---- 错误响应：不带 Session ---- */
    s32_len = rtsp_reply_build(astr_buf, sizeof(astr_buf), NULL, 7, 455,
                              "Method Not Valid In This State", NULL, NULL);

    CHECK(s32_len > 0, "455 构造成功");
    CHECK((size_t)s32_len == strlen(astr_buf),
          "★ 返回值就是实际长度（调用方据此发送，不用 strlen）");
    CHECK(NULL != strstr(astr_buf,
                         "RTSP/1.0 455 Method Not Valid In This State\r\n"),
          "状态行正确");
    CHECK(NULL != strstr(astr_buf, "CSeq: 7\r\n"),
          "★ CSeq 被回显（漏了客户端会一直等）");
    CHECK(NULL == strstr(astr_buf, "Session:"),
          "★ 错误响应不带 Session 头");
    CHECK(NULL != strstr(astr_buf, "\r\n\r\n"),
          "★ 以空行结束（缺了客户端认为响应未结束）");
    CHECK('\r' == astr_buf[s32_len - 2] && '\n' == astr_buf[s32_len - 1],
          "★ 缓冲末尾确实是 \\r\\n");

    /* ---- 200 响应：带 Session 与附加头 ---- */
    s32_len = rtsp_reply_build(astr_buf, sizeof(astr_buf), "ABC123", 9, 200,
                              "OK",
                              "RTP-Info: url=rtsp://x/track1;seq=0;rtptime=0\r\n",
                              NULL);

    CHECK(s32_len > 0, "200 构造成功");
    CHECK(NULL != strstr(astr_buf, "RTSP/1.0 200 OK\r\n"), "状态行正确");
    CHECK(NULL != strstr(astr_buf, "Session: ABC123\r\n"), "带 Session 头");
    CHECK(NULL != strstr(astr_buf, "RTP-Info:"), "带附加头");

    /* ★ 顺序断言：Session 必须在附加头之前（协议约定） */
    {
        const char *pstr_session = strstr(astr_buf, "Session:");
        const char *pstr_extra   = strstr(astr_buf, "RTP-Info:");

        CHECK((NULL != pstr_session) && (NULL != pstr_extra) &&
              (pstr_session < pstr_extra),
              "★ Session 排在附加头之前");
    }

    /* ---- 参数校验 ---- */
    CHECK(rtsp_reply_build(NULL, 100u, NULL, 1, 200, "OK", NULL, NULL) < 0,
          "str_buf=NULL 应失败");
    CHECK(rtsp_reply_build(astr_buf, 0u, NULL, 1, 200, "OK", NULL, NULL) < 0,
          "容量=0 应失败");
    CHECK(rtsp_reply_build(astr_buf, sizeof(astr_buf), NULL, 1, 200, NULL,
                           NULL, NULL) < 0,
          "str_reason=NULL 应失败");
}

static void test_reply_buffer_guard(void)
{
    char    astr_small[32];
    int32_t s32_len;

    printf("\n② 缓冲不足必须【失败】而不是截断\n");

    s32_len = rtsp_reply_build(astr_small, sizeof(astr_small), "SESSION", 12345,
                              200, "OK", "Content-Length: 999999\r\n", NULL);

    CHECK(s32_len < 0,
          "★ 缓冲不足返回 -1（截断的响应会让客户端解析错位，更难查）");
}

/**
 * ★★ 带【正文】的响应 —— 这是重构里踩到的真实回归，所以单测必须覆盖。
 *
 * 回归现象：把 SDP 拼进"附加头"后，构造出的是
 *     RTSP/1.0 200 OK\r\nCSeq: 2\r\nContent-Length: 227\r\nv=0\r\n...
 * 即【头区与正文之间没有空行】，而头的终止空行落到了整个响应末尾。
 * 客户端按 Content-Length 等正文 → 永远等不到 → 超时
 * （实测 ffprobe/自写客户端都在 DESCRIBE 卡死）。
 *
 * 根因：空行是"头区结束"的标记，必须紧跟最后一个头，
 *       而不能放在正文之后。所以正文必须与附加头分开传。
 */
static void test_reply_body(void)
{
    char        astr_buf[RTSP_REPLY_BYTES_MAX];
    int32_t     s32_len;
    const char *pstr_sdp = "v=0\r\no=- 1 1 IN IP4 0.0.0.0\r\n"
                           "m=video 0 RTP/AVP 96\r\n"
                           "a=control:track1\r\n";
    const char *pstr_sep;

    printf("\n② 带正文的响应（DESCRIBE 的 SDP） —— 回归用例\n");

    s32_len = rtsp_reply_build(astr_buf, sizeof(astr_buf), "SESS1", 2, 200,
                              "OK",
                              "Content-Type: application/sdp\r\n"
                              "Content-Length: 62\r\n",
                              pstr_sdp);

    CHECK(s32_len > 0, "构造成功");
    CHECK((size_t)s32_len == strlen(astr_buf),
          "返回长度 = 实际长度（调用方据此发送）");

    /* ★★ 核心断言：头区与正文之间必须有空行 */
    pstr_sep = strstr(astr_buf, "\r\n\r\n");
    CHECK(NULL != pstr_sep, "★ 头区以空行结束（缺了客户端会一直等正文）");

    if (NULL != pstr_sep)
    {
        const char *pstr_body = pstr_sep + 4;

        CHECK(0 == strcmp(pstr_body, pstr_sdp),
              "★★ 正文紧跟在空行【之后】（回归：曾把正文并进头区，"
              "导致空行落到整个响应末尾 → DESCRIBE 超时）");
        CHECK(NULL == strstr(astr_buf, "Content-Length: 62\r\nv=0"),
              "★★ 头区里【没有】混入正文（这个串就是回归时的坏形态）");
    }

    /* 无正文时不该有多余空行 */
    s32_len = rtsp_reply_build(astr_buf, sizeof(astr_buf), "SESS1", 3, 200,
                              "OK", NULL, NULL);
    CHECK(s32_len > 0, "无附加头/无正文：构造成功");
    CHECK(0 == strcmp(astr_buf, "RTSP/1.0 200 OK\r\nCSeq: 3\r\n"
                                "Session: SESS1\r\n\r\n"),
          "★ 最简响应形状精确：状态行+CSeq+Session+空行");

    /* ★ 空 session_id 不应产生 `Session: ` 空值头 */
    s32_len = rtsp_reply_build(astr_buf, sizeof(astr_buf), "", 4, 200,
                              "OK", NULL, NULL);
    CHECK(s32_len > 0, "空 session_id：构造成功");
    CHECK(NULL == strstr(astr_buf, "Session:"),
          "★ 空 session_id 不输出 Session 头"
          "（SETUP 前会出现，空值头会让 VLC 反复重试）");
    CHECK(NULL == strstr(astr_buf, "Session: \r\n"),
          "★ 没有 'Session: ' 这种空值头");
}

/* ================================================================
 * ② 帧边界解析
 * ================================================================ */

/** 小工具：跑一次 extract 并打印结果 */
static rtsp_frame_kind_e extract_of(const char *pstr_data, uint32_t u32_len,
                                    uint32_t *pu32_frame_bytes,
                                    uint32_t *pu32_channel)
{
    return rtsp_frame_extract((const uint8_t *)pstr_data, u32_len,
                              pu32_frame_bytes, pu32_channel);
}

static void test_extract_text(void)
{
    uint32_t          u32_bytes = 0u;
    uint32_t          u32_chan  = 0u;
    rtsp_frame_kind_e en_kind;
    const char       *pstr_req = "OPTIONS rtsp://192.168.1.1:554/cam/main "
                                 "RTSP/1.0\r\nCSeq: 1\r\n\r\n";

    printf("\n③ 文本请求的边界识别\n");

    /* ---- 完整一条 ---- */
    en_kind = extract_of(pstr_req, (uint32_t)strlen(pstr_req),
                         &u32_bytes, &u32_chan);
    CHECK(RTSP_FRAME_TEXT == en_kind, "完整请求 → TEXT");
    CHECK(u32_bytes == strlen(pstr_req), "★ 长度覆盖整条请求（含尾部空行）");

    /* ---- 半包：差最后 1 个字节 ---- */
    en_kind = extract_of(pstr_req, (uint32_t)strlen(pstr_req) - 1u,
                         &u32_bytes, &u32_chan);
    CHECK(RTSP_FRAME_NONE == en_kind, "★ 差 1 字节 → NONE（等下次 recv）");

    /* ---- 只有 \r\n\r（3 字节）---- */
    en_kind = extract_of("\r\n\r", 3u, &u32_bytes, &u32_chan);
    CHECK(RTSP_FRAME_NONE == en_kind, "只有 \\r\\n\\r → NONE");

    /* ---- 开头就是 \r\n\r\n：空请求体也要能切出来（长度 4）---- */
    en_kind = extract_of("\r\n\r\n", 4u, &u32_bytes, &u32_chan);
    CHECK(RTSP_FRAME_TEXT == en_kind, "开头即空行 → TEXT");
    CHECK(4u == u32_bytes, "★ 长度 = 4（否则调用方游标不前进会死循环）");

    /* ---- 粘包：两条请求连着 ---- */
    {
        char     astr_two[256];
        uint32_t u32_first;

        (void)snprintf(astr_two, sizeof(astr_two), "%s%s", pstr_req, pstr_req);
        u32_first = (uint32_t)strlen(pstr_req);

        en_kind = extract_of(astr_two, (uint32_t)strlen(astr_two),
                             &u32_bytes, &u32_chan);
        CHECK(RTSP_FRAME_TEXT == en_kind, "粘包 → 先切出第一条");
        CHECK(u32_bytes == u32_first,
              "★ 只吃第一条，剩下留给下一轮（pipelining）");
    }

    /* ---- 防御：请求体内含 0x00 也要能正确切分 ----
     * ★ 这是不用 strstr 的理由：strstr 遇 NUL 会提前停止。*/
    {
        const char astr_bin[] = { 'A', '\0', 'B', '\r', '\n', '\r', '\n' };

        en_kind = extract_of(astr_bin, sizeof(astr_bin), &u32_bytes, &u32_chan);
        CHECK(RTSP_FRAME_TEXT == en_kind, "★ 含 0x00 也能切分（不用 strstr）");
        CHECK(7u == u32_bytes, "长度 = 7");
    }
}

static void test_extract_interleaved(void)
{
    uint32_t          u32_bytes = 0u;
    uint32_t          u32_chan  = 0u;
    rtsp_frame_kind_e en_kind;

    printf("\n④ TCP 交织帧（客户端反向发来的 RTCP）的边界识别\n");

    /* ---- 完整帧：'$' ch=0 len=0x0010 + 16 字节载荷 ---- */
    {
        uint8_t au8_frame[4 + 16];

        au8_frame[0] = (uint8_t)RTSP_INTERLEAVED_MAGIC;
        au8_frame[1] = 0u;
        au8_frame[2] = 0x00u;
        au8_frame[3] = 0x10u;
        (void)memset(&au8_frame[4], 0xAA, 16u);

        en_kind = rtsp_frame_extract(au8_frame, sizeof(au8_frame), &u32_bytes,
                                     &u32_chan);
        CHECK(RTSP_FRAME_INTERLEAVED == en_kind, "完整交织帧 → INTERLEAVED");
        CHECK(20u == u32_bytes, "★ 长度 = 4 头 + 16 载荷");
        CHECK(0u == u32_chan, "channel = 0");

        /* ---- 载荷不全 ---- */
        en_kind = rtsp_frame_extract(au8_frame, sizeof(au8_frame) - 1u,
                                     &u32_bytes, &u32_chan);
        CHECK(RTSP_FRAME_NONE == en_kind, "★ 载荷不全 → NONE（不能提前消费）");
    }

    /* ---- 帧头不全：只有 3 字节 ---- */
    {
        uint8_t au8_part[3] = { (uint8_t)RTSP_INTERLEAVED_MAGIC, 0u, 0x00u };

        en_kind = rtsp_frame_extract(au8_part, sizeof(au8_part), &u32_bytes,
                                     &u32_chan);
        CHECK(RTSP_FRAME_NONE == en_kind, "帧头不全 → NONE");
    }

    /* ---- ★★ 空载荷帧：必须当成一帧返回（长度 4），否则死循环 ---- */
    {
        uint8_t au8_empty[4] = { (uint8_t)RTSP_INTERLEAVED_MAGIC, 0u, 0x00u,
                                 0x00u };

        en_kind = rtsp_frame_extract(au8_empty, sizeof(au8_empty), &u32_bytes,
                                     &u32_chan);
        CHECK(RTSP_FRAME_INTERLEAVED == en_kind, "空载荷交织帧 → INTERLEAVED");
        CHECK(4u == u32_bytes,
              "★★ 长度 = 4（不推进游标会死循环 —— 调用方据长度跳过）");
    }

    /* ---- 交织帧后面跟着文本请求（混排）---- */
    {
        uint8_t  au8_mix[4 + 8 + 64];
        uint32_t u32_used = 0u;
        const char *pstr_req = "OPTIONS x RTSP/1.0\r\n\r\n";

        au8_mix[0] = (uint8_t)RTSP_INTERLEAVED_MAGIC;
        au8_mix[1] = 1u;
        au8_mix[2] = 0x00u;
        au8_mix[3] = 0x08u;
        (void)memset(&au8_mix[4], 0x55, 8u);
        u32_used = 12u;
        (void)memcpy(&au8_mix[u32_used], pstr_req, strlen(pstr_req));
        u32_used += (uint32_t)strlen(pstr_req);

        /* 第一轮：应切出交织帧 */
        en_kind = rtsp_frame_extract(au8_mix, u32_used, &u32_bytes, &u32_chan);
        CHECK(RTSP_FRAME_INTERLEAVED == en_kind, "混排：先切出交织帧");
        CHECK(12u == u32_bytes, "交织帧长度 = 12");
        CHECK(1u == u32_chan, "channel = 1");

        /* 第二轮：跳过它之后应切出文本请求 */
        en_kind = rtsp_frame_extract(&au8_mix[u32_bytes], u32_used - u32_bytes,
                                     &u32_bytes, &u32_chan);
        CHECK(RTSP_FRAME_TEXT == en_kind,
              "★ 混排：跳过交织帧后能正确切出文本请求"
              "（原实现在这里把二进制垃圾当成请求行）");
    }
}

static void test_extract_guard(void)
{
    uint32_t u32_bytes = 0u;
    uint32_t u32_chan  = 0u;

    printf("\n⑤ 参数与空缓冲防御\n");

    CHECK(RTSP_FRAME_NONE == rtsp_frame_extract(NULL, 10u, &u32_bytes,
                                                &u32_chan),
          "buf=NULL → NONE");
    CHECK(RTSP_FRAME_NONE == rtsp_frame_extract((const uint8_t *)"$", 1u, NULL,
                                                &u32_chan),
          "frame_bytes=NULL → NONE");
    CHECK(RTSP_FRAME_NONE == rtsp_frame_extract((const uint8_t *)"$", 1u,
                                                &u32_bytes, NULL),
          "channel=NULL → NONE");
    CHECK(RTSP_FRAME_NONE == rtsp_frame_extract((const uint8_t *)"x", 0u,
                                                &u32_bytes, &u32_chan),
          "available=0 → NONE");
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("\n");
    printf("################################################################\n");
    printf("  RTSP 纯协议层单测（rtsp_reply_build / rtsp_frame_extract）\n");
    printf("################################################################\n");

    test_reply_envelope();
    test_reply_buffer_guard();
    test_reply_body();
    test_extract_text();
    test_extract_interleaved();
    test_extract_guard();

    printf("\n----------------------------------------------------------------\n");
    if (0 == g_failures)
    {
        printf("  全部通过：%d 项断言\n", g_checks);
    }
    else
    {
        printf("  失败 %d / %d 项断言\n", g_failures, g_checks);
    }
    printf("----------------------------------------------------------------\n\n");

    return (0 == g_failures) ? 0 : 1;
}
