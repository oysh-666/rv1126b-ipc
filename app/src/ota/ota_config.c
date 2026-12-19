/**
 * @file    ota_config.c
 * @brief   OTA 配置文件解析实现
 * @author  oysh
 * @date    2026-10-16
 */

#include "src/ota/ota_config.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "lib/log/cam_log.h"
#include "lib/ota/ota_layout.h"     /* OTA_CONF_PATH */

/** 配置文件里表示升级地址的键 */
#define OTA_CONF_URL_KEY    "url="

/** 配置文件里表示轮询间隔的键（秒） */
#define OTA_CONF_POLL_KEY   "poll_sec="

/**
 * @brief   Parse a non-negative integer, rejecting trailing junk
 * @return  value, or -1 when invalid
 */
static int32_t parse_uint(const char *str_val, int32_t s32_max)
{
    char   *pc_end = NULL;
    long    s64_val;

    s64_val = strtol(str_val, &pc_end, 10);
    if ((NULL == pc_end) || (pc_end == str_val) || ('\0' != *pc_end) ||
        (s64_val < 0) || (s64_val > (long)s32_max))
    {
        return -1;
    }

    return (int32_t)s64_val;
}

int32_t ota_config_load_daemon(ota_daemon_cfg_t *pst_cfg)
{
    FILE   *pst_file;
    char    ac_line[OTA_CFG_URL_MAX];
    int32_t b_have_url = 0;

    if (NULL == pst_cfg)
    {
        return OTA_DAEMON_ERR;
    }

    (void)memset(pst_cfg, 0, sizeof(*pst_cfg));
    pst_cfg->s32_poll_sec = OTA_POLL_SEC_DEFAULT;

    pst_file = fopen(OTA_CONF_PATH, "r");
    if (NULL == pst_file)
    {
        /* Not an error: the device is simply not provisioned yet. */
        return OTA_DAEMON_NO_CONF;
    }

    while (NULL != fgets(ac_line, sizeof(ac_line), pst_file))
    {
        char  *pc_val;
        size_t st_len;

        /* strip the line ending once; both keys need it */
        st_len = strlen(ac_line);
        while ((st_len > 0u) &&
               (('\n' == ac_line[st_len - 1u]) ||
                ('\r' == ac_line[st_len - 1u])))
        {
            ac_line[--st_len] = '\0';
        }

        if (0 == strncmp(ac_line, OTA_CONF_URL_KEY, strlen(OTA_CONF_URL_KEY)))
        {
            pc_val = ac_line + strlen(OTA_CONF_URL_KEY);
            st_len = strlen(pc_val);

            if ((0u == st_len) || (st_len >= sizeof(pst_cfg->ac_url)))
            {
                (void)fclose(pst_file);
                CAM_LOG("ota_config: %s has an unusable url value",
                        OTA_CONF_PATH);
                return OTA_DAEMON_ERR;
            }

            (void)memcpy(pst_cfg->ac_url, pc_val, st_len + 1u);
            b_have_url = 1;
            continue;
        }

        if (0 == strncmp(ac_line, OTA_CONF_POLL_KEY,
                         strlen(OTA_CONF_POLL_KEY)))
        {
            int32_t s32_val;

            s32_val = parse_uint(ac_line + strlen(OTA_CONF_POLL_KEY),
                                 OTA_POLL_SEC_MAX);

            /* Out of range falls back to the default instead of failing the
             * whole load: a typo in a tuning value must not stop upgrades. */
            if (s32_val < OTA_POLL_SEC_MIN)
            {
                CAM_LOG("ota_config: poll_sec '%s' out of range, using %d s",
                        ac_line + strlen(OTA_CONF_POLL_KEY),
                        OTA_POLL_SEC_DEFAULT);
                s32_val = OTA_POLL_SEC_DEFAULT;
            }

            pst_cfg->s32_poll_sec = s32_val;
            continue;
        }
    }

    (void)fclose(pst_file);

    return (0 != b_have_url) ? OTA_DAEMON_OK : OTA_DAEMON_NO_CONF;
}

#ifdef __cplusplus
}
#endif
