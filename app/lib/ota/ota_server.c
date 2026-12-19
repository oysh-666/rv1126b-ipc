/**
 * @file    ota_server.c
 * @brief   Server URL construction (see ota_server.h for the contract)
 * @author  oysh
 * @date    2026-10-17
 */

#include "lib/ota/ota_server.h"

#include <stdio.h>
#include <string.h>

#include "lib/log/cam_log.h"

/**
 * @brief   Copy a base address, dropping trailing slashes
 * @return  OTA_SERVER_OK / OTA_SERVER_ERR_PARAM
 */
int32_t ota_server_normalize(const char *str_server, char *str_out,
                             size_t st_cap)
{
    size_t st_len;
    int32_t s32_n;

    if ((NULL == str_server) || (NULL == str_out) || (0u == st_cap))
    {
        CAM_LOG("ota_srv: normalize with null param");
        return OTA_SERVER_ERR_PARAM;
    }

    if ('\0' == str_server[0])
    {
        CAM_LOG("ota_srv: server address is empty");
        return OTA_SERVER_ERR_PARAM;
    }

    s32_n = snprintf(str_out, st_cap, "%s", str_server);
    if ((s32_n < 0) || ((size_t)s32_n >= st_cap))
    {
        CAM_LOG("ota_srv: server address too long (max %u)",
                (uint32_t)st_cap - 1u);
        return OTA_SERVER_ERR_PARAM;
    }

    st_len = strlen(str_out);

    /* drop every trailing slash: "http://ip:8000///" -> "http://ip:8000" */
    while ((st_len > 0u) && ('/' == str_out[st_len - 1u]))
    {
        str_out[--st_len] = '\0';
    }

    /* the address was nothing but slashes */
    if (0u == st_len)
    {
        CAM_LOG("ota_srv: server address has no host part");
        return OTA_SERVER_ERR_PARAM;
    }

    return OTA_SERVER_OK;
}

/**
 * @brief   Build "{server}{str_path}" with a normalized base
 * @return  OTA_SERVER_OK / OTA_SERVER_ERR_PARAM
 */
static int32_t server_url_build(const char *str_server, const char *str_path,
                                char *str_out, size_t st_cap)
{
    char    ac_base[OTA_SERVER_BASE_MAX];
    int32_t s32_n;

    if (NULL == str_path)
    {
        CAM_LOG("ota_srv: build with null path");
        return OTA_SERVER_ERR_PARAM;
    }

    if (OTA_SERVER_OK != ota_server_normalize(str_server, ac_base,
                                              sizeof(ac_base)))
    {
        return OTA_SERVER_ERR_PARAM;
    }

    s32_n = snprintf(str_out, st_cap, "%s%s", ac_base, str_path);
    if ((s32_n < 0) || ((size_t)s32_n >= st_cap))
    {
        CAM_LOG("ota_srv: url too long (base=%s path=%s)", ac_base, str_path);
        return OTA_SERVER_ERR_PARAM;
    }

    return OTA_SERVER_OK;
}

int32_t ota_server_latest_url(const char *str_server, char *str_out,
                              size_t st_cap)
{
    return server_url_build(str_server, OTA_SERVER_PATH_LATEST, str_out,
                            st_cap);
}

int32_t ota_server_full_url(const char *str_server, char *str_out,
                            size_t st_cap)
{
    return server_url_build(str_server, OTA_SERVER_PATH_FULL, str_out, st_cap);
}

int32_t ota_server_diff_url(const char *str_server, const char *str_from,
                            char *str_out, size_t st_cap)
{
    char    ac_base[OTA_SERVER_BASE_MAX];
    size_t  st_from;
    int32_t s32_n;

    if ((NULL == str_from) || ('\0' == str_from[0]))
    {
        CAM_LOG("ota_srv: diff with no base version");
        return OTA_SERVER_ERR_PARAM;
    }

    st_from = strlen(str_from);
    if (st_from > OTA_SERVER_BASE_MAX)
    {
        CAM_LOG("ota_srv: base version too long (%u bytes)",
                (uint32_t)st_from);
        return OTA_SERVER_ERR_PARAM;
    }

    if (OTA_SERVER_OK != ota_server_normalize(str_server, ac_base,
                                              sizeof(ac_base)))
    {
        return OTA_SERVER_ERR_PARAM;
    }

    s32_n = snprintf(str_out, st_cap, "%s%s?from=%s", ac_base,
                     OTA_SERVER_PATH_DIFF, str_from);
    if ((s32_n < 0) || ((size_t)s32_n >= st_cap))
    {
        CAM_LOG("ota_srv: diff url too long (base=%s from=%s)", ac_base,
                str_from);
        return OTA_SERVER_ERR_PARAM;
    }

    return OTA_SERVER_OK;
}
