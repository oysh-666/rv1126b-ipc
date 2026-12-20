/**
 * @file    ota_diff.c
 * @brief   OTA 差分升级实现
 * @author  oysh
 * @date    2026-09-23
 *
 * 流程与设计理由见 ota_diff.h。本文件是编排层，能力全部复用：
 *   ota_download（下载）/ ota_pkg（解析包）/ ota_verify（验签）
 *   bspatch（还原）/ ota_pkg（写分区）/ ota_slot（切槽）/ ota_state（状态）
 */

#include "lib/ota/ota_diff.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/reboot.h>
#include "bspatch.h"
#include "lib/log/cam_log.h"
#include "lib/ota/ota_server.h"
#include "lib/ota/ota_download.h"
#include "lib/ota/ota_file.h"
#include "lib/ota/ota_layout.h"
#include "lib/ota/ota_md5.h"
#include "lib/ota/ota_pkg.h"
#include "lib/ota/ota_slot.h"
#include "lib/ota/ota_state.h"
#include "lib/ota/ota_verify.h"
#include "lib/ota/ota_version.h"

/*==================================================================
 * 差分还原的一次性中间产物
 *
 * ★ 全部放 OTA_TMP_DIR（tmpfs）：它们是本地 CPU 算出来的，
 *   丢了重算只要十几秒，不值得占 /userdata。
 *   也正因为"重启即丢"，差分路径**不需要**断电续升 ——
 *   需要续传的是网络下载来的差分包，它放在持久分区。
 *==================================================================*/

/** patch / base 按差分条目名（boot_diff 等）动态拼名，见 restore_one */

/** bspatch 还原出的新镜像（待写入目标槽）*/
#define DIFF_NEW_UBOOT      OTA_TMP_DIR "/ota_diff_uboot_new.img"
#define DIFF_NEW_BOOT       OTA_TMP_DIR "/ota_diff_boot_new.img"
#define DIFF_NEW_ROOTFS     OTA_TMP_DIR "/ota_diff_rootfs_new.img"

/*==================================================================
 * 分区 ↔ 文件（bspatch 需要文件做 base）
 *==================================================================*/

/**
 * @brief   把分区内容读成文件（只读"有效长度"，不读整个分区）
 * @param   str_part   分区设备路径
 * @param   str_out    输出文件
 * @param   u64_len    要读的长度；0 = 从分区内容自动判断
 * @return  0 成功；-1 失败
 *
 * @note    ★★ 必须"只读有效长度"：rootfs 分区 384MB，而里面的 squashfs
 *          只有 17MB —— 整分区读会把 /tmp（tmpfs）撑爆且多花十几秒。
 *          自动判断：squashfs superblock 的 bytes_used（偏移 40，u64 小端）。
 */
static int32_t part_to_file(const char *str_part, const char *str_out,
                            uint64_t u64_len)
{
    uint8_t  au8_hdr[64];
    FILE    *pst_in;
    FILE    *pst_out;
    uint8_t  au8_buf[65536];
    uint64_t u64_remain;
    int32_t  s32_ret = -1;

    pst_in = fopen(str_part, "rb");
    if (NULL == pst_in)
    {
        CAM_LOG("ota_diff: open partition %s failed: %s", str_part, strerror(errno));
        return -1;
    }

    /* ---- 自动判断有效长度 ---- */
    if (0u == u64_len)
    {
        size_t st_got = fread(au8_hdr, 1u, sizeof(au8_hdr), pst_in);

        (void)fseek(pst_in, 0, SEEK_SET);

        if ((sizeof(au8_hdr) == st_got) &&
            ('h' == au8_hdr[0]) && ('s' == au8_hdr[1]) &&
            ('q' == au8_hdr[2]) && ('s' == au8_hdr[3]))
        {
            /* squashfs superblock：magic "hsqs"@0，bytes_used@40（u64 LE）*/
            u64_len = (uint64_t)au8_hdr[40]
                    | ((uint64_t)au8_hdr[41] << 8)
                    | ((uint64_t)au8_hdr[42] << 16)
                    | ((uint64_t)au8_hdr[43] << 24)
                    | ((uint64_t)au8_hdr[44] << 32)
                    | ((uint64_t)au8_hdr[45] << 40)
                    | ((uint64_t)au8_hdr[46] << 48)
                    | ((uint64_t)au8_hdr[47] << 56);

            CAM_LOG("ota_diff: %s is squashfs, used size %llu"
                    "bytes",
                    str_part, (unsigned long long)u64_len);
        }
        else
        {
            /* 不是 squashfs（比如 boot）：无法自动判断。
             * ★ 这里必须有兜底 —— 返回失败而不是"猜一个值"。
             *   猜错会让 bspatch 的 base 错误 → 还原结果必然错。*/
            CAM_LOG("ota_diff: %s is not squashfs, an explicit length is required",
                    str_part);
            (void)fclose(pst_in);
            return -1;
        }
    }

    if (0u == u64_len)
    {
        (void)fclose(pst_in);
        return -1;
    }

    pst_out = fopen(str_out, "wb");
    if (NULL == pst_out)
    {
        CAM_LOG("ota_diff: create %s failed: %s", str_out, strerror(errno));
        (void)fclose(pst_in);
        return -1;
    }

    u64_remain = u64_len;
    while (u64_remain > 0u)
    {
        size_t st_want = (u64_remain < sizeof(au8_buf)) ? (size_t)u64_remain
                                                       : sizeof(au8_buf);
        size_t st_got = fread(au8_buf, 1u, st_want, pst_in);

        if (0u == st_got)
        {
            CAM_LOG("ota_diff: read %s interrupted (%llu bytes"
                    "left)", str_part,
                    (unsigned long long)u64_remain);
            goto done;
        }

        if (st_got != fwrite(au8_buf, 1u, st_got, pst_out))
        {
            CAM_LOG("ota_diff: write %s failed: %s", str_out, strerror(errno));
            goto done;
        }

        u64_remain -= st_got;
    }

    s32_ret = 0;

done:
    (void)fclose(pst_out);
    (void)fclose(pst_in);
    return s32_ret;
}

/**
 * @brief   从差分包里提取一个 diff 条目成文件（bspatch 的输入是文件）
 * @return  0 成功；-1 失败
 *
 * @note    ★★ 必须用 `ota_pkg_extract_raw`，**不能**用 `ota_pkg_extract`：
 *          包头 md5 字段在差分包里是【还原后新镜像】的 MD5，
 *          不是补丁数据的 MD5 —— 用 extract 会拿补丁去比对，永远不相等。
 *          安全由另两层保证：① 整包验签 ② 还原后比对 md5 字段。
 */
static int32_t extract_item_to_file(const char *str_pkg, const char *str_name,
                                    const char *str_out)
{
    uint8_t *pu8_data = NULL;
    uint32_t u32_size = 0u;
    FILE    *pst_file;
    int32_t  s32_ret = -1;

    if (0 != ota_pkg_extract_raw(str_pkg, str_name, &pu8_data, &u32_size))
    {
        return -1;
    }

    pst_file = fopen(str_out, "wb");
    if (NULL != pst_file)
    {
        if (u32_size == fwrite(pu8_data, 1u, u32_size, pst_file))
        {
            s32_ret = 0;
        }
        (void)fclose(pst_file);
    }

    free(pu8_data);
    return s32_ret;
}

/**
 * @brief   从包头里取某条目的"期望 MD5"（还原后校验用）
 * @return  0 成功；-1 未找到
 */
static int32_t find_item_md5(const ota_pkg_header_t *pst_hdr,
                             const char *str_name, uint8_t au8_md5[16])
{
    uint32_t u32_i;

    for (u32_i = 0u; u32_i < pst_hdr->u32_item_count; u32_i++)
    {
        if (0 == strncmp(pst_hdr->ast_items[u32_i].ac_name, str_name,
                         OTA_PKG_NAME_LEN))
        {
            (void)memcpy(au8_md5, pst_hdr->ast_items[u32_i].au8_md5, 16u);
            return 0;
        }
    }

    return -1;
}

/**
 * @brief   单个分区的差分还原 + 校验（不写分区）
 * @param   str_pkg         差分包路径
 * @param   str_item        差分条目名（"boot_diff" / "rootfs_diff" / "uboot_diff"）
 * @param   str_base        base 来源：镜像文件或分区设备（由 b_base_is_file 区分）
 * @param   u64_base_len    base 读取长度（0 = 自动判断 squashfs；仅分区来源用）
 * @param   b_base_is_file  1 = str_base 已是镜像文件（自测路径）；0 = 分区设备
 * @param   str_new_out     出参：还原出的新镜像文件
 * @return  OTA_DIFF_OK / OTA_DIFF_ERR_*
 *
 * @note    ★ 自测与真升级共用本函数（只差 base 来源），所以"还原 + 校验"
 *          只有一份实现 —— 否则会出现"修了生产路径却漏了自测路径"。
 */
static int32_t restore_one(const char *str_pkg, const char *str_item,
                           const char *str_base_or_part, uint64_t u64_base_len,
                           int32_t b_base_is_file,
                           const char *str_new_out)
{
    ota_pkg_header_t st_hdr;
    char             ac_patch[512];
    char             ac_base[512];
    uint8_t          au8_expect[16];
    uint8_t          au8_got[16];
    char             str_exp[33];
    char             str_got[33];

    /* ---- ① 取"期望的新镜像 MD5" ---- */
    if (0 != ota_pkg_parse(str_pkg, &st_hdr))
    {
        return OTA_DIFF_ERR_VERIFY;
    }
    if (0 != find_item_md5(&st_hdr, str_item, au8_expect))
    {
        CAM_LOG("ota_diff: diff package has no item '%s'", str_item);
        return OTA_DIFF_ERR_VERIFY;
    }

    /* ---- ② 取出补丁数据成文件（bspatch 的输入是文件）---- */
    (void)snprintf(ac_patch, sizeof(ac_patch), OTA_TMP_DIR "/ota_%s.patch",
                   str_item);
    if (0 != extract_item_to_file(str_pkg, str_item, ac_patch))
    {
        CAM_LOG("ota_diff: extract '%s' failed", str_item);
        return OTA_DIFF_ERR_VERIFY;
    }

    /* ---- ③ 准备 base（bspatch 的另一个输入）---- */
    (void)snprintf(ac_base, sizeof(ac_base), OTA_TMP_DIR "/ota_%s.base",
                   str_item);

    if (0 != b_base_is_file)
    {
        /* 自测：base 已经是文件，拷成临时文件用。
         * ⚠️ 拷而不是直接用：不改动调用方的输入文件。*/
        if (0 != ota_file_copy(str_base_or_part, ac_base))
        {
            CAM_LOG("ota_diff: copy base %s failed", str_base_or_part);
            (void)unlink(ac_patch);
            return OTA_DIFF_ERR_IO;
        }
    }
    else if (0 != part_to_file(str_base_or_part, ac_base, u64_base_len))
    {
        (void)unlink(ac_patch);
        return OTA_DIFF_ERR_IO;
    }

    /* ---- ④ bspatch 还原 ---- */
    if (0 != bspatch_file(ac_base, str_new_out, ac_patch))
    {
        CAM_LOG("ota_diff: '%s' restore failed (base does not match the diff package?)", str_item);
        (void)unlink(ac_patch);
        (void)unlink(ac_base);
        return OTA_DIFF_ERR_RESTORE;
    }

    (void)unlink(ac_patch);
    (void)unlink(ac_base);

    /* ---- ⑤ ★★ 校验还原结果 ----
     *   这一步是**唯一**的验收关口。
     *   bsdiff 算法本身不校验 base —— 用错 base 会静默产出错误结果。
     *   所以必须拿"差分包声明的期望 MD5"比对。*/
    if (0 != ota_md5_file(str_new_out, au8_got))
    {
        CAM_LOG("ota_diff: compute MD5 of %s failed", str_new_out);
        return OTA_DIFF_ERR_IO;
    }

    ota_md5_to_hex(au8_got, str_got);
    ota_md5_to_hex(au8_expect, str_exp);

    if (0 != strcmp(str_exp, str_got))
    {
        CAM_LOG_NOTICE("ota_diff: * '%s' restored MD5 mismatch (expect %s got %s) -- the base does not match the diff package,"
                "fall back to full",
                str_item, str_exp, str_got);
        (void)unlink(str_new_out);
        return OTA_DIFF_ERR_RESTORE;
    }

    CAM_LOG("ota_diff: '%s' restore OK (MD5 %s)", str_item, str_got);

    return OTA_DIFF_OK;
}

/*==================================================================
 * 自测
 *==================================================================*/

int32_t ota_diff_selftest(const char *str_diff_pkg,
                          const char *str_base_boot,
                          const char *str_base_rootfs)
{
    /* 不带 U-Boot 的自测 = _ex 的退化调用（base_uboot 传 NULL 即跳过）。
     * ★ 转调而不是另抄一份还原流程：自测与真升级必须共用同一套
     *   "还原 + 校验"实现，否则会出现"修了生产路径却漏了自测路径" ——
     *   而自测恰恰是现场排查用的工具，它的结论必须与真实升级一致。*/
    return ota_diff_selftest_ex(str_diff_pkg, NULL, str_base_boot,
                                str_base_rootfs);
}

/**
 * @brief   差分自测（带 U-Boot）
 * @param   str_diff_pkg    差分包路径
 * @param   str_base_uboot  base uboot.img（可为 NULL → 跳过 U-Boot 部分）
 * @param   str_base_boot   base boot.img
 * @param   str_base_rootfs base rootfs.img
 * @return  OTA_DIFF_OK 或错误码
 *
 * @note    ★★ 单独开一个带 U-Boot 的入口而不改原签名（原函数已被测试与
 *          排查文档引用）。U-Boot 的 base 来自**分区**，最容易"长度取错"，
 *          那种错在真升级上表现为"每次都回落全量"。
 */
int32_t ota_diff_selftest_ex(const char *str_diff_pkg,
                             const char *str_base_uboot,
                             const char *str_base_boot,
                             const char *str_base_rootfs)
{
    int32_t s32_ret;

    if ((NULL == str_diff_pkg) || (NULL == str_base_boot) ||
        (NULL == str_base_rootfs))
    {
        return OTA_DIFF_ERR_PARAM;
    }

    if (0 != ota_pkg_parse(str_diff_pkg, &(ota_pkg_header_t){0}))
    {
        return OTA_DIFF_ERR_VERIFY;
    }

    /* ---- U-Boot（可选）---- */
    if (NULL != str_base_uboot)
    {
        s32_ret = restore_one(str_diff_pkg, OTA_DIFF_ITEM_UBOOT,
                              str_base_uboot, 0u, 1, DIFF_NEW_UBOOT);
        if (OTA_DIFF_OK != s32_ret)
        {
            CAM_LOG("ota_diff: selftest uboot failed (ret=%d)", s32_ret);
            (void)unlink(DIFF_NEW_UBOOT);
            return s32_ret;
        }
        CAM_LOG("ota_diff: selftest uboot OK");
        (void)unlink(DIFF_NEW_UBOOT);
    }

    /* ---- boot / rootfs（复用原函数）---- */
    s32_ret = restore_one(str_diff_pkg, OTA_DIFF_ITEM_BOOT, str_base_boot,
                          0u, 1, DIFF_NEW_BOOT);
    if (OTA_DIFF_OK != s32_ret)
    {
        CAM_LOG("ota_diff: selftest boot failed (ret=%d)", s32_ret);
        (void)unlink(DIFF_NEW_BOOT);
        return s32_ret;
    }
    CAM_LOG("ota_diff: selftest boot OK");

    s32_ret = restore_one(str_diff_pkg, OTA_DIFF_ITEM_ROOTFS, str_base_rootfs,
                          0u, 1, DIFF_NEW_ROOTFS);
    if (OTA_DIFF_OK != s32_ret)
    {
        CAM_LOG("ota_diff: selftest rootfs failed (ret=%d)", s32_ret);
        (void)unlink(DIFF_NEW_BOOT);
        (void)unlink(DIFF_NEW_ROOTFS);
        return s32_ret;
    }
    CAM_LOG("ota_diff: selftest rootfs OK");

    (void)unlink(DIFF_NEW_BOOT);
    (void)unlink(DIFF_NEW_ROOTFS);

    return OTA_DIFF_OK;
}

/**
 * @brief   把一个还原出的镜像文件写入目标槽分区
 * @param   str_img_file  还原出的镜像（如 DIFF_NEW_UBOOT）
 * @param   str_name      分区名前缀 "uboot" / "boot" / "rootfs"
 * @param   c_target      目标槽 'a' / 'b'
 * @return  OTA_DIFF_OK / OTA_DIFF_ERR_IO / OTA_DIFF_ERR_WRITE
 *
 * @note    ★ 三个镜像共用本函数，不再各写一份"打开→读入→写分区"。
 */
static int32_t write_restored_to_slot(const char *str_img_file,
                                      const char *str_name, char c_target)
{
    char      ac_part[256];
    uint8_t  *pu8_data = NULL;
    uint32_t  u32_size = 0u;
    FILE     *pst_file;
    long      s64_size;

    (void)snprintf(ac_part, sizeof(ac_part), "%s%s_%c",
                   OTA_PART_PREFIX, str_name, c_target);

    pst_file = fopen(str_img_file, "rb");
    if (NULL == pst_file)
    {
        ota_state_log("diff: open the restored %s failed", str_name);
        return OTA_DIFF_ERR_IO;
    }

    (void)fseek(pst_file, 0, SEEK_END);
    s64_size = ftell(pst_file);
    (void)fseek(pst_file, 0, SEEK_SET);
    if (s64_size <= 0)
    {
        (void)fclose(pst_file);
        return OTA_DIFF_ERR_IO;
    }

    u32_size = (uint32_t)s64_size;
    pu8_data = (uint8_t *)malloc(u32_size);
    if ((NULL == pu8_data) ||
        (u32_size != fread(pu8_data, 1u, u32_size, pst_file)))
    {
        free(pu8_data);
        (void)fclose(pst_file);
        return OTA_DIFF_ERR_IO;
    }
    (void)fclose(pst_file);

    /* ★ 容量校验：与全量路径 ota_agent 的 write_item_to_slot 同样的理由。
     *   `uboot_a` / `uboot_b` 各只有 4MB，写超了会静默越界覆盖
     *   紧邻分区（misc！）——块设备写操作没有边界检查。
     *   容量查不到时（非块设备）跳过校验，不猜值。*/
    {
        uint64_t u64_cap = 0u;

        if ((0 == ota_partition_capacity(ac_part, &u64_cap)) &&
            ((uint64_t)u32_size > u64_cap))
        {
            ota_state_log("diff: * image %u bytes exceeds %s capacity %llu bytes, write refused (it would run into the"
                          "adjacent"
                          "partition)",
                          u32_size, ac_part, (unsigned long long)u64_cap);
            free(pu8_data);
            return OTA_DIFF_ERR_WRITE;
        }
    }

    /* ★★ 内容已一致则跳过写入（与全量路径行为对齐）。
     *
     *   典型场景：版本号变了但镜像内容没变 → 白写 34MB，白耗 eMMC 寿命。
     *   ⚠️ 判据必须比 MD5，不能用"文件大小相同"（大小相同内容不同是常态）。*/
    {
        int32_t s32_same = ota_partition_matches(ac_part, pu8_data, u32_size);

        if (0 == s32_same)
        {
            ota_state_log("diff: %s already matches the restored image, skip write (saves %u bytes of eMMC"
                          "write)", ac_part, u32_size);
            free(pu8_data);
            return OTA_DIFF_OK;
        }
        /* ★ s32_same < 0 是"回读失败"，继续往下走尝试真写 ——
         *   不能因为读不了就跳过写（那会让该升级的分区没升）。
         *   真写之后 ota_write_partition 内部还会做回读校验。*/
    }

    if (0 != ota_write_partition(ac_part, pu8_data, u32_size))
    {
        free(pu8_data);
        ota_state_log("diff: write %s failed", ac_part);
        return OTA_DIFF_ERR_WRITE;
    }
    free(pu8_data);

    return OTA_DIFF_OK;
}

/*==================================================================
 * 待升级的三个镜像（表顺序 = 处理顺序 = 写盘顺序）
 *
 * ★ 表驱动而不是把同样的三段抄三遍：加/减一个镜像只改一行，
 *   顺序、长度、名字都只有唯一来源，不会出现"改了 boot 漏了 rootfs"。
 *==================================================================*/

typedef struct
{
    const char *str_item;       /**< 包内条目名（与 tools/build_ota_diff.py 一致）*/
    const char *str_part_name;  /**< 分区名前缀（拼上槽位即得分区节点）*/
    uint64_t    u64_base_len;   /**< base 读取长度；0 = 自动判断（squashfs）*/
    const char *str_new_path;   /**< 还原产物的落地路径 */
} diff_image_t;

static const diff_image_t gast_diff_images[] =
{
    { OTA_DIFF_ITEM_UBOOT,  "uboot",  (uint64_t)OTA_UBOOT_IMG_SIZE,
      DIFF_NEW_UBOOT  },
    { OTA_DIFF_ITEM_BOOT,   "boot",   (uint64_t)OTA_BOOT_IMG_SIZE,
      DIFF_NEW_BOOT   },
    { OTA_DIFF_ITEM_ROOTFS, "rootfs", 0u,
      DIFF_NEW_ROOTFS },
};

#define DIFF_IMAGE_COUNT    \
    (sizeof(gast_diff_images) / sizeof(gast_diff_images[0]))

/**
 * @brief   把三个镜像逐个还原到 /tmp（不碰分区）
 * @param   c_base    base 来源槽 —— **当前正在运行的槽**
 * @param   c_target  还原结果的写入目标槽（这里还不写，仅用于日志）
 * @return  OTA_DIFF_OK / OTA_DIFF_NEED_FULL
 *
 * @note    ★★ base 取【当前运行槽】，不是备槽。
 *          理由见 ota_diff.h 的 "差分 base" 一节，核心三条：
 *          ① 首次部署没有备槽版本记录，用当前槽则天然可用；
 *          ② 回滚之后备槽是坏固件，用当前槽才能救回来；
 *          ③ 当前槽全程只读，base 永久稳定 —— 写盘写一半掉电后重试
 *             仍然正确（备槽做 base 时，半截内容会让重试必然失败）。
 *
 * @note    ★ 还原失败一律回落全量：它意味着"base 与包不匹配"或
 *          "服务端没给这个条目"，属于**差分用不了**（而非升级失败）。
 *          让全量流程去给最终结论，设备才不会卡在"差分包有问题"上。
 */
static int32_t restore_all_images(char c_base, char c_target)
{
    size_t st_i;

    for (st_i = 0u; st_i < DIFF_IMAGE_COUNT; st_i++)
    {
        const diff_image_t *pst_img = &gast_diff_images[st_i];
        char                ac_part[256];

        /* ★ base 读的是【当前运行槽】的分区内容 */
        (void)snprintf(ac_part, sizeof(ac_part), "%s%s_%c",
                       OTA_PART_PREFIX, pst_img->str_part_name, c_base);

        if (OTA_DIFF_OK != restore_one(OTA_DIFF_PKG_PATH, pst_img->str_item,
                                       ac_part, pst_img->u64_base_len, 0,
                                       pst_img->str_new_path))
        {
            ota_state_log("diff: %s restore failed (base = slot %c),"
                          " fall back to full",
                          pst_img->str_item, c_base);
            return OTA_DIFF_NEED_FULL;
        }
    }

    ota_state_log("diff: uboot/boot/rootfs restored in %s (base = slot %c,"
                  " target = slot %c)", OTA_TMP_DIR, c_base, c_target);
    return OTA_DIFF_OK;
}

/**
 * @brief   把还原出的三个镜像逐个写入目标槽
 * @return  OTA_DIFF_OK / OTA_DIFF_ERR_*
 * @note    ★ 还没切槽，所以任何一步失败都只是"升级没成功"，
 *          设备照旧从旧槽启动。
 */
static int32_t write_all_images(char c_target)
{
    size_t st_i;

    for (st_i = 0u; st_i < DIFF_IMAGE_COUNT; st_i++)
    {
        const diff_image_t *pst_img = &gast_diff_images[st_i];
        int32_t             s32_ret;

        s32_ret = write_restored_to_slot(pst_img->str_new_path,
                                         pst_img->str_part_name, c_target);
        if (OTA_DIFF_OK != s32_ret)
        {
            return s32_ret;
        }
    }

    ota_state_log("diff: uboot/boot/rootfs written to slot %c", c_target);
    return OTA_DIFF_OK;
}

/** @brief 删除差分流程的全部产物（差分包、下载断点、还原出的镜像） */
static void diff_cleanup(void)
{
    size_t st_i;

    (void)unlink(OTA_DIFF_PKG_PATH);
    (void)unlink(OTA_DIFF_DL_STATE_PATH);

    for (st_i = 0u; st_i < DIFF_IMAGE_COUNT; st_i++)
    {
        (void)unlink(gast_diff_images[st_i].str_new_path);
    }

    return;
}

int32_t ota_diff_upgrade(const char *str_server, int32_t b_reboot)
{
    char        ac_latest[OTA_VER_LEN];
    char        ac_cur[OTA_VER_LEN];
    char        ac_url[OTA_SERVER_URL_MAX];
    char        ac_target = '\0';
    int32_t     s32_cur;
    int32_t     s32_ret;

    if (NULL == str_server)
    {
        return OTA_DIFF_ERR_PARAM;
    }

    /* ---- ① 查最新版本（ota_server 内部做地址归一化）---- */
    s32_ret = ota_version_get_latest(str_server, ac_latest, sizeof(ac_latest));
    if (OTA_DIFF_OK != s32_ret)
    {
        ota_state_log("diff: query latest version failed, fall back to full");
        return OTA_DIFF_NEED_FULL;
    }
    CAM_LOG("ota_diff: server latest version = %s", ac_latest);

    /* ---- ② 读【当前运行版本】 = 差分 base 的依据 + 升级与否的判据 ----
     *
     *   ★★ 同一个值承担两个职责，但含义不同，不要混：
     *       · “要不要升级”-> 比 latest 和 cur（本步之后立即比）
     *       · “差分 base” -> 上报给服务端，并由 bspatch 读当前槽的分区内容
     *
     *   ★ 为什么 base 是当前槽而不是备槽（本设计 2026-11 修正）：
     *     ① 首次部署没有备槽版本记录 —— 用备槽当 base 就永远差分不了；
     *     ② 回滚后备槽是“起不来的坏固件” —— 此时用备槽当 base 必失败，
     *        而回滚后的设备恰恰最需要差分；
     *     ③ 当前槽全程只读，base 永恒稳定：写盘写到一半掉电后重试
     *        仍然正确（备槽做 base 时，半截内容会让重试必然失败）。
     *   ★ 代价：要求“当前槽内容 == 服务端版本库某一份”。
     *     对不上时只会在还原阶段被 MD5 拦住 -> 安全回落全量。*/
    if (0 != ota_version_get_current(ac_cur, sizeof(ac_cur)))
    {
        ota_state_log("diff: cannot read the running version (%s), fall back to full"
                      " (it is the diff base -- without it nothing can be restored)",
                      OTA_CUR_VER_PATH);
        return OTA_DIFF_NEED_FULL;
    }
    CAM_LOG("ota_diff: running version (diff base) = %s", ac_cur);

    /* ---- ③ 目标版本等于当前版本才跳过 ----
     *
     * ★★ The comparison MUST be against the RUNNING version.
     *    Comparing target against the standby slot makes the device upgrade
     *    again on every single boot (observed on the board: target=1.0.2,
     *    standby=1.0.0 -> re-flash + reboot forever).
     *
     *    Higher and lower versions are both valid targets: version switching
     *    intentionally supports rollback. No anti-rollback is enforced. */
    if (0 == ota_version_cmp(ac_latest, ac_cur))
    {
        ota_state_log("diff: target %s equals running %s, nothing to do",
                      ac_latest, ac_cur);
        return OTA_DIFF_UP_TO_DATE;
    }

    /* ---- ④ 确定目标槽 ---- */
    if (0 != ota_slot_probe())
    {
        ota_state_log("diff: misc not rw, fall back to full (let the full path report the error)");
        return OTA_DIFF_NEED_FULL;
    }

    s32_cur = ota_slot_get_current();
    if ((OTA_SLOT_A != s32_cur) && (OTA_SLOT_B != s32_cur))
    {
        return OTA_DIFF_NEED_FULL;
    }
    ac_target = (OTA_SLOT_A == (char)s32_cur) ? OTA_SLOT_B : OTA_SLOT_A;

    /* ---- ⑤ 下载差分包（from= 上报的是当前运行版本 = base）---- */
    if (OTA_SERVER_OK != ota_server_diff_url(str_server, ac_cur, ac_url,
                                             sizeof(ac_url)))
    {
        ota_state_log("diff: cannot build the diff url (base '%s'),"
                      " fall back to full", ac_cur);
        return OTA_DIFF_NEED_FULL;
    }

    ota_state_log("diff: download %s -> %s (base=%s, slot %c)", ac_url,
                  ac_latest, ac_cur, (char)s32_cur);

    /* ★★ 本地已下好的包若验签通过，就不重复下载（省几十 MB / 几十秒）。
     *
     *   ★ 判据必须是"验签通过"，**不能**用"文件存在"或"包头能解析"：
     *     包头在文件开头，只下到 10% 也能解析 → 会拿半截包去 bspatch，
     *     结果报"还原 MD5 不符"，真正原因（包是半截的）完全看不出来。
     *     验签覆盖整个 body + 尾部签名，才能区分"完整包"与"半截包"。
     *
     *   ⚠️ 不做版本比对（包内版本是生成时的 from→to，不足以匹配当前
     *     from_ver）—— 后续还原的 MD5 验收会兜住，不会写坏分区。*/
    if (0 == ota_verify_pkg(OTA_DIFF_PKG_PATH))
    {
        ota_state_log("diff: local package is already complete (signature OK), skip download");

        /* ★★ 必须清掉断点状态 —— 否则会踩 HTTP 416。
         *
         *   416 的成因：ota_download 用状态文件里的偏移发
         *   `Range: bytes=<偏移>-`。若状态说"已下 N 字节"而文件正好是
         *   N 字节（完整包），请求就变成"从文件末尾开始"，
         *   服务端按 RFC 7233 返回 **416 Range Not Satisfiable**。
         *
         *   本地复用分支既然已经确认包完整，断点就毫无意义；
         *   留着只会在下次真需要下载时触发 416，
         *   而 416 的症状是"下载失败"，看起来像网络/服务端问题。*/
        ota_download_clear_state(OTA_DIFF_DL_STATE_PATH);
    }
    else
    {
        s32_ret = ota_download(ac_url, OTA_DIFF_PKG_PATH, OTA_DIFF_DL_STATE_PATH,
                               NULL, NULL);
        if (OTA_DL_OK != s32_ret)
        {
            ota_state_log("diff: download failed (ret=%d), fall back to full", s32_ret);
            /* ★ 不删包：它可能是"下载了一部分"的半截文件，
             *   留着下次续传（断点状态也在持久分区，能接上）。
             *   删了会让每次断电都从零开始 —— 正是本次改动要解决的问题。*/
            return OTA_DIFF_NEED_FULL;
        }
    }

    /* ---- ⑥ 校验差分包（解析 + 签名）---- */
    if (0 != ota_pkg_parse(OTA_DIFF_PKG_PATH, &(ota_pkg_header_t){0}))
    {
        ota_state_log("diff: package parse failed, fall back to full");
        (void)unlink(OTA_DIFF_PKG_PATH);
        return OTA_DIFF_NEED_FULL;
    }

    /* ★ 差分包也必须验签：它是"将要写入 boot/rootfs 的数据来源"，
     *   不验签等于允许任何人对设备做任意代码执行 —— 与全量包
     *   同等级的安全要求，不因为"包小"而省掉。*/
    if (OTA_VERIFY_OK != ota_verify_pkg(OTA_DIFF_PKG_PATH))
    {
        ota_state_log("** diff: signature verify failed, refused (may be"
                      " tampered)");
        (void)unlink(OTA_DIFF_PKG_PATH);
        return OTA_DIFF_ERR_VERIFY;
    }
    ota_state_log("diff: package verify passed");

    /* ---- ⑦ 还原三个镜像（base = 当前槽，产物在 /tmp）---- */
    s32_ret = restore_all_images((char)s32_cur, ac_target);
    if (OTA_DIFF_OK != s32_ret)
    {
        diff_cleanup();
        return s32_ret;
    }

    /* ---- ⑧ 清掉可能残留的旧状态 ----
     *
     *   差分路径**不做断电续升**，理由见 ota_diff.h 的说明：
     *   还原产物在 tmpfs（重启即丢），而下载本来就有断点续传。
     *
     *   但必须清掉**旧固件**可能留下的写盘断点：那种断点会让
     *   resume 走全量阶段机去找一个从没下载过的全量包，
     *   结果是"每次开机都续升失败"的死循环。*/
    ota_state_clear();

    /* ---- ⑨ 写入目标槽（顺序同上；失败时尚未切槽，设备仍可启动）---- */
    s32_ret = write_all_images(ac_target);
    if (OTA_DIFF_OK != s32_ret)
    {
        return s32_ret;
    }

    /* ---- ⑩ 切槽 ---- */
    if (0 != ota_slot_set_active(ac_target))
    {
        ota_state_log("diff: slot switch failed");
        return OTA_DIFF_ERR_WRITE;
    }

    /* ---- ⑪ 不再需要记录“备槽版本” ----
     *
     *   ★ 旧设计靠 standby_ver 文件记“下次差分的 base 版本”。
     *     现在 base = 当前运行槽的 /etc/fw_version，它是镜像内容的一部分，
     *     天生与 base 字节一致 —— 不需要也不应该再维护一份副本。
     *     （旧设计里那个文件与分区字节之间零校验，是个真实的脆弱点。）*/

    /* ---- ⑫ 清理产物（都是几十 MB 级，必须删）---- */
    diff_cleanup();

    ota_state_log("diff upgrade done, slot %c activated", ac_target);

    /* ---- ⑬ 重启 ---- */
    if (0 != b_reboot)
    {
        ota_state_log("diff: sync and reboot");
        (void)sync();

        if (0 != reboot(RB_AUTOBOOT))
        {
            ota_state_log("diff: * reboot() failed, reboot manually");
            return OTA_DIFF_ERR_IO;
        }
    }

    return OTA_DIFF_OK;
}
