/**
 * @file    ota_slot.c
 * @brief   A/B 双槽位状态管理实现（AVB 格式）
 * @author  oysh
 * @date    2026-09-23
 *
 * @par 写操作的**核心不变量**（违反会让 SPL 读到不自洽的元数据）
 * @code
 *   ① 完整读出现有元数据（不能只写几个字节 —— 会破坏 CRC 覆盖的其他字段）
 *   ② 改字段  ③ 重算 CRC（大端）  ④ 整个 32 字节一次写出 + fsync
 * @endcode
 *
 * @par ★ 为什么必须"读-改-写"而不是只写目标字段
 * AVB 的选槽靠**两槽 priority 的相对关系**，不是某个"当前槽"字段。
 * 只改一个槽会把关系留在中间态（比如两个都是 15），选槽结果就取决于
 * 实现细节，属于不可预期行为。
 */

#include "lib/ota/ota_slot.h"

#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

#include "lib/log/cam_log.h"

/*==================================================================
 * CRC32
 *==================================================================*/

/**
 * @brief   标准 CRC32（反射多项式 0xEDB88320）
 * @note    ★ 与 libavb 的 `avb_crc32()`、U-Boot 的 `crc32(0, ...)` 必须一致，
 *          否则 SPL 校验失败会认为元数据损坏 → 重写默认值 →
 *          表现为"升级后总是从 a 槽启动"。
 *          标准校验向量：CRC32("123456789") == 0xCBF43926。
 */
uint32_t ota_slot_crc32(const void *pv_data, size_t st_len)
{
    const uint8_t *pu8 = (const uint8_t *)pv_data;
    uint32_t       u32_crc = 0xFFFFFFFFu;
    size_t         st_i;

    if (NULL == pu8)
    {
        return 0u;
    }

    for (st_i = 0u; st_i < st_len; st_i++)
    {
        uint32_t u32_byte = (u32_crc ^ pu8[st_i]) & 0xFFu;
        uint32_t u32_k;

        /* 逐位算而不是查表：查表需要初始化 256 项的静态表，
         * 而本函数在整个 OTA 流程里只被调用几次 ——
         * 用 8 次移位换 1KB 表空间与初始化竞争，值得。*/
        u32_crc >>= 8u;
        for (u32_k = 0u; u32_k < 8u; u32_k++)
        {
            if (0u != (u32_byte & 1u))
            {
                u32_byte = (u32_byte >> 1u) ^ 0xEDB88320u;
            }
            else
            {
                u32_byte >>= 1u;
            }
        }
        u32_crc ^= u32_byte;
    }

    return u32_crc ^ 0xFFFFFFFFu;
}

/*==================================================================
 * 字节序转换
 *
 * ★ 只有 crc32 需要转换：其余字段全是 uint8_t，字节序无关。
 *   这两个函数走字节数组，不依赖主机字节序，小端/大端机器都能用。
 *==================================================================*/

/** @brief 把"按大端存储、被主机当作本机序读入"的值还原成逻辑值 */
static uint32_t be_to_host32(uint32_t u32_v)
{
    uint8_t au8[4];

    (void)memcpy(au8, &u32_v, sizeof(au8));

    return ((uint32_t)au8[0] << 24) | ((uint32_t)au8[1] << 16) |
           ((uint32_t)au8[2] << 8)  | (uint32_t)au8[3];
}

/** @brief 把逻辑值转换成"按大端存储时应有的本机序表示" */
static uint32_t host_to_be32(uint32_t u32_v)
{
    uint8_t  au8[4];
    uint32_t u32_r;

    au8[0] = (uint8_t)((u32_v >> 24) & 0xFFu);
    au8[1] = (uint8_t)((u32_v >> 16) & 0xFFu);
    au8[2] = (uint8_t)((u32_v >> 8)  & 0xFFu);
    au8[3] = (uint8_t)(u32_v & 0xFFu);

    (void)memcpy(&u32_r, au8, sizeof(u32_r));

    return u32_r;
}

/*==================================================================
 * 槽位字符 <-> 下标
 *==================================================================*/

/**
 * @brief   槽位字符转 slots 下标
 * @return  0/1；非法返回 -1
 * @note    ★ 必须校验：若不校验，`slot_to_index('z')` 会返回某个
 *          默认值（如 0），于是"用错参数"会静默地操作 a 槽。
 *          在 OTA 这种"改错就变砖"的场景里，静默容错是灾难。
 */
static int32_t slot_to_index(char c_slot)
{
    if (OTA_SLOT_A == c_slot)
    {
        return 0;
    }
    if (OTA_SLOT_B == c_slot)
    {
        return 1;
    }
    return -1;
}

/** @brief 下标反查槽位字符（仅供日志用，不会失败）*/
static char index_to_slot(int32_t s32_idx)
{
    return (0 == s32_idx) ? OTA_SLOT_A : OTA_SLOT_B;
}

/*==================================================================
 * 元数据读写（低层）
 *==================================================================*/

/**
 * @brief   打开 misc 分区
 * @param   b_write  是否需要写权限
 * @return  fd；失败 -1
 */
static int32_t misc_open(int32_t b_write)
{
    int32_t s32_fd = open(OTA_MISC_DEV, (0 != b_write) ? (O_RDWR | O_SYNC)
                                                      : O_RDONLY);

    if (s32_fd < 0)
    {
        CAM_LOG("ota_slot: open %s failed: %s (partition missing or permission"
                "denied)",
                OTA_MISC_DEV, strerror(errno));
    }

    return s32_fd;
}

/**
 * @brief   按 libavb 的 `avb_ab_data_init()` 造一份默认元数据
 * @note    ★ 默认值是"A 槽优先、两槽都可启动、都没成功过"：
 *            两槽 tries 都是最大 → 谁都能启动 → 不会出现"两槽都不可用"。
 *            不把成功的槽预设成 successful=1，是为了让 SPL 先扣 tries，
 *            再由 app 确认后置位 —— 保持与真机一致的流程。
 */
static void ab_data_init(ota_ab_data_t *pst_ab)
{
    (void)memset(pst_ab, 0, sizeof(*pst_ab));
    (void)memcpy(pst_ab->au8_magic, OTA_AB_MAGIC, OTA_AB_MAGIC_LEN);
    pst_ab->u8_version_major = (uint8_t)OTA_AB_VERSION_MAJOR;
    pst_ab->u8_version_minor = (uint8_t)OTA_AB_VERSION_MINOR;
    pst_ab->u8_last_boot     = 0u;

    pst_ab->ast_slots[0].u8_priority        = (uint8_t)OTA_AB_MAX_PRIORITY;
    pst_ab->ast_slots[0].u8_tries_remaining = (uint8_t)OTA_AB_MAX_TRIES;
    pst_ab->ast_slots[0].u8_successful_boot = 0u;

    pst_ab->ast_slots[1].u8_priority        = (uint8_t)OTA_AB_STANDBY_PRIORITY;
    pst_ab->ast_slots[1].u8_tries_remaining = (uint8_t)OTA_AB_MAX_TRIES;
    pst_ab->ast_slots[1].u8_successful_boot = 0u;
}

/**
 * @brief   从已打开的 misc fd 读元数据并校验（纯读，不写）
 * @return  0 成功（含 magic + CRC + 版本校验）；-1 失败
 * @note    ★ 失败原因分档打印，因为现场处理方式完全不同：
 *            "读不到"       → 权限/分区问题
 *            "magic 错"     → 从未初始化（全新机器，SPL 尚未写）
 *            "CRC 错"       → 数据损坏（掉电写入中断）
 *            "版本不支持"   → 固件与元数据代次不匹配
 *          ★ 返回成功时 u32_crc32 已归一成**主机序**，
 *            调用者不必再关心字节序。
 */
static int32_t ab_data_read(int32_t s32_fd, ota_ab_data_t *pst_ab)
{
    ssize_t  s64_got;
    uint32_t u32_calc;
    uint32_t u32_stored;

    if ((s32_fd < 0) || (NULL == pst_ab))
    {
        return -1;
    }

    (void)memset(pst_ab, 0, sizeof(*pst_ab));

    if ((off_t)MISC_AB_OFFSET != lseek(s32_fd, (off_t)MISC_AB_OFFSET, SEEK_SET))
    {
        CAM_LOG("ota_slot: seek to offset %u failed: %s",
                (unsigned)MISC_AB_OFFSET, strerror(errno));
        return -1;
    }

    s64_got = read(s32_fd, pst_ab, sizeof(*pst_ab));
    if ((ssize_t)sizeof(*pst_ab) != s64_got)
    {
        CAM_LOG("ota_slot: read metadata failed (got %ld bytes, need"
                "%zu)",
                (long)s64_got, sizeof(*pst_ab));
        return -1;
    }

    /* ★ 用 memcmp 而非 strcmp：magic 首字节是 0x00 */
    if (0 != memcmp(pst_ab->au8_magic, OTA_AB_MAGIC, OTA_AB_MAGIC_LEN))
    {
        CAM_LOG("ota_slot: magic mismatch (got %02X %02X %02X %02X, expect 00 41 42 30) -- misc was never"
                "initialized?",
                pst_ab->au8_magic[0], pst_ab->au8_magic[1],
                pst_ab->au8_magic[2], pst_ab->au8_magic[3]);
        return -1;
    }

    if (pst_ab->u8_version_major > (uint8_t)OTA_AB_VERSION_MAJOR)
    {
        CAM_LOG("ota_slot: metadata version %u.%u is newer than the supported"
                "%u.%u",
                pst_ab->u8_version_major, pst_ab->u8_version_minor,
                (unsigned)OTA_AB_VERSION_MAJOR, (unsigned)OTA_AB_VERSION_MINOR);
        return -1;
    }

    u32_stored = be_to_host32(pst_ab->u32_crc32);
    u32_calc   = ota_slot_crc32(pst_ab, offsetof(ota_ab_data_t, u32_crc32));
    if (u32_calc != u32_stored)
    {
        CAM_LOG("ota_slot: CRC32 mismatch (computed 0x%08X, stored 0x%08X) -- was the last write"
                "interrupted?",
                u32_calc, u32_stored);
        return -1;
    }

    /* 归一成主机序，后续调用者直接当普通 uint32 用 */
    pst_ab->u32_crc32 = u32_calc;

    return 0;
}

/**
 * @brief   把元数据写回 misc（重算 CRC + 转大端 + fsync）
 * @return  0 成功；-1 失败
 */
static int32_t ab_data_write(int32_t s32_fd, ota_ab_data_t *pst_ab)
{
    ssize_t s64_written;

    if ((s32_fd < 0) || (NULL == pst_ab))
    {
        return -1;
    }

    /* ★ CRC 必须在写之前重算，覆盖范围固定为 crc32 字段之前的 28 字节。
     *   算 CRC 时 u32_crc32 本身不在覆盖范围内，所以先算后填不会有先后依赖。*/
    pst_ab->u32_crc32 = host_to_be32(
        ota_slot_crc32(pst_ab, offsetof(ota_ab_data_t, u32_crc32)));

    if ((off_t)MISC_AB_OFFSET != lseek(s32_fd, (off_t)MISC_AB_OFFSET, SEEK_SET))
    {
        CAM_LOG("ota_slot: seek before write failed: %s", strerror(errno));
        return -1;
    }

    s64_written = write(s32_fd, pst_ab, sizeof(*pst_ab));
    if ((ssize_t)sizeof(*pst_ab) != s64_written)
    {
        CAM_LOG("ota_slot: write metadata failed (wrote %ld/%zu bytes):"
                "%s",
                (long)s64_written, sizeof(*pst_ab), strerror(errno));
        return -1;
    }

    /* ★ O_SYNC 已保证数据落盘；再 fsync 一次把元数据也刷下。
     *   控制块是整个 A/B 机制的"唯一真相"，写丢的后果是设备起不来。*/
    if (0 != fsync(s32_fd))
    {
        CAM_LOG("ota_slot: fsync failed: %s", strerror(errno));
        return -1;
    }

    return 0;
}

/**
 * @brief   读元数据，非法则初始化为默认值并写回
 * @return  0 成功（含"已修复"）；-1 无法读写
 * @note    ★ 行为对齐 libavb 的 `avb_ab_data_read()`（它在校验失败时
 *          init + write）。这样用户态和 SPL 的自愈语义一致，
 *          不会出现"SPL 能修、app 修不了"的两套逻辑。
 */
static int32_t ab_data_load_or_init(int32_t s32_fd, ota_ab_data_t *pst_ab)
{
    if (0 == ab_data_read(s32_fd, pst_ab))
    {
        return 0;
    }

    CAM_LOG("ota_slot: metadata invalid, reset to defaults and write back to misc");

    ab_data_init(pst_ab);

    return ab_data_write(s32_fd, pst_ab);
}

/*==================================================================
 * 状态判定与选槽（★ 必须与 SPL 侧逐字一致）
 *==================================================================*/

/** @brief 与 SPL 的 `spl_slot_is_bootable()` 同一判据 */
static int32_t slot_is_bootable(const ota_ab_slot_t *pst_slot)
{
    return ((pst_slot->u8_priority > 0u) &&
            ((0u != pst_slot->u8_successful_boot) ||
             (pst_slot->u8_tries_remaining > 0u))) ? 1 : 0;
}

/**
 * @brief   推导当前槽（与 SPL 的 `spl_get_current_slot()` 同规则）
 * @return  0/1
 * @note    ★ 顺序很重要：先看"两槽都能启动"（比 priority），
 *          再看"只有一个能"，最后才用 last_boot 兜底 ——
 *          与 SPL 完全一致，否则 app 与 SPL 会得出不同结论。
 */
static int32_t slot_select(const ota_ab_data_t *pst_ab)
{
    int32_t s32_b0 = slot_is_bootable(&pst_ab->ast_slots[0]);
    int32_t s32_b1 = slot_is_bootable(&pst_ab->ast_slots[1]);

    if ((1 == s32_b0) && (1 == s32_b1))
    {
        /* ★ 严格大于才选 B：相等时选 A，与 SPL 一致 */
        return (pst_ab->ast_slots[1].u8_priority >
                pst_ab->ast_slots[0].u8_priority) ? 1 : 0;
    }
    if (1 == s32_b0)
    {
        return 0;
    }
    if (1 == s32_b1)
    {
        return 1;
    }

    /* 两槽都不可启动：兜底（SPL 的 last_boot 仅 0/1 有意义）*/
    return (1u == pst_ab->u8_last_boot) ? 1 : 0;
}

/*==================================================================
 * 对外接口
 *==================================================================*/

int32_t ota_slot_get_current(void)
{
    ota_ab_data_t st_ab;
    int32_t       s32_fd;
    int32_t       s32_ret = -1;

    s32_fd = misc_open(0);
    if (s32_fd < 0)
    {
        return -1;
    }

    /* ★ 这里用纯读版本：查询接口不该偷偷写盘。
     *   真机上 SPL 已经保证元数据合法，读失败就是真有问题。*/
    if (0 == ab_data_read(s32_fd, &st_ab))
    {
        s32_ret = (int32_t)index_to_slot(slot_select(&st_ab));
    }

    (void)close(s32_fd);

    return s32_ret;
}

int32_t ota_slot_probe(void)
{
    ota_ab_data_t st_ab;
    int32_t       s32_fd;
    int32_t       s32_ret;

    /* ★ 用**写权限**打开 —— 只是可读不够，OTA 需要改槽位。
     *   提前发现"只读挂载/权限不足"比写到一半失败划算得多。*/
    s32_fd = misc_open(1);
    if (s32_fd < 0)
    {
        return -1;
    }

    /* ★★ 这里用**纯读**而不是 load_or_init：probe 的语义是"自检可读写"，
     *   不是"修复"。在此静默自愈会让调用方永远看不到"misc 数据坏了"——
     *   而那通常是更严重问题的征兆（闪存坏块 / 分区表错），
     *   抹掉线索之后现场就只剩"升级莫名其妙失败"。
     *
     *   自愈仍保留在 set_active / mark_successful 里（它们本来就要写，
     *   顺带修一份非法元数据是合理的）。*/
    s32_ret = ab_data_read(s32_fd, &st_ab);
    (void)close(s32_fd);

    if (0 == s32_ret)
    {
        CAM_LOG("ota_slot: misc rw, current slot %c (A:p=%u/t=%u/s=%u"
                "B:p=%u/t=%u/s=%u)",
                index_to_slot(slot_select(&st_ab)),
                st_ab.ast_slots[0].u8_priority,
                st_ab.ast_slots[0].u8_tries_remaining,
                st_ab.ast_slots[0].u8_successful_boot,
                st_ab.ast_slots[1].u8_priority,
                st_ab.ast_slots[1].u8_tries_remaining,
                st_ab.ast_slots[1].u8_successful_boot);
    }

    return s32_ret;
}

int32_t ota_slot_set_active(char c_slot)
{
    ota_ab_data_t st_ab;
    int32_t       s32_idx;
    int32_t       s32_other;
    int32_t       s32_fd;
    int32_t       s32_ret;

    s32_idx = slot_to_index(c_slot);
    if (s32_idx < 0)
    {
        CAM_LOG("ota_slot: set_active bad slot '%c'", c_slot);
        return -1;
    }

    s32_fd = misc_open(1);
    if (s32_fd < 0)
    {
        return -1;
    }

    if (0 != ab_data_load_or_init(s32_fd, &st_ab))
    {
        (void)close(s32_fd);
        return -1;
    }

    /* ★★ 第 ①：目标槽抬到最高优先级 —— 这就是"切换"本身 */
    st_ab.ast_slots[s32_idx].u8_priority        = (uint8_t)OTA_AB_MAX_PRIORITY;
    st_ab.ast_slots[s32_idx].u8_tries_remaining = (uint8_t)OTA_SLOT_TRIES;
    st_ab.ast_slots[s32_idx].u8_successful_boot = 0u;

    /* ★★ 第 ②：旧槽只降一级，**保持可启动** —— 回滚通路就在这里。
     *    旧实现置 0 等于把回滚能力也一起删掉了。*/
    s32_other = (0 == s32_idx) ? 1 : 0;
    if (OTA_AB_MAX_PRIORITY == st_ab.ast_slots[s32_other].u8_priority)
    {
        st_ab.ast_slots[s32_other].u8_priority =
            (uint8_t)OTA_AB_STANDBY_PRIORITY;
    }

    s32_ret = ab_data_write(s32_fd, &st_ab);
    (void)close(s32_fd);

    if (0 == s32_ret)
    {
        CAM_LOG("ota_slot: slot %c activated (priority=%u, tries=%u); the other slot priority=%u (still bootable,"
                "rollback path"
                "kept)",
                c_slot, (unsigned)OTA_AB_MAX_PRIORITY,
                (unsigned)OTA_SLOT_TRIES,
                st_ab.ast_slots[s32_other].u8_priority);
    }

    return s32_ret;
}

int32_t ota_slot_mark_successful(char c_slot)
{
    ota_ab_data_t st_ab;
    int32_t       s32_idx;
    int32_t       s32_fd;
    int32_t       s32_ret;

    s32_idx = slot_to_index(c_slot);
    if (s32_idx < 0)
    {
        CAM_LOG("ota_slot: mark_successful bad slot '%c'", c_slot);
        return -1;
    }

    s32_fd = misc_open(1);
    if (s32_fd < 0)
    {
        return -1;
    }

    if (0 != ab_data_load_or_init(s32_fd, &st_ab))
    {
        (void)close(s32_fd);
        return -1;
    }

    /* ★ 与 libavb 一致：拒绝把不可启动的槽洗白。
     *   否则"新固件坏到连启动都做不到"也会被标记成功，回滚就没了。*/
    if (0 == slot_is_bootable(&st_ab.ast_slots[s32_idx]))
    {
        CAM_LOG("ota_slot: slot %c is not bootable (priority=%u, tries=%u, successful=%u), refuse to mark"
                "successful",
                c_slot,
                st_ab.ast_slots[s32_idx].u8_priority,
                st_ab.ast_slots[s32_idx].u8_tries_remaining,
                st_ab.ast_slots[s32_idx].u8_successful_boot);
        (void)close(s32_fd);
        return -1;
    }

    /* ★ 两个字段必须同时改：只置 successful=1 而留着 tries>0
     *   会被 SPL 的 slot_normalize 判定为**非法状态**并打成 unbootable。*/
    st_ab.ast_slots[s32_idx].u8_successful_boot = 1u;
    st_ab.ast_slots[s32_idx].u8_tries_remaining = 0u;

    /* ★ 记录兜底槽：SPL 只读不写 last_boot，
     *   两槽都不可启动时靠它决定启动哪个，不写就会永远兜到 A 槽。*/
    st_ab.u8_last_boot = (uint8_t)s32_idx;

    s32_ret = ab_data_write(s32_fd, &st_ab);
    (void)close(s32_fd);

    if (0 == s32_ret)
    {
        CAM_LOG("ota_slot: slot %c marked successful (rollback disabled)", c_slot);
    }

    return s32_ret;
}

/**
 * @brief   读元数据并对某槽取字段（供几个查询函数复用）
 * @return  0 成功；-1 失败
 */
static int32_t slot_query(char c_slot, ota_ab_data_t *pst_ab, int32_t *ps32_idx)
{
    int32_t s32_fd;
    int32_t s32_ret;

    *ps32_idx = slot_to_index(c_slot);
    if (*ps32_idx < 0)
    {
        CAM_LOG("ota_slot: bad slot '%c'", c_slot);
        return -1;
    }

    s32_fd = misc_open(0);
    if (s32_fd < 0)
    {
        return -1;
    }

    s32_ret = ab_data_read(s32_fd, pst_ab);
    (void)close(s32_fd);

    return s32_ret;
}

int32_t ota_slot_get_tries(char c_slot)
{
    ota_ab_data_t st_ab;
    int32_t       s32_idx;

    if (0 != slot_query(c_slot, &st_ab, &s32_idx))
    {
        return -1;
    }

    return (int32_t)st_ab.ast_slots[s32_idx].u8_tries_remaining;
}

int32_t ota_slot_is_successful(char c_slot)
{
    ota_ab_data_t st_ab;
    int32_t       s32_idx;

    if (0 != slot_query(c_slot, &st_ab, &s32_idx))
    {
        return -1;
    }

    return (0u != st_ab.ast_slots[s32_idx].u8_successful_boot) ? 1 : 0;
}

int32_t ota_slot_get_priority(char c_slot)
{
    ota_ab_data_t st_ab;
    int32_t       s32_idx;

    if (0 != slot_query(c_slot, &st_ab, &s32_idx))
    {
        return -1;
    }

    return (int32_t)st_ab.ast_slots[s32_idx].u8_priority;
}

int32_t ota_slot_is_bootable(char c_slot)
{
    ota_ab_data_t st_ab;
    int32_t       s32_idx;

    if (0 != slot_query(c_slot, &st_ab, &s32_idx))
    {
        return -1;
    }

    return slot_is_bootable(&st_ab.ast_slots[s32_idx]);
}

int32_t ota_slot_get_last_boot(void)
{
    ota_ab_data_t st_ab;
    int32_t       s32_fd;
    int32_t       s32_ret = -1;

    s32_fd = misc_open(0);
    if (s32_fd < 0)
    {
        return -1;
    }

    if (0 == ab_data_read(s32_fd, &st_ab))
    {
        s32_ret = (int32_t)index_to_slot((1u == st_ab.u8_last_boot) ? 1 : 0);
    }

    (void)close(s32_fd);

    return s32_ret;
}