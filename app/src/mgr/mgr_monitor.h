/**
 * @file    mgr_monitor.h
 * @brief   Supervises media_main: liveness via SIGCHLD, progress via heartbeat
 * @author  oysh
 * @date    2026-10-16
 *
 * @par What is supervised, and how
 * @code
 *   exit         -> proc_reap()      (SIGCHLD, immediate)
 *   stuck loop   -> heartbeat stale  (bounded by HB_PEER_TIMEOUT_MS)
 * @endcode
 * Only the second one needs the heartbeat: a process can hold every resource
 * it ever acquired while its main loop makes no progress, and nothing in the
 * kernel reports that.
 *
 * @par Restart policy
 * @code
 *   process exited                      -> restart (bounded by rate limiting)
 *   silent but still alive              -> restart only when the operator
 *                                          opts in via stuck_restart_sec
 * @endcode
 * A stalled process is *usually* about to recover; killing it on the first
 * missed beat would turn a hiccup into an outage. Hence the opt-in.
 */

#ifndef MGR_MONITOR_H_
#define MGR_MONITOR_H_

#include <stdint.h>

#include "src/mgr/mgr_config.h"
#include "lib/proc/proc_ctl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** minimum gap between two restarts of the same process */
#define MGR_RESTART_MIN_GAP_MS      5000u

/** consecutive failures before the manager starts warning loudly */
#define MGR_RESTART_WARN_COUNT      3u

/**
 * @brief   Supervision state for one managed process
 */
typedef struct
{
    proc_t   st_proc;
    uint32_t u32_restarts;
    uint32_t u32_crashes;           /**< consecutive quick exits */
    uint64_t u64_last_start_ms;
    int32_t  b_restart_blocked;     /**< rate limit currently holding */
} mgr_slot_t;

/** the manager's full supervision state */
typedef struct
{
    mgr_config_t st_cfg;
    mgr_slot_t   st_media;      /**< the video pipeline */
    mgr_slot_t   st_ota;        /**< the resident upgrade daemon */
} mgr_monitor_t;

/**
 * @brief   Bring up supervision: adopt or start media_main and ota_main
 * @return  0 on success; -1 when media_main cannot be brought up
 *
 * @note    Adoption is tried first. If cam_mgr is restarted while a supervised
 *          process keeps running, starting another one would give two
 *          processes fighting over the camera, or over ota_main's own
 *          single-instance lock.
 *
 * @note    A failure to start ota_main is logged but does not fail the call:
 *          the device still streams video, and losing that is worse than
 *          losing the upgrade daemon.
 */
int32_t mgr_monitor_init(mgr_monitor_t *pst_mon, const mgr_config_t *pst_cfg);

/**
 * @brief   One supervision pass over both slots
 * @return  0, or -1 when the manager can no longer supervise anything
 *
 * @note    Cheap and non-blocking; call once per main-loop tick.
 */
int32_t mgr_monitor_tick(mgr_monitor_t *pst_mon);

/**
 * @brief   Is media_main alive AND making progress?
 * @return  1 healthy; 0 unhealthy
 *
 * @note    This is the exact predicate the OTA confirmation uses: a new
 *          firmware is only declared good once the pipeline actually runs.
 */
int32_t mgr_monitor_media_healthy(const mgr_monitor_t *pst_mon);

/** @brief Release resources held by supervision */
void mgr_monitor_deinit(mgr_monitor_t *pst_mon);

#ifdef __cplusplus
}
#endif

#endif /* MGR_MONITOR_H_ */
