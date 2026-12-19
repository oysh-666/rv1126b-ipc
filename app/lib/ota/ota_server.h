/**
 * @file    ota_server.h
 * @brief   The server-side URL contract: one base address, three endpoints
 * @author  oysh
 * @date    2026-10-17
 *
 * @par The contract
 * @code
 *   GET {server}/ota/latest          -> plain text version, e.g. "1.0.3"
 *   GET {server}/ota/full            -> the full package (binary)
 *   GET {server}/ota/diff?from=<ver> -> a diff package, or 404 when none exists
 * @endcode
 *
 * @par Why this module exists
 * The two upgrade paths disagreed about what `url=` in ota.conf meant: the diff
 * path treated it as a SERVER BASE and appended "/ota/latest", while the full
 * path treated it as the PACKAGE URL and downloaded it verbatim. So whichever
 * value the operator wrote, exactly one of the two paths worked:
 * @code
 *   url=http://ip:8000        -> diff OK, full downloads a directory listing
 *   url=http://ip:8000/f.pkg  -> full OK, diff queries /f.pkg/ota/latest (404)
 * @endcode
 * The second form is the dangerous one: it *appears* to work, while the diff
 * path silently falls back to a full download every single time. The log line
 * ("query latest version failed, fall back to full") reads like a server
 * limitation, so nobody would look for a config mistake.
 *
 * One configuration value has to mean one thing. It is now a base address, and
 * every URL is built here so the three endpoints cannot drift apart again.
 */

#ifndef OTA_SERVER_H_
#define OTA_SERVER_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** endpoint paths, relative to the configured base address */
#define OTA_SERVER_PATH_LATEST      "/ota/latest"
#define OTA_SERVER_PATH_FULL        "/ota/full"
#define OTA_SERVER_PATH_DIFF        "/ota/diff"

/** sentinel for "this path has no query string" */
#define OTA_SERVER_NO_QUERY         NULL

/** base-address buffer bound (excluding the endpoints) */
#define OTA_SERVER_BASE_MAX         256u

/** complete-URL buffer bound: base + longest path + query */
#define OTA_SERVER_URL_MAX          640u

/** result codes */
#define OTA_SERVER_OK               0       /**< built successfully */
#define OTA_SERVER_ERR_PARAM    (-1)        /**< NULL/empty input or overflow */

/**
 * @brief   Copy a base address, dropping trailing slashes
 * @return  OTA_SERVER_OK / OTA_SERVER_ERR_PARAM
 *
 * @note    Trailing slashes must go, otherwise "http://ip:8000/" builds
 *          "http://ip:8000//ota/latest" and some servers answer 404.
 *          A base of "/" alone becomes empty and is rejected.
 */
int32_t ota_server_normalize(const char *str_server, char *str_out,
                             size_t st_cap);

/**
 * @brief   Build "{server}/ota/latest"
 */
int32_t ota_server_latest_url(const char *str_server, char *str_out,
                              size_t st_cap);

/**
 * @brief   Build "{server}/ota/full"
 *
 * @note    This is the one the full-upgrade path must use. Downloading the
 *          base address itself would fetch whatever the server returns for the
 *          directory root -- a listing or a 404, never the package.
 */
int32_t ota_server_full_url(const char *str_server, char *str_out,
                            size_t st_cap);

/**
 * @brief   Build "{server}/ota/diff?from=<str_from>"
 * @param   str_from  version of the RUNNING slot (the diff base)
 * @return  OTA_SERVER_OK / OTA_SERVER_ERR_PARAM
 *
 * @note    `from` is the base the device will feed into bspatch. The base
 *          bytes are read from the *running* slot, so this must be the
 *          running version from /etc/fw_version -- not the other slot's.
 *
 * @note    An empty or over-long base version is rejected rather than sent:
 *          a malformed query makes the server generate a diff against the
 *          wrong base, which fails *after* a download (MD5 mismatch), far
 *          from the actual mistake.
 */
int32_t ota_server_diff_url(const char *str_server, const char *str_from,
                            char *str_out, size_t st_cap);

#ifdef __cplusplus
}
#endif

#endif /* OTA_SERVER_H_ */
