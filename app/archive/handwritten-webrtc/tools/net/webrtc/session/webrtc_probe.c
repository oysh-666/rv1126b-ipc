/**
 * @file    webrtc_probe.c
 * @brief   WebRTC 会话的独立测试程序（★ 不需要板子、不需要摄像头）
 * @author  oysh
 * @date    2026-09-20
 *
 * 用法：
 *   ./webrtc_probe [udp端口] [http端口] [证书] [私钥]
 *
 * 例：
 *   ./webrtc_probe 42000 8000                       # 自动生成证书
 *   ./webrtc_probe 42000 8000 /tmp/dtls.crt /tmp/dtls.key
 *
 * ==================== 为什么需要这个程序 ====================
 *
 *   cam_media 依赖 V4L2 + MPP + RKAIQ —— 开发机上全都没有，
 *   所以【信令链路】这一步没法在开发机验证，只能上板试。
 *
 *   但"上板试"代价很高（刷机 + 排查），而信令链路的 bug
 *   （SDP 字段错、HTTP 解析错、指纹不一致）在开发机上就能抓出来。
 *
 *   本程序的做法：
 *     · 不要摄像头 —— 媒体源用【合成的假帧】（一个最小 H.264 帧）
 *     · 不要 MPP —— 不做编码，直接把假帧当成"已编码码流"
 *     · 保留【全部】WebRTC 逻辑：socket / STUN / DTLS / SRTP / SDP / HTTP
 *
 *   于是可以：
 *     ① 用 Python 脚本验证信令（webrtc_client_probe.py）
 *     ② 用 openssl s_client 验证 DTLS
 *     ③ 用 Wireshark 抓包看 SRTP 包格式
 *
 * ==================== 它验证不了的 ====================
 *
 *   · 真实的 H.264 码流（这里发的是假数据，浏览器解不出画面）
 *   · stream_queue 与编码器的配合（那部分 RTSP 已经验过了）
 *   → 所以本程序通过 ≠ 出画面。但本程序失败 → 一定出不了画面。
 */

#include "cam_log.h"
#include "stream_queue.h"
#include "webrtc/http/webrtc_http.h"
#include "webrtc/server/webrtc_server.h"
#include "webrtc/session/webrtc_session.h"

#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
/* ============================ 全局 ============================ */

static volatile sig_atomic_t g_s32_stop = 0;

static void on_signal(int32_t s32_sig)
{
    (void)s32_sig;
    g_s32_stop = 1;
}

/* ============================ 日志 ============================ */

static void on_log(const char *psz_line, void *p_user)
{
    (void)p_user;
    printf("[webrtc] %s\n", psz_line);
    (void)fflush(stdout);
}

/* ============================ 合成帧推送 ============================ */

/**
 * @brief 造一个最小的 H.264 关键帧（Annex-B）
 *
 * 结构：起始码 + SPS + 起始码 + PPS + 起始码 + IDR
 *
 * ★ 为什么需要它（原版探针的盲区）：
 *   没有它 → 服务端永远不发包 → 永远不会收到 ICMP Port Unreachable
 *   → 【测不出"客户端断开杀死收包线程"这个 bug】。
 *
 *   有了它，服务端的发送路径（RTP 打包 → SRTP → sendto）就被激活，
 *   于是客户端一断开就会产生 ICMP，收包线程的容错逻辑才被真正检验。
 *
 * ⚠️ 这是【假数据】—— 浏览器解不出画面（param 集是瞎编的），
 *    但"包格式正确、SRTP 加密正确、seq/timestamp 递增"都成立，
 *    足够驱动收包/发送两侧的代码路径。
 */
#define FAKE_FRAME_BYTES    (4096u)

static void build_fake_idr(uint8_t *pu8_out, uint32_t *pu32_len,
                           uint32_t u32_payload_bytes, int32_t b_is_key)
{
    /* ★ 起始码 4 字节 —— 让 next_nal() 的解析逻辑被真正走到 */
    static const uint8_t au8_sps[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x28,
        0xAC, 0xD9, 0x40, 0x78, 0x02, 0x27, 0xE5, 0x84
    };
    static const uint8_t au8_pps[] = {
        0x00, 0x00, 0x00, 0x01, 0x68, 0xEB, 0xE3, 0xCB,
        0x22, 0xC0
    };

    uint32_t u32_off = 0u;
    uint32_t i;

    if (0 != b_is_key)
    {
        (void)memcpy(&pu8_out[u32_off], au8_sps, sizeof(au8_sps));
        u32_off += (uint32_t)sizeof(au8_sps);
        (void)memcpy(&pu8_out[u32_off], au8_pps, sizeof(au8_pps));
        u32_off += (uint32_t)sizeof(au8_pps);
    }

    /* NAL 头：type = 5(IDR) 或 1(非 IDR)，NRI=3 */
    pu8_out[u32_off++] = 0x00;
    pu8_out[u32_off++] = 0x00;
    pu8_out[u32_off++] = 0x00;
    pu8_out[u32_off++] = 0x01;
    pu8_out[u32_off++] = (0 != b_is_key) ? 0x65u : 0x41u;

    /* 填充（真实数据无所谓，只要长度够就能触发 FU-A 分片）*/
    for (i = u32_off; i < u32_payload_bytes; i++)
    {
        pu8_out[i] = (uint8_t)(i & 0xFFu);
    }
    u32_off = u32_payload_bytes;

    *pu32_len = u32_off;
}

static void *fake_tx_thread(void *p_arg)
{
    stream_queue_t *pst_queue = (stream_queue_t *)p_arg;
    uint8_t         au8_frame[FAKE_FRAME_BYTES];
    char            asz_name[16];
    uint32_t        u32_n = 0u;

    (void)snprintf(asz_name, sizeof(asz_name), "fake_tx");
    (void)pthread_setname_np(pthread_self(), asz_name);

    printf("[fake_tx] 合成帧推送线程已启动（30fps，GOP=30）\n");

    while (0 == g_s32_stop)
    {
        uint32_t u32_len = 0u;
        int32_t  b_key   = (0u == (u32_n % 30u)) ? 1 : 0;

        /* 关键帧做大一些（触发 FU-A 分片），P 帧小一些 */
        build_fake_idr(au8_frame, &u32_len,
                       (0 != b_key) ? 3800u : 900u, b_key);

        (void)stream_queue_push(pst_queue, au8_frame, u32_len, b_key,
                                (uint64_t)u32_n * 33333u);
        u32_n++;

        /* 30fps → 33.3ms */
        (void)poll(NULL, 0u, 33);
    }

    printf("[fake_tx] 合成帧推送线程退出（共推 %u 帧）\n", u32_n);
    return NULL;
}

/* ============================ main ============================ */

int main(int argc, char **argv)
{
    uint16_t           u16_udp_port;
    uint16_t           u16_http_port;
    const char        *psz_cert;
    const char        *psz_key;
    webrtc_session_t  *pst_session = NULL;
    webrtc_server_t   *pst_server  = NULL;   /* ★ 多会话模式 */
    webrtc_http_t     *pst_http;
    stream_queue_t    *pst_queue;
    webrtc_session_config_t st_cfg;
    char               asz_fp[128];
    int32_t            s32_multi;

    /* ---- 参数 ---- */
    u16_udp_port  = (argc > 1) ? (uint16_t)atoi(argv[1]) : 42000u;
    u16_http_port = (argc > 2) ? (uint16_t)atoi(argv[2]) : 8000u;
    psz_cert      = (argc > 3) ? argv[3] : NULL;
    psz_key       = (argc > 4) ? argv[4] : NULL;

    /* ★ 环境变量控制多会话模式（便于测试多客户端架构）
     *   WEBRTC_PROBE_MULTI=1 ./webrtc_probe
     *
     * ★ 为什么用环境变量而不是命令行参数：
     *   原来的参数位置（1=udp端口 2=http端口 3=证书 4=私钥）
     *   已被依赖，加第 5 个参数会和"私钥"混淆。环境变量不破坏兼容。*/
    {
        const char *psz_multi = getenv("WEBRTC_PROBE_MULTI");

        s32_multi = ((NULL != psz_multi) && ('0' != psz_multi[0])) ? 1 : 0;
    }

    printf("==============================================================\n");
    printf("  WebRTC 会话独立测试（不需要摄像头/MPP）\n");
    printf("  模式: %s\n", (0 != s32_multi) ? "多会话（每客户端独立端口）"
                                          : "单会话");
    printf("==============================================================\n");

    /* ---- 信号：让 Ctrl+C 能干净退出 ---- */
    (void)signal(SIGINT, on_signal);
    (void)signal(SIGTERM, on_signal);

    /* ================================================================
     * ① 一个空的 stream_queue —— 只为满足接口
     *
     * ★ 本测试不真的推流（没有编码器）。
     *   所以发送线程会一直等不到帧（超时继续等）。
     *   这不影响验证 DTLS/SRTP —— 因为那些是接收侧/握手侧的逻辑。
     * ================================================================ */
    pst_queue = stream_queue_create(8u, 512u * 1024u);
    if (NULL == pst_queue)
    {
        (void)fprintf(stderr, "创建 stream_queue 失败\n");
        return 1;
    }
    printf("\n① 空 stream_queue 已建（本测试不推流）\n");

    /* ================================================================
     * ② WebRTC 会话 / 多会话服务器
     * ================================================================ */
    memset(&st_cfg, 0, sizeof(st_cfg));
    st_cfg.u16_port         = u16_udp_port;
    st_cfg.psz_cert_path    = psz_cert;
    st_cfg.psz_key_path     = psz_key;
    st_cfg.u32_fps          = 30u;
    st_cfg.s32_is_h265      = 0;
    st_cfg.psz_local_ip     = "127.0.0.1";   /* 本机测试 */
    st_cfg.psz_profile_level_id = "640028";  /* 策略 A */
    st_cfg.psz_sprop_parameter_sets = NULL;
    st_cfg.pst_stream_queue = pst_queue;

    if (0 != s32_multi)
    {
        /* ---- ★ 多会话模式（验证关卡 8 架构）---- */
        webrtc_server_config_t st_srv_cfg;

        memset(&st_srv_cfg, 0, sizeof(st_srv_cfg));
        st_srv_cfg.u16_port_base            = u16_udp_port;
        st_srv_cfg.psz_cert_path            = psz_cert;
        st_srv_cfg.psz_key_path             = psz_key;
        st_srv_cfg.psz_local_ip             = "127.0.0.1";
        st_srv_cfg.psz_profile_level_id     = "640028";
        st_srv_cfg.u32_fps                  = 30u;
        st_srv_cfg.s32_is_h265              = 0;
        st_srv_cfg.pst_stream_queue         = pst_queue;

        pst_server = webrtc_server_create(&st_srv_cfg);
        if (NULL == pst_server)
        {
            (void)fprintf(stderr, "❌ 创建多会话服务器失败\n");
            stream_queue_destroy(pst_queue);
            return 1;
        }

        webrtc_server_set_log(pst_server, on_log, NULL);

        printf("\n② 多会话服务器已创建 ✅（最多 %u 客户端，端口从 %u 起）\n",
               (unsigned)WEBRTC_SERVER_MAX_CLIENTS, (unsigned)u16_udp_port);
    }
    else
    {
        /* ---- 单会话模式（原有行为）---- */
        pst_session = webrtc_session_create(&st_cfg);
        if (NULL == pst_session)
        {
            (void)fprintf(stderr, "❌ 创建 WebRTC 会话失败\n");
            stream_queue_destroy(pst_queue);
            return 1;
        }

        webrtc_session_set_log(pst_session, on_log, NULL);

        printf("\n② WebRTC 会话已创建 ✅\n");

        if (0 == webrtc_session_get_fingerprint(pst_session, asz_fp,
                                                sizeof(asz_fp)))
        {
            printf("   证书指纹: %s\n", asz_fp);
            printf("   ⚠️ 这个值必须与 answer SDP 里声明的一致\n");
        }
    }

    /* ================================================================
     * ③ HTTP 信令
     * ================================================================ */
    pst_http = (0 != s32_multi)
                   ? webrtc_http_create_multi(u16_http_port, pst_server,
                                              "tools/net/webrtc/session/static")
                   : webrtc_http_create(u16_http_port, pst_session,
                                        "tools/net/webrtc/session/static");
    if (NULL == pst_http)
    {
        (void)fprintf(stderr, "❌ 创建 HTTP 服务失败（端口 %u 被占？）\n",
                      (unsigned)u16_http_port);
        if (NULL != pst_server)
        {
            webrtc_server_destroy(pst_server);
        }
        if (NULL != pst_session)
        {
            webrtc_session_destroy(pst_session);
        }
        stream_queue_destroy(pst_queue);
        return 1;
    }

    if (0 != webrtc_http_start(pst_http))
    {
        (void)fprintf(stderr, "❌ 启动 HTTP 线程失败\n");
        webrtc_http_destroy(pst_http);
        if (NULL != pst_server)
        {
            webrtc_server_destroy(pst_server);
        }
        if (NULL != pst_session)
        {
            webrtc_session_destroy(pst_session);
        }
        stream_queue_destroy(pst_queue);
        return 1;
    }

    /* ★ 多会话模式下【不需要】预先启动会话 ——
     *   会话在收到 offer 时由 webrtc_server_acquire() 按需创建。*/
    if (NULL != pst_session)
    {
        if (0 != webrtc_session_start(pst_session))
        {
            (void)fprintf(stderr, "❌ 启动 WebRTC 线程失败\n");
            webrtc_http_destroy(pst_http);
            webrtc_session_destroy(pst_session);
            stream_queue_destroy(pst_queue);
            return 1;
        }
    }

    /* ================================================================
     * ③-b 合成帧推送线程（★ 让发送路径真正跑起来）
     *
     * 没有它，服务端永远不发包 → 测不到 ICMP 容错逻辑。
     * ================================================================ */
    {
        pthread_t th_fake;

        if (0 != pthread_create(&th_fake, NULL, fake_tx_thread, pst_queue))
        {
            (void)fprintf(stderr, "⚠️ 合成帧线程创建失败（仅影响发送路径测试）\n");
        }
        else
        {
            (void)pthread_detach(th_fake);
        }
    }

    printf("\n③ HTTP 信令已启动 ✅\n");
    printf("   POST http://127.0.0.1:%u/api/webrtc/offer\n",
           (unsigned)webrtc_http_get_port(pst_http));
    printf("   GET  http://127.0.0.1:%u/api/webrtc/status\n",
           (unsigned)webrtc_http_get_port(pst_http));

    /* ================================================================
     * ④ 等信号
     * ================================================================ */
    printf("\n==============================================================\n");
    printf(" 就绪。另开终端跑：\n");
    printf("==============================================================\n");
    printf("\n  # 信令 + DTLS 全流程探针（推荐）\n");
    printf("  python3 app/tools/net/webrtc/session/webrtc_client_probe.py \\\n");
    printf("      --http-port %u\n", (unsigned)webrtc_http_get_port(pst_http));
    printf("\n  # 或手工测\n");
    printf("  curl http://127.0.0.1:%u/api/webrtc/status\n",
           (unsigned)webrtc_http_get_port(pst_http));
    printf("\n  Ctrl+C 退出\n");
    printf("==============================================================\n\n");

    while (0 == g_s32_stop)
    {
        (void)sleep(1);
    }

    printf("\n收到停止信号，清理中…\n");

    /* ================================================================
     * ⑤ 清理（顺序与创建相反）
     * ================================================================ */
    if (NULL != pst_session)
    {
        webrtc_session_stop(pst_session);
    }
    webrtc_http_stop(pst_http);

    if (NULL != pst_session)
    {
        webrtc_session_stats_t st;

        if (0 == webrtc_session_get_stats(pst_session, &st))
        {
            printf("\n================ 统计 ================\n");
            printf("  offer 收到      : %llu（解析失败 %llu）\n",
                   (unsigned long long)st.u64_offer_received,
                   (unsigned long long)st.u64_offer_parse_failed);
            printf("  answer 生成     : %llu（失败 %llu）\n",
                   (unsigned long long)st.u64_answer_built,
                   (unsigned long long)st.u64_answer_build_failed);
            printf("  收包            : 总 %llu = STUN %llu + DTLS %llu + SRTP %llu\n",
                   (unsigned long long)st.u64_recv_total,
                   (unsigned long long)st.u64_recv_stun,
                   (unsigned long long)st.u64_recv_dtls,
                   (unsigned long long)st.u64_recv_srtp);
            printf("  DTLS 握手       : 尝试 %llu 成功 %llu 失败 %llu\n",
                   (unsigned long long)st.u64_dtls_attempts,
                   (unsigned long long)st.u64_dtls_ok,
                   (unsigned long long)st.u64_dtls_failed);
            printf("  发送            : 帧 %llu 包 %llu 字节 %llu（错误 %llu）\n",
                   (unsigned long long)st.u64_frames_sent,
                   (unsigned long long)st.u64_packets_sent,
                   (unsigned long long)st.u64_bytes_sent,
                   (unsigned long long)st.u64_send_errors);
            printf("  因无关键帧丢弃  : %llu\n",
                   (unsigned long long)st.u64_frames_dropped_no_key);
            printf("\n  最终状态        : %s\n",
                   webrtc_session_state_str(
                       webrtc_session_get_state(pst_session)));
            printf("=====================================\n");
        }
    }

    /* ★★ 清理顺序：HTTP → server（多会话）/ session（单会话）
     *   ⚠️ 必须先停 HTTP —— 否则它可能在销毁过程中又 acquire 新会话。*/
    webrtc_http_destroy(pst_http);

    if (NULL != pst_server)
    {
        webrtc_server_stats_t st_srv;

        if (0 == webrtc_server_get_stats(pst_server, &st_srv))
        {
            printf("\n========== 多会话统计 ==========\n");
            printf("  累计创建会话 : %llu\n",
                   (unsigned long long)st_srv.u64_created);
            printf("  最高并发     : %u\n", (unsigned)st_srv.u32_max_active);
            printf("  超时回收     : %llu\n",
                   (unsigned long long)st_srv.u64_expired);
            printf("  创建失败     : %llu\n",
                   (unsigned long long)st_srv.u64_failed_create);
            printf("================================\n");
        }

        webrtc_server_destroy(pst_server);
    }

    if (NULL != pst_session)
    {
        webrtc_session_destroy(pst_session);
    }

    stream_queue_destroy(pst_queue);

    printf("\n已退出\n");
    return 0;
}
