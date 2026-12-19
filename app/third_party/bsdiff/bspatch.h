/**
 * @file    bspatch.h
 * @brief   bsdiff 差分还原（BSDIFF40 格式，Colin Percival 原版算法）
 * @author  Colin Percival (BSD-2-Clause)；oysh 封装为可调用库
 * @date    2026-09-23
 *
 * ===================== 用途 =====================
 *
 * OTA 差分升级：给定「旧镜像 + 补丁」，还原出「新镜像」。
 * 服务端用 `bsdiff old new patch` 生成补丁，设备端用本模块还原。
 *
 * ===================== 补丁格式（BSDIFF40）=====================
 *
 * @code
 *   偏移  长度   内容
 *   0     8      "BSDIFF40"
 *   8     8      bzctrl 压缩后长度 X（小端 int64，最高位为符号）
 *   16    8      bzdata 压缩后长度 Y
 *   24    8      目标（新）文件大小
 *   32    X      bzip2(control block)
 *   32+X  Y      bzip2(diff block)
 *   32+X+Y       bzip2(extra block)
 * @endcode
 *
 * @par control block 的三元组语义
 * 每 24 字节一组，三个 int64（x, y, z），循环直到产出 newsize 字节：
 * @code
 *   x : 从 diff block 读 x 字节，与【旧文件当前位置】逐字节相加 → 写入新文件
 *   y : 从 extra block 读 y 字节，直接写入新文件（新增内容）
 *   z : 旧文件位置 += z（可为负 —— 这是 bsdiff 能高效复用旧数据的关键，
 *       允许"往回跳"去匹配重复片段）
 * @endcode
 *
 * ===================== ★★ 与旧实现的关键差异：流式，不整文件进内存 =====================
 *
 * 旧实现（`smart-camera-platform/backend/third_party/bsdiff/bspatch.c`）
 * 把旧文件、新文件**全都 malloc 进内存**：
 * @code
 *   old = malloc(oldsize);      // rootfs 约 17MB
 *   new = malloc(newsize);      // rootfs 约 17MB
 *   → 峰值 ~40MB（含补丁）
 * @endcode
 *
 * 这在 1GB 内存的板子上"能跑"，但**升级时媒体业务仍在运行**
 * （采集 + 编码 + 录像 + WebRTC），本就需要几百 MB。
 * 再要 40MB 连续内存，时机不好就会失败 —— 而失败发生在
 * "升级最后一步"，用户体验最差的位置。
 *
 * ★ 本实现改为**流式**：
 *   · 新文件边还原边写盘（用 mmap 映射输出文件的 16MB 窗口，或分块缓冲）
 *   · 旧文件用 pread 按需读（不整份驻留）
 *   → 峰值内存降到 ~1MB（仅 bzip2 解压缓冲 + 分块）
 *
 * @par 为什么"往回跳"（z < 0）不阻碍流式
 * 旧文件的随机读用 `pread` 实现 —— 它不改变文件偏移，
 * 天然适合"任意位置读"。输出是按顺序写的，所以只需一个
 * 顺序写缓冲，不需要映射整个新文件。
 */

#ifndef BSPATCH_H_
#define BSPATCH_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief   用 bsdiff 补丁从旧文件还原新文件
 * @param   str_old_path    旧文件路径（差分基准，如备槽分区转出的镜像）
 * @param   str_new_path    输出新文件路径（还原结果）
 * @param   str_patch_path  bsdiff 补丁文件路径
 * @return  0 成功；-1 失败
 *
 * @note    ★ 内存占用与文件大小【无关】（流式），约 1MB。
 *          这是与旧实现最重要的差异，理由见文件头。
 */
int32_t bspatch_file(const char *str_old_path, const char *str_new_path,
                     const char *str_patch_path);

/**
 * @brief   校验补丁文件头是否合法（不算还原，只验格式）
 * @return  0 合法；-1 非法（magic 错/长度为负/文件截断）
 * @note    ★ 单独开放这个接口是为了"在花时间还原之前先快速判断"：
 *          还原 17MB 要几秒，而读 32 字节头部是微秒级。
 *          补丁坏了（下载截断）应该立刻失败，而不是等还原到一半。
 */
int32_t bspatch_check(const char *str_patch_path);

/**
 * @brief   读补丁头里的目标文件大小
 * @param   str_patch_path  补丁路径
 * @param   pu64_new_size   出参：新文件大小
 * @return  0 成功；-1 失败
 * @note    用于还原前预检"输出是否装得下"（比如目标分区够不够大），
 *          避免还原完才发现写不下。
 */
int32_t bspatch_new_size(const char *str_patch_path, uint64_t *pu64_new_size);

#ifdef __cplusplus
}
#endif

#endif /* BSPATCH_H_ */
