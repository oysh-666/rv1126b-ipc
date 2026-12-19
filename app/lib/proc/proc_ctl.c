/**
 * @file    proc_ctl.c
 * @brief   Child-process control implementation
 * @author  oysh
 * @date    2026-10-16
 *
 * See proc_ctl.h. Everything here is plain libc: no shelling out to pidof,
 * pgrep or killall, so behaviour does not depend on which busybox applets the
 * rootfs happens to carry.
 */

#include "lib/proc/proc_ctl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/wait.h>

#include "lib/log/cam_log.h"

/** pid is stored as int32_t; 0 means "no process" */
#define PROC_PID_NONE       0

/** upper bound for the descriptor sweep in the forked child */
#define PROC_FD_SWEEP_MAX   4096

/**
 * @brief   Read the process name from /proc/<pid>/comm
 * @return  0 on success, -1 when the entry does not exist
 *
 * @note    comm is truncated to 15 chars by the kernel, so the caller must
 *          compare with a bounded length (see name_matches).
 */
static int32_t proc_comm_of(int32_t s32_pid, char *str_out, size_t st_cap)
{
    char  ac_path[64];
    FILE *pst_file;

    (void)snprintf(ac_path, sizeof(ac_path), "/proc/%d/comm", s32_pid);

    pst_file = fopen(ac_path, "r");
    if (NULL == pst_file)
    {
        return -1;
    }

    if (NULL == fgets(str_out, (int32_t)st_cap, pst_file))
    {
        (void)fclose(pst_file);
        return -1;
    }
    (void)fclose(pst_file);

    /* strip trailing newline */
    {
        size_t st_len = strlen(str_out);

        while ((st_len > 0u) &&
               (('\n' == str_out[st_len - 1u]) ||
                ('\r' == str_out[st_len - 1u])))
        {
            str_out[--st_len] = '\0';
        }
    }

    return 0;
}

/**
 * @brief   Compare a /proc comm value against a wanted name
 * @return  1 match; 0 no match
 *
 * @note    comm is capped at 15 bytes, so a longer name (e.g. "media_main_v2")
 *          can only be matched on its prefix. We require an exact match up to
 *          the kernel's limit, which is unambiguous for our service names.
 */
static int32_t name_matches(const char *str_comm, const char *str_want)
{
    size_t st_comm = strlen(str_comm);
    size_t st_want = strlen(str_want);

    if (st_comm != st_want)
    {
        return 0;
    }

    return (0 == strcmp(str_comm, str_want)) ? 1 : 0;
}

int32_t proc_find(const char *str_name)
{
    DIR           *pst_dir;
    struct dirent *pst_ent;
    int32_t        s32_self = (int32_t)getpid();

    if (NULL == str_name)
    {
        return PROC_PID_NONE;
    }

    pst_dir = opendir("/proc");
    if (NULL == pst_dir)
    {
        CAM_LOG("proc: opendir(/proc) failed: %s", strerror(errno));
        return PROC_PID_NONE;
    }

    while (NULL != (pst_ent = readdir(pst_dir)))
    {
        char    ac_comm[64];
        int32_t s32_pid;

        /* numeric entries only: that is how the kernel names pids */
        if ((pst_ent->d_name[0] < '0') || (pst_ent->d_name[0] > '9'))
        {
            continue;
        }

        s32_pid = (int32_t)strtol(pst_ent->d_name, NULL, 10);
        if ((PROC_PID_NONE == s32_pid) || (s32_pid == s32_self))
        {
            continue;
        }

        if (0 != proc_comm_of(s32_pid, ac_comm, sizeof(ac_comm)))
        {
            continue;   /* process vanished while we scanned */
        }

        /* ★ name_matches() returns 1 for "this is the process we want".
         *   The check used to be `0 != name_matches(...)`, which skipped the
         *   matches and returned the first process that did NOT match -- so
         *   cam_mgr adopted an arbitrary pid (pid 1 on a normal Linux system)
         *   as media_main and never started the real one. */
        if (1 != name_matches(ac_comm, str_name))
        {
            continue;   /* not the process we are looking for */
        }

        (void)closedir(pst_dir);
        return s32_pid;
    }

    (void)closedir(pst_dir);

    return PROC_PID_NONE;
}

void proc_adopt(proc_t *pst_proc, const char *str_name, int32_t s32_pid)
{
    if ((NULL == pst_proc) || (NULL == str_name))
    {
        return;
    }

    (void)memset(pst_proc, 0, sizeof(*pst_proc));
    (void)snprintf(pst_proc->ac_name, sizeof(pst_proc->ac_name), "%s",
                   str_name);
    pst_proc->s32_pid = s32_pid;
    pst_proc->b_child = 0;

    CAM_LOG("proc: adopted %s (pid=%d)", str_name, s32_pid);

    return;
}

/**
 * @brief   Close every inherited descriptor above stderr
 *
 * @par Why the child must not keep the parent's descriptors
 * fork() duplicates the descriptor table, and execv() only closes the ones
 * marked close-on-exec. cam_mgr therefore handed its own infrastructure to the
 * process it started -- observed on the board as:
 * @code
 *   media_main  fd 4 -> /tmp/cam_mgr.lock (deleted)     <- the lock is held
 *   media_main  fd 5 -> socket:[22134] = @cam_mgr.hb    <- the name stays bound
 * @endcode
 * The socket is the fatal one: an abstract-namespace name stays bound as long
 * as ANY descriptor referring to it is open, so after cam_mgr died its still
 * running child kept the name. Every later cam_mgr then failed with
 * "bind(cam_mgr.hb) failed: Address already in use" and exited -- the
 * supervisor could never restart while its subject was alive.
 *
 * @note    A blind sweep is used instead of iterating /proc/self/fd: the
 *          directory handle itself is one of the descriptors, and closing it
 *          mid-iteration is undefined. Closing a descriptor that is not open
 *          just returns EBADF, so the sweep is safe and costs one loop.
 */
static void close_inherited_fds(void)
{
    long    s64_max = sysconf(_SC_OPEN_MAX);
    int32_t s32_fd;

    if ((s64_max < 0) || (s64_max > PROC_FD_SWEEP_MAX))
    {
        s64_max = PROC_FD_SWEEP_MAX;
    }

    for (s32_fd = (int32_t)STDERR_FILENO + 1; s32_fd < (int32_t)s64_max;
         s32_fd++)
    {
        (void)close(s32_fd);
    }

    return;
}

int32_t proc_start(proc_t *pst_proc, const char *str_name,
                   char *const astr_argv[])
{
    pid_t s32_pid;

    if ((NULL == pst_proc) || (NULL == str_name) ||
        (NULL == astr_argv) || (NULL == astr_argv[0]))
    {
        CAM_LOG("proc: start with bad param");
        return -1;
    }

    s32_pid = fork();
    if (s32_pid < 0)
    {
        CAM_LOG("proc: fork failed: %s", strerror(errno));
        return -1;
    }

    if (0 == s32_pid)
    {
        /* ---- child ---- */
        int32_t s32_devnull;

        /* own session: survives cam_mgr and ignores terminal signals */
        (void)setsid();

        /* stdio to /dev/null; the child logs through cam_log itself */
        s32_devnull = open("/dev/null", O_RDWR);
        if (s32_devnull >= 0)
        {
            (void)dup2(s32_devnull, STDIN_FILENO);
            (void)dup2(s32_devnull, STDOUT_FILENO);
            (void)dup2(s32_devnull, STDERR_FILENO);
            if (s32_devnull > STDERR_FILENO)
            {
                (void)close(s32_devnull);
            }
        }

        /* ★ Nothing of the manager's may outlive the fork: the bound socket
         *   name and the single-instance lock must die with the manager, or
         *   it can never be restarted. See close_inherited_fds(). */
        close_inherited_fds();

        (void)execv(astr_argv[0], astr_argv);

        /* exec failed: nothing useful can be logged through cam_log here
         * (its buffers belong to the parent), so use raw write. */
        (void)dprintf(STDERR_FILENO, "proc: execv(%s) failed: %s\n",
                      astr_argv[0], strerror(errno));
        _exit(127);
    }

    /* ---- parent ---- */
    (void)memset(pst_proc, 0, sizeof(*pst_proc));
    (void)snprintf(pst_proc->ac_name, sizeof(pst_proc->ac_name), "%s",
                   str_name);
    (void)snprintf(pst_proc->ac_path, sizeof(pst_proc->ac_path), "%s",
                   astr_argv[0]);
    pst_proc->s32_pid = (int32_t)s32_pid;
    pst_proc->b_child = 1;

    CAM_LOG("proc: started %s (pid=%d, %s)", str_name, (int32_t)s32_pid,
            astr_argv[0]);

    return 0;
}

int32_t proc_reap(proc_t *pst_proc)
{
    int32_t s32_status = 0;
    pid_t   s32_got;

    if ((NULL == pst_proc) || (PROC_PID_NONE == pst_proc->s32_pid))
    {
        return 0;
    }

    if (0 == pst_proc->b_child)
    {
        return 0;   /* adopted: no exit status is available to us */
    }

    s32_got = waitpid((pid_t)pst_proc->s32_pid, &s32_status, WNOHANG);
    if (0 == s32_got)
    {
        return 0;   /* still running */
    }

    if (s32_got < 0)
    {
        if (ECHILD == errno)
        {
            /* already reaped elsewhere (e.g. SIGCHLD handler) */
            pst_proc->s32_pid = PROC_PID_NONE;
            return 1;
        }
        CAM_LOG("proc: waitpid(%d) failed: %s", pst_proc->s32_pid,
                strerror(errno));
        return -1;
    }

    /* decode a normal exit or a signal death into one code */
    if (WIFEXITED(s32_status))
    {
        pst_proc->s32_exit_code = WEXITSTATUS(s32_status);
    }
    else if (WIFSIGNALED(s32_status))
    {
        pst_proc->s32_exit_code = 128 + WTERMSIG(s32_status);
    }
    else
    {
        pst_proc->s32_exit_code = -1;
    }

    CAM_LOG("proc: %s exited (pid=%d, code=%d)", pst_proc->ac_name,
            pst_proc->s32_pid, pst_proc->s32_exit_code);

    pst_proc->s32_pid = PROC_PID_NONE;

    return 1;
}

int32_t proc_alive(const proc_t *pst_proc)
{
    if ((NULL == pst_proc) || (PROC_PID_NONE == pst_proc->s32_pid))
    {
        return 0;
    }

    /* signal 0 performs error checking without delivering anything */
    if (0 == kill((pid_t)pst_proc->s32_pid, 0))
    {
        return 1;
    }

    if (ESRCH == errno)
    {
        return 0;       /* no such process */
    }

    /* EPERM would mean it exists but is not ours -- for root-run services
     * that cannot happen, and claiming "alive" is the safer default. */
    return (EPERM == errno) ? 1 : 0;
}

int32_t proc_signal(proc_t *pst_proc, int32_t s32_sig)
{
    if ((NULL == pst_proc) || (PROC_PID_NONE == pst_proc->s32_pid))
    {
        return 0;
    }

    if (0 != kill((pid_t)pst_proc->s32_pid, s32_sig))
    {
        if (ESRCH == errno)
        {
            return 0;   /* already gone: the caller's goal is met */
        }
        CAM_LOG("proc: kill(%d, %d) failed: %s", pst_proc->s32_pid, s32_sig,
                strerror(errno));
        return -1;
    }

    return 0;
}
