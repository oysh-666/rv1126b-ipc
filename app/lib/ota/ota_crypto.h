/**
 * @file    ota_crypto.h
 * @brief   OTA 包加解密原语（RSA-OAEP-SHA256 + AES-256-GCM）
 * @author  oysh
 * @date    2026-12-19
 *
 * @par 设计目标
 * v2 OTA 包把内容加密与发布签名分离：
 *   - 每包随机生成 32 字节 DEK；
 *   - 内容用 AES-256-GCM 加密，解密后还要校验包头中的明文摘要；
 *   - DEK 用设备单独持有的 RSA 私钥解包（RSA-OAEP + SHA-256）。
 *
 * 本模块只负责上述密码学原语，不解析 OTA 包头，也不处理文件布局。
 */

#ifndef OTA_CRYPTO_H_
#define OTA_CRYPTO_H_

#include <stdint.h>
#include <stddef.h>

/** DEK 长度（AES-256） */
#define OTA_CRYPTO_DEK_LEN             32u

/** GCM nonce 长度 */
#define OTA_CRYPTO_GCM_NONCE_LEN       12u

/** GCM tag 长度 */
#define OTA_CRYPTO_GCM_TAG_LEN         16u

/** RSA-OAEP 包装后的 DEK 最大长度（覆盖 RSA-2048/3072/4096） */
#define OTA_CRYPTO_WRAPPED_KEY_MAX     512u

/**
 * @brief   用设备 RSA 私钥解包 DEK
 * @param   str_priv_key_path  设备私钥 PEM 路径（不可为 NULL）
 * @param   pu8_wrapped        被 RSA-OAEP 包装的 DEK（不可为 NULL）
 * @param   u32_wrapped_len    包装后的长度（必须与 RSA 模长匹配）
 * @param   au8_dek            出参：解包后的 32 字节 DEK
 * @return  0: 成功；-1: 参数错误、文件打不开、密钥不匹配或解包失败
 * @note    该函数会读取文件，仅应在 OTA 进程中调用；调用方用完 DEK 后
 *          必须用 ota_crypto_zeroize() 清零。私钥文件必须只有 root 可读。
 */
int32_t ota_crypto_unwrap_dek(const char *str_priv_key_path,
                              const uint8_t *pu8_wrapped,
                              uint32_t u32_wrapped_len,
                              uint8_t au8_dek[OTA_CRYPTO_DEK_LEN]);

/**
 * @brief   用 AES-256-GCM 解密并校验一个密文块
 * @param   au8_dek          32 字节 DEK
 * @param   au8_nonce        12 字节 nonce（同 DEK 下不可重复）
 * @param   pu8_aad          AAD；可为 NULL 当且仅当 u32_aad_len 为 0
 * @param   u32_aad_len      AAD 长度
 * @param   pu8_cipher       密文（不含 tag），不可为 NULL
 * @param   u32_cipher_len   密文长度（必须大于 0）
 * @param   au8_tag          16 字节 GCM tag
 * @param   pu8_plain        出参缓冲，长度至少为 u32_cipher_len
 * @return  0: 认证且解密成功；-1: 参数/长度非法或 tag 校验失败
 * @note    GCM 的 final 阶段没有额外明文；本函数要求 final_len 为 0。
 */
int32_t ota_crypto_gcm_decrypt(const uint8_t au8_dek[OTA_CRYPTO_DEK_LEN],
                               const uint8_t au8_nonce[OTA_CRYPTO_GCM_NONCE_LEN],
                               const uint8_t *pu8_aad, uint32_t u32_aad_len,
                               const uint8_t *pu8_cipher, uint32_t u32_cipher_len,
                               const uint8_t au8_tag[OTA_CRYPTO_GCM_TAG_LEN],
                               uint8_t *pu8_plain);

/**
 * @brief   清除内存中的敏感数据（密钥、DEK 等）
 * @param   pv_buf   待清零的内存（可为 NULL）
 * @param   st_len   字节数
 * @return  无
 * @note    使用 OPENSSL_cleanse，避免编译器把清零优化掉。
 */
void ota_crypto_zeroize(void *pv_buf, size_t st_len);

#endif /* OTA_CRYPTO_H_ */
