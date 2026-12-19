/**
 * @file    ota_pkg.c
 * @brief   OTA 包解析 + 分区写入（含回读校验）
 * @author  oysh
 * @date    2026-09-23
 *
 * 分层：本文件只管"包格式"与"块设备读写"，
 *       不关心"当前哪个槽""升级到第几步"（那是 ota_slot / ota_agent 的事）。
 */

#include "lib/ota/ota_pkg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <linux/fs.h>       /* BLKGETSIZE64 */

#include "lib/log/cam_log.h"
#include "lib/ota/ota_crypto.h"
#include "lib/ota/ota_layout.h"
#include "lib/ota/ota_md5.h"

/* 每个 GCM 块的 AAD 尾部：item 下标、块号、明文块长（各 4 字节小端） */
#define OTA_PKG_ENC_AAD_TAIL_SIZE   12u

/*==================================================================
 * 加密扩展 / 包头校验 / 解析
 *==================================================================*/

_Static_assert(sizeof(ota_pkg_enc_ext_t) == OTA_PKG_ENC_EXT_SIZE,
               "OTA encryption extension size mismatch");

/**
 * @brief   计算一个条目的密文长度
 * @param   u32_plain_size      明文长度
 * @param   u32_chunk_size      分块大小
 * @param   pu32_cipher_size    出参：密文长度（含每块 GCM tag）
 * @return  0 成功；-1 参数错误或长度溢出
 */
static int32_t pkg_enc_calc_cipher_size(uint32_t u32_plain_size,
                                        uint32_t u32_chunk_size,
                                        uint32_t *pu32_cipher_size)
{
    uint64_t u64_chunk_cnt;
    uint64_t u64_cipher_size;

    if ((NULL == pu32_cipher_size) || (0u == u32_chunk_size) ||
        (0u == u32_plain_size))
    {
        CAM_LOG("ota_pkg: invalid cipher-size args (plain=%u chunk=%u)",
                u32_plain_size, u32_chunk_size);
        return -1;
    }

    u64_chunk_cnt = ((uint64_t)u32_plain_size +
                     (uint64_t)u32_chunk_size - 1u) / (uint64_t)u32_chunk_size;
    u64_cipher_size = (uint64_t)u32_plain_size +
                      u64_chunk_cnt * (uint64_t)OTA_CRYPTO_GCM_TAG_LEN;

    if ((uint64_t)UINT32_MAX < u64_cipher_size)
    {
        CAM_LOG("ota_pkg: cipher-size overflow (plain=%u chunk=%u)",
                u32_plain_size, u32_chunk_size);
        return -1;
    }

    *pu32_cipher_size = (uint32_t)u64_cipher_size;

    return 0;
}

/**
 * @brief   读取包头后的加密扩展
 * @param   str_pkg_path  包路径（不可为 NULL）
 * @param   pst_ext       出参（不可为 NULL）
 * @return  0 成功；-1 打开/定位/读取失败
 */
static int32_t pkg_enc_read_ext(const char *str_pkg_path,
                                ota_pkg_enc_ext_t *pst_ext)
{
    FILE   *pst_file;
    size_t  st_read;

    if ((NULL == str_pkg_path) || (NULL == pst_ext))
    {
        CAM_LOG("ota_pkg: invalid ext-read params (path=%p ext=%p)",
                (const void *)str_pkg_path, (const void *)pst_ext);
        return -1;
    }

    pst_file = fopen(str_pkg_path, "rb");
    if (NULL == pst_file)
    {
        CAM_LOG("ota_pkg: open %s failed: %s", str_pkg_path, strerror(errno));
        return -1;
    }

    if (0 != fseeko(pst_file, (off_t)OTA_PKG_HDR_SIZE, SEEK_SET))
    {
        CAM_LOG("ota_pkg: seek to encryption extension failed: %s",
                strerror(errno));
        (void)fclose(pst_file);
        return -1;
    }

    st_read = fread(pst_ext, 1u, OTA_PKG_ENC_EXT_SIZE, pst_file);
    (void)fclose(pst_file);

    if (OTA_PKG_ENC_EXT_SIZE != st_read)
    {
        CAM_LOG("ota_pkg: read encryption extension failed (got %zu/%u)",
                st_read, OTA_PKG_ENC_EXT_SIZE);
        return -1;
    }

    return 0;
}

/**
 * @brief   校验包头和加密扩展的一致性
 * @param   pst_hdr  包头（由 ota_pkg_parse 校验过基础字段）
 * @param   pst_ext  加密扩展
 * @return  0 合法；-1 非法
 */
static int32_t pkg_enc_validate(const ota_pkg_header_t *pst_hdr,
                                const ota_pkg_enc_ext_t *pst_ext)
{
    uint32_t u32_i;

    if ((NULL == pst_hdr) || (NULL == pst_ext))
    {
        CAM_LOG("ota_pkg: invalid validate params");
        return -1;
    }

    if (0 != memcmp(pst_hdr->ac_magic, OTA_PKG_MAGIC, 8u))
    {
        CAM_LOG("ota_pkg: validate magic mismatch");
        return -1;
    }

    if ((0u == pst_hdr->u32_item_count) ||
        (OTA_PKG_MAX_ITEMS < pst_hdr->u32_item_count))
    {
        CAM_LOG("ota_pkg: invalid item_count=%u in encrypted package",
                pst_hdr->u32_item_count);
        return -1;
    }

    if (OTA_PKG_ENC_ALG_AES256_GCM_RSA_OAEP != pst_ext->u32_alg)
    {
        CAM_LOG("ota_pkg: unsupported encryption alg=%u", pst_ext->u32_alg);
        return -1;
    }

    if (OTA_PKG_ENC_CHUNK_SIZE != pst_ext->u32_chunk_size)
    {
        CAM_LOG("ota_pkg: unsupported chunk size=%u (expect %u)",
                pst_ext->u32_chunk_size, OTA_PKG_ENC_CHUNK_SIZE);
        return -1;
    }

    if ((0u == pst_ext->u32_wrapped_key_len) ||
        (OTA_CRYPTO_WRAPPED_KEY_MAX < pst_ext->u32_wrapped_key_len))
    {
        CAM_LOG("ota_pkg: invalid wrapped key len=%u",
                pst_ext->u32_wrapped_key_len);
        return -1;
    }

    if (pst_hdr->u32_pkg_size < (OTA_PKG_HDR_SIZE + OTA_PKG_ENC_EXT_SIZE))
    {
        CAM_LOG("ota_pkg: pkg_size=%u is smaller than header+extension",
                pst_hdr->u32_pkg_size);
        return -1;
    }

    for (u32_i = 0u; u32_i < pst_hdr->u32_item_count; u32_i++)
    {
        const ota_pkg_item_t *pst_item = &pst_hdr->ast_items[u32_i];
        uint32_t              u32_cipher_size;

        if (pst_item->u32_offset <
            (OTA_PKG_HDR_SIZE + OTA_PKG_ENC_EXT_SIZE))
        {
            CAM_LOG("ota_pkg: item[%u] offset=%u overlaps header/extension",
                    u32_i, pst_item->u32_offset);
            return -1;
        }

        if (0 != pkg_enc_calc_cipher_size(pst_item->u32_size,
                                          pst_ext->u32_chunk_size,
                                          &u32_cipher_size))
        {
            return -1;
        }

        if (((uint64_t)pst_item->u32_offset + (uint64_t)u32_cipher_size) >
            (uint64_t)pst_hdr->u32_pkg_size)
        {
            CAM_LOG("ota_pkg: item[%u] cipher range exceeds pkg_size"
                    " (offset=%u cipher=%u pkg_size=%u)",
                    u32_i, pst_item->u32_offset, u32_cipher_size,
                    pst_hdr->u32_pkg_size);
            return -1;
        }
    }

    return 0;
}

/**
 * @brief   写一个 32 位小端值
 */
static void pkg_enc_write_le32(uint8_t *pu8_out, uint32_t u32_value)
{
    pu8_out[0] = (uint8_t)(u32_value & 0xFFu);
    pu8_out[1] = (uint8_t)((u32_value >> 8) & 0xFFu);
    pu8_out[2] = (uint8_t)((u32_value >> 16) & 0xFFu);
    pu8_out[3] = (uint8_t)((u32_value >> 24) & 0xFFu);
}

/**
 * @brief   组一个块用的 AAD
 * @param   pst_ext        加密扩展
 * @param   u32_item_idx   条目下标
 * @param   u32_chunk_idx  块下标
 * @param   u32_plain_len  本块明文长度
 * @param   pu8_aad        出参，长度 OTA_PKG_ENC_EXT_SIZE + 12
 */
static void pkg_enc_build_aad(const ota_pkg_enc_ext_t *pst_ext,
                              uint32_t u32_item_idx,
                              uint32_t u32_chunk_idx,
                              uint32_t u32_plain_len,
                              uint8_t *pu8_aad)
{
    uint32_t u32_pos = OTA_PKG_ENC_EXT_SIZE;

    (void)memcpy(pu8_aad, pst_ext, OTA_PKG_ENC_EXT_SIZE);
    pkg_enc_write_le32(&pu8_aad[u32_pos], u32_item_idx);
    u32_pos += 4u;
    pkg_enc_write_le32(&pu8_aad[u32_pos], u32_chunk_idx);
    u32_pos += 4u;
    pkg_enc_write_le32(&pu8_aad[u32_pos], u32_plain_len);
}

/**
 * @brief   组一个块用的 GCM nonce
 * @param   au8_salt       8 字节包盐
 * @param   u32_item_idx   条目下标（0..3）
 * @param   u32_chunk_idx  块下标（24 位）
 * @param   au8_nonce      出参：12 字节 nonce
 */
static void pkg_enc_build_nonce(const uint8_t au8_salt[OTA_PKG_ENC_SALT_LEN],
                                uint32_t u32_item_idx,
                                uint32_t u32_chunk_idx,
                                uint8_t au8_nonce[OTA_CRYPTO_GCM_NONCE_LEN])
{
    (void)memcpy(au8_nonce, au8_salt, OTA_PKG_ENC_SALT_LEN);
    au8_nonce[8]  = (uint8_t)u32_item_idx;
    au8_nonce[9]  = (uint8_t)((u32_chunk_idx >> 16u) & 0xFFu);
    au8_nonce[10] = (uint8_t)((u32_chunk_idx >> 8u) & 0xFFu);
    au8_nonce[11] = (uint8_t)(u32_chunk_idx & 0xFFu);
}

int32_t ota_pkg_check_header(const ota_pkg_header_t *pst_hdr)
{
    if (NULL == pst_hdr)
    {
        return -1;
    }

    if (0 != memcmp(pst_hdr->ac_magic, OTA_PKG_MAGIC, 8u))
    {
        CAM_LOG("ota_pkg: magic mismatch (expect \"%s\", got %.8s)",
                OTA_PKG_MAGIC, pst_hdr->ac_magic);
        return -1;
    }

    if ((0u == pst_hdr->u32_item_count) ||
        (pst_hdr->u32_item_count > OTA_PKG_MAX_ITEMS))
    {
        /* ★ 上界检查防的是"损坏的头里 item_count 是个巨大值"——
         *   后面按它去遍历 ast_items[] 会越界读。*/
        CAM_LOG("ota_pkg: invalid item_count = %u (must be 1..%u)",
                pst_hdr->u32_item_count, OTA_PKG_MAX_ITEMS);
        return -1;
    }

    if (pst_hdr->u32_pkg_size < OTA_PKG_HDR_SIZE)
    {
        CAM_LOG("ota_pkg: invalid pkg_size = %u (must be >= %u)",
                pst_hdr->u32_pkg_size, OTA_PKG_HDR_SIZE);
        return -1;
    }

    /* ★★ 逐个条目做"包内边界"检查 —— 这是最重要的一道防线。
     *
     * 为什么必须有：offset/size 都来自包文件本身（即来自网络）。
     * 若被篡改或损坏，offset + size 可能超出 pkg_size 甚至造成
     * uint32 溢出回绕，导致后续 fseek/fread 读到**包外的堆内存**。
     *
     * 溢出检查不能写成 `offset + size > pkg_size` ——
     * 那句在 offset 接近 UINT32_MAX 时会回绕成小数从而"通过"检查。
     * 必须先单独判 offset，再用减法判 size。*/
    {
        uint32_t u32_i;

        for (u32_i = 0u; u32_i < pst_hdr->u32_item_count; u32_i++)
        {
            const ota_pkg_item_t *pst_item = &pst_hdr->ast_items[u32_i];

            if (0u == pst_item->u32_size)
            {
                CAM_LOG("ota_pkg: item[%u] size is 0", u32_i);
                return -1;
            }

            if (pst_item->u32_offset < OTA_PKG_HDR_SIZE)
            {
                /* 镜像数据不可能落在包头内部 —— 落在里面说明头被改坏了 */
                CAM_LOG("ota_pkg: item[%u] offset=%u lies inside the header (<"
                        "%u)",
                        u32_i, pst_item->u32_offset, OTA_PKG_HDR_SIZE);
                return -1;
            }

            if (pst_item->u32_offset >= pst_hdr->u32_pkg_size)
            {
                CAM_LOG("ota_pkg: item[%u] offset=%u exceeds package size "
                        "%u",
                        u32_i, pst_item->u32_offset, pst_hdr->u32_pkg_size);
                return -1;
            }

            /* ★ 用减法而非加法：见上方说明 */
            if (pst_item->u32_size >
                (pst_hdr->u32_pkg_size - pst_item->u32_offset))
            {
                CAM_LOG("ota_pkg: item[%u] size=%u out of range (offset=%u "
                        "pkg_size=%u)",
                        u32_i, pst_item->u32_size, pst_item->u32_offset,
                        pst_hdr->u32_pkg_size);
                return -1;
            }
        }
    }

    return 0;
}

/**
 * @brief   取条目名（定长字段 → C 字符串）
 * @param   pst_item  条目
 * @param   str_out   出参，至少 OTA_PKG_NAME_LEN + 1 字节
 */
static void item_name(const ota_pkg_item_t *pst_item, char *str_out)
{
    (void)memcpy(str_out, pst_item->ac_name, OTA_PKG_NAME_LEN);
    str_out[OTA_PKG_NAME_LEN] = '\0';

    return;
}

int32_t ota_pkg_is_diff(const ota_pkg_header_t *pst_hdr)
{
    uint32_t u32_i;
    size_t   st_suffix_len = strlen(OTA_PKG_DIFF_SUFFIX);

    if (NULL == pst_hdr)
    {
        return 0;
    }

    for (u32_i = 0u; u32_i < pst_hdr->u32_item_count; u32_i++)
    {
        char   ac_name[OTA_PKG_NAME_LEN + 1u];
        size_t st_len;

        item_name(&pst_hdr->ast_items[u32_i], ac_name);
        st_len = strlen(ac_name);

        if ((st_len >= st_suffix_len) &&
            (0 == strcmp(&ac_name[st_len - st_suffix_len],
                         OTA_PKG_DIFF_SUFFIX)))
        {
            return 1;
        }
    }

    return 0;
}

int32_t ota_pkg_parse(const char *str_pkg_path, ota_pkg_header_t *pst_hdr)
{
    FILE   *pst_file;
    size_t  st_read;
    ota_pkg_enc_ext_t st_ext;

    if ((NULL == str_pkg_path) || (NULL == pst_hdr))
    {
        return -1;
    }

    pst_file = fopen(str_pkg_path, "rb");
    if (NULL == pst_file)
    {
        CAM_LOG("ota_pkg: open %s failed: %s", str_pkg_path, strerror(errno));
        return -1;
    }

    st_read = fread(pst_hdr, 1u, OTA_PKG_HDR_SIZE, pst_file);
    (void)fclose(pst_file);

    if (OTA_PKG_HDR_SIZE != st_read)
    {
        CAM_LOG("ota_pkg: read header failed (got %zu bytes, need %u)",
                st_read, OTA_PKG_HDR_SIZE);
        return -1;
    }

    if (0 != ota_pkg_check_header(pst_hdr))
    {
        return -1;
    }

    if (0 != pkg_enc_read_ext(str_pkg_path, &st_ext))
    {
        return -1;
    }

    if (0 != pkg_enc_validate(pst_hdr, &st_ext))
    {
        return -1;
    }

    /* ★ 名字字段不保证以 '\0' 结尾（打包端按 16 字节定长写入），
     *   日志里直接 %s 打印会越界读到后面的 offset/size 字节。
     *   这里拷到本地缓冲并强制终止，只用于打印。*/
    {
        char ac_ver[17];
        char ac_hw[17];

        (void)memcpy(ac_ver, pst_hdr->ac_version, 16u);
        ac_ver[16] = '\0';
        (void)memcpy(ac_hw, pst_hdr->ac_hw_type, 16u);
        ac_hw[16] = '\0';

        CAM_LOG("ota_pkg: encrypted ver=%s hw=%s pkg_size=%u items=%u"
                " chunk=%u",
                ac_ver, ac_hw, pst_hdr->u32_pkg_size,
                pst_hdr->u32_item_count, st_ext.u32_chunk_size);
    }

    return 0;
}

/*==================================================================
 * 提取子镜像
 *==================================================================*/

/**
 * @brief   解密并校验一个条目内的全部分块
 * @param   pst_file        已定位到条目密文起点的文件
 * @param   au8_dek         32 字节 DEK
 * @param   pst_ext         已校验的加密扩展
 * @param   u32_item_idx    条目下标
 * @param   u32_plain_size  该条目明文长度
 * @param   pu8_plain       出参：长度为 u32_plain_size 的明文缓冲
 * @return  0 成功；-1 读取/解密/认证失败
 */
static int32_t pkg_enc_decrypt_chunks(FILE *pst_file,
                                      const uint8_t au8_dek[OTA_CRYPTO_DEK_LEN],
                                      const ota_pkg_enc_ext_t *pst_ext,
                                      uint32_t u32_item_idx,
                                      uint32_t u32_plain_size,
                                      uint8_t *pu8_plain)
{
    uint8_t  *pu8_chunk = NULL;
    uint8_t   au8_aad[OTA_PKG_ENC_EXT_SIZE + OTA_PKG_ENC_AAD_TAIL_SIZE];
    uint8_t   au8_nonce[OTA_CRYPTO_GCM_NONCE_LEN];
    uint32_t  u32_done = 0u;
    uint32_t  u32_chunk_idx = 0u;
    int32_t   s32_ret = -1;

    if ((NULL == pst_file) || (NULL == au8_dek) || (NULL == pst_ext) ||
        (NULL == pu8_plain) || (0u == u32_plain_size))
    {
        CAM_LOG("ota_pkg: invalid chunk-decrypt params (item=%u)",
                u32_item_idx);
        return -1;
    }

    pu8_chunk = (uint8_t *)malloc((size_t)OTA_PKG_ENC_CHUNK_SIZE +
                                 (size_t)OTA_CRYPTO_GCM_TAG_LEN);
    if (NULL == pu8_chunk)
    {
        CAM_LOG("ota_pkg: cannot allocate a %u-byte chunk buffer",
                OTA_PKG_ENC_CHUNK_SIZE + OTA_CRYPTO_GCM_TAG_LEN);
        return -1;
    }

    while (u32_done < u32_plain_size)
    {
        uint32_t u32_plain_len;
        size_t   st_want;
        size_t   st_got;

        u32_plain_len = u32_plain_size - u32_done;
        if (OTA_PKG_ENC_CHUNK_SIZE < u32_plain_len)
        {
            u32_plain_len = OTA_PKG_ENC_CHUNK_SIZE;
        }
        st_want = (size_t)u32_plain_len + (size_t)OTA_CRYPTO_GCM_TAG_LEN;

        st_got = fread(pu8_chunk, 1u, st_want, pst_file);
        if (st_want != st_got)
        {
            CAM_LOG("ota_pkg: item[%u] chunk[%u] short read %zu/%zu",
                    u32_item_idx, u32_chunk_idx, st_got, st_want);
            goto cleanup;
        }

        pkg_enc_build_aad(pst_ext, u32_item_idx, u32_chunk_idx,
                          u32_plain_len, au8_aad);
        pkg_enc_build_nonce(pst_ext->au8_salt, u32_item_idx, u32_chunk_idx,
                            au8_nonce);

        if (0 != ota_crypto_gcm_decrypt(au8_dek, au8_nonce, au8_aad,
                                        OTA_PKG_ENC_EXT_SIZE +
                                        OTA_PKG_ENC_AAD_TAIL_SIZE,
                                        pu8_chunk, u32_plain_len,
                                        &pu8_chunk[u32_plain_len],
                                        &pu8_plain[u32_done]))
        {
            CAM_LOG("ota_pkg: item[%u] chunk[%u] GCM decrypt failed",
                    u32_item_idx, u32_chunk_idx);
            goto cleanup;
        }

        u32_done += u32_plain_len;
        u32_chunk_idx++;
    }

    s32_ret = 0;

cleanup:
    free(pu8_chunk);
    return s32_ret;
}

/**
 * @brief   解密一个条目（读取包头后的扩展、解包 DEK、逐块解密）
 * @param   str_pkg_path   包路径
 * @param   pst_hdr        已解析包头
 * @param   pst_ext        已校验加密扩展
 * @param   u32_item_idx   条目下标
 * @param   pu8_plain      出参：明文缓冲（长度由包头给出）
 * @return  0 成功；-1 失败
 */
static int32_t pkg_enc_decrypt_item(const char *str_pkg_path,
                                    const ota_pkg_header_t *pst_hdr,
                                    const ota_pkg_enc_ext_t *pst_ext,
                                    uint32_t u32_item_idx,
                                    uint8_t *pu8_plain)
{
    FILE    *pst_file = NULL;
    uint8_t  au8_dek[OTA_CRYPTO_DEK_LEN] = { 0u };
    int32_t  s32_ret = -1;
    const ota_pkg_item_t *pst_item;

    if ((NULL == str_pkg_path) || (NULL == pst_hdr) || (NULL == pst_ext) ||
        (NULL == pu8_plain) || (u32_item_idx >= pst_hdr->u32_item_count))
    {
        CAM_LOG("ota_pkg: invalid item-decrypt params");
        return -1;
    }

    pst_item = &pst_hdr->ast_items[u32_item_idx];

    if (0 != ota_crypto_unwrap_dek(OTA_DEVICE_KEY_PATH,
                                   pst_ext->au8_wrapped_key,
                                   pst_ext->u32_wrapped_key_len, au8_dek))
    {
        CAM_LOG("ota_pkg: unwrap DEK for item[%u] failed (key=%s)",
                u32_item_idx, OTA_DEVICE_KEY_PATH);
        goto cleanup;
    }

    pst_file = fopen(str_pkg_path, "rb");
    if (NULL == pst_file)
    {
        CAM_LOG("ota_pkg: open %s failed: %s", str_pkg_path, strerror(errno));
        goto cleanup;
    }

    if (0 != fseeko(pst_file, (off_t)pst_item->u32_offset, SEEK_SET))
    {
        CAM_LOG("ota_pkg: seek to item[%u] offset %u failed: %s",
                u32_item_idx, pst_item->u32_offset, strerror(errno));
        goto cleanup;
    }

    if (0 != pkg_enc_decrypt_chunks(pst_file, au8_dek, pst_ext,
                                    u32_item_idx, pst_item->u32_size,
                                    pu8_plain))
    {
        goto cleanup;
    }

    s32_ret = 0;

cleanup:
    if (NULL != pst_file)
    {
        (void)fclose(pst_file);
    }
    ota_crypto_zeroize(au8_dek, sizeof(au8_dek));

    return s32_ret;
}

int32_t ota_pkg_extract_index(const char *str_pkg_path,
                              const ota_pkg_header_t *pst_hdr,
                              uint32_t u32_index,
                              uint8_t **ppu8_data, uint32_t *pu32_size)
{
    ota_pkg_enc_ext_t st_ext;
    uint8_t          *pu8_buf;
    uint32_t          u32_size;

    if ((NULL == str_pkg_path) || (NULL == pst_hdr) ||
        (NULL == ppu8_data) || (NULL == pu32_size))
    {
        CAM_LOG("ota_pkg: invalid extract params (path=%p hdr=%p)",
                (const void *)str_pkg_path, (const void *)pst_hdr);
        return -1;
    }

    if (u32_index >= pst_hdr->u32_item_count)
    {
        CAM_LOG("ota_pkg: item index %u out of range (%u)",
                u32_index, pst_hdr->u32_item_count);
        return -1;
    }

    if (0 != pkg_enc_read_ext(str_pkg_path, &st_ext))
    {
        return -1;
    }
    if (0 != pkg_enc_validate(pst_hdr, &st_ext))
    {
        return -1;
    }

    u32_size = pst_hdr->ast_items[u32_index].u32_size;
    pu8_buf = (uint8_t *)malloc(u32_size);
    if (NULL == pu8_buf)
    {
        CAM_LOG("ota_pkg: out of memory (need %u bytes)", u32_size);
        return -1;
    }

    if (0 != pkg_enc_decrypt_item(str_pkg_path, pst_hdr, &st_ext,
                                  u32_index, pu8_buf))
    {
        free(pu8_buf);
        return -1;
    }

    *ppu8_data = pu8_buf;
    *pu32_size = u32_size;

    return 0;
}

int32_t ota_pkg_extract(const char *str_pkg_path, const char *str_name,
                        uint8_t **ppu8_data, uint32_t *pu32_size)
{
    ota_pkg_header_t st_hdr;
    int32_t          s32_found = -1;
    uint32_t         u32_i;

    if ((NULL == str_name) || (NULL == ppu8_data) || (NULL == pu32_size))
    {
        return -1;
    }

    if (0 != ota_pkg_parse(str_pkg_path, &st_hdr))
    {
        return -1;
    }

    for (u32_i = 0u; u32_i < st_hdr.u32_item_count; u32_i++)
    {
        /* ★ 用 strncmp 且限定 OTA_PKG_NAME_LEN：名字字段是定长 16 字节，
         *   可能不带 '\0'，用 strcmp 会越界读。
         *   又因为定长字段可能"名字后跟 '\0' 填充"，strncmp 正好匹配。*/
        if (0 == strncmp(st_hdr.ast_items[u32_i].ac_name, str_name,
                         OTA_PKG_NAME_LEN))
        {
            s32_found = (int32_t)u32_i;
            break;
        }
    }

    if (s32_found < 0)
    {
        CAM_LOG("ota_pkg: package has no item named '%s'", str_name);
        return -1;
    }

    if (0 != ota_pkg_extract_index(str_pkg_path, &st_hdr, (uint32_t)s32_found,
                                   ppu8_data, pu32_size))
    {
        return -1;
    }

    /* 顺带校验内容 MD5 —— 与包头里声明的值比对。
     * ★★ 放在 extract 里而不是让调用方各自做：
     *    调用方（写分区）若忘了校验，坏镜像会被直接写进槽。
     *    宁可让"取数据"这个动作本身就保证数据可信。
     *
     * ⚠️ 但**差分包**不能用这个语义 —— 见 ota_pkg_extract_raw 的说明。*/
    {
        uint8_t au8_md5[16];
        char    str_exp[33];
        char    str_got[33];

        ota_md5_buffer(*ppu8_data, *pu32_size, au8_md5);
        ota_md5_to_hex(au8_md5, str_got);
        ota_md5_to_hex(st_hdr.ast_items[s32_found].au8_md5, str_exp);

        if (0 != strcmp(str_exp, str_got))
        {
            CAM_LOG("ota_pkg: '%s' content MD5 mismatch (expect %s got"
                    "%s)",
                    str_name, str_exp, str_got);
            free(*ppu8_data);
            *ppu8_data = NULL;
            *pu32_size = 0u;
            return -1;
        }

        CAM_LOG("ota_pkg: '%s' extracted, %u bytes, MD5 %s OK",
                str_name, *pu32_size, str_got);
    }

    return 0;
}

/**
 * @brief   查找条目下标
 * @return  >=0 下标；-1 未找到
 */
static int32_t find_item_index(const ota_pkg_header_t *pst_hdr,
                               const char *str_name)
{
    uint32_t u32_i;

    for (u32_i = 0u; u32_i < pst_hdr->u32_item_count; u32_i++)
    {
        /* ★ 用 strncmp 且限定 OTA_PKG_NAME_LEN：名字字段是定长 16 字节，
         *   可能不带 '\0'，用 strcmp 会越界读。*/
        if (0 == strncmp(pst_hdr->ast_items[u32_i].ac_name, str_name,
                         OTA_PKG_NAME_LEN))
        {
            return (int32_t)u32_i;
        }
    }

    return -1;
}

/**
 * @brief   判断包里是否存在某个子镜像（只读包头，不读数据）
 * @return  1 存在；0 不存在 / 包损坏 / 参数非法
 * @note    ★★ 为什么需要"先问有没有，再取数据"：
 *          uboot 这类镜像允许不在包里（纯应用升级是合法场景），
 *          而 `ota_pkg_extract()` 对"没这条目"与"有但读坏了"都返回 -1，
 *          调用方无法区分。先探测就能分开：
 *            has_item == 0 → 跳过（正常）
 *            has_item == 1 → extract 失败 = 包损坏，必须中止
 */
int32_t ota_pkg_has_item(const char *str_pkg_path, const char *str_name)
{
    ota_pkg_header_t st_hdr;

    if ((NULL == str_pkg_path) || (NULL == str_name))
    {
        return 0;
    }

    if (0 != ota_pkg_parse(str_pkg_path, &st_hdr))
    {
        return 0;
    }

    return (find_item_index(&st_hdr, str_name) >= 0) ? 1 : 0;
}

int32_t ota_pkg_extract_raw(const char *str_pkg_path, const char *str_name,
                            uint8_t **ppu8_data, uint32_t *pu32_size)
{
    ota_pkg_header_t st_hdr;
    int32_t          s32_found;

    if ((NULL == str_pkg_path) || (NULL == str_name) ||
        (NULL == ppu8_data) || (NULL == pu32_size))
    {
        return -1;
    }

    if (0 != ota_pkg_parse(str_pkg_path, &st_hdr))
    {
        return -1;
    }

    s32_found = find_item_index(&st_hdr, str_name);
    if (s32_found < 0)
    {
        CAM_LOG("ota_pkg: package has no item named '%s'", str_name);
        return -1;
    }

    /* ★★ 只取数据，**不做内容 MD5 校验**。
     *   原因见 ota_pkg.h 里 ota_pkg_extract_raw 的详细说明：
     *   差分包里那个 md5 字段是"还原后新镜像的 MD5"，
     *   拿它校验"补丁数据"必然不等 → 会误判为损坏。*/
    if (0 != ota_pkg_extract_index(str_pkg_path, &st_hdr, (uint32_t)s32_found,
                                   ppu8_data, pu32_size))
    {
        return -1;
    }

    return 0;
}

/*==================================================================
 * 分区写入 + 回读校验
 *==================================================================*/

/**
 * @brief   把数据写全（处理 write 短写）
 * @return  0 成功；-1 失败
 * @note    ★ 块设备的 write 也可能短写（信号中断/大块分片），
 *          旧项目用单次 write 并只判 `!= size` 就直接返回失败 ——
 *          那会让"实际已写一部分"的 fd 处于不一致状态。
 *          正确做法是循环写直到写完。
 */
static int32_t write_all(int32_t s32_fd, const uint8_t *pu8_data,
                         uint32_t u32_size)
{
    uint32_t u32_done = 0u;

    while (u32_done < u32_size)
    {
        ssize_t s64_written = write(s32_fd, &pu8_data[u32_done],
                                    (size_t)(u32_size - u32_done));

        if (s64_written < 0)
        {
            /* EINTR 是信号打断，重试即可，不是真错误 */
            if (EINTR == errno)
            {
                continue;
            }
            CAM_LOG("ota_pkg: write failed at offset %u: %s",
                    u32_done, strerror(errno));
            return -1;
        }
        if (0 == s64_written)
        {
            CAM_LOG("ota_pkg: write returned 0 (offset %u)", u32_done);
            return -1;
        }

        u32_done += (uint32_t)s64_written;
    }

    return 0;
}

/**
 * @brief   读回分区的前 u32_size 字节并算 MD5
 * @return  0 成功；-1 失败
 */
static int32_t read_back_md5(const char *str_part_path, uint32_t u32_size,
                             uint8_t au8_md5[16])
{
    uint8_t *pu8_buf;
    int32_t  s32_fd;
    uint32_t u32_done = 0u;

    s32_fd = open(str_part_path, O_RDONLY);
    if (s32_fd < 0)
    {
        CAM_LOG("ota_pkg: open %s for read-back failed: %s",
                str_part_path, strerror(errno));
        return -1;
    }

    pu8_buf = (uint8_t *)malloc(u32_size);
    if (NULL == pu8_buf)
    {
        (void)close(s32_fd);
        return -1;
    }

    while (u32_done < u32_size)
    {
        ssize_t s64_got = read(s32_fd, &pu8_buf[u32_done],
                               (size_t)(u32_size - u32_done));

        if (s64_got < 0)
        {
            if (EINTR == errno)
            {
                continue;
            }
            CAM_LOG("ota_pkg: read-back failed at offset %u: %s",
                    u32_done, strerror(errno));
            free(pu8_buf);
            (void)close(s32_fd);
            return -1;
        }
        if (0 == s64_got)
        {
            /* 读到文件尾但还没读够 → 分区比声明的短，异常 */
            CAM_LOG("ota_pkg: read-back short read %u/%u", u32_done, u32_size);
            free(pu8_buf);
            (void)close(s32_fd);
            return -1;
        }

        u32_done += (uint32_t)s64_got;
    }

    (void)close(s32_fd);

    ota_md5_buffer(pu8_buf, u32_size, au8_md5);
    free(pu8_buf);

    return 0;
}

int32_t ota_write_partition(const char *str_part_path,
                            const uint8_t *pu8_data, uint32_t u32_size)
{
    int32_t  s32_fd;
    uint8_t  au8_exp[16];
    uint8_t  au8_got[16];
    char     str_exp[33];
    char     str_got[33];
    int32_t  s32_ret = -1;

    if ((NULL == str_part_path) || (NULL == pu8_data) || (0u == u32_size))
    {
        return -1;
    }

    /* ★ 先算期望 MD5（对内存里的镜像），写完再回读比对。
     *   顺序不能反：回读时若发现不一致，需要知道"期望是多少"。*/
    ota_md5_buffer(pu8_data, u32_size, au8_exp);

    /* ★ O_SYNC：每次 write 都等到数据真正到设备。
     *   普通写只是进了页缓存，掉电就丢 —— 而 OTA 写完就要重启，
     *   缓冲区里没落盘的数据会直接消失，导致新槽是半成品。*/
    s32_fd = open(str_part_path, O_WRONLY | O_SYNC);
    if (s32_fd < 0)
    {
        CAM_LOG("ota_pkg: open partition %s failed: %s",
                str_part_path, strerror(errno));
        return -1;
    }

    if (0 != write_all(s32_fd, pu8_data, u32_size))
    {
        (void)close(s32_fd);
        return -1;
    }

    /* 双保险：O_SYNC 已保证落盘，再 fsync 一次把元数据也刷下去 */
    if (0 != fsync(s32_fd))
    {
        CAM_LOG("ota_pkg: fsync %s failed: %s", str_part_path, strerror(errno));
        (void)close(s32_fd);
        return -1;
    }
    (void)close(s32_fd);

    /* ---- 回读校验 ---- */
    if (0 != read_back_md5(str_part_path, u32_size, au8_got))
    {
        return -1;
    }

    ota_md5_to_hex(au8_exp, str_exp);
    ota_md5_to_hex(au8_got, str_got);

    if (0 == strcmp(str_exp, str_got))
    {
        CAM_LOG("ota_pkg: %s write + read-back verify OK (%u bytes, MD5"
                "%s)",
                str_part_path, u32_size, str_got);
        s32_ret = 0;
    }
    else
    {
        /* ★ 这条日志必须显式打出两个 MD5：
         *   现场只能看到"写入失败"，而失败原因可能是写入本身错、
         *   也可能是回读路径错。有这两个值才能判断。*/
        CAM_LOG("ota_pkg: %s read-back verify FAILED! expect %s got %s",
                str_part_path, str_exp, str_got);
    }

    return s32_ret;
}

/**
 * @brief   查询块设备（分区）的容量字节数
 * @param   str_part_path  如 "/dev/disk/by-partlabel/uboot_a"
 * @param   pu64_size      出参：容量（字节）
 * @return  0 成功；-1 失败（打不开 / 不是块设备 / ioctl 不支持）
 *
 * @note    ★★ 写分区前必须查容量：块设备写**没有边界检查**，超了会静默越界
 *          覆盖紧邻分区（症状"升级后设备起不来"，根因只是镜像大了 100KB）。
 *          ⚠️ 必须用 BLKGETSIZE64 —— 块设备上 lseek(SEEK_END) 不报错也不返回
 *          真实大小，拿它校验等于没校验。
 */
int32_t ota_partition_capacity(const char *str_part_path, uint64_t *pu64_size)
{
    int32_t  s32_fd;
    uint64_t u64_bytes = 0u;

    if ((NULL == str_part_path) || (NULL == pu64_size))
    {
        return -1;
    }

    s32_fd = open(str_part_path, O_RDONLY);
    if (s32_fd < 0)
    {
        CAM_LOG("ota_pkg: open %s failed: %s", str_part_path, strerror(errno));
        return -1;
    }

    if (0 != ioctl(s32_fd, BLKGETSIZE64, &u64_bytes))
    {
        /* ★ 不是块设备（比如测试用的普通文件）→ 返回失败让调用方跳过校验。
         *   不"猜"一个大小，因为猜错比不校验更危险。*/
        CAM_LOG("ota_pkg: %s is not a block device, or ioctl failed: %s",
                str_part_path, strerror(errno));
        (void)close(s32_fd);
        return -1;
    }

    (void)close(s32_fd);

    *pu64_size = u64_bytes;

    return 0;
}

int32_t ota_partition_matches(const char *str_part_path,
                              const uint8_t *pu8_data, uint32_t u32_size)
{
    uint8_t au8_exp[16];
    uint8_t au8_got[16];

    if ((NULL == str_part_path) || (NULL == pu8_data) || (0u == u32_size))
    {
        return -1;
    }

    ota_md5_buffer(pu8_data, u32_size, au8_exp);

    if (0 != read_back_md5(str_part_path, u32_size, au8_got))
    {
        return -1;
    }

    return (0 == memcmp(au8_exp, au8_got, 16u)) ? 0 : 1;
}

int32_t ota_partition_used_size(const char *str_part_path, uint64_t *pu64_size)
{
    const uint32_t u32_block = 64u * 1024u;
    uint8_t       *pu8_buf;
    int32_t        s32_fd;
    off_t          s64_total;
    off_t          s64_pos;
    off_t          s64_end;

    if ((NULL == str_part_path) || (NULL == pu64_size))
    {
        return -1;
    }

    s32_fd = open(str_part_path, O_RDONLY);
    if (s32_fd < 0)
    {
        CAM_LOG("ota_pkg: open %s failed: %s", str_part_path, strerror(errno));
        return -1;
    }

    s64_total = lseek(s32_fd, 0, SEEK_END);
    if (s64_total <= 0)
    {
        CAM_LOG("ota_pkg: get size of %s failed", str_part_path);
        (void)close(s32_fd);
        return -1;
    }

    pu8_buf = (uint8_t *)malloc(u32_block);
    if (NULL == pu8_buf)
    {
        (void)close(s32_fd);
        return -1;
    }

    /* ★★ 从【尾部往前】找最后一个非零字节。
     *
     * 为什么从后往前：镜像的实体数据在分区前部，尾部是未使用的零。
     * 从前往后扫到"第一个零"是错的 —— 镜像内部（尤其 rootfs 的
     * squashfs 或 boot.img 的 padding）本来就有零字节。
     *
     * 为什么按块扫而不是逐字节：分区可达 400MB，逐字节读太慢。
     * 按 64KB 块从后往前扫，遇到"整块非全零"就说明找到了实体末尾。*/
    s64_pos = s64_total;
    s64_end = 0;

    while (s64_pos > 0)
    {
        off_t  s64_this = (s64_pos > (off_t)u32_block)
                        ? (off_t)u32_block : s64_pos;
        size_t st_got;
        size_t st_i;
        int32_t s32_has_data = 0;

        s64_pos -= s64_this;

        if (s64_pos != lseek(s32_fd, s64_pos, SEEK_SET))
        {
            free(pu8_buf);
            (void)close(s32_fd);
            return -1;
        }

        st_got = (size_t)read(s32_fd, pu8_buf, (size_t)s64_this);
        if (st_got != (size_t)s64_this)
        {
            free(pu8_buf);
            (void)close(s32_fd);
            return -1;
        }

        for (st_i = st_got; st_i > 0u; st_i--)
        {
            if (0u != pu8_buf[st_i - 1u])
            {
                s32_has_data = 1;
                s64_end = s64_pos + (off_t)st_i;
                break;
            }
        }

        if (0 != s32_has_data)
        {
            break;
        }
    }

    free(pu8_buf);
    (void)close(s32_fd);

    if (0 == s64_end)
    {
        CAM_LOG("ota_pkg: %s is all zeroes (empty partition?)", str_part_path);
        return -1;
    }

    *pu64_size = (uint64_t)s64_end;

    return 0;
}

int32_t ota_backup_partition(const char *str_part_path,
                             const char *str_save_path)
{
    const uint32_t u32_block = 256u * 1024u;
    uint8_t       *pu8_buf;
    int32_t        s32_in;
    FILE          *pst_out;
    int32_t        s32_ret = -1;

    if ((NULL == str_part_path) || (NULL == str_save_path))
    {
        return -1;
    }

    s32_in = open(str_part_path, O_RDONLY);
    if (s32_in < 0)
    {
        CAM_LOG("ota_pkg: open %s for backup failed: %s",
                str_part_path, strerror(errno));
        return -1;
    }

    pu8_buf = (uint8_t *)malloc(u32_block);
    if (NULL == pu8_buf)
    {
        (void)close(s32_in);
        return -1;
    }

    pst_out = fopen(str_save_path, "wb");
    if (NULL == pst_out)
    {
        CAM_LOG("ota_pkg: create backup file %s failed: %s",
                str_save_path, strerror(errno));
        free(pu8_buf);
        (void)close(s32_in);
        return -1;
    }

    /* ★ 备份整个分区（含尾部零）而不是裁剪后长度：
     *   备份的用途是"新槽 3 次都失败且旧槽被污染时手动恢复"，
     *   恢复时用 dd 直接写回分区，长度必须与原分区一致，
     *   否则 dd 会把分区写短、剩余部分保留脏数据。*/
    for (;;)
    {
        ssize_t s64_got = read(s32_in, pu8_buf, u32_block);

        if (s64_got < 0)
        {
            if (EINTR == errno)
            {
                continue;
            }
            CAM_LOG("ota_pkg: read %s failed: %s", str_part_path, strerror(errno));
            goto out;
        }
        if (0 == s64_got)
        {
            break;      /* 读完了 */
        }
        if ((size_t)s64_got != fwrite(pu8_buf, 1u, (size_t)s64_got, pst_out))
        {
            CAM_LOG("ota_pkg: write backup %s failed", str_save_path);
            goto out;
        }
    }

    if (0 != fflush(pst_out))
    {
        CAM_LOG("ota_pkg: flush backup %s failed", str_save_path);
        goto out;
    }

    CAM_LOG("ota_pkg: backup %s -> %s done", str_part_path, str_save_path);
    s32_ret = 0;

out:
    (void)fclose(pst_out);
    free(pu8_buf);
    (void)close(s32_in);

    return s32_ret;
}
