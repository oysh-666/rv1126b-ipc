/**
 * @file    ota_crypto.c
 * @brief   OTA 包加解密原语实现
 * @author  oysh
 * @date    2026-12-19
 *
 * 时间与内存复杂度：
 *   - RSA-OAEP 每包只做一次（解 DEK），密钥长度决定耗时；
 *   - AES-GCM 每次处理一个分块，内存占用由调用方的块大小决定；
 *   - 不缓存私钥，避免进程长期持有解密密钥。
 */

#include "lib/ota/ota_crypto.h"

#include <stdio.h>
#include <errno.h>
#include <limits.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

#include "lib/log/cam_log.h"

/**
 * @brief   记录最近一次 OpenSSL 错误（没有排队错误时只记录阶段名）
 * @param   str_what  失败的操作描述（不可为 NULL）
 */
static void crypto_log_openssl_error(const char *str_what)
{
    char        ac_buf[256];
    uint64_t    u64_err;

    u64_err = (uint64_t)ERR_get_error();
    if (0u == u64_err)
    {
        CAM_LOG("ota_crypto: %s failed", str_what);
        return;
    }

    ERR_error_string_n((unsigned long)u64_err, ac_buf, sizeof(ac_buf));
    CAM_LOG("ota_crypto: %s failed: %s (err=0x%llx)", str_what, ac_buf,
            (unsigned long long)u64_err);

    return;
}

int32_t ota_crypto_unwrap_dek(const char *str_priv_key_path,
                              const uint8_t *pu8_wrapped,
                              uint32_t u32_wrapped_len,
                              uint8_t au8_dek[OTA_CRYPTO_DEK_LEN])
{
    FILE        *pst_file = NULL;
    EVP_PKEY    *pst_key = NULL;
    EVP_PKEY_CTX *pst_ctx = NULL;
    uint8_t      au8_dec[OTA_CRYPTO_WRAPPED_KEY_MAX] = { 0u };
    size_t       st_out_len = sizeof(au8_dec);
    int32_t      s32_type;
    int32_t      s32_ret = -1;

    if ((NULL == str_priv_key_path) || (NULL == pu8_wrapped) ||
        (NULL == au8_dek) || (0u == u32_wrapped_len) ||
        (OTA_CRYPTO_WRAPPED_KEY_MAX < u32_wrapped_len))
    {
        CAM_LOG("ota_crypto: invalid unwrap params (key=%p wrapped=%p len=%u)",
                (const void *)str_priv_key_path, (const void *)pu8_wrapped,
                u32_wrapped_len);
        return -1;
    }

    pst_file = fopen(str_priv_key_path, "rb");
    if (NULL == pst_file)
    {
        CAM_LOG("ota_crypto: open device key %s failed (errno=%d)",
                str_priv_key_path, errno);
        goto cleanup;
    }

    pst_key = PEM_read_PrivateKey(pst_file, NULL, NULL, NULL);
    if (NULL == pst_key)
    {
        crypto_log_openssl_error("PEM_read_PrivateKey");
        goto cleanup;
    }

    s32_type = EVP_PKEY_base_id(pst_key);
    if (EVP_PKEY_RSA != s32_type)
    {
        CAM_LOG("ota_crypto: device key is not RSA (type=%d)", s32_type);
        goto cleanup;
    }

    pst_ctx = EVP_PKEY_CTX_new(pst_key, NULL);
    if (NULL == pst_ctx)
    {
        crypto_log_openssl_error("EVP_PKEY_CTX_new");
        goto cleanup;
    }

    if (EVP_PKEY_decrypt_init(pst_ctx) <= 0)
    {
        crypto_log_openssl_error("EVP_PKEY_decrypt_init");
        goto cleanup;
    }

    if (EVP_PKEY_CTX_set_rsa_padding(pst_ctx, RSA_PKCS1_OAEP_PADDING) <= 0)
    {
        crypto_log_openssl_error("set RSA-OAEP padding");
        goto cleanup;
    }

    if (EVP_PKEY_CTX_set_rsa_oaep_md(pst_ctx, EVP_sha256()) <= 0)
    {
        crypto_log_openssl_error("set RSA-OAEP digest");
        goto cleanup;
    }

    if (EVP_PKEY_CTX_set_rsa_mgf1_md(pst_ctx, EVP_sha256()) <= 0)
    {
        crypto_log_openssl_error("set RSA-OAEP MGF1 digest");
        goto cleanup;
    }

    if (EVP_PKEY_decrypt(pst_ctx, au8_dec, &st_out_len, pu8_wrapped,
                         (size_t)u32_wrapped_len) <= 0)
    {
        crypto_log_openssl_error("EVP_PKEY_decrypt");
        goto cleanup;
    }

    if (OTA_CRYPTO_DEK_LEN != st_out_len)
    {
        CAM_LOG("ota_crypto: wrapped DEK unwrapped to %zu bytes, expect %u",
                st_out_len, OTA_CRYPTO_DEK_LEN);
        goto cleanup;
    }

    (void)memcpy(au8_dek, au8_dec, OTA_CRYPTO_DEK_LEN);
    s32_ret = 0;

cleanup:
    if (NULL != pst_ctx)
    {
        EVP_PKEY_CTX_free(pst_ctx);
    }
    if (NULL != pst_key)
    {
        EVP_PKEY_free(pst_key);
    }
    if (NULL != pst_file)
    {
        (void)fclose(pst_file);
    }
    if (0 != s32_ret)
    {
        ota_crypto_zeroize(au8_dek, OTA_CRYPTO_DEK_LEN);
    }
    ota_crypto_zeroize(au8_dec, sizeof(au8_dec));

    return s32_ret;
}

int32_t ota_crypto_gcm_decrypt(const uint8_t au8_dek[OTA_CRYPTO_DEK_LEN],
                               const uint8_t au8_nonce[OTA_CRYPTO_GCM_NONCE_LEN],
                               const uint8_t *pu8_aad, uint32_t u32_aad_len,
                               const uint8_t *pu8_cipher, uint32_t u32_cipher_len,
                               const uint8_t au8_tag[OTA_CRYPTO_GCM_TAG_LEN],
                               uint8_t *pu8_plain)
{
    EVP_CIPHER_CTX *pst_ctx = NULL;
    int32_t         s32_data_len = 0;
    int32_t         s32_final_len = 0;
    uint8_t         au8_final[OTA_CRYPTO_GCM_TAG_LEN];
    int32_t         s32_ret = -1;

    if ((NULL == au8_dek) || (NULL == au8_nonce) || (NULL == pu8_cipher) ||
        (NULL == au8_tag) || (NULL == pu8_plain) ||
        (0u == u32_cipher_len) ||
        (0u != u32_aad_len && NULL == pu8_aad) ||
        ((uint32_t)INT_MAX < u32_cipher_len) ||
        ((uint32_t)INT_MAX < u32_aad_len))
    {
        CAM_LOG("ota_crypto: invalid GCM params (cipher=%u aad=%u)",
                u32_cipher_len, u32_aad_len);
        return -1;
    }

    pst_ctx = EVP_CIPHER_CTX_new();
    if (NULL == pst_ctx)
    {
        crypto_log_openssl_error("EVP_CIPHER_CTX_new");
        goto cleanup;
    }

    if (EVP_DecryptInit_ex(pst_ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) != 1)
    {
        crypto_log_openssl_error("EVP_DecryptInit_ex cipher");
        goto cleanup;
    }

    if (EVP_CIPHER_CTX_ctrl(pst_ctx, EVP_CTRL_GCM_SET_IVLEN,
                            (int)OTA_CRYPTO_GCM_NONCE_LEN, NULL) != 1)
    {
        crypto_log_openssl_error("set GCM nonce length");
        goto cleanup;
    }

    if (EVP_DecryptInit_ex(pst_ctx, NULL, NULL, au8_dek, au8_nonce) != 1)
    {
        crypto_log_openssl_error("EVP_DecryptInit_ex key/iv");
        goto cleanup;
    }

    if (0u < u32_aad_len)
    {
        if (EVP_DecryptUpdate(pst_ctx, NULL, &s32_data_len, pu8_aad,
                              (int)u32_aad_len) != 1)
        {
            crypto_log_openssl_error("GCM AAD update");
            goto cleanup;
        }
    }

    if (EVP_DecryptUpdate(pst_ctx, pu8_plain, &s32_data_len, pu8_cipher,
                          (int)u32_cipher_len) != 1)
    {
        crypto_log_openssl_error("GCM ciphertext update");
        goto cleanup;
    }
    if ((uint32_t)s32_data_len != u32_cipher_len)
    {
        CAM_LOG("ota_crypto: GCM decrypt wrote %d/%u bytes",
                s32_data_len, u32_cipher_len);
        goto cleanup;
    }

    /* EVP_CTRL_GCM_SET_TAG 的参数声明为 void*，但 OpenSSL 只读取 tag。*/
    if (EVP_CIPHER_CTX_ctrl(pst_ctx, EVP_CTRL_GCM_SET_TAG,
                            (int)OTA_CRYPTO_GCM_TAG_LEN,
                            (void *)au8_tag) != 1)
    {
        crypto_log_openssl_error("set GCM tag");
        goto cleanup;
    }

    if (EVP_DecryptFinal_ex(pst_ctx, au8_final, &s32_final_len) != 1)
    {
        crypto_log_openssl_error("GCM final");
        goto cleanup;
    }
    if (0 != s32_final_len)
    {
        CAM_LOG("ota_crypto: GCM returned unexpected %d trailing bytes",
                s32_final_len);
        goto cleanup;
    }

    s32_ret = 0;

cleanup:
    if (NULL != pst_ctx)
    {
        EVP_CIPHER_CTX_free(pst_ctx);
    }

    return s32_ret;
}

void ota_crypto_zeroize(void *pv_buf, size_t st_len)
{
    if ((NULL == pv_buf) || (0u == st_len))
    {
        return;
    }

    OPENSSL_cleanse(pv_buf, st_len);

    return;
}
