/**
 * @file    ota_test_pkg.c
 * @brief   单测用 v2 加密 OTA 包构造器实现
 */

#include "tests/unit/ota/ota_test_pkg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TEST_PKG_CMD_MAX   4096
#define TEST_PKG_PATH_MAX  256

/**
 * @brief   生成一个临时条目文件路径
 */
static void test_item_path(char *str_out, size_t st_len, uint32_t u32_idx)
{
    (void)snprintf(str_out, st_len, "/tmp/ut_ota_item_%ld_%u.bin",
                   (long)getpid(), u32_idx);
}

/**
 * @brief   把条目数据写到临时文件
 */
static int32_t test_write_item(const char *str_path, const uint8_t *pu8_data,
                               uint32_t u32_size)
{
    FILE   *pst_file;
    size_t  st_written;

    pst_file = fopen(str_path, "wb");
    if (NULL == pst_file)
    {
        fprintf(stderr, "ota_test_pkg: fopen(%s) failed\n", str_path);
        return -1;
    }

    st_written = fwrite(pu8_data, 1u, u32_size, pst_file);
    (void)fclose(pst_file);
    if (st_written != u32_size)
    {
        fprintf(stderr, "ota_test_pkg: write %s failed (%zu/%u)\n",
                str_path, st_written, u32_size);
        return -1;
    }

    return 0;
}

int32_t ota_test_pkg_write_key(const char *str_out_path,
                               const char *str_version,
                               const char *str_hw_type,
                               const ota_test_item_t *pst_items,
                               uint32_t u32_count,
                               const char *str_device_pubkey)
{
    char    ac_cmd[TEST_PKG_CMD_MAX];
    char    ac_item_path[4][TEST_PKG_PATH_MAX];
    int32_t s32_n;
    int32_t s32_rc;
    uint32_t u32_i;

    if ((NULL == str_out_path) || (NULL == str_version) ||
        (NULL == str_hw_type) || (NULL == pst_items) ||
        (NULL == str_device_pubkey) ||
        (0u == u32_count) || (4u < u32_count))
    {
        fprintf(stderr, "ota_test_pkg: invalid parameters\n");
        return -1;
    }

    for (u32_i = 0u; u32_i < u32_count; u32_i++)
    {
        if ((NULL == pst_items[u32_i].str_name) ||
            (NULL == pst_items[u32_i].pu8_data) ||
            (0u == pst_items[u32_i].u32_size))
        {
            fprintf(stderr, "ota_test_pkg: invalid item[%u]\n", u32_i);
            return -1;
        }
        test_item_path(ac_item_path[u32_i], sizeof(ac_item_path[u32_i]),
                       u32_i);
        if (0 != test_write_item(ac_item_path[u32_i],
                                 pst_items[u32_i].pu8_data,
                                 pst_items[u32_i].u32_size))
        {
            return -1;
        }
    }

    s32_n = snprintf(ac_cmd, sizeof(ac_cmd),
                     "python3 %s '%s' '%s' '%s' '%s'",
                     OTA_TEST_PKG_SCRIPT, str_out_path, str_version,
                     str_hw_type, str_device_pubkey);
    if ((s32_n < 0) || ((size_t)s32_n >= sizeof(ac_cmd)))
    {
        fprintf(stderr, "ota_test_pkg: command buffer too small\n");
        return -1;
    }

    for (u32_i = 0u; u32_i < u32_count; u32_i++)
    {
        size_t st_used = strlen(ac_cmd);
        size_t st_left = sizeof(ac_cmd) - st_used;

        if (NULL != pst_items[u32_i].str_md5_hex)
        {
            s32_n = snprintf(ac_cmd + st_used, st_left,
                             " '%s:%s:%s'", pst_items[u32_i].str_name,
                             ac_item_path[u32_i],
                             pst_items[u32_i].str_md5_hex);
        }
        else
        {
            s32_n = snprintf(ac_cmd + st_used, st_left,
                             " '%s:%s'", pst_items[u32_i].str_name,
                             ac_item_path[u32_i]);
        }
        if ((s32_n < 0) || ((size_t)s32_n >= st_left))
        {
            fprintf(stderr, "ota_test_pkg: command buffer too small\n");
            return -1;
        }
    }

    s32_rc = system(ac_cmd);
    for (u32_i = 0u; u32_i < u32_count; u32_i++)
    {
        (void)unlink(ac_item_path[u32_i]);
    }

    if (0 != s32_rc)
    {
        fprintf(stderr, "ota_test_pkg: builder failed (rc=%d)\n", s32_rc);
        return -1;
    }

    return 0;
}

int32_t ota_test_pkg_write(const char *str_out_path,
                           const char *str_version,
                           const char *str_hw_type,
                           const ota_test_item_t *pst_items,
                           uint32_t u32_count)
{
    return ota_test_pkg_write_key(str_out_path, str_version, str_hw_type,
                                  pst_items, u32_count,
                                  OTA_TEST_DEVICE_PUBKEY);
}
