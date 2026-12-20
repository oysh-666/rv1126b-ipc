/**
 * @file    ota_diff.h
 * @brief   OTA 差分升级（设备端）：用补丁把下载量降到 1/5 左右
 * @author  oysh
 * @date    2026-09-23
 *
 * 流程：
 * @code
 *   查服务端目标版本 -> 读【当前运行版本】(= base) -> 下载差分包 -> 验签
 *   -> bspatch 从【当前槽】还原三个镜像 -> 比对期望 MD5 -> 写【另一槽】
 *   -> 切槽 -> 重启
 * @endcode
 *
 * @par ★★ 差分 base = 【当前运行槽当前内容】
 * 差分是"用旧镜像 + 补丁 重建新镜像"。旧镜像取哪个槽，直接决定方案质量。
 * 本项目取**当前运行槽**，而不是备槽：
 *
 * @code
 *   ① 首次部署：没有备槽版本记录 -> 用备槽做 base 就永远差分不了
 *   ② 回滚之后：备槽里是"起不来的坏固件" -> 用它做 base 必失败，
 *      而回滚后的设备恰恰最需要差分省流量
 *   ③ 写盘掉电：当前槽全程只读 -> base 永远稳定，重试总是正确；
 *      用备槽时半截内容会让重试必然落到全量
 * @endcode
 *
 * 代价：要求"当前槽内容 == 服务端版本库某一份"。对不上时会在还原后的
 * MD5 比对里被拦住 -> 安全回落全量（不会写坏任何分区）。
 *
 * @par ★ 为什么不再需要 standby_ver 文件
 * base 版本 = `/etc/fw_version`，它是**正在运行的 squashfs 内容的一部分**，
 * 天生与 base 字节一致。旧设计把它另存一份到 `/userdata/ota/standby_ver`，
 * 而那个副本与分区字节之间零校验（手动 switch / USB 重刷都会让两者脱节）。
 *
 * @par ★★ 还原后必须比对 MD5
 * bsdiff 算法本身**不校验 base**：用错 base 会静默产出错误结果，
 * 所以"期望 MD5"是唯一的验收关口。不符则回落全量。
 *
 * @note  ★ 一切"用不了"的情况（读不到当前版本 / 服务端没给包 /
 *        base 与包不匹配）都返回 OTA_DIFF_NEED_FULL 回落全量 ——
 *        这是**正常流程的一部分**，不是错误。
 */


#ifndef OTA_DIFF_H_
#define OTA_DIFF_H_

#include <stdint.h>
#include <stddef.h>

/* 路径/尺寸常量见 ota_layout.h；版本读写接口见 ota_version.h */
#include "lib/ota/ota_layout.h"
#ifdef __cplusplus
extern "C" {
#endif

/** 差分子镜像名（与打包脚本 build_ota_diff.py 一致）*/
#define OTA_DIFF_ITEM_UBOOT     "uboot_diff"
#define OTA_DIFF_ITEM_BOOT      "boot_diff"
#define OTA_DIFF_ITEM_ROOTFS    "rootfs_diff"

/** 差分升级结果码
 *
 *  ★★ `NEED_FULL` 是**正常流程的一部分**，不是错误：
 *    无法差分时（读不到当前版本/还原 MD5 不符）应回落全量。
 *    把它做成独立的返回值，让上层一眼看出"该转全量"而不是"失败了"。*/
#define OTA_DIFF_OK             0     /**< 差分升级成功（可能已切槽重启）*/
#define OTA_DIFF_ERR_PARAM   (-1)     /**< 参数错误 */
#define OTA_DIFF_ERR_NET     (-2)     /**< 网络失败（查版本/下载差分包）*/
#define OTA_DIFF_ERR_VERIFY  (-3)     /**< 差分包校验失败（MD5/签名）*/
#define OTA_DIFF_ERR_RESTORE (-4)     /**< 还原失败或还原结果 MD5 不符 */
#define OTA_DIFF_ERR_WRITE   (-5)     /**< 写分区失败 */
#define OTA_DIFF_ERR_IO      (-6)     /**< 本地 IO 失败 */
#define OTA_DIFF_NEED_FULL   (-7)     /**< ★ 应回落全量升级（非错误）*/
#define OTA_DIFF_UP_TO_DATE  (-8)     /**< 目标版本与当前相同（无需切换）*/

/**
 * @brief   差分自测（调试用）：从 base 文件还原并校验，不碰分区
 * @param   str_diff_pkg   差分包路径
 * @param   str_base_boot  base boot 镜像文件
 * @param   str_base_rootfs base rootfs 镜像文件
 * @return  OTA_DIFF_OK 或错误码
 *
 * @note    ★ 为什么提供这个"不碰分区"的入口：
 *          现场排查"差分总失败"时，需要区分是
 *            (a) 差分包本身有问题（服务端生成错）
 *            (b) 设备的 base 与包不匹配
 *          直接在设备上跑升级会真的写分区、切槽，风险大且难重复。
 *          这个接口只做还原+校验，失败原因一目了然。
 */
int32_t ota_diff_selftest(const char *str_diff_pkg,
                          const char *str_base_boot,
                          const char *str_base_rootfs);

/**
 * @brief   差分自测（带 U-Boot），现场排查优先用这个
 * @param   str_diff_pkg    差分包路径
 * @param   str_base_uboot  base uboot.img；传 NULL 则跳过 U-Boot 部分
 * @param   str_base_boot   base boot.img
 * @param   str_base_rootfs base rootfs.img
 * @return  OTA_DIFF_OK 或错误码
 *
 * @note    ★★ U-Boot 那一步最值得自测：它是新增的还原路径，
 *          且 base 来自分区（不是文件），最容易出"长度取错"这类错。
 *          那种错在真升级上表现为"uboot 还原失败 → 每次都转全量"，
 *          看起来像差分包有问题，实际是长度参数不对。
 *
 * @note    ⚠️ base 参数必须是**文件**（镜像本身），不是分区设备节点。
 *          分区路径的自测只能靠 ota_diff_upgrade 真跑 ——
 *          这里只验"补丁能否用给定 base 还原出正确结果"。
 */
int32_t ota_diff_selftest_ex(const char *str_diff_pkg,
                             const char *str_base_uboot,
                             const char *str_base_boot,
                             const char *str_base_rootfs);

/**
 * @brief   执行差分升级（完整流程，失败时返回 NEED_FULL 让上层转全量）
 * @param   str_server  服务端地址
 * @param   b_reboot    切槽成功后是否重启（测试时传 0）
 * @return  OTA_DIFF_OK / OTA_DIFF_NEED_FULL / OTA_DIFF_UP_TO_DATE / 错误码
 *
 * @note    ★ 本函数**不会**自己去做全量升级 —— 它只返回 NEED_FULL，
 *          由上层（ota_agent）决定是否转全量。
 *          这样"差分"与"全量"两个流程保持独立，各自可以单独测试。
 *
 * @note    ★★ U-Boot 也在本流程里（还原 → 写入 uboot_<目标槽>）。
 *          差分包**必须**包含 uboot_diff：设备端的 SPL 从 `uboot_<槽>`
 *          读 U-Boot，若某次升级只改 boot/rootfs 而不改 U-Boot，
 *          切槽后会启动【旧 U-Boot + 新 rootfs】—— 通常能启动，
 *          于是**失败是静默的**，用户以为升级成功但 U-Boot 改动全丢了。
 *
 *          写入顺序：uboot → boot → rootfs → 切槽。
 *          U-Boot 放最前，理由与全量路径一致（失败时零额外 eMMC 代价）。
 */
int32_t ota_diff_upgrade(const char *str_server, int32_t b_reboot);

#ifdef __cplusplus
}
#endif

#endif /* OTA_DIFF_H_ */
