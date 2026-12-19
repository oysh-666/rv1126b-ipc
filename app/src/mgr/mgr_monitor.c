/**
 * @file    mgr_monitor.c
 * @brief   Supervision implementation
 * @author  oysh
 * @date    2026-10-16
 * See mgr_monitor.h.
 */

#include "src/mgr/mgr_monitor.h"

#include <stdio.h>
#include <string.h>
#include <signal.h>

#include "lib/log/cam_log.h"
#include "lib/ipc/hb.h"

/** how a slot is judged this tick */
typedef enum
{
    SLOT_HEALTHY = 0,
    SLOT_EXITED,
    SLOT_STUCK,
} slot_verdict_t;

/**
 * @brief   Start one slot from its configured path
 * @param   str_path  script (media_main) or binary (ota_main)
 * @param   str_role  heartbeat role, also used as the process name in logs
 * @return  0 on success; -1 on failure
 */
static int32_t slot_start(mgr_slot_t *pst_slot, const char *str_path,
                          const char *str_role)
{
    char *astr_argv[2];

    astr_argv[0] = (char *)str_path;
    astr_argv[1] = NULL;

    if (0 != proc_start(&pst_slot->st_proc, str_role, astr_argv))
    {
        return -1;
    }

    pst_slot->u64_last_start_ms = hb_mono_ms();

    return 0;
}

/**
 * @brief   Classify a slot's current condition
 * @param   str_role  heartbeat role this slot publishes under
 *
 * @note    Order matters: an exited process must be reported as EXITED even if
 *          its last heartbeat is also stale, otherwise the manager would take
 *          the "stuck" path (which may be disabled) and never restart it.
 */
static slot_verdict_t slot_verdict(const mgr_slot_t *pst_slot,
                                   const char *str_role)
{
    const hb_peer_t *pst_peer;

    if (0 == proc_alive(&pst_slot->st_proc))
    {
        return SLOT_EXITED;
    }

    pst_peer = hb_sub_find(str_role);
    if (NULL == pst_peer)
    {
        /* alive but has never beaten: still starting up */
        return SLOT_HEALTHY;
    }

    if (HB_STATE_STALE == pst_peer->e_state)
    {
        return SLOT_STUCK;
    }

    return SLOT_HEALTHY;
}

/**
 * @brief   (Re)start one slot, respecting the rate limit
 * @return  0 restarted; 1 blocked by rate limit; -1 start failed
 */
static int32_t slot_restart(mgr_slot_t *pst_slot, const char *str_path,
                            const char *str_role, const char *str_reason)
{
    uint64_t u64_now = hb_mono_ms();

    /* a crash loop must not become a fork bomb */
    if ((0u != pst_slot->u64_last_start_ms) &&
        ((u64_now - pst_slot->u64_last_start_ms) < MGR_RESTART_MIN_GAP_MS))
    {
        if (0 == pst_slot->b_restart_blocked)
        {
            pst_slot->b_restart_blocked = 1;
            CAM_LOG("mgr: restart of %s throttled (%s)",
                    pst_slot->st_proc.ac_name, str_reason);
        }
        return 1;
    }

    pst_slot->b_restart_blocked = 0;

    /* make sure nothing is left behind before taking the name over again */
    (void)proc_signal(&pst_slot->st_proc, SIGKILL);

    CAM_LOG("mgr: restarting %s (%s, attempt %u)", pst_slot->st_proc.ac_name,
            str_reason, pst_slot->u32_restarts + 1u);

    if (0 != slot_start(pst_slot, str_path, str_role))
    {
        pst_slot->u32_crashes++;
        CAM_LOG_NOTICE("mgr: * failed to start %s", pst_slot->st_proc.ac_name);
        return -1;
    }

    pst_slot->u32_restarts++;

    if (pst_slot->u32_restarts >= MGR_RESTART_WARN_COUNT)
    {
        CAM_LOG_NOTICE("mgr: * %s has been restarted %u times -- check the device",
                pst_slot->st_proc.ac_name, pst_slot->u32_restarts);
    }

    return 0;
}

/**
 * @brief   Adopt an existing instance or start a new one
 * @return  0 on success; -1 when the slot cannot be brought up
 *
 * @note    Adoption comes first. If cam_mgr is restarted while the process keeps
 *          running, starting another one would give two instances fighting over
 *          the camera (or over ota_main's own single-instance lock).
 */
static int32_t slot_init(mgr_slot_t *pst_slot, const char *str_path,
                         const char *str_role, const char *str_kind)
{
    int32_t s32_pid = proc_find(str_role);

    if (s32_pid > 0)
    {
        proc_adopt(&pst_slot->st_proc, str_role, s32_pid);
        return 0;
    }

    if (0 != slot_start(pst_slot, str_path, str_role))
    {
        CAM_LOG_NOTICE("mgr: * cannot start %s (%s)", str_kind, str_path);
        return -1;
    }

    return 0;
}

/**
 * @brief   One supervision pass over a single slot
 * @param   b_restart_on_exit  the per-slot policy for "it died"
 */
static void slot_tick(mgr_monitor_t *pst_mon, mgr_slot_t *pst_slot,
                      const char *str_path, const char *str_role,
                      int32_t b_restart_on_exit)
{
    slot_verdict_t e_verdict;

    /* zero-latency death path: collect the child without blocking */
    (void)proc_reap(&pst_slot->st_proc);

    e_verdict = slot_verdict(pst_slot, str_role);

    if (SLOT_EXITED == e_verdict)
    {
        if (0 == b_restart_on_exit)
        {
            /* still announce the death, just do not act on it */
            if (0 == pst_slot->b_restart_blocked)
            {
                pst_slot->b_restart_blocked = 1;
                CAM_LOG_NOTICE("mgr: * %s exited and restart is disabled for it",
                        pst_slot->st_proc.ac_name);
            }
            return;
        }

        (void)slot_restart(pst_slot, str_path, str_role, "exited");
        return;
    }

    if (SLOT_STUCK == e_verdict)
    {
        const hb_peer_t *pst_peer;
        uint64_t         u64_silent;

        if (0 == pst_mon->st_cfg.s32_stuck_restart_sec)
        {
            /* policy: report only. The heartbeat already logged the details. */
            return;
        }

        pst_peer = hb_sub_find(str_role);
        if (NULL == pst_peer)
        {
            return;
        }

        u64_silent = hb_mono_ms() - pst_peer->u64_last_ms;
        if (u64_silent >=
            ((uint64_t)pst_mon->st_cfg.s32_stuck_restart_sec * 1000u))
        {
            (void)slot_restart(pst_slot, str_path, str_role, "stuck");
        }
    }

    return;
}

int32_t mgr_monitor_init(mgr_monitor_t *pst_mon, const mgr_config_t *pst_cfg)
{
    if ((NULL == pst_mon) || (NULL == pst_cfg))
    {
        CAM_LOG("mgr: monitor_init with null param");
        return -1;
    }

    (void)memset(pst_mon, 0, sizeof(*pst_mon));
    pst_mon->st_cfg = *pst_cfg;

    /* ★ media_main first: it is the product's reason to exist. If the upgrade
     *   daemon cannot be started the device still streams video, so a failure
     *   there is reported but not fatal. */
    if (0 != slot_init(&pst_mon->st_media, pst_cfg->ac_media_script,
                       pst_cfg->ac_media_role, "media_main"))
    {
        return -1;
    }

    if (0 != slot_init(&pst_mon->st_ota, pst_cfg->ac_ota_bin,
                       pst_cfg->ac_ota_role, "ota_main"))
    {
        CAM_LOG_NOTICE("mgr: * upgrade daemon unavailable, continuing without it");
    }

    return 0;
}

int32_t mgr_monitor_tick(mgr_monitor_t *pst_mon)
{
    if (NULL == pst_mon)
    {
        return -1;
    }

    slot_tick(pst_mon, &pst_mon->st_media,
              pst_mon->st_cfg.ac_media_script,
              pst_mon->st_cfg.ac_media_role,
              pst_mon->st_cfg.b_restart_media);

    slot_tick(pst_mon, &pst_mon->st_ota,
              pst_mon->st_cfg.ac_ota_bin,
              pst_mon->st_cfg.ac_ota_role,
              pst_mon->st_cfg.b_restart_ota);

    return 0;
}

int32_t mgr_monitor_media_healthy(const mgr_monitor_t *pst_mon)
{
    const hb_peer_t *pst_peer;

    if (NULL == pst_mon)
    {
        return 0;
    }

    if (0 == proc_alive(&pst_mon->st_media.st_proc))
    {
        return 0;
    }

    pst_peer = hb_sub_find(pst_mon->st_cfg.ac_media_role);
    if (NULL == pst_peer)
    {
        return 0;       /* never heard from: not healthy yet */
    }

    return (HB_STATE_ALIVE == pst_peer->e_state) ? 1 : 0;
}

void mgr_monitor_deinit(mgr_monitor_t *pst_mon)
{
    if (NULL == pst_mon)
    {
        return;
    }

    /* Both supervised processes are deliberately left running: cam_mgr is a
     * supervisor, not an owner. Restarting the manager must not interrupt the
     * video stream, and must not tear down an upgrade in progress. */
    (void)memset(pst_mon, 0, sizeof(*pst_mon));

    return;
}
