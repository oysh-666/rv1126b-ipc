/**
 * @file    dtls_srtp_emit.c
 * @brief   配合 dtls_srtp_crosscheck.py 做【独立实现交叉验证】—— 关卡 4
 * @author  oysh
 * @date    2026-09-20
 *
 * 用法（先把结果写文件，再让 Python 读）：
 *   ./dtls_srtp_emit /tmp/km.hex /tmp/pkt.hex
 *
 * ==================== 为什么需要这个程序 ====================
 *
 * dtls_srtp_test.c 只证明了"拆分偏移符合 RFC 5764 的文字描述" ——
 * 但它【用的是我们自己写的 libsrtp 封装】。如果：
 *   · 我们对 RFC 5764 的理解本身就错了
 *   · 或者 libsrtp 的调用方式错了（比如 policy 配错、IV 概念搞混）
 * 那 C 单测会一起错（对称错误互相抵消，看起来"全过"）。
 *
 * 这正是关卡 2 里"Python 交叉验证"要解决的老问题。
 *
 * 所以这里：
 *   ① 用 dtls_srtp 模块拆出【发送方向】密钥
 *   ② 用它加密一个 RTP 包
 *   ③ 把【密钥 + 密钥材料 + 密文包】全部输出
 *   ④ Python 用【独立实现】（cryptography 库 + 手写 AES-CTR/HMAC）
 *      解密，看能否还原出明文
 *
 * ★ 只有两边对上了，才能说"我们的 SRTP 输出任何符合规范的实现都能解开"。
 *
 * ==================== 用什么材料 ====================
 *
 * 不用顺序字节（那不像真实密钥），而用【固定的伪随机】——
 * 由固定 seed 的简单 PRNG 生成，Python 侧能独立复现，
 * 同时字节分布像真密钥（顺序字节有个"0x00..0x3B"的规律，
 * 万一某处把 salt 当无符号数用，顺序字节可能掩盖问题）。
 */

#include "dtls_srtp.h"
#include "srtp_session.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================ 确定性的伪随机 ============================ */
/*
 * ★ 为什么不用 rand()：各平台 rand() 实现不同，Python 无法复现。
 *   用自己的 LCG —— 算法公开、Python 用同样几行就能生成同一串。
 *   (常数取自 Numerical Recipes，够用；不用于安全，只为可复现)
 */
static uint32_t g_u32_seed;

static void prng_seed(uint32_t u32_seed)
{
    g_u32_seed = u32_seed;
}

static uint8_t prng_byte(void)
{
    g_u32_seed = (g_u32_seed * 1664525u) + 1013904223u;
    return (uint8_t)((g_u32_seed >> 24) & 0xFFu);
}

static void prng_fill(uint8_t *pu8, uint32_t u32_len)
{
    uint32_t u32_i;
    for (u32_i = 0; u32_i < u32_len; u32_i++)
    {
        pu8[u32_i] = prng_byte();
    }
}

/* ============================ 输出 16 进制 ============================ */

static int32_t write_hex_file(const char *psz_path, const uint8_t *pu8,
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
    const char       *psz_km_path;
    const char       *psz_pkt_path;
    const char       *psz_plain_path;
    uint8_t           au8_material[DTLS_SRTP_KEY_LEN_CM];
    uint8_t           au8_send_key[SRTP_KEY_MATERIAL_BYTES_CM];
    uint8_t           au8_pkt[SRTP_PACKET_BUF_BYTES];
    uint8_t           au8_plain[64];
    uint32_t          u32_pkt_len;
    uint32_t          u32_plain_len;
    dtls_srtp_pair_t *pst_pair;
    int32_t           s32_ret;

    /* ---- 参数 ---- */
    psz_km_path    = (argc > 1) ? argv[1] : "/tmp/km.hex";
    psz_pkt_path   = (argc > 2) ? argv[2] : "/tmp/pkt.hex";
    psz_plain_path = (argc > 3) ? argv[3] : "/tmp/plain.hex";

    printf("==============================================================\n");
    printf("  dtls_srtp 交叉验证 —— 发射器\n");
    printf("==============================================================\n");

    /* ---- ① 造 60 字节"像真的"密钥材料（固定 seed，Python 可复现）---- */
    prng_seed(0xA5A5A5A5u);
    prng_fill(au8_material, sizeof(au8_material));

    printf("\n① 用 PRNG(seed=0xA5A5A5A5) 造 60 字节材料\n");
    dtls_srtp_dump_material("   材料", au8_material,
                            sizeof(au8_material));

    if (0 != write_hex_file(psz_km_path, au8_material,
                            sizeof(au8_material)))
    {
        return 1;
    }

    /* ---- ② 拆分 + 建会话 ---- */
    printf("② 建立 dtls_srtp 会话对（SERVER 角色）\n");

    pst_pair = dtls_srtp_pair_create_from_material(
        au8_material, sizeof(au8_material), DTLS_SRTP_ROLE_SERVER,
        /*u32_ssrc=*/0xC0FFEE01u, /*u32_ssrc_remote=*/0u,
        SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, /*b_allow_repeat_tx=*/0);

    if (NULL == pst_pair)
    {
        (void)fprintf(stderr, "   建会话对失败\n");
        return 1;
    }
    printf("   ✅ 会话对已建立（SSRC=0xC0FFEE01）\n");

    /* 顺便把拆出来的"发送方向 30 字节"也打出来 ——
     * 这是 Python 侧【应该独立算出同样结果】的核对点 */
    s32_ret = dtls_srtp_extract_direction_key(
        au8_material, sizeof(au8_material), /*b_for_send=*/1,
        DTLS_SRTP_ROLE_SERVER, SRTP_CIPHER_AES128_CM_HMAC_SHA1_80,
        au8_send_key);
    if (DTLS_SRTP_OK != s32_ret)
    {
        (void)fprintf(stderr, "   extract 失败：%s\n",
                      dtls_srtp_strerror(s32_ret));
        dtls_srtp_pair_destroy(pst_pair);
        return 1;
    }
    printf("③ 拆出的「发送方向」30 字节（= master_key ‖ master_salt）\n");
    dtls_srtp_dump_material("   send_key", au8_send_key, sizeof(au8_send_key));

    /* ---- ④ 造明文 RTP 包并加密 ---- */
    printf("④ 造明文 RTP 包并 SRTP 加密\n");

    memset(au8_plain, 0, sizeof(au8_plain));

    /* RTP 头 12 字节 */
    au8_plain[0]  = 0x80;           /* V=2, P=0, X=0, CC=0 */
    au8_plain[1]  = 108u;           /* M=0, PT=108（实测浏览器用 108）*/
    au8_plain[2]  = 0x12;           /* SEQ = 0x1234 */
    au8_plain[3]  = 0x34;
    au8_plain[4]  = 0x00;           /* TS = 0x00000100 */
    au8_plain[5]  = 0x00;
    au8_plain[6]  = 0x01;
    au8_plain[7]  = 0x00;
    au8_plain[8]  = 0xC0;           /* SSRC = 0xC0FFEE01 */
    au8_plain[9]  = 0xFF;
    au8_plain[10] = 0xEE;
    au8_plain[11] = 0x01;

    /* payload 8 字节（模拟 NAL：FU-A 之类）*/
    au8_plain[12] = 0x7C;           /* FU indicator */
    au8_plain[13] = 0x85;           /* FU header + 起始位 */
    au8_plain[14] = 0x11;
    au8_plain[15] = 0x22;
    au8_plain[16] = 0x33;
    au8_plain[17] = 0x44;
    au8_plain[18] = 0x55;
    au8_plain[19] = 0x66;

    u32_plain_len = 20u;
    memcpy(au8_pkt, au8_plain, u32_plain_len);

    printf("   明文 RTP 包（%u 字节）:\n", (unsigned)u32_plain_len);
    {
        uint32_t u32_i;
        printf("   ");
        for (u32_i = 0; u32_i < u32_plain_len; u32_i++)
        {
            printf(" %02X", au8_plain[u32_i]);
        }
        printf("\n");
    }

    u32_pkt_len = u32_plain_len;
    s32_ret = srtp_session_protect(pst_pair->pst_send, au8_pkt, &u32_pkt_len,
                                   sizeof(au8_pkt));
    if (0 != s32_ret)
    {
        (void)fprintf(stderr, "   protect 失败：%s\n",
                      srtp_session_strerror(s32_ret));
        dtls_srtp_pair_destroy(pst_pair);
        return 1;
    }

    printf("   密文 SRTP 包（%u 字节 = %u + %u 标签）:\n",
           (unsigned)u32_pkt_len, (unsigned)u32_plain_len,
           (unsigned)SRTP_TAG_BYTES_CM);
    {
        uint32_t u32_i;
        printf("   ");
        for (u32_i = 0; u32_i < u32_pkt_len; u32_i++)
        {
            printf(" %02X", au8_pkt[u32_i]);
        }
        printf("\n");
    }

    /* ---- ⑤ 写出文件供 Python 读 ---- */
    if (0 != write_hex_file(psz_pkt_path, au8_pkt, u32_pkt_len))
    {
        dtls_srtp_pair_destroy(pst_pair);
        return 1;
    }
    if (0 != write_hex_file(psz_plain_path, au8_plain, u32_plain_len))
    {
        dtls_srtp_pair_destroy(pst_pair);
        return 1;
    }

    printf("\n⑤ 已写出：\n");
    printf("   密钥材料 : %s\n", psz_km_path);
    printf("   密文包   : %s\n", psz_pkt_path);
    printf("   明文包   : %s\n", psz_plain_path);

    printf("\n==============================================================\n");
    printf(" 下一步（★ 关键）：让【独立实现】来解这个包\n");
    printf("   python3 dtls_srtp_crosscheck.py %s %s %s\n", psz_km_path,
           psz_pkt_path, psz_plain_path);
    printf("==============================================================\n");

    /* ---- 清理 ---- */
    dtls_srtp_pair_destroy(pst_pair);

    /* 抹掉栈上的密钥副本 */
    memset(au8_material, 0, sizeof(au8_material));
    memset(au8_send_key, 0, sizeof(au8_send_key));

    return 0;
}
