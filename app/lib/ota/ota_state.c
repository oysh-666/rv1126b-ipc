/**
 * @file    ota_state.c
 * @brief   OTA 升级状态机持久化实现
 * @author  oysh
 * @date    2026-09-23
 *
 * 所有路径都从 OTA_DIR 派生，便于单测用 -DOTA_DIR=... 指向临时目录。
 */

#include "lib/ota/ota_state.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <errno.h>

#include "lib/log/cam_log.h"
#include "lib/ota/ota_file.h"
#include "lib/ota/ota_layout.h"

/*==================================================================
 * 日志
 *==================================================================*/

void ota_state_log(const char *str_fmt, ...)
{
    va_list   st_args;
    FILE     *pst_file;
    time_t    t_now;
    struct tm st_tm;
    char      ac_ts[32];
    char      ac_msg[1024];

    if (NULL == str_fmt)
    {
        return;
    }

    /* ★ 用线程安全的 localtime_r 而不是 localtime ——
     *   OTA 流程里可能有多线程（下载线程 + 主流程），
     *   localtime 返回静态缓冲，并发调用会互相破坏时间字符串。*/
    t_now = time(NULL);
    if (NULL != localtime_r(&t_now, &st_tm))
    {
        (void)strftime(ac_ts, sizeof(ac_ts), "%Y-%m-%d %H:%M:%S", &st_tm);
    }
    else
    {
        (void)snprintf(ac_ts, sizeof(ac_ts), "(time?)");
    }

    va_start(st_args, str_fmt);
    (void)vsnprintf(ac_msg, sizeof(ac_msg), str_fmt, st_args);
    va_end(st_args);

    /* 同时写专用日志（跨重启保留）与系统日志 */
    if (0 == ota_file_ensure_dir(OTA_DIR))
    {
        pst_file = fopen(OTA_LOG_PATH, "a");
        if (NULL != pst_file)
        {
            (void)fprintf(pst_file, "[%s] %s\n", ac_ts, ac_msg);
            (void)fclose(pst_file);
        }
    }

    CAM_LOG("ota: %s", ac_msg);

    return;
}

/*==================================================================
 * 状态读写
 *==================================================================*/

int32_t ota_state_save(const ota_state_t *pst_state)
{
    char ac_line[OTA_STATE_URL_MAX + 16u];

    if (NULL == pst_state)
    {
        CAM_LOG("ota_state: save with null state");
        return -1;
    }

    if (0 != ota_file_ensure_dir(OTA_DIR))
    {
        return -1;
    }

    /* 格式：phase,target_slot,url
     * ★ 用 snprintf 保证不写溢出（url 来自配置，长度不可信）*/
    (void)snprintf(ac_line, sizeof(ac_line), "%d,%c,%s\n",
                   pst_state->s32_phase, pst_state->c_target_slot,
                   pst_state->ac_url);

    /* ★ 原子写（写 .tmp → fsync → rename），理由见 ota_file.h。
     *   状态文件写坏的后果是“误判从未开始升级”或“带着错阶段续升”。*/
    if (0 != ota_file_write_atomic(OTA_STATE_PATH, ac_line, strlen(ac_line)))
    {
        CAM_LOG("ota_state: save %s failed", OTA_STATE_PATH);
        return -1;
    }

    return 0;
}

int32_t ota_state_load(ota_state_t *pst_state)
{
    FILE   *pst_file;
    char    ac_line[512];
    char   *pc_comma1;
    char   *pc_comma2;
    int32_t s32_phase = 0;
    char    c_slot = '\0';
    char   *pc_end;

    if (NULL == pst_state)
    {
        return -1;
    }

    (void)memset(pst_state, 0, sizeof(*pst_state));

    pst_file = fopen(OTA_STATE_PATH, "r");
    if (NULL == pst_file)
    {
        return -1;      /* 无状态文件 = 没在升级中，属正常情况 */
    }

    if (NULL == fgets(ac_line, sizeof(ac_line), pst_file))
    {
        (void)fclose(pst_file);
        /* ★ 空文件说明上次写入被中断（或文件系统损坏）。
         *   这是"状态丢失"，返回 -1 让上层按"从头开始"处理。
         *   不打印 ERROR 级日志 —— 它不是错误，只是没有进度可用。*/
        CAM_LOG("ota_state: state file is empty (was the last write interrupted?)");
        return -1;
    }
    (void)fclose(pst_file);

    /* 去掉行尾换行（fgets 会保留它）*/
    pc_end = strpbrk(ac_line, "\r\n");
    if (NULL != pc_end)
    {
        *pc_end = '\0';
    }

    /* ★★ 按逗号手工分割，而不是 `sscanf("%d,%c,%255s")`。
     *
     *  为什么换掉 sscanf（这是被单测抓出来的真 bug）：
     *  `%s` 要求**至少有一个非空白字符**。而 URL 允许为空
     *  （某些升级场景只给服务端、不给完整 URL），
     *  此时状态文件里是 "2,b,"，sscanf 只能匹配到 2 个字段、
     *  返回 2 → 判定格式非法 → load 失败。
     *  结果是：**能保存但读不回来**，升级进度静默丢失。
     *
     *  手工分割后，"第三段为空"就是合法的空 URL。
     *  同时天然避免了 `%s` 的无界写入（我们显式做长度限制）。*/
    pc_comma1 = strchr(ac_line, ',');
    if (NULL == pc_comma1)
    {
        CAM_LOG("ota_state: state file missing the first separator: %s", ac_line);
        return -1;
    }
    *pc_comma1 = '\0';

    pc_comma2 = strchr(pc_comma1 + 1, ',');
    if (NULL == pc_comma2)
    {
        CAM_LOG("ota_state: state file missing the second separator: %s", ac_line);
        return -1;
    }
    *pc_comma2 = '\0';

    /* ---- 第一段：阶段号（必须整段都是数字）----
     * ★ 用 strtol + 检查 endptr 而不是 atoi：
     *   atoi("3abc") 会静默返回 3，把带垃圾的输入当合法值。*/
    {
        char  *pc_num_end = NULL;
        long   s64_val;

        errno = 0;
        s64_val = strtol(ac_line, &pc_num_end, 10);

        if ((ac_line == pc_num_end) || (NULL == pc_num_end) ||
            ('\0' != *pc_num_end) || (0 != errno))
        {
            CAM_LOG("ota_state: invalid phase field: \"%s\"", ac_line);
            return -1;
        }
        if ((s64_val < (long)OTA_PHASE_IDLE) || (s64_val > (long)OTA_PHASE_DONE))
        {
            CAM_LOG("ota_state: phase out of range = %ld", s64_val);
            return -1;
        }
        s32_phase = (int32_t)s64_val;
    }

    /* ---- 第二段：目标槽（必须恰好 1 个字符）----*/
    if (1u != strlen(pc_comma1 + 1))
    {
        CAM_LOG("ota_state: target slot field must be 1 byte, got \"%s\"", pc_comma1 + 1);
        return -1;
    }
    c_slot = *(pc_comma1 + 1);

    if ((OTA_STATE_SLOT_A != c_slot) && (OTA_STATE_SLOT_B != c_slot))
    {
        CAM_LOG("ota_state: invalid target slot = '%c' (only a/b allowed)", c_slot);
        return -1;
    }

    /* ---- 第三段：URL（可为空）----*/
    if (strlen(pc_comma2 + 1) >= (size_t)OTA_STATE_URL_MAX)
    {
        CAM_LOG("ota_state: URL field too long (%zu bytes >= limit"
                "%u)",
                strlen(pc_comma2 + 1), OTA_STATE_URL_MAX);
        return -1;
    }
    (void)snprintf(pst_state->ac_url, sizeof(pst_state->ac_url), "%s",
                   pc_comma2 + 1);

    pst_state->s32_phase     = s32_phase;
    pst_state->c_target_slot = c_slot;

    return 0;
}

void ota_state_clear(void)
{
    /* ★ 一并清掉 .tmp 残留：上次在 rename 前崩掉会留下它，
     *   而它的内容是**已被判作废**的旧值，被后续逻辑读到会出错。*/
    ota_file_remove_atomic(OTA_STATE_PATH);

    ota_state_log("state cleared");

    return;
}

int32_t ota_state_is_pending(void)
{
    ota_state_t st_state;

    if (0 != ota_state_load(&st_state))
    {
        return 0;
    }

    return ((st_state.s32_phase > (int32_t)OTA_PHASE_IDLE) &&
            (st_state.s32_phase < (int32_t)OTA_PHASE_DONE)) ? 1 : 0;
}

const char *ota_state_phase_name(int32_t s32_phase)
{
    switch (s32_phase)
    {
        case OTA_PHASE_IDLE:         return "IDLE";
        case OTA_PHASE_DOWNLOAD:     return "DOWNLOAD";
        case OTA_PHASE_VERIFY:       return "VERIFY";
        case OTA_PHASE_WRITE_UBOOT:  return "WRITE_UBOOT";
        case OTA_PHASE_WRITE_BOOT:   return "WRITE_BOOT";
        case OTA_PHASE_WRITE_ROOTFS: return "WRITE_ROOTFS";
        case OTA_PHASE_SWITCH:       return "SWITCH";
        case OTA_PHASE_DONE:         return "DONE";
        default:                     return "UNKNOWN";
    }
}

int32_t ota_state_next_phase(int32_t s32_phase)
{
    switch (s32_phase)
    {
        case OTA_PHASE_IDLE:         return (int32_t)OTA_PHASE_DOWNLOAD;
        case OTA_PHASE_DOWNLOAD:     return (int32_t)OTA_PHASE_VERIFY;
        case OTA_PHASE_VERIFY:       return (int32_t)OTA_PHASE_WRITE_UBOOT;
        case OTA_PHASE_WRITE_UBOOT:  return (int32_t)OTA_PHASE_WRITE_BOOT;
        case OTA_PHASE_WRITE_BOOT:   return (int32_t)OTA_PHASE_WRITE_ROOTFS;
        case OTA_PHASE_WRITE_ROOTFS: return (int32_t)OTA_PHASE_SWITCH;
        case OTA_PHASE_SWITCH:       return (int32_t)OTA_PHASE_DONE;
        default:                     return (int32_t)OTA_PHASE_DONE;
    }
}
