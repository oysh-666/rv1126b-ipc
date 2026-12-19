/**
 * @file    ota_file.c
 * @brief   OTA 文件小工具实现
 * @author  oysh
 * @date    2026-10-16
 *
 * 设计理由见 ota_file.h。本文件只做"文件操作"，
 * 不关心这些文件是状态、断点还是版本记录（那是各模块的事）。
 */

#include "lib/ota/ota_file.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "lib/log/cam_log.h"

/** 拷贝缓冲：256KB 是"少 syscall"与"省内存"的折中（临时文件可能几十 MB）*/
#define OTA_FILE_COPY_BUF       (256u * 1024u)

int32_t ota_file_write_atomic(const char *str_path, const void *pv_data,
                              size_t st_len)
{
    char    ac_tmp[512];
    FILE   *pst_file;
    int32_t s32_ret = -1;

    if ((NULL == str_path) || (NULL == pv_data))
    {
        CAM_LOG("ota_file: write_atomic null param");
        return -1;
    }

    /* ★ 临时文件与目标同目录（同一文件系统），否则 rename 会 EXDEV */
    if ((int32_t)sizeof(ac_tmp) <=
        snprintf(ac_tmp, sizeof(ac_tmp), "%s.tmp", str_path))
    {
        CAM_LOG("ota_file: path too long: %s", str_path);
        return -1;
    }

    pst_file = fopen(ac_tmp, "wb");
    if (NULL == pst_file)
    {
        CAM_LOG("ota_file: create %s failed: %s", ac_tmp, strerror(errno));
        return -1;
    }

    if (st_len == fwrite(pv_data, 1u, st_len, pst_file))
    {
        /* fflush + fsync 都要：前者把 stdio 缓冲推给内核，
         * 后者把内核页缓存推给设备。*/
        if ((0 == fflush(pst_file)) && (0 == fsync(fileno(pst_file))))
        {
            s32_ret = 0;
        }
        else
        {
            CAM_LOG("ota_file: flush %s failed: %s", ac_tmp, strerror(errno));
        }
    }
    else
    {
        CAM_LOG("ota_file: write %s failed: %s", ac_tmp, strerror(errno));
    }

    (void)fclose(pst_file);

    if (0 != s32_ret)
    {
        (void)unlink(ac_tmp);
        return -1;
    }

    if (0 != rename(ac_tmp, str_path))
    {
        CAM_LOG("ota_file: rename %s -> %s failed: %s",
                ac_tmp, str_path, strerror(errno));
        (void)unlink(ac_tmp);
        return -1;
    }

    return 0;
}

int32_t ota_file_read_line(const char *str_path, char *str_out, size_t st_cap)
{
    FILE   *pst_file;
    size_t  st_len;

    if ((NULL == str_path) || (NULL == str_out) || (0u == st_cap))
    {
        return -1;
    }

    str_out[0] = '\0';

    pst_file = fopen(str_path, "r");
    if (NULL == pst_file)
    {
        return -1;      /* 文件不存在属正常情况（首次运行），不打日志 */
    }

    if (NULL == fgets(str_out, (int32_t)st_cap, pst_file))
    {
        (void)fclose(pst_file);
        return -1;
    }
    (void)fclose(pst_file);

    st_len = strlen(str_out);
    while ((st_len > 0u) &&
           ((' ' == str_out[st_len - 1u]) || ('\t' == str_out[st_len - 1u]) ||
            ('\n' == str_out[st_len - 1u]) || ('\r' == str_out[st_len - 1u])))
    {
        str_out[--st_len] = '\0';
    }

    return (0u == st_len) ? -1 : 0;
}

int32_t ota_file_copy(const char *str_src, const char *str_dst)
{
    uint8_t *pu8_buf;
    FILE    *pst_in;
    FILE    *pst_out;
    int32_t  s32_ret = -1;

    if ((NULL == str_src) || (NULL == str_dst))
    {
        return -1;
    }

    pst_in = fopen(str_src, "rb");
    if (NULL == pst_in)
    {
        CAM_LOG("ota_file: open %s failed: %s", str_src, strerror(errno));
        return -1;
    }

    pu8_buf = (uint8_t *)malloc(OTA_FILE_COPY_BUF);
    if (NULL == pu8_buf)
    {
        (void)fclose(pst_in);
        return -1;
    }

    pst_out = fopen(str_dst, "wb");
    if (NULL == pst_out)
    {
        CAM_LOG("ota_file: create %s failed: %s", str_dst, strerror(errno));
        free(pu8_buf);
        (void)fclose(pst_in);
        return -1;
    }

    /* ★ 流式拷贝而不是一次读进内存：镜像是几十 MB 级，
     *   板子只有 1GB RAM 且同时在跑采集/编码/录像。*/
    for (;;)
    {
        size_t st_got = fread(pu8_buf, 1u, OTA_FILE_COPY_BUF, pst_in);

        if (0u == st_got)
        {
            s32_ret = (0 == ferror(pst_in)) ? 0 : -1;
            break;
        }

        if (st_got != fwrite(pu8_buf, 1u, st_got, pst_out))
        {
            CAM_LOG("ota_file: write %s failed: %s", str_dst, strerror(errno));
            break;
        }
    }

    (void)fclose(pst_out);
    free(pu8_buf);
    (void)fclose(pst_in);

    if (0 != s32_ret)
    {
        /* 半截文件比没有文件更危险（会被当成完整镜像去用）*/
        (void)unlink(str_dst);
    }

    return s32_ret;
}

int32_t ota_file_ensure_dir(const char *str_dir)
{
    struct stat st;

    if (NULL == str_dir)
    {
        return -1;
    }

    if (0 == stat(str_dir, &st))
    {
        return (0 != S_ISDIR(st.st_mode)) ? 0 : -1;
    }

    if (0 != mkdir(str_dir, 0755))
    {
        if (EEXIST == errno)        /* 并发创建：别人刚建好，不算错 */
        {
            return 0;
        }
        CAM_LOG("ota_file: mkdir %s failed: %s", str_dir, strerror(errno));
        return -1;
    }

    return 0;
}

void ota_file_remove_atomic(const char *str_path)
{
    char ac_tmp[512];

    if (NULL == str_path)
    {
        return;
    }

    (void)unlink(str_path);

    if ((int32_t)sizeof(ac_tmp) >
        snprintf(ac_tmp, sizeof(ac_tmp), "%s.tmp", str_path))
    {
        (void)unlink(ac_tmp);
    }

    return;
}
