/**
 * @file    ota_version.h
 * @brief   固件版本管理（本机版本 / 服务端最新版本）
 * @author  oysh
 * @date    2026-10-16
 *
 * @par ★★ 为什么版本管理要独立成模块
 * 差分升级的正确性**完全依赖版本号对得上**：设备上报"当前运行版本"
 * → 服务端按它生成补丁 → 设备用当前槽内容做 base 还原并校验。
 * 版本号记错不会报任何错，只会让**每一次差分都静默失败**（还原 MD5 不符
 * → 回落全量），表现得像"差分包有问题"。独立成模块 + 独立单测，
 * 可以把这类错误的排查成本压到最低。
 *
 * @par 两个版本号
 * @code
 *   OTA_CUR_VER_PATH     /etc/fw_version    当前运行槽（固件自带，只读）
 *   ota_version_get_latest()                 查服务端最新版本
 * @endcode
 *
 * @par ★★ 为什么不再有"备槽版本"这个文件
 * 版本号是**镜像内容的一部分**（`/etc/fw_version` 就在 squashfs 里），
 * 所以"当前槽的版本"与"当前槽的字节"天生一致，不需要额外记账。
 * 旧设计把备槽版本另存一份到 `/userdata/ota/standby_ver`，
 * 那份副本和分区实际内容之间**零校验** —— 手动 `switch`、USB 重刷、
 * 服务端版本库没更新，都会让两者悄悄脱节，而症状只是"差分总回落全量"。
 */

#ifndef OTA_VERSION_H_
#define OTA_VERSION_H_

#include <stdint.h>
#include <stddef.h>

#include "lib/ota/ota_layout.h"     /* 版本文件的路径 */

#ifdef __cplusplus
extern "C" {
#endif

/** 版本号缓冲长度（"1.0.255" 足够）*/
#define OTA_VER_LEN             32u

/** ota_version_get_latest 的结果码（其余接口统一：0 成功 / -1 失败）*/
#define OTA_VER_OK              0
#define OTA_VER_ERR_PARAM    (-1)
#define OTA_VER_ERR_NET      (-2)

/**
 * @brief   版本号比较（按数值逐段比较）
 * @return  a>b: 1；a<b: -1；相等: 0
 *
 * @note    ★ 必须按数值比："1.0.10" > "1.0.9"，
 *          字符串比较会得出相反结论 → "永远认为已是最新"。
 *          NULL/空串容错为 "0.0.0"。
 */
int32_t ota_version_cmp(const char *str_a, const char *str_b);

/**
 * @brief   读当前运行槽版本（/etc/fw_version）
 * @return  0 成功；-1 失败（文件不存在/内容为空）
 *
 * @note    ★★ 这是差分的 base 版本：它同时用于"要不要升级"的比较
 *          和"报给服务端生成补丁"的 from= 参数。
 *          读不到就不能差分（无法确定 base）→ 回落全量。
 */
int32_t ota_version_get_current(char *str_out, size_t st_cap);

/**
 * @brief   查服务端最新版本（HTTP GET `<server>/ota/latest`）
 * @param   str_server  服务端地址（末尾 '/' 可有可无）
 * @param   str_out     出参：版本字符串
 * @param   st_cap      缓冲容量
 * @return  OTA_VER_OK / OTA_VER_ERR_*
 */
int32_t ota_version_get_latest(const char *str_server, char *str_out,
                               size_t st_cap);

#ifdef __cplusplus
}
#endif

#endif /* OTA_VERSION_H_ */
