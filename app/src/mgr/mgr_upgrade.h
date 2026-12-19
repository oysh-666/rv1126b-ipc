/**
 * @file    mgr_upgrade.h
 * @brief   Slot confirmation: once the firmware proves itself, mark it good
 * @author  oysh
 * @date    2026-10-16
 *
 * @par The gap this closes
 * A/B boot control only reclaims a bad firmware if the slot is left
 * unconfirmed. Nothing on the device was calling ota_main confirm, so a slot
 * stayed "3 tries left" forever -- which means even a perfectly good firmware
 * would eventually be rolled back, and a bad one would be rolled back only by
 * accident of reboots.
 *
 * @par Why the manager confirms instead of the media process
 * "Confirmed" means "the system really works". A process that confirms itself
 * the moment it starts would mark a firmware good even if its pipeline is
 * broken. cam_mgr is an independent observer: it waits until media_main has
 * been alive AND beating steadily, and only then confirms.
 *
 * @par Why it writes misc itself instead of spawning `ota_main confirm`
 * It used to spawn that subcommand. The resident ota_main refuses to start a
 * second instance of itself, so the child exited immediately with code 1, the
 * slot was never confirmed, and a perfectly good firmware was rolled back
 * after three reboots. Writing the flag is a few bytes in misc and this process
 * already links ota_slot.c to read it -- ota_main is not involved.
 *
 * @par Where the upgrade polling went
 * It is no longer here. ota_main is resident and owns its own schedule
 * (ota.conf: poll_sec), so the manager has nothing to sequence: no "run the
 * check after the confirmation" ordering, no boot-check deadline, no state that
 * can be left RUNNING by a wedged child.
 */

#ifndef MGR_UPGRADE_H_
#define MGR_UPGRADE_H_

#include <stdint.h>

#include "src/mgr/mgr_config.h"
#include "lib/proc/proc_ctl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** OTA lifecycle state */
typedef enum
{
    MGR_OTA_IDLE = 0,       /**< nothing to do (slot already confirmed) */
    MGR_OTA_WAIT_HEALTH,    /**< waiting for the stable-health window */
    MGR_OTA_DONE,           /**< confirmed */
    MGR_OTA_GIVEUP,         /**< timed out; let U-Boot roll back */
} mgr_ota_state_t;

/** upgrade side state */
typedef struct
{
    mgr_config_t     st_cfg;
    mgr_ota_state_t  e_state;
    int32_t          b_need_confirm;
    uint64_t         u64_start_ms;  /**< when cam_mgr started watching */
    uint64_t         u64_healthy_ms;/**< when the health window began */
} mgr_upgrade_t;

/**
 * @brief   Decide whether this boot needs a confirmation
 * @return  0 on success (state and b_need_confirm are filled in)
 *
 * @note    Reads the slot state only -- no writes, so a manager restart can
 *          never alter boot control.
 */
int32_t mgr_upgrade_init(mgr_upgrade_t *pst_up, const mgr_config_t *pst_cfg);

/**
 * @brief   Advance the confirmation state machine
 * @param   b_media_healthy  1 when media_main is alive and beating steadily
 * @return  0 on success; -1 on an unrecoverable setup error
 *
 * @note    Non-blocking: the misc write happens inline, no child to collect.
 */
int32_t mgr_upgrade_tick(mgr_upgrade_t *pst_up, int32_t b_media_healthy);

/** @brief Release resources (does not touch the slot state) */
void mgr_upgrade_deinit(mgr_upgrade_t *pst_up);

#ifdef __cplusplus
}
#endif

#endif /* MGR_UPGRADE_H_ */
