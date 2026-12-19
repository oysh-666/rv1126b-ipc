/**
 * @file    ota_config.h
 * @brief   OTA 进程的配置解析（只做"配置文件 → 结构体"，不执行动作）
 * @author  oysh
 * @date    2026-10-16
 *
 * ota_main 只有一种运行方式：常驻轮询。所有行为由 ota.conf 决定，
 * 不存在"换个启动参数就换个模式"的分支 —— 现场只有一个二进制、
 * 一个配置文件，排障时不必先问"你当时是怎么启动的"。
 */

#ifndef OTA_CONFIG_H_
#define OTA_CONFIG_H_

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** URL 字段长度上限 */
#define OTA_CFG_URL_MAX     512u

/**
 * @brief   Result codes of ota_config_load_daemon()
 *
 * @note    OTA_DAEMON_NO_CONF is NOT an error. A device shipped before the
 *          server address was configured must sit quietly and re-check later:
 *          logging a failure every poll would bury the log that matters, and
 *          "no server configured yet" is the normal state during bring-up.
 */
#define OTA_DAEMON_OK       0    /**< url is present and usable */
#define OTA_DAEMON_NO_CONF  1    /**< no file, or no url line yet (quiet) */
#define OTA_DAEMON_ERR    (-1)   /**< the file exists but is malformed */

/** poll interval used when ota.conf has no poll_sec line, in seconds */
#define OTA_POLL_SEC_DEFAULT    10

/** bounds accepted for poll_sec (a 0 would spin, an hour is already useless) */
#define OTA_POLL_SEC_MIN        1
#define OTA_POLL_SEC_MAX        3600

/** daemon view of ota.conf */
typedef struct
{
    char    ac_url[OTA_CFG_URL_MAX];    /**< server base address */
    int32_t s32_poll_sec;               /**< how often to ask for the version */
} ota_daemon_cfg_t;

/**
 * @brief   Read ota.conf for the resident upgrade loop
 * @return  OTA_DAEMON_OK / OTA_DAEMON_NO_CONF / OTA_DAEMON_ERR
 *
 * @note    Re-read on every poll on purpose: the address can be corrected on a
 *          deployed device without restarting the process, and the first poll
 *          after provisioning picks it up immediately.
 */
int32_t ota_config_load_daemon(ota_daemon_cfg_t *pst_cfg);

#ifdef __cplusplus
}
#endif

#endif /* OTA_CONFIG_H_ */
