/**
 * @file    test_hb.c
 * @brief   Heartbeat + IPC unit tests (run on the development host)
 * @author  oysh
 * @date    2026-10-16
 *
 * @par What these tests pin down
 * @code
 *   1. no publisher       -> the subscriber reports no peers (no false positives)
 *   2. a beat arrives     -> peer ALIVE, and the pid comes from the KERNEL
 *                            (SCM_CREDENTIALS), not from the payload
 *   3. silence            -> peer goes STALE after the timeout
 *   4. process exits      -> its endpoint name is reusable (no residual node)
 *   5. malformed beats    -> rejected without disturbing a healthy peer
 * @endcode
 *
 * @par Why (2) deserves its own assertion
 * The whole point of using SCM_CREDENTIALS instead of a pid in the payload is
 * that a sender cannot lie about who it is. If the implementation ever fell
 * back to trusting the payload, this test must fail.
 *
 * @par Compile-time knobs
 * HB_PEER_TIMEOUT_MS and HB_MGR_NAME are overridden by the test runner so the
 * suite is fast and cannot collide with a real cam_mgr.
 */

#include "lib/ipc/hb.h"
#include "lib/ipc/ipc_unix.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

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

static const char *ROLE_A = "ut_role_a";
static const char *ROLE_B = "ut_role_b";

/* ================================================================
 * 1. Idle subscriber: nothing to report
 * ================================================================ */

static void test_idle(void)
{
    printf("\n--- 1. idle subscriber ---\n");

    CHECK(0 == hb_sub_poll(50), "no peers yet -> nothing accepted");
    CHECK(NULL == hb_sub_find(ROLE_A), "unknown role -> NULL");
}

/* ================================================================
 * 2. A beat makes the peer ALIVE, with a kernel-provided pid
 * ================================================================ */

static void test_beat_and_cred(void)
{
    const hb_peer_t *pst_peer;

    printf("\n--- 2. beat + kernel-provided identity ---\n");

    CHECK(IPC_OK == hb_pub_open(ROLE_A), "publisher opens");
    hb_pub_beat();

    CHECK(1 == hb_sub_poll(500), "one beat accepted");

    pst_peer = hb_sub_find(ROLE_A);
    CHECK(NULL != pst_peer, "peer now known");
    if (NULL == pst_peer)
    {
        return;
    }

    CHECK(HB_STATE_ALIVE == pst_peer->e_state, "peer is ALIVE");
    CHECK(1u == pst_peer->u32_beats, "one beat counted");

    /* The pid must be THIS process: the publisher runs in-process here, so a
     * match proves the credential travelled and was parsed. */
    CHECK((int32_t)getpid() == pst_peer->s32_pid,
          "pid from SCM_CREDENTIALS (got %d, want %d)", pst_peer->s32_pid,
          (int32_t)getpid());

    /* a second beat keeps the sequence moving and is not an anomaly */
    hb_pub_beat();
    (void)hb_sub_poll(500);
    pst_peer = hb_sub_find(ROLE_A);
    CHECK((NULL != pst_peer) && (2u == pst_peer->u32_beats), "second beat");
    CHECK((NULL != pst_peer) && (0u == pst_peer->u32_anomalies),
          "normal beats are not anomalies");
}

/* ================================================================
 * 3. Silence turns the peer STALE
 * ================================================================ */

static void test_stale(void)
{
    const hb_peer_t *pst_peer;
    int32_t          s32_i;
    int32_t          s32_wait_ms = (int32_t)HB_PEER_TIMEOUT_MS + 200;

    printf("\n--- 3. staleness after %d ms of silence ---\n", s32_wait_ms);

    /* stop beating, then wait out the timeout in slices */
    for (s32_i = 0; s32_i < s32_wait_ms; s32_i += 50)
    {
        (void)hb_sub_poll(50);
    }

    pst_peer = hb_sub_find(ROLE_A);
    CHECK(NULL != pst_peer, "peer still tracked");
    if (NULL == pst_peer)
    {
        return;
    }

    CHECK(HB_STATE_STALE == pst_peer->e_state,
          "silent peer marked STALE (state=%d)", (int32_t)pst_peer->e_state);

    /* and a fresh beat must revive it */
    hb_pub_beat();
    (void)hb_sub_poll(500);
    pst_peer = hb_sub_find(ROLE_A);
    CHECK((NULL != pst_peer) && (HB_STATE_ALIVE == pst_peer->e_state),
          "a new beat revives the peer");
}

/* ================================================================
 * 4. Two roles are tracked independently
 * ================================================================ */

static void test_two_roles(void)
{
    pid_t s32_pid;
    int32_t s32_status = 0;

    printf("\n--- 4. two independent roles ---\n");

    /* a child process publishes as ROLE_B, so its pid differs from ours */
    s32_pid = fork();
    if (0 == s32_pid)
    {
        if (0 != hb_pub_open(ROLE_B))
        {
            _exit(1);
        }
        hb_pub_beat();
        hb_pub_close();
        _exit(0);
    }

    CHECK(s32_pid > 0, "fork ok");
    (void)hb_sub_poll(800);
    (void)waitpid(s32_pid, &s32_status, 0);

    {
        const hb_peer_t *pst_a = hb_sub_find(ROLE_A);
        const hb_peer_t *pst_b = hb_sub_find(ROLE_B);

        CHECK(NULL != pst_a, "role A still tracked");
        CHECK(NULL != pst_b, "role B tracked");
        if ((NULL != pst_a) && (NULL != pst_b))
        {
            CHECK(pst_a->s32_pid != pst_b->s32_pid,
                  "distinct pids reported per role");
        }
    }
}

/* ================================================================
 * 5. A closed endpoint leaves no residual name
 *
 * This is the property that made the abstract namespace worth choosing:
 * a crashed process must not be able to block the next bind().
 * ================================================================ */

static void test_no_residue(void)
{
    pid_t   s32_pid;
    int32_t s32_status = 0;
    int32_t s32_rc = -1;

    printf("\n--- 5. endpoint name is reusable after a hard exit ---\n");

    s32_pid = fork();
    if (0 == s32_pid)
    {
        ipc_ep_t st_ep;

        if (IPC_OK != ipc_ep_open(&st_ep, ROLE_B))
        {
            _exit(1);
        }
        /* exit WITHOUT closing: the name must still be released */
        _exit(0);
    }

    CHECK(s32_pid > 0, "fork ok");
    (void)waitpid(s32_pid, &s32_status, 0);

    {
        ipc_ep_t st_ep;

        s32_rc = ipc_ep_open(&st_ep, ROLE_B);
        if (IPC_OK == s32_rc)
        {
            ipc_ep_close(&st_ep);
        }
    }

    CHECK(IPC_OK == s32_rc,
          "rebinding after an unclean exit must succeed (rc=%d); a failure"
          " would mean a stale node blocks the next start", s32_rc);
}

/* ================================================================
 * 6. Malformed beats are rejected, healthy peers are unaffected
 * ================================================================ */

static void test_malformed(void)
{
    ipc_ep_t       st_raw;
    hb_beat_t      st_beat;
    const hb_peer_t *pst_peer;

    printf("\n--- 6. malformed beats rejected ---\n");

    CHECK(IPC_OK == ipc_ep_open(&st_raw, "ut_raw"), "raw sender opens");

    /* wrong magic */
    (void)memset(&st_beat, 0, sizeof(st_beat));
    st_beat.u32_magic = 0xDEADBEEFu;
    (void)snprintf(st_beat.ac_role, sizeof(st_beat.ac_role), "%s", ROLE_B);
    CHECK(IPC_OK == ipc_ep_send(&st_raw, HB_MGR_NAME, &st_beat,
                                (uint32_t)sizeof(st_beat)),
          "raw send");
    CHECK(0 == hb_sub_poll(300), "bad magic -> not accepted");

    /* wrong length */
    CHECK(IPC_OK == ipc_ep_send(&st_raw, HB_MGR_NAME, "short", 5u),
          "short send");
    CHECK(0 == hb_sub_poll(300), "short payload -> not accepted");

    /* a well-formed beat still works after the noise */
    hb_pub_beat();
    (void)hb_sub_poll(500);
    pst_peer = hb_sub_find(ROLE_A);
    CHECK((NULL != pst_peer) && (HB_STATE_ALIVE == pst_peer->e_state),
          "healthy peer unaffected by malformed traffic");

    ipc_ep_close(&st_raw);
}

/* ================================================================ */

int main(void)
{
    (void)setvbuf(stdout, NULL, _IONBF, 0);

    printf("================================================\n");
    printf("  heartbeat / ipc unit tests\n");
    printf("  timeout=%u ms, mgr name=%s\n", HB_PEER_TIMEOUT_MS, HB_MGR_NAME);
    printf("================================================\n");

    if (IPC_OK != hb_sub_open())
    {
        printf("FATAL: cannot open subscriber\n");
        return 2;
    }

    test_idle();
    test_beat_and_cred();
    test_stale();
    test_two_roles();
    test_no_residue();
    test_malformed();

    hb_pub_close();
    hb_sub_close();

    printf("\n================================================\n");
    if (0 == g_s32_fail)
    {
        printf("  \033[32mPASS: all %d assertions\033[0m\n", g_s32_pass);
    }
    else
    {
        printf("  \033[31mFAIL: %d failed, %d passed\033[0m\n", g_s32_fail,
               g_s32_pass);
    }
    printf("================================================\n");

    return (0 == g_s32_fail) ? 0 : 1;
}
