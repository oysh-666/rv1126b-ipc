/**
 * @file    ota_agent.c
 * @brief   OTA 升级流程编排实现
 * @author  oysh
 * @date    2026-09-23
 *
 * 本文件是"编排层"：只决定**顺序**与**失败处理**，
 * 具体能力（下载/验签/写盘/切槽/状态）都在各自模块里。
 * 这样每个子模块都能独立单测，本层则靠"阶段推进是否正确"来验证。
 */

#include "lib/ota/ota_agent.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/reboot.h>

/* 依赖方向：编排层（本文件） → 能力层（下列模块）。
 * 能力层不反向依赖本文件，故无循环。
 * ota_version 用于切槽前记录"新备槽的版本"（差分 base 的依据）。*/
#include "lib/log/cam_log.h"
#include "lib/ota/ota_md5.h"
#include "lib/ota/ota_pkg.h"
#include "lib/ota/ota_slot.h"
#include "lib/ota/ota_state.h"
#include "lib/ota/ota_verify.h"
#include "lib/ota/ota_version.h"
/*==================================================================
 * 内部工具
 *==================================================================*/

/** 包内子镜像的名字（与 build_ota_pkg.py 一致）*/
#define OTA_ITEM_BOOT       "boot"
#define OTA_ITEM_ROOTFS     "rootfs"
#define OTA_ITEM_UBOOT      "uboot"     /* ★ 可选镜像：包内没有就跳过 */

/**
 * @brief   拼出目标槽的分区设备路径
 * @param   str_out   出参缓冲
 * @param   st_cap    容量
 * @param   str_name  "boot" / "rootfs"
 * @param   c_slot    'a' / 'b'
 * @return  0 成功；-1 缓冲不足
 */
static int32_t build_part_path(char *str_out, size_t st_cap,
                               const char *str_name, char c_slot)
{
    int32_t s32_n = snprintf(str_out, st_cap, "%s%s_%c",
                             OTA_PART_PREFIX, str_name, c_slot);

    if ((s32_n < 0) || ((size_t)s32_n >= st_cap))
    {
        CAM_LOG("ota_agent: part path buffer too small (%s_%c)", str_name, c_slot);
        return -1;
    }

    return 0;
}

/**
 * @brief   确定当前槽与目标槽
 * @return  0 成功；OTA_AGENT_ERR_SLOT 失败
 */
static int32_t resolve_slots(char *pc_current, char *pc_target)
{
    int32_t s32_cur;

    /* ★★ 先探测 misc 可读写。
     *
     *   为什么放在最前面：若 misc 不可写（权限/只读挂载/分区缺失），
     *   整个升级流程最后一步一定失败 —— 而那时已经下载并写入了
     *   整个固件（几十秒 + eMMC 寿命）。
     *   在 0 成本时就把这种必然失败暴露出来。*/
    if (0 != ota_slot_probe())
    {
        CAM_LOG("ota_agent: misc not rw, refuse to start (it would fail only at the last step, after the whole firmware"
                "was written)");
        return OTA_AGENT_ERR_SLOT;
    }

    s32_cur = ota_slot_get_current();
    if ((OTA_SLOT_A != s32_cur) && (OTA_SLOT_B != s32_cur))
    {
        CAM_LOG("ota_agent: cannot determine current slot (value=%d)", s32_cur);
        return OTA_AGENT_ERR_SLOT;
    }

    *pc_current = (char)s32_cur;
    *pc_target  = (OTA_SLOT_A == (char)s32_cur) ? OTA_SLOT_B : OTA_SLOT_A;

    return OTA_AGENT_OK;
}

/**
 * @brief   校验已下载的包（先验签，再校验各子镜像）
 * @return  OTA_AGENT_OK / OTA_AGENT_ERR_VERIFY
 *
 * @note    v2 包的镜像内容是 AES-256-GCM 密文，解密前必须先通过外层
 *          RSA 验签。否则会把未认证的密文交给解密和文件解析路径。
 *          验签通过后，全量包再逐个条目解密并核对 MD5；差分包的
 *          md5 字段表示"还原后新镜像"，此处不做内容比对。
 */
static int32_t verify_pkg(const char *str_pkg_path)
{
    ota_pkg_header_t st_hdr;
    int32_t          s32_ret;

    /* ---- ① 先验整包签名（同时校验硬件型号和加密扩展）---- */
    s32_ret = ota_verify_pkg(str_pkg_path);
    if (OTA_VERIFY_OK != s32_ret)
    {
        if (OTA_VERIFY_ERR_MISMATCH == s32_ret)
        {
            CAM_LOG_ERR("ota_agent: ** signature mismatch -- package may be tampered, upgrade refused");
        }
        else
        {
            CAM_LOG("ota_agent: signature verify failed (ret=%d)", s32_ret);
        }
        return OTA_AGENT_ERR_VERIFY;
    }

    /* ---- ② 包头解析（同时验证加密扩展和密文范围）---- */
    if (0 != ota_pkg_parse(str_pkg_path, &st_hdr))
    {
        CAM_LOG("ota_agent: header parse failed (incomplete download?)");
        return OTA_AGENT_ERR_VERIFY;
    }

    /* ---- ③ 全量包：逐条目解密并校验 MD5 / GCM tag ----
     *
     * ★★ 只对全量包做：差分包的 md5 字段是"还原后新镜像"的 MD5，
     *    而不是补丁数据的 MD5（见 ota_pkg_is_diff 的说明）。
     *    对差分包做这一步会拿补丁去比对，必然不等。
     *    差分包的完整性由外层签名和还原后的 MD5 校验保证。*/
    if (0 == ota_pkg_is_diff(&st_hdr))
    {
        uint32_t u32_i;

        for (u32_i = 0u; u32_i < st_hdr.u32_item_count; u32_i++)
        {
            char     ac_name[OTA_PKG_NAME_LEN + 1u];
            uint8_t *pu8_data = NULL;
            uint32_t u32_size = 0u;

            (void)memcpy(ac_name, st_hdr.ast_items[u32_i].ac_name,
                         OTA_PKG_NAME_LEN);
            ac_name[OTA_PKG_NAME_LEN] = '\0';

            /* ota_pkg_extract 内部完成 DEK 解包、分块 GCM 解密和明文
             * MD5 校验；任一步失败都会返回 -1。*/
            s32_ret = ota_pkg_extract(str_pkg_path, ac_name, &pu8_data,
                                      &u32_size);
            free(pu8_data);

            if (0 != s32_ret)
            {
                CAM_LOG("ota_agent: sub-image '%s' decrypt/verify failed",
                        ac_name);
                return OTA_AGENT_ERR_VERIFY;
            }
        }
    }
    else
    {
        CAM_LOG("ota_agent: diff package, the per-item MD5 is for the restored"
                " image and cannot be checked here (signature covers the"
                " patch data)");
    }

    return OTA_AGENT_OK;
}

/**
 * @brief   把包里的一个子镜像写入目标槽分区（含回读校验）
 * @return  OTA_AGENT_OK / OTA_AGENT_ERR_WRITE / OTA_AGENT_ERR_IO
 */
static int32_t write_item_to_slot(const char *str_pkg_path, const char *str_name,
                                  char c_slot)
{
    char      ac_part[256];
    uint8_t  *pu8_data = NULL;
    uint32_t  u32_size = 0u;

    if (0 != build_part_path(ac_part, sizeof(ac_part), str_name, c_slot))
    {
        return OTA_AGENT_ERR_IO;
    }

    if (0 != ota_pkg_extract(str_pkg_path, str_name, &pu8_data, &u32_size))
    {
        /* ★ 区分两种失败，调用方处理方式完全不同：
         *   · 包内没有这个 item  → 可选镜像（比如 uboot），跳过即可
         *   · 有 item 但读不出来 → 包损坏，必须中止
         *   混在一起会让"纯应用升级包"被判为损坏。*/
        if (0 == ota_pkg_has_item(str_pkg_path, str_name))
        {
            CAM_LOG("ota_agent: package has no '%s' (optional image, skip)", str_name);
            return OTA_AGENT_ERR_NO_ITEM;
        }

        CAM_LOG("ota_agent: extract '%s' from package failed (corrupt package?)", str_name);
        return OTA_AGENT_ERR_WRITE;
    }

    /* ★★ 写之前必须确认镜像放得下目标分区。
     *
     *   块设备写操作**没有边界检查**：`uboot_a` 只有 4MB，uboot.img 超了
     *   会静默越界覆盖紧邻分区（可能是 misc）。症状是"升级后设备起不来"，
     *   而根因只是"新版 U-Boot 大了 100KB" —— 事后归因极难。
     *
     *   ⚠️ 容量查不到时（非块设备）**跳过校验**而不是猜一个值：猜错更危险。*/
    {
        uint64_t u64_cap = 0u;

        if ((0 == ota_partition_capacity(ac_part, &u64_cap)) &&
            ((uint64_t)u32_size > u64_cap))
        {
            CAM_LOG_ERR("ota_agent: ** image %u bytes exceeds %s capacity"
                        " %llu bytes, write refused (it would run into the"
                        " adjacent partition)",
                    u32_size, ac_part, (unsigned long long)u64_cap);
            free(pu8_data);
            return OTA_AGENT_ERR_WRITE;
        }
    }

    /* ★ 先看目标分区是否已经是同一内容（避免无谓写 eMMC）。
     *   写 flash 有寿命代价，能跳过就跳过。*/
    {
        int32_t s32_same = ota_partition_matches(ac_part, pu8_data, u32_size);

        if (0 == s32_same)
        {
            CAM_LOG("ota_agent: %s already matches the package, skip write (saves one eMMC write)", ac_part);
            free(pu8_data);
            return OTA_AGENT_OK;
        }
    }

    CAM_LOG("ota_agent: write %s <- package '%s' (%u bytes)",
            ac_part, str_name, u32_size);

    {
        int32_t s32_ret = ota_write_partition(ac_part, pu8_data, u32_size);

        free(pu8_data);

        if (0 != s32_ret)
        {
            CAM_LOG_NOTICE("ota_agent: * write %s failed (read-back verify did not pass)",
                    ac_part);
            return OTA_AGENT_ERR_WRITE;
        }
    }

    return OTA_AGENT_OK;
}

/*==================================================================
 * 流程主体
 *==================================================================*/

/** 贯穿各阶段函数的运行上下文 */
typedef struct
{
    ota_state_t        *pst_state;      /**< 升级状态（读改写）*/
    ota_dl_progress_cb  fn_progress;    /**< 下载进度回调；可为 NULL */
    void               *pv_arg;         /**< 回调参数 */
} ota_agent_ctx_t;

/**
 * @brief   阶段：下载固件包（HTTP，断点续传）
 * @return  OTA_AGENT_OK / OTA_AGENT_ERR_DOWNLOAD
 */
static int32_t phase_download(const ota_agent_ctx_t *pst_ctx)
{
    const ota_state_t *pst_state = pst_ctx->pst_state;
    int32_t            s32_ret;

    ota_state_log("DOWNLOAD %s", pst_state->ac_url);

    /* ★ 进度回调真正接上：60MB 的包需要能看到进度，
     *   否则"卡住了"与"在正常下载"无法区分。*/
    s32_ret = ota_download(pst_state->ac_url, OTA_PKG_PATH,
                           OTA_DL_STATE_PATH, pst_ctx->fn_progress,
                           pst_ctx->pv_arg);
    if (OTA_DL_OK != s32_ret)
    {
        /* ★ 下载失败**不清状态**：断点已保留，下次可续传。
         *   状态停在 DOWNLOAD 正是我们要的。*/
        ota_state_log("download incomplete (ret=%d), resume point kept,"
                      " retry allowed", s32_ret);
        return OTA_AGENT_ERR_DOWNLOAD;
    }

    ota_state_log("download done");
    return OTA_AGENT_OK;
}

/**
 * @brief   阶段：校验包（整包 RSA 签名 → 解包/解密 → 各子镜像 MD5）
 * @return  OTA_AGENT_OK / OTA_AGENT_ERR_VERIFY
 */
static int32_t phase_verify(void)
{
    int32_t s32_ret;

    ota_state_log("VERIFY checking package");

    s32_ret = verify_pkg(OTA_PKG_PATH);
    if (OTA_AGENT_OK != s32_ret)
    {
        /* ★ 校验失败必须把断点、包与**阶段状态**一起清掉：
         *   · 断点/包：否则下次"续传"会从一个已知是坏的包继续，永远修不好
         *   · 阶段状态：否则 status 会一直报"待续升"，而包里已被删 ——
         *     既误导现场判断，又让每次开机的 resume 都白失败一次
         *     （真机上实测过这个卡住状态）。
         *   清掉后，下次运行是干净的全新升级（重新下载）。*/
        ota_state_log("* verify failed, clear state/resume point/package"
                      " (the next run downloads from scratch)");
        ota_state_clear();
        ota_download_clear_state(OTA_DL_STATE_PATH);
        (void)unlink(OTA_PKG_PATH);
        return s32_ret;
    }

    ota_state_log("verify passed (signature, AES-GCM decrypt, MD5)");
    return OTA_AGENT_OK;
}

/**
 * @brief   阶段：把一个子镜像写入目标槽（含容量与回读校验）
 * @param   str_name    包内条目名（"uboot" / "boot" / "rootfs"）
 * @param   b_required  1 = 必需镜像（缺失即失败）；0 = 可选（缺失则跳过）
 * @return  OTA_AGENT_OK / OTA_AGENT_ERR_WRITE
 *
 * @note    ★ uboot 是**可选**镜像：纯应用升级（只改 rootfs）是合法且
 *          常见的场景，不该强迫每个包都带 4MB 的 U-Boot。
 *          boot / rootfs 必须存在 —— 缺了说明包不完整。
 */
/**
 * @brief   Is the downloaded package the same version we already run?
 * @return  1 same version (nothing to do); 0 different version (flash it)
 *
 * @par Why the full path needs this
 * The full path used to download and flash unconditionally. That is fine when
 * someone types `ota_main upgrade <url>` by hand, but the boot check runs it on
 * EVERY boot, and the diff path falls back here whenever the server has no
 * /ota/latest endpoint (a plain static file server) or no diff package. The
 * result was a device that re-flashed and rebooted on every boot.
 *
 * @par Why the package, not the server
 * Reading the version from the package header makes the decision independent of
 * any server endpoint: the only thing that matters is what we are about to
 * flash. That also keeps the legacy `upgrade <url>` behaviour predictable.
 *
 * @note    An unreadable local version returns 0 (do the upgrade): refusing to
 *          upgrade because a file is missing would be the worse failure.
 */
static int32_t package_is_same_version(void)
{
    char                    ac_cur[OTA_VER_LEN];
    ota_pkg_header_t        st_hdr;

    if (0 != ota_pkg_parse(OTA_PKG_PATH, &st_hdr))
    {
        /* Header unreadable here means the package is broken; let VERIFY
         * report it properly instead of masking it as "up to date". */
        return 0;
    }

    if (0 != ota_version_get_current(ac_cur, sizeof(ac_cur)))
    {
        CAM_LOG_NOTICE("ota_agent: * cannot read the running version, upgrading anyway");
        return 0;
    }

    if (0 == ota_version_cmp(st_hdr.ac_version, ac_cur))
    {
        ota_state_log("package version %s is already the running version",
                      st_hdr.ac_version);
        return 1;
    }

    ota_state_log("switching firmware version %s -> %s", ac_cur,
                  st_hdr.ac_version);
    return 0;
}

static int32_t phase_write_image(const ota_state_t *pst_state,
                                 const char *str_name, int32_t b_required)
{
    int32_t s32_ret;

    ota_state_log("WRITE_%s -> %s_%c", str_name, str_name,
                  pst_state->c_target_slot);

    s32_ret = write_item_to_slot(OTA_PKG_PATH, str_name,
                                 pst_state->c_target_slot);

    if (OTA_AGENT_ERR_NO_ITEM == s32_ret)
    {
        if (0 == b_required)
        {
            ota_state_log("package has no '%s', skip (app-only upgrade)",
                          str_name);
            return OTA_AGENT_OK;
        }

        /* ★ 必需镜像缺失时不能直接把 ERR_NO_ITEM 返回上去 ——
         *   那个码的语义是"可选镜像缺失，正常情况"，调用方会当成跳过。*/
        ota_state_log("* package lacks the required '%s' image"
                      " (incomplete package?)", str_name);
        return OTA_AGENT_ERR_WRITE;
    }

    if (OTA_AGENT_OK != s32_ret)
    {
        return s32_ret;
    }

    ota_state_log("%s_%c write done", str_name, pst_state->c_target_slot);
    return OTA_AGENT_OK;
}

/**
 * @brief   阶段：切槽（写 misc 的 A/B 元数据）
 * @return  OTA_AGENT_OK / OTA_AGENT_ERR_SWITCH
 *
 * @note    ★★ 这是"设备从此启动新固件"的那一刻，也是整个流程里
 *          **唯一**会改变"引导哪一槽"的操作，所以放在所有写盘之后。
 *          只要没执行到这里，任何中途失败都不影响设备可用性。
 */
static int32_t phase_switch(const ota_state_t *pst_state)
{
    ota_state_log("SWITCH activating slot %c", pst_state->c_target_slot);

    /* ★ 这里曾经要记一份 standby_ver（下次差分的 base 版本）。
     *   现在差分的 base = 当前运行槽的 /etc/fw_version —— 它随镜像一起
     *   写进槽里，切槽后自动就是"新槽的版本"，不需要额外记账。
     *   （旧做法那个副本与分区字节之间零校验，是个真实的脆弱点。）*/

    if (0 != ota_slot_set_active(pst_state->c_target_slot))
    {
        ota_state_log("* slot switch failed (misc write failed?)");
        return OTA_AGENT_ERR_SWITCH;
    }

    ota_state_log("slot %c activated, the next boot runs the new firmware",
                  pst_state->c_target_slot);
    return OTA_AGENT_OK;
}

/**
 * @brief   把阶段推进一格并落盘；若已完成且允许则重启
 * @return  OTA_AGENT_OK / OTA_AGENT_ERR_IO
 */
static int32_t advance_phase(ota_state_t *pst_state, int32_t b_reboot)
{
    pst_state->s32_phase = ota_state_next_phase(pst_state->s32_phase);

    /* ★ 每推进一步落一次盘：这是断电续升能精确接上的前提。
     *   失败要报错（下一步可能被重做，但不至于走错槽）。*/
    if (0 != ota_state_save(pst_state))
    {
        ota_state_log("* state save failed -- this step may be redone after"
                      " a power cut");
        return OTA_AGENT_ERR_IO;
    }

    ota_state_log("phase advanced to %s",
                  ota_state_phase_name(pst_state->s32_phase));

    /* 切槽完成 → 若允许重启则重启（状态已是 DONE，重启后 resume 会清它）*/
    if ((OTA_PHASE_DONE == pst_state->s32_phase) && (0 != b_reboot))
    {
        ota_state_log("upgrade done, syncing and rebooting into slot %c",
                      pst_state->c_target_slot);

        (void)sync();

        /* ★ 用 reboot() 系统调用而不是 system("reboot")：
         *   system 依赖 /sbin/reboot 存在且 PATH 正确，而这是升级的
         *   最后一步，不该因外部命令缺失而失败。sync 已确保数据落盘。*/
        if (0 != reboot(RB_AUTOBOOT))
        {
            ota_state_log("* reboot() failed, reboot manually to apply the"
                          " new firmware");
            return OTA_AGENT_ERR_IO;
        }
    }

    return OTA_AGENT_OK;
}

/**
 * @brief   执行当前阶段（一次一步，然后推进状态机）
 * @param   pst_ctx   升级上下文（状态 + 进度回调）
 * @param   b_reboot  切槽成功后是否重启
 * @return  OTA_AGENT_*
 *
 * @note    ★★ **一次只执行一步、执行完立即落盘**，再由上层循环重新进入。
 *          这是断电续升能精确接上的前提：若用 switch+fallthrough 一口气
 *          跑完，中途断电时状态还停在很久以前 → 已完成的步骤
 *          （尤其写盘）会被重做，白耗几十秒与 eMMC 寿命。
 */
static int32_t run_one_phase(ota_agent_ctx_t *pst_ctx, int32_t b_reboot)
{
    ota_state_t *pst_state = pst_ctx->pst_state;
    int32_t      s32_ret;

    switch (pst_state->s32_phase)
    {
        case OTA_PHASE_DOWNLOAD:
            s32_ret = phase_download(pst_ctx);
            break;

        case OTA_PHASE_VERIFY:
            s32_ret = phase_verify();

            /* ★ A verified package with the same version as the running one
             *   means there is nothing to do. Higher and lower versions are both
             *   installable (version switching is supported; no anti-rollback).
             *   Without this equality check the boot check re-flashed the
             *   device and rebooted on EVERY boot -- which is exactly what
             *   happened once the full URL was wired up.
             *
             *   Clearing the state and deleting the package matters: leaving
             *   them behind keeps ota_state_is_pending() true, so every boot
             *   would report "待续升: 是" and resume into this dead end again. */
            if ((OTA_AGENT_OK == s32_ret) &&
                (0 != package_is_same_version()))
            {
                ota_state_clear();
                (void)unlink(OTA_PKG_PATH);
                ota_state_log("nothing to write: this version is already"
                              " running");

                pst_state->s32_phase = OTA_PHASE_DONE;

                /* return before advance_phase: it would reboot the device on
                 * reaching DONE, and there is nothing new to boot into */
                return OTA_AGENT_OK;
            }
            break;

        /* ★ 写入顺序 uboot → boot → rootfs：代价小的放前面。
         *   若 uboot 写入失败，此时还没动 boot/rootfs，额外代价为零；
         *   反过来则会白写两次 eMMC（还没切槽，不会变砖）。*/
        case OTA_PHASE_WRITE_UBOOT:
            s32_ret = phase_write_image(pst_state, OTA_ITEM_UBOOT, 0);
            break;

        case OTA_PHASE_WRITE_BOOT:
            s32_ret = phase_write_image(pst_state, OTA_ITEM_BOOT, 1);
            break;

        case OTA_PHASE_WRITE_ROOTFS:
            s32_ret = phase_write_image(pst_state, OTA_ITEM_ROOTFS, 1);
            break;

        case OTA_PHASE_SWITCH:
            s32_ret = phase_switch(pst_state);
            break;

        case OTA_PHASE_DONE:
        default:
            return OTA_AGENT_OK;    /* 已完成（IDLE 也走这里）*/
    }

    if (OTA_AGENT_OK != s32_ret)
    {
        return s32_ret;     /* 状态停在当前阶段，下次可续升 */
    }

    return advance_phase(pst_state, b_reboot);
}

/**
 * @brief   循环推进阶段直到 DONE
 * @param   pst_ctx    升级上下文
 * @param   b_reboot   切槽成功后是否重启
 * @param   str_tag    日志标记（"upgrade" / "resume"）
 * @return  OTA_AGENT_*
 */
static int32_t run_all_phases(ota_agent_ctx_t *pst_ctx, int32_t b_reboot,
                              const char *str_tag)
{
    ota_state_t *pst_state = pst_ctx->pst_state;

    for (;;)
    {
        int32_t s32_before = pst_state->s32_phase;
        int32_t s32_ret = run_one_phase(pst_ctx, b_reboot);

        if (OTA_AGENT_OK != s32_ret)
        {
            ota_state_log("%s failed (ret=%d), state kept at %s, retry/resume"
                          " allowed",
                          str_tag, s32_ret,
                          ota_state_phase_name(pst_state->s32_phase));
            return s32_ret;
        }

        if (OTA_PHASE_DONE == pst_state->s32_phase)
        {
            break;
        }

        /* ★ 防死循环：正常每轮阶段都会前进。若某步"成功"但阶段没变
         *   （实现 bug），这里立刻发现，而不是无限循环把 CPU 烧满。*/
        if (pst_state->s32_phase == s32_before)
        {
            ota_state_log("* internal error: phase did not advance (%s),"
                          " abort",
                          ota_state_phase_name(pst_state->s32_phase));
            return OTA_AGENT_ERR_IO;
        }
    }

    return OTA_AGENT_OK;
}

int32_t ota_agent_upgrade(const char *str_url,
                          ota_dl_progress_cb fn_progress, void *pv_arg,
                          int32_t b_reboot)
{
    ota_state_t     st_state;
    ota_agent_ctx_t st_ctx;
    char            c_current = '\0';
    char            c_target = '\0';
    int32_t         s32_ret;

    if (NULL == str_url)
    {
        CAM_LOG("ota_agent: upgrade with null url");
        return OTA_AGENT_ERR_PARAM;
    }

    s32_ret = resolve_slots(&c_current, &c_target);
    if (OTA_AGENT_OK != s32_ret)
    {
        return s32_ret;
    }

    ota_state_log("upgrade start: current slot %c -> target slot %c, URL"
                  "%s",
                  c_current, c_target, str_url);

    /* ★★ 创建目录（包与状态都放这里）*/
    if (0 != mkdir(OTA_DIR, 0755))
    {
        if (EEXIST != errno)
        {
            CAM_LOG("ota_agent: create %s failed: %s", OTA_DIR, strerror(errno));
            return OTA_AGENT_ERR_IO;
        }
    }

    /* ★ 初始化状态：目标槽 + 从 DOWNLOAD 开始 */
    (void)memset(&st_state, 0, sizeof(st_state));
    st_state.s32_phase     = OTA_PHASE_DOWNLOAD;
    st_state.c_target_slot = c_target;
    (void)snprintf(st_state.ac_url, sizeof(st_state.ac_url), "%s", str_url);

    st_ctx.pst_state   = &st_state;
    st_ctx.fn_progress = fn_progress;
    st_ctx.pv_arg      = pv_arg;

    /* ★★ 开始**全新**升级前，必须清掉上次遗留的断点与包。
     *
     *   否则：上次成功后留下的 dl.state 恰好等于文件大小时，curl 会发
     *   `Range: bytes=<size>-` → 服务端按 RFC 7233 返回 **416**，
     *   而我们报成"下载失败 / HTTP 错误" —— 看起来像网络或服务端配置问题，
     *   实际是本地残留状态（板子上真撞过这个）。
     *
     *   ⚠️ resume 路径**不能**清（它正是要利用已有断点续传）。*/
    ota_download_clear_state(OTA_DL_STATE_PATH);
    (void)unlink(OTA_PKG_PATH);

    if (0 != ota_state_save(&st_state))
    {
        ota_state_log("* initial state save failed, refuse to start (power-loss resume cannot be guaranteed)");
        return OTA_AGENT_ERR_IO;
    }

    /* ★ 循环推进（每步内部落盘），失败即返回并保留状态供续升 */
    s32_ret = run_all_phases(&st_ctx, b_reboot, "upgrade");
    if (OTA_AGENT_OK != s32_ret)
    {
        return s32_ret;
    }

    ota_state_log("all phases done (target slot %c)", st_state.c_target_slot);

    return OTA_AGENT_OK;
}

int32_t ota_agent_resume(int32_t b_reboot)
{
    ota_state_t     st_state;
    ota_agent_ctx_t st_ctx;
    int32_t         s32_ret;

    if (0 != ota_state_load(&st_state))
    {
        return OTA_AGENT_OK;    /* 无状态 = 无待续升，正常情况 */
    }

    /* 续升没有下载进度回调（下载早已完成，这里的阶段是写盘/切槽）*/
    st_ctx.pst_state   = &st_state;
    st_ctx.fn_progress = NULL;
    st_ctx.pv_arg      = NULL;

    /* ★★ DONE 表示"升级已完成、只是还没重启"。
     *   此时必须**清状态**而不是继续跑：
     *   若继续跑，会从 DONE 走到 DONE（或回绕），
     *   严重时会导致设备反复进入升级流程。
     *   这条是"无限重启循环"的防线。*/
    if (OTA_PHASE_DONE == st_state.s32_phase)
    {
        ota_state_log("previous upgrade already DONE, clearing state");
        ota_state_clear();

        /* 顺手把包删掉释放空间（60MB 不小）*/
        (void)unlink(OTA_PKG_PATH);
        ota_download_clear_state(OTA_DL_STATE_PATH);

        return OTA_AGENT_OK;
    }

    if (OTA_PHASE_IDLE == st_state.s32_phase)
    {
        /* IDLE 也不该续升 */
        ota_state_clear();
        return OTA_AGENT_OK;
    }

    /* ★★ 【需要全量包的阶段】却没有包 → 清掉这个断点。
     *
     *   两种来源：
     *     ① 旧固件的**差分路径**留下的残局：resume 走全量阶段机、去找
     *        全量包，而差分从没下过那个包。
     *     ② 校验失败：那时包已被有意删除（坏包不能留着续传）。
     *
     *   不处理的话：每次开机续升都失败、状态永远卡住（续升死循环），
     *   且 status 一直报"待续升"——而实际无任何可续升的东西。
     *
     *   ★ 判据用"包在不在"而不是阶段号；阶段从 VERIFY 起算
     *     —— DOWNLOAD 阶段包本来就不存在（正要下载），不能算异常。*/
    if (((OTA_PHASE_VERIFY == st_state.s32_phase) ||
         (OTA_PHASE_WRITE_UBOOT == st_state.s32_phase) ||
         (OTA_PHASE_WRITE_BOOT == st_state.s32_phase) ||
         (OTA_PHASE_WRITE_ROOTFS == st_state.s32_phase)) &&
        (0 != access(OTA_PKG_PATH, F_OK)))
    {
        ota_state_log("* state stuck at %s but the full package %s is"
                      " missing (verify failed, or a leftover of the diff"
                      " path) -> clear state, the next run starts over",
                      ota_state_phase_name(st_state.s32_phase),
                      OTA_PKG_PATH);
        ota_state_clear();
        ota_download_clear_state(OTA_DL_STATE_PATH);
        return OTA_AGENT_OK;
    }

    ota_state_log("power-loss resume: continue from phase %s (target slot"
                  "%c)",
                  ota_state_phase_name(st_state.s32_phase),
                  st_state.c_target_slot);

    s32_ret = run_all_phases(&st_ctx, b_reboot, "resume");
    if (OTA_AGENT_OK != s32_ret)
    {
        return s32_ret;
    }

    ota_state_log("resume done (target slot %c)", st_state.c_target_slot);

    return OTA_AGENT_OK;
}

int32_t ota_agent_confirm_boot(void)
{
    int32_t s32_cur = ota_slot_get_current();

    if ((OTA_SLOT_A != s32_cur) && (OTA_SLOT_B != s32_cur))
    {
        CAM_LOG("ota_agent: cannot determine current slot, skip mark-successful");
        return -1;
    }

    if (0 != ota_slot_mark_successful((char)s32_cur))
    {
        CAM_LOG("ota_agent: mark slot %c successful failed", (char)s32_cur);
        return -1;
    }

    ota_state_log("slot %c confirmed successful (rollback disabled)", (char)s32_cur);

    return 0;
}

int32_t ota_agent_is_pending(void)
{
    return ota_state_is_pending();
}

int32_t ota_agent_verify_pkg_only(const char *str_pkg_path)
{
    if (NULL == str_pkg_path)
    {
        return OTA_AGENT_ERR_PARAM;
    }

    return verify_pkg(str_pkg_path);
}
