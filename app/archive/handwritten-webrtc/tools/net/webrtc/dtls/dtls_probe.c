/**
 * @file    dtls_probe.c
 * @brief   DTLS 服务端测试程序 —— 验证 dtls_session 能完成真实握手
 * @author  oysh
 * @date    2026-09-19
 *
 * 用法：
 *   ./dtls_probe [端口] [证书] [私钥]
 *   ./dtls_probe 4445                        # 自动生成自签证书
 *   ./dtls_probe 4445 cert.crt cert.key      # 用指定证书
 *
 * 客户端验证（独立实现，交叉验证）：
 *   openssl s_client -dtls1_2 -connect 127.0.0.1:4445 \
 *       -use_srtp SRTP_AES128_CM_SHA1_80
 *
 * 验证什么：
 *   ① 能否 bind UDP 端口
 *   ② 能否生成/加载证书并算出指纹
 *   ③ DTLSv1_listen 的 cookie 交换能否完成
 *   ④ SSL_accept 能否完成（含 DTLSv1_handle_timeout 驱动的重传）
 *   ⑤ SRTP profile 能否协商（use_srtp 扩展）
 *   ⑥ 能否导出 60 字节 SRTP keying material
 *
 * ★ 这个程序是【单次服务】—— 握手完（或失败）就退出。
 *   长期运行的服务端在关卡 6 的 webrtc_session 里做。
 */

#include "dtls_session.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* ============================ 参数 ============================ */

#define DEFAULT_PORT    (4445)

/*
 * ★ 为什么不装信号处理器：
 *   本程序是【单次服务】—— 主体卡在 dtls_session_handshake() 里，
 *   中途不会回到 main 检查任何标志。装了处理器反而会把 SIGINT 吃掉，
 *   导致 Ctrl+C 失效（只能 kill -9）。
 *
 *   让 SIGINT 走【默认行为】（终止进程）才是正确的。
 *   长期运行的服务端（关卡 6）需要优雅退出，那里用
 *   poll 超时轮询的方式检查退出标志 —— 那套机制在这里不适用。
 */

/* ============================ 日志 ============================ */

static void on_log(const char *psz_line, void *p_user)
{
    (void)p_user;
    printf("[dtls] %s\n", psz_line);
    (void)fflush(stdout);
}

/* ============================ 十六进制打印 ============================ */

static void dump_hex(const char *psz_tag, const uint8_t *pu8_data,
                     uint32_t u32_len)
{
    uint32_t u32_i;

    printf("%s (%u 字节):\n  ", psz_tag, (unsigned)u32_len);
    for (u32_i = 0; u32_i < u32_len; u32_i++)
    {
        printf("%02X ", pu8_data[u32_i]);
        if ((0 != (u32_i + 1u)) && (0u == ((u32_i + 1u) % 16u)) &&
            ((u32_i + 1u) < u32_len))
        {
            printf("\n  ");
        }
    }
    printf("\n");
}

/* ============================ main ============================ */

int main(int argc, char **argv)
{
    uint16_t        u16_port;
    const char     *psz_cert = NULL;
    const char     *psz_key  = NULL;
    dtls_session_t *pst_dtls = NULL;
    struct sockaddr_in st_addr;
    int32_t         s32_fd;
    int32_t         s32_ret;
    int32_t         s32_on = 1;
    char            asz_fp[DTLS_FINGERPRINT_STR_MAX];
    uint8_t         au8_key[DTLS_SRTP_KEY_LEN_CM];
    char            asz_peer[64];
    struct sockaddr_in st_peer;
    socklen_t       u32_peer_len;

    u16_port = (argc > 1) ? (uint16_t)atoi(argv[1]) : DEFAULT_PORT;
    if (argc > 3)
    {
        psz_cert = argv[2];
        psz_key  = argv[3];
    }

    printf("========================================\n");
    printf(" DTLS 服务端测试程序\n");
    printf("========================================\n");
    printf("  端口  : %u\n", (unsigned)u16_port);
    printf("  证书  : %s\n",
           (NULL != psz_cert) ? psz_cert : "(自动生成自签)");
    printf("\n");
    (void)fflush(stdout);

    /* ---- ① 建 socket（只 bind，不 connect）---- */
    s32_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (s32_fd < 0)
    {
        printf("❌ socket 创建失败\n");
        return 1;
    }

    (void)setsockopt(s32_fd, SOL_SOCKET, SO_REUSEADDR, &s32_on,
                     sizeof(s32_on));

    memset(&st_addr, 0, sizeof(st_addr));
    st_addr.sin_family      = AF_INET;
    st_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    st_addr.sin_port        = htons(u16_port);

    if (0 != bind(s32_fd, (struct sockaddr *)&st_addr, sizeof(st_addr)))
    {
        printf("❌ bind 失败（端口被占？<1024 需 root？）\n");
        (void)close(s32_fd);
        return 1;
    }
    printf("① UDP socket 已 bind 到 0.0.0.0:%u ✅\n", (unsigned)u16_port);

    /* ---- ② 创建 DTLS 会话 ---- */
    pst_dtls = dtls_session_create(psz_cert, psz_key, NULL);
    if (NULL == pst_dtls)
    {
        printf("❌ dtls_session_create 失败\n");
        (void)close(s32_fd);
        return 1;
    }
    dtls_session_set_log(pst_dtls, on_log, NULL);
    printf("② DTLS 会话已创建 ✅\n");

    /* ---- ③ 取指纹（SDP 要用）---- */
    s32_ret = dtls_session_get_fingerprint(pst_dtls, asz_fp, sizeof(asz_fp));
    if (DTLS_OK != s32_ret)
    {
        printf("❌ 取指纹失败：%s\n", dtls_session_strerror(s32_ret));
        goto cleanup;
    }
    printf("③ 证书指纹 ✅\n");
    printf("     a=fingerprint:sha-256 %s\n", asz_fp);
    printf("     ★ 这个值要写进 SDP，浏览器靠它绑定 DTLS 证书\n");

    /* ---- ④ 握手（阻塞等客户端）---- */
    printf("\n");
    printf("========================================\n");
    printf(" 等待客户端连接…\n");
    printf(" 另开终端跑：\n");
    printf("   openssl s_client -dtls1_2 -connect 127.0.0.1:%u \\\n",
           (unsigned)u16_port);
    printf("       -use_srtp SRTP_AES128_CM_SHA1_80\n");
    printf("========================================\n");
    (void)fflush(stdout);

    s32_ret = dtls_session_handshake(pst_dtls, s32_fd, 20);

    if (DTLS_OK != s32_ret)
    {
        printf("\n❌ 握手失败：%s\n", dtls_session_strerror(s32_ret));

        /* 打印对端地址信息（便于排查）*/
        u32_peer_len = (socklen_t)sizeof(st_peer);
        memset(&st_peer, 0, sizeof(st_peer));
        if (0 == getpeername(s32_fd, (struct sockaddr *)&st_peer,
                             &u32_peer_len))
        {
            (void)inet_ntop(AF_INET, &st_peer.sin_addr, asz_peer,
                            sizeof(asz_peer));
            printf("   （socket 已 connect 到 %s:%u）\n", asz_peer,
                   (unsigned)ntohs(st_peer.sin_port));
        }

        {
            dtls_stats_t st;
            if (DTLS_OK == dtls_session_get_stats(pst_dtls, &st))
            {
                printf("   统计：尝试=%llu 成功=%llu 失败=%llu "
                       "cookie=%llu 超时=%llu 导出=%llu\n",
                       (unsigned long long)st.u64_handshake_attempts,
                       (unsigned long long)st.u64_handshake_ok,
                       (unsigned long long)st.u64_handshake_failed,
                       (unsigned long long)st.u64_cookie_sent,
                       (unsigned long long)st.u64_timeouts,
                       (unsigned long long)st.u64_key_exported);
            }
        }
        goto cleanup;
    }

    printf("\n④ DTLS 握手成功 ✅\n");
    printf("     协商的 SRTP profile：%s\n",
           dtls_session_get_negotiated_srtp(pst_dtls));

    /* ---- ⑤ 导出 SRTP 密钥 ---- */
    memset(au8_key, 0, sizeof(au8_key));
    s32_ret = dtls_session_export_srtp_key(pst_dtls, au8_key, sizeof(au8_key));
    if (DTLS_OK != s32_ret)
    {
        printf("\n❌ 导出密钥失败：%s\n", dtls_session_strerror(s32_ret));
        goto cleanup;
    }

    printf("\n⑤ SRTP 密钥导出成功 ✅\n");
    dump_hex("   keying material", au8_key, sizeof(au8_key));

    printf("\n   ⚠️ 拆分顺序（RFC 5764 §4.2，关卡 4 用）：\n");
    printf("      [ 0..15] client_write_key  (对端发→我收)\n");
    printf("      [16..31] server_write_key  (我发→对端收)\n");
    printf("      [32..45] client_write_salt\n");
    printf("      [46..59] server_write_salt\n");
    printf("\n");
    printf("   → 本设备【发送】时 srtp_session_create 用：\n");
    printf("       key  = server_write_key  (16B)\n");
    printf("       salt = server_write_salt (14B)\n");

    /* ---- 统计汇总 ---- */
    {
        dtls_stats_t st;
        if (DTLS_OK == dtls_session_get_stats(pst_dtls, &st))
        {
            printf("\n");
            printf("========================================\n");
            printf(" 统计\n");
            printf("========================================\n");
            printf("  握手尝试   : %llu\n",
                   (unsigned long long)st.u64_handshake_attempts);
            printf("  握手成功   : %llu\n",
                   (unsigned long long)st.u64_handshake_ok);
            printf("  握手失败   : %llu\n",
                   (unsigned long long)st.u64_handshake_failed);
            printf("  cookie 往返: %llu\n",
                   (unsigned long long)st.u64_cookie_sent);
            printf("  DTLS 重传  : %llu\n",
                   (unsigned long long)st.u64_timeouts);
            printf("  密钥导出   : %llu\n",
                   (unsigned long long)st.u64_key_exported);
        }
    }

    printf("\n");
    printf("========================================\n");
    printf(" ✅ 全部通过 —— DTLS 模块可用\n");
    printf("========================================\n");
    printf(" 关卡 3 核心验证完成。下一步（关卡 4）：\n");
    printf("   把上面 60 字节拆成 send/recv 两套，喂给 srtp_session_create\n");
    printf("========================================\n");

cleanup:
    dtls_session_destroy(pst_dtls);
    (void)close(s32_fd);
    return (DTLS_OK == s32_ret) ? 0 : 1;
}