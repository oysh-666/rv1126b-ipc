/**
 * @file    ota_verify.h
 * @brief   OTA 包签名验签（RSA-2048 + SHA256）
 * @author  oysh
 * @date    2026-09-23
 *
 * @par ★★ 为什么 OTA 必须验签
 * 没有验签，攻击面就是**任意远程代码执行**：服务端（或中间人）返回任意
 * 固件，设备写到 boot/rootfs 并在重启后执行它。
 * 私钥只在打包机上，设备里只放公钥（公钥泄漏无害，它只能验不能签）。
 *
 * @par 签名对象 = 包头 + 加密扩展 + 全部分块密文
 * @code
 *   [ 包头 208B + 加密扩展 532B + 分块密文 ]  ← 被签的 body
 *   [ sig_size u32 ][ signature 256B ]   RSA-2048 PKCS#1 v1.5 + SHA256
 * @endcode
 * ★ 必须含包头：包头里有各镜像的 MD5、密文偏移和明文长度，只签密文的
 *   话，攻击者可改包头去匹配篡改后的内容。设备端必须先完成本模块的
 *   整包验签，再把密文交给 ota_pkg 做 DEK 解包和 AES-GCM 解密。
 *
 * @par ★★ 流式验签（内存占用与包大小无关）
 * 包约 400MB，而设备只有 1GB RAM 且同时在跑采集/编码/录像 ——
 * 整包读进内存会失败或 OOM。本实现只用 256KB 缓冲。
 */

#ifndef OTA_VERIFY_H_
#define OTA_VERIFY_H_

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** RSA-2048 签名长度（字节）*/
#define OTA_SIG_SIZE            256u

/** 签名区总长（sig_size 字段 4 字节 + 签名本身）*/
#define OTA_SIG_BLOCK_SIZE      (4u + OTA_SIG_SIZE)

/** 验签结果码
 *
 *  ★ 为什么要把"签名不匹配"与"格式错误"分开：
 *    · 格式错误（下载截断/包不完整）→ 重试下载即可，不是安全事件
 *    · 签名不匹配 → **安全事件**，必须大声报警（可能有人在投毒）
 *    两者的处理与告警级别完全不同，混成一个 -1 会让现场无法判断。*/
#define OTA_VERIFY_OK             0    /**< 验签通过 */
#define OTA_VERIFY_ERR_IO        (-1)  /**< 打不开/读失败 */
#define OTA_VERIFY_ERR_FORMAT    (-2)  /**< 包太短/签名区缺失/sig_size 非法 */
#define OTA_VERIFY_ERR_MISMATCH  (-3)  /**< ★ 签名不匹配（可能被篡改）*/
#define OTA_VERIFY_ERR_HW        (-4)  /**< 硬件型号不匹配（防刷错型号）*/
#define OTA_VERIFY_ERR_KEY       (-5)  /**< 内置公钥解析失败（固件构建问题）*/

/**
 * @brief   本设备的硬件型号（编译期可覆盖）
 * @note    与 OTA 包包头里的 hw_type 比对，防止把别的型号的固件刷进来。
 *          ★ 这条检查不属"密码学安全"范畴，但同属"拒绝坏固件"，
 *          放在验签这一道关里最省心（一处拒绝，不用各调用方都记得查）。
 *          MVP 先用板级宏，将来可改为读 /proc/device-tree/model。
 */
#ifndef OTA_HW_TYPE
#define OTA_HW_TYPE             "RV1126B"
#endif

/**
 * @brief   验签 OTA 包（生产入口：用内置公钥 + 校验硬件型号）
 * @param   str_pkg_path  包路径
 * @return  OTA_VERIFY_OK 或 OTA_VERIFY_ERR_*
 */
int32_t ota_verify_pkg(const char *str_pkg_path);

/**
 * @brief   验签（可指定公钥与硬件型号，供测试/多型号场景）
 * @param   str_pkg_path  包路径
 * @param   pu8_der       公钥 DER（SubjectPublicKeyInfo 格式）
 * @param   st_der_len    DER 长度
 * @param   str_hw_type   期望的硬件型号；**传 NULL 则跳过该检查**
 * @return  OTA_VERIFY_OK 或 OTA_VERIFY_ERR_*
 *
 * @note    ★ 公钥以参数传入而非只用内置的，是为了让单测能
 *          "现场生成一对密钥 → 签名 → 验签"，从而形成一个
 *          独立于实现的正/负用例闭环。
 *          内置公钥的路径由 ota_verify_pkg() 走同一个实现。
 */
int32_t ota_verify_pkg_ex(const char *str_pkg_path,
                          const uint8_t *pu8_der, size_t st_der_len,
                          const char *str_hw_type);

/**
 * @brief   自检：内置公钥能否被正确解析
 * @return  OTA_VERIFY_OK / OTA_VERIFY_ERR_KEY
 * @note    ★ 为什么值得单独做：内置公钥是"编译期嵌进固件"的字节数组，
 *          若生成脚本出错（比如把私钥或 PEM 文本嵌进来），
 *          症状是"所有 OTA 都验签失败"—— 现场会以为是服务端问题，
 *          排查方向完全错。启动时自检一次可以把问题钉在固件侧。
 */
int32_t ota_verify_selftest(void);

/**
 * @brief   计算一段字节的 SHA256（hex 小写输出）
 * @param   pu8_data   数据
 * @param   st_len     长度
 * @param   str_hex    出参，至少 65 字节
 * @return  0 成功；-1 失败
 * @note    供日志打印"签名对象摘要"用，便于与打包侧比对。
 */
int32_t ota_verify_sha256_hex(const uint8_t *pu8_data, size_t st_len,
                              char str_hex[65]);

#ifdef __cplusplus
}
#endif

#endif /* OTA_VERIFY_H_ */
