/**
 * @file    ota_version.c
 * @brief   固件版本管理实现
 * @author  oysh
 * @date    2026-10-16
 *
 * 设计理由见 ota_version.h。本文件只做"版本"这件事：
 * 比较、读本机版本、查服务端最新版本。
 * 网络能力（HTTP GET 文本）复用 ota_download 的 curl 封装。
 */

#include "lib/ota/ota_version.h"

#include <stdio.h>
#include <string.h>

#include "lib/log/cam_log.h"
#include "lib/ota/ota_download.h"
#include "lib/ota/ota_file.h"
#include "lib/ota/ota_server.h"

int32_t ota_version_cmp(const char *str_a, const char *str_b)
{
    int32_t as32_a[3] = { 0, 0, 0 };
    int32_t as32_b[3] = { 0, 0, 0 };
    int32_t s32_i;

    /* NULL 容错为 "0.0.0"（sscanf 对空串不写任何字段，初值即全 0）*/
    if (NULL != str_a)
    {
        (void)sscanf(str_a, "%d.%d.%d", &as32_a[0], &as32_a[1], &as32_a[2]);
    }
    if (NULL != str_b)
    {
        (void)sscanf(str_b, "%d.%d.%d", &as32_b[0], &as32_b[1], &as32_b[2]);
    }

    for (s32_i = 0; s32_i < 3; s32_i++)
    {
        if (as32_a[s32_i] > as32_b[s32_i])
        {
            return 1;
        }
        if (as32_a[s32_i] < as32_b[s32_i])
        {
            return -1;
        }
    }

    return 0;
}

int32_t ota_version_get_current(char *str_out, size_t st_cap)
{
    return ota_file_read_line(OTA_CUR_VER_PATH, str_out, st_cap);
}

int32_t ota_version_get_latest(const char *str_server, char *str_out,
                               size_t st_cap)
{
    char ac_url[OTA_SERVER_URL_MAX];

    if ((NULL == str_server) || (NULL == str_out) || (0u == st_cap))
    {
        CAM_LOG("ota_version: get_latest with invalid param");
        return OTA_VER_ERR_PARAM;
    }

    /* URL construction (including trailing-slash normalization) lives in
     * ota_server, so the diff and full paths cannot disagree about what the
     * configured address means. */
    if (OTA_SERVER_OK != ota_server_latest_url(str_server, ac_url,
                                              sizeof(ac_url)))
    {
        CAM_LOG("ota_version: cannot build the latest-version url from '%s'",
                str_server);
        return OTA_VER_ERR_PARAM;
    }

    if (0 != ota_http_get_text(ac_url, str_out, st_cap))
    {
        CAM_LOG("ota_version: query the latest version from %s failed", ac_url);
        return OTA_VER_ERR_NET;
    }

    CAM_LOG("ota_version: server latest version = %s", str_out);
    return OTA_VER_OK;
}
