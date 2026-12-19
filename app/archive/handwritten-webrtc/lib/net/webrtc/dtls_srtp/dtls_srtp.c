/**
 * @file    dtls_srtp.c
 * @brief   DTLS ↔ SRTP 密钥对接实现（RFC 5764 §4.2）—— 关卡 4
 * @author  oysh
 * @date    2026-09-20
 *
 * 实现要点：
 *
 *   ① 【纯逻辑】—— 只有一个函数碰 DTLS（导出密钥），其余全是
 *      内存搬运。这样 90% 的代码可以在开发机脱机单测，
 *      不需要真实握手、不需要板子。
 *
 *   ② 【重排而非拷贝】—— RFC 5764 的 60 字节是"key 分组/salt 分组"，
 *      而 libsrtp 要的是"key‖salt"。直接 memcpy 会把 salt 当成 key。
 *
 *   ③ 【失败即全清】—— 任何一步失败都把已建的会话销毁 + 密钥抹零，
 *      不留半成品状态（否则调用方拿到 NULL 却漏了资源）。
 */

#include "dtls_srtp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================ 各 profile 的长度表 ============================ */

/**
 * @brief 取某 profile 的 key / salt 长度
 * @return 0 成功；-1 不支持的 profile
 */
static int32_t profile_lengths(srtp_cipher_profile_t en_profile,
                               uint32_t *pu32_key_len, uint32_t *pu32_salt_len,
                               uint32_t *pu32_total_len)
{
    switch (en_profile)
    {
    case SRTP_CIPHER_AES128_CM_HMAC_SHA1_80:
        *pu32_key_len   = SRTP_MASTER_KEY_BYTES;          /* 16 */
        *pu32_salt_len  = SRTP_MASTER_SALT_BYTES_CM;      /* 14 */
        *pu32_total_len = DTLS_SRTP_KEY_LEN_CM;           /* 60 = (16+14)*2 */
        return 0;

    case SRTP_CIPHER_AEAD_AES_128_GCM:
        *pu32_key_len   = SRTP_MASTER_KEY_BYTES;          /* 16 */
        *pu32_salt_len  = SRTP_MASTER_SALT_BYTES_GCM;     /* 12 */
        *pu32_total_len = DTLS_SRTP_KEY_LEN_GCM;          /* 56 = (16+12)*2 */
        return 0;

    default:
        return -1;
    }
}

/* ============================ 核心：拆分 ============================ */

/**
 * RFC 5764 §4.2 的布局（CM profile，60 字节）：
 *
 *   [ 0..15] client_write_key
 *   [16..31] server_write_key
 *   [32..45] client_write_salt
 *   [46..59] server_write_salt
 *
 * 输出（libsrtp 要的 30 字节）：master_key(16) ‖ master_salt(14)
 */
int32_t dtls_srtp_extract_direction_key(const uint8_t *pu8_material,
                                        uint32_t u32_len, int32_t b_for_send,
                                        dtls_srtp_role_t en_role,
                                        srtp_cipher_profile_t en_profile,
                                        uint8_t *pu8_out)
{
    uint32_t u32_key_len   = 0;
    uint32_t u32_salt_len  = 0;
    uint32_t u32_total_len = 0;

    /* 各自方向的字段在总缓冲里的偏移 */
    uint32_t u32_key_off;
    uint32_t u32_salt_off;

    if ((NULL == pu8_material) || (NULL == pu8_out))
    {
        return DTLS_SRTP_ERR_PARAM;
    }

    if (0 != profile_lengths(en_profile, &u32_key_len, &u32_salt_len,
                             &u32_total_len))
    {
        return DTLS_SRTP_ERR_PROFILE;
    }

    if (u32_len != u32_total_len)
    {
        return DTLS_SRTP_ERR_PARAM;
    }

    /* ----------------------------------------------------------------
     * 决定用哪一组 key/salt
     *
     *   角色      | 方向  | 用谁的名字
     *   ─────────────────────────────
     *   server    | 发    | server_*   （自己角色的）
     *   server    | 收    | client_*   （对方的）
     *   client    | 发    | client_*   （自己角色的）
     *   client    | 收    | server_*   （对方的）
     *
     * ★ 一句话记法：**发用自己角色的，收用对方角色的**
     * ---------------------------------------------------------------- */
    {
        int32_t b_use_server_side;

        if (DTLS_SRTP_ROLE_SERVER == en_role)
        {
            b_use_server_side = (0 != b_for_send) ? 1 : 0;
        }
        else
        {
            b_use_server_side = (0 != b_for_send) ? 0 : 1;
        }

        if (b_use_server_side)
        {
            /* server_write_key 起点 16（key_len 之后），
             * server_write_salt 起点 32+14 = 46（两个 key + 一个 salt 之后）
             * ★ 注意 salt 的偏移不是"紧跟自己的 key" —— 它跨过了
             *   对端那一整个 (key+salt)。写错这里 = 用对方的盐，
             *   症状是加密结果对端验不过。 */
            u32_key_off  = u32_key_len;                       /* 16 */
            u32_salt_off = (u32_key_len * 2u) + u32_salt_len; /* 32+14=46 */
        }
        else
        {
            u32_key_off  = 0;
            u32_salt_off = (u32_key_len * 2u);                /* 32 */
        }
    }

    /* ★ 重排：key 在前，salt 在后（libsrtp 的 policy.key 格式）*/
    memcpy(pu8_out, pu8_material + u32_key_off, u32_key_len);
    memcpy(pu8_out + u32_key_len, pu8_material + u32_salt_off, u32_salt_len);

    return DTLS_SRTP_OK;
}

/* ============================ 自检 ============================ */

int32_t dtls_srtp_sanity_check(const uint8_t *pu8_material, uint32_t u32_len,
                               char *psz_reason)
{
    uint32_t u32_key_len   = 0;
    uint32_t u32_salt_len  = 0;
    uint32_t u32_total_len = 0;
    uint32_t u32_i;
    int32_t  b_all_zero    = 1;
    int32_t  b_all_same    = 1;

    /* 若要填原因，先默认置空（调用方可能检查它是否被写过）*/
    if (NULL != psz_reason)
    {
        psz_reason[0] = '\0';
    }

    if (NULL == pu8_material)
    {
        if (NULL != psz_reason)
        {
            (void)snprintf(psz_reason, DTLS_SRTP_REASON_MAX,
                           "material 指针为空");
        }
        return DTLS_SRTP_ERR_PARAM;
    }

    /* ---- ① 长度必须匹配某个 profile ---- */
    if (DTLS_SRTP_KEY_LEN_CM == u32_len)
    {
        (void)profile_lengths(SRTP_CIPHER_AES128_CM_HMAC_SHA1_80, &u32_key_len,
                              &u32_salt_len, &u32_total_len);
    }
    else if (DTLS_SRTP_KEY_LEN_GCM == u32_len)
    {
        (void)profile_lengths(SRTP_CIPHER_AEAD_AES_128_GCM, &u32_key_len,
                              &u32_salt_len, &u32_total_len);
    }
    else
    {
        if (NULL != psz_reason)
        {
            (void)snprintf(psz_reason, DTLS_SRTP_REASON_MAX,
                           "长度 %u 既不是 60(CM) 也不是 56(GCM)",
                           (unsigned)u32_len);
        }
        return DTLS_SRTP_ERR_PARAM;
    }

    /* ---- ② 全零 / 全同字节：几乎必然是导出失败或缓冲未填 ----
     * 60 个随机字节全零的概率是 1/2^480，不可能自然发生。 */
    for (u32_i = 0; u32_i < u32_len; u32_i++)
    {
        if (0 != pu8_material[u32_i])
        {
            b_all_zero = 0;
        }
        if (pu8_material[u32_i] != pu8_material[0])
        {
            b_all_same = 0;
        }
        if ((0 == b_all_zero) && (0 == b_all_same))
        {
            break;
        }
    }

    if (b_all_zero)
    {
        if (NULL != psz_reason)
        {
            (void)snprintf(psz_reason, DTLS_SRTP_REASON_MAX,
                           "material 全为 0（导出失败 / 未填充）");
        }
        return DTLS_SRTP_ERR_ORDER;
    }

    if (b_all_same)
    {
        if (NULL != psz_reason)
        {
            (void)snprintf(psz_reason, DTLS_SRTP_REASON_MAX,
                           "material 全为同一字节 0x%02X（疑似缓冲未填）",
                           pu8_material[0]);
        }
        return DTLS_SRTP_ERR_ORDER;
    }

    /* ---- ③ 两个方向的 key 不应相同 ----
     * 若相同，常见原因是"取偏移时漏加了 key_len"，两次取到同一块。
     * 概率上 16 字节随机相等是 1/2^128，不可能自然发生。 */
    if (0 == memcmp(pu8_material, pu8_material + u32_key_len, u32_key_len))
    {
        if (NULL != psz_reason)
        {
            (void)snprintf(psz_reason, DTLS_SRTP_REASON_MAX,
                           "两方向的 key 相同（偏移算错？）");
        }
        return DTLS_SRTP_ERR_ORDER;
    }

    /* ---- ④ salt 也不该和任一 key 相同（同样是偏移错误的信号）---- */
    if (0 == memcmp(pu8_material + (u32_key_len * 2u), pu8_material,
                    u32_salt_len))
    {
        if (NULL != psz_reason)
        {
            (void)snprintf(psz_reason, DTLS_SRTP_REASON_MAX,
                           "salt 与 key 相同（偏移算错？）");
        }
        return DTLS_SRTP_ERR_ORDER;
    }

    if (NULL != psz_reason)
    {
        (void)snprintf(psz_reason, DTLS_SRTP_REASON_MAX,
                       "看起来正常（弱检查，不能替代端到端验证）");
    }
    return DTLS_SRTP_OK;
}

/* ============================ 打印 ============================ */

void dtls_srtp_dump_material(const char *psz_tag,
                             const uint8_t *pu8_material, uint32_t u32_len)
{
    uint32_t u32_i;

    if ((NULL == pu8_material) || (0u == u32_len))
    {
        return;
    }

    (void)printf("%s（%u 字节）:\n", (NULL != psz_tag) ? psz_tag : "material",
                 (unsigned)u32_len);

    for (u32_i = 0; u32_i < u32_len; u32_i++)
    {
        if (0u == (u32_i % 16u))
        {
            (void)printf("  [%2u] ", (unsigned)u32_i);
        }
        (void)printf("%02X ", pu8_material[u32_i]);
        if (15u == (u32_i % 16u))
        {
            (void)printf("\n");
        }
    }
    if (0u != (u32_len % 16u))
    {
        (void)printf("\n");
    }

    /* ★ 直接把边界标出来 —— 排障时一眼确认拆分对不对 */
    if (DTLS_SRTP_KEY_LEN_CM == u32_len)
    {
        (void)printf("  [ 0..15] client_write_key   （对端发→我们收）\n");
        (void)printf("  [16..31] server_write_key   （我们发→对端收）\n");
        (void)printf("  [32..45] client_write_salt\n");
        (void)printf("  [46..59] server_write_salt\n");
    }
    (void)fflush(stdout);
}

/* ============================ 建立会话对 ============================ */

dtls_srtp_pair_t *dtls_srtp_pair_create_from_material(
    const uint8_t *pu8_material, uint32_t u32_len, dtls_srtp_role_t en_role,
    uint32_t u32_ssrc, uint32_t u32_ssrc_remote,
    srtp_cipher_profile_t en_profile, int32_t b_allow_repeat_tx)
{
    dtls_srtp_pair_t *pst_pair;
    uint8_t           au8_send_key[SRTP_KEY_MATERIAL_BYTES_CM];
    uint8_t           au8_recv_key[SRTP_KEY_MATERIAL_BYTES_CM];
    char              asz_reason[DTLS_SRTP_REASON_MAX];
    uint32_t          u32_key_len   = 0;
    uint32_t          u32_salt_len  = 0;
    uint32_t          u32_total_len = 0;

    /* ---- 参数检查 ---- */
    if (NULL == pu8_material)
    {
        return NULL;
    }

    if (0 != profile_lengths(en_profile, &u32_key_len, &u32_salt_len,
                             &u32_total_len))
    {
        return NULL;
    }

    if (u32_len != u32_total_len)
    {
        return NULL;
    }

    /* SSRC=0 是保留值（RFC 3550），我们发送必须有个真实非零值 */
    if (0u == u32_ssrc)
    {
        return NULL;
    }

    /* ---- 早期筛查：明显不合理的材料直接拒绝 ---- */
    if (DTLS_SRTP_OK != dtls_srtp_sanity_check(pu8_material, u32_len,
                                               asz_reason))
    {
        (void)fprintf(stderr, "[dtls_srtp] 密钥材料自检失败：%s\n",
                      asz_reason);
        return NULL;
    }

    pst_pair = (dtls_srtp_pair_t *)calloc(1, sizeof(*pst_pair));
    if (NULL == pst_pair)
    {
        return NULL;
    }

    pst_pair->en_role         = en_role;
    pst_pair->en_profile      = en_profile;
    pst_pair->u32_ssrc_local  = u32_ssrc;
    pst_pair->u32_ssrc_remote = u32_ssrc_remote;
    pst_pair->u32_keying_len  = u32_len;

    /* 留一份 60 字节原始材料 —— 排障比对用（destroy 时抹零）*/
    memcpy(pst_pair->au8_keying_material, pu8_material, u32_len);

    /* ---- 拆分出两个方向的密钥 ---- */
    memset(au8_send_key, 0, sizeof(au8_send_key));
    memset(au8_recv_key, 0, sizeof(au8_recv_key));

    if (DTLS_SRTP_OK !=
        dtls_srtp_extract_direction_key(pu8_material, u32_len,
                                        /*b_for_send=*/1, en_role, en_profile,
                                        au8_send_key))
    {
        goto fail;
    }

    if (DTLS_SRTP_OK !=
        dtls_srtp_extract_direction_key(pu8_material, u32_len,
                                        /*b_for_send=*/0, en_role, en_profile,
                                        au8_recv_key))
    {
        goto fail;
    }

    /* ★ 两个方向的密钥必须不同（RFC 3711 §3.2.1 要求每方向独立密钥）
     *   相同 = 拆分逻辑写错，早点发现比等媒体解不开好。 */
    if (0 == memcmp(au8_send_key, au8_recv_key, u32_total_len / 2u))
    {
        (void)fprintf(stderr, "[dtls_srtp] 收发密钥相同 —— 拆分逻辑有错\n");
        goto fail;
    }

    /* ---- 建立发送会话 ---- */
    pst_pair->pst_send =
        srtp_session_create(en_profile, u32_ssrc, au8_send_key,
                            b_allow_repeat_tx);
    if (NULL == pst_pair->pst_send)
    {
        (void)fprintf(stderr, "[dtls_srtp] 创建发送会话失败\n");
        goto fail;
    }

    /* ---- 建立接收会话 ----
     * ★ 对端 SSRC 未知时传 0 → 我们的 srtp_session_create 会拒绝（0 是保留值）。
     *   第一版的处理：既然拿不到，就先用【本端 SSRC】建 ——
     *   但这是【临时妥协】，因为浏览器发送用的 SSRC 与我们的不同，
     *   真正收包时会因 SSRC 不匹配而被 libsrtp 拒绝。
     *
     *   正式做法（关卡 5/6）：从 SDP offer 的 a=ssrc: 行解析出来。
     *
     *   ⚠️ 所以：**第一版只做单向（设备→浏览器）**，接收会话
     *      先建好占位，真正启用要等关卡 5 解析出对端 SSRC。
     *      这也是关卡 4 验收标准写"第一个 SRTP 包能被浏览器解开"
     *      （只验发送方向）的原因。 */
    if (0u == u32_ssrc_remote)
    {
        /* 尚未知道对端 SSRC：接收会话暂不建立（避免用错 SSRC 造成
         * "能建起来但收不到包"的假象）。第一版单向视频用不到接收。 */
        pst_pair->pst_recv = NULL;
    }
    else
    {
        pst_pair->pst_recv =
            srtp_session_create(en_profile, u32_ssrc_remote, au8_recv_key,
                                b_allow_repeat_tx);
        if (NULL == pst_pair->pst_recv)
        {
            (void)fprintf(stderr, "[dtls_srtp] 创建接收会话失败\n");
            goto fail;
        }
    }

    /* ================================================================
     * ★★ 关卡 7：建立 RTCP 专用的两个会话
     *
     * 密钥与媒体会话相同（同一方向），但 SSRC 策略必须是 any_outbound ——
     * 原因见 dtls_srtp.h 的详细说明（libsrtp 用 RTCP 包自己的
     * sender SSRC 查找 stream，与我们的媒体 SSRC 不匹配 → 错误码 13）。
     *
     * ⚠️ 失败【不算致命】：只是 RTCP 不可用（收不到 PLI/NACK），
     *    退化为关卡 6 的行为（靠下一个 IDR 恢复），单向视频仍正常。
     *    这样设计是因为 RTCP 是"增强"而非"通路必需"。*/
    pst_pair->pst_send_rtcp =
        srtp_session_create_ex(en_profile, 0u, au8_send_key,
                               b_allow_repeat_tx, /*b_for_rtcp=*/1);
    if (NULL == pst_pair->pst_send_rtcp)
    {
        (void)fprintf(stderr,
                      "[dtls_srtp] ⚠️ 发送 RTCP 会话建立失败（RTCP 反馈不可用）\n");
    }

    pst_pair->pst_recv_rtcp =
        srtp_session_create_ex(en_profile, 0u, au8_recv_key,
                               b_allow_repeat_tx, /*b_for_rtcp=*/1);
    if (NULL == pst_pair->pst_recv_rtcp)
    {
        (void)fprintf(stderr,
                      "[dtls_srtp] ⚠️ 接收 RTCP 会话建立失败 —— "
                      "将收不到浏览器的 PLI/NACK（弱网恢复会变慢）\n");
    }

    /* ---- 密钥用完立刻抹掉栈上的副本 ---- */
    memset(au8_send_key, 0, sizeof(au8_send_key));
    memset(au8_recv_key, 0, sizeof(au8_recv_key));

    return pst_pair;

fail:
    /* ★ 失败路径：已建立的会话 + 密钥全部清干净 */
    memset(au8_send_key, 0, sizeof(au8_send_key));
    memset(au8_recv_key, 0, sizeof(au8_recv_key));
    memset(pst_pair->au8_keying_material, 0,
           sizeof(pst_pair->au8_keying_material));

    if (NULL != pst_pair->pst_send)
    {
        srtp_session_destroy(pst_pair->pst_send);
    }
    if (NULL != pst_pair->pst_recv)
    {
        srtp_session_destroy(pst_pair->pst_recv);
    }
    if (NULL != pst_pair->pst_send_rtcp)
    {
        srtp_session_destroy(pst_pair->pst_send_rtcp);
    }
    if (NULL != pst_pair->pst_recv_rtcp)
    {
        srtp_session_destroy(pst_pair->pst_recv_rtcp);
    }
    free(pst_pair);
    return NULL;
}

dtls_srtp_pair_t *dtls_srtp_pair_create_from_dtls(dtls_session_t *pst_dtls,
                                                  dtls_srtp_role_t en_role,
                                                  uint32_t u32_ssrc,
                                                  uint32_t u32_ssrc_remote,
                                                  int32_t b_allow_repeat_tx)
{
    uint8_t              au8_material[DTLS_SRTP_KEY_LEN_CM];
    uint32_t             u32_len;
    dtls_srtp_pair_t    *pst_pair;
    srtp_cipher_profile_t en_profile;
    const char          *psz_negotiated;

    if (NULL == pst_dtls)
    {
        return NULL;
    }

    /* ---- ① 先问 DTLS 协商出的是哪个 profile ---- */
    psz_negotiated = dtls_session_get_negotiated_srtp(pst_dtls);

    if (NULL != strstr(psz_negotiated, "AES128_CM_SHA1_80"))
    {
        en_profile = SRTP_CIPHER_AES128_CM_HMAC_SHA1_80;
        u32_len    = DTLS_SRTP_KEY_LEN_CM;
    }
    else if (NULL != strstr(psz_negotiated, "AEAD_AES_128_GCM"))
    {
        en_profile = SRTP_CIPHER_AEAD_AES_128_GCM;
        u32_len    = DTLS_SRTP_KEY_LEN_GCM;
    }
    else
    {
        /* 没协商出 profile，或协商到我们不支持的（比如 GCM_8 字节标签版本）
         * ★ 这时绝不能"猜一个"继续 —— 密钥长度错了后面全盘失败。 */
        (void)fprintf(stderr,
                      "[dtls_srtp] 不支持的 SRTP profile：'%s'\n"
                      "            （我们只支持 AES128_CM_SHA1_80 / "
                      "AEAD_AES_128_GCM）\n",
                      psz_negotiated);
        return NULL;
    }

    /* ---- ② 导出 keying material ---- */
    memset(au8_material, 0, sizeof(au8_material));

    if (DTLS_OK != dtls_session_export_srtp_key(pst_dtls, au8_material,
                                                u32_len))
    {
        (void)fprintf(stderr, "[dtls_srtp] 导出 keying material 失败\n");
        memset(au8_material, 0, sizeof(au8_material));
        return NULL;
    }

    /* ---- ③ 建会话对 ---- */
    pst_pair = dtls_srtp_pair_create_from_material(
        au8_material, u32_len, en_role, u32_ssrc, u32_ssrc_remote, en_profile,
        b_allow_repeat_tx);

    /* ★ 无论成败，栈上的密钥副本立刻抹掉 */
    memset(au8_material, 0, sizeof(au8_material));

    return pst_pair;
}

void dtls_srtp_pair_destroy(dtls_srtp_pair_t *pst_pair)
{
    if (NULL == pst_pair)
    {
        return;
    }

    if (NULL != pst_pair->pst_send)
    {
        srtp_session_destroy(pst_pair->pst_send);
        pst_pair->pst_send = NULL;
    }

    if (NULL != pst_pair->pst_recv)
    {
        srtp_session_destroy(pst_pair->pst_recv);
        pst_pair->pst_recv = NULL;
    }

    /* ★ 关卡 7：RTCP 会话（可能为 NULL —— 建立失败时是允许的）*/
    if (NULL != pst_pair->pst_send_rtcp)
    {
        srtp_session_destroy(pst_pair->pst_send_rtcp);
        pst_pair->pst_send_rtcp = NULL;
    }

    if (NULL != pst_pair->pst_recv_rtcp)
    {
        srtp_session_destroy(pst_pair->pst_recv_rtcp);
        pst_pair->pst_recv_rtcp = NULL;
    }

    /* ★ 抹掉密钥材料再释放 —— 防止 core dump / 内存换出时泄漏 */
    memset(pst_pair->au8_keying_material, 0,
           sizeof(pst_pair->au8_keying_material));
    pst_pair->u32_keying_len = 0;

    free(pst_pair);
}

/* ============================ 错误码 ============================ */

const char *dtls_srtp_strerror(int32_t s32_ret)
{
    switch (s32_ret)
    {
    case DTLS_SRTP_OK:
        return "ok";
    case DTLS_SRTP_ERR_PARAM:
        return "参数错误（NULL / 长度与 profile 不符）";
    case DTLS_SRTP_ERR_PROFILE:
        return "不支持的 cipher profile";
    case DTLS_SRTP_ERR_NO_SESSION:
        return "DTLS 未握手 / 密钥导出失败";
    case DTLS_SRTP_ERR_CREATE:
        return "创建 SRTP 会话失败";
    case DTLS_SRTP_ERR_ORDER:
        return "密钥材料自检失败（拆分顺序可疑）";
    default:
        return "unknown";
    }
}
