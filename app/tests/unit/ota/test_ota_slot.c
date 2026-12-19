/* ============================================================================
 * test_ota_slot.c —— A/B 槽位状态管理单测（AVB 格式）
 * ============================================================================
 *
 * ★★ 本测试要钉死的核心语义（每条都对应一类会变砖/失去回滚的 bug）：
 *
 *   ① **AVB 元数据的字节布局必须与 libavb 逐字节一致**
 *      —— magic "\0AB0" 在偏移 0、slots 在偏移 8、last_boot 在偏移 16、
 *      crc32 在偏移 28 且**大端存储**。
 *      任何一处不符，SPL 的 `avb_ab_data_verify_and_byteswap()` 都会
 *      判定"元数据非法" → 重写默认值 → "OTA 报成功、重启后槽位没变"。
 *
 *   ② **set_active 只抬高目标槽 priority，旧槽降到 14（不是 0）**
 *      —— 旧实现把旧槽置 0，两槽都失效后**回滚通路就断了**。
 *      14 仍然 >0 → 该槽 bootable → 新槽失败时 SPL 能自动回滚。
 *
 *   ③ **current 槽是推导出来的，不是读出来的**
 *      —— AVB 没有 slot_suffix 字段。本测试必须验证：
 *      · 两槽都可启动 → 取 priority 高者（相等取 A）
 *      · 只有一个可启动 → 取它
 *      · 都不可启动 → 取 last_boot
 *      与 SPL 的 `spl_get_current_slot()` 必须同规则，否则 app 会误判。
 *
 *   ④ **CRC32 覆盖 crc32 字段之前的 28 字节，且大端写入**
 *      —— 测试手法：改任意一个字节后 CRC 必须不再匹配（证明覆盖够广），
 *      并单独验证磁盘上的字节序（不能只验证"算了 CRC"）。
 *
 *   ⑤ **mark_successful 拒绝把不可启动的槽洗白**
 *      —— 与 libavb 的 `avb_ab_mark_slot_successful()` 一致。
 *      否则"新固件坏到连启动都做不到"也会被标记成功，回滚就没了。
 *
 *   ⑥ **合法槽位参数必须严格校验**
 *      —— 传 'z' 时若静默按 a 槽处理，就会改错槽。OTA 里静默容错=灾难。
 *
 * ★ 测试把"misc 设备"指向普通临时文件（编译时 -DOTA_MISC_DEV='"/tmp/..."'），
 *   宿主机没有 /dev/disk/by-partlabel/misc。
 *   为了模拟**分区内部偏移 2048**，临时文件前面要填 2048 字节的"其他内容"。
 *
 * ⚠️ 路径覆盖必须由**编译命令**传入，不能在 .c 里 #define ——
 *   ota_slot.c 是单独编译的，它看不到测试文件里的宏，
 *   只在测试里定义就会出现"测试写到临时文件、实现却去写真设备"。
 * ============================================================================
 */

#include "lib/ota/ota_slot.h"
#include "lib/log/cam_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <fcntl.h>
#include <unistd.h>

/* ============================ 测试框架 ============================ */

static int32_t g_s32_pass = 0;
static int32_t g_s32_fail = 0;

#define CHECK(cond, fmt, ...)                                                 \
    do                                                                        \
    {                                                                         \
        if (cond)                                                             \
        {                                                                     \
            g_s32_pass++;                                                     \
        }                                                                     \
        else                                                                  \
        {                                                                     \
            g_s32_fail++;                                                     \
            printf("  FAIL %s:%d: " fmt "\n", __FILE__, __LINE__,             \
                   ##__VA_ARGS__);                                            \
        }                                                                     \
    } while (0)

/* ★ 与实现共用同一个路径宏，杜绝"测试造临时文件、实现写真设备" */
#define TMP_MISC_PATH OTA_MISC_DEV

/* ============================ 造 misc 工具 ============================ */

/**
 * @brief   按大端写入 crc32 字段（模拟真实磁盘内容）
 * @note    ★ 为什么测试侧要自己做字节序转换：
 *          实现里的转换是 private static，测试不能调。
 *          而磁盘上 crc32 必须是大端 —— 若测试直接用主机序写，
 *          就变成"测试和实现一起错"，验证不出真实字节序。
 *          这里独立实现一份，才能和实现交叉校验。
 */
static uint32_t test_crc_to_be(uint32_t u32_v)
{
    uint8_t au8[4];

    au8[0] = (uint8_t)((u32_v >> 24) & 0xFFu);
    au8[1] = (uint8_t)((u32_v >> 16) & 0xFFu);
    au8[2] = (uint8_t)((u32_v >> 8) & 0xFFu);
    au8[3] = (uint8_t)(u32_v & 0xFFu);

    (void)memcpy(&u32_v, au8, sizeof(u32_v));

    return u32_v;
}

/** @brief 从大端存储还原（测试侧独立实现）*/
static uint32_t test_crc_from_be(uint32_t u32_v)
{
    uint8_t au8[4];

    (void)memcpy(au8, &u32_v, sizeof(au8));

    return ((uint32_t)au8[0] << 24) | ((uint32_t)au8[1] << 16) |
           ((uint32_t)au8[2] << 8) | (uint32_t)au8[3];
}

/**
 * @brief   造一份合法的 AVB 元数据到内存（不算 CRC）
 * @param   u8_a_prio  a 槽优先级
 * @param   u8_a_tries a 槽剩余次数
 * @param   u8_a_ok    a 槽是否已成功
 * @param   b 槽三字段同理
 * @param   u8_last_boot 兜底槽号
 */
static void fill_ab(ota_ab_data_t *pst_ab,
                    uint8_t u8_a_prio, uint8_t u8_a_tries, uint8_t u8_a_ok,
                    uint8_t u8_b_prio, uint8_t u8_b_tries, uint8_t u8_b_ok,
                    uint8_t u8_last_boot)
{
    (void)memset(pst_ab, 0, sizeof(*pst_ab));
    (void)memcpy(pst_ab->au8_magic, OTA_AB_MAGIC, OTA_AB_MAGIC_LEN);
    pst_ab->u8_version_major = (uint8_t)OTA_AB_VERSION_MAJOR;
    pst_ab->u8_version_minor = (uint8_t)OTA_AB_VERSION_MINOR;

    pst_ab->ast_slots[0].u8_priority        = u8_a_prio;
    pst_ab->ast_slots[0].u8_tries_remaining = u8_a_tries;
    pst_ab->ast_slots[0].u8_successful_boot = u8_a_ok;

    pst_ab->ast_slots[1].u8_priority        = u8_b_prio;
    pst_ab->ast_slots[1].u8_tries_remaining = u8_b_tries;
    pst_ab->ast_slots[1].u8_successful_boot = u8_b_ok;

    pst_ab->u8_last_boot = u8_last_boot;

    return;
}

/** @brief 在已填好的元数据上补上（大端的）CRC */
static void fill_ab_crc(ota_ab_data_t *pst_ab)
{
    uint32_t u32_crc;

    pst_ab->u32_crc32 = 0u; /* 保证 CRC 字段本身不参与计算前的干扰 */
    u32_crc = ota_slot_crc32(pst_ab, offsetof(ota_ab_data_t, u32_crc32));
    pst_ab->u32_crc32 = test_crc_to_be(u32_crc); /* ★ 独立实现转大端 */

    return;
}

/**
 * @brief   把主机序值转成大端表示（AVB 的 crc32 在磁盘上是 network order）
 * @note    ★ 测试侧独立实现，**不调用实现的 private static 转换**：
 *          否则就变成"测试与实现一起错"，验证不出真实字节序。
 */
static uint32_t ab_crc_to_be(uint32_t u32_v)
{
    uint8_t au8[4];

    au8[0] = (uint8_t)((u32_v >> 24) & 0xFFu);
    au8[1] = (uint8_t)((u32_v >> 16) & 0xFFu);
    au8[2] = (uint8_t)((u32_v >> 8) & 0xFFu);
    au8[3] = (uint8_t)(u32_v & 0xFFu);

    (void)memcpy(&u32_v, au8, sizeof(u32_v));

    return u32_v;
}

/**
 * @brief   造一个"已初始化"的 misc 分区文件（AVB 格式）
 * @param   c_active  当前应生效的槽 —— 通过 **priority 高低** 表达
 * @note    前面 2048 字节填标记数据（验证实现写在正确偏移）
 *          ★ AVB 没有 slot_suffix 字段，"当前槽"是由 priority 比较推导的，
 *            所以这里通过把 c_active 的 priority 设为 15、另一槽设为 14
 *            来"告诉"读取方当前槽是哪个。
 */
static void make_misc(char c_active)
{
    uint8_t        au8_pre[2048];
    ota_ab_data_t  st_ab;
    int32_t        s32_fd;
    uint32_t       u32_i;
    uint32_t       u32_crc;

    for (u32_i = 0u; u32_i < sizeof(au8_pre); u32_i++)
    {
        au8_pre[u32_i] = (uint8_t)(0xA5u ^ (u32_i & 0xFFu));
    }

    (void)memset(&st_ab, 0, sizeof(st_ab));
    (void)memcpy(st_ab.au8_magic, OTA_AB_MAGIC, OTA_AB_MAGIC_LEN);
    st_ab.u8_version_major = (uint8_t)OTA_AB_VERSION_MAJOR;
    st_ab.u8_version_minor = (uint8_t)OTA_AB_VERSION_MINOR;

    /* 两个槽初始都健康（模拟出厂状态，与 SPL 的 ab_data_init 一致）：
     * ★ successful_boot=1 且 tries=0 —— 这是"稳定槽"的合法组合。
     *   若写成 successful=1 且 tries>0，SPL 的 slot_normalize 会判为
     *   **非法状态**并把它打成 unbootable，回滚就没了。*/
    st_ab.ast_slots[0].u8_priority        = (OTA_SLOT_A == c_active) ? 15u : 14u;
    st_ab.ast_slots[0].u8_tries_remaining = 0u;
    st_ab.ast_slots[0].u8_successful_boot = 1u;

    st_ab.ast_slots[1].u8_priority        = (OTA_SLOT_B == c_active) ? 15u : 14u;
    st_ab.ast_slots[1].u8_tries_remaining = 0u;
    st_ab.ast_slots[1].u8_successful_boot = 1u;

    st_ab.u8_last_boot = (OTA_SLOT_A == c_active) ? 0u : 1u;

    /* ★ crc32 必须大端写入 */
    u32_crc = ota_slot_crc32(&st_ab, offsetof(ota_ab_data_t, u32_crc32));
    st_ab.u32_crc32 = ab_crc_to_be(u32_crc);

    s32_fd = open(OTA_MISC_DEV, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (s32_fd < 0)
    {
        printf("  FATAL 无法创建 %s\n", OTA_MISC_DEV);
        exit(2);
    }
    if (sizeof(au8_pre) != (size_t)write(s32_fd, au8_pre, sizeof(au8_pre)))
    {
        printf("  FATAL 写前置区失败\n");
        (void)close(s32_fd);
        exit(2);
    }
    if (sizeof(st_ab) != (size_t)write(s32_fd, &st_ab, sizeof(st_ab)))
    {
        printf("  FATAL 写控制块失败\n");
        (void)close(s32_fd);
        exit(2);
    }
    (void)close(s32_fd);

    return;
}

/**
 * @brief   从 misc 文件里读回元数据（测试侧独立实现，不经被测代码）
 * @note    ★ 读回后 u32_crc32 保持**磁盘原始字节**（大端表示），
 *          便于测试直接验证字节序。要比较时用 test_crc_from_be()。
 */
static int32_t read_misc_raw(ota_ab_data_t *pst_ab)
{
    int32_t s32_fd;
    ssize_t s64_got;

    s32_fd = open(TMP_MISC_PATH, O_RDONLY);
    if (s32_fd < 0)
    {
        return -1;
    }
    if ((off_t)MISC_AB_OFFSET != lseek(s32_fd, (off_t)MISC_AB_OFFSET, SEEK_SET))
    {
        (void)close(s32_fd);
        return -1;
    }
    s64_got = read(s32_fd, pst_ab, sizeof(*pst_ab));
    (void)close(s32_fd);

    return ((ssize_t)sizeof(*pst_ab) == s64_got) ? 0 : -1;
}

/**
 * @brief   直接把元数据写回 misc（模拟 SPL 侧的写行为，用于构造坏数据）
 * @note    ★ 已带 CRC（由调用者决定 CRC 是否正确），不再自动重算 ——
 *          因为测试需要构造"CRC 错误"的负例。
 *          正常路径请用 write_misc_raw_fix_crc()。
 */
static int32_t write_misc_raw(const ota_ab_data_t *pst_ab)
{
    int32_t s32_fd;
    ssize_t s64_written;

    s32_fd = open(TMP_MISC_PATH, O_RDWR);
    if (s32_fd < 0)
    {
        return -1;
    }

    if ((off_t)MISC_AB_OFFSET != lseek(s32_fd, (off_t)MISC_AB_OFFSET, SEEK_SET))
    {
        (void)close(s32_fd);
        return -1;
    }

    s64_written = write(s32_fd, pst_ab, sizeof(*pst_ab));
    (void)close(s32_fd);

    return ((ssize_t)sizeof(*pst_ab) == s64_written) ? 0 : -1;
}

/** @brief 改完字段后重算 CRC 再写回（模拟 SPL 的正常写路径）*/
static int32_t write_misc_raw_fix_crc(ota_ab_data_t *pst_ab)
{
    fill_ab_crc(pst_ab);

    return write_misc_raw(pst_ab);
}

/**
 * @brief   校验"偏移 2048 之前的区域未被改写"
 * @return  1 完好；0 被破坏
 */
static int32_t check_prefix_intact(void)
{
    uint8_t au8_pre[2048];
    int32_t s32_fd;
    ssize_t s64_got;
    uint32_t u32_i;

    s32_fd = open(TMP_MISC_PATH, O_RDONLY);
    if (s32_fd < 0)
    {
        return 0;
    }
    s64_got = read(s32_fd, au8_pre, sizeof(au8_pre));
    (void)close(s32_fd);

    if ((ssize_t)sizeof(au8_pre) != s64_got)
    {
        return 0;
    }

    for (u32_i = 0u; u32_i < sizeof(au8_pre); u32_i++)
    {
        if ((uint8_t)(0xA5u ^ (u32_i & 0xFFu)) != au8_pre[u32_i])
        {
            printf("  （偏移 %u 处被改写）\n", u32_i);
            return 0;
        }
    }

    return 1;
}

/* ================================================================
 * ① 结构布局 + CRC（★ 与 libavb 逐字段对齐）
 * ================================================================ */

static void test_struct_and_crc(void)
{
    ota_ab_data_t st_ab;
    uint8_t       au8_be[4];

    printf("\n--- ① 结构布局 + CRC（对齐 libavb）---\n");

    /* ★★ 尺寸与偏移：与 struct AvbABData 必须完全一致。
     *    这里刻意重复实现里已有的 _Static_assert ——
     *    因为 _Static_assert 是"编译期"保障，而这个 CHECK 是"运行期"，
     *    能在编译单元被意外改掉（比如有人加了 -D 覆盖）时也暴露。*/
    CHECK(32u == sizeof(ota_ab_data_t),
          "sizeof(ota_ab_data_t) = %zu，期望 32（AvbABData 大小）",
          sizeof(st_ab));
    CHECK(4u == sizeof(ota_ab_slot_t),
          "sizeof(ota_ab_slot_t) = %zu，期望 4（AvbABSlotData 大小）",
          sizeof(ota_ab_slot_t));
    CHECK(8u == offsetof(ota_ab_data_t, ast_slots),
          "slots 偏移 = %zu，期望 8", offsetof(ota_ab_data_t, ast_slots));
    CHECK(16u == offsetof(ota_ab_data_t, u8_last_boot),
          "last_boot 偏移 = %zu，期望 16",
          offsetof(ota_ab_data_t, u8_last_boot));
    CHECK(28u == offsetof(ota_ab_data_t, u32_crc32),
          "crc32 偏移 = %zu，期望 28", offsetof(ota_ab_data_t, u32_crc32));

    /* ★ magic 必须是 "\0AB0"，首字节是 0x00 */
    CHECK(0x00u == (uint8_t)OTA_AB_MAGIC[0],
          "magic[0] = 0x%02X，必须是 0x00（AVB 的 \"\\0AB0\"）",
          (uint8_t)OTA_AB_MAGIC[0]);
    CHECK(0x41u == (uint8_t)OTA_AB_MAGIC[1] &&
          0x42u == (uint8_t)OTA_AB_MAGIC[2] &&
          0x30u == (uint8_t)OTA_AB_MAGIC[3],
          "magic[1..3] 必须是 'A','B','0'，实得 %02X %02X %02X",
          (uint8_t)OTA_AB_MAGIC[1], (uint8_t)OTA_AB_MAGIC[2],
          (uint8_t)OTA_AB_MAGIC[3]);

    /* CRC32 标准向量：空串 = 0 */
    CHECK(0u == ota_slot_crc32("", 0u), "空串 CRC32 应为 0，实得 0x%08X",
          ota_slot_crc32("", 0u));

    /* ★ "123456789" 是 CRC32 的标准测试向量 → 0xCBF43926 */
    CHECK(0xCBF43926u == ota_slot_crc32("123456789", 9u),
          "\"123456789\" CRC32 应为 0xCBF43926（标准向量），实得 0x%08X",
          ota_slot_crc32("123456789", 9u));

    /* ---- ★★ 验证磁盘上的 crc32 是**大端** ---- */
    make_misc(OTA_SLOT_A);
    CHECK(0 == read_misc_raw(&st_ab), "读回失败");

    fill_ab(&st_ab,
            15u, 0u, 1u,
            14u, 0u, 1u,
            0u);
    /* 用大端表示构造期望值，再和磁盘上的原始 4 字节比对 */
    (void)memcpy(au8_be, &st_ab.u32_crc32, 4); /* 占位，下面重算 */

    /* 重新读一份干净数据来算期望 CRC */
    CHECK(0 == read_misc_raw(&st_ab), "读回失败");
    {
        uint32_t u32_expect =
            ota_slot_crc32(&st_ab, offsetof(ota_ab_data_t, u32_crc32));
        uint32_t u32_disk = test_crc_from_be(st_ab.u32_crc32);

        CHECK(u32_expect == u32_disk,
              "磁盘上的 CRC 按大端解释 = 0x%08X，但重算 = 0x%08X"
              "（字节序写错了？）",
              u32_disk, u32_expect);
    }

    (void)memcpy(au8_be, &st_ab.u32_crc32, 4);
    CHECK((15u == st_ab.ast_slots[0].u8_priority) &&
          (14u == st_ab.ast_slots[1].u8_priority),
          "make_misc(A) 造出的 priority 应为 A=15/B=14，实得 %u/%u",
          st_ab.ast_slots[0].u8_priority, st_ab.ast_slots[1].u8_priority);

    return;
}

/* ================================================================
 * ② 读当前槽（★ 推导，不是读字段）
 * ================================================================ */

static void test_get_current(void)
{
    ota_ab_data_t st_bad;

    printf("\n--- ② 读当前槽（推导语义）---\n");

    /* ---- 两槽都可启动，比 priority ---- */
    make_misc(OTA_SLOT_A);
    CHECK(OTA_SLOT_A == ota_slot_get_current(),
          "A 槽 priority 更高时当前槽应为 a，实得 %d", ota_slot_get_current());

    make_misc(OTA_SLOT_B);
    CHECK(OTA_SLOT_B == ota_slot_get_current(),
          "B 槽 priority 更高时当前槽应为 b，实得 %d", ota_slot_get_current());

    /* ★ 相等时取 A（与 SPL 的 `>` 而非 `>=` 一致）*/
    fill_ab(&st_bad, 15u, 0u, 1u, 15u, 0u, 1u, 0u);
    CHECK(0 == write_misc_raw_fix_crc(&st_bad), "写回失败");
    CHECK(OTA_SLOT_A == ota_slot_get_current(),
          "两槽 priority 相等时应取 a（与 SPL 一致），实得 %d",
          ota_slot_get_current());

    /* ---- 只有一个可启动 → 取它（哪怕 priority 更低）---- */
    /* B 不可启动（priority=0），A 可启动但 priority 只有 1 */
    fill_ab(&st_bad, 1u, 0u, 1u, 0u, 0u, 0u, 0u);
    CHECK(0 == write_misc_raw_fix_crc(&st_bad), "写回失败");
    CHECK(OTA_SLOT_A == ota_slot_get_current(),
          "只有 A 可启动时应取 a，实得 %d", ota_slot_get_current());

    /* A 不可启动（tries=0 且未成功），B 可启动 */
    fill_ab(&st_bad, 15u, 0u, 0u, 15u, 3u, 0u, 0u);
    CHECK(0 == write_misc_raw_fix_crc(&st_bad), "写回失败");
    CHECK(OTA_SLOT_B == ota_slot_get_current(),
          "只有 B 可启动时应取 b（A 虽 priority=15 但 tries=0 且未成功），"
          "实得 %d", ota_slot_get_current());

    /* ---- 两槽都不可启动 → 取 last_boot ---- */
    fill_ab(&st_bad, 0u, 0u, 0u, 0u, 0u, 0u, 1u);
    CHECK(0 == write_misc_raw_fix_crc(&st_bad), "写回失败");
    CHECK(OTA_SLOT_B == ota_slot_get_current(),
          "两槽都不可启动、last_boot=1 时应取 b，实得 %d",
          ota_slot_get_current());

    fill_ab(&st_bad, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
    CHECK(0 == write_misc_raw_fix_crc(&st_bad), "写回失败");
    CHECK(OTA_SLOT_A == ota_slot_get_current(),
          "两槽都不可启动、last_boot=0 时应取 a，实得 %d",
          ota_slot_get_current());

    /* ---- 坏 magic → 必须失败（不能默认返回 'a'）---- */
    make_misc(OTA_SLOT_A);
    if (0 == read_misc_raw(&st_bad))
    {
        st_bad.au8_magic[0] = 0xFFu;    /* magic 在偏移 0，首字节 */
        if (0 != write_misc_raw(&st_bad))
        {
            printf("  （构造坏 magic 失败）\n");
        }
    }
    CHECK(-1 == ota_slot_get_current(),
          "坏 magic 应返回 -1（不能静默当成 a 槽）");

    /* ---- 坏 CRC → 必须失败 ---- */
    make_misc(OTA_SLOT_A);
    if (0 == read_misc_raw(&st_bad))
    {
        st_bad.u32_crc32 ^= 0xFFFFFFFFu;   /* ★ 直接改磁盘字节，破坏大端值 */
        if (0 != write_misc_raw(&st_bad))
        {
            printf("  （构造坏 CRC 失败）\n");
        }
    }
    CHECK(-1 == ota_slot_get_current(), "坏 CRC 应返回 -1");

    /* ---- 改一个 priority 字节但不更新 CRC → 必须失败（证明 CRC 覆盖到位）---- */
    make_misc(OTA_SLOT_A);
    if (0 == read_misc_raw(&st_bad))
    {
        st_bad.ast_slots[0].u8_priority = 7u;  /* 只改数据，不动 CRC */
        if (0 != write_misc_raw(&st_bad))
        {
            printf("  （构造 CRC 不覆盖的数据失败）\n");
        }
    }
    CHECK(-1 == ota_slot_get_current(),
          "改了 slots[0].priority 但未更新 CRC，应返回 -1"
          "（说明 CRC 覆盖到了 slots 区）");

    /* ---- 版本号过高 → 必须失败 ---- */
    make_misc(OTA_SLOT_A);
    if (0 == read_misc_raw(&st_bad))
    {
        st_bad.u8_version_major = 9u;
        if (0 != write_misc_raw_fix_crc(&st_bad))
        {
            printf("  （构造高版本失败）\n");
        }
    }
    CHECK(-1 == ota_slot_get_current(),
          "version_major=9 应返回 -1（版本代次不支持）");

    /* probe 应成功（且会修复上面的非法数据）*/
    make_misc(OTA_SLOT_A);
    CHECK(0 == ota_slot_probe(), "probe 应成功，实得 %d", ota_slot_probe());

    /* ---- 文件不存在 → 必须失败 ---- */
    (void)remove(TMP_MISC_PATH);
    CHECK(-1 == ota_slot_get_current(), "misc 不存在应返回 -1");

    return;
}

/* ================================================================
 * ③ set_active：★ 目标槽升到 15，旧槽降到 14（保留回滚）
 * ================================================================ */

static void test_set_active(void)
{
    ota_ab_data_t st_ab;
    int32_t       s32_ret;

    printf("\n--- ③ 切换活动槽（priority 抬升，旧槽保留可启动）---\n");

    /* ---- 从 a 切到 b ---- */
    make_misc(OTA_SLOT_A);

    s32_ret = ota_slot_set_active(OTA_SLOT_B);
    CHECK(0 == s32_ret, "set_active('b') 应成功，实得 %d", s32_ret);

    /* 读回原始字节验证（不经被测的 get 函数）*/
    CHECK(0 == read_misc_raw(&st_ab), "读回元数据失败");

    /* ★★ 核心断言 ①：目标槽（b）升到最高优先级 */
    CHECK(15u == st_ab.ast_slots[1].u8_priority,
          "b 槽 priority = %u，期望 15", st_ab.ast_slots[1].u8_priority);
    CHECK(OTA_SLOT_TRIES == st_ab.ast_slots[1].u8_tries_remaining,
          "b 槽 tries = %u，期望 %u",
          st_ab.ast_slots[1].u8_tries_remaining, OTA_SLOT_TRIES);
    CHECK(0u == st_ab.ast_slots[1].u8_successful_boot,
          "b 槽 successful_boot = %u，期望 0（待验证）",
          st_ab.ast_slots[1].u8_successful_boot);

    /* ★★ 核心断言 ②：旧槽（a）降到 14 —— **不是 0**！
     *    这是与旧实现最关键的语义差别：置 0 会把回滚通路一起删掉。*/
    CHECK(14u == st_ab.ast_slots[0].u8_priority,
          "a 槽 priority = %u，期望 14（**仍可启动，保留回滚**）。"
          "若为 0 则回滚通路已断",
          st_ab.ast_slots[0].u8_priority);

    /* ★ 该槽必须仍被判为可启动 */
    CHECK(1 == ota_slot_is_bootable(OTA_SLOT_A),
          "切换后 a 槽应仍**可启动**（回滚依赖此性质），实得 %d",
          ota_slot_is_bootable(OTA_SLOT_A));

    /* ★ 写回后 CRC 必须自洽（大端校验）*/
    {
        uint32_t u32_calc =
            ota_slot_crc32(&st_ab, offsetof(ota_ab_data_t, u32_crc32));

        CHECK(u32_calc == test_crc_from_be(st_ab.u32_crc32),
              "写回后的 CRC 不自洽（算出 0x%08X，磁盘 0x%08X）"
              " —— SPL 会忽略整份元数据",
              u32_calc, test_crc_from_be(st_ab.u32_crc32));
    }

    /* ★ 偏移 2048 之前的数据必须完好（证明没写到偏移 0）*/
    CHECK(1 == check_prefix_intact(),
          "偏移 2048 之前的区域被改写了（写到错的地方？）");

    /* get_current 应反映新槽 */
    CHECK(OTA_SLOT_B == ota_slot_get_current(),
          "set_active 后 get_current 应为 b，实得 %d", ota_slot_get_current());

    /* ★ 此时两槽都可启动，且 B 优先级更高 → 反向验证"推导"逻辑 */
    CHECK(1 == ota_slot_is_bootable(OTA_SLOT_B),
          "b 槽应可启动（tries>0）");

    /* ---- 再切回 a ---- */
    s32_ret = ota_slot_set_active(OTA_SLOT_A);
    CHECK(0 == s32_ret, "set_active('a') 应成功，实得 %d", s32_ret);
    CHECK(0 == read_misc_raw(&st_ab), "读回失败");
    CHECK(15u == st_ab.ast_slots[0].u8_priority, "a 槽 priority 应升为 15");
    /* ★ b 槽此时是 15，应被降到 14 */
    CHECK(14u == st_ab.ast_slots[1].u8_priority,
          "b 槽 priority 应降为 14（保留可启动），实得 %u",
          st_ab.ast_slots[1].u8_priority);
    CHECK(OTA_SLOT_A == ota_slot_get_current(),
          "切回后当前槽应为 a，实得 %d", ota_slot_get_current());

    /* ---- 旧槽 priority 已低于 15 时不应再被下调 ---- */
    /* 先造出 A=15/B=1 的状态，然后激活 A：B 是 1，不该被动成 14 */
    {
        ota_ab_data_t st_tmp;

        fill_ab(&st_tmp, 15u, 3u, 0u, 1u, 3u, 0u, 0u);
        CHECK(0 == write_misc_raw_fix_crc(&st_tmp), "写回失败");
        CHECK(0 == ota_slot_set_active(OTA_SLOT_A), "set_active 失败");
        CHECK(0 == read_misc_raw(&st_tmp), "读回失败");
        CHECK(1u == st_tmp.ast_slots[1].u8_priority,
              "旧槽 priority=1（本就低于 15）不应被改动，实得 %u",
              st_tmp.ast_slots[1].u8_priority);
    }

    /* ---- ★ 非法槽位参数必须被拒（且不修改文件）---- */
    make_misc(OTA_SLOT_A);
    CHECK(-1 == ota_slot_set_active('z'),
          "set_active('z') 应被拒（静默当 a 槽处理会改错槽）");
    CHECK(0 == read_misc_raw(&st_ab), "读回失败");
    CHECK(15u == st_ab.ast_slots[0].u8_priority &&
          14u == st_ab.ast_slots[1].u8_priority,
          "非法参数不应修改 priority，实得 A=%u/B=%u",
          st_ab.ast_slots[0].u8_priority, st_ab.ast_slots[1].u8_priority);

    CHECK(-1 == ota_slot_set_active('\0'), "set_active(0) 应被拒");
    CHECK(-1 == ota_slot_set_active('A'),
          "set_active('A') 应被拒（大写不是合法槽标识）");

    return;
}

/* ================================================================
 * ④ mark_successful + 查询
 * ================================================================ */

static void test_mark_successful_and_query(void)
{
    ota_ab_data_t st_ab;
    int32_t       s32_ret;

    printf("\n--- ④ 标记成功 + 各查询接口 ---\n");

    make_misc(OTA_SLOT_A);

    /* 切到 b（b 变成待验证：priority=15, tries=3, successful=0）*/
    CHECK(0 == ota_slot_set_active(OTA_SLOT_B), "set_active 失败");

    CHECK(OTA_SLOT_TRIES == ota_slot_get_tries(OTA_SLOT_B),
          "b 槽 tries = %d，期望 %u", ota_slot_get_tries(OTA_SLOT_B),
          OTA_SLOT_TRIES);
    CHECK(0 == ota_slot_is_successful(OTA_SLOT_B),
          "b 槽应为未成功，实得 %d", ota_slot_is_successful(OTA_SLOT_B));
    CHECK(15 == ota_slot_get_priority(OTA_SLOT_B),
          "b 槽 priority = %d，期望 15", ota_slot_get_priority(OTA_SLOT_B));
    CHECK(14 == ota_slot_get_priority(OTA_SLOT_A),
          "a 槽 priority = %d，期望 14", ota_slot_get_priority(OTA_SLOT_A));
    CHECK(1 == ota_slot_is_bootable(OTA_SLOT_B), "b 槽应可启动");

    /* 标记成功 */
    s32_ret = ota_slot_mark_successful(OTA_SLOT_B);
    CHECK(0 == s32_ret, "mark_successful 应成功，实得 %d", s32_ret);

    CHECK(1 == ota_slot_is_successful(OTA_SLOT_B),
          "b 槽应已标记成功，实得 %d", ota_slot_is_successful(OTA_SLOT_B));
    CHECK(0 == ota_slot_get_tries(OTA_SLOT_B),
          "标记成功后 tries 应清零，实得 %d", ota_slot_get_tries(OTA_SLOT_B));
    CHECK(15 == ota_slot_get_priority(OTA_SLOT_B),
          "标记成功后 priority 应为 15，实得 %d",
          ota_slot_get_priority(OTA_SLOT_B));

    /* ★ last_boot 必须被写成 b —— SPL 只读不写，靠它兜底 */
    CHECK(OTA_SLOT_B == ota_slot_get_last_boot(),
          "标记成功后 last_boot 应为 b，实得 %d", ota_slot_get_last_boot());

    /* CRC 仍自洽 */
    CHECK(0 == read_misc_raw(&st_ab), "读回失败");
    {
        uint32_t u32_calc =
            ota_slot_crc32(&st_ab, offsetof(ota_ab_data_t, u32_crc32));

        CHECK(u32_calc == test_crc_from_be(st_ab.u32_crc32),
              "mark_successful 后 CRC 不自洽");
    }

    /* ★★ 关键：successful=1 时 tries 必须同时为 0。
     *    否则 SPL 的 slot_normalize 会判定为**非法状态**并打成 unbootable ——
     *    表现为"标记成功反而变砖"。*/
    CHECK((1u == st_ab.ast_slots[1].u8_successful_boot) &&
          (0u == st_ab.ast_slots[1].u8_tries_remaining),
          "successful=%u 与 tries=%u 必须同时为 (1,0)，"
          "否则 SPL 视为非法状态并置 unbootable",
          st_ab.ast_slots[1].u8_successful_boot,
          st_ab.ast_slots[1].u8_tries_remaining);

    /* ★ mark_successful 必须保留其他槽的信息（读-改-写，不是只写自己的）*/
    CHECK(14u == st_ab.ast_slots[0].u8_priority,
          "a 槽 priority 被改成了 %u，期望保持 14",
          st_ab.ast_slots[0].u8_priority);

    /* ★★ 拒绝把不可启动的槽洗白（与 libavb 一致）*/
    /* 造一个 tries=0 且未成功的槽：不可启动 */
    {
        ota_ab_data_t st_bad;

        fill_ab(&st_bad, 15u, 0u, 0u, 14u, 0u, 0u, 0u);
        CHECK(0 == write_misc_raw_fix_crc(&st_bad), "写回失败");
        CHECK(0 == ota_slot_is_bootable(OTA_SLOT_A),
              "A 槽 tries=0 且未成功，应判为不可启动，实得 %d",
              ota_slot_is_bootable(OTA_SLOT_A));
        CHECK(-1 == ota_slot_mark_successful(OTA_SLOT_A),
              "不可启动的槽必须拒绝标记成功（否则坏固件会被洗白）");
        /* 确认文件真的没被改 */
        CHECK(0 == read_misc_raw(&st_bad), "读回失败");
        CHECK(0u == st_bad.ast_slots[0].u8_successful_boot,
              "被拒的调用不应修改文件，实得 successful=%u",
              st_bad.ast_slots[0].u8_successful_boot);
    }

    /* ★ 回滚成功后再标记成功：旧槽被降级但仍可通过重试变成可启动 */
    make_misc(OTA_SLOT_A);
    CHECK(0 == ota_slot_set_active(OTA_SLOT_B), "set_active 失败");
    /* 模拟回滚到 a 之后，a 被重新激活（比如再次升级尝试）*/
    CHECK(0 == ota_slot_set_active(OTA_SLOT_A), "set_active 失败");
    CHECK(0 == ota_slot_mark_successful(OTA_SLOT_A),
          "重新激活后的 a 槽应可标记成功（tries 是新的 3）");
    CHECK(OTA_SLOT_A == ota_slot_get_last_boot(),
          "last_boot 应更新为 a，实得 %d", ota_slot_get_last_boot());

    /* 非法参数 */
    CHECK(-1 == ota_slot_mark_successful('z'), "非法槽位应被拒");
    CHECK(-1 == ota_slot_get_tries('z'), "非法槽位查询应返回 -1");
    CHECK(-1 == ota_slot_is_successful('z'), "非法槽位查询应返回 -1");
    CHECK(-1 == ota_slot_get_priority('z'), "非法槽位查询应返回 -1");
    CHECK(-1 == ota_slot_is_bootable('z'), "非法槽位查询应返回 -1");

    /* misc 不存在时查询应失败 */
    (void)remove(TMP_MISC_PATH);
    CHECK(-1 == ota_slot_get_tries(OTA_SLOT_A), "misc 不存在应返回 -1");
    CHECK(-1 == ota_slot_mark_successful(OTA_SLOT_A),
          "misc 不存在时 mark_successful 应失败");
    CHECK(-1 == ota_slot_get_last_boot(), "misc 不存在应返回 -1");

    return;
}

/* ================================================================
 * ⑤ 回滚场景：tries 递减到 0 → 槽失效 → 自动切另一槽
 *
 * ★ 注意：扣减 tries 是 **SPL 侧**做的（`spl_ab_decrease_tries`），
 *   这里直接改文件模拟它的行为，用来验证：
 *   · app 能正确观察到"槽要失效了"
 *   · tries=0 且未成功 → is_bootable 变 0 → 选槽自动切走
 * ================================================================ */

static void test_rollback_semantics(void)
{
    ota_ab_data_t st_ab;
    uint8_t       u8_tries;

    printf("\n--- ⑤ 回滚场景（模拟 SPL 扣减 tries）---\n");

    make_misc(OTA_SLOT_A);
    CHECK(0 == ota_slot_set_active(OTA_SLOT_B), "set_active 失败");

    /* 模拟 SPL 每次启动前扣一次 tries（直接改文件，模拟 SPL 行为）*/
    for (u8_tries = OTA_SLOT_TRIES; u8_tries > 0u; u8_tries--)
    {
        CHECK(u8_tries == (uint8_t)ota_slot_get_tries(OTA_SLOT_B),
              "扣减前 b 槽 tries = %d，期望 %u",
              ota_slot_get_tries(OTA_SLOT_B), u8_tries);
        CHECK(1 == ota_slot_is_bootable(OTA_SLOT_B),
              "tries=%u 时 b 槽仍应可启动", u8_tries);

        /* 模拟 SPL：读-改-写（用 helper，自动重算大端 CRC）*/
        CHECK(0 == read_misc_raw(&st_ab), "读回失败");
        st_ab.ast_slots[1].u8_tries_remaining = (uint8_t)(u8_tries - 1u);
        CHECK(0 == write_misc_raw_fix_crc(&st_ab), "模拟 SPL 写回失败");
    }

    /* tries 已到 0，且未标记成功 → 该槽失效 */
    CHECK(0 == ota_slot_get_tries(OTA_SLOT_B),
          "3 次扣减后 tries 应为 0，实得 %d", ota_slot_get_tries(OTA_SLOT_B));
    CHECK(0 == ota_slot_is_successful(OTA_SLOT_B),
          "未标记成功的槽应仍为未成功状态");
    CHECK(0 == ota_slot_is_bootable(OTA_SLOT_B),
          "tries=0 且未成功 → b 槽应判为**不可启动**，实得 %d",
          ota_slot_is_bootable(OTA_SLOT_B));

    /* ★★ 这就是"自动回滚"：B 不可启动了，且 A 仍可启动（priority=14）→ 选 A */
    CHECK(1 == ota_slot_is_bootable(OTA_SLOT_A),
          "回滚目标 a 槽必须可启动（这就是 set_active 不把旧槽置 0 的意义）");
    CHECK(OTA_SLOT_A == ota_slot_get_current(),
          "b 槽失效后当前槽应自动变回 a（回滚），实得 %d",
          ota_slot_get_current());

    /* ---- 对比：若按旧实现把 A 置 0，就再也回不去了 ---- */
    fill_ab(&st_ab, 0u, 0u, 0u, 15u, 0u, 0u, 0u);
    CHECK(0 == write_misc_raw_fix_crc(&st_ab), "写回失败");
    CHECK(0 == ota_slot_is_bootable(OTA_SLOT_A), "A 置 0 后应不可启动");
    CHECK(0 == ota_slot_is_bootable(OTA_SLOT_B), "B tries=0 应不可启动");
    /* 两槽都不可启动时只能靠 last_boot —— 这正是旧实现的窘境 */
    CHECK(OTA_SLOT_A == ota_slot_get_current(),
          "两槽都不可启动时退化为 last_boot（=0 → a）");

    return;
}

/* ================================================================
 * ⑥ probe 只探测不自愈；自愈只发生在"本来就要写"的接口里
 * ================================================================ */

static void test_probe_and_no_side_effect(void)
{
    ota_ab_data_t st_ab;

    printf("\n--- ⑥ probe 只探测不自愈 + 自愈语义 ---\n");

    /* ---- ★★ 坏 magic → probe 必须**失败**，且不改文件 ----
     *
     * 为什么 probe 不该自愈：
     *   probe 的语义是"体检"不是"治疗"。若它悄悄把非法元数据改成默认值，
     *   调用方（ota_agent）就永远看不到"misc 数据坏了"这个信号 ——
     *   而那通常是更严重问题的征兆（SPL 写失败 / 分区表错 / 闪存坏块）。
     *   体检发现指标异常应该拒绝手术，而不是偷偷喂药。
     *
     *   SPL 侧确实自愈（spl_ab_data_read 里 init + write），但那是
     *   **不可避免**的：它每次开机都要读，不自愈就卡死。
     *   用户态有选择，所以选择"拒绝"。*/
    make_misc(OTA_SLOT_A);
    CHECK(0 == read_misc_raw(&st_ab), "读回失败");
    (void)memset(st_ab.au8_magic, 0xFF, sizeof(st_ab.au8_magic));
    CHECK(0 == write_misc_raw(&st_ab), "写回失败");

    CHECK(-1 == ota_slot_probe(),
          "★ 坏 magic 时 probe 应返回 -1（只探测不自愈），实得 %d",
          ota_slot_probe());
    /* ★★ 关键：probe 失败后文件必须**原样**，证明没有偷偷写 */
    CHECK(0 == read_misc_raw(&st_ab), "读回失败");
    CHECK(0xFFu == st_ab.au8_magic[0],
          "probe 失败时不应修改文件（magic 应保持 0xFF），实得 %02X",
          st_ab.au8_magic[0]);

    /* ---- 坏 CRC → 同样必须失败且不改文件 ---- */
    make_misc(OTA_SLOT_A);
    CHECK(0 == read_misc_raw(&st_ab), "读回失败");
    st_ab.u32_crc32 ^= 0xFFFFFFFFu;
    CHECK(0 == write_misc_raw(&st_ab), "写回失败");
    CHECK(-1 == ota_slot_probe(), "坏 CRC 时 probe 应返回 -1");
    CHECK(0 == read_misc_raw(&st_ab), "读回失败");
    {
        /* ★ probe 失败后 CRC 必须原样 —— 证明它没有偷偷写回去 */
        ota_ab_data_t st_now;

        CHECK(0 == read_misc_raw(&st_now), "读回失败");
        CHECK(st_now.u32_crc32 == st_ab.u32_crc32,
              "坏 CRC 时 probe 不应修改文件（CRC 应保持原样）");
    }

    /* ---- 合法数据 → probe 成功 ---- */
    make_misc(OTA_SLOT_A);
    CHECK(0 == ota_slot_probe(), "合法数据 probe 应成功，实得 %d",
          ota_slot_probe());
    CHECK(OTA_SLOT_A == ota_slot_get_current(),
          "probe 后当前槽应为 a，实得 %d", ota_slot_get_current());

    /* ---- ★ 自愈发生在 set_active 里（它本来就要写）----
     *
     * set_active 走的是 ab_data_load_or_init：读到非法元数据就重置为
     * 默认值再改字段。这样"元数据坏了 + 用户主动切槽"这个场景
     * 能自愈，而不是让用户卡死在一个坏掉的 misc 上。*/
    make_misc(OTA_SLOT_A);
    CHECK(0 == read_misc_raw(&st_ab), "读回失败");
    (void)memset(st_ab.au8_magic, 0xFF, sizeof(st_ab.au8_magic));
    CHECK(0 == write_misc_raw(&st_ab), "写回失败");

    CHECK(0 == ota_slot_set_active(OTA_SLOT_B),
          "★ 元数据坏时 set_active 应自愈成功（它本来就要写），实得 %d",
          ota_slot_set_active(OTA_SLOT_B));
    CHECK(0 == read_misc_raw(&st_ab), "读回失败");
    CHECK(0 == memcmp(st_ab.au8_magic, OTA_AB_MAGIC, OTA_AB_MAGIC_LEN),
          "set_active 自愈后 magic 应为 \\0AB0，实得 %02X %02X %02X %02X",
          st_ab.au8_magic[0], st_ab.au8_magic[1],
          st_ab.au8_magic[2], st_ab.au8_magic[3]);
    /* ★ 自愈是"重置成默认值"再改字段，所以目标槽 B 必须被正确激活 */
    CHECK(OTA_SLOT_B == ota_slot_get_current(),
          "自愈后 set_active('b') 仍应生效，当前槽实得 %d",
          ota_slot_get_current());
    CHECK(15u == st_ab.ast_slots[1].u8_priority,
          "自愈后 b 槽 priority 应为 15，实得 %u",
          st_ab.ast_slots[1].u8_priority);

    /* ★ 纯读接口不应有副作用：get_current 遇到坏数据只报错，不改文件 */
    make_misc(OTA_SLOT_A);
    CHECK(0 == read_misc_raw(&st_ab), "读回失败");
    (void)memset(st_ab.au8_magic, 0xFF, sizeof(st_ab.au8_magic));
    CHECK(0 == write_misc_raw(&st_ab), "写回失败");
    CHECK(-1 == ota_slot_get_current(), "get_current 遇坏 magic 应返回 -1");
    CHECK(0 == read_misc_raw(&st_ab), "读回失败");
    CHECK(0xFFu == st_ab.au8_magic[0],
          "get_current 不应修改文件（magic 应保持 0xFF），实得 %02X",
          st_ab.au8_magic[0]);

    return;
}

/* ================================================================ */

int main(void)
{
    printf("================================================\n");
    printf("  ota_slot 单测（misc = %s）\n", TMP_MISC_PATH);
    printf("  ★ AVB 格式（magic \\0AB0，大端 CRC32，与 SPL 互通）\n");
    printf("================================================\n");

    test_struct_and_crc();
    test_get_current();
    test_set_active();
    test_mark_successful_and_query();
    test_rollback_semantics();
    test_probe_and_no_side_effect();

    (void)remove(TMP_MISC_PATH);

    printf("\n================================================\n");
    if (0 == g_s32_fail)
    {
        printf("  \033[32m★ 全部 %d 条断言通过\033[0m\n", g_s32_pass);
    }
    else
    {
        printf("  \033[31m✗ %d 条失败（通过 %d）\033[0m\n", g_s32_fail, g_s32_pass);
    }
    printf("================================================\n");

    return (0 == g_s32_fail) ? 0 : 1;
}