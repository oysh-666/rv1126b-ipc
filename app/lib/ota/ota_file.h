/**
 * @file    ota_file.h
 * @brief   OTA 用到的文件小工具（原子写 / 读首行 / 拷贝 / 建目录）
 * @author  oysh
 * @date    2026-10-16
 *
 * @par 为什么单独立一层
 * 升级流程里有三类文件操作反复出现，而它们都带"掉电即出错"的强要求：
 * @code
 *   ① 原子写   —— 状态文件/断点/版本记录，写坏会让续升走错路
 *   ② 读首行   —— 版本文件、断点是"一行文本"格式
 *   ③ 文件拷贝 —— 大镜像搬运（256KB 块流式，不占内存）
 * @endcode
 * 原先这三段在 ota_state / ota_download / ota_diff 里各写了一遍
 * （原子写的实现有三份），改一处要改三次、漏一处就是隐蔽 bug。
 * 收敛到本文件后，任何"掉电安全性"的改动都只有一个落点。
 */

#ifndef OTA_FILE_H_
#define OTA_FILE_H_

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief   原子写文件（写 `<path>.tmp` → fsync → rename 到 `<path>`）
 * @param   str_path  目标路径
 * @param   pv_data   数据（二进制安全，可含 '\0'）
 * @param   st_len    字节数
 * @return  0 成功；-1 失败
 *
 * @par ★★ 为什么必须原子
 * 直接 `fopen(path,"w")` 是**先截断再写**。若在截断后掉电，
 * 文件变成空文件 → 重启后丢失全部进度（退化为"从头开始"）；
 * 对断点文件更糟：可能留下"看起来合法、实际指向包中间"的偏移，
 * 续传会拼出一个**损坏但大小正确**的包。
 *
 * @par ★ 为什么 fsync 必须在 rename 之前
 * rename 只保证"目录项切换"原子，不保证**文件内容**已落盘。
 * 少了 fsync，掉电后可能出现"文件名是新的、内容还是旧的（或零长度）"。
 *
 * @note  临时文件与目标文件必须在同一目录（同一文件系统），
 *        否则 rename 会跨设备失败（EXDEV）——本函数自动满足这一点。
 */
int32_t ota_file_write_atomic(const char *str_path, const void *pv_data,
                              size_t st_len);

/**
 * @brief   读文件首行，并去掉尾部的 \r \n 空格 tab
 * @param   str_path  文件路径
 * @param   str_out   出参缓冲（失败时置空串）
 * @param   st_cap    缓冲容量（含结尾 '\0'）
 * @return  0 成功；-1 失败（打不开 / 首行为空 / 缓冲不足）
 *
 * @note   ★ 去掉尾部空白是必需的：这类文件可能被 Windows 工具
 *         或 `echo` 写成 CRLF，带 '\r' 的版本号会让字符串比较失配。
 */
int32_t ota_file_read_line(const char *str_path, char *str_out, size_t st_cap);

/**
 * @brief   二进制拷贝文件（流式，256KB 缓冲）
 * @return  0 成功；-1 失败（源打不开 / 目标建不了 / 读写错误）
 */
int32_t ota_file_copy(const char *str_src, const char *str_dst);

/**
 * @brief   确保目录存在（存在且是目录 → 成功）
 * @return  0 存在或已创建；-1 无法创建
 */
int32_t ota_file_ensure_dir(const char *str_dir);

/**
 * @brief   删除文件及其 `.tmp` 残留
 * @note   ★ 必须一起删：上次在 rename 前掉电会留下 .tmp，
 *         而它内容是**已被判定作废**的旧值，被后续逻辑读到会出错。
 */
void ota_file_remove_atomic(const char *str_path);

#ifdef __cplusplus
}
#endif

#endif /* OTA_FILE_H_ */
