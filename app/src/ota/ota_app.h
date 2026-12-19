/**
 * @file    ota_app.h
 * @brief   OTA 应用层：常驻轮询升级（进程入口只调它）
 * @author  oysh
 * @date    2026-10-16
 *
 * 分层（与媒体进程一致）：
 * @code
 *   ota_main.c    进程管理：日志、单实例保护、信号
 *   ota_config.c  输入：ota.conf → ota_daemon_cfg_t
 *   ota_app.c     业务：开机续升 + 轮询升级
 * @endcode
 *
 * @par 只有一种运行方式
 * 现场只有一个二进制、一份配置文件，行为全由 ota.conf 决定。没有子命令、
 * 没有 --help 分支：排障时不必先问"你当时是怎么启动的"。
 *
 * 需要单独观察槽位或手工切槽时，直接用 `cat /proc/cmdline` 与 misc 工具，
 * 不在产品进程里开调试口子。
 */

#ifndef OTA_APP_H_
#define OTA_APP_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief   跑常驻升级循环（先续升，再轮询）
 * @return  进程退出码：0 正常停止
 */
int32_t ota_app_run(void);

/**
 * @brief   Ask the resident loop to finish
 *
 * @note    Called from the signal handler in ota_main.c. It only clears a flag:
 *          a handler must not do real work, and the loop notices within one
 *          tick. A download in progress finishes first -- killing it midway
 *          would leave the state file and a half-written package behind for no
 *          benefit, and the state is designed to resume anyway.
 */
void ota_app_daemon_request_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* OTA_APP_H_ */
