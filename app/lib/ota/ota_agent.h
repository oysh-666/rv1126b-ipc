/**
 * @file    ota_agent.h
 * @brief   OTA 升级流程编排（全量路径）
 * @author  oysh
 * @date    2026-09-23
 *
 * 流程：
 * @code
 *   探测 misc 可读写 → 确定目标槽 → 下载 → 校验（各镜像 MD5 + 整包签名）
 *   → 写 uboot/boot/rootfs 到目标槽 → 切槽 → 重启
 * @endcode
 *
 * @par 三条贯穿全局的规则（详细理由见 lib/ota/README.md）
 * @code
 *   ① 校验必须在【写盘之前】完成 —— 写 eMMC 有寿命与时间代价
 *   ② 写入顺序 uboot → boot → rootfs —— 越"不值钱"的越先写
 *   ③ 切槽是【最后一步】—— 只要没切槽，任何失败都不影响设备可用性
 * @endcode
 *
 * 每一步都会落盘（ota_state），所以断电后 ota_agent_resume()
 * 能从准确的阶段继续，不会重做已完成（尤其"写盘"）的步骤。
 */


#ifndef OTA_AGENT_H_
#define OTA_AGENT_H_

#include <stdint.h>

#include "lib/ota/ota_download.h"   /* ota_dl_progress_cb */
#include "lib/ota/ota_layout.h"     /* 升级包/状态文件路径 */

#ifdef __cplusplus
extern "C" {
#endif

/** 升级结果码 */
#define OTA_AGENT_OK              0    /**< 成功（但可能已重启，不会返回）*/
#define OTA_AGENT_ERR_PARAM     (-1)   /**< 参数错误 */
#define OTA_AGENT_ERR_SLOT      (-2)   /**< 槽位/misc 不可用 */
#define OTA_AGENT_ERR_DOWNLOAD  (-3)   /**< 下载失败 */
#define OTA_AGENT_ERR_VERIFY    (-4)   /**< 校验失败（★ 可能被篡改）*/
#define OTA_AGENT_ERR_WRITE     (-5)   /**< 写分区失败 */
#define OTA_AGENT_ERR_SWITCH    (-6)   /**< 切槽失败 */
#define OTA_AGENT_ERR_IO        (-7)   /**< 本地 IO 失败 */
#define OTA_AGENT_ERR_NO_ITEM   (-8)   /**< 包内无此子镜像（可选镜像，跳过即可）*/

/* 升级包、下载断点、分区前缀等路径都在 ota_layout.h */

/**
 * @brief   执行一次完整升级（下载 → 校验 → 写盘 → 切槽 → 重启）
 * @param   str_url       固件包下载地址
 * @param   fn_progress   下载进度回调；可为 NULL
 * @param   pv_arg        回调参数
 * @return  OTA_AGENT_* ；成功时通常已重启，不会返回
 *
 * @note    ★ `b_reboot` 语义：成功切槽后是否自动重启。
 *          测试/调试时应传 0（只切槽不重启），
 *          否则板子会直接重启、看不到测试结果。
 *          产品运行时传 1。
 */
int32_t ota_agent_upgrade(const char *str_url,
                          ota_dl_progress_cb fn_progress, void *pv_arg,
                          int32_t b_reboot);

/**
 * @brief   断电/失败后续升（从上次记录的阶段继续）
 * @return  OTA_AGENT_* ；无待续升状态时返回 OTA_AGENT_OK
 * @note    ★ 应在启动流程里调用（越晚越好，等网络就绪）。
 *          无状态时立刻返回 0，开销可忽略。
 */
int32_t ota_agent_resume(int32_t b_reboot);

/**
 * @brief   标记当前槽为"启动成功"（自检通过后调用）
 * @return  0 成功；-1 失败
 *
 * @note    ★★ 必须在"系统确实可用"后调用 —— 建议的判断依据：
 *            · 摄像头能出流
 *            · 网络能通（至少能连上 OTA 服务器）
 *            · 存储可写
 *          过早调用（比如刚启动就调）会让**功能坏了的新固件也被标记成功**
 *          → 失去自动回滚的机会。
 */
int32_t ota_agent_confirm_boot(void);

/**
 * @brief   查询是否有待续升的升级
 * @return  1 有；0 无
 */
int32_t ota_agent_is_pending(void);

/**
 * @brief   仅校验一个已下载的包（不写盘）
 * @param   str_pkg_path  包路径
 * @return  OTA_AGENT_OK / OTA_AGENT_ERR_VERIFY / OTA_AGENT_ERR_IO
 * @note    ★ 单独开放这个接口是为了"只验证不动设备"的场景：
 *          现场排查"升级总失败"时，先跑这个看包本身是否合法，
 *          避免误动槽位。
 */
int32_t ota_agent_verify_pkg_only(const char *str_pkg_path);

#ifdef __cplusplus
}
#endif

#endif /* OTA_AGENT_H_ */
