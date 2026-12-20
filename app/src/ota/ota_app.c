/**
 * @file    ota_app.c
 * @brief   OTA 应用层实现（各子命令的实际动作）
 * @author  oysh
 * @date    2026-10-16
 *
 * 分层与"为什么升级要独立进程"见 ota_main.c 与 lib/ota/README.md。
 *
 * @par 差分优先、失败回落全量
 * cmd_upgrade() 先试差分再走全量。差分只是**流量优化**，它"用不了"
 * （无备用槽版本 / 服务端没给包 / base 不匹配）属于正常流程的一部分 ——
 * 一律回落全量，绝不让"差分环境问题"被当成"设备升级失败"。
 */

#include "src/ota/ota_app.h"

#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/reboot.h>

#include "lib/log/cam_log.h"
#include "src/ota/ota_config.h"
#include "lib/ota/ota_agent.h"
#include "lib/ota/ota_diff.h"
#include "lib/ota/ota_layout.h"
#include "lib/ota/ota_server.h"
#include "lib/ota/ota_slot.h"
#include "lib/ota/ota_state.h"
#include "lib/ota/ota_verify.h"
#include "lib/ota/ota_version.h"
#include "lib/ipc/hb.h"
#include "lib/ota/keys/ota_public_key.h"

/*==================================================================
 * 辅助
 *==================================================================*/

/** serialises the operations that write device state */
#define OTA_UPDATE_LOCK_PATH     "/tmp/ota_update.lock"

/** how long a writer waits for another one, in milliseconds */
#define OTA_UPDATE_LOCK_WAIT_MS  30000

/**
 * @brief   Take the "one writer at a time" lock
 * @return  fd on success; -1 when it could not be taken in time
 *
 * @par Why the lock is still needed
 * The confirm path moved into cam_mgr, but an upgrade in progress still must
 * not race with anything else writing boot control. flock is held only while
 * writing, so a manager restart costs nothing normally and simply waits out an
 * upgrade that is in progress.
 *
 * @note    flock rather than a PID file: the kernel releases it when the holder
 *          dies, including on SIGKILL.
 */
static int32_t update_lock_take(const char *str_what)
{
    int32_t s32_fd;
    int32_t s32_waited_ms = 0;

    s32_fd = open(OTA_UPDATE_LOCK_PATH, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (s32_fd < 0)
    {
        /* Cannot create it (read-only /tmp?). Running unlocked is better than
         * refusing to upgrade at all, but say so: a concurrent writer becomes
         * possible. */
        CAM_LOG("ota_app: %s: cannot create %s, proceeding unlocked", str_what,
                OTA_UPDATE_LOCK_PATH);
        return -1;
    }

    for (;;)
    {
        if (0 == flock(s32_fd, LOCK_EX | LOCK_NB))
        {
            return s32_fd;
        }

        if (s32_waited_ms >= OTA_UPDATE_LOCK_WAIT_MS)
        {
            CAM_LOG_NOTICE("ota_app: * %s: another operation has held %s for %d ms,"
                    " giving up", str_what, OTA_UPDATE_LOCK_PATH,
                    OTA_UPDATE_LOCK_WAIT_MS);
            (void)close(s32_fd);
            return -1;
        }

        (void)usleep(200000u);
        s32_waited_ms += 200;
    }
}

/** @brief Release the writer lock */
static void update_lock_release(int32_t s32_fd)
{
    if (s32_fd >= 0)
    {
        (void)flock(s32_fd, LOCK_UN);
        (void)close(s32_fd);
    }

    return;
}

/**
 * @brief   Resident-loop tick, in milliseconds
 *
 * @note    Deliberately much shorter than the poll interval. The heartbeat
 *          timeout is 3.5 s, so a loop that slept for the whole poll interval
 *          would be declared dead by the manager between two checks. Ticking at
 *          1 Hz keeps the process visibly alive and makes a stop request take
 *          effect within a second.
 */
#define OTA_DAEMON_TICK_MS      1000

/** why the last poll did not upgrade anything (drives change-only logging) */
typedef enum
{
    OTA_POLL_NO_CONF = 0,   /**< no ota.conf or no url line yet */
    OTA_POLL_NO_SERVER,     /**< the version query failed */
    OTA_POLL_UP_TO_DATE,    /**< server target equals the running version */
    OTA_POLL_NO_OP,         /**< that target version turned out to be a no-op */
    OTA_POLL_FAILED         /**< an upgrade was attempted and failed */
} ota_poll_state_t;

/** set to 0 by the signal handler; read by the loop */
static volatile sig_atomic_t gs_s32_daemon_run = 1;

void ota_app_daemon_request_stop(void)
{
    gs_s32_daemon_run = 0;

    return;
}

/**
 * @brief   Name a poll state, for change-only logging
 */
static const char *poll_state_name(ota_poll_state_t e_state)
{
    switch (e_state)
    {
        case OTA_POLL_NO_CONF:   return "no server configured";
        case OTA_POLL_NO_SERVER: return "server unreachable";
        case OTA_POLL_UP_TO_DATE:return "target equals current";
        case OTA_POLL_NO_OP:     return "advertised target is a no-op";
        case OTA_POLL_FAILED:    return "upgrade failed";
        default:                 return "?";
    }
}

/**
 * @brief   Minimum gap between two progress-driven heartbeats
 * @note    A fast link finishes 17 MB in well under a second; beating on every
 *          callback would fill the manager's datagram queue for no benefit.
 */
#define OTA_HB_MIN_GAP_MS       1000u

/**
 * @brief   Advance the heartbeat if enough time has passed
 *
 * @note    Called from the download callback, which fires for every received
 *          chunk. The point is not "the process is alive" (waitpid already
 *          knows that) but "data is still arriving" -- that is what separates a
 *          slow download from a stuck one.
 */
static void beat_throttled(void)
{
    static uint64_t s_u64_last_ms = 0u;

    uint64_t u64_now = hb_mono_ms();

    if ((u64_now - s_u64_last_ms) < OTA_HB_MIN_GAP_MS)
    {
        return;
    }

    s_u64_last_ms = u64_now;
    hb_pub_beat();

    return;
}


/**
 * @brief   下载进度回调
 * @note    ★ 必须节流：网络分片很密（每个 TCP 段一次），
 *          每条都打日志会撑爆日志文件且拖慢下载。每 5% 打一条足够。
 */
static int32_t on_progress(uint64_t u64_downloaded, uint64_t u64_total,
                           void *pv_arg)
{
    int32_t *ps32_last_pct = (int32_t *)pv_arg;

    /* ★ Every chunk lands here, so this is the one place that can prove the
     *   transfer is still moving. Throttled because the log below is throttled
     *   too -- beating per chunk would be needless traffic. */
    beat_throttled();

    if (0u == u64_total)
    {
        /* 服务端未告知总长（分块传输）：每 8MB 打一条 */
        static uint64_t s_u64_last_mb = 0u;
        uint64_t        u64_mb = u64_downloaded / (8u * 1024u * 1024u);

        if (u64_mb > s_u64_last_mb)
        {
            s_u64_last_mb = u64_mb;
            CAM_LOG("ota_app: downloaded %llu MB",
                    (unsigned long long)(u64_downloaded / (1024u * 1024u)));
        }
        return 0;
    }

    {
        int32_t s32_pct = (int32_t)((u64_downloaded * 100u) / u64_total);

        if (s32_pct >= (*ps32_last_pct + 5))
        {
            *ps32_last_pct = s32_pct;
            CAM_LOG("ota_app: downloading %d%% (%llu / %llu bytes)", s32_pct,
                    (unsigned long long)u64_downloaded,
                    (unsigned long long)u64_total);
        }
    }

    return 0;
}

/*==================================================================
 * 子命令
 *==================================================================*/

/**
 * @brief   Smart upgrade: try the diff first, fall back to the full package
 * @param   str_server  SERVER BASE ADDRESS, not a package URL
 *
 * @note    The parameter is a base address for both paths: the diff path
 *          queries {server}/ota/latest and {server}/ota/diff?from=, and the
 *          full path downloads {server}/ota/full. See ota_server.h for why a
 *          single value cannot be a package URL for one path and a base for
 *          the other.
 */
static int32_t cmd_upgrade(const char *str_server, int32_t b_reboot)
{
    char    ac_full_url[OTA_SERVER_URL_MAX];
    int32_t s32_last_pct = 0;
    int32_t s32_ret;

    /* ---- ① 先试差分 ---- */
    s32_ret = ota_diff_upgrade(str_server, b_reboot);

    if (OTA_DIFF_OK == s32_ret)
    {
        printf("差分升级完成。\n");
        return 0;
    }

    if (OTA_DIFF_UP_TO_DATE == s32_ret)
    {
        printf("目标版本与当前版本相同，无需切换。\n");
        return 0;
    }

    /* ★ 除了"目标版本与当前相同"，差分的一切结果都回落全量 ——
     *   包括"差分能跑但出错"（而非"用不了"）的情况：
     *   让全量流程给出最终结论，避免把差分环境问题误报成设备升级失败。*/
    if (OTA_DIFF_NEED_FULL != s32_ret)
    {
        printf("差分升级未成功（ret=%d），回落全量。\n", s32_ret);
    }
    else
    {
        printf("无可用差分包，走全量升级。\n");
    }

    /* ---- ② 全量 ----
     *
     * ★ Use {server}/ota/full, not the base address: downloading the base
     *   would fetch whatever the server returns for its root (a listing or a
     *   404), and the failure would look like a network problem. */
    if (OTA_SERVER_OK != ota_server_full_url(str_server, ac_full_url,
                                             sizeof(ac_full_url)))
    {
        printf("服务器地址无效：%s\n", str_server);
        CAM_LOG("ota_app: cannot build the full-package url from '%s'",
                str_server);
        return OTA_AGENT_ERR_PARAM;
    }

    CAM_LOG("ota_app: full package = %s", ac_full_url);

    s32_ret = ota_agent_upgrade(ac_full_url, on_progress, &s32_last_pct,
                                b_reboot);

    if (OTA_AGENT_OK == s32_ret)
    {
        if (0 == b_reboot)
        {
            CAM_LOG("ota_app: upgrade done, reboot to enter the new slot");
        }

        return 0;
    }

    /* ★ 失败原因按错误码分开记，不合并成一句套话：
     *   校验失败其实把状态与包都清掉了，若统一报"断点已保留、可续升"，
     *   现场会以为还能续上，浪费一轮排查时间。*/
    switch (s32_ret)
    {
        case OTA_AGENT_ERR_VERIFY:
            CAM_LOG_NOTICE("ota_app: * package rejected (corrupt or tampered); state and"
                    " package cleared, the next run downloads from scratch");
            break;

        case OTA_AGENT_ERR_DOWNLOAD:
            CAM_LOG("ota_app: download incomplete, resume point kept (the next"
                    " run continues from there)");
            break;

        default:
            CAM_LOG_NOTICE("ota_app: * upgrade failed (ret=%d), state kept at the"
                    " current phase for the next boot to resume", s32_ret);
            break;
    }

    return s32_ret;
}

/** 产品模式：从配置文件读地址并升级（会重启）*/
/**
 * @brief   One poll: does the server target differ from the running version?
 * @param   ps32_poll_sec  out: how long to wait before the next poll
 * @return  what this poll concluded
 *
 * @note    Everything here is re-read from disk on every poll, including the
 *          server address. A device that gets provisioned (or corrected) after
 *          it booted picks the change up on the next poll instead of needing a
 *          restart -- which is exactly the awkward step this loop exists to
 *          remove.
 */
static ota_poll_state_t daemon_poll_once(int32_t *ps32_poll_sec)
{
    /* Advertised versions that already turned out to be a no-op. Without this,
     * a server whose advert does not match its package makes the device
     * re-download the whole thing every poll interval. */
    static char      sac_tried[OTA_VER_LEN] = "";

    ota_daemon_cfg_t st_cfg;
    char             ac_latest[OTA_VER_LEN];
    char             ac_cur[OTA_VER_LEN];
    int32_t          s32_ret;

    s32_ret = ota_config_load_daemon(&st_cfg);
    if (OTA_DAEMON_OK != s32_ret)
    {
        /* No file, or no url= line yet. Normal during bring-up, so the caller
         * stays quiet about it. */
        *ps32_poll_sec = OTA_POLL_SEC_DEFAULT;
        return (OTA_DAEMON_ERR == s32_ret) ? OTA_POLL_FAILED : OTA_POLL_NO_CONF;
    }

    *ps32_poll_sec = st_cfg.s32_poll_sec;

    if (OTA_VER_OK != ota_version_get_latest(st_cfg.ac_url, ac_latest,
                                             sizeof(ac_latest)))
    {
        /* Server not up yet (or unreachable). This is the state during local
         * development, so it must not produce a log line per poll. */
        return OTA_POLL_NO_SERVER;
    }

    if (0 != ota_version_get_current(ac_cur, sizeof(ac_cur)))
    {
        /* Without the running version there is no way to decide. Refusing to
         * upgrade is safer than flashing whatever the server offers. */
        CAM_LOG("ota_app: cannot read the running version, will not upgrade");
        return OTA_POLL_FAILED;
    }

    /* Any different version is a valid switch target: both upgrades and
     * downgrades are supported. Only an identical version is a no-op. */
    if (0 == ota_version_cmp(ac_latest, ac_cur))
    {
        return OTA_POLL_UP_TO_DATE;
    }

    /* ★ Remembered as a no-op last time? Skip until the advert changes. */
    if (0 == strcmp(ac_latest, sac_tried))
    {
        return OTA_POLL_NO_OP;
    }

    CAM_LOG("ota_app: server target %s, running %s -- switching now",
            ac_latest, ac_cur);

    /* One writer at a time: a concurrent confirm must not touch misc while this
     * process is rewriting partitions. */
    {
        int32_t s32_lock = update_lock_take("upgrade");

        if (0 > s32_lock)
        {
            return OTA_POLL_FAILED;
        }

        /* b_reboot = 1: the device restarts into the new slot, and this process
         * comes back with it. A successful upgrade does not return normally. */
        s32_ret = cmd_upgrade(st_cfg.ac_url, 1);

        update_lock_release(s32_lock);
    }

    if (0 != s32_ret)
    {
        return OTA_POLL_FAILED;
    }

    /* The upgrade path returned success. That covers both "flashed and about to
     * reboot" and "verified, then found the same version and skipped". Only the
     * first is progress; if we are still running, it was the second. */
    if (0 != ota_version_get_current(ac_cur, sizeof(ac_cur)))
    {
        return OTA_POLL_UP_TO_DATE;
    }

    if (0 != ota_version_cmp(ac_latest, ac_cur))
    {
        (void)snprintf(sac_tried, sizeof(sac_tried), "%s", ac_latest);
        return OTA_POLL_NO_OP;
    }

    return OTA_POLL_UP_TO_DATE;
}

/*==================================================================
 * 常驻主循环
 *==================================================================*/

/**
 * @brief   The resident loop: poll, upgrade if needed, keep beating
 * @return  0 always (a stop request is not an error)
 *
 * @par Why the tick is 1 s and the poll interval is not
 * The manager declares a peer stale after 3.5 s of silence, so the loop cannot
 * sleep through a whole poll interval. Beating once per tick covers the gap and
 * makes a stop request take effect within a second.
 *
 * @par Why failures back off
 * A poll that fails quickly (server answers 404, or a package that will not
 * verify) would otherwise retry every 10 s and hammer both ends. Failures wait
 * six poll intervals instead; a state *change* is logged immediately, so the
 * device still reports the problem promptly.
 */
static int32_t run_daemon(void)
{
    uint64_t         u64_next_poll = 0u;
    ota_poll_state_t e_last = OTA_POLL_NO_CONF;
    int32_t          b_first = 1;

    /* ★ 开机先续升：上次断电/崩溃时若停在某个阶段，这里接着做完。
     *   放在轮询之前，否则轮询走到全新升级会清掉断点重下。*/
    if (0 != ota_agent_is_pending())
    {
        CAM_LOG("ota_app: unfinished upgrade found, resuming before polling");

        if (OTA_AGENT_OK != ota_agent_resume(1))
        {
            CAM_LOG("ota_app: resume failed, state kept (will retry next boot)");
        }
    }

    CAM_LOG("ota_app: resident mode, polling %s", OTA_CONF_PATH);

    while (0 != gs_s32_daemon_run)
    {
        uint64_t u64_now = hb_mono_ms();

        /* keep the manager convinced we are alive and making progress */
        hb_pub_beat();

        if (u64_now >= u64_next_poll)
        {
            int32_t          s32_poll_sec = OTA_POLL_SEC_DEFAULT;
            ota_poll_state_t e_state = daemon_poll_once(&s32_poll_sec);
            uint64_t         u64_wait_ms;

            if ((e_state != e_last) || (0 != b_first))
            {
                CAM_LOG("ota_app: poll -> %s", poll_state_name(e_state));
                e_last = e_state;
                b_first = 0;
            }

            u64_wait_ms = (uint64_t)s32_poll_sec * 1000u;

            /* A failure or a lying advert is not a steady state: back off so a
             * misconfigured server is not asked every few seconds. */
            if ((OTA_POLL_FAILED == e_state) || (OTA_POLL_NO_OP == e_state))
            {
                u64_wait_ms *= 6u;
            }

            u64_next_poll = hb_mono_ms() + u64_wait_ms;
        }

        (void)usleep((useconds_t)OTA_DAEMON_TICK_MS * 1000u);
    }

    CAM_LOG("ota_app: resident mode stopped");

    return 0;
}

/*==================================================================
 * 入口
 *==================================================================*/

int32_t ota_app_run(void)
{
    CAM_LOG("ota_app: start");

    return run_daemon();
}
