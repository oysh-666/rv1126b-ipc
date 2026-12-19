/**
 * @file    dtls_srtp_e2e.c
 * @brief   端到端联调：真实 DTLS 握手 → 导出密钥 → SRTP 加密 → 输出供交叉验证
 * @author  oysh
 * @date    2026-09-20
 *
 * 用法：
 *   ./dtls_srtp_e2e [端口] [证书] [私钥] [输出前缀]
 *
 * 示例：
 *   ./dtls_srtp_e2e 4470                                  # 自动生成证书
 *   ./dtls_srtp_e2e 4470 /tmp/a.crt /tmp/a.key /tmp/e2e   # 指定证书
 *
 * ==================== 这个程序补的是什么缺口 ====================
 *
 * 前两个程序各验证一半：
 *
 *   dtls_srtp_test.c        —— 用【伪造的 60 字节】验证拆分逻辑
 *   dtls_srtp_emit.c        —— 同样用【伪造的 60 字节】做交叉验证
 *
 * 但真实链路上，那 60 字节来自 DTLS 握手，不是我们自己编的。
 * 所以还差一环没验：
 *
 *   【dtls_session_export_srtp_key() 的输出】
 *        ↓ 真的能喂给 dtls_srtp 用吗？
 *   【dtls_srtp_pair_create_from_dtls()】
 *
 * 本程序就是这一环：
 *   ① 起真实 DTLS 服务端（等 openssl s_client 来连）
 *   ② 握手成功后调 dtls_srtp_pair_create_from_dtls()
 *   ③ 用导出的密钥加密一个包
 *   ④ 把【60 字节材料 + 密文包 + 明文包】写文件
 *   ⑤ 交给 Python 独立实现验证
 *
 * ★ 这一步通了，就意味着：
 *   "从 DTLS 握手到 SRTP 加密"这条链路在字节层面是正确的，
 *   关卡 6 接线时只需要关注业务逻辑（SDP/SSRC），不用再担心密码学。
 */

#include "dtls_session.h"
#include "dtls_srtp.h"
#include "srtp_session.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define DEFAULT_PORT    (4470)

/* ============================ 日志 ============================ */

static void on_log(const char *psz_line, void *p_user)
{
    (void)p_user;
    printf("[dtls] %s\n", psz_line);
    (void)fflush(stdout);
}

/* ============================ 写 16 进制 ============================ */

static int32_t write_hex(const char *psz_path, const uint8_t *pu8,
                         uint32_t u32_len)
{
    FILE    *pst_f;
    uint32_t u32_i;

    pst_f = fopen(psz_path, "w");
    if (NULL == pst_f)
    {
        (void)fprintf(stderr, "打不开 %s\n", psz_path);
        return -1;
    }
    for (u32_i = 0; u32_i < u32_len; u32_i++)
    {
        (void)fprintf(pst_f, "%02x", pu8[u32_i]);
    }
    (void)fprintf(pst_f, "\n");
    (void)fclose(pst_f);
    return 0;
}

/* ============================ main ============================ */

int main(int argc, char **argv)
{
    uint16_t          u16_port;
    const char       *psz_cert;
    const char       *psz_key;
    const char       *psz_prefix;
    int32_t           s32_fd;
    struct sockaddr_in st_addr;
    int32_t           s32_on = 1;
    dtls_session_t   *pst_dtls;
    dtls_srtp_pair_t *pst_pair;
    char              asz_fp[DTLS_FINGERPRINT_STR_MAX];
    uint8_t           au8_plain[64];
    uint8_t           au8_pkt[SRTP_PACKET_BUF_BYTES];
    uint32_t          u32_plain_len;
    uint32_t          u32_pkt_len;
    char              asz_path[512];
    int32_t           s32_ret;
    const uint32_t    u32_ssrc = 0xE2E0E2E0u;

    /* ---- 参数 ---- */
    u16_port   = (argc > 1) ? (uint16_t)atoi(argv[1]) : DEFAULT_PORT;
    psz_cert   = (argc > 2) ? argv[2] : NULL;
    psz_key    = (argc > 3) ? argv[3] : NULL;
    psz_prefix = (argc > 4) ? argv[4] : "/tmp/dtls_srtp_e2e";

    printf("==============================================================\n");
    printf("  关卡 4 端到端联调：DTLS 握手 → 导出密钥 → SRTP 加密\n");
    printf("==============================================================\n");

    /* ---- ① UDP socket ---- */
    s32_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (s32_fd < 0)
    {
        (void)perror("socket");
        return 1;
    }

    (void)setsockopt(s32_fd, SOL_SOCKET, SO_REUSEADDR, &s32_on,
                     (socklen_t)sizeof(s32_on));

    memset(&st_addr, 0, sizeof(st_addr));
    st_addr.sin_family      = AF_INET;
    st_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    st_addr.sin_port        = htons(u16_port);

    if (0 != bind(s32_fd, (struct sockaddr *)&st_addr,
                  (socklen_t)sizeof(st_addr)))
    {
        (void)perror("bind");
        (void)close(s32_fd);
        return 1;
    }
    printf("\n① UDP socket 已 bind 到 0.0.0.0:%u ✅\n", (unsigned)u16_port);

    /* ---- ② DTLS 会话 ---- */
    pst_dtls = dtls_session_create(psz_cert, psz_key, NULL);
    if (NULL == pst_dtls)
    {
        (void)fprintf(stderr, "❌ dtls_session_create 失败\n");
        (void)close(s32_fd);
        return 1;
    }
    dtls_session_set_log(pst_dtls, on_log, NULL);

    if (DTLS_OK == dtls_session_get_fingerprint(pst_dtls, asz_fp,
                                                sizeof(asz_fp)))
    {
        printf("② DTLS 会话已创建 ✅\n");
        printf("   指纹: %s\n", asz_fp);
    }

    printf("\n==============================================================\n");
    printf(" 等待客户端连接（30 秒超时）\n");
    printf(" 另开终端跑：\n");
    printf("   openssl s_client -dtls1_2 -connect 127.0.0.1:%u \\\n",
           (unsigned)u16_port);
    printf("       -use_srtp SRTP_AES128_CM_SHA1_80\n");
    printf("==============================================================\n\n");

    /* ---- ③ 握手 ---- */
    s32_ret = dtls_session_handshake(pst_dtls, s32_fd, 60);
    if (DTLS_OK != s32_ret)
    {
        (void)fprintf(stderr, "\n❌ 握手失败：%s\n",
                      dtls_session_strerror(s32_ret));
        dtls_session_destroy(pst_dtls);
        (void)close(s32_fd);
        return 1;
    }
    printf("\n③ DTLS 握手成功 ✅\n");

    /* ---- ④ ★ 关键：从真实 DTLS 会话建立 SRTP 会话对 ---- */
    printf("\n④ 调 dtls_srtp_pair_create_from_dtls() —— 这是本次要验的接口\n");

    pst_pair = dtls_srtp_pair_create_from_dtls(
        pst_dtls, DTLS_SRTP_ROLE_SERVER,
        /*u32_ssrc=*/u32_ssrc,
        /*u32_ssrc_remote=*/0u,     /* 第一版单向：对端 SSRC 未知 */
        /*b_allow_repeat_tx=*/0);

    if (NULL == pst_pair)
    {
        (void)fprintf(stderr, "❌ 从 DTLS 建立 SRTP 会话对失败\n");
        dtls_session_destroy(pst_dtls);
        (void)close(s32_fd);
        return 1;
    }

    printf("   ✅ SRTP 会话对已建立\n");
    printf("      发送会话: %s\n",
           (NULL != pst_pair->pst_send) ? "OK" : "NULL");
    printf("      接收会话: %s（对端 SSRC 未解析，第一版留空）\n",
           (NULL != pst_pair->pst_recv) ? "OK" : "NULL（符合预期）");

    /* 把真实握手导出的 60 字节打出来 —— 这是排障的第一手材料 */
    dtls_srtp_dump_material("\n   真实 DTLS 导出的密钥材料",
                            pst_pair->au8_keying_material,
                            pst_pair->u32_keying_len);

    /* ---- ⑤ 造包 + SRTP 加密 ---- */
    printf("\n⑤ 造 RTP 包并用【真实握手密钥】加密\n");

    memset(au8_plain, 0, sizeof(au8_plain));
    au8_plain[0]  = 0x80;           /* V=2 */
    au8_plain[1]  = 108u;           /* PT=108 */
    au8_plain[2]  = 0x00;           /* SEQ = 0x0001 */
    au8_plain[3]  = 0x01;
    au8_plain[4]  = 0x00;           /* TS */
    au8_plain[5]  = 0x00;
    au8_plain[6]  = 0x00;
    au8_plain[7]  = 0x00;
    /* SSRC = u32_ssrc，大端 */
    au8_plain[8]  = (uint8_t)(u32_ssrc >> 24);
    au8_plain[9]  = (uint8_t)(u32_ssrc >> 16);
    au8_plain[10] = (uint8_t)(u32_ssrc >> 8);
    au8_plain[11] = (uint8_t)(u32_ssrc);
    /* payload（模拟 FU-A 分片）*/
    au8_plain[12] = 0x7C;
    au8_plain[13] = 0x85;
    au8_plain[14] = 0xAA;
    au8_plain[15] = 0xBB;
    au8_plain[16] = 0xCC;
    au8_plain[17] = 0xDD;
    u32_plain_len = 18u;

    memcpy(au8_pkt, au8_plain, u32_plain_len);
    u32_pkt_len = u32_plain_len;

    s32_ret = srtp_session_protect(pst_pair->pst_send, au8_pkt, &u32_pkt_len,
                                   sizeof(au8_pkt));
    if (0 != s32_ret)
    {
        (void)fprintf(stderr, "❌ protect 失败：%s\n",
                      srtp_session_strerror(s32_ret));
        dtls_srtp_pair_destroy(pst_pair);
        dtls_session_destroy(pst_dtls);
        (void)close(s32_fd);
        return 1;
    }

    printf("   ✅ 加密成功（%u → %u 字节，+%u 标签）\n",
           (unsigned)u32_plain_len, (unsigned)u32_pkt_len,
           (unsigned)SRTP_TAG_BYTES_CM);

    /* ---- ⑥ 写文件供 Python 验证 ---- */
    (void)snprintf(asz_path, sizeof(asz_path), "%s_km.hex", psz_prefix);
    if (0 != write_hex(asz_path, pst_pair->au8_keying_material,
                       pst_pair->u32_keying_len))
    {
        goto cleanup;
    }

    (void)snprintf(asz_path, sizeof(asz_path), "%s_pkt.hex", psz_prefix);
    if (0 != write_hex(asz_path, au8_pkt, u32_pkt_len))
    {
        goto cleanup;
    }

    (void)snprintf(asz_path, sizeof(asz_path), "%s_plain.hex", psz_prefix);
    if (0 != write_hex(asz_path, au8_plain, u32_plain_len))
    {
        goto cleanup;
    }

    printf("\n⑥ 已写出（供 Python 独立验证）：\n");
    printf("   %s_km.hex     密钥材料（真实握手导出）\n", psz_prefix);
    printf("   %s_pkt.hex    密文 SRTP 包\n", psz_prefix);
    printf("   %s_plain.hex  明文 RTP 包\n", psz_prefix);

    printf("\n==============================================================\n");
    printf(" 下一步（★ 关键）：独立实现验证\n");
    printf("   python3 dtls_srtp_crosscheck.py \\\n");
    printf("       %s_km.hex %s_pkt.hex %s_plain.hex\n",
           psz_prefix, psz_prefix, psz_prefix);
    printf("==============================================================\n");

cleanup:
    dtls_srtp_pair_destroy(pst_pair);
    dtls_session_destroy(pst_dtls);
    (void)close(s32_fd);
    return 0;
}
