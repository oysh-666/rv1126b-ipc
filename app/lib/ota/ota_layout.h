/**
 * @file    ota_layout.h
 * @brief   OTA 的存储布局与固件尺寸（唯一权威，改布局只改这里）
 * @author  oysh
 * @date    2026-10-16
 *
 * @par 本文件回答两个问题
 * @code
 *   ① 升级会动到哪些文件/分区？  → 路径宏
 *   ② 各镜像多大？              → 尺寸宏
 * @endcode
 *
 * ===================== 存储布局 =====================
 *
 * @code
 *   /userdata/ota/              ← 唯一可写分区（/tmp 是 tmpfs，重启即丢）
 *   ├── ota.conf                 产品模式配置（含 url= 一行）
 *   ├── pkg.bin                  全量升级包（下载 → 校验 → 写盘）
 *   ├── dl.state                 全量包下载断点（已下载字节数）
 *   ├── ota_state                升级阶段（断电续升的依据）
 *   ├── last_ota.log             本次升级完整日志（跨重启保留）
 *   ├── ota_diff_pkg.bin         差分升级包
 *   ├── ota_diff_dl.state        差分包下载断点
 *
 *   /tmp/ota_*.img               差分还原产物（CPU 算出，丢了重算即可）
 *   /etc/fw_version              当前运行版本（只读，来自固件）—— 差分的 base
 *                                ★ 它就在 squashfs 里，所以“版本”与“字节”天生一致，
 *                                  不需要另存 standby_ver
 *
 *   /dev/disk/by-partlabel/{misc,uboot_a,uboot_b,boot_a,boot_b,rootfs_a,rootfs_b}
 * @endcode
 *
 * @par ★ 用 by-partlabel 而不是 /dev/mmcblk0pN
 * 分区号会随 SDK/分区表调整而变，而分区名（partlabel）在设备树里
 * 是与用途绑定的。用名字引用可让"换 SDK 后刷错分区"这类事故不可能发生。
 *
 * @par ★ 为什么全部做成可编译期覆盖（-D）
 * 单元测试在开发机上跑，那里**没有** /userdata、也没有 boot/rootfs 分区。
 * 单测用 -DOTA_DIR=/tmp/xx 之类的宏把所有路径指向临时目录，
 * 于是"下载 → 校验 → 写槽"这套最关键的逻辑能被真正执行到，
 * 而不是被 mock 掉。同一机制也方便把 OTA 适配到别的硬件布局。
 */

#ifndef OTA_LAYOUT_H_
#define OTA_LAYOUT_H_

/*==================================================================
 * 工作目录
 *==================================================================*/

/** OTA 工作目录（唯一可写分区下的子目录）
 *
 *  ★ 所有持久化路径都从它派生 —— 改这一个宏即可整体搬家。*/
#ifndef OTA_DIR
#define OTA_DIR                 "/userdata/ota"
#endif

/** 产品模式配置文件（内容形如 `url=http://host/ota/pkg`）*/
#ifndef OTA_CONF_PATH
#define OTA_CONF_PATH           OTA_DIR "/ota.conf"
#endif

/** 设备解密私钥（开发阶段文件方案；正式产品应放 OTP/TEE）
 *
 *  ★ 只能是 root 可读的 600 文件。该私钥只用于解包 OTA 的 DEK，
 *    与 OTA 发布签名私钥无关；丢失后无法解密发往本设备的 OTA 包。
 *    单测用 -DOTA_DEVICE_KEY_PATH=... 重定向到临时文件。
 */
#ifndef OTA_DEVICE_KEY_PATH
#define OTA_DEVICE_KEY_PATH     OTA_DIR "/device_private.pem"
#endif

/*==================================================================
 * 全量升级（ota_agent）
 *==================================================================*/

/** 全量升级包：下载 → 校验 → 写盘，一直留到写盘完成 */
#ifndef OTA_PKG_PATH
#define OTA_PKG_PATH            OTA_DIR "/pkg.bin"
#endif

/** 全量包下载断点（已下载字节数，用于 HTTP Range 续传）*/
#ifndef OTA_DL_STATE_PATH
#define OTA_DL_STATE_PATH       OTA_DIR "/dl.state"
#endif

/** 升级阶段文件：断电续升的唯一依据 */
#ifndef OTA_STATE_PATH
#define OTA_STATE_PATH          OTA_DIR "/ota_state"
#endif

/** 升级日志：每次升级一个完整记录（系统日志会被轮转冲掉）*/
#ifndef OTA_LOG_PATH
#define OTA_LOG_PATH            OTA_DIR "/last_ota.log"
#endif

/*==================================================================
 * 差分升级（ota_diff）
 *==================================================================*/

/** 差分包：放持久分区而不是 /tmp
 *
 *  ★ 理由：它是**网络下载**来的（最坏 30MB）。放 /tmp 的话
 *    一断电就没了 → 下次必须完整重下，断点续传也形同虚设。*/
#ifndef OTA_DIFF_PKG_PATH
#define OTA_DIFF_PKG_PATH       OTA_DIR "/ota_diff_pkg.bin"
#endif

/** 差分包下载断点 */
#ifndef OTA_DIFF_DL_STATE_PATH
#define OTA_DIFF_DL_STATE_PATH  OTA_DIR "/ota_diff_dl.state"
#endif

/** 当前运行槽的版本文件（由固件打包时写入 rootfs，只读）
 *
 *  ★★ 它同时是差分的 base：差分用【当前运行槽】的内容做 base，
 *    而这个文件就是那份内容的一部分 —— 版本与字节天然一致。*/
#ifndef OTA_CUR_VER_PATH
#define OTA_CUR_VER_PATH        "/etc/fw_version"
#endif

/*==================================================================
 * 分区设备
 *==================================================================*/

/** 分区设备节点前缀，后面拼 `boot_a` / `uboot_b` 等 */
#ifndef OTA_PART_PREFIX
#define OTA_PART_PREFIX         "/dev/disk/by-partlabel/"
#endif

/** misc 分区（A/B 元数据所在；SPL 也从这里读选槽信息）*/
#ifndef OTA_MISC_DEV
#define OTA_MISC_DEV            OTA_PART_PREFIX "misc"
#endif

/*==================================================================
 * 临时目录
 *==================================================================*/

/** 差分还原产物的落地目录（tmpfs：能重算，不必占 /userdata）*/
#ifndef OTA_TMP_DIR
#define OTA_TMP_DIR             "/tmp"
#endif

/*==================================================================
 * 固件镜像尺寸
 *
 * ★★ 为什么硬编码：bspatch 的 base 长度必须与生成补丁时的旧镜像
 *    长度**逐字节一致**，差一点就会让块偏移全部错位
 *    → 还原结果错误 → MD5 验收失败 → 每次回落全量。
 *    而 boot.img / uboot.img 都不是可自描述长度的格式（不是 squashfs），
 *    只能显式给出。
 *    （rootfs 不用在这里写 —— 它是 squashfs，superblock 里有
 *      bytes_used 可以自动判断，见 ota_diff.c）
 *
 * ⚠️ 换 SDK / 换分区表后必须同步这两个值，否则差分永远失败。
 *==================================================================*/

/** boot 分区内的 boot.img 实际长度 */
#ifndef OTA_BOOT_IMG_SIZE
#define OTA_BOOT_IMG_SIZE       (13578240u)
#endif

/** uboot 分区内的 uboot.img 实际长度（分区恰好 4MB）*/
#ifndef OTA_UBOOT_IMG_SIZE
#define OTA_UBOOT_IMG_SIZE      (4194304u)
#endif

#endif /* OTA_LAYOUT_H_ */
