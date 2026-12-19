/**
 * @file    ota_slot.h
 * @brief   A/B 双槽位状态管理（misc 分区的 AVB A/B 元数据）
 * @author  oysh
 * @date    2026-09-23
 *
 * @par 为什么需要 A/B
 * 单槽升级若覆写 rootfs 中途断电，设备就永久变砖。
 * A/B 只写备用槽、写完整才切过去 —— 任何时刻都至少有一个完整可启动的槽；
 * 新槽连续启动失败 N 次时，SPL 会自动切回旧槽。
 *
 * @par misc 分区布局
 * @code
 *   0x0000  bootloader_message (2KB)   recovery 通信用，A/B 不用
 *   0x0800  AvbABData (32 字节)        ★ A/B 状态（用户态要写的就是这里）
 *           magic[4]="\0AB0" / version=1.0 / slots[2] / last_boot / crc32
 *   0x4000  wipe_package（A/B 设备用）
 *   0x8000  virtual A/B metadata
 * @endcode
 *
 * @par ★★ 必须用 AVB 格式，不能用 Android BCB
 * SPL 读 misc 用的是 `common/spl/spl_ab.c`，它**只认** AvbABData。
 * 若用户态写 BCB 格式（magic "BCAB"），SPL 每次启动都会判定
 * "元数据非法"并重写默认值 → A/B 状态永远无法持久化，
 * 表现为"OTA 报成功、重启后槽位没变"。
 *
 * @par 状态机（自动回滚的核心）
 * @code
 *   升级完成：目标槽 priority=15, tries=3, successful=0
 *             旧槽   priority=14（只降一级 → 仍可启动，保留回滚通路）
 *   每次启动 SPL 扣 tries；app 确认后置 successful=1
 *   tries 耗尽仍未确认 → 该槽被标记不可启动 → 自动回滚到另一槽
 * @endcode
 * ⚠️ 旧实现把旧槽 priority 直接置 0，等于亲手掐断回滚通路。
 */


#ifndef OTA_SLOT_H_
#define OTA_SLOT_H_

#include <stdint.h>
#include <stddef.h>

#include "lib/ota/ota_layout.h"      /* OTA_MISC_DEV */

#ifdef __cplusplus
extern "C" {
#endif

/** AVB A/B 元数据魔数："\0AB0"（与 libavb 的 AVB_AB_MAGIC 逐字节一致）
 *
 *  ⚠️ 首字节是 0x00 —— 磁盘上是 00 41 42 30。
 *     比对必须用 memcmp，绝不能用 strcmp/strlen（首字节即截断）。*/
#define OTA_AB_MAGIC                "\0AB0"
#define OTA_AB_MAGIC_LEN            4u

/** 结构版本，与 libavb 的 AVB_AB_MAJOR/MINOR_VERSION 一致 */
#define OTA_AB_VERSION_MAJOR        1u
#define OTA_AB_VERSION_MINOR        0u

/** priority 有效范围 0..15；0 表示该槽不可启动 */
#define OTA_AB_MAX_PRIORITY         15u

/** tries_remaining 有效范围 0..7（libavb 的 AVB_AB_MAX_TRIES_REMAINING）
 *  ★ 超出 7 的值 libavb 不校验，但保持在同一量级便于日志比对。*/
#define OTA_AB_MAX_TRIES            7u

/** 新槽上的旧槽降到的优先级
 *  ★ 只降一级（15→14），保持 priority>0 → **该槽仍然 bootable**，
 *    这样新槽失败时 SPL 能自动回滚过去。置 0 会掐断回滚。*/
#define OTA_AB_STANDBY_PRIORITY     (OTA_AB_MAX_PRIORITY - 1u)

/** A/B 控制块在 misc 分区内的字节偏移
 *  ★ 与 libavb 的 AB_METADATA_MISC_PARTITION_OFFSET、
 *    SPL 的 AB_METADATA_OFFSET（单位扇区，4×512）完全一致。*/
#define MISC_AB_OFFSET              2048u

/*==========================================================================
 * 槽位标识与 A/B 状态结构
 *==========================================================================*/

/** 槽位标识 */
#define OTA_SLOT_A                  'a'
#define OTA_SLOT_B                  'b'

/** OTA_SLOT_TRIES：新槽允许的启动尝试次数
 *
 *  ★ 为什么是 3 而不是 1：
 *    新固件可能因"外设初始化慢/网络未就绪"在首次启动时自检失败，
 *    但只要有一次成功就标记 successful。给 2 次额外机会可避免
 *    "偶发失败就被回滚"（回滚代价高：用户会发现设备版本变回去了）。
 *  ★ 为什么不是 7（libavb 的默认）：
 *    失败槽每次尝试都要浪费一次完整启动时间（几十秒）。
 *    3 次既够容错，恢复时间也可接受。AVB 侧不校验上限，
 *    只要 >0 就 bootable，所以 3 是安全的。*/
#define OTA_SLOT_TRIES              3u

#pragma pack(push, 1)

/**
 * @brief   单槽状态
 * @note    与 libavb 的 struct AvbABSlotData 逐字段一致。
 *          ★ 这里**不用位域**（旧 BCB 用位域压缩到 1 字节），
 *            因为 AVB 各字段独占 1 字节，位域会让布局对不上。
 */
typedef struct
{
    uint8_t u8_priority;         /**< 15=最高，1=最低，0=不可启动 */
    uint8_t u8_tries_remaining;  /**< 剩余启动尝试次数（0..7）*/
    uint8_t u8_successful_boot;  /**< 是否已成功启动过（1=稳定，不再扣 tries）*/
    uint8_t u8_reserved;         /**< 保留，必须为 0 */
} ota_ab_slot_t;

/**
 * @brief   A/B 元数据
 * @note    与 libavb 的 struct AvbABData 逐字段一致，32 字节。
 *          ★ 磁盘上 u32_crc32 是**大端**（network byte order）。
 *            在内存里本结构始终保存**主机序**，读/写时各自转换。
 */
typedef struct
{
    uint8_t       au8_magic[4];      /**< "\0AB0" */
    uint8_t       u8_version_major;  /**< 1 */
    uint8_t       u8_version_minor;  /**< 0 */
    uint8_t       au8_reserved1[2];  /**< 对齐填充，必须为 0 */
    ota_ab_slot_t ast_slots[2];      /**< 两槽状态（A=0, B=1）*/
    uint8_t       u8_last_boot;      /**< 上次成功启动的槽号（0=A,1=B）*/
    uint8_t       au8_reserved2[11]; /**< 保留，必须为 0 */
    uint32_t      u32_crc32;         /**< 前 28 字节的 CRC32（★ 大端）*/
} ota_ab_data_t;

#pragma pack(pop)

/*
 * ★★ 编译期把关结构布局。
 *
 * ⚠️ 不能用 `#if (sizeof(...) != 32)` —— 预处理器不认识 sizeof，
 *    会报 "missing binary operator before token"。必须用 _Static_assert。
 *
 * 为什么重要：若有人加字段或把某项改回位域，这里直接编译失败 ——
 * 而不是等到板子上 SPL 读到错位的 priority，
 * 去引导错误的 uboot 槽（表现为"升级后设备卡在 SPL"），极难定位。
 */
_Static_assert(sizeof(ota_ab_slot_t) == 4u,
               "ota_ab_slot_t 必须是 4 字节，与 AvbABSlotData 不符");
_Static_assert(sizeof(ota_ab_data_t) == 32u,
               "ota_ab_data_t 必须是 32 字节，与 AvbABData 不符");
_Static_assert(offsetof(ota_ab_data_t, ast_slots) == 8u,
               "slots 必须在偏移 8（magic+版本+填充 = 8 字节）");
_Static_assert(offsetof(ota_ab_data_t, u8_last_boot) == 16u,
               "last_boot 必须在偏移 16（8 + 2 槽 × 4 字节）");
_Static_assert(offsetof(ota_ab_data_t, u32_crc32) == 28u,
               "crc32 必须在偏移 28，libavb 按此偏移校验");

/** CRC32（标准多项式 0xEDB88320，与 libavb 的 avb_crc32 / U-Boot crc32 一致）*/
uint32_t ota_slot_crc32(const void *pv_data, size_t st_len);

/**
 * @brief   读当前槽位（推导自 priority，与 SPL 的选槽算法一致）
 * @return  'a' / 'b'；失败（打不开/magic 错/CRC 错/版本不支持）返回 -1
 * @note    ★ AVB 没有 slot_suffix 字段，"当前槽"是**算出来的**：
 *            两槽都 bootable → 取 priority 高者（相等取 A）
 *            只有一个 bootable → 取它
 *            都不可启动     → 取 last_boot，再不行默认 A
 *          必须与 SPL 的 `spl_get_current_slot()` 用同一套规则，
 *          否则会出现"app 报 a 槽、实际从 b 槽启动"的误判。
 */
int32_t ota_slot_get_current(void);

/**
 * @brief   自检 misc 分区是否可正常读写，并在数据非法时修复
 * @return  0 可读且结构合法（或已修复成功）；-1 不可用
 * @note    ★ OTA 开始前必须调一次：若 misc 不可写，
 *          升级到最后一步才失败会白写整个固件（浪费 minutes 级时间与 eMMC 寿命）。
 *          提前探测让失败在 0 成本时暴露。
 *          ★ 顺带修复非法元数据：这是**唯一**允许读时写入的接口，
 *          因为它的语义就是"把 misc 弄成可用状态"。
 */
int32_t ota_slot_probe(void);

/**
 * @brief   切换活动槽（升级写完后调用）
 * @param   c_slot  'a' / 'b'
 * @return  0 成功；-1 失败
 *
 * @note    ★★ 语义与 libavb 的 `avb_ab_mark_slot_active()` 对齐：
 *            目标槽 priority=15、tries_remaining=3、successful_boot=0
 *            旧槽若 priority 也是 15 → 降到 14（**保持可启动**）
 *
 *          ★ 为什么AVB 不需要改 slot_suffix（旧实现的坑）：
 *            旧 BCB 方案要显式写 slot_suffix[0]，否则 uboot 仍从旧槽启动。
 *            AVB 方案下 SPL 直接比 priority 决定引导哪个 uboot 槽，
 *            所以"抬高 priority"本身就是切换动作 —— 没有第二处状态要同步，
 *            也就不会有"两处状态不一致"的 bug 面。
 */
int32_t ota_slot_set_active(char c_slot);

/**
 * @brief   标记某槽已成功启动（app 自检通过后调用）
 * @return  0 成功；-1 失败
 * @note    成功后该槽不再被扣减 tries，设备稳定运行于该槽。
 *          必须在"系统确实可用"后调用（比如网络通了、录像能写卡），
 *          否则新固件功能坏了也会被标记成功 → 失去回滚机会。
 *
 *          ★ 与 libavb 的 `avb_ab_mark_slot_successful()` 对齐：
 *            该槽不可启动时**拒绝**标记（避免把坏槽洗白）。
 *          ★ 额外写 last_boot：SPL 侧只读不写 last_boot，
 *            两槽都不可启动时靠它兜底，不写就会永远兜到 A 槽。
 */
int32_t ota_slot_mark_successful(char c_slot);

/**
 * @brief   查询某槽剩余启动尝试次数
 * @return  >=0 剩余次数；-1 出错
 */
int32_t ota_slot_get_tries(char c_slot);

/**
 * @brief   查询某槽是否已标记成功
 * @return  1 已成功；0 未成功；-1 出错
 */
int32_t ota_slot_is_successful(char c_slot);

/**
 * @brief   查询某槽优先级
 * @return  >=0 优先级；-1 出错
 */
int32_t ota_slot_get_priority(char c_slot);

/**
 * @brief   查询某槽是否可启动（priority>0 且 (successful 或有剩余 tries)）
 * @return  1 可启动；0 不可；-1 出错
 * @note    ★ 判据与 SPL 的 `spl_slot_is_bootable()` 逐字一致。
 *          ★ 两个条件缺一不可：
 *            只有 priority>0 不够（tries 耗尽但 priority 未归零的窗口期）；
 *            只有 tries>0 也不够（priority=0 表示被显式废弃）。
 */
int32_t ota_slot_is_bootable(char c_slot);

/**
 * @brief   查询两槽都不可启动时的兜底槽
 * @return  'a' / 'b' / -1
 */
int32_t ota_slot_get_last_boot(void);

#ifdef __cplusplus
}
#endif

#endif /* OTA_SLOT_H_ */