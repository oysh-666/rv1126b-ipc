/**
 * @file    ota_md5.h
 * @brief   MD5（RFC 1321）—— OTA 包校验/分区回读校验用
 * @author  oysh
 * @date    2026-09-23
 *
 * @par 为什么不调用系统 md5sum
 * 旧项目用 `popen("md5sum file")` 再解析输出，有三个真问题：
 *   1. **依赖外部命令**：busybox 裁剪后可能没有 md5sum，或格式有差异
 *      （BSD md5 输出格式与 GNU 不同）；
 *   2. **注入面**：文件名含引号或空格时手工拼命令会出错；
 *   3. **无法算"部分内容"**：分区回读校验要算"前 N 字节"的 MD5，
 *      而分区实际比镜像大（boot 分区 64M，boot.img 只有 13.9M）——
 *      拿 md5sum 算整个分区必然与期望值不符。旧项目因此踩过坑。
 *
 * 本实现是纯 C 流式 API，支持"算文件的某个区间"，无外部依赖。
 *
 * @par 与 RFC 1321 参考实现的差异（有意改进）
 * 参考实现用 `uint32_t count[2]` 存**比特数**（低 32 位 + 高 32 位）。
 * 这意味着"长度低 32 位回绕"时靠 `+=` 的结果变小来进位 ——
 * 对 **≥512MB**（2^32 bit）的输入会算错。
 * 本项目 rootfs 分区上限约 400MB，恰好踩在边界内，**但分区可以 grow**，
 * 这个隐患不该留着。改为 `uint64_t` 存比特数后，任意长度都正确。
 */

#ifndef OTA_MD5_H_
#define OTA_MD5_H_

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** MD5 上下文（调用方按值分配即可，无内部堆分配）*/
typedef struct
{
    uint32_t au32_state[4];     /**< 中间状态 A/B/C/D */
    uint64_t u64_bit_count;     /**< 已处理比特数（见文件头说明）*/
    uint8_t  au8_buffer[64];    /**< 未满一个分组的残留数据 */
} ota_md5_ctx_t;

/**
 * @brief   初始化 MD5 上下文
 */
void ota_md5_init(ota_md5_ctx_t *pst_ctx);

/**
 * @brief   追加数据
 * @note    可多次调用；长度任意（内部自动按 64 字节分组）
 */
void ota_md5_update(ota_md5_ctx_t *pst_ctx, const uint8_t *pu8_data,
                    size_t st_len);

/**
 * @brief   结束并输出 16 字节摘要
 * @note    调用后上下文失效，不可再 update
 */
void ota_md5_final(ota_md5_ctx_t *pst_ctx, uint8_t au8_digest[16]);

/**
 * @brief   一把梭：算一段内存的 MD5
 */
void ota_md5_buffer(const uint8_t *pu8_data, size_t st_len,
                    uint8_t au8_digest[16]);

/**
 * @brief   算整个文件的 MD5（流式，不把文件读进内存）
 * @return  0 成功；-1 打不开/读错误
 * @note    ★ 流式是必需的：rootfs 镜像可达 400MB，
 *          读进内存既浪费也会在 1GB 内存的板子上失败
 */
int32_t ota_md5_file(const char *str_path, uint8_t au8_digest[16]);

/**
 * @brief   算文件指定区间的 MD5
 * @param   str_path     文件路径
 * @param   u64_offset   起始偏移
 * @param   u64_len      字节数
 * @param   au8_digest   出参：16 字节摘要
 * @return  0 成功；-1 失败
 * @note    ★ 分区回读校验必须用它（读"写入的那 N 字节"而不是整个分区）。
 *          原因见文件头第 3 点。
 */
int32_t ota_md5_file_range(const char *str_path, uint64_t u64_offset,
                           uint64_t u64_len, uint8_t au8_digest[16]);

/**
 * @brief   16 字节二进制摘要 → 32 字符小写 hex（出参写 '\0'）
 * @param   au8_digest  16 字节摘要
 * @param   str_hex     出参，至少 33 字节
 */
void ota_md5_to_hex(const uint8_t au8_digest[16], char str_hex[33]);

/**
 * @brief   解析 32 字符 hex → 16 字节二进制
 * @return  0 成功；-1 格式非法（非 32 个 hex 字符）
 */
int32_t ota_md5_from_hex(const char *str_hex, uint8_t au8_digest[16]);

#ifdef __cplusplus
}
#endif

#endif /* OTA_MD5_H_ */
