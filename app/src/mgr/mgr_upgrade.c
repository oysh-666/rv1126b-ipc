/**
 * @file    mgr_upgrade.c
 * @brief   Slot confirmation implementation
 * @author  oysh
 * @date    2026-10-16
 * See mgr_upgrade.h.
 */

#include "src/mgr/mgr_upgrade.h"

#include <stdio.h>
#include <string.h>
#include <signal.h>

#include "lib/log/cam_log.h"
#include "lib/ipc/hb.h"
#include "lib/ota/ota_slot.h"

/**
 * @brief   Ask the A/B metadata whether the running slot still needs confirming
 * @return  1 needs confirmation; 0 already confirmed / unreadable
 *
 * @note    An unreadable slot state is treated as "no confirmation needed" on
 *          purpose: cam_mgr must not be the component that decides the slot is
 *          broken. ota_main reports that clearly enough on its own.
 */
static int32_t slot_needs_confirm(void)
{
    int32_t s32_slot = ota_slot_get_current();
    int32_t s32_ok;

    if ((OTA_SLOT_A != s32_slot) && (OTA_SLOT_B != s32_slot))
    {
        CAM_LOG("mgr_ota: cannot read the current slot, skipping confirm");
        return 0;
    }

    s32_ok = ota_slot_is_successful((char)s32_slot);
    if (s32_ok < 0)
    {
        CAM_LOG("mgr_ota: cannot read the successful flag, skipping confirm");
        return 0;
    }

    return (0 == s32_ok) ? 1 : 0;
}

/**
 * @brief   Mark the running slot as successfully booted
 * @return  0 written; -1 failed
 *
 * @note    Done here rather than by spawning `ota_main confirm`: the slot
 *          server would start a second ota_main, which the resident instance's
 *          single-instance check refuses -- so the slot never got confirmed and
 *          a working firmware was rolled back after three reboots. Writing the
 *          flag is a few bytes into misc, and this process already owns
 *          ota_slot.c for reading it.
 */
static int32_t mark_slot_successful(mgr_upgrade_t *pst_up)
{
    int32_t s32_slot = ota_slot_get_current();

    if ((OTA_SLOT_A != s32_slot) && (OTA_SLOT_B != s32_slot))
    {
        CAM_LOG_NOTICE("mgr_ota: * cannot read the current slot, confirm skipped");
        return -1;
    }

    if (0 != ota_slot_mark_successful((char)s32_slot))
    {
        CAM_LOG_NOTICE("mgr_ota: * writing the successful flag to misc failed");
        return -1;
    }

    return 0;
}

int32_t mgr_upgrade_init(mgr_upgrade_t *pst_up, const mgr_config_t *pst_cfg)
{
    if ((NULL == pst_up) || (NULL == pst_cfg))
    {
        CAM_LOG("mgr_ota: init with null param");
        return -1;
    }

    (void)memset(pst_up, 0, sizeof(*pst_up));
    pst_up->st_cfg       = *pst_cfg;
    pst_up->u64_start_ms = hb_mono_ms();

    if (0 == pst_cfg->b_confirm_enable)
    {
        pst_up->e_state = MGR_OTA_IDLE;
        CAM_LOG("mgr_ota: confirmation disabled by config");
        return 0;
    }

    pst_up->b_need_confirm = slot_needs_confirm();
    if (0 == pst_up->b_need_confirm)
    {
        pst_up->e_state = MGR_OTA_IDLE;
        CAM_LOG("mgr_ota: slot already confirmed, nothing to do");
        return 0;
    }

    pst_up->e_state = MGR_OTA_WAIT_HEALTH;
    CAM_LOG("mgr_ota: slot unconfirmed; need %d s of healthy operation",
            pst_cfg->s32_health_sec);

    return 0;
}

/**
 * @brief   Handle the WAIT_HEALTH state
 */
static void tick_wait_health(mgr_upgrade_t *pst_up, int32_t b_media_healthy)
{
    uint64_t u64_now = hb_mono_ms();

    if (0 == b_media_healthy)
    {
        /* health is not cumulative: one hiccup restarts the window, so a
         * flapping pipeline can never accumulate its way to a confirmation */
        pst_up->u64_healthy_ms = 0u;
        return;
    }

    if (0u == pst_up->u64_healthy_ms)
    {
        pst_up->u64_healthy_ms = u64_now;
        return;
    }

    if ((u64_now - pst_up->u64_healthy_ms) >=
        ((uint64_t)pst_up->st_cfg.s32_health_sec * 1000u))
    {
        CAM_LOG("mgr_ota: system healthy for %d s, confirming the slot",
                pst_up->st_cfg.s32_health_sec);

        if (0 != mark_slot_successful(pst_up))
        {
            /* Try again next tick: failing to write misc once (a transient
             * I/O error) must not give up the whole window. */
            pst_up->u64_healthy_ms = u64_now;
            return;
        }

        CAM_LOG("mgr_ota: slot confirmed; rollback timer cleared");
        pst_up->e_state = MGR_OTA_DONE;
    }

    return;
}

int32_t mgr_upgrade_tick(mgr_upgrade_t *pst_up, int32_t b_media_healthy)
{
    if (NULL == pst_up)
    {
        return -1;
    }

    if ((MGR_OTA_DONE == pst_up->e_state) ||
        (MGR_OTA_GIVEUP == pst_up->e_state) ||
        (MGR_OTA_IDLE == pst_up->e_state))
    {
        return 0;
    }

    /* the deadline applies to the whole window, not just one stage: a device
     * that never becomes healthy must not keep the slot in limbo forever */
    if ((hb_mono_ms() - pst_up->u64_start_ms) >=
        ((uint64_t)pst_up->st_cfg.s32_confirm_timeout_sec * 1000u))
    {
        CAM_LOG_NOTICE("mgr_ota: * no confirmation within %d s (media healthy=%d);"
                " leaving the slot unconfirmed so U-Boot rolls back",
                pst_up->st_cfg.s32_confirm_timeout_sec, b_media_healthy);
        pst_up->e_state = MGR_OTA_GIVEUP;
        return 0;
    }

    if (MGR_OTA_WAIT_HEALTH == pst_up->e_state)
    {
        tick_wait_health(pst_up, b_media_healthy);
    }
    else
    {
        CAM_LOG("mgr_ota: unexpected state %d", (int32_t)pst_up->e_state);
        pst_up->e_state = MGR_OTA_GIVEUP;
    }

    return 0;
}

void mgr_upgrade_deinit(mgr_upgrade_t *pst_up)
{
    if (NULL == pst_up)
    {
        return;
    }

    (void)memset(pst_up, 0, sizeof(*pst_up));

    return;
}
