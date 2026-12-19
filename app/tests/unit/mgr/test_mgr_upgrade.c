/**
 * @file    test_mgr_upgrade.c
 * @brief   Slot confirmation unit tests (run on the development host)
 * @author  oysh
 * @date    2026-10-16
 *
 * @par What these tests pin down
 * @code
 *   1. confirmation disabled by config -> misc is never touched
 *   2. slot already confirmed          -> nothing to do
 *   3. healthy for the window          -> successful flag written, then DONE
 *   4. never healthy                   -> gives up (slot left to roll back)
 *   5. health is not cumulative        -> a hiccup restarts the window
 *   6. writing misc fails              -> retried, then the deadline gives up
 * @endcode
 *
 * @par Why the manager writes misc itself
 * It used to spawn `ota_main confirm`. The resident ota_main refuses a second
 * instance of itself, so that child exited immediately -- the slot was never
 * confirmed and a good firmware was rolled back after three reboots. The test
 * therefore asserts on ota_slot_mark_successful() being called, not on a child
 * process having run.
 *
 * @par Why ota_slot is stubbed instead of linked
 * lib/ota/ota_slot.c would read the real partition table, which does not exist
 * on a development host. Defining the symbols here makes the slot state and the
 * write outcome into variables -- exactly the inputs the state machine needs.
 */

#include "src/mgr/mgr_upgrade.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h>

#include "lib/log/cam_log.h"
#include "lib/ota/ota_slot.h"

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

/* ================================================================
 * Stub of lib/ota/ota_slot.c -- the input the state machine reacts to
 * ================================================================ */

static int32_t gs_s32_slot       = OTA_SLOT_A;
static int32_t gs_s32_successful = 1;   /**< 1 = slot already confirmed */
static int32_t gs_s32_write_fail = 0;   /**< 1 = misc write fails */
static int32_t gs_s32_marked     = 0;   /**< how many successful writes landed */

int32_t ota_slot_get_current(void)
{
    return gs_s32_slot;
}

int32_t ota_slot_is_successful(char c_slot)
{
    (void)c_slot;
    return gs_s32_successful;
}

int32_t ota_slot_mark_successful(char c_slot)
{
    (void)c_slot;

    if (0 != gs_s32_write_fail)
    {
        return -1;
    }

    gs_s32_successful = 1;
    gs_s32_marked++;

    return 0;
}

/** Reset the observable side effects between tests */
static void log_reset(void)
{
    gs_s32_marked     = 0;
    gs_s32_write_fail = 0;

    return;
}

/* ================================================================
 * Harness
 * ================================================================ */

static void cfg_build(mgr_config_t *pst_cfg, int32_t b_confirm_enable,
                      int32_t s32_health_sec, int32_t s32_timeout_sec)
{
    (void)memset(pst_cfg, 0, sizeof(*pst_cfg));

    (void)snprintf(pst_cfg->ac_media_script,
                   sizeof(pst_cfg->ac_media_script), "%s", "/bin/true");
    (void)snprintf(pst_cfg->ac_media_role, sizeof(pst_cfg->ac_media_role),
                   "%s", "media_main");

    pst_cfg->b_restart_media         = 0;
    pst_cfg->b_restart_ota           = 0;
    pst_cfg->b_confirm_enable        = b_confirm_enable;
    pst_cfg->s32_health_sec          = s32_health_sec;
    pst_cfg->s32_confirm_timeout_sec = s32_timeout_sec;

    return;
}

/**
 * @brief   Tick the state machine like cam_mgr's loop does
 * @note    Ticks are compressed (20 ms instead of 1 s) because every deadline
 *          in the module is wall-clock based, not tick based.
 */
static void drive(mgr_upgrade_t *pst_up, int32_t b_healthy, int32_t s32_ticks)
{
    int32_t s32_i;

    for (s32_i = 0; s32_i < s32_ticks; s32_i++)
    {
        (void)mgr_upgrade_tick(pst_up, b_healthy);
        (void)usleep(20000u);
    }

    return;
}

/* ================================================================
 * 1. Disabled by config
 * ================================================================ */

static void test_disabled(void)
{
    mgr_config_t  st_cfg;
    mgr_upgrade_t st_up;

    printf("\n--- 1. confirm=0 ---\n");

    log_reset();
    gs_s32_successful = 0;              /* would need confirming if enabled */
    cfg_build(&st_cfg, 0, 0, 60);

    CHECK(0 == mgr_upgrade_init(&st_up, &st_cfg), "init ok");
    CHECK(MGR_OTA_IDLE == st_up.e_state, "disabled -> IDLE");

    drive(&st_up, 1, 15);

    CHECK(0 == gs_s32_marked, "misc was never touched");

    mgr_upgrade_deinit(&st_up);
}

/* ================================================================
 * 2. Already confirmed
 * ================================================================ */

static void test_already_confirmed(void)
{
    mgr_config_t  st_cfg;
    mgr_upgrade_t st_up;

    printf("\n--- 2. slot already confirmed ---\n");

    log_reset();
    gs_s32_successful = 1;
    cfg_build(&st_cfg, 1, 0, 60);

    CHECK(0 == mgr_upgrade_init(&st_up, &st_cfg), "init ok");
    CHECK(MGR_OTA_IDLE == st_up.e_state, "confirmed -> IDLE");
    CHECK(0 == st_up.b_need_confirm, "b_need_confirm=0");

    drive(&st_up, 1, 15);

    CHECK(0 == gs_s32_marked, "misc was never touched");

    mgr_upgrade_deinit(&st_up);
}

/* ================================================================
 * 3. Healthy window elapses -> confirm, then DONE
 * ================================================================ */

static void test_confirms_when_healthy(void)
{
    mgr_config_t  st_cfg;
    mgr_upgrade_t st_up;

    printf("\n--- 3. healthy for the window -> confirm ---\n");

    log_reset();
    gs_s32_successful = 0;
    cfg_build(&st_cfg, 1, 0, 30);       /* health_sec=0: window satisfied at once */

    CHECK(0 == mgr_upgrade_init(&st_up, &st_cfg), "init ok");
    CHECK(MGR_OTA_WAIT_HEALTH == st_up.e_state, "unconfirmed -> WAIT_HEALTH");

    drive(&st_up, 0, 5);

    CHECK(0 == gs_s32_marked, "not confirmed while unhealthy");

    drive(&st_up, 1, 30);

    CHECK(MGR_OTA_DONE == st_up.e_state, "confirmed (state=%d)",
          (int32_t)st_up.e_state);
    CHECK(1 == gs_s32_marked, "the flag was written exactly once (got %d)",
          gs_s32_marked);

    mgr_upgrade_deinit(&st_up);
}

/* ================================================================
 * 4. A failing misc write must not be reported as confirmed
 * ================================================================ */

static void test_confirm_failure(void)
{
    mgr_config_t  st_cfg;
    mgr_upgrade_t st_up;

    printf("\n--- 4. misc write fails -> still unconfirmed ---\n");

    log_reset();
    gs_s32_successful = 0;
    gs_s32_write_fail = 1;
    cfg_build(&st_cfg, 1, 0, 1);        /* 1 s deadline */

    CHECK(0 == mgr_upgrade_init(&st_up, &st_cfg), "init ok");

    drive(&st_up, 1, 70);

    CHECK(MGR_OTA_GIVEUP == st_up.e_state,
          "the slot stays unconfirmed so U-Boot rolls back (state=%d)",
          (int32_t)st_up.e_state);
    CHECK(0 == gs_s32_marked, "no successful write was ever recorded");

    gs_s32_write_fail = 0;
    mgr_upgrade_deinit(&st_up);
}

/* ================================================================
 * 4b. A transient write failure is retried and still succeeds
 * ================================================================ */

static void test_write_retry(void)
{
    mgr_config_t  st_cfg;
    mgr_upgrade_t st_up;

    printf("\n--- 4b. one failed write is retried ---\n");

    log_reset();
    gs_s32_successful = 0;
    gs_s32_write_fail = 1;
    cfg_build(&st_cfg, 1, 0, 30);

    CHECK(0 == mgr_upgrade_init(&st_up, &st_cfg), "init ok");

    drive(&st_up, 1, 3);
    CHECK(MGR_OTA_WAIT_HEALTH == st_up.e_state,
          "still waiting after a failed write (state=%d)",
          (int32_t)st_up.e_state);

    gs_s32_write_fail = 0;
    drive(&st_up, 1, 10);

    CHECK(MGR_OTA_DONE == st_up.e_state,
          "confirms once the write succeeds (state=%d)",
          (int32_t)st_up.e_state);
    CHECK(1 == gs_s32_marked, "exactly one successful write (got %d)",
          gs_s32_marked);

    mgr_upgrade_deinit(&st_up);
}

/* ================================================================
 * 5. Never healthy -> the deadline fires
 * ================================================================ */

static void test_timeout_when_unhealthy(void)
{
    mgr_config_t  st_cfg;
    mgr_upgrade_t st_up;

    printf("\n--- 5. never healthy -> deadline gives up ---\n");

    log_reset();
    gs_s32_successful = 0;
    cfg_build(&st_cfg, 1, 0, 1);        /* 1 s deadline */

    CHECK(0 == mgr_upgrade_init(&st_up, &st_cfg), "init ok");

    drive(&st_up, 0, 70);

    CHECK(MGR_OTA_GIVEUP == st_up.e_state,
          "gave up after the deadline (state=%d)", (int32_t)st_up.e_state);
    CHECK(0 == gs_s32_marked, "misc was never touched");

    mgr_upgrade_deinit(&st_up);
}

/* ================================================================
 * 6. Health is not cumulative
 * ================================================================ */

static void test_health_not_cumulative(void)
{
    mgr_config_t  st_cfg;
    mgr_upgrade_t st_up;
    int32_t       s32_i;

    printf("\n--- 6. a hiccup restarts the health window ---\n");

    log_reset();
    gs_s32_successful = 0;
    cfg_build(&st_cfg, 1, 1, 30);       /* needs 1 full second of health */

    CHECK(0 == mgr_upgrade_init(&st_up, &st_cfg), "init ok");

    /* Repeatedly: get close to the window, then stumble. If health were
     * cumulative this would still reach a confirmation. */
    for (s32_i = 0; s32_i < 6; s32_i++)
    {
        drive(&st_up, 1, 20);           /* ~0.4 s healthy */
        drive(&st_up, 0, 3);            /* hiccup resets the window */
    }

    CHECK(MGR_OTA_WAIT_HEALTH == st_up.e_state,
          "still waiting after repeated hiccups (state=%d)",
          (int32_t)st_up.e_state);
    CHECK(0 == gs_s32_marked, "never confirmed by accumulating");

    /* now stay healthy long enough */
    drive(&st_up, 1, 80);

    CHECK(MGR_OTA_DONE == st_up.e_state, "confirms once health holds (state=%d)",
          (int32_t)st_up.e_state);

    mgr_upgrade_deinit(&st_up);
}

/* ================================================================ */

int main(void)
{
    printf("================================================\n");
    printf("  mgr_upgrade: slot confirmation unit tests\n");
    printf("================================================\n");

    cam_log_init("ut_mgr");

    test_disabled();
    test_already_confirmed();
    test_confirms_when_healthy();
    test_confirm_failure();
    test_write_retry();
    test_timeout_when_unhealthy();
    test_health_not_cumulative();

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
