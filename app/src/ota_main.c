/**
 * @file    ota_main.c
 * @brief   OTA 升级进程入口（★ 只做进程管理，不含任何业务实现）
 * @author  oysh
 * @date    2026-09-23
 *
 * 进程职责只有四件事：
 * @code
 *   ① 初始化日志
 *   ② 单实例保护（两个升级进程同时跑会互相踩坏包与状态文件）
 *   ③ 注册停止信号
 *   ④ 把控制权交给 ota_app_run()
 * @endcode
 *
 * @par 只有一种运行方式
 * 无参数、常驻。按 ota.conf 里的 poll_sec 周期查询服务端，有新版本就升级
 * 并重启；开机时若发现未完成的升级则先续升。由 cam_mgr 拉起并看护。
 *
 * 没有子命令：现场只有一个二进制、一份配置文件，"当前槽是哪个"看
 * /proc/cmdline，"该不该回滚"由 cam_mgr 根据 misc 与主业务健康度决定。
 * 在产品进程里开调试入口，只会让"它现在到底在干什么"变难回答。
 *
 * 所有实现都在 lib/ota 与同目录的 ota_config.c / ota_app.c。
 * 本文件刻意不出现任何下载/验签/写盘/参数解析代码 —— 与 src/main.c
 * （媒体进程）的纪律一致：入口文件只表达"进程怎么活"。
 *
 * @par 为什么升级是独立进程而不是并进 media_main
 * @code
 *   ① 升级完成要重启设备。并进 media_main 的话，重启前必须把
 *      采集/编码/录像全部优雅停下（尤其录像要写 MP4 trailer），
 *      任何一处没停干净就丢数据。独立进程只需保证自己退出。
 *   ② 升级失败不能拖垮主业务：独立进程崩了，视频照常在跑。
 *   ③ 体积：本进程带 curl + openssl，用完即退，
 *      不必让常驻的媒体进程背着这些代码段。
 * @endcode
 */

#include "src/ota/ota_app.h"
#include "lib/log/cam_log.h"
#include "lib/ipc/hb.h"
#include "lib/proc/proc_ctl.h"

#include <stdio.h>
#include <signal.h>
#include <unistd.h>

/** the process name used for single-instance detection */
#define OTA_PROC_NAME       "ota_main"

/** heartbeat role: the manager subscribes to this name */
#define OTA_HB_ROLE         "ota_main"

/**
 * @brief   Refuse to start when another ota_main is already running
 * @return  0 no other instance; -1 another instance exists
 *
 * @par Why not a held flock any more
 * A resident daemon would hold the lock for its whole lifetime, so the
 * short-lived `ota_main confirm` that cam_mgr runs at boot could never acquire
 * it -- and a slot that is never confirmed gets rolled back. The lock therefore
 * moved to where it is actually needed: around the operations that write
 * (see update_lock in ota_app.c).
 *
 * @par How the check works
 * proc_find() scans /proc and skips our own pid, so it answers exactly the
 * question being asked: "is some OTHER ota_main running?". Nothing is left on
 * disk, so a crash cannot block the next start.
 */
static int32_t check_single_instance(void)
{
    int32_t s32_other = proc_find(OTA_PROC_NAME);

    if (s32_other > 0)
    {
        printf("已有 ota_main 在运行（pid=%d），退出。\n", s32_other);
        CAM_LOG("ota_main: another instance is running (pid=%d), exit",
                s32_other);
        return -1;
    }

    return 0;
}

/**
 * @brief   Stop the resident loop on SIGTERM / SIGINT
 *
 * @note    Only a flag is cleared here -- a handler must not do real work. The
 *          loop notices within one tick (1 s) and returns normally, so an
 *          in-flight download is allowed to finish rather than being torn down
 *          mid-write.
 */
static void on_signal(int32_t s32_sig)
{
    (void)s32_sig;
    ota_app_daemon_request_stop();
}

int main(void)
{
    int32_t s32_exit_code;

    cam_log_init("ota_main");
    cam_log_capture_stdio();

    /* Only one resident instance. Two would fight over the same package file,
     * the same state file and the same misc partition. */
    if (0 != check_single_instance())
    {
        return 1;
    }

    (void)signal(SIGTERM, on_signal);
    (void)signal(SIGINT, on_signal);

    /* ★ The manager also watches this process with waitpid, which reports a
     *   death instantly. The heartbeat adds the other half: "still working".
     *   Without it an upgrade stuck inside a syscall is indistinguishable from a
     *   long download, and the manager would wait forever.
     *
     *   Failing to open is not fatal -- this process can still upgrade on its
     *   own; only the manager's progress view is lost. */
    if (0 != hb_pub_open(OTA_HB_ROLE))
    {
        CAM_LOG("ota_main: heartbeat unavailable, the manager cannot see"
                " progress");
    }

    s32_exit_code = ota_app_run();

    CAM_LOG("ota_main: exit, code=%d", s32_exit_code);

    hb_pub_close();

    return s32_exit_code;
}
