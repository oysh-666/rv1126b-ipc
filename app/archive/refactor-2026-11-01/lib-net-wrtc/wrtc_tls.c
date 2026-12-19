/**
 * @file    wrtc_tls.c
 * @brief   TLS 传输层实现（OpenSSL 3，自签证书 + SAN）
 *
 * 设计理由、iOS 注意事项、SAN 为什么必须 —— 见 wrtc_tls.h 的文件头。
 */

#include "lib/net/wrtc/wrtc_tls.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include "lib/log/cam_log.h"

/* ============================ 内部类型 ============================ */

struct wrtc_tls_t
{
    SSL_CTX *pst_ctx;
    char     sz_cert_path[256];
    char     sz_key_path[256];
};

/* ============================ 错误上报 ============================ */

/**
 * @brief   把 OpenSSL 错误队列全部打出来
 *
 * ★★ 为什么必须这样做（踩过的坑）：
 *    OpenSSL 是一个**深栈**库，出错时把原因压进一个**每线程的错误队列**。
 *    只打一句"XXX 失败"等于什么都没说 —— 真正的原因（比如
 *    "unsupported signature algorithm"、"EE certificate key too weak"）
 *    全在队列里。
 *
 *    归档前的 DTLS 模块就吃过这个亏：`X509_sign()` 返回 0 时
 *    打了一句"签名失败"，错误队列是空的（因为根本没出错），
 *    白排查了半天。⇒ 出错必须**把队列倒空打出来**。
 */
static void log_ssl_errors(const char *psz_where)
{
    unsigned long u64_e;
    int32_t       s32_n = 0;

    while (0u != (u64_e = ERR_get_error()))
    {
        char asz_buf[256];

        (void)ERR_error_string_n(u64_e, asz_buf, sizeof(asz_buf));

        /* ★ 前 3 条最有用，后面的多是"连锁反应"噪音 */
        if (s32_n < 3)
        {
            CAM_LOG("[tls] !! %s: %s", psz_where, asz_buf);
        }
        s32_n++;
    }

    if (0 == s32_n)
    {
        CAM_LOG("[tls] !! %s 失败（OpenSSL 错误队列为空 —— "
                "通常是调用方参数不对，不是 OpenSSL 内部问题）", psz_where);
    }
}

/* ============================ 证书生成 ============================ */

/** 生成 EC P-256 私钥
 *  ★ 用 EC 不用 RSA：生成快 100 倍。Cortex-A7 上 RSA-2048 要好几秒。*/
static EVP_PKEY *gen_ec_key(void)
{
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    return EVP_EC_gen("P-256");
#else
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
    return pst_pkey;
#endif
}

/**
 * @brief   往证书里加 subjectAltName（SAN）
 *
 * @param   psz_alt  一个 IP（"192.168.0.158"）或域名（"cam.local"）
 *
 * @return  0 成功; 非 0 失败
 *
 * @note    ★★ IP 的 SAN 值必须是**4 字节二进制**，不能塞字符串：
 *              对 IP 用 GEN_IPADD + ASN1_OCTET_STRING（原始 4 字节）
 *              对域名用 GEN_DNS + ASN1_IA5STRING（字符串）
 *            塞错会生成"语法正确但语义错误"的证书 ——
 *            浏览器只报"证书无效"，不会告诉你哪里错。
 *
 *          ⚠️ 现代浏览器**完全不看 CN**，只认 SAN。
 *            没有 SAN 的证书直接被拒，连"继续访问"都不给。
 */
static int32_t add_san(X509 *pst_x509, const char *psz_alt)
{
    GENERAL_NAMES  *pst_names = NULL;
    GENERAL_NAME   *pst_name  = NULL;
    X509_EXTENSION *pst_ext   = NULL;
    unsigned char   a_uc_ip[4];
    int32_t         s32_ret   = -1;
    int32_t         b_is_ip;

    if ((NULL == pst_x509) || (NULL == psz_alt) || ('\0' == psz_alt[0]))
    {
        return -1;
    }

    b_is_ip = (1 == inet_pton(AF_INET, psz_alt, a_uc_ip)) ? 1 : 0;

    pst_names = sk_GENERAL_NAME_new_null();
    if (NULL == pst_names)
    {
        return -1;
    }

    pst_name = GENERAL_NAME_new();
    if (NULL == pst_name)
    {
        GENERAL_NAMES_free(pst_names);
        return -1;
    }

    if (0 != b_is_ip)
    {
        /* ★ 4 字节二进制，不是字符串 */
        ASN1_OCTET_STRING *pst_os = ASN1_OCTET_STRING_new();

        if (NULL == pst_os)
        {
            GENERAL_NAME_free(pst_name);
            GENERAL_NAMES_free(pst_names);
            return -1;
        }
        if (1 != ASN1_OCTET_STRING_set(pst_os, a_uc_ip, 4))
        {
            ASN1_OCTET_STRING_free(pst_os);
            GENERAL_NAME_free(pst_name);
            GENERAL_NAMES_free(pst_names);
            return -1;
        }
        GENERAL_NAME_set0_value(pst_name, GEN_IPADD, pst_os);

        CAM_LOG("[tls] 证书 SAN：IP:%s（4 字节二进制形式）", psz_alt);
    }
    else
    {
        ASN1_IA5STRING *pst_ia5 = ASN1_IA5STRING_new();

        if (NULL == pst_ia5)
        {
            GENERAL_NAME_free(pst_name);
            GENERAL_NAMES_free(pst_names);
            return -1;
        }
        if (1 != ASN1_STRING_set(pst_ia5, psz_alt, -1))
        {
            ASN1_IA5STRING_free(pst_ia5);
            GENERAL_NAME_free(pst_name);
            GENERAL_NAMES_free(pst_names);
            return -1;
        }
        GENERAL_NAME_set0_value(pst_name, GEN_DNS, pst_ia5);

        CAM_LOG("[tls] 证书 SAN：DNS:%s", psz_alt);
    }

    /* sk_GENERAL_NAME_push 接管 pst_name 的所有权 */
    (void)sk_GENERAL_NAME_push(pst_names, pst_name);

    pst_ext = X509V3_EXT_i2d(NID_subject_alt_name, 0, pst_names);
    if (NULL == pst_ext)
    {
        log_ssl_errors("X509V3_EXT_i2d(subjectAltName)");
        GENERAL_NAMES_free(pst_names);
        return -1;
    }

    if (1 != X509_add_ext(pst_x509, pst_ext, -1))
    {
        log_ssl_errors("X509_add_ext");
    }
    else
    {
        s32_ret = 0;
    }

    X509_EXTENSION_free(pst_ext);
    GENERAL_NAMES_free(pst_names);

    return s32_ret;
}

/**
 * @brief   加 basicConstraints: critical, CA:TRUE
 * @return  0 成功；-1 失败
 *
 * ★★ 为什么必须加（这不是"更规范"，是 **iOS 的硬门槛**）：
 *    iOS 的「设置 → 通用 → 关于本机 → 证书信任设置」列表里
 *    **只出现 CA 证书**。不给 CA:TRUE 的话：
 *      ① 描述文件能装上（"已下载描述文件"里看得到）—— 看起来一切正常
 *      ② 但证书信任设置里**根本没有这一项** ⇒ 无法勾选信任
 *      ③ ⇒ Safari 永远报"此连接非私人连接" ⇒ 麦克风永远拿不到
 *    所以这一条不加，整条 HTTPS 链路在 iPhone 上就是白做的。
 *
 * ★ 语义上也说得通：我们是自签的（issuer == subject），
 *   这张证书本来就同时扮演"根"和"服务器证书"两个角色。
 *
 * ⚠️ 用 `critical` 是刻意的：让不认这条扩展的极端客户端
 *    明确拒掉，而不是产生含糊的中间态（比"看起来能用但偶尔失败"好排查）。
 */
static int32_t add_basic_ca(X509 *pst_x509)
{
    X509_EXTENSION *pst_ext;
    int32_t         s32_ret = -1;

    pst_ext = X509V3_EXT_conf_nid(NULL, NULL, NID_basic_constraints,
                                  "critical,CA:TRUE");
    if (NULL == pst_ext)
    {
        log_ssl_errors("X509V3_EXT_conf_nid(basicConstraints)");
        return -1;
    }

    if (1 == X509_add_ext(pst_x509, pst_ext, -1))
    {
        s32_ret = 0;
    }
    else
    {
        log_ssl_errors("X509_add_ext(basicConstraints)");
    }

    (void)X509_EXTENSION_free(pst_ext);

    return s32_ret;
}

/**
 * @brief   加 keyUsage: critical, digitalSignature, keyCertSign
 * @return  0 成功；-1 失败
 *
 * ★ digitalSignature：TLS 1.3 里服务器用证书私钥**签名**握手消息，
 *   少了它某些客户端会拒（尤其 iOS）。
 * ★ keyCertSign：与上面的 CA:TRUE 配套 —— 声明"这张证书可以签证书"。
 *   ⚠️ 只加 CA:TRUE 而不给 keyCertSign，部分严格的校验器会判定为
 *      "CA 扩展与 keyUsage 不自洽" 而拒绝。
 * ★ 不加 keyEncipherment：那是 RSA 密钥交换用的，
 *   我们走 ECDHE，加了反而是语义噪声。
 */
static int32_t add_key_usage(X509 *pst_x509)
{
    X509_EXTENSION *pst_ext;
    int32_t         s32_ret = -1;

    pst_ext = X509V3_EXT_conf_nid(NULL, NULL, NID_key_usage,
                                  "critical,digitalSignature,keyCertSign");
    if (NULL == pst_ext)
    {
        log_ssl_errors("X509V3_EXT_conf_nid(keyUsage)");
        return -1;
    }

    if (1 == X509_add_ext(pst_x509, pst_ext, -1))
    {
        s32_ret = 0;
    }
    else
    {
        log_ssl_errors("X509_add_ext(keyUsage)");
    }

    (void)X509_EXTENSION_free(pst_ext);

    return s32_ret;
}

/**
 * @brief   生成自签证书 + 私钥，并把**两者都写盘**
 *
 * @param   psz_cert_path  证书输出路径（PEM）
 * @param   psz_key_path   私钥输出路径（PEM）
 * @param   psz_alt        SAN 标识（IP 或域名）
 *
 * @return  0 成功
 *
 * @note    ★★ 为什么必须写盘（不只是留在内存）：
 *            iPhone 需要**下载并安装**这张证书才能信任它。
 *            只生成在内存里的话，用户在手机上无从下手。
 *            所以证书文件本身就是一个交付物。
 */
static int32_t gen_self_signed(const char *psz_cert_path,
                               const char *psz_key_path,
                               const char *psz_alt)
{
    EVP_PKEY  *pst_pkey = NULL;
    X509      *pst_x509 = NULL;
    X509_NAME *pst_name = NULL;
    FILE      *pst_f    = NULL;
    int32_t    s32_ret  = -1;

    /* ★ 用 _q 变体简写；失败时错误队列里有原因 */
    pst_pkey = gen_ec_key();
    if (NULL == pst_pkey)
    {
        log_ssl_errors("gen EC P-256 key");
        return -1;
    }

    pst_x509 = X509_new();
    if (NULL == pst_x509)
    {
        log_ssl_errors("X509_new");
        EVP_PKEY_free(pst_pkey);
        return -1;
    }

    (void)X509_set_version(pst_x509, 2);        /* v3（SAN 需要 v3）*/

    /* ---- 序列号（随机，避免同一批次证书重号）---- */
    {
        uint32_t u32_serial = 0u;

        if (1 != RAND_bytes((unsigned char *)&u32_serial,
                            (int)sizeof(u32_serial)))
        {
            log_ssl_errors("RAND_bytes(serial)");
            goto out;
        }
        (void)ASN1_INTEGER_set(X509_get_serialNumber(pst_x509),
                               (long)(u32_serial & 0x7FFFFFFFu));
    }

    /* ---- 有效期 ----
     * ★ 用"从现在起 +100 年"的相对时间，不写绝对日期：
     *   板子没有 RTC，开机可能是 1970 或 2021。
     *   写死绝对日期会立刻过期或还没生效。
     *   （板子日志里那个 2021-01-01 就是证据。）*/
    {
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
        (void)X509_gmtime_adj(X509_getm_notBefore(pst_x509), 0);
        (void)X509_gmtime_adj(X509_getm_notAfter(pst_x509),
                              (long)60 * 60 * 24 * 365 * 100);
#else
        (void)X509_gmtime_adj(X509_get_notBefore(pst_x509), 0);
        (void)X509_gmtime_adj(X509_get_notAfter(pst_x509),
                              (long)60 * 60 * 24 * 365 * 100);
#endif
    }

    /* ---- 主体 / 签发者（自签，两者相同）---- */
    pst_name = X509_get_subject_name(pst_x509);
    if (NULL == pst_name)
    {
        log_ssl_errors("X509_get_subject_name");
        goto out;
    }
    (void)X509_NAME_add_entry_by_txt(pst_name, "O", MBSTRING_ASC,
                                     (const unsigned char *)WRTC_TLS_ORG,
                                     -1, -1, 0);
    (void)X509_NAME_add_entry_by_txt(pst_name, "CN", MBSTRING_ASC,
                                     (const unsigned char *)WRTC_TLS_CN,
                                     -1, -1, 0);

    if (1 != X509_set_issuer_name(pst_x509, pst_name))
    {
        log_ssl_errors("X509_set_issuer_name");
        goto out;
    }

    if (1 != X509_set_pubkey(pst_x509, pst_pkey))
    {
        log_ssl_errors("X509_set_pubkey");
        goto out;
    }

    /* ---- ★ SAN（浏览器唯一认的东西）---- */
    if (0 != add_san(pst_x509, psz_alt))
    {
        CAM_LOG("[tls] !! 加 SAN 失败 —— 生成的证书会被浏览器拒绝");
        goto out;
    }

    /* ---- ★★ CA:TRUE —— iOS 的硬门槛（详见 add_basic_ca 的说明）---- */
    if (0 != add_basic_ca(pst_x509))
    {
        CAM_LOG("[tls] !! 加 basicConstraints 失败 —— iPhone 上将无法信任此证书");
        goto out;
    }

    /* ---- ★ keyUsage 与 CA:TRUE 配套 ---- */
    if (0 != add_key_usage(pst_x509))
    {
        CAM_LOG("[tls] !! 加 keyUsage 失败");
        goto out;
    }

    /* ---- 自签 ----
     * ⚠️⚠️ 返回值语义陷阱：`X509_sign()` 成功返回【签名的字节数】，
     *      失败才返回 0。**不是"成功返回 1"**。
     *      曾写成 `if (1 != X509_sign(...))` → 实际返回 71 → 被误判失败，
     *      而且错误队列是空的（根本没出错），白排查半天。
     *      所以这里判断的是 `<= 0`。*/
    {
        EVP_MD *pst_md = (EVP_MD *)EVP_sha256();

        if (0 >= X509_sign(pst_x509, pst_pkey, pst_md))
        {
            log_ssl_errors("X509_sign");
            CAM_LOG("[tls]   pkey 类型=%d 位数=%d", EVP_PKEY_id(pst_pkey),
                    EVP_PKEY_bits(pst_pkey));
            goto out;
        }
    }

    /* ---- 写证书（PEM）---- */
    pst_f = fopen(psz_cert_path, "wb");
    if (NULL == pst_f)
    {
        CAM_LOG("[tls] !! 无法写证书 %s: %s", psz_cert_path, strerror(errno));
        goto out;
    }
    if (1 != PEM_write_X509(pst_f, pst_x509))
    {
        log_ssl_errors("PEM_write_X509");
        goto out;
    }
    (void)fclose(pst_f);
    pst_f = NULL;

    /* ---- 写私钥（PEM，仅 owner 可读）----
     * ★ 先改 umask 再 fopen，让文件从一开始就是 0600 ——
     *   不能"先建 0644 再 chmod"，中间有窗口期。*/
    {
        mode_t st_old = umask(0077);

        pst_f = fopen(psz_key_path, "wb");
        (void)umask(st_old);
    }
    if (NULL == pst_f)
    {
        CAM_LOG("[tls] !! 无法写私钥 %s: %s", psz_key_path, strerror(errno));
        goto out;
    }
    if (1 != PEM_write_PrivateKey(pst_f, pst_pkey, NULL, NULL, 0, NULL, NULL))
    {
        log_ssl_errors("PEM_write_PrivateKey");
        goto out;
    }
    (void)fclose(pst_f);
    pst_f = NULL;

    s32_ret = 0;

out:
    if (NULL != pst_f) { (void)fclose(pst_f); }
    if (NULL != pst_x509) { X509_free(pst_x509); }
    if (NULL != pst_pkey) { EVP_PKEY_free(pst_pkey); }

    return s32_ret;
}

/* ============================ 生命周期 ============================ */

wrtc_tls_t *wrtc_tls_create(const char *psz_cert_dir, const char *psz_alt_name)
{
    wrtc_tls_t *pst_tls;
    const char *psz_dir;
    int32_t     b_need_gen = 0;

    psz_dir = (NULL != psz_cert_dir) ? psz_cert_dir
                                     : WRTC_TLS_CERT_DIR_DEFAULT;

    pst_tls = (wrtc_tls_t *)calloc(1u, sizeof(*pst_tls));
    if (NULL == pst_tls)
    {
        return NULL;
    }

    (void)snprintf(pst_tls->sz_cert_path, sizeof(pst_tls->sz_cert_path),
                   "%s/%s", psz_dir, WRTC_TLS_CERT_FILE_NAME);
    (void)snprintf(pst_tls->sz_key_path, sizeof(pst_tls->sz_key_path),
                   "%s/%s", psz_dir, WRTC_TLS_KEY_FILE_NAME);

    /* ---- 证书不存在就先造一张 ---- */
    if ((0 != access(pst_tls->sz_cert_path, R_OK)) ||
        (0 != access(pst_tls->sz_key_path, R_OK)))
    {
        CAM_LOG("[tls] 未找到证书，自动生成一对（EC P-256，SAN=%s）",
                (NULL != psz_alt_name) ? psz_alt_name : "<无>");
        b_need_gen = 1;
    }
    else if (NULL != psz_alt_name)
    {
        /* ---- ★★ SAN 变了没有？（DHCP 换 IP 的日常场景）----
         * 详见 wrtc_tls.h 里 WRTC_TLS_SAN_FILE_NAME 的说明：
         * SAN 对不上时 Safari 直接拒绝，而现象是"昨天还能用，
         * 今天突然不行" —— 不主动检测的话根本联想不到证书。*/
        char  asz_san_path[256];
        char  asz_old[128];
        FILE *pst_f;

        (void)snprintf(asz_san_path, sizeof(asz_san_path), "%s/%s",
                       psz_dir, WRTC_TLS_SAN_FILE_NAME);

        asz_old[0] = '\0';
        pst_f = fopen(asz_san_path, "rb");
        if (NULL != pst_f)
        {
            char *psz_nl;

            if (NULL == fgets(asz_old, (int)sizeof(asz_old), pst_f))
            {
                asz_old[0] = '\0';
            }
            (void)fclose(pst_f);

            psz_nl = strchr(asz_old, '\n');
            if (NULL != psz_nl)
            {
                *psz_nl = '\0';
            }
        }

        if (0 != strcmp(asz_old, psz_alt_name))
        {
            CAM_LOG("[tls] !! 证书 SAN 已变（%s → %s）—— 重新签发"
                    "（不重签的话手机浏览器会直接拒绝）",
                    ('\0' != asz_old[0]) ? asz_old : "<无记录>",
                    psz_alt_name);

            (void)unlink(pst_tls->sz_cert_path);
            (void)unlink(pst_tls->sz_key_path);
            b_need_gen = 1;
        }
    }
    else
    {
        /* 没给 SAN ⇒ 无从比对（这种用法本来就无法被浏览器接受）*/
    }

    if (0 != b_need_gen)
    {
        /* ★ 确保目录存在（板子上 /userdata 可写）*/
        if (0 != access(psz_dir, W_OK))
        {
            CAM_LOG("[tls] !! 证书目录不可写: %s —— HTTPS 不可用", psz_dir);
            free(pst_tls);
            return NULL;
        }

        if (0 != gen_self_signed(pst_tls->sz_cert_path, pst_tls->sz_key_path,
                                 psz_alt_name))
        {
            CAM_LOG("[tls] !! 自动生成证书失败");
            free(pst_tls);
            return NULL;
        }

        CAM_LOG("[tls] ★ 已生成并写盘：%s / %s",
                pst_tls->sz_cert_path, pst_tls->sz_key_path);

        /* ★ 记住本次 SAN，供下次启动比对（见上面对 SAN 变更的检测）*/
        if (NULL != psz_alt_name)
        {
            char  asz_san_path[256];
            FILE *pst_f;

            (void)snprintf(asz_san_path, sizeof(asz_san_path), "%s/%s",
                           psz_dir, WRTC_TLS_SAN_FILE_NAME);

            pst_f = fopen(asz_san_path, "wb");
            if (NULL != pst_f)
            {
                (void)fprintf(pst_f, "%s\n", psz_alt_name);
                (void)fclose(pst_f);
            }
            else
            {
                CAM_LOG("[tls] ⚠️ 无法把 SAN 记录到 %s（下次启动会重签）",
                        asz_san_path);
            }
        }
    }
    else
    {
        CAM_LOG("[tls] 复用已有证书：%s", pst_tls->sz_cert_path);
    }

    /* ---- 建 SSL_CTX ---- */
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    pst_tls->pst_ctx = SSL_CTX_new(TLS_server_method());
#else
    pst_tls->pst_ctx = SSL_CTX_new(TLSv1_2_server_method());
#endif
    if (NULL == pst_tls->pst_ctx)
    {
        log_ssl_errors("SSL_CTX_new");
        free(pst_tls);
        return NULL;
    }

    /* ★ 最低 TLS 1.2：1.0/1.1 已被浏览器普遍拒绝，
     *   留着只会浪费时间在握手失败上。*/
    (void)SSL_CTX_set_min_proto_version(pst_tls->pst_ctx, TLS1_2_VERSION);

    if (1 != SSL_CTX_use_certificate_file(pst_tls->pst_ctx,
                                          pst_tls->sz_cert_path,
                                          SSL_FILETYPE_PEM))
    {
        log_ssl_errors("SSL_CTX_use_certificate_file");
        SSL_CTX_free(pst_tls->pst_ctx);
        free(pst_tls);
        return NULL;
    }

    if (1 != SSL_CTX_use_PrivateKey_file(pst_tls->pst_ctx,
                                         pst_tls->sz_key_path,
                                         SSL_FILETYPE_PEM))
    {
        log_ssl_errors("SSL_CTX_use_PrivateKey_file");
        SSL_CTX_free(pst_tls->pst_ctx);
        free(pst_tls);
        return NULL;
    }

    /* ★ 校验证书与私钥是否配对 —— 不校验的话，
     *   要等到客户端握手时才会发现，而且错误信息很含糊。*/
    if (1 != SSL_CTX_check_private_key(pst_tls->pst_ctx))
    {
        log_ssl_errors("SSL_CTX_check_private_key（证书与私钥不匹配？）");
        SSL_CTX_free(pst_tls->pst_ctx);
        free(pst_tls);
        return NULL;
    }

    CAM_LOG("[tls] ★ TLS 就绪（%s，最低 TLS1.2，EC P-256）",
            OPENSSL_VERSION_TEXT);

    return pst_tls;
}

void wrtc_tls_destroy(wrtc_tls_t *pst_tls)
{
    if (NULL == pst_tls)
    {
        return;
    }

    if (NULL != pst_tls->pst_ctx)
    {
        SSL_CTX_free(pst_tls->pst_ctx);
        pst_tls->pst_ctx = NULL;
    }
    free(pst_tls);

    return;
}

const char *wrtc_tls_get_cert_path(const wrtc_tls_t *pst_tls)
{
    return (NULL != pst_tls) ? pst_tls->sz_cert_path : NULL;
}

/* ============================ 连接级接口 ============================ */

wrtc_tls_conn_t wrtc_tls_accept(wrtc_tls_t *pst_tls, int32_t s32_fd)
{
    SSL *pst_ssl;
    int  s32_ret;

    if ((NULL == pst_tls) || (NULL == pst_tls->pst_ctx) || (s32_fd < 0))
    {
        return NULL;
    }

    pst_ssl = SSL_new(pst_tls->pst_ctx);
    if (NULL == pst_ssl)
    {
        log_ssl_errors("SSL_new");
        return NULL;
    }

    if (1 != SSL_set_fd(pst_ssl, s32_fd))
    {
        log_ssl_errors("SSL_set_fd");
        SSL_free(pst_ssl);
        return NULL;
    }

    /* ★ 服务端模式：SSL_set_accept_state（SSL_accept 会隐式设置，
     *   但显式写出来意图更清楚）*/
    SSL_set_accept_state(pst_ssl);

    s32_ret = SSL_accept(pst_ssl);
    if (1 != s32_ret)
    {
        int s32_err = SSL_get_error(pst_ssl, s32_ret);

        /* ⚠️ SO_RCVTIMEO 到点会让 SSL_accept 返回 WANT_READ。
         *    这里统一当失败 —— 正常浏览器握手远快于 10 秒。
         *    ★ 不区分 WANT_READ/WANT_WRITE 并重试，是因为那样需要
         *      自己管超时与 select，对一个"可选加固"功能不值得。*/
        if ((SSL_ERROR_WANT_READ == s32_err) ||
            (SSL_ERROR_WANT_WRITE == s32_err))
        {
            CAM_LOG("[tls] 握手超时或被中断（可能只是扫描器/探活）");
        }
        else
        {
            CAM_LOG("[tls] 握手失败：SSL_get_error=%d", s32_err);
            log_ssl_errors("SSL_accept");
        }

        SSL_free(pst_ssl);
        return NULL;
    }

    return (wrtc_tls_conn_t)pst_ssl;
}

int32_t wrtc_tls_read(wrtc_tls_conn_t p_conn, uint8_t *pu8_buf, uint32_t u32_cap)
{
    SSL    *pst_ssl = (SSL *)p_conn;
    int32_t s32_ret;
    int     s32_err;

    if (NULL == pst_ssl)
    {
        return -1;
    }

    /* ⚠️ SSL_read 的长度参数是 int —— 超过 INT_MAX 会被截断成负数。
     *    本场景最大 128KB，安全，但显式 clamp 一下更稳。*/
    s32_ret = SSL_read(pst_ssl, pu8_buf,
                       (int)((u32_cap > 0x7FFFFFFFu) ? 0x7FFFFFFF : u32_cap));
    if (s32_ret > 0)
    {
        return s32_ret;
    }

    s32_err = SSL_get_error(pst_ssl, s32_ret);

    /* ★ 对端干净关闭 → 返回 0（与 recv 语义一致，调用方按"读完"处理）*/
    if ((SSL_ERROR_ZERO_RETURN == s32_err) || (SSL_ERROR_SYSCALL == s32_err))
    {
        return 0;
    }

    /* ⚠️ WANT_READ 在设了 SO_RCVTIMEO 且对端不发数据时会持续出现 —— 
     *    必须当作"出错"返回，否则调用方会无限循环等下去。*/
    return -1;
}

int32_t wrtc_tls_write(wrtc_tls_conn_t p_conn, const uint8_t *pu8_buf,
                       uint32_t u32_len)
{
    SSL    *pst_ssl = (SSL *)p_conn;
    int32_t s32_ret;

    if (NULL == pst_ssl)
    {
        return -1;
    }

    s32_ret = SSL_write(pst_ssl, pu8_buf,
                        (int)((u32_len > 0x7FFFFFFFu) ? 0x7FFFFFFF : u32_len));

    return (s32_ret > 0) ? s32_ret : -1;
}

void wrtc_tls_close(wrtc_tls_conn_t p_conn)
{
    SSL *pst_ssl = (SSL *)p_conn;

    if (NULL == pst_ssl)
    {
        return;
    }

    /* ★ 单次 shutdown，不等对端回应 —— 我们每次响应都是
     *   `Connection: close`，等 echo 回来只会白占线程。
     * ⚠️ 不用 SSL_shutdown 的返回值判断成败：对端已经走了会返回 0 或 -1，
     *   那都是正常情况。*/
    (void)SSL_shutdown(pst_ssl);
    SSL_free(pst_ssl);

    return;
}
