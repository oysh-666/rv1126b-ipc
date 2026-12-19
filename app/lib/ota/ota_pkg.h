/**
 * @file    ota_pkg.h
 * @brief   OTA 升级包格式解析 + 分区写入
 * @author  oysh
 * @date    2026-09-23
 *
 * ===================== 包格式 =====================
 *
 * 与打包脚本 tools/build_ota_pkg.py 一一对应，**任何一侧改动必须同步**：
 *
 * @code
 *   ┌──────────────────────────────────────────┐ 偏移 0
 *   │ 包头（固定 208 字节）                      │
 *   │   magic[8]      "RKOTA01\0"              │
 *   │   version[16]   版本号字符串               │
 *   │   hw_type[16]   硬件型号（防刷错型号砖机）   │
 *   │   pkg_size      u32  包总长               │
 *   │   item_count    u32  子镜像数（≤4）        │
 *   │   items[4] × 40 字节                      │
 *   │     name[16]    如 "boot" / "rootfs"      │
 *   │     offset      u32  在包内的字节偏移       │
 *   │     size        u32  镜像字节数            │
 *   │     md5[16]     该镜像内容的 MD5（二进制）   │
 *   ├──────────────────────────────────────────┤ 偏移 208
 *   │  子镜像数据（boot.img / rootfs.img ...）    │
 *   ├──────────────────────────────────────────┤
 *   │  sig_size  u32                            │  ← 签名扩展（见 ota_verify.h）
 *   │  signature 256 字节（RSA-2048）            │
 *   └──────────────────────────────────────────┘
 * @endcode
 *
 * @par 为什么长度字段都是 u32 而不是 u64
 * 单包上限 4GB。rootfs 镜像实测约 400MB，余量充足；
 * 而 u32 让包头结构天然紧凑（208 字节）且不需要考虑对齐/padding 差异，
 * 这在与 Python 打包脚本交换二进制时很关键 —— Python 的 `struct.pack("<I")`
 * 与本文件的 `uint32_t` 在小端机器上字节完全相同。
 *
 * @par 为什么包头是 208 而不是 128
 * 旧版注释写"固定 128 字节"，但实际计算是 8+16+16+4+4+4×40 = 208。
 * 这种"注释与代码不符"在协议对接时最致命（按注释算偏移必然错位），
 * 故此处显式写出算式。
 */

#ifndef OTA_PKG_H_
#define OTA_PKG_H_

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OTA_PKG_MAGIC       "RKOTA01"   /**< 8 字节含结尾 '\0' */
#define OTA_PKG_ITEM_SIZE   40u         /**< 单个子镜像条目字节数 */
#define OTA_PKG_MAX_ITEMS   4u          /**< 最多 4 个子镜像 */
#define OTA_PKG_NAME_LEN    16u         /**< 名字字段长度 */

/** 包头总长（见文件头算式，不要改成 128）*/
#define OTA_PKG_HDR_SIZE    (8u + 16u + 16u + 4u + 4u + \
                             (OTA_PKG_MAX_ITEMS * OTA_PKG_ITEM_SIZE))

/**
 * @brief   单个子镜像条目
 * @note    ★ `__attribute__((packed))` 而非 `#pragma pack`：
 *          后者在某些编译器/优化级别下对嵌套结构表现不一致，
 *          而 packed 属性是 GCC 明确的语义。
 */
typedef struct __attribute__((packed))
{
    char     ac_name[OTA_PKG_NAME_LEN];  /**< 名字，不足补 '\0' */
    uint32_t u32_offset;                 /**< 在包内的字节偏移 */
    uint32_t u32_size;                   /**< 镜像字节数 */
    uint8_t  au8_md5[16];                /**< 内容 MD5（二进制，非 hex）*/
} ota_pkg_item_t;

/**
 * @brief   OTA 包头
 */
typedef struct __attribute__((packed))
{
    char           ac_magic[8];          /**< "RKOTA01\0" */
    char           ac_version[16];       /**< 版本号 */
    char           ac_hw_type[16];       /**< 硬件型号 */
    uint32_t       u32_pkg_size;         /**< 包总长（不含签名扩展）*/
    uint32_t       u32_item_count;       /**< 子镜像数 */
    ota_pkg_item_t ast_items[OTA_PKG_MAX_ITEMS];
} ota_pkg_header_t;

/*
 * ★ 编译期把关：包头必须恰好 208 字节。
 *   若有人改了字段或对齐，这里直接编译失败 ——
 *   而不是等到板子上解析出错偏移（那时极难定位）。
 *   Python 打包脚本的 struct.calcsize("<8s16s16sII") + 4*40 也必须是 208。
 */
#if (OTA_PKG_HDR_SIZE != 208u)
#error "OTA 包头必须是 208 字节，与 tools/build_ota_pkg.py 的打包格式不符"
#endif

/** 校验包头合法性（magic / 数量 / 长度自洽）*/
int32_t ota_pkg_check_header(const ota_pkg_header_t *pst_hdr);

/** 差分包子镜像名的后缀（与 tools/build_ota_diff.py 约定）*/
#define OTA_PKG_DIFF_SUFFIX     "_diff"

/**
 * @brief   判断包头描述的是不是差分升级包
 * @return  1 是；0 否（含 NULL / 条目名异常）
 *
 * @note    ★★ 为什么需要它：**两类包的 md5 字段含义不同** ——
 * @code
 *   全量包：md5 = 该条目【数据本身】的 MD5
 *           → 取数据用 ota_pkg_extract（它顺带比对，能发现包内损坏）
 *   差分包：md5 = 【还原后新镜像】的 MD5（不是补丁数据的！）
 *           → 取数据**必须**用 ota_pkg_extract_raw，比对必然失败
 * @endcode
 *          调用方若对差分包用了 ota_pkg_extract，会拿"补丁数据"去比对
 *          "新镜像的 MD5" → **必然不等** → 把好包报成"内容损坏/被篡改"。
 *          （真机上撞到过：`ota_main verify <差分包>` 恒失败，
 *            而实际包完全正常，误导现场去查服务端。）
 *
 *          ★ 判据用条目名后缀，因为它是两侧唯一稳定的约定。
 */
int32_t ota_pkg_is_diff(const ota_pkg_header_t *pst_hdr);

/**
 * @brief   读包文件头
 * @return  0 成功；-1 打不开/读不全/校验失败
 */
int32_t ota_pkg_parse(const char *str_pkg_path, ota_pkg_header_t *pst_hdr);

/**
 * @brief   按名字从包里取子镜像到内存
 * @param   str_pkg_path  包路径
 * @param   str_name      "boot" / "rootfs"
 * @param   ppu8_data     出参：malloc 的缓冲（调用方 free）
 * @param   pu32_size     出参：镜像字节数
 * @return  0 成功；-1 失败（未找到/读错误/内存不足）
 * @note    ★ 用出参返回大小而不是"返回 long 当长度"：
 *          旧版把 -1 当错误码、正数当长度，但这让"0 字节镜像"
 *          无法与错误区分。分区镜像不可能是 0 字节，
 *          但把"错误"与"合法值"混在同一返回值里是不该留的隐患。
 */
int32_t ota_pkg_extract(const char *str_pkg_path, const char *str_name,
                        uint8_t **ppu8_data, uint32_t *pu32_size);

/**
 * @brief   判断包里是否存在某个子镜像（只读包头，不读数据）
 * @return  1 存在；0 不存在 / 包损坏 / 参数非法
 * @note    ★★ 为什么需要"先问有没有，再取数据"：
 *          可选镜像（如 uboot）允许不出现在包里 —— 纯应用升级
 *          （只改 rootfs）是合法且常见的场景。
 *          但 `ota_pkg_extract()` 对"没这条目"和"有但读坏了"都返回 -1，
 *          调用方无法区分。用本函数先探测就能分开：
 *            has_item == 0 → 跳过（正常，可选镜像）
 *            has_item == 1 → extract 失败 = 包损坏，必须中止
 */
int32_t ota_pkg_has_item(const char *str_pkg_path, const char *str_name);

/**
 * @brief   按条目下标取子镜像（供遍历全部条目用）
 * @return  0 成功；-1 失败
 */
int32_t ota_pkg_extract_index(const char *str_pkg_path,
                              const ota_pkg_header_t *pst_hdr,
                              uint32_t u32_index,
                              uint8_t **ppu8_data, uint32_t *pu32_size);

/**
 * @brief   提取条目，但**不校验内容 MD5**（差分包用）
 *
 * @param   str_pkg_path  包路径
 * @param   str_name      条目名
 * @param   ppu8_data     出参：malloc 的缓冲（调用方 free）
 * @param   pu32_size     出参：字节数
 * @return  0 成功；-1 失败
 *
 * @note    ★★ 必须用本函数提取差分包，**不能**用 `ota_pkg_extract`：
 *          包头 `md5` 字段在两类包里含义不同 ——
 *            全量包：该条目**数据本身**的 MD5（extract 会比对它）
 *            差分包：**还原后新镜像**应有的 MD5（不是补丁数据的！
 *                    它是给设备做"base 用对了没"的验收，因为 bsdiff
 *                    算法本身不校验 base，用错 base 会静默产出错结果）
 *          用 extract 会拿补丁数据去比对，**永远不相等** → 永远提取失败。
 *
 *          ⚠️ 代价：本函数不做内容校验。差分包的完整性由另两层保证：
 *             ① 整包验签（覆盖包头 + 补丁数据）② 还原后比对 md5 字段。
 */
int32_t ota_pkg_extract_raw(const char *str_pkg_path, const char *str_name,
                            uint8_t **ppu8_data, uint32_t *pu32_size);

/**
 * @brief   把镜像写入分区，并回读校验 MD5
 * @param   str_part_path  如 "/dev/disk/by-partlabel/boot_b"
 * @param   pu8_data       镜像数据
 * @param   u32_size       字节数
 * @return  0 成功（写入并校验一致）；-1 失败
 *
 * @note    ★★ 为什么必须"回读校验"而不是写完就信
 *          写块设备的 write() 返回成功**不代表数据落盘正确**：
 *          eMMC 可能有坏块重映射、掉电导致写入不完整。
 *          OTA 写错槽 = 设备变砖，所以必须回读确认。
 *
 * @note    ★★ 为什么回读只算 u32_size 字节而不是整个分区
 *          分区比镜像大（boot 分区 64M，boot.img 约 14M）。
 *          若回读整个分区算 MD5，必然与镜像的 MD5 不同 ——
 *          旧项目在这里踩过坑，浪费了排查时间。
 */
int32_t ota_write_partition(const char *str_part_path,
                            const uint8_t *pu8_data, uint32_t u32_size);

/**
 * @brief   查询块设备（分区）的容量字节数
 * @param   str_part_path  如 "/dev/disk/by-partlabel/uboot_a"
 * @param   pu64_size      出参：容量（字节）
 * @return  0 成功；-1 失败（打不开 / 不是块设备 / ioctl 不支持）
 *
 * @note    ★★ 写分区前必须查容量：`uboot_a` 只有 4MB，若 uboot.img 超了，
 *          `write()` 会**越界写到紧邻的下一个分区**（uboot_b 或 misc）——
 *          块设备写操作没有边界检查。
 *          症状是"升级后 misc 坏了 → 设备起不来"，根因只是"新版
 *          U-Boot 大了 100KB"，事后归因极难。
 *
 *          ⚠️ 用 BLKGETSIZE64 而不是 lseek(SEEK_END)：块设备上 lseek 到
 *          末尾不报错也不返回真实大小，用它做校验等于没校验。
 *          ⚠️ 失败时调用方应**跳过**校验（普通文件不是块设备），
 *          而不是"猜一个大小"。
 */
int32_t ota_partition_capacity(const char *str_part_path, uint64_t *pu64_size);

/**
 * @brief   校验分区当前内容是否等于给定镜像（不写入）
 * @return  0 一致；1 不一致；-1 出错
 * @note    用于"升级前判断是否已经是目标版本，避免无谓写入"。
 *          写 eMMC 有寿命代价，能跳过就跳过。
 */
int32_t ota_partition_matches(const char *str_part_path,
                              const uint8_t *pu8_data, uint32_t u32_size);

/**
 * @brief   取当前分区的实际数据长度（按尾部的零字节裁剪）
 * @param   str_part_path  分区路径
 * @param   pu64_size      出参：镜像字节数（跳过尾部全零）
 * @return  0 成功；-1 失败
 *
 * @note    ★ 差分升级必需：服务端要拿"设备当前槽的实际镜像"做 base
 *          来生成差分包。若传整个分区（含尾部大量 \0），
 *          服务端算出的 diff 会与被升级方的 base 不匹配。
 *          旧项目实测：用整分区做 base，差分还原后 MD5 校验失败。
 * @note    ★ 为什么按"尾部零字节"裁剪是安全的：
 *          真实镜像（boot.img/rootfs.squashfs）末尾不会是长串零，
 *          而空分区必然是全零。取最后一个非零字节后一位作为长度，
 *          对该用途足够可靠。**不用它做完整性判断**（那要看 MD5）。
 */
int32_t ota_partition_used_size(const char *str_part_path,
                                uint64_t *pu64_size);

/**
 * @brief   把分区内容备份到文件（升级前保存旧槽，手动恢复兜底）
 * @return  0 成功；-1 失败
 */
int32_t ota_backup_partition(const char *str_part_path, const char *str_save_path);

#ifdef __cplusplus
}
#endif

#endif /* OTA_PKG_H_ */
