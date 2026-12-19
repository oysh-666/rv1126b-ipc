/**
 * @file    mgr_main.c
 * @brief   cam_mgr entry point -- process management only, no business logic
 * @author  oysh
 * @date    2026-10-16
 *
 * @par What this file is allowed to contain
 * @code
 *   1. logging setup
 *   2. single-instance guard
 *   3. the main loop: schedule the two subsystems and keep the process alive
 * @endcode
 * All real work lives in mgr_config / mgr_monitor / mgr_upgrade. This mirrors
 * the discipline of ota_main.c, where the entry file never implements a
 * feature either.
 *
 * @par Why cam_mgr is a separate process
 * @code
 *   - it must outlive media_main (it is the component that restarts it)
 *   - it must survive an OTA restart, otherwise the slot would be left
 *     unconfirmed across the one boot that actually needs confirming
 *   - a supervisor that shares an address space with its subject cannot
 *     report on a crash: it dies with it
 * @endcode
 *
 * @par Usage
 * @code
 *   cam_mgr [--conf <path>]      see mgr_config_print_usage()
 * @endcode
 */

#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>

#include "lib/log/cam_log.h"
#include "lib/ipc/hb.h"
#include "src/mgr/mgr_config.h"
#include "src/mgr/mgr_monitor.h"
#include "src/mgr/mgr_upgrade.h"

/** supervisor tick: also the heartbeat poll window */
#define MGR_TICK_MS             1000

/** emit a status line every this many ticks (30 s at 1 Hz) */
#define MGR_STATUS_EVERY_TICKS  30

/** single-instance lock (tmpfs: disappears on reboot, nothing to clean) */
#define MGR_LOCK_PATH           "/tmp/cam_mgr.lock"

/** minimal global state: a signal handler cannot reach locals */
static volatile sig_atomic_t gs_s32_running = 1;

static void on_signal(int32_t s32_sig)
{
    (void)s32_sig;
    gs_s32_running = 0;

    return;
}

/**
 * @brief   Take an exclusive lock so two managers cannot supervise at once
 * @return  0 acquired; -1 another instance holds it
 *
 * @note    The fd is intentionally left open: closing it would release the
 *          lock while the process is still running.
 */
static int32_t lock_single_instance(void)
{
    /* O_CLOEXEC: the lock belongs to this process. If a started child
     * inherited it, the child would keep holding the lock after the manager
     * dies and every restart would report "another cam_mgr is running". */
    int32_t s32_fd = open(MGR_LOCK_PATH, O_CREAT | O_RDWR | O_CLOEXEC, 0644);

    if (s32_fd < 0)
    {
        CAM_LOG("mgr: cannot create %s, guard disabled", MGR_LOCK_PATH);
        return 0;
    }

    if (0 != flock(s32_fd, LOCK_EX | LOCK_NB))
    {
        CAM_LOG("mgr: another cam_mgr is already running, exit");
        (void)close(s32_fd);
        return -1;
    }

    return 0;
}

/**
 * @brief   Report the periodic supervisor status
 *
 * @note    Kept to one line per interval: the heartbeat already logs every
 *          state change, so this is a liveness trace, not a log spammer.
 */
static void log_status(const mgr_monitor_t *pst_mon, const mgr_upgrade_t *pst_up)
{
    const hb_peer_t *pst_media;
    const hb_peer_t *pst_ota;

    pst_media = hb_sub_find(pst_mon->st_cfg.ac_media_role);
    pst_ota   = hb_sub_find(pst_mon->st_cfg.ac_ota_role);

    CAM_LOG("mgr: status %s pid=%d restarts=%u beats=%u | %s pid=%d"
            " restarts=%u beats=%u | confirm=%d",
            pst_mon->st_cfg.ac_media_role,
            pst_mon->st_media.st_proc.s32_pid,
            pst_mon->st_media.u32_restarts,
            (NULL != pst_media) ? pst_media->u32_beats : 0u,
            pst_mon->st_cfg.ac_ota_role,
            pst_mon->st_ota.st_proc.s32_pid,
            pst_mon->st_ota.u32_restarts,
            (NULL != pst_ota) ? pst_ota->u32_beats : 0u,
            (int32_t)pst_up->e_state);

    return;
}

int main(int32_t s32_argc, char *astr_argv[])
{
    mgr_config_t  st_cfg;
    mgr_monitor_t st_mon;
    mgr_upgrade_t st_up;
    uint32_t      u32_tick = 0u;
    int32_t       s32_ret;
    int32_t       s32_exit = 1;

    cam_log_init("cam_mgr");
    cam_log_capture_stdio();

    if (0 != lock_single_instance())
    {
        return 1;
    }

    s32_ret = mgr_config_load(&st_cfg, s32_argc, astr_argv);
    if (MGR_CFG_HELP == s32_ret)
    {
        mgr_config_print_usage(astr_argv[0]);
        return 0;
    }
    if (MGR_CFG_OK != s32_ret)
    {
        mgr_config_print_usage(astr_argv[0]);
        return 1;
    }
    mgr_config_dump(&st_cfg);

    if (0 != hb_sub_open())
    {
        CAM_LOG_NOTICE("mgr: * heartbeat subscriber failed to start");
        goto on_exit;
    }

    if (0 != mgr_monitor_init(&st_mon, &st_cfg))
    {
        CAM_LOG_NOTICE("mgr: * supervision could not start");
        goto on_exit;
    }

    if (0 != mgr_upgrade_init(&st_up, &st_cfg))
    {
        CAM_LOG_NOTICE("mgr: * OTA state could not be evaluated");
        goto on_exit;
    }

    (void)signal(SIGINT, on_signal);
    (void)signal(SIGTERM, on_signal);

    /* reap children promptly; the loop polls waitpid as well */
    (void)signal(SIGCHLD, SIG_DFL);

    CAM_LOG("mgr: running (tick=%d ms)", MGR_TICK_MS);

    while (0 != gs_s32_running)
    {
        int32_t b_healthy;

        /* blocks up to one tick: this both collects beats and paces the loop */
        (void)hb_sub_poll(MGR_TICK_MS);

        (void)mgr_monitor_tick(&st_mon);

        b_healthy = mgr_monitor_media_healthy(&st_mon);
        (void)mgr_upgrade_tick(&st_up, b_healthy);

        u32_tick++;
        if (0u == (u32_tick % MGR_STATUS_EVERY_TICKS))
        {
            log_status(&st_mon, &st_up);
        }
    }

    s32_exit = 0;

on_exit:
    mgr_upgrade_deinit(&st_up);
    mgr_monitor_deinit(&st_mon);
    hb_sub_close();

    CAM_LOG("mgr: exit, code=%d", s32_exit);

    return s32_exit;
}
