/**
 * @file    mgr_config.h
 * @brief   cam_mgr configuration: defaults, config file, command line
 * @author  oysh
 * @date    2026-10-16
 *
 * @par Layering (same discipline as the other two processes)
 * @code
 *   mgr_main.c      process lifecycle: log, singleton, main loop
 *   mgr_config.c    input only:  argv + file -> mgr_config_t
 *   mgr_monitor.c   supervision: heartbeat + restart
 *   mgr_upgrade.c   OTA lifecycle: healthy -> confirm
 * @endcode
 *
 * @par Why a config file and not just argv
 * Values like "how long must media_main stay healthy before the new firmware
 * is confirmed" are site-tunable. Making them editable on the device avoids
 * rebuilding the firmware to adjust a timeout -- the same reason ota.conf
 * exists for the OTA URL.
 */

#ifndef MGR_CONFIG_H_
#define MGR_CONFIG_H_

#include <stdint.h>

#include "lib/ipc/hb.h"
#include "lib/proc/proc_ctl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** result codes returned by mgr_config_load() */
#define MGR_CFG_OK          0       /**< parsed successfully */
#define MGR_CFG_HELP      (-2)      /**< usage requested (-h/--help) */
#define MGR_CFG_ERR       (-1)      /**< invalid input */

/** defaults (overridable from the config file) */
#define MGR_CONF_PATH_DEFAULT   "/userdata/mgr/mgr.conf"

/* ★★ 2026-11-15: 默认路径改为 rootfs。
 *
 *   以前默认指向 /userdata，而 /userdata 刷机时被格式化 ——
 *   于是"烧完固件"这个状态本身就不完整：cam_mgr 起来了，
 *   但它要执行的脚本和 ota_main 都不存在。
 *
 *   现在这两个文件随 cam-app recipe 装进 rootfs（只读、随固件版本走），
 *   设备烧完即用。
 *
 *   开发时想用 /userdata 里的新版覆盖，在 mgr.conf 里写：
 *       media_script=/userdata/mgr/start_media_main.sh
 *       ota_bin=/userdata/ota_main
 *   deploy_board.sh --with-mgr 会自动生成这份覆盖。
 *   ★ 注意 start_media_main.sh 自己还会再优选 /userdata/media_main，
 *     所以覆盖两处才能完整地"跑本地版本"。 */
#define MGR_MEDIA_SCRIPT_DEFAULT "/usr/share/cam/start_media_main.sh"
#define MGR_OTA_BIN_DEFAULT     "/usr/bin/ota_main"
#define MGR_MEDIA_ROLE_DEFAULT  "media_main"
#define MGR_OTA_ROLE_DEFAULT    "ota_main"

/** stable-health window before a fresh slot is confirmed, in seconds */
#define MGR_HEALTH_SEC_DEFAULT  20

/** never wait longer than this to confirm; rollback is the fallback */
#define MGR_CONFIRM_TIMEOUT_SEC_DEFAULT 120

/**
 * Restart interval tolerance for the upgrade_poll knob.
 *
 * @note    There is deliberately no boot-check scheduling here any more: ota_main
 *          is resident and owns its own poll interval (ota.conf: poll_sec). The
 *          manager only has to keep the process alive.
 */
#define MGR_OTA_POLL_SEC_DEFAULT 10

/** upper bounds for sanity checks on file-provided values */
#define MGR_TIMEOUT_SEC_MAX     3600

/**
 * @brief   Effective configuration
 * @note    Every field has a default, so a missing config file is normal
 *          (first boot) rather than an error.
 */
typedef struct
{
    char    ac_media_script[PROC_PATH_MAX];     /**< how to (re)start media_main */
    char    ac_ota_bin[PROC_PATH_MAX];          /**< resident ota_main */
    char    ac_media_role[HB_ROLE_NAME_MAX];    /**< heartbeat role of media_main */
    char    ac_ota_role[HB_ROLE_NAME_MAX];      /**< heartbeat role of ota_main */

    int32_t b_restart_media;                    /**< restart media_main if it dies */
    int32_t b_restart_ota;                      /**< restart ota_main if it dies */
    int32_t s32_stuck_restart_sec;              /**< restart if silent this long;
                                                     0 = only report, never act */

    int32_t b_confirm_enable;                   /**< confirm a fresh slot */
    int32_t s32_health_sec;                     /**< stable window before confirm */
    int32_t s32_confirm_timeout_sec;            /**< give up after this long */
} mgr_config_t;

/**
 * @brief   Parse argv, then overlay the config file, filling defaults
 * @return  MGR_CFG_OK / MGR_CFG_HELP / MGR_CFG_ERR
 *
 * @note    Precedence: built-in defaults < config file < command line.
 */
int32_t mgr_config_load(mgr_config_t *pst_cfg, int32_t s32_argc,
                        char *astr_argv[]);

/** @brief Print usage and the config keys that are understood */
void mgr_config_print_usage(const char *str_argv0);

/**
 * @brief   Log the effective configuration
 * @note    Called once at startup so the log always shows which policy ran.
 */
void mgr_config_dump(const mgr_config_t *pst_cfg);

#ifdef __cplusplus
}
#endif

#endif /* MGR_CONFIG_H_ */
