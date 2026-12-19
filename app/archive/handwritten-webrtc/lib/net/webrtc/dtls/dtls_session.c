/**
 * @file    dtls_session.c
 * @brief   DTLS 1.2 服务端会话实现（OpenSSL）
 * @author  oysh
 * @date    2026-09-19
 *
 * ============================ 整体流程 ============================
 *
 *   ① SSL_CTX_new(DTLS_server_method())
 *      设置证书、SRTP profile、DTLS 1.2、禁用 TLS 1.3
 *
 *   ② DTLSv1_listen(ssl, &client_addr)
 *      ★ 关键函数，自动完成 cookie 防放大往返：
 *          client → ClientHello (无 cookie)
 *          server → HelloVerifyRequest (带 cookie)
 *          client → ClientHello (带 cookie)
 *      返回 > 0 表示拿到有效客户端地址
 *
 *   ③ BIO_CTRL_DGRAM_SET_CONNECTED 把地址绑到 BIO 上
 *      此后 OpenSSL 的收发就锁定这个对端
 *
 *   ④ SSL_accept() 循环，配合 DTLSv1_handle_timeout() 驱动重传
 *      ★ 忘了调 handle_timeout → 丢一个包就永久卡死（UDP 会丢包）
 *
 *   ⑤ SSL_export_keying_material() 导出 SRTP 密钥
 *
 * ============================ 版本兼容 ============================
 *
 * 本文件要在两套 OpenSSL 上编译：
 *   · 开发机：1.1.1f（Ubuntu 20.04）
 *   · 板子：  3.2.6（Yocto）
 *
 * 差异点已用条件编译处理，见 OPENSSL_VERSION_NUMBER 判断处。
 * 主要差异：生成自签证书的 API（3.0 推荐 EVP_PKEY_Q_keygen）
 */

#include "dtls_session.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>      /* htons / ntohs / inet_ntop */
#include <netinet/in.h>     /* struct sockaddr_in / sockaddr_in6 */
#include <sys/socket.h>

#include <openssl/bio.h>
#include <openssl/crypto.h>     /* CRYPTO_memcmp */
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>       /* HMAC */
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

/* ============================ 默认配置 ============================ */

/** 默认 SRTP profile（WebRTC 强制套件）*/
#define DTLS_DEFAULT_SRTP_PROFILE   "SRTP_AES128_CM_SHA1_80"

/** DTLS 的 MTU。★ RFC 6347 建议，别超过 1500-28(IP/UDP) = 1472。
 *  留富余给隧道封装（VPN 场景），取 1200 稳妥。 */
#define DTLS_MTU                    (1200)

/** 握手期间的 poll 超时（毫秒）。★ 要小于 DTLS 重传间隔 */
#define DTLS_POLL_MS                (200)

/** Cookie 密钥长度（128 位，够用）*/
#define DTLS_COOKIE_SECRET_LEN  (16)

/* ============================ 内部结构 ============================ */

struct dtls_session_t
{
    SSL_CTX   *pst_ctx;
    SSL       *pst_ssl;         /**< 握手完成后保留，用于导出密钥 */

    char       asz_srtp_profile[64];
    char       asz_fingerprint[DTLS_FINGERPRINT_STR_MAX];
    uint8_t    au8_cookie_secret[DTLS_COOKIE_SECRET_LEN];  /**< DTLS cookie 密钥 */
    BIO_ADDR  *pst_peer_addr;   /**< DTLS 对端地址（BIO 内部保存的是此指针，
                                 *   ★ 必须活到会话结束，不能提前释放）*/
    int32_t    b_handshaked;

    dtls_log_fn fn_log;
    void       *p_log_user;

    dtls_stats_t st_stats;
};

/* ============================ 日志 ============================ */

static void dtls_log(dtls_session_t *pst_session, const char *psz_fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void dtls_log(dtls_session_t *pst_session, const char *psz_fmt, ...)
{
    char    asz_line[320];
    va_list st_ap;

    va_start(st_ap, psz_fmt);
    (void)vsnprintf(asz_line, sizeof(asz_line), psz_fmt, st_ap);
    va_end(st_ap);

    /* ★ 有回调走回调；没有就 fallback 到 stderr
     *
     * 为什么需要 fallback：
     *   dtls_session_create() 可能在【调用方设置日志回调之前】就失败
     *   （本项目的 API 是 create → set_log 两步）。若此时直接 return，
     *   创建失败的原因会完全丢失 —— 只剩一句"create 失败"，无从排查。
     *
     * 创建阶段的错误必须【无条件可见】，所以宁可多打一行 stderr。 */
    if ((NULL != pst_session) && (NULL != pst_session->fn_log))
    {
        pst_session->fn_log(asz_line, pst_session->p_log_user);
    }
    else
    {
        (void)fprintf(stderr, "[dtls] %s\n", asz_line);
        (void)fflush(stderr);
    }
}

/** 把 OpenSSL 错误队列里的内容打出来（调试时极其有用）*/
static void dtls_log_ssl_error(dtls_session_t *pst_session,
                               const char *psz_where)
{
    unsigned long u64_err;
    char          asz_buf[256];
    int32_t       s32_any = 0;

    dtls_log(pst_session, "%s 失败，OpenSSL 错误队列：", psz_where);

    for (;;)
    {
        u64_err = ERR_get_error();
        if (0 == u64_err)
        {
            break;
        }
        ERR_error_string_n(u64_err, asz_buf, sizeof(asz_buf));
        dtls_log(pst_session, "  [openssl] %s", asz_buf);
        s32_any = 1;
    }

    if (0 == s32_any)
    {
        dtls_log(pst_session, "  (错误队列为空 —— 不是 OpenSSL 层面的失败)");
    }
}

/* ================================================================
 * DTLS Cookie 回调（防反射放大）
 *
 * ★★ 为什么【必须】有：
 *    OpenSSL 1.1.0+ 的 DTLSv1_listen() 在服务端模式下强制要求注册
 *    cookie 生成/验证回调。没注册会直接报：
 *      error:1415E190:DTLSv1_listen:cookie gen callback failure
 *
 *    这是 DTLS 的防放大机制（RFC 6347 §4.2.1）：
 *      client → ClientHello (cookie 空)
 *      server → HelloVerifyRequest (cookie = HMAC(secret, client_addr))
 *      client → ClientHello (回带 cookie)
 *      server → 重算并比对 → 才继续握手
 *
 *    攻击者伪造源 IP 时收不到 HelloVerifyRequest，握手无法继续，
 *    服务器就不会向受害者发出大得多的 ServerHello（避免放大）。
 *
 * ★ 为什么是"无状态"的：
 *    服务端不保存 cookie，而是每次用"客户端地址 + 固定密钥"重算 HMAC。
 *    这样即使有海量伪造请求，服务端也不需要分配状态。
 * ================================================================ */

/**
 * @brief Cookie 计算核心（生成与验证共用）
 * @return 1 成功；0 失败
 * @note  ★ 不修改统计 —— 统计只在 generate 回调里加，避免重复计数
 */
static int32_t dtls_cookie_compute(SSL *pst_ssl, uint8_t *pu8_out,
                                   uint32_t *pu32_out_len)
{
    dtls_session_t *pst_session;
    BIO_ADDR       *pst_peer = NULL;
    uint8_t         au8_buf[32 + DTLS_COOKIE_SECRET_LEN];
    size_t          sz_addr_len;
    uint32_t        u32_mac_len = 0;
    uint8_t         au8_mac[EVP_MAX_MD_SIZE];

    /* ---- 从 SSL_CTX 取回 session（见 create 里的 app_data 关联）---- */
    pst_session = (dtls_session_t *)SSL_CTX_get_app_data(
                      SSL_get_SSL_CTX(pst_ssl));
    if (NULL == pst_session)
    {
        return 0;
    }

    /* ---- 取客户端地址 ----
     * 此时 OpenSSL 已把 BIO 的 peer 设成发 ClientHello 的那个地址，
     * 所以这里拿到的就是"声称的"来源地址。 */
    pst_peer = BIO_ADDR_new();
    if (NULL == pst_peer)
    {
        return 0;
    }

    if (0 >= BIO_dgram_get_peer(SSL_get_rbio(pst_ssl), pst_peer))
    {
        BIO_ADDR_free(pst_peer);
        dtls_log(pst_session, "cookie：取不到对端地址");
        return 0;
    }

    /* ---- 拼 HMAC 输入：地址原始字节 ‖ cookie 密钥 ----
     * ⚠️ BIO_ADDR_rawaddress 第 3 个参数是【指针】（in/out）：
     *      入参 = 缓冲区容量；出参 = 实际写入长度
     *    返回 1 成功 / 0 失败（不支持该地址族）。 */
    sz_addr_len = sizeof(au8_buf) - DTLS_COOKIE_SECRET_LEN;
    if (1 != BIO_ADDR_rawaddress(pst_peer, au8_buf, &sz_addr_len))
    {
        BIO_ADDR_free(pst_peer);
        dtls_log(pst_session, "cookie：取不到对端地址原始字节");
        return 0;
    }
    BIO_ADDR_free(pst_peer);

    if ((0 == sz_addr_len) || (sz_addr_len > 32))
    {
        dtls_log(pst_session, "cookie：地址长度异常（%u）",
                 (unsigned)sz_addr_len);
        return 0;
    }

    memcpy(au8_buf + sz_addr_len, pst_session->au8_cookie_secret,
           DTLS_COOKIE_SECRET_LEN);

    /* ---- HMAC-SHA256(key=cookie_secret, data=addr‖secret) ----
     * ★ 把 secret 同时当 key 和 data 的一部分：这样攻击者即使猜到
     *   地址格式，没有 secret 也伪造不出合法 cookie。 */
    if (NULL == HMAC(EVP_sha256(), pst_session->au8_cookie_secret,
                     DTLS_COOKIE_SECRET_LEN,
                     au8_buf, sz_addr_len + DTLS_COOKIE_SECRET_LEN,
                     au8_mac, &u32_mac_len))
    {
        dtls_log(pst_session, "cookie：HMAC 计算失败");
        return 0;
    }

    memcpy(pu8_out, au8_mac, u32_mac_len);
    *pu32_out_len = u32_mac_len;
    return 1;
}

/** Cookie 生成回调（收到第一个 ClientHello 时调用）*/
static int32_t dtls_cookie_generate_cb(SSL *pst_ssl, uint8_t *pu8_cookie,
                                       uint32_t *pu32_cookie_len)
{
    int32_t s32_ret = dtls_cookie_compute(pst_ssl, pu8_cookie,
                                          pu32_cookie_len);
    if (1 == s32_ret)
    {
        dtls_session_t *pst_session =
            (dtls_session_t *)SSL_CTX_get_app_data(SSL_get_SSL_CTX(pst_ssl));
        if (NULL != pst_session)
        {
            pst_session->st_stats.u64_cookie_sent++;
        }
    }
    return s32_ret;
}

/** Cookie 验证回调（收到带 cookie 的第二个 ClientHello 时调用）*/
static int32_t dtls_cookie_verify_cb(SSL *pst_ssl, const uint8_t *pu8_cookie,
                                     uint32_t u32_cookie_len)
{
    uint8_t  au8_expect[EVP_MAX_MD_SIZE];
    uint32_t u32_expect_len = 0;

    if (1 != dtls_cookie_compute(pst_ssl, au8_expect, &u32_expect_len))
    {
        return 0;
    }

    if (u32_expect_len != u32_cookie_len)
    {
        return 0;
    }

    /* ★ 用 CRYPTO_memcmp 而不是 memcmp：恒定时间比较，防时序侧信道。
     *   cookie 由密钥派生，用 memcmp 会因"比较到第几字节才不同"而
     *   泄漏信息（理论上可被利用来逐字节爆破）。 */
    return (0 == CRYPTO_memcmp(au8_expect, pu8_cookie, u32_cookie_len)) ? 1 : 0;
}

/* ================================================================
 * 自签证书生成
 *
 * 为什么要自己生成：设备出厂前要烧一张长期证书（你项目里用
 * gen_dtls_cert.py 生成，有效期 2000-2100）。但如果启动时没提供
 * 证书文件，自动生成一张能保证"开箱即用"，便于调试。
 *
 * ★ 用 EC（P-256）而不是 RSA：
 *     生成快 100 倍（毫秒 vs 秒级），且 WebRTC 生态常用 ECDSA。
 * ================================================================ */

/** 生成 EC P-256 私钥（兼容 OpenSSL 1.1.1 / 3.x）*/
static EVP_PKEY *gen_ec_key(void)
{
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    /* OpenSSL 3.0+ 有便捷函数 */
    return EVP_EC_gen("P-256");
#else
    /* 1.1.1 路径：手搓 EC_KEY */
    EVP_PKEY *pst_pkey = NULL;
    EC_KEY   *pst_ec;

    pst_ec = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
    if (NULL == pst_ec)
    {
        return NULL;
    }

    if (1 != EC_KEY_generate_key(pst_ec))
    {
        EC_KEY_free(pst_ec);
        return NULL;
    }

    pst_pkey = EVP_PKEY_new();
    if (NULL == pst_pkey)
    {
        EC_KEY_free(pst_ec);
        return NULL;
    }

    if (1 != EVP_PKEY_assign_EC_KEY(pst_pkey, pst_ec))
    {
        EVP_PKEY_free(pst_pkey);
        EC_KEY_free(pst_ec);
        return NULL;
    }
    /* assign 成功后 pst_ec 的所有权归 pst_pkey，不再单独释放 */

    return pst_pkey;
#endif
}

/**
 * @brief 生成自签证书并装进 SSL_CTX
 * @return 0 成功；-1 失败
 * @note  有效期 2000-2100（覆盖板子时钟不准的各种情况）
 */
static int32_t gen_self_signed_cert(dtls_session_t *pst_session)
{
    EVP_PKEY       *pst_pkey = NULL;
    X509           *pst_x509 = NULL;
    X509_NAME      *pst_name = NULL;
    EVP_MD         *pst_md   = NULL;
    int32_t         s32_ret  = -1;

    pst_pkey = gen_ec_key();
    if (NULL == pst_pkey)
    {
        dtls_log(pst_session, "生成 EC 私钥失败");
        return -1;
    }

    pst_x509 = X509_new();
    if (NULL == pst_x509)
    {
        EVP_PKEY_free(pst_pkey);
        return -1;
    }

    /* ---- 版本 3 ---- */
    (void)X509_set_version(pst_x509, 2);

    /* ---- 序列号（随机）---- */
    {
        uint32_t u32_serial = 0;
        if (1 != RAND_bytes((unsigned char *)&u32_serial,
                            (int)sizeof(u32_serial)))
        {
            goto out;
        }
        (void)ASN1_INTEGER_set(X509_get_serialNumber(pst_x509),
                               (long)(u32_serial & 0x7FFFFFFFu));
    }

    /* ---- 有效期 ---- */
    /* ⚠️ API 版本差异：
     *   OpenSSL 1.1.1：X509_get_notBefore / X509_get_notAfter
     *   OpenSSL 3.0+ ：X509_getm_notBefore / X509_getm_notAfter（m = mutable）
     * 用条件编译两种都支持 —— 因为本项目要在 1.1.1f（开发机）和
     * 3.2.6（板子）上都能编。
     *
     * ★ 为什么用"+100 年"而不是手搓 2000-2100 绝对时间：
     *   自动生成的证书只为调试（正式设备用 gen_dtls_cert.py 生成的固定证书）。
     *   +100 年已足够宽容，且不用拼 ASN1_TIME 字符串。
     */
    {
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
        X509_gmtime_adj(X509_getm_notBefore(pst_x509), 0);
        X509_gmtime_adj(X509_getm_notAfter(pst_x509),
                        (long)60 * 60 * 24 * 365 * 100);
#else
        X509_gmtime_adj(X509_get_notBefore(pst_x509), 0);
        X509_gmtime_adj(X509_get_notAfter(pst_x509),
                        (long)60 * 60 * 24 * 365 * 100);
#endif
    }

    /* ---- 主体 ---- */
    pst_name = X509_get_subject_name(pst_x509);
    if (NULL == pst_name)
    {
        goto out;
    }
    (void)X509_NAME_add_entry_by_txt(pst_name, "O", MBSTRING_ASC,
                                     (const unsigned char *)"rv1126b-ipc",
                                     -1, -1, 0);
    (void)X509_NAME_add_entry_by_txt(pst_name, "CN", MBSTRING_ASC,
                                     (const unsigned char *)"rv1126b-dtls",
                                     -1, -1, 0);

    if (1 != X509_set_issuer_name(pst_x509, pst_name))
    {
        goto out;
    }

    if (1 != X509_set_pubkey(pst_x509, pst_pkey))
    {
        goto out;
    }

    /* ---- 签名（自签）----
     * ★★ 返回值语义陷阱（踩过，浪费了半天）：
     *   X509_sign() 成功时返回【签名的字节数】，失败才返回 0。
     *   不是"成功返回 1"！ECDSA P-256 的 DER 签名约 70~72 字节，
     *   RSA 2048 是 256 字节。
     *
     *   曾写成 `if (1 != X509_sign(...))` → 实际返回 71 → 被误判失败，
     *   报"X509_sign 失败"且错误队列为空（因为根本没出错）。
     *   一度误以为是 OpenSSL 1.1.1 的版本兼容问题。
     */
    pst_md = (EVP_MD *)EVP_sha256();
    if (0 >= X509_sign(pst_x509, pst_pkey, pst_md))
    {
        /* ★ 失败的【真正原因】在 OpenSSL 错误队列里 ——
         *   只打一句"签名失败"等于什么都没说。 */
        dtls_log_ssl_error(pst_session, "X509_sign");
        dtls_log(pst_session, "  pkey 类型=%d  位数=%d",
                 EVP_PKEY_id(pst_pkey), EVP_PKEY_bits(pst_pkey));
        goto out;
    }

    /* ---- 装进 SSL_CTX ---- */
    if (1 != SSL_CTX_use_certificate(pst_session->pst_ctx, pst_x509))
    {
        dtls_log_ssl_error(pst_session, "SSL_CTX_use_certificate");
        goto out;
    }
    if (1 != SSL_CTX_use_PrivateKey(pst_session->pst_ctx, pst_pkey))
    {
        dtls_log_ssl_error(pst_session, "SSL_CTX_use_PrivateKey");
        goto out;
    }

    dtls_log(pst_session, "已自动生成自签 EC P-256 证书（有效期 100 年）");
    s32_ret = 0;

out:
    if (NULL != pst_x509)
    {
        X509_free(pst_x509);
    }
    if (NULL != pst_pkey)
    {
        EVP_PKEY_free(pst_pkey);
    }
    return s32_ret;
}

/* ============================ 创建 / 销毁 ============================ */

dtls_session_t *dtls_session_create(const char *psz_cert_path,
                                    const char *psz_key_path,
                                    const char *psz_srtp_profile)
{
    dtls_session_t *pst_session;
    const char     *psz_profile;

    pst_session = (dtls_session_t *)calloc(1, sizeof(*pst_session));
    if (NULL == pst_session)
    {
        return NULL;
    }

    psz_profile = (NULL != psz_srtp_profile) ? psz_srtp_profile
                                             : DTLS_DEFAULT_SRTP_PROFILE;
    (void)snprintf(pst_session->asz_srtp_profile,
                   sizeof(pst_session->asz_srtp_profile), "%s", psz_profile);

    /* ---- SSL_CTX ---- */
    pst_session->pst_ctx = SSL_CTX_new(DTLS_server_method());
    if (NULL == pst_session->pst_ctx)
    {
        free(pst_session);
        return NULL;
    }

        /* ---- ① 生成 cookie 密钥 ----
     * 每个 session 一份（用 SSL_CTX 的 app_data 关联回调）。
     * ★ 用随机数而不是固定值：即使某台设备的密钥泄漏，也不影响其他设备。 */
    if (1 != RAND_bytes(pst_session->au8_cookie_secret,
                        DTLS_COOKIE_SECRET_LEN))
    {
        dtls_log(pst_session, "生成 cookie 密钥失败");
        SSL_CTX_free(pst_session->pst_ctx);
        free(pst_session);
        return NULL;
    }

    /* ---- ② 把 session 关联到 SSL_CTX ----
     * cookie 回调的签名只给 SSL*，拿不到 session 指针。
     * 用 app_data 关联后，回调里可用 SSL_CTX_get_app_data 取回。 */
    (void)SSL_CTX_set_app_data(pst_session->pst_ctx, pst_session);

    /* ---- ③ 注册 cookie 回调 ----
     * ★★ 不注册这两行，DTLSv1_listen 会直接失败：
     *      error:1415E190:DTLSv1_listen:cookie gen callback failure */
    (void)SSL_CTX_set_cookie_generate_cb(pst_session->pst_ctx,
                                         dtls_cookie_generate_cb);
    (void)SSL_CTX_set_cookie_verify_cb(pst_session->pst_ctx,
                                       dtls_cookie_verify_cb);

    /* ★ 只允许 DTLS 1.2 —— WebRTC 不用 DTLS 1.0/1.3(1.3 是另一套) */
    if (1 != SSL_CTX_set_min_proto_version(pst_session->pst_ctx,
                                           DTLS1_2_VERSION))
    {
        dtls_log(pst_session, "设置 DTLS1.2 最低版本失败");
    }
    if (1 != SSL_CTX_set_max_proto_version(pst_session->pst_ctx,
                                           DTLS1_2_VERSION))
    {
        dtls_log(pst_session, "设置 DTLS1.2 最高版本失败");
    }

    /* ★ 不校验证书（WebRTC 靠 SDP 里的 fingerprint 绑定，不走 CA 链）
     *   如果这里开着验证，浏览器自签证书会被拒 → 握手失败 */
    SSL_CTX_set_verify(pst_session->pst_ctx, SSL_VERIFY_NONE, NULL);

    /* ★ 不验证客户端证书（WebRTC 不要求客户端证书）*/
    SSL_CTX_set_verify_depth(pst_session->pst_ctx, 0);

    /* ★ read_ahead：DTLS 必须开，否则 MTU 计算不准 */
    SSL_CTX_set_read_ahead(pst_session->pst_ctx, 1);

    /* ---- 证书 ---- */
    if ((NULL != psz_cert_path) && (NULL != psz_key_path) &&
        ('\0' != psz_cert_path[0]))
    {
        if (1 != SSL_CTX_use_certificate_file(pst_session->pst_ctx,
                                              psz_cert_path,
                                              SSL_FILETYPE_PEM))
        {
            dtls_log_ssl_error(pst_session, "加载证书");
            SSL_CTX_free(pst_session->pst_ctx);
            free(pst_session);
            return NULL;
        }
        if (1 != SSL_CTX_use_PrivateKey_file(pst_session->pst_ctx,
                                             psz_key_path,
                                             SSL_FILETYPE_PEM))
        {
            dtls_log_ssl_error(pst_session, "加载私钥");
            SSL_CTX_free(pst_session->pst_ctx);
            free(pst_session);
            return NULL;
        }
        if (1 != SSL_CTX_check_private_key(pst_session->pst_ctx))
        {
            dtls_log(pst_session, "私钥与证书不匹配");
            SSL_CTX_free(pst_session->pst_ctx);
            free(pst_session);
            return NULL;
        }
        dtls_log(pst_session, "已加载证书：%s", psz_cert_path);
    }
    else
    {
        /* 没提供证书 → 自动生成一张 */
        if (0 != gen_self_signed_cert(pst_session))
        {
            SSL_CTX_free(pst_session->pst_ctx);
            free(pst_session);
            return NULL;
        }
    }

    /* ---- SRTP profile ---- */
    /* ★ 这个函数的参数是【冒号分隔】的列表，可以给多个候选，
     *   由 OpenSSL 与对端协商选一个。我们只给一个（WebRTC 强制套件）。*/
    if (0 != SSL_CTX_set_tlsext_use_srtp(pst_session->pst_ctx,
                                         pst_session->asz_srtp_profile))
    {
        dtls_log(pst_session, "设置 use_srtp 扩展失败（profile=%s）",
                 pst_session->asz_srtp_profile);
        SSL_CTX_free(pst_session->pst_ctx);
        free(pst_session);
        return NULL;
    }

    /* ---- 预计算指纹（SDP 要用，提前算好避免握手后才失败）---- */
    {
        X509      *pst_cert;
        uint8_t    au8_digest[EVP_MAX_MD_SIZE];
        uint32_t   u32_digest_len = 0;
        char       asz_hex[DTLS_FINGERPRINT_STR_MAX];
        char      *p_out;
        uint32_t   u32_i;

        pst_cert = SSL_CTX_get0_certificate(pst_session->pst_ctx);
        if (NULL == pst_cert)
        {
            dtls_log(pst_session, "取不到证书对象");
            SSL_CTX_free(pst_session->pst_ctx);
            free(pst_session);
            return NULL;
        }

        if (1 != X509_digest(pst_cert, EVP_sha256(), au8_digest,
                             &u32_digest_len))
        {
            dtls_log_ssl_error(pst_session, "X509_digest");
            SSL_CTX_free(pst_session->pst_ctx);
            free(pst_session);
            return NULL;
        }

        /* 转成 "AB:CD:EF:..." 的大写十六进制 */
        p_out = asz_hex;
        for (u32_i = 0; u32_i < u32_digest_len; u32_i++)
        {
            int32_t s32_n = snprintf(p_out,
                                     (size_t)(sizeof(asz_hex) -
                                              (size_t)(p_out - asz_hex)),
                                     (0 == u32_i) ? "%02X" : ":%02X",
                                     au8_digest[u32_i]);
            if (s32_n <= 0)
            {
                break;
            }
            p_out += s32_n;
        }

        (void)snprintf(pst_session->asz_fingerprint,
                       sizeof(pst_session->asz_fingerprint), "%s", asz_hex);
    }

    dtls_log(pst_session, "指纹（写进 SDP a=fingerprint）：%s",
             pst_session->asz_fingerprint);

    return pst_session;
}

void dtls_session_destroy(dtls_session_t *pst_session)
{
    if (NULL == pst_session)
    {
        return;
    }

    /* ★ 先释放对端地址 —— 必须在 SSL_free 之前，
     *   因为 SSL_free 会连带释放 BIO，而 BIO 内部持有这个指针。 */
    if (NULL != pst_session->pst_peer_addr)
    {
        BIO_ADDR_free(pst_session->pst_peer_addr);
        pst_session->pst_peer_addr = NULL;
    }

    if (NULL != pst_session->pst_ssl)
    {
        SSL_free(pst_session->pst_ssl);
        pst_session->pst_ssl = NULL;
    }

    if (NULL != pst_session->pst_ctx)
    {
        SSL_CTX_free(pst_session->pst_ctx);
        pst_session->pst_ctx = NULL;
    }

    free(pst_session);
}

void dtls_session_set_log(dtls_session_t *pst_session, dtls_log_fn fn_log,
                          void *p_log_user)
{
    if (NULL == pst_session)
    {
        return;
    }

    pst_session->fn_log     = fn_log;
    pst_session->p_log_user = p_log_user;
}

void dtls_session_reset(dtls_session_t *pst_session)
{
    if (NULL == pst_session)
    {
        return;
    }

    /* ★ 顺序必须与 destroy 一致：
     *   BIO_ADDR 必须在 SSL_free 之前释放 ——
     *   SSL_free 会连带释放 BIO，而 dgram BIO 内部【只保存该指针】，
     *   BIO 析构时会自己去 free 它（见 bss_dgram.c 的 dgram_free）。
     *   所以这里先摘下来，避免双重释放。*/
    if (NULL != pst_session->pst_peer_addr)
    {
        BIO_ADDR_free(pst_session->pst_peer_addr);
        pst_session->pst_peer_addr = NULL;
    }

    if (NULL != pst_session->pst_ssl)
    {
        SSL_free(pst_session->pst_ssl);
        pst_session->pst_ssl = NULL;
    }

    /* ★ b_handshaked 必须清掉 —— 否则下次导出密钥会以为已握手 */
    pst_session->b_handshaked = 0;

    dtls_log(pst_session, "会话已复位（可重新握手）");
}

/* ============================ 指纹 ============================ */

int32_t dtls_session_get_fingerprint(const dtls_session_t *pst_session,
                                     char *psz_out, uint32_t u32_out_cap)
{
    if ((NULL == pst_session) || (NULL == psz_out) || (0u == u32_out_cap))
    {
        return DTLS_ERR_PARAM;
    }

    if (strlen(pst_session->asz_fingerprint) >= (size_t)u32_out_cap)
    {
        return DTLS_ERR_PARAM;
    }

    (void)snprintf(psz_out, u32_out_cap, "%s", pst_session->asz_fingerprint);
    return DTLS_OK;
}

/* ============================ 握手 ============================ */

/**
 * @brief 等待 socket 可读（带超时）
 * @return 1 可读；0 超时；-1 错误
 */
static int32_t wait_readable(int32_t s32_fd, int32_t s32_timeout_ms)
{
    struct pollfd st_pfd;
    int32_t       s32_ret;

    st_pfd.fd      = s32_fd;
    st_pfd.events  = POLLIN;
    st_pfd.revents = 0;

    s32_ret = poll(&st_pfd, 1, s32_timeout_ms);
    if (s32_ret < 0)
    {
        return (EINTR == errno) ? 0 : -1;
    }
    if (0 == s32_ret)
    {
        return 0;
    }
    return (0 != (st_pfd.revents & POLLIN)) ? 1 : 0;
}

int32_t dtls_session_handshake(dtls_session_t *pst_session, int32_t s32_fd,
                               uint32_t u32_timeout_sec)
{
    BIO        *pst_bio     = NULL;
    BIO_ADDR   *pst_client  = NULL;
    int32_t     s32_ret;
    int32_t     s32_accept;
    int32_t     s32_ssl_err;
    time_t      t_deadline;
    uint32_t    u32_timeout;
    struct timeval st_tv;

    if ((NULL == pst_session) || (s32_fd < 0))
    {
        return DTLS_ERR_PARAM;
    }

    if (NULL != pst_session->pst_ssl)
    {
        return DTLS_ERR_BUSY;       /* 已握手过 */
    }

    u32_timeout = (0u != u32_timeout_sec) ? u32_timeout_sec
                                          : DTLS_HANDSHAKE_TIMEOUT_SEC;

    pst_session->st_stats.u64_handshake_attempts++;

    /* ---- 建 SSL 对象 ---- */
    pst_session->pst_ssl = SSL_new(pst_session->pst_ctx);
    if (NULL == pst_session->pst_ssl)
    {
        pst_session->st_stats.u64_handshake_failed++;
        return DTLS_ERR_SSL_CTX;
    }

    /* ★ MTU：先禁用 OpenSSL 的 MTU 查询（它默认会去问内核，
     *   在某些系统上失败），然后手动设一个安全值 */
    (void)SSL_set_options(pst_session->pst_ssl, SSL_OP_NO_QUERY_MTU);
    (void)SSL_set_mtu(pst_session->pst_ssl, DTLS_MTU);

    /* ---- BIO 包 socket ---- */
    /* ★ 用 BIO_NOCLOSE：socket 的生命周期由调用方管理，我们不关它 */
    pst_bio = BIO_new_dgram(s32_fd, BIO_NOCLOSE);
    if (NULL == pst_bio)
    {
        dtls_log_ssl_error(pst_session, "BIO_new_dgram");
        goto fail;
    }

    /* ★★ 超时必须设在【socket 层】，不能设在 BIO 层！★
     *
     * 这个差异是踩过的坑，含义完全不同：
     *
     *   BIO_CTRL_DGRAM_SET_RECV_TIMEOUT（错的）：
     *     超时后 dgram BIO 返回 0 → SSL 层解释为 "EOF/对端关闭"
     *     → SSL_accept 返回 SSL_ERROR_SYSCALL（错误码 5）
     *     → 且 OpenSSL 错误队列【为空】（不是密码学错误，无从提示）
     *     症状：cookie 交换正常，但 SSL_accept 立刻失败，原因看不出来
     *
     *   SO_RCVTIMEO（对的）：
     *     超时后 recv 返回 -1/EAGAIN → dgram BIO 的 BIO_should_retry()
     *     返回真 → SSL 层返回 SSL_ERROR_WANT_READ
     *     → 我们的循环就能继续驱动 DTLSv1_handle_timeout() 做重传
     *
     * ★ 为什么 socket 要有超时（而不是纯阻塞）：
     *   纯阻塞的话 SSL_accept 会卡在 recv 里，永远不返回 WANT_READ，
     *   DTLS 的重传定时器就永远没机会执行 —— UDP 一丢包握手就死。
     */
    st_tv.tv_sec  = 1;
    st_tv.tv_usec = 0;
    (void)setsockopt(s32_fd, SOL_SOCKET, SO_RCVTIMEO, &st_tv, sizeof(st_tv));

    SSL_set_bio(pst_session->pst_ssl, pst_bio, pst_bio);
    pst_bio = NULL;     /* 所有权已转移给 SSL */

    /* ================================================================
     * 阶段 ①：DTLSv1_listen —— cookie 防放大往返
     *
     * 这一步内部会：
     *   client → ClientHello (cookie 为空)
     *   server → HelloVerifyRequest (含 cookie = f(客户端地址, 服务端密钥))
     *   client → ClientHello (回带 cookie)
     *   函数返回 > 0 表示 cookie 校验通过，*pst_client 填好对端地址
     *
     * ★ 为什么必须做：防止攻击者伪造源 IP 让服务器向无辜受害者
     *   发送大量 ServerHello（反射放大攻击）。
     * ================================================================ */
    pst_client = BIO_ADDR_new();
    if (NULL == pst_client)
    {
        goto fail;
    }

    t_deadline = time(NULL) + (time_t)u32_timeout;

    dtls_log(pst_session, "等待 ClientHello（含 cookie 交换）…");

    for (;;)
    {
        ERR_clear_error();
        s32_ret = DTLSv1_listen(pst_session->pst_ssl, pst_client);

        if (s32_ret > 0)
        {
            break;      /* cookie 通过，拿到客户端地址 */
        }

        if (0 == s32_ret)
        {
            /* 收到非 ClientHello 包（或 cookie 校验中的中间态），继续等 */
            //pst_session->st_stats.u64_cookie_sent++;
        }
        else
        {
            s32_ssl_err = SSL_get_error(pst_session->pst_ssl, s32_ret);
            if ((SSL_ERROR_WANT_READ != s32_ssl_err) &&
                (SSL_ERROR_WANT_WRITE != s32_ssl_err))
            {
                dtls_log_ssl_error(pst_session, "DTLSv1_listen");
                goto fail;
            }
        }

        if (time(NULL) >= t_deadline)
        {
            dtls_log(pst_session, "等待 ClientHello 超时（%us）", u32_timeout);
            pst_session->st_stats.u64_handshake_failed++;
            BIO_ADDR_free(pst_client);
            /* ★★ 必须复位！否则 SSL 对象残留在会话上，
             *   下一次调用立刻 DTLS_ERR_BUSY（详见 dtls_session_reset 注释）。*/
            dtls_session_reset(pst_session);
            return DTLS_ERR_TIMEOUT;
        }
    }

    dtls_log(pst_session, "cookie 校验通过，客户端地址已确认");

    /* ================================================================
     * 阶段 ②：把客户端地址绑到 BIO 上
     * 此后 OpenSSL 只认这一个对端，send/recv 不再需要地址参数
     *
     * ⚠️⚠️ 这里有个【极易踩的内存陷阱】：
     *   BIO_CTRL_DGRAM_SET_CONNECTED 内部只【保存指针】，不拷贝内容：
     *       b->peer = (BIO_ADDR *)ptr;   // 见 bss_dgram.c
     *   所以 BIO_ADDR 的生命周期必须覆盖整个 SSL 会话！
     *   如果在这里 BIO_ADDR_free()，后续 SSL_accept 做 sendto 时
     *   就会用悬空指针 → sendto 失败 → SSL_ERROR_SYSCALL(5)
     *   → 且 OpenSSL 错误队列【为空】（内存错误不入队列），极难定位。
     *
     *   解法：把地址存进 session，等 destroy 时才释放。
     * ================================================================ */

    /* ================================================================
     * ★★ 必须把 socket 也 connect() 到对端 ★★
     *
     * 为什么必需（实测踩过，errno=89 就是这个原因）：
     *
     *   BIO_CTRL_DGRAM_SET_CONNECTED 的作用【只是】把 BIO 内部的
     *   data->connected 置 1，让 OpenSSL 的 dgram_write() 走 send()
     *   分支 —— 它【不会】替你 connect socket。
     *
     *   而 send() 在未 connect 的 UDP socket 上，内核只返回一个错误：
     *       EDESTADDRREQ(89) "Destination address required"
     *
     *   症状：cookie 交换正常（那阶段用 recvfrom/sendto），
     *         一到 SSL_accept 就立刻 SSL_ERROR_SYSCALL(5)，
     *         且 OpenSSL 错误队列为空（内核错误不入队列）。
     *
     * ★ 为什么手工拼 sockaddr 而不用 BIO_ADDR_sockaddr()：
     *   后者返回 const 指针且无长度出参，还要处理 IPv4/IPv6 差异；
     *   用 rawaddress/rawport/family 三个稳定 API 更直白。
     * ================================================================ */
    {
        uint8_t  au8_peer_ip[16];
        size_t   sz_ip_len = sizeof(au8_peer_ip);
        uint16_t u16_peer_port;
        int32_t  s32_family;
        int32_t  s32_conn_ret;

        memset(au8_peer_ip, 0, sizeof(au8_peer_ip));

        /* ★ BIO_ADDR_rawport 返回的已经是【网络字节序】，无需 ntohs */
        u16_peer_port = BIO_ADDR_rawport(pst_client);
        s32_family    = BIO_ADDR_family(pst_client);

        if (1 != BIO_ADDR_rawaddress(pst_client, au8_peer_ip, &sz_ip_len))
        {
            dtls_log(pst_session, "取对端地址原始字节失败，无法 connect");
            BIO_ADDR_free(pst_client);
            goto fail;
        }

        s32_conn_ret = -1;

        if (AF_INET == s32_family)
        {
            struct sockaddr_in st_peer;

            memset(&st_peer, 0, sizeof(st_peer));
            st_peer.sin_family = AF_INET;
            st_peer.sin_port   = u16_peer_port;     /* 已是网络字节序 */
            memcpy(&st_peer.sin_addr, au8_peer_ip, 4);

            s32_conn_ret = connect(s32_fd, (struct sockaddr *)&st_peer,
                                   (socklen_t)sizeof(st_peer));

            if (0 == s32_conn_ret)
            {
                dtls_log(pst_session, "socket 已 connect 到 %u.%u.%u.%u:%u",
                         au8_peer_ip[0], au8_peer_ip[1], au8_peer_ip[2],
                         au8_peer_ip[3], (unsigned)ntohs(u16_peer_port));
            }
        }
        else if (AF_INET6 == s32_family)
        {
            struct sockaddr_in6 st_peer6;

            memset(&st_peer6, 0, sizeof(st_peer6));
            st_peer6.sin6_family = AF_INET6;
            st_peer6.sin6_port   = u16_peer_port;
            memcpy(&st_peer6.sin6_addr, au8_peer_ip, 16);

            s32_conn_ret = connect(s32_fd, (struct sockaddr *)&st_peer6,
                                   (socklen_t)sizeof(st_peer6));

            if (0 == s32_conn_ret)
            {
                dtls_log(pst_session, "socket 已 connect 到 [IPv6]:%u",
                         (unsigned)ntohs(u16_peer_port));
            }
        }
        else
        {
            dtls_log(pst_session, "不支持的地址族：%d", s32_family);
            BIO_ADDR_free(pst_client);
            goto fail;
        }

        if (0 != s32_conn_ret)
        {
            /* ★ 这一步失败就【不能继续】——
             *   没 connect 的话后面 SSL_accept 必定 errno=89。 */
            dtls_log(pst_session, "connect() 失败：errno=%d (%s)", errno,
                     strerror(errno));
            BIO_ADDR_free(pst_client);
            goto fail;
        }
    }

    /* BIO 层绑定（★ 指针交给 session 保管，不能 free）*/
    {
        BIO *pst_wbio = SSL_get_wbio(pst_session->pst_ssl);
        if (NULL != pst_wbio)
        {
            (void)BIO_ctrl(pst_wbio, BIO_CTRL_DGRAM_SET_CONNECTED, 0,
                           pst_client);
        }
        else
        {
            dtls_log(pst_session, "取不到 wbio —— 无法绑定对端");
            BIO_ADDR_free(pst_client);
            goto fail;
        }
    }

    /* ★ 不 free！转交给 session，destroy 时才释放 */
    pst_session->pst_peer_addr = pst_client;
    pst_client = NULL;      /* 本地指针置空，避免 fail 分支重复释放 */

    /* ================================================================
     * 阶段 ③：SSL_accept —— 完成剩余握手
     *
     * ★★ 关键：必须用 DTLSv1_handle_timeout 驱动重传。
     *    UDP 会丢包，DTLS 靠超时重传完成握手。忘了调这个函数，
     *    丢一个包就永久卡死，而且【不报任何错】。
     * ================================================================ */
    dtls_log(pst_session, "开始 SSL_accept…");

    for (;;)
    {
        ERR_clear_error();
        s32_accept = SSL_accept(pst_session->pst_ssl);

        if (1 == s32_accept)
        {
            break;      /* 握手完成 */
        }

        s32_ssl_err = SSL_get_error(pst_session->pst_ssl, s32_accept);

        if ((SSL_ERROR_WANT_READ != s32_ssl_err) &&
            (SSL_ERROR_WANT_WRITE != s32_ssl_err))
        {
            dtls_log_ssl_error(pst_session, "SSL_accept");
            dtls_log(pst_session, "握手失败：OpenSSL 错误码 %d", s32_ssl_err);

            /* ★ 当错误码 = 5 (SSL_ERROR_SYSCALL) 且错误队列为空时，
             *   真正的原因在 errno 里 —— 不打出来就完全无法定位。
             *   典型场景：sendto/recv 用了无效地址（BIO 的 peer 悬空）。*/
            dtls_log(pst_session, "  errno = %d (%s)", errno,
                     (0 != errno) ? strerror(errno) : "未设置 —— 可能是 I/O 语义问题");
            dtls_log(pst_session, "  SSL shutdown 状态 = %d（0=未收到 close_notify）",
                     SSL_get_shutdown(pst_session->pst_ssl));
            goto fail;
        }

        /* --- 驱动 DTLS 重传定时器 --- */
        ERR_clear_error();
        s32_ret = DTLSv1_handle_timeout(pst_session->pst_ssl);
        if (s32_ret > 0)
        {
            pst_session->st_stats.u64_timeouts++;
            continue;       /* 有超时被处理，立刻重试 */
        }
        if (s32_ret < 0)
        {
            dtls_log(pst_session, "DTLSv1_handle_timeout 报错");
            dtls_log_ssl_error(pst_session, "DTLSv1_handle_timeout");
            goto fail;
        }

        /* --- 等下一个包（带超时，不能无限阻塞）--- */
        s32_ret = wait_readable(s32_fd, DTLS_POLL_MS);
        if (s32_ret < 0)
        {
            dtls_log(pst_session, "poll 出错：%s", strerror(errno));
            goto fail;
        }

        if (time(NULL) >= t_deadline)
        {
            dtls_log(pst_session, "SSL_accept 超时（%us）", u32_timeout);
            pst_session->st_stats.u64_handshake_failed++;
            /* ★★ 同 DTLSv1_listen 超时路径：必须复位，
             *   否则会话被 SSL 对象永久占住。*/
            dtls_session_reset(pst_session);
            return DTLS_ERR_TIMEOUT;
        }
    }

    pst_session->b_handshaked = 1;
    pst_session->st_stats.u64_handshake_ok++;

    /* ---- 打印协商结果（调试关键信息）---- */
    {
        const char *psz_ver  = SSL_get_version(pst_session->pst_ssl);
        const char *psz_ciph = SSL_get_cipher_name(pst_session->pst_ssl);

        dtls_log(pst_session, "★ DTLS 握手成功");
        dtls_log(pst_session, "  版本  : %s", (NULL != psz_ver) ? psz_ver : "?");
        dtls_log(pst_session, "  密码套件: %s",
                 (NULL != psz_ciph) ? psz_ciph : "?");
        dtls_log(pst_session, "  SRTP  : %s",
                 dtls_session_get_negotiated_srtp(pst_session));
    }

    return DTLS_OK;

fail:
    if (NULL != pst_client)
    {
        BIO_ADDR_free(pst_client);
    }
    pst_session->st_stats.u64_handshake_failed++;

    /* ★★ 复位：释放 SSL 对象与对端地址。
     *
     *   为什么失败后【必须】复位（实测踩过的死循环根源）：
     *     不复位的话 pst_ssl 一直挂着，而 dtls_session_handshake()
     *     开头就是 `if (NULL != pst_ssl) return DTLS_ERR_BUSY;`
     *     → 之后每次调用都【立刻返回、一个字节都不读】
     *     → 收包线程反复 peek 同一个包，poll 永远报告可读
     *     → 死循环，日志以 4.5 万行/秒刷屏，媒体线程被饿死（画面卡死）。
     *
     *   ★ 复位后 pst_ssl = NULL，下次调用会重新建 SSL 对象，
     *     于是失败变成"可恢复"—— 丢一次握手不会永久 brick 会话。*/
    dtls_session_reset(pst_session);

    return DTLS_ERR_HANDSHAKE;
}

/* ============================ 密钥导出 ============================ */

int32_t dtls_session_export_srtp_key(dtls_session_t *pst_session,
                                     uint8_t *pu8_out, uint32_t u32_out_len)
{
    const char *psz_label = DTLS_SRTP_EXPORT_LABEL;
    int32_t     s32_ret;

    if ((NULL == pst_session) || (NULL == pu8_out) || (0u == u32_out_len))
    {
        return DTLS_ERR_PARAM;
    }

    if ((0 == pst_session->b_handshaked) || (NULL == pst_session->pst_ssl))
    {
        return DTLS_ERR_HANDSHAKE;
    }

    /* ★ SSL_export_keying_material：从主密钥派生应用层密钥
     *
     * RFC 5764 §4.2 定义的用法：
     *   label   = "EXTRACTOR-dtls_srtp"（不能改！）
     *   context = NULL, context_len = 0, use_context = 0
     *
     * 输出布局（60 字节，AES128_CM_HMAC_SHA1_80）：
     *   [client_write_key 16][server_write_key 16]
     *   [client_write_salt 14][server_write_salt 14]
     *
     * ⚠️ 是【按类型分组】，不是"client 的 key+salt ‖ server 的 key+salt"。
     *    搞错 → 握手成功但媒体全解不开。 */
    ERR_clear_error();
    s32_ret = SSL_export_keying_material(pst_session->pst_ssl, pu8_out,
                                         (size_t)u32_out_len,
                                         psz_label, strlen(psz_label),
                                         NULL, 0, 0);

    if (1 != s32_ret)
    {
        dtls_log_ssl_error(pst_session, "SSL_export_keying_material");
        dtls_log(pst_session,
                 "导出 SRTP 密钥失败（label=%s len=%u）",
                 psz_label, (unsigned)u32_out_len);
        return DTLS_ERR_EXPORT_KEY;
    }

    pst_session->st_stats.u64_key_exported++;

    dtls_log(pst_session, "已导出 SRTP keying material（%u 字节）",
             (unsigned)u32_out_len);
    dtls_log(pst_session, "  ⚠️ 拆分顺序：client_key(16) ‖ server_key(16) ‖ "
                          "client_salt(14) ‖ server_salt(14)");
    dtls_log(pst_session, "     本设备【发送】用 server_*，【接收】用 client_*");

    return DTLS_OK;
}

/* ============================ 协商结果 ============================ */

const char *dtls_session_get_negotiated_srtp(const dtls_session_t *pst_session)
{
    SRTP_PROTECTION_PROFILE *pst_profile;

    if ((NULL == pst_session) || (NULL == pst_session->pst_ssl))
    {
        return "(none)";
    }

    pst_profile = SSL_get_selected_srtp_profile(pst_session->pst_ssl);
    if (NULL == pst_profile)
    {
        return "(none)";
    }

    return (NULL != pst_profile->name) ? pst_profile->name : "(unknown)";
}

/* ============================ 统计与错误码 ============================ */

int32_t dtls_session_get_stats(const dtls_session_t *pst_session,
                               dtls_stats_t *pst_stats)
{
    if ((NULL == pst_session) || (NULL == pst_stats))
    {
        return DTLS_ERR_PARAM;
    }

    *pst_stats = pst_session->st_stats;
    return DTLS_OK;
}

const char *dtls_session_strerror(int32_t s32_ret)
{
    switch (s32_ret)
    {
    case DTLS_OK:
        return "ok";
    case DTLS_ERR_PARAM:
        return "参数错误";
    case DTLS_ERR_SSL_CTX:
        return "创建 SSL_CTX / SSL 失败";
    case DTLS_ERR_CERT:
        return "加载证书或私钥失败";
    case DTLS_ERR_SOCKET:
        return "socket 错误（常见：connect 失败 / 地址族不支持）";
    case DTLS_ERR_HANDSHAKE:
        return "握手失败（看日志里的 [openssl] 行）";
    case DTLS_ERR_TIMEOUT:
        return "握手超时（对端没响应 / 丢包 / cookie 交换没完成）";
    case DTLS_ERR_EXPORT_KEY:
        return "导出 SRTP 密钥失败（握手可能没真完成）";
    case DTLS_ERR_BUSY:
        return "会话已在握手或已握手";
    default:
        return "unknown";
    }
}