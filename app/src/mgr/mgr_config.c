/**
 * @file    mgr_config.c
 * @brief   cam_mgr configuration implementation
 * @author  oysh
 * @date    2026-10-16
 * See mgr_config.h. Input parsing only -- no side effects on the system.
 */

#include "src/mgr/mgr_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lib/log/cam_log.h"

/** bound a string field and reject over-long values */
static int32_t set_str(char *str_dst, size_t st_cap, const char *str_val)
{
    int32_t s32_n;

    if (NULL == str_val)
    {
        return -1;
    }

    s32_n = snprintf(str_dst, st_cap, "%s", str_val);
    if ((s32_n < 0) || ((size_t)s32_n >= st_cap))
    {
        CAM_LOG("mgr_cfg: value too long (max %u): %.24s", (uint32_t)st_cap - 1u,
                str_val);
        return -1;
    }

    return 0;
}

/**
 * @brief   Parse a boolean written as 0/1/true/false/on/off
 * @return  0/1, or -1 when the text is not recognised
 */
static int32_t parse_bool(const char *str_val)
{
    if ((0 == strcmp(str_val, "1")) || (0 == strcmp(str_val, "true")) ||
        (0 == strcmp(str_val, "on")))
    {
        return 1;
    }

    if ((0 == strcmp(str_val, "0")) || (0 == strcmp(str_val, "false")) ||
        (0 == strcmp(str_val, "off")))
    {
        return 0;
    }

    return -1;
}

/**
 * @brief   Parse a non-negative integer within [0, u32_max]
 * @return  value, or -1 when invalid
 */
static int32_t parse_u32(const char *str_val, uint32_t u32_max)
{
    char     *pc_end = NULL;
    long      s64_val;
    int32_t   s32_neg = 0;

    /* strtol accepts a leading '-' and would silently wrap; reject it */
    if ('-' == str_val[0])
    {
        s32_neg = 1;
    }

    s64_val = strtol(str_val, &pc_end, 10);
    if ((0 != s32_neg) || (NULL == pc_end) || (pc_end == str_val) ||
        ('\0' != *pc_end))
    {
        return -1;
    }

    if ((s64_val < 0) || ((uint32_t)s64_val > u32_max))
    {
        return -1;
    }

    return (int32_t)s64_val;
}

/**
 * @brief   Apply one key=value pair
 * @return  0 applied; -1 unknown key or invalid value
 */
static int32_t apply_kv(mgr_config_t *pst_cfg, const char *str_key,
                        const char *str_val)
{
    int32_t s32_b;
    int32_t s32_n;

    if (0 == strcmp(str_key, "media_script"))
    {
        return set_str(pst_cfg->ac_media_script,
                       sizeof(pst_cfg->ac_media_script), str_val);
    }

    if (0 == strcmp(str_key, "media_role"))
    {
        return set_str(pst_cfg->ac_media_role,
                       sizeof(pst_cfg->ac_media_role), str_val);
    }

    if (0 == strcmp(str_key, "ota_bin"))
    {
        return set_str(pst_cfg->ac_ota_bin, sizeof(pst_cfg->ac_ota_bin),
                       str_val);
    }

    if (0 == strcmp(str_key, "restart_media"))
    {
        s32_b = parse_bool(str_val);
        if (s32_b < 0)
        {
            CAM_LOG("mgr_cfg: restart_media expects 0/1, got '%s'", str_val);
            return -1;
        }
        pst_cfg->b_restart_media = s32_b;
        return 0;
    }

    if (0 == strcmp(str_key, "stuck_restart_sec"))
    {
        s32_n = parse_u32(str_val, MGR_TIMEOUT_SEC_MAX);
        if (s32_n < 0)
        {
            CAM_LOG("mgr_cfg: stuck_restart_sec out of range: '%s'", str_val);
            return -1;
        }
        pst_cfg->s32_stuck_restart_sec = s32_n;
        return 0;
    }

    if (0 == strcmp(str_key, "confirm"))
    {
        s32_b = parse_bool(str_val);
        if (s32_b < 0)
        {
            CAM_LOG("mgr_cfg: confirm expects 0/1, got '%s'", str_val);
            return -1;
        }
        pst_cfg->b_confirm_enable = s32_b;
        return 0;
    }

    if (0 == strcmp(str_key, "health_sec"))
    {
        s32_n = parse_u32(str_val, MGR_TIMEOUT_SEC_MAX);
        if (s32_n < 0)
        {
            CAM_LOG("mgr_cfg: health_sec out of range: '%s'", str_val);
            return -1;
        }
        pst_cfg->s32_health_sec = s32_n;
        return 0;
    }

    if (0 == strcmp(str_key, "confirm_timeout_sec"))
    {
        s32_n = parse_u32(str_val, MGR_TIMEOUT_SEC_MAX);
        if (s32_n < 0)
        {
            CAM_LOG("mgr_cfg: confirm_timeout_sec out of range: '%s'", str_val);
            return -1;
        }
        pst_cfg->s32_confirm_timeout_sec = s32_n;
        return 0;
    }

    if (0 == strcmp(str_key, "ota_role"))
    {
        return set_str(pst_cfg->ac_ota_role, sizeof(pst_cfg->ac_ota_role),
                       str_val);
    }

    if (0 == strcmp(str_key, "restart_ota"))
    {
        s32_b = parse_bool(str_val);
        if (s32_b < 0)
        {
            CAM_LOG("mgr_cfg: restart_ota expects 0/1, got '%s'", str_val);
            return -1;
        }
        pst_cfg->b_restart_ota = s32_b;
        return 0;
    }

    CAM_LOG("mgr_cfg: unknown key '%s' (line ignored)", str_key);

    return -1;
}

/**
 * @brief   Read the config file, applying recognised keys
 * @return  number of keys applied; -1 when the file cannot be read
 *
 * @note    A missing file is reported but not fatal: defaults are complete.
 */
static int32_t load_file(mgr_config_t *pst_cfg, const char *str_path)
{
    FILE   *pst_file;
    char    ac_line[256];
    int32_t s32_applied = 0;

    pst_file = fopen(str_path, "r");
    if (NULL == pst_file)
    {
        CAM_LOG("mgr_cfg: %s not readable, using defaults", str_path);
        return -1;
    }

    while (NULL != fgets(ac_line, sizeof(ac_line), pst_file))
    {
        char *pc_eq;
        char *pc_val;

        /* strip trailing whitespace so CRLF-edited files work too */
        {
            size_t st_len = strlen(ac_line);

            while ((st_len > 0u) &&
                   ((' ' == ac_line[st_len - 1u]) ||
                    ('\t' == ac_line[st_len - 1u]) ||
                    ('\n' == ac_line[st_len - 1u]) ||
                    ('\r' == ac_line[st_len - 1u])))
            {
                ac_line[--st_len] = '\0';
            }
        }

        if ((0 == ac_line[0]) || ('#' == ac_line[0]))
        {
            continue;
        }

        pc_eq = strchr(ac_line, '=');
        if (NULL == pc_eq)
        {
            CAM_LOG("mgr_cfg: ignoring malformed line: %s", ac_line);
            continue;
        }

        *pc_eq = '\0';
        pc_val = pc_eq + 1;

        if (0 == apply_kv(pst_cfg, ac_line, pc_val))
        {
            s32_applied++;
        }
    }

    (void)fclose(pst_file);

    return s32_applied;
}

/** fill every field with its built-in default */
static void set_defaults(mgr_config_t *pst_cfg)
{
    (void)memset(pst_cfg, 0, sizeof(*pst_cfg));

    (void)snprintf(pst_cfg->ac_media_script, sizeof(pst_cfg->ac_media_script),
                   "%s", MGR_MEDIA_SCRIPT_DEFAULT);
    (void)snprintf(pst_cfg->ac_ota_bin, sizeof(pst_cfg->ac_ota_bin), "%s",
                   MGR_OTA_BIN_DEFAULT);
    (void)snprintf(pst_cfg->ac_media_role, sizeof(pst_cfg->ac_media_role),
                   "%s", MGR_MEDIA_ROLE_DEFAULT);
    (void)snprintf(pst_cfg->ac_ota_role, sizeof(pst_cfg->ac_ota_role),
                   "%s", MGR_OTA_ROLE_DEFAULT);

    pst_cfg->b_restart_media        = 1;
    pst_cfg->s32_stuck_restart_sec  = 0;    /* report only, do not act */
    pst_cfg->b_confirm_enable       = 1;
    pst_cfg->s32_health_sec         = MGR_HEALTH_SEC_DEFAULT;
    pst_cfg->s32_confirm_timeout_sec = MGR_CONFIRM_TIMEOUT_SEC_DEFAULT;

    pst_cfg->b_restart_ota          = 1;

    return;
}

int32_t mgr_config_load(mgr_config_t *pst_cfg, int32_t s32_argc,
                        char *astr_argv[])
{
    const char *str_conf = MGR_CONF_PATH_DEFAULT;
    int32_t     s32_i;

    if ((NULL == pst_cfg) || (NULL == astr_argv) || (s32_argc < 1))
    {
        CAM_LOG("mgr_cfg: invalid argv");
        return MGR_CFG_ERR;
    }

    set_defaults(pst_cfg);

    /* command line first: it may redirect the config file itself */
    for (s32_i = 1; s32_i < s32_argc; s32_i++)
    {
        const char *str_arg = astr_argv[s32_i];

        if ((0 == strcmp(str_arg, "-h")) || (0 == strcmp(str_arg, "--help")))
        {
            return MGR_CFG_HELP;
        }

        if ((0 == strcmp(str_arg, "--conf")) && ((s32_i + 1) < s32_argc))
        {
            str_conf = astr_argv[++s32_i];
            continue;
        }

        CAM_LOG("mgr_cfg: unknown argument '%s'", str_arg);
        return MGR_CFG_ERR;
    }

    (void)load_file(pst_cfg, str_conf);

    if (pst_cfg->s32_health_sec > pst_cfg->s32_confirm_timeout_sec)
    {
        CAM_LOG("mgr_cfg: health_sec (%d) > confirm_timeout_sec (%d); the slot"
                " would never be confirmed",
                pst_cfg->s32_health_sec, pst_cfg->s32_confirm_timeout_sec);
        return MGR_CFG_ERR;
    }

    return MGR_CFG_OK;
}

void mgr_config_print_usage(const char *str_argv0)
{
    printf("usage: %s [--conf <path>]\n", str_argv0);
    printf("\n");
    printf("  default config: %s\n", MGR_CONF_PATH_DEFAULT);
    printf("\n");
    printf("config keys (key=value, '#' starts a comment):\n");
    printf("  media_script=<path>        start script for media_main\n");
    printf("                             (default %s)\n",
           MGR_MEDIA_SCRIPT_DEFAULT);
    printf("  media_role=<name>          heartbeat role to expect (default %s)\n",
           MGR_MEDIA_ROLE_DEFAULT);
    printf("  ota_bin=<path>             ota_main used to confirm (default %s)\n",
           MGR_OTA_BIN_DEFAULT);
    printf("  restart_media=0|1          restart media_main when it exits"
           " (default 1)\n");
    printf("  stuck_restart_sec=<n>      restart if silent for n seconds;"
           " 0 = report only (default 0)\n");
    printf("  confirm=0|1                confirm a fresh slot once healthy"
           " (default 1)\n");
    printf("  health_sec=<n>             stable window before confirm"
           " (default %d)\n", MGR_HEALTH_SEC_DEFAULT);
    printf("  confirm_timeout_sec=<n>    give up confirming after n seconds"
           " (default %d)\n", MGR_CONFIRM_TIMEOUT_SEC_DEFAULT);
    printf("  ota_role=<name>            heartbeat role of ota_main (default"
           " %s)\n", MGR_OTA_ROLE_DEFAULT);
    printf("  restart_ota=0|1            restart ota_main when it exits"
           " (default 1)\n");

    return;
}

void mgr_config_dump(const mgr_config_t *pst_cfg)
{
    if (NULL == pst_cfg)
    {
        return;
    }

    CAM_LOG("mgr_cfg: media_script=%s", pst_cfg->ac_media_script);
    CAM_LOG("mgr_cfg: media_role=%s", pst_cfg->ac_media_role);
    CAM_LOG("mgr_cfg: ota_bin=%s", pst_cfg->ac_ota_bin);
    CAM_LOG("mgr_cfg: restart_media=%d stuck_restart_sec=%d",
            pst_cfg->b_restart_media, pst_cfg->s32_stuck_restart_sec);
    CAM_LOG("mgr_cfg: confirm=%d health_sec=%d confirm_timeout_sec=%d",
            pst_cfg->b_confirm_enable, pst_cfg->s32_health_sec,
            pst_cfg->s32_confirm_timeout_sec);
    CAM_LOG("mgr_cfg: ota_role=%s restart_ota=%d",
            pst_cfg->ac_ota_role, pst_cfg->b_restart_ota);

    return;
}
