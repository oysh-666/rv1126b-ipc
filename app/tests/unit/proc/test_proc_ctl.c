/**
 * @file    test_proc_ctl.c
 * @brief   Process control unit tests (run on the development host)
 * @author  oysh
 * @date    2026-10-16
 *
 * @par What these tests pin down
 * @code
 *   1. proc_find() returns the pid of the process that has that comm, and
 *      only that process
 *   2. proc_find() returns 0 for a name nobody has -- it must not fall back
 *      to "some process"
 *   3. two processes with different comms are told apart
 *   4. proc_find() never returns cam_mgr's own pid (that would make the
 *      supervisor believe it is the thing it supervises)
 *   5. adopt -> alive
 *   6. start -> reap: exit status, and signal deaths as 128+signal
 *   7. signal -> the process actually stops
 *   8. ★ the child does NOT inherit the parent's descriptors
 * @endcode
 *
 * @par Why (1) and (2) exist as a pair
 * A lookup that is inverted still "works" for the empty case and still returns
 * *a* pid for the positive case, so only asserting one of the two hides it.
 * Both directions are checked, which is what caught the real defect:
 * `name_matches()` returns 1 for a match, and the caller skipped when the
 * result was non-zero -- so cam_mgr adopted an arbitrary pid (pid 1) as
 * media_main and never started the real process.
 *
 * @par Why (8) is a separate test
 * proc_start() forks from the manager, and fork copies the descriptor table
 * while execv() only closes close-on-exec entries. On the board the started
 * media_main was found holding the manager's bound abstract socket, which kept
 * the name reserved after the manager died -- so every restarted cam_mgr exited
 * with "bind failed: Address already in use" and the supervisor could never come
 * back. Test 8 recreates exactly that: bind a name, start a child, then try to
 * bind the SAME name again. Before the fix the second bind fails.
 *
 * @par How a process with a chosen comm is created
 * fork + prctl(PR_SET_NAME). Comm is what /proc/<pid>/comm reports and what
 * proc_find() compares, so this reproduces the real lookup path without
 * needing a binary per name.
 */

#include "lib/proc/proc_ctl.h"

#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "lib/log/cam_log.h"

static int32_t g_s32_pass = 0;
static int32_t g_s32_fail = 0;

#define CHECK(cond, ...)                                                      \
    do                                                                        \
    {                                                                         \
        if (cond)                                                             \
        {                                                                     \
            g_s32_pass++;                                                     \
        }                                                                     \
        else                                                                  \
        {                                                                     \
            g_s32_fail++;                                                     \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__);                     \
            printf(__VA_ARGS__);                                              \
            printf("\n");                                                     \
        }                                                                     \
    } while (0)

/** comm is capped at 15 characters by the kernel; keep these short */
static const char *const NAME_A = "ut_procfind_a";
static const char *const NAME_B = "ut_procfind_b";

/**
 * @brief   Fork a process whose comm is `str_name`, then park it
 * @return  pid of the child, or -1
 */
static int32_t spawn_named(const char *str_name)
{
    pid_t s32_pid = fork();

    if (0 > s32_pid)
    {
        return -1;
    }

    if (0 == s32_pid)
    {
        (void)prctl(PR_SET_NAME, str_name, 0, 0, 0);

        for (;;)
        {
            (void)pause();
        }
    }

    return (int32_t)s32_pid;
}

/** Wait (bounded) until proc_find() reports `s32_expect` for this name */
static int32_t find_wait(const char *str_name, int32_t s32_expect)
{
    int32_t s32_i;

    for (s32_i = 0; s32_i < 200; s32_i++)
    {
        if (s32_expect == proc_find(str_name))
        {
            return s32_expect;
        }
        (void)usleep(5000u);
    }

    return proc_find(str_name);
}

/** Bounded wait for a child to be reaped; returns the proc_reap() result */
static int32_t reap_wait(proc_t *pst_proc)
{
    int32_t s32_i;
    int32_t s32_rc = 0;

    for (s32_i = 0; s32_i < 200; s32_i++)
    {
        s32_rc = proc_reap(pst_proc);
        if (1 == s32_rc)
        {
            return 1;
        }
        (void)usleep(5000u);
    }

    return s32_rc;
}

static void kill_and_reap(int32_t s32_pid)
{
    if (0 < s32_pid)
    {
        (void)kill((pid_t)s32_pid, SIGKILL);
        (void)waitpid((pid_t)s32_pid, NULL, 0);
    }

    return;
}

/* ================================================================
 * 1..4. proc_find(): exact, negative, discriminating, never self
 * ================================================================ */

static void test_find(void)
{
    int32_t s32_pid_a;
    int32_t s32_pid_b;

    printf("\n--- 1. proc_find: finds the process, and only it ---\n");

    s32_pid_a = spawn_named(NAME_A);
    s32_pid_b = spawn_named(NAME_B);

    CHECK(0 < s32_pid_a, "child A forked (pid=%d)", s32_pid_a);
    CHECK(0 < s32_pid_b, "child B forked (pid=%d)", s32_pid_b);

    /* ---- positive: the pid must be the one we created ---- */
    CHECK(s32_pid_a == find_wait(NAME_A, s32_pid_a),
          "proc_find(%s) == %d (got %d)", NAME_A, s32_pid_a,
          proc_find(NAME_A));
    CHECK(s32_pid_b == find_wait(NAME_B, s32_pid_b),
          "proc_find(%s) == %d (got %d)", NAME_B, s32_pid_b,
          proc_find(NAME_B));

    /* ---- discriminating: the two names must not resolve to one process ---- */
    CHECK(proc_find(NAME_A) != proc_find(NAME_B),
          "two different comms -> two different pids");

    /* ---- negative: nobody has this name, so there is no pid to report ----
     * A lookup that returns "some process" here is exactly the inverted-match
     * defect, and it is what makes cam_mgr adopt pid 1. */
    CHECK(0 == proc_find("ut_nobody_xyz"),
          "unknown name -> 0 (got %d)", proc_find("ut_nobody_xyz"));

    /* ---- never ourselves: the supervisor is not its own subject ---- */
    CHECK((int32_t)getpid() != proc_find(NAME_A),
          "proc_find never returns our own pid");

    kill_and_reap(s32_pid_a);
    kill_and_reap(s32_pid_b);

    /* ---- NULL is not a name ---- */
    CHECK(0 == proc_find(NULL), "NULL name -> 0");
}

/* ================================================================
 * 5. Adopt an existing process: monitored, not re-forked
 * ================================================================ */

static void test_adopt(void)
{
    proc_t  st_proc;
    int32_t s32_pid;

    printf("\n--- 2. adopt: alive but not ours to reap ---\n");

    s32_pid = spawn_named(NAME_A);
    CHECK(s32_pid == find_wait(NAME_A, s32_pid), "found the child");

    proc_adopt(&st_proc, NAME_A, s32_pid);

    CHECK(s32_pid == st_proc.s32_pid, "adopted pid recorded");
    CHECK(0 == st_proc.b_child, "adopted process is not a child");
    CHECK(1 == proc_alive(&st_proc), "adopted process reports alive");
    CHECK(0 == proc_reap(&st_proc),
          "reaping an adopted process is a no-op (no status to collect)");

    kill_and_reap(s32_pid);

    CHECK(0 == proc_alive(&st_proc), "gone -> not alive");
}

/* ================================================================
 * 6..7. start -> reap -> signal
 * ================================================================ */

static void test_start_reap(void)
{
    proc_t  st_proc;
    char   *astr_argv[4];

    printf("\n--- 3. start / reap: exit codes ---\n");

    /* ---- normal exit ---- */
    astr_argv[0] = (char *)"/bin/sh";
    astr_argv[1] = (char *)"-c";
    astr_argv[2] = (char *)"exit 0";
    astr_argv[3] = NULL;

    CHECK(0 == proc_start(&st_proc, "ut_true", astr_argv), "start ok");
    CHECK(1 == st_proc.b_child, "forked by us -> b_child");
    CHECK(1 == reap_wait(&st_proc), "reaped");
    CHECK(0 == st_proc.s32_exit_code, "exit code 0 (got %d)",
          st_proc.s32_exit_code);
    CHECK(0 == st_proc.s32_pid, "pid cleared after reaping");

    /* ---- non-zero exit must survive the round trip ---- */
    astr_argv[2] = (char *)"exit 7";

    CHECK(0 == proc_start(&st_proc, "ut_seven", astr_argv), "start ok");
    CHECK(1 == reap_wait(&st_proc), "reaped");
    CHECK(7 == st_proc.s32_exit_code, "exit code 7 (got %d)",
          st_proc.s32_exit_code);

    /* ---- death by signal is reported as 128+signal ----
     * cam_mgr logs this to distinguish "crashed" from "was killed"; getting
     * it wrong would make a SIGSEGV look like a clean exit. */
    astr_argv[2] = (char *)"kill -TERM $$";

    CHECK(0 == proc_start(&st_proc, "ut_term", astr_argv), "start ok");
    CHECK(1 == reap_wait(&st_proc), "reaped");
    CHECK((128 + 15) == st_proc.s32_exit_code,
          "SIGTERM -> 143 (got %d)", st_proc.s32_exit_code);

    /* ---- signal the running child ---- */
    astr_argv[2] = (char *)"sleep 30";

    CHECK(0 == proc_start(&st_proc, "ut_signalled", astr_argv), "start ok");
    CHECK(1 == proc_alive(&st_proc), "running");

    CHECK(0 == proc_signal(&st_proc, SIGTERM), "signal sent");
    CHECK(1 == reap_wait(&st_proc), "reaped after the signal");
    CHECK(0 == proc_alive(&st_proc), "no longer alive");

    /* signalling a process that is already gone is not an error */
    CHECK(0 == proc_signal(&st_proc, SIGTERM), "signalling a gone process is ok");
}

/* ================================================================
 * 8. proc_start must not hand the manager's descriptors to the child
 * ================================================================ */

/** Bind a datagram socket to an abstract name; returns fd or -1 */
static int32_t bind_abstract(const char *str_name, char *str_err,
                             size_t st_err_cap)
{
    struct sockaddr_un st_addr;
    int32_t            s32_fd;

    s32_fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (s32_fd < 0)
    {
        (void)snprintf(str_err, st_err_cap, "socket: %s", strerror(errno));
        return -1;
    }

    (void)memset(&st_addr, 0, sizeof(st_addr));
    st_addr.sun_family = AF_UNIX;
    (void)memcpy(&st_addr.sun_path[1], str_name, strlen(str_name));

    if (0 != bind(s32_fd, (struct sockaddr *)&st_addr,
                  (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1u +
                              strlen(str_name))))
    {
        (void)snprintf(str_err, st_err_cap, "bind: %s", strerror(errno));
        (void)close(s32_fd);
        return -1;
    }

    return s32_fd;
}

/**
 * @brief   Wait until the child has exec'd into `str_comm`
 * @return  1 exec'd; 0 timed out
 *
 * @note    The fd checks below must run after execv, not after fork: between
 *          the two the child still holds the parent's descriptor table, so a
 *          scan there reports a leak that is already being cleaned up -- and on
 *          a broken build the same race would hide the real leak.
 */
static int32_t wait_child_exec(int32_t s32_pid, const char *str_comm)
{
    char    ac_path[64];
    int32_t s32_i;

    (void)snprintf(ac_path, sizeof(ac_path), "/proc/%d/comm", s32_pid);

    for (s32_i = 0; s32_i < 400; s32_i++)
    {
        FILE *pst_file = fopen(ac_path, "r");
        char  ac_line[64];

        if (NULL != pst_file)
        {
            if (NULL != fgets(ac_line, sizeof(ac_line), pst_file))
            {
                ac_line[strcspn(ac_line, "\r\n")] = '\0';
                (void)fclose(pst_file);

                if (0 == strcmp(ac_line, str_comm))
                {
                    return 1;
                }
            }
            else
            {
                (void)fclose(pst_file);
            }
        }

        (void)usleep(5000u);
    }

    return 0;
}

static void test_no_fd_leak(void)
{
    static const char *const NAME = "ut_fdleak";
    proc_t  st_proc;
    char   *astr_argv[3];
    char    ac_err[128];
    int32_t s32_first;
    int32_t s32_second;

    printf("\n--- 4. the started child does not inherit our descriptors ---\n");

    /* the manager's own descriptor, bound before forking */
    ac_err[0] = '\0';
    s32_first = bind_abstract(NAME, ac_err, sizeof(ac_err));
    CHECK(0 <= s32_first, "parent bound @%s (%s)", NAME, ac_err);

    astr_argv[0] = (char *)"/bin/sleep";
    astr_argv[1] = (char *)"30";
    astr_argv[2] = NULL;

    CHECK(0 == proc_start(&st_proc, "ut_fdleak_child", astr_argv),
          "child started");
    CHECK(1 == proc_alive(&st_proc), "child is running");

    /* ★ wait for execv: the checks below are only meaningful afterwards */
    CHECK(1 == wait_child_exec(st_proc.s32_pid, "sleep"),
          "child reached exec (comm=sleep)");

    /* ★ The parent must release ITS OWN socket first, otherwise the second
     *   bind would collide with the parent rather than with the child. */
    if (0 <= s32_first)
    {
        (void)close(s32_first);
        s32_first = -1;
    }

    /* ★ The symptom, reproduced: if the child kept the bound socket, the name
     *   is still reserved and this second bind fails with EADDRINUSE. */
    ac_err[0] = '\0';
    s32_second = bind_abstract(NAME, ac_err, sizeof(ac_err));

    CHECK(0 <= s32_second, "the name is free again -> child closed it (%s)",
          ac_err);

    /* the child must not hold the lock/log descriptors either; a sleep binary
     * opens nothing, so anything above stderr is a leak */
    {
        char    ac_path[64];
        int32_t s32_n = 0;
        int32_t s32_i;

        for (s32_i = 3; s32_i < 64; s32_i++)
        {
            (void)snprintf(ac_path, sizeof(ac_path), "/proc/%d/fd/%d",
                           st_proc.s32_pid, s32_i);
            if (0 == access(ac_path, F_OK))
            {
                s32_n++;
            }
        }

        CHECK(0 == s32_n, "child holds no descriptor above stderr (got %d)",
              s32_n);

        /* name whatever was leaked, so a failure is actionable */
        for (s32_i = 3; s32_i < 64; s32_i++)
        {
            char ac_target[128];

            (void)snprintf(ac_path, sizeof(ac_path), "/proc/%d/fd/%d",
                           st_proc.s32_pid, s32_i);
            if (0 > readlink(ac_path, ac_target, sizeof(ac_target) - 1u))
            {
                continue;
            }
            ac_target[sizeof(ac_target) - 1u] = '\0';
            printf("       leaked fd %d -> %s\n", s32_i, ac_target);
        }
    }

    if (0 <= s32_second)
    {
        (void)close(s32_second);
    }
    if (0 <= s32_first)
    {
        (void)close(s32_first);
    }


    (void)proc_signal(&st_proc, SIGKILL);
    (void)reap_wait(&st_proc);
}

/* ================================================================ */

int main(void)
{
    printf("================================================\n");
    printf("  proc_ctl: lookup / adopt / start / reap tests\n");
    printf("================================================\n");

    cam_log_init("ut_proc");

    test_find();
    test_adopt();
    test_start_reap();
    test_no_fd_leak();

    printf("\n================================================\n");

    if (0 == g_s32_fail)
    {
        printf("  PASS: all %d assertions\n", g_s32_pass);
    }
    else
    {
        printf("  FAIL: %d failed, %d passed\n", g_s32_fail, g_s32_pass);
    }

    printf("================================================\n");

    return (0 == g_s32_fail) ? 0 : 1;
}
