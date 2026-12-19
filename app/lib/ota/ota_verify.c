/**
 * @file    ota_verify.c
 * @brief   OTA 包签名验签实现（RSA-2048 PKCS#1 v1.5 + SHA256）
 * @author  oysh
 * @date    2026-09-23
 *
 * 内存策略见 ota_verify.h 的"流式验签"说明 ——
 * 全程只用 256KB 缓冲，与包大小（约 400MB）无关。
 */

#include "lib/ota/ota_verify.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <openssl/rsa.h>       /* EVP_PKEY_CTX_set_rsa_padding / RSA_PKCS1_PADDING */
#include <openssl/x509.h>      /* d2i_PUBKEY —— 它声明在 x509.h 而非 evp.h */

#include "lib/log/cam_log.h"
#include "lib/ota/keys/ota_public_key.h"
#include "lib/ota/ota_pkg.h"

/** 验签时的读缓冲：256KB 是"少 syscall"与"省内存"的折中 */
#define OTA_VERIFY_BUF_SIZE     (256u * 1024u)

/*==================================================================
 * 内部工具
 *==================================================================*/

/**
 * @brief   读包的尾部区域（签名区）
 * @param   str_pkg_path  包路径
 * @param   u64_file_size 包总长
 * @param   pu8_sig       出参：256 字节签名
 * @return  0 成功；负值为错误码
 */
static int32_t read_signature(const char *str_pkg_path, uint64_t u64_file_size,
                              uint8_t au8_sig[OTA_SIG_SIZE])
{
    uint8_t  au8_sig_size_le[4];
    uint32_t u32_sig_size;
    FILE    *pst_file;

    pst_file = fopen(str_pkg_path, "rb");
    if (NULL == pst_file)
    {
        CAM_LOG("ota_verify: open %s failed", str_pkg_path);
        return OTA_VERIFY_ERR_IO;
    }

    /* 布局：[body][sig_size u32][signature 256B]
     * sig_size 位置 = file_size - 4 - 256 */
    if (0 != fseeko(pst_file,
                    (off_t)(u64_file_size - OTA_SIG_BLOCK_SIZE), SEEK_SET))
    {
        (void)fclose(pst_file);
        return OTA_VERIFY_ERR_IO;
    }

    if (4u != fread(au8_sig_size_le, 1u, 4u, pst_file))
    {
        (void)fclose(pst_file);
        return OTA_VERIFY_ERR_IO;
    }

    if (OTA_SIG_SIZE != fread(au8_sig, 1u, OTA_SIG_SIZE, pst_file))
    {
        (void)fclose(pst_file);
        return OTA_VERIFY_ERR_IO;
    }

    (void)fclose(pst_file);

    /* 小端读 sig_size（打包脚本用 struct.pack("<I")）*/
    u32_sig_size = (uint32_t)au8_sig_size_le[0]
                 | ((uint32_t)au8_sig_size_le[1] << 8)
                 | ((uint32_t)au8_sig_size_le[2] << 16)
                 | ((uint32_t)au8_sig_size_le[3] << 24);

    /* ★★ 必须校验 sig_size 恰好等于 256。
     *
     *   为什么不能只判 `>= 256` 或干脆不判：
     *   若包是"未签名"的（打包时私钥不存在，脚本写 sig_size=0），
     *   这里若接受，后面会把后面 256 字节垃圾当签名去验 → 失败。
     *   虽然结果也是失败，但日志会说"签名不匹配（可能被篡改）"，
     *   把"无签名包"误报成"安全事件" —— 排查方向完全错。
     *   明确区分开，现场才能一眼看出是"没签名"还是"被改了"。*/
    if (OTA_SIG_SIZE != u32_sig_size)
    {
        CAM_LOG("ota_verify: trailing sig_size = %u (expect %u) -- %s",
                u32_sig_size, OTA_SIG_SIZE,
                (0u == u32_sig_size) ? "package is UNSIGNED, not tampered"
                                     : "bad package format");
        return OTA_VERIFY_ERR_FORMAT;
    }

    return OTA_VERIFY_OK;
}

/**
 * @brief   校验包头的 hw_type 是否匹配本设备
 * @return  OTA_VERIFY_OK / OTA_VERIFY_ERR_HW / OTA_VERIFY_ERR_FORMAT
 */
static int32_t check_hw_type(const char *str_pkg_path, const char *str_expect)
{
    ota_pkg_header_t st_hdr;
    char             ac_hw[17];

    if (0 != ota_pkg_parse(str_pkg_path, &st_hdr))
    {
        CAM_LOG("ota_verify: header parse failed, cannot check hw type");
        return OTA_VERIFY_ERR_FORMAT;
    }

    /* 定长 16 字节字段，可能不带 '\0' */
    (void)memcpy(ac_hw, st_hdr.ac_hw_type, 16u);
    ac_hw[16] = '\0';

    /* ★ 精确比较而不是省略尾随差异 ——
     *   用固定长度比较（按期望串长度）会漏掉"固件 hw 是 RV1126BX"
     *   这种"期望串是它的前缀"的情况，从而把别的型号放进来了。*/
    if (0 != strcmp(ac_hw, str_expect))
    {
        CAM_LOG("ota_verify: hw type mismatch (package=%s device=%s) -- refuse to flash firmware for another"
                "model",
                ac_hw, str_expect);
        return OTA_VERIFY_ERR_HW;
    }

    return OTA_VERIFY_OK;
}

/*==================================================================
 * 内部工具（续）：验签的四个步骤
 *
 * ★ 为什么把一个大函数拆成四步：
 *   原实现是一个 203 行、嵌套 5 层的函数，`EVP_PKEY_free` /
 *   `EVP_MD_CTX_free` 手工写了 13 遍 —— 每加一条错误分支就多一次
 *   "漏释放 / 重复释放"的机会。而这类 bug 只在出错路径才触发，
 *   正常包里根本走不到，靠手测几乎发现不了。
 *   拆分后每步只做一件事、自己不留资源，编排函数用一次收尾，
 *   与 docs/编码规范.md 的"集中式错误处理"一致。
 *==================================================================*/

/**
 * @brief   取包文件字节数
 * @param   str_pkg_path  包路径
 * @param   pu64_size     出参：字节数
 * @return  OTA_VERIFY_OK / OTA_VERIFY_ERR_IO
 */
static int32_t pkg_file_size(const char *str_pkg_path, uint64_t *pu64_size)
{
    FILE  *pst_file;
    off_t  s64_size;

    pst_file = fopen(str_pkg_path, "rb");
    if (NULL == pst_file)
    {
        CAM_LOG("ota_verify: open %s failed", str_pkg_path);
        return OTA_VERIFY_ERR_IO;
    }

    if (0 != fseeko(pst_file, 0, SEEK_END))
    {
        CAM_LOG("ota_verify: seek to the end of %s failed", str_pkg_path);
        (void)fclose(pst_file);
        return OTA_VERIFY_ERR_IO;
    }

    s64_size = ftello(pst_file);
    (void)fclose(pst_file);

    if (s64_size < 0)
    {
        CAM_LOG("ota_verify: cannot tell the size of %s", str_pkg_path);
        return OTA_VERIFY_ERR_IO;
    }

    *pu64_size = (uint64_t)s64_size;
    return OTA_VERIFY_OK;
}

/**
 * @brief   解析 DER 公钥，并确认它是 RSA
 * @return  EVP_PKEY（调用方负责 free）；NULL 表示失败
 *
 * @note    ★ 失败信息要指向"固件构建问题"：内置公钥是编译期嵌进固件的
 *          字节数组，若生成脚本出错（嵌了私钥或 PEM 文本），症状是
 *          "所有 OTA 都验签失败"，现场极易误判为服务端问题。
 *
 * @note    ★ 顺带确认是 RSA —— 这条检查原先只在 ota_verify_selftest()
 *          里做。嵌错类型的公钥同样表现为"验签总失败"，在这里分开报
 *          比落到后面的 MISMATCH（提示"可能被篡改"）清楚得多。
 */
static EVP_PKEY *load_public_key(const uint8_t *pu8_der, size_t st_der_len)
{
    const unsigned char *pu8_cursor = pu8_der;
    EVP_PKEY            *pst_key;
    int32_t              s32_type;

    pst_key = d2i_PUBKEY(NULL, &pu8_cursor, (long)st_der_len);
    if (NULL == pst_key)
    {
        CAM_LOG("ota_verify: embedded public key parse failed (DER %zu bytes) -- this is a FIRMWARE BUILD issue, not a"
                "package issue",
                st_der_len);
        return NULL;
    }

    s32_type = EVP_PKEY_base_id(pst_key);
    if (EVP_PKEY_RSA != s32_type)
    {
        CAM_LOG("ota_verify: embedded key type is %d, expect RSA(%d) -- firmware"
                " build issue, not a package issue",
                s32_type, EVP_PKEY_RSA);
        EVP_PKEY_free(pst_key);
        return NULL;
    }

    return pst_key;
}

/**
 * @brief   把 body（包头 + 全部数据）流式喂给验签 ctx
 * @param   pst_ctx        已 init 的 digest ctx
 * @param   str_pkg_path   包路径（按 body 长度读，不读尾部签名区）
 * @param   u64_body_len   body 字节数
 * @return  OTA_VERIFY_OK / OTA_VERIFY_ERR_IO
 *
 * @note    ★★ 必须流式：包约 400MB，而设备只有 1GB RAM 且同时在跑
 *          采集/编码/录像。整包读进内存会失败或 OOM。
 */
static int32_t hash_body_update(EVP_MD_CTX *pst_ctx,
                                const char *str_pkg_path,
                                uint64_t u64_body_len)
{
    uint8_t *pu8_buf;
    FILE    *pst_in;
    uint64_t u64_left;
    int32_t  s32_ret = OTA_VERIFY_ERR_IO;

    pu8_buf = (uint8_t *)malloc(OTA_VERIFY_BUF_SIZE);
    if (NULL == pu8_buf)
    {
        CAM_LOG("ota_verify: cannot allocate the %u-byte verify buffer",
                (unsigned)OTA_VERIFY_BUF_SIZE);
        return OTA_VERIFY_ERR_IO;
    }

    pst_in = fopen(str_pkg_path, "rb");
    if (NULL == pst_in)
    {
        CAM_LOG("ota_verify: reopen %s for hashing failed", str_pkg_path);
        free(pu8_buf);
        return OTA_VERIFY_ERR_IO;
    }

    u64_left = u64_body_len;
    while (u64_left > 0u)
    {
        size_t st_want = (u64_left < (uint64_t)OTA_VERIFY_BUF_SIZE)
                       ? (size_t)u64_left
                       : (size_t)OTA_VERIFY_BUF_SIZE;
        size_t st_got = fread(pu8_buf, 1u, st_want, pst_in);

        if (0u == st_got)
        {
            CAM_LOG("ota_verify: body read stopped early (%llu bytes left) --"
                    " the file shrank while verifying?",
                    (unsigned long long)u64_left);
            break;
        }

        if (1 != EVP_DigestVerifyUpdate(pst_ctx, pu8_buf, st_got))
        {
            CAM_LOG("ota_verify: digest update failed (%llu bytes left)",
                    (unsigned long long)u64_left);
            break;
        }

        u64_left -= st_got;
    }

    (void)fclose(pst_in);
    free(pu8_buf);

    if (0u != u64_left)
    {
        return OTA_VERIFY_ERR_IO;
    }

    s32_ret = OTA_VERIFY_OK;
    return s32_ret;
}

/**
 * @brief   完成 RSA 验签：init → padding → 流式 hash → final
 * @return  OTA_VERIFY_OK / OTA_VERIFY_ERR_KEY / OTA_VERIFY_ERR_MISMATCH /
 *          OTA_VERIFY_ERR_IO
 *
 * @note    ★ 本函数自己不持有 pst_key（由调用方管理），
 *          ctx 在每条出口都已释放。
 */
static int32_t rsa_verify_body(const char *str_pkg_path, uint64_t u64_body_len,
                               const uint8_t au8_sig[OTA_SIG_SIZE],
                               EVP_PKEY *pst_key)
{
    EVP_MD_CTX   *pst_ctx;
    EVP_PKEY_CTX *pst_pctx = NULL;
    int32_t       s32_ret;
    int32_t       s32_ok;

    /* ★★ 用 EVP_DigestVerify*（接受【原文】）而不是"自己算摘要 +
     *   EVP_PKEY_verify"：后者存在"该传摘要还是原文"的歧义，
     *   传错时表现为"验签总是失败"，且不易区分于"公钥不对"。
     *   前者语义无歧义，也不会多读一遍文件。*/
    pst_ctx = EVP_MD_CTX_new();
    if (NULL == pst_ctx)
    {
        CAM_LOG("ota_verify: EVP_MD_CTX_new failed (out of memory?)");
        return OTA_VERIFY_ERR_IO;
    }

    if (1 != EVP_DigestVerifyInit(pst_ctx, &pst_pctx, EVP_sha256(), NULL,
                                  pst_key))
    {
        CAM_LOG("ota_verify: EVP_DigestVerifyInit failed");
        EVP_MD_CTX_free(pst_ctx);
        return OTA_VERIFY_ERR_KEY;
    }

    /* ★ PKCS#1 v1.5 填充：必须显式设置。
     *   OpenSSL 3.x 对 RSA 的默认填充在某些路径下是 PSS，
     *   与打包侧 `padding.PKCS1v15()` 不一致 → 验签必失败。
     *   显式写出来，避免"默认值随版本变化"这种隐蔽故障。*/
    if ((NULL != pst_pctx) &&
        (EVP_PKEY_CTX_set_rsa_padding(pst_pctx, RSA_PKCS1_PADDING) <= 0))
    {
        CAM_LOG("ota_verify: set PKCS#1 v1.5 padding failed");
        EVP_MD_CTX_free(pst_ctx);
        return OTA_VERIFY_ERR_KEY;
    }

    s32_ret = hash_body_update(pst_ctx, str_pkg_path, u64_body_len);
    if (OTA_VERIFY_OK != s32_ret)
    {
        EVP_MD_CTX_free(pst_ctx);
        return s32_ret;
    }

    s32_ok = EVP_DigestVerifyFinal(pst_ctx, au8_sig, (size_t)OTA_SIG_SIZE);

    EVP_MD_CTX_free(pst_ctx);

    if (1 == s32_ok)
    {
        CAM_LOG("ota_verify: signature verify OK (body %llu bytes, fingerprint"
                "%s)",
                (unsigned long long)u64_body_len, OTA_PUBLIC_KEY_FINGERPRINT);
        return OTA_VERIFY_OK;
    }

    /* 提示里把公钥指纹打出来，便于与打包机比对*/
    CAM_LOG_NOTICE("ota_verify: * signature verify FAILED (ret=%d) -- the package is tampered, or the embedded public key"
            " does not match the signing private key (current fingerprint"
            "%s)",
            s32_ok, OTA_PUBLIC_KEY_FINGERPRINT);
    return OTA_VERIFY_ERR_MISMATCH;
}

/*==================================================================
 * 对外接口
 *==================================================================*/

int32_t ota_verify_pkg_ex(const char *str_pkg_path,
                          const uint8_t *pu8_der, size_t st_der_len,
                          const char *str_hw_type)
{
    uint64_t  u64_file_size = 0u;
    uint64_t  u64_body_len;
    uint8_t   au8_sig[OTA_SIG_SIZE];
    EVP_PKEY *pst_key = NULL;
    int32_t   s32_ret;

    if ((NULL == str_pkg_path) || (NULL == pu8_der) || (0u == st_der_len))
    {
        CAM_LOG("ota_verify: verify with bad param (path/key missing)");
        return OTA_VERIFY_ERR_IO;
    }

    /* ---- 取文件长度 ---- */
    s32_ret = pkg_file_size(str_pkg_path, &u64_file_size);
    if (OTA_VERIFY_OK != s32_ret)
    {
        return s32_ret;
    }

    /* ---- 长度下限检查 ----
     * ★ 必须检查，且要在算 u64_body_len 之前 ——
     *   若文件比"包头 + 签名区"还短，下面做减法会**下溢**成巨大值，
     *   然后 hash_body 会去读远超文件长度的数据。
     *   （uint64 下溢不会崩，但会让"包太小"变成"读失败"，掩盖真因。）*/
    if (u64_file_size < (OTA_PKG_HDR_SIZE + OTA_SIG_BLOCK_SIZE))
    {
        CAM_LOG("ota_verify: package too small (%llu bytes < minimum %u) -- incomplete"
                "download?",
                (unsigned long long)u64_file_size,
                OTA_PKG_HDR_SIZE + OTA_SIG_BLOCK_SIZE);
        return OTA_VERIFY_ERR_FORMAT;
    }

    u64_body_len = u64_file_size - OTA_SIG_BLOCK_SIZE;

    /* ---- ① 硬件型号（省事的顺序：先做便宜的检查）---- */
    if (NULL != str_hw_type)
    {
        s32_ret = check_hw_type(str_pkg_path, str_hw_type);
        if (OTA_VERIFY_OK != s32_ret)
        {
            return s32_ret;
        }
    }

    /* ---- ② 读签名 ---- */
    s32_ret = read_signature(str_pkg_path, u64_file_size, au8_sig);
    if (OTA_VERIFY_OK != s32_ret)
    {
        return s32_ret;
    }

    /* ---- ③ 解析公钥（并确认是 RSA；不是 RSA 会在这里分走清晰的原因）---- */
    pst_key = load_public_key(pu8_der, st_der_len);
    if (NULL == pst_key)
    {
        return OTA_VERIFY_ERR_KEY;
    }

    /* ---- ④ 验签（init / padding / 流式 hash / final 都在里面）---- */
    s32_ret = rsa_verify_body(str_pkg_path, u64_body_len, au8_sig, pst_key);

    /* ★ 唯一需要调用方释放的资源。EVP_PKEY_free(NULL) 是安全的，
     *   所以这里不需要为各条错误分支分别收尾。*/
    EVP_PKEY_free(pst_key);

    return s32_ret;
}

int32_t ota_verify_pkg(const char *str_pkg_path)
{
    return ota_verify_pkg_ex(str_pkg_path,
                             gau8_ota_public_key_der,
                             (size_t)gu32_ota_public_key_der_len,
                             OTA_HW_TYPE);
}

int32_t ota_verify_selftest(void)
{
    EVP_PKEY            *pst_key = NULL;
    const unsigned char *pu8_cursor = gau8_ota_public_key_der;

    pst_key = d2i_PUBKEY(NULL, &pu8_cursor,
                         (long)gu32_ota_public_key_der_len);
    if (NULL == pst_key)
    {
        CAM_LOG_NOTICE("ota_verify: * embedded public key cannot be parsed (%u bytes) -- firmware build issue, every OTA will"
                "fail. Check that ota_public_key.h was generated by"
                "gen_ota_keys.sh",
                gu32_ota_public_key_der_len);
        return OTA_VERIFY_ERR_KEY;
    }

    /* 顺带确认这是 RSA 密钥（而不是误嵌了别的类型的公钥）*/
    {
        int32_t s32_type = EVP_PKEY_base_id(pst_key);

        if (EVP_PKEY_RSA != s32_type)
        {
            CAM_LOG_NOTICE("ota_verify: * embedded key type is %d, expect RSA(%d)",
                    s32_type, EVP_PKEY_RSA);
            EVP_PKEY_free(pst_key);
            return OTA_VERIFY_ERR_KEY;
        }
    }

    EVP_PKEY_free(pst_key);

    return OTA_VERIFY_OK;
}

int32_t ota_verify_sha256_hex(const uint8_t *pu8_data, size_t st_len,
                              char str_hex[65])
{
    uint8_t      au8_digest[SHA256_DIGEST_LENGTH];
    unsigned int u32_len = 0u;
    uint32_t     u32_i;

    if ((NULL == pu8_data) || (NULL == str_hex))
    {
        return -1;
    }

    if (1 != EVP_Digest(pu8_data, st_len, au8_digest, &u32_len,
                        EVP_sha256(), NULL))
    {
        return -1;
    }
    if (SHA256_DIGEST_LENGTH != (int32_t)u32_len)
    {
        return -1;
    }

    for (u32_i = 0u; u32_i < SHA256_DIGEST_LENGTH; u32_i++)
    {
        static const char ac_hex[] = "0123456789abcdef";

        str_hex[u32_i * 2u]      = ac_hex[au8_digest[u32_i] >> 4u];
        str_hex[u32_i * 2u + 1u] = ac_hex[au8_digest[u32_i] & 0x0Fu];
    }
    str_hex[64] = '\0';

    return 0;
}
