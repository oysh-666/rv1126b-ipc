/**
 * @file    ota_test_pkg.h
 * @brief   单测用 v2 加密 OTA 包构造器
 *
 * 单测直接构造的是"包头 + 加密扩展 + 分块密文"的 body（不含签名）。
 * 签名由各测试已有的独立签名代码追加，因此测试仍能独立验证签名边界。
 *
 * 真实打包由 Python 的 tools/build_ota_pkg.py / ota_pkg_format.py 完成；
 * 本测试辅助器调用同一套加密实现，只负责把 C 测试里的数据落盘并调用
 * 测试打包脚本。设备侧的解密/验签由各测试独立覆盖。
 */

#ifndef OTA_TEST_PKG_H_
#define OTA_TEST_PKG_H_

#include <stdint.h>

/** 单测设备密钥路径（run_unit_tests.sh 生成） */
#define OTA_TEST_DEVICE_PUBKEY  "/tmp/ut_ota_device/ota_device_public.pem"

/** 单测打包脚本（以 app/ 为当前目录运行） */
#define OTA_TEST_PKG_SCRIPT     "tests/unit/ota/ota_test_pkg.py"

/** 一个待打包的条目 */
typedef struct
{
    const char    *str_name;      /**< 条目名，如 boot / rootfs */
    const uint8_t *pu8_data;      /**< 明文数据 */
    uint32_t       u32_size;      /**< 明文长度 */
    const char    *str_md5_hex;   /**< 可选：MD5 hex（差分包传还原后的 MD5）*/
} ota_test_item_t;

/**
 * @brief   生成一个未签名的 v2 加密包
 * @param   str_out_path  输出路径
 * @param   str_version   版本号
 * @param   str_hw_type   硬件型号
 * @param   pst_items     条目数组
 * @param   u32_count     条目数（1..4）
 * @return  0 成功；-1 失败
 */
int32_t ota_test_pkg_write(const char *str_out_path,
                           const char *str_version,
                           const char *str_hw_type,
                           const ota_test_item_t *pst_items,
                           uint32_t u32_count);

/**
 * @brief   同 ota_test_pkg_write，但显式指定设备公钥（用于错误密钥测试）
 * @return  0 成功；-1 失败
 */
int32_t ota_test_pkg_write_key(const char *str_out_path,
                               const char *str_version,
                               const char *str_hw_type,
                               const ota_test_item_t *pst_items,
                               uint32_t u32_count,
                               const char *str_device_pubkey);

#endif /* OTA_TEST_PKG_H_ */
