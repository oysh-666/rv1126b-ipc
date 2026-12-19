/**
 * @file    test_ota_server.c
 * @brief   OTA server URL contract tests (run on the development host)
 * @author  oysh
 * @date    2026-10-17
 *
 * @par What these tests pin down
 * @code
 *   1. the three endpoints are built from ONE base address
 *   2. trailing slashes never leak into the path ("//ota/latest" -> 404)
 *   3. an address with no host part is rejected, not silently accepted
 *   4. a buffer that is too small FAILS rather than truncating
 *   5. a diff request without a base version is rejected
 * @endcode
 *
 * @par Why (1) is the important one
 * The two upgrade paths used to disagree: the diff path treated the configured
 * value as a server base, the full path treated it as the package URL. Whichever
 * the operator wrote, exactly one path worked -- and the broken one failed in a
 * way that looked like a server problem ("query latest failed, fall back to
 * full"), so nobody would look at the configuration. These tests build all three
 * URLs from the same input, which is what makes that class of bug impossible.
 *
 * @par Why (4) deserves its own case
 * snprintf truncates silently. A truncated URL still "looks" like a URL, so a
 * caller that ignores the return value would download from a wrong address and
 * report whatever the server said. Every builder here must therefore report
 * overflow as an error.
 */

#include "lib/ota/ota_server.h"

#include <stdio.h>
#include <string.h>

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

/** Compare a built URL against the expected one, showing both on failure */
#define CHECK_URL(rc, got, want)                                              \
    CHECK(((OTA_SERVER_OK == (rc)) && (0 == strcmp((got), (want)))),          \
          "expect '%s', got rc=%d '%s'", (want), (rc), (got))

/* ================================================================
 * 1. The three endpoints, built from one base address
 * ================================================================ */

static void test_three_endpoints(void)
{
    static const char *const BASE = "http://192.168.37.10:8000";
    char ac_url[OTA_SERVER_URL_MAX];

    printf("\n--- 1. one base address, three endpoints ---\n");

    CHECK_URL(ota_server_latest_url(BASE, ac_url, sizeof(ac_url)), ac_url,
              "http://192.168.37.10:8000/ota/latest");
    CHECK_URL(ota_server_full_url(BASE, ac_url, sizeof(ac_url)), ac_url,
              "http://192.168.37.10:8000/ota/full");
    CHECK_URL(ota_server_diff_url(BASE, "1.0.1", ac_url, sizeof(ac_url)),
              ac_url, "http://192.168.37.10:8000/ota/diff?from=1.0.1");

    /* ★ same base in, so all three must share the host part -- this is the
     *   property that was violated before (one path used the value as a URL) */
    CHECK(0 == strncmp(ac_url, BASE, strlen(BASE)),
          "the diff url starts with the configured base");
}

/* ================================================================
 * 2. Trailing slashes are dropped
 * ================================================================ */

static void test_slash_normalization(void)
{
    char ac_out[OTA_SERVER_BASE_MAX];
    char ac_url[OTA_SERVER_URL_MAX];

    printf("\n--- 2. trailing slashes never leak into the path ---\n");

    CHECK_URL(ota_server_normalize("http://h:1/", ac_out, sizeof(ac_out)),
              ac_out, "http://h:1");
    CHECK_URL(ota_server_normalize("http://h:1///", ac_out, sizeof(ac_out)),
              ac_out, "http://h:1");

    /* the real failure this prevents: "http://h:1//ota/latest" -> 404 */
    CHECK_URL(ota_server_latest_url("http://h:1/", ac_url, sizeof(ac_url)),
              ac_url, "http://h:1/ota/latest");
    CHECK_URL(ota_server_full_url("http://h:1//", ac_url, sizeof(ac_url)),
              ac_url, "http://h:1/ota/full");

    /* an address that is nothing but slashes has no host to talk to */
    CHECK(OTA_SERVER_ERR_PARAM ==
              ota_server_normalize("///", ac_out, sizeof(ac_out)),
          "an address of only slashes is rejected");
}

/* ================================================================
 * 3. Bad input is rejected
 * ================================================================ */

static void test_rejects_bad_input(void)
{
    char ac_url[OTA_SERVER_URL_MAX];

    printf("\n--- 3. invalid input is rejected ---\n");

    CHECK(OTA_SERVER_ERR_PARAM ==
              ota_server_normalize(NULL, ac_url, sizeof(ac_url)),
          "NULL server -> error");
    CHECK(OTA_SERVER_ERR_PARAM ==
              ota_server_normalize("http://h:1", NULL, sizeof(ac_url)),
          "NULL output -> error");
    CHECK(OTA_SERVER_ERR_PARAM ==
              ota_server_full_url("", ac_url, sizeof(ac_url)),
          "empty server -> error");
    CHECK(OTA_SERVER_ERR_PARAM ==
              ota_server_full_url(NULL, ac_url, sizeof(ac_url)),
          "NULL server -> error");

    /* ★ A diff request with no base version must not reach the server:
     *   it would generate a diff against the wrong base, and the mismatch
     *   would only surface as an MD5 error after a full download. */
    CHECK(OTA_SERVER_ERR_PARAM ==
              ota_server_diff_url("http://h:1", "", ac_url, sizeof(ac_url)),
          "empty diff base -> error");
    CHECK(OTA_SERVER_ERR_PARAM ==
              ota_server_diff_url("http://h:1", NULL, ac_url, sizeof(ac_url)),
          "NULL diff base -> error");
}

/* ================================================================
 * 4. Overflow fails instead of truncating
 * ================================================================ */

static void test_overflow(void)
{
    char ac_out[OTA_SERVER_BASE_MAX];
    char ac_small[16];

    printf("\n--- 4. a too-small buffer fails, never truncates ---\n");

    CHECK(OTA_SERVER_ERR_PARAM ==
              ota_server_normalize("http://192.168.37.10:8000", ac_small,
                                   sizeof(ac_small)),
          "base longer than the buffer -> error");

    CHECK(OTA_SERVER_ERR_PARAM ==
              ota_server_latest_url("http://192.168.37.10:8000", ac_small,
                                    sizeof(ac_small)),
          "url longer than the buffer -> error");

    /* exactly-fitting is fine: the bound is the terminator, not the content */
    CHECK(OTA_SERVER_OK == ota_server_normalize("http://h:1", ac_out,
                                                strlen("http://h:1") + 1u),
          "exactly-fitting buffer is accepted");

    /* a base that alone fills the base buffer must be rejected, not truncated
     * into a different host */
    {
        char ac_long[OTA_SERVER_BASE_MAX + 8u];

        (void)memset(ac_long, 'a', sizeof(ac_long) - 1u);
        ac_long[sizeof(ac_long) - 1u] = '\0';

        CHECK(OTA_SERVER_ERR_PARAM ==
                  ota_server_latest_url(ac_long, ac_out, sizeof(ac_out)),
              "over-long base -> error");
    }
}

/* ================================================================ */

int main(void)
{
    printf("================================================\n");
    printf("  ota_server: URL contract tests\n");
    printf("================================================\n");

    cam_log_init("ut_ota_srv");

    test_three_endpoints();
    test_slash_normalization();
    test_rejects_bad_input();
    test_overflow();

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
