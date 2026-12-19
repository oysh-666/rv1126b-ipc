/**
 * @file    srtp_session.c
 * @brief   SRTP 会话实现 —— 包装 libsrtp
 * @author  oysh
 * @date    2026-09-19
 *
 * 设计要点（都为了"现在多花 5 分钟，省后面 2 小时"）：
 *
 *   1. 密钥【拷贝进本模块】—— 调用方可以立刻释放原始的密钥缓冲，
 *      不用关心生命周期。30 字节而已，值得。
 *
 *   2. SEQ / SSRC 从包头读，不由本模块记账 —— 与 libsrtp 设计一致，
 *      也是 NACK 重传能直接复用同一个函数的前提。
 *
 *   3. 容量检查前置 —— libsrtp 会往包尾写最多 144 字节，越界就是堆破坏。
 *      宁可拒绝加密，不可越界。
 *
 *   4. 错误码翻译 —— libsrtp 的 replay_fail(9) 在关卡 7 是【正常现象】，
 *      必须与 auth_fail(7) 区分开，否则会把重传包当攻击丢掉。
 */

#include "srtp_session.h"

#include <pthread.h>     /* ★ pthread_once —— 全局初始化必须线程安全 */
#include <stdlib.h>      /* calloc / free */
#include <string.h>
#include <srtp2/srtp.h>

/* ============================ 内部结构 ============================ */

struct srtp_session_t
{
    srtp_t                    pst_ctx;          /**< libsrtp 上下文 */
    srtp_cipher_profile_t            en_profile;
    uint32_t                  u32_ssrc;
    int32_t                   b_allow_repeat_tx;
    int32_t                   b_for_rtcp;       /**< ★ 1 = 本会话用于 RTCP */
    uint8_t                   au8_key[SRTP_KEY_MATERIAL_BYTES_CM];  /**< 密钥副本 */
    uint32_t                  u32_key_len;
    srtp_session_stats_t      st_stats;
};

/* ============================ 全局初始化 ============================ */

/**
 * @brief  libsrtp 全局初始化（★★ 线程安全，只执行一次）
 *
 * @note ★★ 为什么必须加锁（实测踩到的 bug）：
 *
 *   多客户端场景下，多个会话会在【并发】路径里创建：
 *      · DTLS 收包线程 A 建 SRTP 会话 → 调 srtp_session_create()
 *      · DTLS 收包线程 B 同时也在建
 *
 *   原来的实现是裸的 `static int32_t s32_inited`：
 *   两个线程可能【同时】看到 s32_inited == 0 → 都调 srtp_init()。
 *   更糟的是 A 可能刚写完 s32_inited=1 就返回，
 *   而 B 已经通过了检查、srtp_init() 还没跑完 ——
 *   于是 B 拿到一个"初始化未完成"的上下文 → 建会话失败。
 *
 *   症状（实测）：多客户端时【第二个】会话报
 *     `[dtls_srtp] 创建发送会话失败`
 *   而单个客户端一切正常 —— 极难定位（看起来像密钥问题）。
 *
 * ★ 用 pthread_once 是最干净的方案：
 *   POSIX 保证回调只执行一次，且【其它线程会等待它完成】——
 *   正是我们需要的语义（不只是"不重复执行"，还要"等它做完"）。
 */
static pthread_once_t g_once_srtp_init = PTHREAD_ONCE_INIT;
static int32_t        g_s32_srtp_init_rc = -1;

static void srtp_init_once(void)
{
    g_s32_srtp_init_rc = (srtp_init() == srtp_err_status_ok) ? 0 : -1;
}

static int32_t srtp_global_init(void)
{
    /* ★ pthread_once 会阻塞直到 srtp_init_once() 执行完毕
     *   （即使另一个线程正在执行中）—— 这正是关键。*/
    (void)pthread_once(&g_once_srtp_init, srtp_init_once);

    return g_s32_srtp_init_rc;
}

/* ============================ 工具 ============================ */

/** 取密钥材料长度 */
static uint32_t key_len_of(srtp_cipher_profile_t en_profile)
{
    return (SRTP_CIPHER_AEAD_AES_128_GCM == en_profile)
               ? SRTP_KEY_MATERIAL_BYTES_GCM
               : SRTP_KEY_MATERIAL_BYTES_CM;
}

/** 取标签长度（加密后包尾增加多少字节）*/
static uint32_t tag_len_of(srtp_cipher_profile_t en_profile)
{
    return (SRTP_CIPHER_AEAD_AES_128_GCM == en_profile)
               ? SRTP_TAG_BYTES_GCM
               : SRTP_TAG_BYTES_CM;
}

/** 按 profile 配置 libsrtp 的加密策略 */
static void apply_crypto_policy(srtp_cipher_profile_t en_profile, srtp_policy_t *pst_pol)
{
    if (SRTP_CIPHER_AEAD_AES_128_GCM == en_profile)
    {
        /* AEAD AES-128-GCM：加密与认证合一，标签 16 字节。
         * ⚠️ 需要 libsrtp 编译时支持 GCM（由 OpenSSL 提供）。 */
        srtp_crypto_policy_set_aes_gcm_128_16_auth(&pst_pol->rtp);
        srtp_crypto_policy_set_aes_gcm_128_16_auth(&pst_pol->rtcp);
    }
    else
    {
        /* AES-CM-128 + HMAC-SHA1-80：WebRTC 强制套件。
         * 这是"默认策略"，等价于显式调
         *   srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80() */
        srtp_crypto_policy_set_rtp_default(&pst_pol->rtp);
        srtp_crypto_policy_set_rtcp_default(&pst_pol->rtcp);
    }
}

/* ============================ 创建 / 销毁 ============================ */

srtp_session_t *srtp_session_create(srtp_cipher_profile_t en_profile, uint32_t u32_ssrc,
                                    const uint8_t *pu8_key,
                                    int32_t b_allow_repeat_tx)
{
    return srtp_session_create_ex(en_profile, u32_ssrc, pu8_key,
                                  b_allow_repeat_tx, /*b_for_rtcp=*/0);
}

srtp_session_t *srtp_session_create_ex(srtp_cipher_profile_t en_profile,
                                       uint32_t u32_ssrc,
                                       const uint8_t *pu8_key,
                                       int32_t b_allow_repeat_tx,
                                       int32_t b_for_rtcp)
{
    srtp_session_t *pst_session;
    srtp_policy_t   st_pol;
    uint32_t        u32_key_len;

    /* ---- 参数检查 ---- */
    if (NULL == pu8_key)
    {
        return NULL;
    }

    /* ★ RTCP 会话允许 u32_ssrc = 0：
     *   因为它的 SSRC 策略是 any_outbound（动态接受任意发送方 SSRC），
     *   我们"自己"的 SSRC 对它没有意义。*/
    if ((0u == u32_ssrc) && (0 == b_for_rtcp))
    {
        /* SSRC=0 是保留值（RFC 3550），不能作为真实流的标识 */
        return NULL;
    }

    if ((SRTP_CIPHER_AES128_CM_HMAC_SHA1_80 != en_profile) &&
        (SRTP_CIPHER_AEAD_AES_128_GCM != en_profile))
    {
        return NULL;
    }

    if (0 != srtp_global_init())
    {
        return NULL;
    }

    pst_session = (srtp_session_t *)calloc(1, sizeof(*pst_session));
    if (NULL == pst_session)
    {
        return NULL;
    }

    /* ---- 拷贝密钥。★ 拷一份，调用方不用管生命周期 ---- */
    u32_key_len = key_len_of(en_profile);
    if (u32_key_len > sizeof(pst_session->au8_key))
    {
        free(pst_session);
        return NULL;
    }
    memcpy(pst_session->au8_key, pu8_key, u32_key_len);
    pst_session->u32_key_len = u32_key_len;

    pst_session->en_profile        = en_profile;
    pst_session->u32_ssrc          = u32_ssrc;
    pst_session->b_allow_repeat_tx = (0 != b_allow_repeat_tx) ? 1 : 0;
    pst_session->b_for_rtcp        = (0 != b_for_rtcp) ? 1 : 0;

    /* ---- 组装 libsrtp 的 policy ---- */
    memset(&st_pol, 0, sizeof(st_pol));

    apply_crypto_policy(en_profile, &st_pol);

    /* ================================================================
     * ★★ SSRC 策略：媒体用 specific，RTCP 必须用 any_outbound
     *
     * 这是实测踩到的一个大坑（详见 srtp_session.h 的 srtp_session_create_ex）：
     *
     *   libsrtp 处理 RTCP 时用【包自己的 sender SSRC】查找 stream：
     *       stream = srtp_get_stream(ctx, hdr->ssrc);   // srtp.c
     *
     *   而 RTCP 的 sender SSRC 是【浏览器】的，不等于我们的媒体 SSRC
     *   → 查找失败 → srtp_err_status_no_ctx (13)
     *
     *   症状：RTP 发送一切正常，单独 RTCP 却总失败（错误码 13），
     *        看起来像"SRTCP 功能没编进去"。
     *
     * ★ 解法：RTCP 用 ssrc_any_outbound —— 允许 libsrtp 为任意
     *   发送方 SSRC 动态插入 stream。
     * ================================================================ */
    if (0 != pst_session->b_for_rtcp)
    {
        st_pol.ssrc.type  = ssrc_any_outbound;
        st_pol.ssrc.value = 0u;
    }
    else
    {
        /* SSRC：本会话固定认这一个。用 ssrc_specific 而非 wildcard，
         * 好处是 libsrtp 会做校验 —— 喂进别家的 SSRC 会直接报错，
         * 能尽早发现"串流"这类 bug。 */
        st_pol.ssrc.type  = ssrc_specific;
        st_pol.ssrc.value = u32_ssrc;
    }

    /* ★ 密钥：格式是 master_key ‖ master_salt，一次给全 */
    st_pol.key = pst_session->au8_key;

    /* 重放窗口：接收侧用，128 个包足够吸收网络乱序 */
    st_pol.window_size = SRTP_REPLAY_WINDOW;

    /* ★ 关卡 7 的关键开关，见头文件说明 */
    st_pol.allow_repeat_tx = pst_session->b_allow_repeat_tx;

    /* 不加密 RTP 头扩展（第一版用不到 transport-cc，
     * 关卡 8 打开它时再改这里）*/
    st_pol.enc_xtn_hdr       = NULL;
    st_pol.enc_xtn_hdr_count = 0;

    st_pol.next = NULL;

    if (srtp_create(&pst_session->pst_ctx, &st_pol) != srtp_err_status_ok)
    {
        /* ★ 失败时把密钥抹掉再释放 —— 避免密钥残留在已释放的堆里 */
        memset(pst_session->au8_key, 0, sizeof(pst_session->au8_key));
        free(pst_session);
        return NULL;
    }

    return pst_session;
}

void srtp_session_destroy(srtp_session_t *pst_session)
{
    if (NULL == pst_session)
    {
        return;
    }

    if (NULL != pst_session->pst_ctx)
    {
        srtp_dealloc(pst_session->pst_ctx);
        pst_session->pst_ctx = NULL;
    }

    /* 抹掉密钥副本，再释放 */
    memset(pst_session->au8_key, 0, sizeof(pst_session->au8_key));
    free(pst_session);
}

/* ============================ 加密 ============================ */

int32_t srtp_session_protect(srtp_session_t *pst_session, uint8_t *pu8_pkt,
                             uint32_t *pu32_len, uint32_t u32_capacity)
{
    srtp_err_status_t en_status;
    int               s32_len;

    if ((NULL == pst_session) || (NULL == pu8_pkt) || (NULL == pu32_len))
    {
        return -1;
    }

    /* RTP 头本身就要 12 字节 */
    if (*pu32_len < 12u)
    {
        pst_session->st_stats.too_short_count++;
        return -1;
    }

    /* ★★ 容量检查 —— 不满足宁可拒绝，绝不越界写。
     * libsrtp 会往包尾写最多 SRTP_MAX_TRAILER_BYTES(144) 字节。 */
    if ((uint32_t)*pu32_len + SRTP_MAX_TRAILER_BYTES > u32_capacity)
    {
        return -1;
    }

    if (NULL == pst_session->pst_ctx)
    {
        return -1;
    }

    /* libsrtp 用 int* 传长度，uint32 → int 需要显式转换 */
    s32_len = (int)(*pu32_len);

    en_status = srtp_protect(pst_session->pst_ctx, pu8_pkt, &s32_len);
    if (srtp_err_status_ok != en_status)
    {
        pst_session->st_stats.protect_failed_count++;
        return -1;
    }

    *pu32_len = (uint32_t)s32_len;
    pst_session->st_stats.protected_count++;
    return 0;
}

/* ============================ 解密 ============================ */

int32_t srtp_session_unprotect(srtp_session_t *pst_session, uint8_t *pu8_pkt,
                               uint32_t *pu32_len, uint32_t u32_capacity)
{
    srtp_err_status_t en_status;
    int               s32_len;

    if ((NULL == pst_session) || (NULL == pu8_pkt) || (NULL == pu32_len))
    {
        return -1;
    }

    /* 最小的 SRTP 包 = RTP 头 12 + 标签（10 或 16）*/
    if ((*pu32_len < 12u + tag_len_of(pst_session->en_profile)) ||
        (*pu32_len > u32_capacity))
    {
        pst_session->st_stats.too_short_count++;
        return -1;
    }

    if (NULL == pst_session->pst_ctx)
    {
        return -1;
    }

    s32_len = (int)(*pu32_len);

    en_status = srtp_unprotect(pst_session->pst_ctx, pu8_pkt, &s32_len);

    /* ★★ 这里必须把两种"失败"分开：
     *
     *   auth_fail(7)   → 包被篡改 / 密钥不对 → 真错误，丢包
     *   replay_fail(9) → 这个包已经收过了   → 关卡 7 重传时【是正常的】
     *
     * 混为一谈的后果：NACK 重传发出去，接收侧却把它当攻击日志刷屏，
     * 或者更糟 —— 重传统计被 auth_fail 淹没，掩盖真正的问题。
     */
    if (srtp_err_status_ok != en_status)
    {
        if (srtp_err_status_auth_fail == en_status)
        {
            pst_session->st_stats.auth_failed_count++;
            return -2;
        }

        if ((srtp_err_status_replay_fail == en_status) ||
            (srtp_err_status_replay_old == en_status))
        {
            pst_session->st_stats.replay_failed_count++;
            return -3;
        }

        return -1;
    }

    *pu32_len = (uint32_t)s32_len;
    pst_session->st_stats.unprotected_count++;
    return 0;
}

/* ================================================================
 * ★ SRTCP（关卡 7）
 * ================================================================ */

/**
 * @brief 判断一个包是否 SRTCP（而不是 SRTP）
 *
 * ★ 为什么需要这个判断（★ 关键：RTCP 无法靠"端口"区分）：
 *   关卡 6 用了 a=rtcp-mux —— RTP 和 RTCP 【共用同一个 UDP 端口】。
 *   所以收包线程必须靠【内容】区分：
 *
 *   | 判据 | 包类型 |
 *   |---|---|
 *   | 第 2 字节 ∈ [192, 223] | RTCP（RTP 的第 2 字节最大 127）|
 *   | 其他 | RTP / SRTP |
 *
 *   RFC 5761 §4 的原理：RTP 的第 2 字节是 M(1位) + PT(7位)，
 *   PT 只有 7 位 → 最大值 127。而 RTCP 的第 2 字节是 PT(8位)，
 *   所有已定义的 RTCP 类型（SR/RR/SDES/BYE/APP/RTPFB/PSFB/XR）
 *   都在 192~223 区间。
 *
 *   ⚠️ 所以 128~191 是【冲突区】—— 按 RFC 5761，这个区间
 *      "既可能是 RTP 也可能是 RTCP"，实践中不会出现（PT 不会用到
 *      那个区间做 RTCP），我们按"不是 RTCP"处理（保守）。
 */
static int32_t is_rtcp_packet(const uint8_t *pu8_data, uint32_t u32_len)
{
    uint8_t u8_pt_byte;

    /* RTCP 最小包 = 4 字节头 + 4 字节 SSRC = 8 */
    if (u32_len < 8u)
    {
        return 0;
    }

    /* ★ 第 0 字节的低 2 位是版本号，必须是 2 */
    if (2u != (pu8_data[0] >> 6))
    {
        return 0;
    }

    u8_pt_byte = pu8_data[1];

    /* RFC 5761 §4：192~223 是 RTCP 的合法 PT 区间 */
    return ((u8_pt_byte >= 192u) && (u8_pt_byte <= 223u)) ? 1 : 0;
}

/** 对外版本（收包线程分流用）*/
int32_t srtp_is_rtcp_packet(const uint8_t *pu8_data, uint32_t u32_len)
{
    return is_rtcp_packet(pu8_data, u32_len);
}

int32_t srtp_session_protect_rtcp(srtp_session_t *pst_session, uint8_t *pu8_pkt,
                                  uint32_t *pu32_len, uint32_t u32_capacity)
{
    srtp_err_status_t en_status;
    int               s32_len;

    if ((NULL == pst_session) || (NULL == pu8_pkt) || (NULL == pu32_len))
    {
        return -1;
    }

    /* 明文 RTCP 最小 8 字节（头 4 + SSRC 4）*/
    if (*pu32_len < 8u)
    {
        pst_session->st_stats.too_short_count++;
        return -1;
    }

    /* ★ 容量检查：SRTCP 会往尾部加 14 字节（4 索引 + 10 标签）。
     *   仍按 libsrtp 的契约用 144 做上界判断（宁可保守）。*/
    if ((uint32_t)*pu32_len + SRTP_MAX_TRAILER_BYTES > u32_capacity)
    {
        return -1;
    }

    if (NULL == pst_session->pst_ctx)
    {
        return -1;
    }

    s32_len = (int)(*pu32_len);

    en_status = srtp_protect_rtcp(pst_session->pst_ctx, pu8_pkt, &s32_len);
    if (srtp_err_status_ok != en_status)
    {
        pst_session->st_stats.protect_rtcp_failed_count++;
        return -1;
    }

    *pu32_len = (uint32_t)s32_len;
    pst_session->st_stats.protected_rtcp_count++;

    return 0;
}

int32_t srtp_session_unprotect_rtcp(srtp_session_t *pst_session,
                                    uint8_t *pu8_pkt, uint32_t *pu32_len,
                                    uint32_t u32_capacity)
{
    srtp_err_status_t en_status;
    int               s32_len;

    if ((NULL == pst_session) || (NULL == pu8_pkt) || (NULL == pu32_len))
    {
        return -1;
    }

    /* 最小 SRTCP = 明文 8 + 索引 4 + 标签（10 或 16）*/
    if ((*pu32_len < 8u + 4u + tag_len_of(pst_session->en_profile)) ||
        (*pu32_len > u32_capacity))
    {
        pst_session->st_stats.too_short_count++;
        return -1;
    }

    if (NULL == pst_session->pst_ctx)
    {
        return -1;
    }

    s32_len = (int)(*pu32_len);

    en_status = srtp_unprotect_rtcp(pst_session->pst_ctx, pu8_pkt, &s32_len);

    /* ★★ 与 SRTP 侧同样的分类逻辑（见 srtp_session_unprotect 的说明）：
     *
     *   auth_fail(7)   → 真错误（包被篡改/密钥不对）
     *   replay_fail(9) → ★ 对 RTCP 尤其正常！
     *                    浏览器会因丢包重发同一个 RR/PLI，
     *                    忽略即可，绝不能当攻击日志刷屏。
     */
    if (srtp_err_status_ok != en_status)
    {
        if (srtp_err_status_auth_fail == en_status)
        {
            pst_session->st_stats.auth_rtcp_failed_count++;
            return -2;
        }

        if ((srtp_err_status_replay_fail == en_status) ||
            (srtp_err_status_replay_old == en_status))
        {
            pst_session->st_stats.replay_rtcp_failed_count++;
            return -3;
        }

        return -1;
    }

    *pu32_len = (uint32_t)s32_len;
    pst_session->st_stats.unprotected_rtcp_count++;

    return 0;
}

/* ============================ ROC 读写 ============================ */

int32_t srtp_session_get_roc(srtp_session_t *pst_session, uint32_t *pu32_roc)
{
    if ((NULL == pst_session) || (NULL == pu32_roc) ||
        (NULL == pst_session->pst_ctx))
    {
        return -1;
    }

    if (srtp_get_stream_roc(pst_session->pst_ctx, pst_session->u32_ssrc,
                            pu32_roc) != srtp_err_status_ok)
    {
        return -1;
    }

    return 0;
}

int32_t srtp_session_set_roc(srtp_session_t *pst_session, uint32_t u32_roc)
{
    if ((NULL == pst_session) || (NULL == pst_session->pst_ctx))
    {
        return -1;
    }

    if (srtp_set_stream_roc(pst_session->pst_ctx, pst_session->u32_ssrc,
                            u32_roc) != srtp_err_status_ok)
    {
        return -1;
    }

    return 0;
}

/* ============================ 统计 ============================ */

int32_t srtp_session_get_stats(srtp_session_t *pst_session,
                               srtp_session_stats_t *pst_stats)
{
    if (NULL == pst_session)
    {
        return -1;
    }

    if (NULL != pst_stats)
    {
        *pst_stats = pst_session->st_stats;
    }

    return 0;
}

void srtp_session_reset_stats(srtp_session_t *pst_session)
{
    if (NULL == pst_session)
    {
        return;
    }

    memset(&pst_session->st_stats, 0, sizeof(pst_session->st_stats));
}

/* ============================ 错误码翻译 ============================ */

const char *srtp_session_strerror(int32_t s32_ret)
{
    switch (s32_ret)
    {
    case 0:
        return "ok";
    case -1:
        return "fail（参数/容量错误）";
    case -2:
        return "auth_fail（认证失败：包被篡改或密钥不匹配）";
    case -3:
        return "replay_fail（重复包：已处理过，关卡7重传时属正常）";
    default:
        return "unknown";
    }
}