/**
 * @file    proc_ctl.h
 * @brief   Minimal child-process control: start, adopt, probe, stop, reap
 * @author  oysh
 * @date    2026-10-16
 *
 * @par Two independent liveness channels
 * @code
 *   1. SIGCHLD + proc_reap()  -> a child cam_mgr forked dies: known at once
 *   2. probe + heartbeat      -> covers adopted processes AND the case where
 *                                the process is alive but its loop is stuck
 * @endcode
 * Neither alone is sufficient: (1) cannot see a process that was not forked by
 * us, and (2) is bounded by a timeout.
 *
 * @par Why adoption exists
 * cam_mgr may be restarted while media_main keeps running. Without adoption
 * the new manager would start a SECOND media_main -- two processes fighting
 * over the camera and the RTSP port. So on startup the manager probes for an
 * existing instance and adopts it instead of spawning a new one.
 */

#ifndef PROC_CTL_H_
#define PROC_CTL_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** argv/name bounds */
#define PROC_NAME_MAX       32u
#define PROC_PATH_MAX       128u
#define PROC_ARGV_MAX       8u

/**
 * @brief   A process cam_mgr is responsible for
 * @note    `b_child` distinguishes "we forked it" (waitpid works, exit status
 *          is ours to collect) from "we adopted it" (only signals/probes).
 */
typedef struct
{
    char    ac_name[PROC_NAME_MAX];     /**< for logs, e.g. "media_main" */
    int32_t s32_pid;                    /**< 0 = not running */
    int32_t b_child;                    /**< 1 = forked by us */
    int32_t s32_exit_code;              /**< valid after a child exits */
    char    ac_path[PROC_PATH_MAX];     /**< argv[0] used to (re)start it */
} proc_t;

/**
 * @brief   Probe for an already-running instance with this name
 * @return  pid, or 0 when not running
 *
 * @note    Scans /proc (not the `pidof` helper) so no external binary is
 *          needed -- /userdata/media_main is a plain exec'd binary, but
 *          staying independent of busybox applets keeps this portable.
 */
int32_t proc_find(const char *str_name);

/**
 * @brief   Adopt an existing process so it is monitored but not re-forked
 */
void proc_adopt(proc_t *pst_proc, const char *str_name, int32_t s32_pid);

/**
 * @brief   Fork + exec a program in the background
 * @param   pst_proc     process handle
 * @param   str_name     name used for logs and lookups
 * @param   astr_argv    NULL-terminated argv; argv[0] is the program path
 * @return  0 on success (pst_proc->s32_pid holds the child), -1 on failure
 *
 * @note    The child gets its own session (setsid) and /dev/null on stdio,
 *          so it survives cam_mgr and cannot hold the manager's terminal.
 */
int32_t proc_start(proc_t *pst_proc, const char *str_name,
                   char *const astr_argv[]);

/**
 * @brief   Collect an exited child without blocking
 * @return  1 = the process just exited (pid cleared, exit code recorded)
 *          0 = still running or adopted-and-running
 *          -1 = error
 *
 * @note    Call this from the main loop; it is the zero-latency death path.
 */
int32_t proc_reap(proc_t *pst_proc);

/**
 * @brief   Is the process currently alive?
 * @return  1 alive; 0 not alive
 *
 * @note    Uses kill(pid, 0), which also validates reachability/permission.
 *          pid reuse is theoretically possible but requires ~32k forks within
 *          the manager's reaction time; the heartbeat covers that window.
 */
int32_t proc_alive(const proc_t *pst_proc);

/**
 * @brief   Send a signal to the managed process
 * @return  0 sent (or already gone); -1 failed
 */
int32_t proc_signal(proc_t *pst_proc, int32_t s32_sig);

#ifdef __cplusplus
}
#endif

#endif /* PROC_CTL_H_ */
