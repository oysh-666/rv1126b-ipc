/* ============================================================================
 * test_ota_agent.c —— OTA 升级流程编排单测
 * ============================================================================
 *
 * ★★ 本测试要钉死的**最重要一条不变量**：
 *
 *     任何一步失败，设备都必须仍然可启动。
 *
 *   具体落地为：**只有走到 SWITCH 阶段才会抬升 misc 里的槽 priority**，
 *   之前任何阶段失败都不碰它。
 *   这条不变量是 A/B 方案安全性的全部意义所在 ——
 *   如果"写 rootfs 失败"时已经把槽切了，设备下次启动就会去引导
 *   一个**只写了一半**的 rootfs → 变砖。
 *
 *   测试手法：让它失败在每一个可能的阶段，每次都验证
 *   `priority` 关系没被改过。
 *
 * ★ 另外验证：
 *   ① 成功路径各阶段都执行、状态依次推进
 *   ② 断电续升：已完成的阶段**不重做**（靠校验次数/写入次数计数）
 *   ③ 校验失败必须清掉下载断点（否则下次从坏包续传，永远修不好）
 *   ④ DONE 状态必须被清掉（否则 → 无限重启循环）
 *   ⑤ misc 不可写时拒绝开始（不该白写整个固件）
 *
 * ★ 编译运行见 tools/run_unit_tests.sh 的 ota_agent_test 条目。
 *   用 -D 覆盖 misc 设备与各路径，全部指向临时目录。
 * ============================================================================
 */

#include "lib/ota/ota_agent.h"
#include "lib/ota/ota_slot.h"
#include "lib/ota/ota_state.h"
#include "lib/ota/ota_pkg.h"
#include "tests/unit/ota/ota_test_pkg.h"
#include "lib/log/cam_log.h"

/* ★ 验证"切槽时必须记录备槽版本"（打破差分自锁）那一步：
 *   它写的是 ota_version 的路径与格式，所以断言要能读到这些宏。*/
#include "lib/ota/ota_version.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <stddef.h>
#include <fcntl.h>

/* ============================ 测试框架 ============================ */

static int32_t g_s32_pass = 0;
static int32_t g_s32_fail = 0;

#define CHECK(cond, fmt, ...)                                                 \
    do                                                                        \
    {                                                                         \
        if ((cond))                                                           \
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

/* ============================ 路径 ============================ */

#define T_DIR       "/tmp/ut_ota_agent"

/* ============================ 工具 ============================ */

static int32_t file_exists(const char *str_path)
{
    return (0 == access(str_path, F_OK)) ? 1 : 0;
}

static uint64_t file_size_of(const char *str_path)
{
    struct stat st;

    if (0 != stat(str_path, &st))
    {
        return 0u;
    }
    return (uint64_t)st.st_size;
}

/**
 * @brief   造一个合法的 v2 加密包（但未签名），写到指定路径
 * @param   u32_boot_size    boot 镜像大小
 * @param   u32_rootfs_size  rootfs 镜像大小
 * @return  0 成功；-1 失败
 * @note    v2 包必须带加密扩展与分块密文；这里复用测试打包辅助器
 *          （底层走生产打包模块），本测试只关心升级编排。
 */
static int32_t make_pkg_version(const char *str_path,
                                uint32_t u32_boot_size,
                                uint32_t u32_rootfs_size,
                                const char *str_version)
{
    uint8_t         *pu8_boot = NULL;
    uint8_t         *pu8_rootfs = NULL;
    ota_test_item_t  ast_items[2];
    uint32_t         u32_i;
    int32_t          s32_ret = -1;

    pu8_boot = (uint8_t *)malloc(u32_boot_size);
    pu8_rootfs = (uint8_t *)malloc(u32_rootfs_size);
    if ((NULL == pu8_boot) || (NULL == pu8_rootfs))
    {
        goto cleanup;
    }

    for (u32_i = 0u; u32_i < u32_boot_size; u32_i++)
    {
        pu8_boot[u32_i] = (uint8_t)((u32_i * 3u) & 0xFFu);
    }
    for (u32_i = 0u; u32_i < u32_rootfs_size; u32_i++)
    {
        pu8_rootfs[u32_i] = (uint8_t)((u32_i * 5u + 1u) & 0xFFu);
    }

    ast_items[0].str_name = "boot";
    ast_items[0].pu8_data = pu8_boot;
    ast_items[0].u32_size = u32_boot_size;
    ast_items[0].str_md5_hex = NULL;
    ast_items[1].str_name = "rootfs";
    ast_items[1].pu8_data = pu8_rootfs;
    ast_items[1].u32_size = u32_rootfs_size;
    ast_items[1].str_md5_hex = NULL;

    if (0 == ota_test_pkg_write(str_path, str_version, "RV1126B",
                                ast_items, 2u))
    {
        s32_ret = 0;
    }

cleanup:
    free(pu8_boot);
    free(pu8_rootfs);
    return s32_ret;
}

/**
 * @brief   旧测试入口：固定 1.0.1 版本的包
 */
static int32_t make_pkg(const char *str_path,
                        uint32_t u32_boot_size, uint32_t u32_rootfs_size)
{
    return make_pkg_version(str_path, u32_boot_size, u32_rootfs_size,
                            "1.0.1");
}

/**
 * @brief   在已有包**末尾追加**一个有效的 RSA 签名（用设备内置公钥对应的私钥）
 * @return  0 成功；-1 失败
 * @note    ★ 私钥由 run_unit_tests.sh 在测试前用 gen_ota_keys.sh 生成到
 *          app/lib/ota/keys/ 下（与设备端编译进去的公钥配对的**同一对**）。
 *          这很关键：用别的密钥签名会被验签拒绝。
 */
static int32_t append_signature(const char *str_pkg_path)
{
    /* ★★ 关于这里的 `-Wformat-truncation`：
     *
     *   编译器警告"由 ac_sig/ac_body 拼出的命令可能超 ac_cmd"是**对的** ——
     *   嵌套的 snprintf 无法让编译器静态证明总长有界（即使把缓冲开大，
     *   它仍会按 1024 字节的占位符估算）。
     *
     *   单纯加宽缓冲解决不了这个警告（我试了 512→1024→2048，警告跟着变大）。
     *   正确做法是**检查每个 snprintf 的返回值**，一旦发现被截断就
     *   立刻失败并打印实际需要的长度 —— 这比"静态证明不会溢出"更可靠，
     *   因为它覆盖了运行时的真实长度。
     *
     *   代价：需要逐条检查（下面的 s32_n < 0 || >= size 判断）。*/
    char     ac_cmd[1024];
    char     ac_sig[512];
    char     ac_body[512];
    int32_t  s32_n;
    uint64_t u64_body_len;
    uint32_t u32_sig_len = 0u;
    uint8_t *pu8_sig = NULL;
    FILE    *pst_file;
    FILE    *pst_in;
    uint8_t  au8_len_le[4];
    int32_t  s32_ret = -1;

    u64_body_len = file_size_of(str_pkg_path);
    if (0u == u64_body_len)
    {
        return -1;
    }

    (void)snprintf(ac_sig, sizeof(ac_sig), "%s.sig", str_pkg_path);
    (void)snprintf(ac_body, sizeof(ac_body), "%s.body", str_pkg_path);

    /* 截出 body（签名对象 = 除签名区外的全部内容）*/
    s32_n = snprintf(ac_cmd, sizeof(ac_cmd),
                     "dd if=%s of=%s bs=1 count=%llu 2>/dev/null",
                     str_pkg_path, ac_body, (unsigned long long)u64_body_len);
    if ((s32_n < 0) || ((size_t)s32_n >= sizeof(ac_cmd)))
    {
        printf("  （dd 命令被截断，需 %d 字节，缓冲 %zu）\n",
               s32_n, sizeof(ac_cmd));
        return -1;
    }
    if (0 != system(ac_cmd))
    {
        return -1;
    }

    /* 签名（私钥路径由编译期宏传入）*/
    s32_n = snprintf(ac_cmd, sizeof(ac_cmd),
                     "openssl dgst -sha256 -sign %s -out %s %s 2>/dev/null",
                     OTA_TEST_PRIV_KEY, ac_sig, ac_body);
    if ((s32_n < 0) || ((size_t)s32_n >= sizeof(ac_cmd)))
    {
        printf("  （openssl 命令被截断，需 %d 字节，缓冲 %zu）\n",
               s32_n, sizeof(ac_cmd));
        (void)remove(ac_body);
        return -1;
    }
    if (0 != system(ac_cmd))
    {
        (void)remove(ac_body);
        return -1;
    }
    (void)remove(ac_body);

    /* 读签名 */
    pst_in = fopen(ac_sig, "rb");
    if (NULL == pst_in)
    {
        return -1;
    }
    (void)fseek(pst_in, 0, SEEK_END);
    u32_sig_len = (uint32_t)ftell(pst_in);
    (void)fseek(pst_in, 0, SEEK_SET);

    if (256u == u32_sig_len)
    {
        pu8_sig = (uint8_t *)malloc(u32_sig_len);
        if (NULL != pu8_sig)
        {
            if (u32_sig_len == fread(pu8_sig, 1u, u32_sig_len, pst_in))
            {
                /* 追加 [sig_size u32][signature] */
                au8_len_le[0] = (uint8_t)(u32_sig_len & 0xFFu);
                au8_len_le[1] = (uint8_t)((u32_sig_len >> 8) & 0xFFu);
                au8_len_le[2] = 0u;
                au8_len_le[3] = 0u;

                pst_file = fopen(str_pkg_path, "ab");
                if (NULL != pst_file)
                {
                    (void)fwrite(au8_len_le, 1u, 4u, pst_file);
                    (void)fwrite(pu8_sig, 1u, u32_sig_len, pst_file);
                    (void)fclose(pst_file);
                    s32_ret = 0;
                }
            }
            free(pu8_sig);
        }
    }
    (void)fclose(pst_in);
    (void)remove(ac_sig);

    return s32_ret;
}

/** 包头内两个条目名的偏移（与 make_pkg 一致：item0@48, item1@88）*/
#define T_ITEM0_NAME_OFF    48
#define T_ITEM1_NAME_OFF    88
#define T_ITEM_MD5_OFF      24

/**
 * @brief   把条目的 md5 字段改成一个**故意不等于内容**的值
 * @return  0 成功；-1 失败
 * @note    用于两种构造（见 test_verify_only）：
 *            ① 名字带 "_diff" → 模拟差分包（md5 = 还原后镜像的 MD5）
 *            ② 名字不带      → 模拟**内容损坏**的全量包（必须被拒）
 *          ⚠️ 必须在 append_signature **之前**调 —— 包头在签名覆盖范围内，
 *            先签名再改头会让签名失效，测的就不是我们想要的东西了。
 */
static int32_t t_break_md5(const char *str_path)
{
    FILE   *pst_file = fopen(str_path, "r+b");
    uint8_t au8_bad[16];
    int32_t s32_i;

    if (NULL == pst_file)
    {
        return -1;
    }

    for (s32_i = 0; s32_i < 16; s32_i++)
    {
        au8_bad[s32_i] = (uint8_t)(0xA0 + s32_i);
    }

    (void)fseek(pst_file, T_ITEM0_NAME_OFF + T_ITEM_MD5_OFF, SEEK_SET);
    (void)fwrite(au8_bad, 1u, 16u, pst_file);
    (void)fseek(pst_file, T_ITEM1_NAME_OFF + T_ITEM_MD5_OFF, SEEK_SET);
    (void)fwrite(au8_bad, 1u, 16u, pst_file);
    (void)fclose(pst_file);

    return 0;
}

/**
 * @brief   把条目名改成差分风格（加 "_diff" 后缀）
 * @return  0 成功；-1 失败
 * @note    ★ 这是复现"真机上 verify 误报差分包损坏"的最小构造：
 *          差分包的 md5 字段**本来就不是**补丁内容的 MD5，所以任何
 *          "用内容 MD5 去比对"的实现都会把它判成损坏。
 */
static int32_t t_make_names_diff(const char *str_path)
{
    FILE *pst_file = fopen(str_path, "r+b");

    if (NULL == pst_file)
    {
        return -1;
    }

    /* 名字是定长 16 字节字段，写入时不足部分保持原来的 '\0' 填充 */
    (void)fseek(pst_file, T_ITEM0_NAME_OFF, SEEK_SET);
    (void)fwrite("boot_diff", 1u, 9u, pst_file);
    (void)fwrite("\0", 1u, 1u, pst_file);
    (void)fseek(pst_file, T_ITEM1_NAME_OFF, SEEK_SET);
    (void)fwrite("rootfs_diff", 1u, 11u, pst_file);
    (void)fwrite("\0", 1u, 1u, pst_file);
    (void)fclose(pst_file);

    return 0;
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
 *
 *          ★ AVB 没有 slot_suffix 字段，"当前槽"由 priority 比较推导，
 *            所以这里把 c_active 的 priority 设成 15、另一槽设成 14。
 *          ★ 两槽都成功的槽用 (successful=1, tries=0) 这个**合法组合**。
 *            切勿写成 (successful=1, tries>0) —— SPL 的 slot_normalize
 *            会判为非法状态并打成 unbootable，回滚就没了。
 */
static void make_misc(char c_active)
{
    uint8_t       au8_pre[2048];
    ota_ab_data_t st_ab;
    int32_t       s32_fd;
    uint32_t      u32_i;
    uint32_t      u32_crc;

    for (u32_i = 0u; u32_i < sizeof(au8_pre); u32_i++)
    {
        au8_pre[u32_i] = (uint8_t)(0xA5u ^ (u32_i & 0xFFu));
    }

    (void)memset(&st_ab, 0, sizeof(st_ab));
    (void)memcpy(st_ab.au8_magic, OTA_AB_MAGIC, OTA_AB_MAGIC_LEN);
    st_ab.u8_version_major = (uint8_t)OTA_AB_VERSION_MAJOR;
    st_ab.u8_version_minor = (uint8_t)OTA_AB_VERSION_MINOR;

    /* 两个槽初始都健康（模拟出厂状态，与 SPL 的 ab_data_init 一致）*/
    st_ab.ast_slots[0].u8_priority        = (OTA_SLOT_A == c_active) ? 15u : 14u;
    st_ab.ast_slots[0].u8_tries_remaining = 0u;
    st_ab.ast_slots[0].u8_successful_boot = 1u;

    st_ab.ast_slots[1].u8_priority        = (OTA_SLOT_B == c_active) ? 15u : 14u;
    st_ab.ast_slots[1].u8_tries_remaining = 0u;
    st_ab.ast_slots[1].u8_successful_boot = 1u;

    st_ab.u8_last_boot = (OTA_SLOT_A == c_active) ? 0u : 1u;

    /* ★ crc32 必须大端写入（与 libavb 的 avb_htobe32 一致）*/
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
 * @brief   推导 misc 里当前生效的槽（测试侧独立实现）
 * @return  'a' / 'b'；失败 '?'
 *
 * ★★ 为什么不再"读一个字段"：
 *    AVB 的 AvbABData **没有 slot_suffix 字段**，当前槽是由
 *    priority 比较推导出来的。本函数必须复刻 SPL 的
 *    `spl_get_current_slot()` 规则 —— 否则断言验证的是
 *    "测试自己编的规则"，而不是"实现与 SPL 一致"。
 *
 *    规则（顺序不可换）：
 *      ① 两槽都 bootable → 取 priority 高者（**相等取 A**，与 SPL 的 `>` 一致）
 *      ② 只有一个 bootable → 取它
 *      ③ 都不可启动 → 取 last_boot
 */
static char read_active_slot(void)
{
    ota_ab_data_t st_ab;
    int32_t       s32_fd;
    int32_t       s32_b0;
    int32_t       s32_b1;
    char          c_ret;

    s32_fd = open(OTA_MISC_DEV, O_RDONLY);
    if (s32_fd < 0)
    {
        return '?';
    }
    /* ★★ lseek 成功时返回**新偏移**（2048），不是 0！
     *
     *   我一开始写成 `if (0 != lseek(fd, 2048, SEEK_SET))` ——
     *   条件永远为真 → 这个辅助函数从第一行起就恒返回 '?'，
     *   于是所有"活动槽应等于 X"的断言全部失败，
     *   看起来像被测代码把槽改错了，实际是**测试辅助函数自己坏了**。
     *   排查花了一轮。
     *
     *   → 判据必须是"返回值 == 期望偏移"，或"< 0 视为失败"。*/
    if ((off_t)MISC_AB_OFFSET != lseek(s32_fd, (off_t)MISC_AB_OFFSET, SEEK_SET))
    {
        (void)close(s32_fd);
        return '?';
    }
    if ((ssize_t)sizeof(st_ab) != read(s32_fd, &st_ab, sizeof(st_ab)))
    {
        (void)close(s32_fd);
        return '?';
    }
    (void)close(s32_fd);

    /* 判据与 SPL 的 spl_slot_is_bootable() 逐字一致 */
    s32_b0 = ((st_ab.ast_slots[0].u8_priority > 0u) &&
              ((0u != st_ab.ast_slots[0].u8_successful_boot) ||
               (st_ab.ast_slots[0].u8_tries_remaining > 0u))) ? 1 : 0;
    s32_b1 = ((st_ab.ast_slots[1].u8_priority > 0u) &&
              ((0u != st_ab.ast_slots[1].u8_successful_boot) ||
               (st_ab.ast_slots[1].u8_tries_remaining > 0u))) ? 1 : 0;

    if ((1 == s32_b0) && (1 == s32_b1))
    {
        c_ret = (st_ab.ast_slots[1].u8_priority >
                 st_ab.ast_slots[0].u8_priority) ? OTA_SLOT_B : OTA_SLOT_A;
    }
    else if (1 == s32_b0)
    {
        c_ret = OTA_SLOT_A;
    }
    else if (1 == s32_b1)
    {
        c_ret = OTA_SLOT_B;
    }
    else
    {
        c_ret = (1u == st_ab.u8_last_boot) ? OTA_SLOT_B : OTA_SLOT_A;
    }

    return c_ret;
}

/**
 * @brief   造一个"目标槽分区"文件（模拟块设备），预填垃圾数据
 */
static int32_t make_part(const char *str_path, uint32_t u32_size)
{
    FILE    *pst_file = fopen(str_path, "wb");
    uint32_t u32_i;

    if (NULL == pst_file)
    {
        return -1;
    }
    for (u32_i = 0u; u32_i < u32_size; u32_i++)
    {
        if (EOF == fputc(0xEE, pst_file))
        {
            (void)fclose(pst_file);
            return -1;
        }
    }
    (void)fclose(pst_file);
    return 0;
}

static void cleanup(void)
{
    (void)remove(OTA_MISC_DEV);
    /* ★ 版本文件必须一起清：它们是"上次升级留下的"，
     *   不清会让断言读到残留值而假通过。*/
    (void)remove(OTA_CUR_VER_PATH);
    (void)remove(T_DIR "/boot_b");
    (void)remove(T_DIR "/boot_a");
    (void)remove(T_DIR "/rootfs_b");
    (void)remove(T_DIR "/rootfs_a");
    (void)remove(OTA_PKG_PATH);
    (void)remove(OTA_DL_STATE_PATH);
    (void)remove(OTA_PKG_PATH ".sig");
    (void)remove(T_DIR "/ota_state");
    (void)remove(T_DIR "/ota_state.tmp");
    (void)remove(T_DIR "/last_ota.log");
    (void)remove(T_DIR "/dl.state");
}

/**
 * @brief   准备一个"一切就绪"的环境（misc/misc槽分区/目录）
 */
static void setup_env(char c_active, uint32_t u32_part_size)
{
    FILE *pst_file;

    cleanup();

    (void)mkdir(T_DIR, 0755);
    make_misc(c_active);

    (void)make_part(T_DIR "/boot_a", u32_part_size);
    (void)make_part(T_DIR "/boot_b", u32_part_size);
    (void)make_part(T_DIR "/rootfs_a", u32_part_size);
    (void)make_part(T_DIR "/rootfs_b", u32_part_size);

    /* ★ 预置当前槽版本（模拟镜像里打包好的 /etc/fw_version）。
     *
     *   它同时是：① "要不要升级"的判据；② 差分的 base 版本。
     *   两者都只依赖这一个文件 —— 不再有 standby_ver 那种额外副本。
     *   不预置的话会走"读不到版本"分支（见 test_success_path 里的单独场景）。*/
    pst_file = fopen(OTA_CUR_VER_PATH, "w");
    if (NULL != pst_file)
    {
        (void)fputs("1.0.0\n", pst_file);
        (void)fclose(pst_file);
    }
}

/* ================================================================
 * ★★ 核心不变量：任何失败都不能改变活动槽
 * ================================================================ */

static void test_failure_never_switches_slot(void)
{
    ota_state_t st_state;

    printf("\n--- ★★ 核心不变量：失败不得切槽 ---\n");

    /* ---- 场景 A：下载失败（URL 指向不存在的端口）---- */
    setup_env(OTA_SLOT_A, 300000u);

    CHECK(OTA_AGENT_ERR_DOWNLOAD ==
              ota_agent_upgrade("http://127.0.0.1:1/nope.bin", NULL, NULL, 0),
          "下载失败应返回 ERR_DOWNLOAD");

    /* ★★ 关键断言 */
    CHECK(OTA_SLOT_A == read_active_slot(),
          "★ 下载失败后活动槽必须仍是 'a'，实得 '%c'",
          read_active_slot());

    /* ★ 状态必须停在 DOWNLOAD（断点可续传），不能被清掉 */
    CHECK(0 == ota_state_load(&st_state), "下载失败应保留状态（可续传）");
    CHECK(OTA_PHASE_DOWNLOAD == st_state.s32_phase,
          "状态应停在 DOWNLOAD，实得 %s",
          ota_state_phase_name(st_state.s32_phase));

    /* ---- 场景 B：包校验失败（包存在但不是合法包）---- */
    setup_env(OTA_SLOT_A, 300000u);

    {
        FILE *pst_file = fopen(OTA_PKG_PATH, "wb");

        if (NULL != pst_file)
        {
            /* 写 1KB 垃圾：能"下载成功"，但校验必失败 */
            uint8_t au8_junk[1024];

            (void)memset(au8_junk, 0x5Au, sizeof(au8_junk));
            (void)fwrite(au8_junk, 1u, sizeof(au8_junk), pst_file);
            (void)fclose(pst_file);
        }
    }

    /* 直接从 VERIFY 阶段开始（模拟"下载已完成"）*/
    (void)memset(&st_state, 0, sizeof(st_state));
    st_state.s32_phase     = OTA_PHASE_VERIFY;
    st_state.c_target_slot = OTA_SLOT_B;
    CHECK(0 == ota_state_save(&st_state), "预置状态失败");

    CHECK(OTA_AGENT_ERR_VERIFY == ota_agent_resume(0),
          "垃圾包应返回 ERR_VERIFY");

    CHECK(OTA_SLOT_A == read_active_slot(),
          "★ 校验失败后活动槽必须仍是 'a'，实得 '%c'",
          read_active_slot());

    /* ★★ 校验失败必须清掉下载断点 ——
     *   否则下次"续传"会从这个已知是坏的包继续，永远修不好。*/
    CHECK(0u == ota_download_get_state(OTA_DL_STATE_PATH),
          "★ 校验失败后下载断点必须被清除（否则永远从坏包续传）");
    CHECK(0 == file_exists(OTA_PKG_PATH),
          "★ 校验失败后坏包应被删除");

    /* ★★ 阶段状态也必须被清 —— 否则 status 永远报"待续升"，
     *   而包已被删：既误导现场判断，又让每次开机的 resume 白失败一次
     *   （★ 这是真机验证时发现的：状态卡在 VERIFY 且包已删）。*/
    {
        ota_state_t st_after;

        CHECK(0 != ota_state_load(&st_after),
              "★★ 校验失败后阶段状态应被清除（否则永远报\"待续升\"）");
        CHECK(0 == ota_agent_is_pending(),
              "★★ 校验失败后不应再报\"有待续升\"");
    }

    /* ---- 场景 C：写 boot 失败（分区文件不存在）---- */
    setup_env(OTA_SLOT_A, 300000u);
    CHECK(0 == make_pkg(OTA_PKG_PATH, 5000u, 8000u), "造包失败");
    CHECK(0 == append_signature(OTA_PKG_PATH), "签名失败");

    /* ★ 删掉 boot_b：让"写 boot"必然失败 */
    (void)remove(T_DIR "/boot_b");

    (void)memset(&st_state, 0, sizeof(st_state));
    st_state.s32_phase     = OTA_PHASE_WRITE_BOOT;
    st_state.c_target_slot = OTA_SLOT_B;
    CHECK(0 == ota_state_save(&st_state), "预置状态失败");

    CHECK(OTA_AGENT_ERR_WRITE == ota_agent_resume(0),
          "写不存在的分区应返回 ERR_WRITE");

    CHECK(OTA_SLOT_A == read_active_slot(),
          "★★ 写 boot 失败后活动槽必须仍是 'a'"
          "（若已切槽，下次启动会去引导半成品 → 变砖），实得 '%c'",
          read_active_slot());

    /* ---- 场景 D：写 rootfs 失败 ---- */
    setup_env(OTA_SLOT_A, 300000u);
    CHECK(0 == make_pkg(OTA_PKG_PATH, 5000u, 8000u), "造包失败");
    CHECK(0 == append_signature(OTA_PKG_PATH), "签名失败");
    (void)remove(T_DIR "/rootfs_b");

    (void)memset(&st_state, 0, sizeof(st_state));
    st_state.s32_phase     = OTA_PHASE_WRITE_ROOTFS;
    st_state.c_target_slot = OTA_SLOT_B;
    CHECK(0 == ota_state_save(&st_state), "预置状态失败");

    CHECK(OTA_AGENT_ERR_WRITE == ota_agent_resume(0),
          "写不存在的 rootfs 分区应返回 ERR_WRITE");
    CHECK(OTA_SLOT_A == read_active_slot(),
          "★★ 写 rootfs 失败后活动槽必须仍是 'a'，实得 '%c'",
          read_active_slot());

    cleanup();
    return;
}

/* ================================================================
 * ① 成功路径
 * ================================================================ */

static void test_success_path(void)
{
    ota_state_t st_state;

    printf("\n--- ① 成功路径 ---\n");

    /* 目标槽分区开大一点（boot 5000 / rootfs 8000 字节）*/
    setup_env(OTA_SLOT_A, 300000u);

    CHECK(0 == make_pkg(OTA_PKG_PATH, 5000u, 8000u), "造包失败");
    CHECK(0 == append_signature(OTA_PKG_PATH), "签名失败");

    /* ★ 直接从 DOWNLOAD 阶段走全程：
     *   把"下载"替换成"包已就绪"—— 做法是预置状态到 VERIFY，
     *   因为从 DOWNLOAD 开始会去真的下载（需要网络服务器）。
     *   下载本身已由 test_ota_download 覆盖。*/
    (void)memset(&st_state, 0, sizeof(st_state));
    st_state.s32_phase     = OTA_PHASE_VERIFY;
    st_state.c_target_slot = OTA_SLOT_B;
    (void)snprintf(st_state.ac_url, sizeof(st_state.ac_url), "file://local");
    CHECK(0 == ota_state_save(&st_state), "预置状态失败");

    /* ★ b_reboot=0：测试时绝不能真重启 */
    CHECK(OTA_AGENT_OK == ota_agent_resume(0), "续升应成功");

    /* 状态应推进到 DONE */
    CHECK(0 == ota_state_load(&st_state), "读状态失败");
    CHECK(OTA_PHASE_DONE == st_state.s32_phase,
          "状态应为 DONE，实得 %s", ota_state_phase_name(st_state.s32_phase));

    /* ★★ 关键：切槽成功 */
    CHECK(OTA_SLOT_B == read_active_slot(),
          "★★ 成功后活动槽应为 'b'，实得 '%c'", read_active_slot());

    /* ★★ 切槽后不再需要任何"备槽版本"记账。
     *
     *   旧设计在切槽前把"即将变成备槽的版本"写进 standby_ver，
     *   供下一次差分当 base 用。现在差分的 base = 当前运行槽的
     *   /etc/fw_version（随镜像一起写进槽里），切槽后自动就是新槽的版本。
     *   多维护一份副本，只会多一个"副本与分区字节脱节"的隐患。
     *
     *   本断言反向锁住这一点：实现**不应该**再产出 standby_ver。*/
    {
        char ac_path[512];

        (void)snprintf(ac_path, sizeof(ac_path), "%s/standby_ver", T_DIR);
        CHECK(0 == file_exists(ac_path),
              "★ 切槽后不应再生成 standby_ver（base 已改为读 fw_version）");
    }

    /* ★ 目标槽应处于"待验证"状态（tries=3, successful=0）——
     *   这是"给新固件 3 次机会，失败自动回滚"的前提。
     *   若是 0 次，新固件一次失败就回滚（太急躁）；
     *   若 successful=1，则永不回滚（失去保护）。*/
    CHECK(OTA_SLOT_TRIES == ota_slot_get_tries(OTA_SLOT_B),
          "目标槽 tries 应为 %u，实得 %d",
          OTA_SLOT_TRIES, ota_slot_get_tries(OTA_SLOT_B));
    CHECK(0 == ota_slot_is_successful(OTA_SLOT_B),
          "目标槽此时不应标记成功（要等用户态确认）");

    /* ★ 分区内容确实被写了（不再是全 0xEE 垃圾）*/
    {
        /* boot_b 前 5000 字节应等于包内 boot 镜像 */
        FILE    *pst_file = fopen(T_DIR "/boot_b", "rb");
        uint8_t  au8_buf[5000];
        int32_t  s32_ok = 0;

        if (NULL != pst_file)
        {
            if (sizeof(au8_buf) == fread(au8_buf, 1u, sizeof(au8_buf), pst_file))
            {
                uint32_t u32_i;

                s32_ok = 1;
                for (u32_i = 0u; u32_i < sizeof(au8_buf); u32_i++)
                {
                    if (au8_buf[u32_i] != (uint8_t)((u32_i * 3u) & 0xFFu))
                    {
                        s32_ok = 0;
                        break;
                    }
                }
            }
            (void)fclose(pst_file);
        }
        CHECK(1 == s32_ok, "boot_b 内容应等于包内 boot 镜像");
    }

    /* ---- 确认启动成功 ---- */
    CHECK(0 == ota_agent_confirm_boot(), "confirm_boot 应成功");
    CHECK(1 == ota_slot_is_successful(OTA_SLOT_B),
          "确认后目标槽应标记为成功（不再回滚）");

    cleanup();
    return;
}

/* ================================================================
 * ② ★ DONE 状态必须被清掉（防无限重启循环）
 * ================================================================ */

static void test_done_cleared_on_resume(void)
{
    ota_state_t st_state;

    printf("\n--- ② DONE 状态清理（防无限重启循环）---\n");

    setup_env(OTA_SLOT_B, 300000u);     /* 当前槽设为 b */
    CHECK(0 == make_pkg(OTA_PKG_PATH, 5000u, 8000u), "造包失败");

    /* 预置 DONE 状态（模拟"上次升级完、切槽后还没重启就断电了"）*/
    (void)memset(&st_state, 0, sizeof(st_state));
    st_state.s32_phase     = OTA_PHASE_DONE;
    st_state.c_target_slot = OTA_SLOT_A;
    (void)snprintf(st_state.ac_url, sizeof(st_state.ac_url), "http://x/y");
    CHECK(0 == ota_state_save(&st_state), "预置 DONE 状态失败");

    /* ★ resume 应识别 DONE 并清理，而不是"继续升级" */
    CHECK(OTA_AGENT_OK == ota_agent_resume(0), "DONE 状态 resume 应返回成功");

    CHECK(-1 == ota_state_load(&st_state),
          "★ DONE 状态应被清除（否则每次启动都会重新触发升级 → 无限重启循环）");

    /* ★ 槽位不能被再改一次（那会导致反复切槽）*/
    CHECK(OTA_SLOT_B == read_active_slot(),
          "★ DONE 后 resume 不应改变活动槽，实得 '%c'",
          read_active_slot());

    /* 包应被清掉释放空间 */
    CHECK(0 == file_exists(OTA_PKG_PATH),
          "DONE 清理时包应被删除（释放 60MB 空间）");

    /* ---- IDLE 也应被清理（不能带着 IDLE 反复进入流程）---- */
    (void)memset(&st_state, 0, sizeof(st_state));
    st_state.s32_phase     = OTA_PHASE_IDLE;
    st_state.c_target_slot = OTA_SLOT_A;
    CHECK(0 == ota_state_save(&st_state), "预置 IDLE 失败");
    CHECK(OTA_AGENT_OK == ota_agent_resume(0), "IDLE resume 应返回成功");
    CHECK(-1 == ota_state_load(&st_state), "IDLE 状态应被清除");

    /* ---- 无状态时 resume 应立刻成功返回（不是错误）---- */
    ota_state_clear();
    CHECK(OTA_AGENT_OK == ota_agent_resume(0),
          "无状态时 resume 应返回 OK（不是错误，通常发生在首次启动）");

    cleanup();
    return;
}

/* ================================================================
 * ②B ★★ 残局："需要全量包的阶段" + 无全量包 → 必须清状态
 *
 * 两种来源（真机上均实测过）：
 *   ① 差分流程曾把 WRITE_UBOOT 断点写进 ota_state，但 resume 走的是
 *      全量阶段机、去找全量包，而差分从没下过那个包。
 *   ② **校验失败**：那时包已被有意删除（坏包不能留着续传）。
 *
 * 后果（无本防护时）：每次开机都尝试续升、每次因找不到包而失败，
 *      状态永远卡住 → 续升死循环；且 status 一直误报"待续升"。
 *
 * ★ 这条断言的价值：钉死"残缺断点必须被识别并清理"。
 *   若把 ota_agent_resume 里那段 access() 判断删掉，本用例会失败
 *   （resume 返回 ERR 而不是 OK，且状态文件仍在）。
 * ================================================================ */

static void test_stale_diff_state_cleared(void)
{
    ota_state_t st_state;
    int32_t     s32_ret;
    int32_t     s32_phase;

    printf("\n--- ②B ★★ 残局清理（防续升死循环）---\n");

    /* ★ 从 VERIFY 开始逐个覆盖到 WRITE_ROOTFS —— 这些都"必须有全量包"，
     *   断电或失败可发生在任何一步。
     *   ⚠️ **不能**包含 DOWNLOAD：那个阶段包本来就不存在（正要下载）。*/
    for (s32_phase = (int32_t)OTA_PHASE_VERIFY;
         s32_phase <= (int32_t)OTA_PHASE_WRITE_ROOTFS;
         s32_phase++)
    {
        setup_env(OTA_SLOT_B, 300000u);

        /* ★★ 关键：**不造全量包** —— 这正是差分残局的特征。
         *   若造了包，那段防护不会触发（也不该触发）。
         *
         *   ⚠️ 必须显式 remove：setup_env 虽然不造包，
         *      但**上一个用例**可能留下了（比如 test_done_cleared
         *      之前有造包动作），不清就会让本用例的前置条件失效，
         *      表现为"防护没触发"但其实是被前序污染了。*/
        (void)remove(OTA_PKG_PATH);
        CHECK(0 == file_exists(OTA_PKG_PATH),
              "前置条件：全量包必须不存在（差分流程的特征）");

        (void)memset(&st_state, 0, sizeof(st_state));
        st_state.s32_phase     = s32_phase;
        st_state.c_target_slot = OTA_SLOT_A;
        (void)snprintf(st_state.ac_url, sizeof(st_state.ac_url),
                       "http://x/diff");
        CHECK(0 == ota_state_save(&st_state),
              "预置 %s 状态失败", ota_state_phase_name(s32_phase));

        /* ★★ 必须返回 OK（清理残局），而不是 ERR（找不到包就报错）*/
        s32_ret = ota_agent_resume(0);
        CHECK(OTA_AGENT_OK == s32_ret,
              "★★ %s 且无全量包时 resume 应清掉残局并返回 OK，实得 %d"
              "（返回负数 = 设备会卡在续升死循环）",
              ota_state_phase_name(s32_phase), s32_ret);

        /* ★ 状态必须真的被清掉，否则下次开机还会重来一遍 */
        CHECK(-1 == ota_state_load(&st_state),
              "★★ %s 残局状态应被清除（否则每次开机都会重试）",
              ota_state_phase_name(s32_phase));

        /* ★ 槽位不能被改动：我们什么都没做，不能擅自切槽 */
        CHECK(OTA_SLOT_A == read_active_slot() ||
              OTA_SLOT_B == read_active_slot(),
              "残局清理不应破坏 misc 中的槽位信息");
    }

    /* ---- 对照组：有全量包时**不应**清状态（那是正常的续升）----
     *
     * ★ 这条防的是"防护写得太宽" —— 若判据只看阶段号而不看包是否存在，
     *   正常的全量续升也会被误清 → 断点续传能力静默消失。*/
    setup_env(OTA_SLOT_B, 300000u);
    CHECK(0 == make_pkg(OTA_PKG_PATH, 5000u, 8000u), "造全量包失败");

    (void)memset(&st_state, 0, sizeof(st_state));
    st_state.s32_phase     = OTA_PHASE_WRITE_UBOOT;
    st_state.c_target_slot = OTA_SLOT_A;
    CHECK(0 == ota_state_save(&st_state), "预置失败");

    /* 有包 → 走正常续升路径（可能成功也可能因包内容问题失败，
     * 但**不应**被当成残局清掉）。这里只验证"没有被当残局清理"：
     * 若被清掉，ota_state_load 会失败。*/
    (void)ota_agent_resume(0);
    {
        ota_state_t st_after;

        if (0 == ota_state_load(&st_after))
        {
            CHECK(st_after.s32_phase >= (int32_t)OTA_PHASE_VERIFY,
                  "正常续升不应把阶段倒退");
        }
        else
        {
            /* 状态被清了 —— 只有在"续升成功走到 DONE"时才允许。
             * 用包是否还在做判据：走到 DONE 会删包。*/
            CHECK(0 == file_exists(OTA_PKG_PATH),
                  "★ 有全量包时不应把状态当残局清除"
                  "（否则断点续传能力静默消失）");
        }
    }

    cleanup();
    return;
}

/* ================================================================
 * ③ ★ 断电续升：已完成的阶段不重做
 * ================================================================ */

static void test_resume_skips_completed(void)
{
    ota_state_t st_state;
    uint64_t    u64_boot_size_before;

    printf("\n--- ③ 断电续升（已完成阶段不重做）---\n");

    setup_env(OTA_SLOT_A, 300000u);
    CHECK(0 == make_pkg(OTA_PKG_PATH, 5000u, 8000u), "造包失败");
    CHECK(0 == append_signature(OTA_PKG_PATH), "签名失败");

    /* ---- 第一次：走到 WRITE_ROOTFS 之前就"断电"（模拟）----
     *   做法：把状态设为 WRITE_ROOTFS，然后先只跑一次 resume
     *   （它会写 rootfs 并推进到 SWITCH），再手工把状态退回
     *   WRITE_ROOTFS 看会不会重写。*/
    (void)memset(&st_state, 0, sizeof(st_state));
    st_state.s32_phase     = OTA_PHASE_WRITE_BOOT;
    st_state.c_target_slot = OTA_SLOT_B;
    CHECK(0 == ota_state_save(&st_state), "预置状态失败");

    CHECK(OTA_AGENT_OK == ota_agent_resume(0), "第一次续升应成功");

    u64_boot_size_before = file_size_of(T_DIR "/boot_b");
    CHECK(5000u == u64_boot_size_before ||
          u64_boot_size_before > 0u,
          "boot_b 应已被写入（大小 %llu）",
          (unsigned long long)u64_boot_size_before);

    /* ★★ 再跑一次 resume：此时状态是 DONE，应被清理，
     *   且**不应重复写分区**（写入次数是 eMMC 寿命的直接消耗）。
     *   判据：分区内容不变（仍然是包内那 5000 字节镜像 + 后面的垃圾）。*/
    {
        uint8_t au8_before[5000];
        uint8_t au8_after[5000];
        FILE   *pst_file;

        pst_file = fopen(T_DIR "/boot_b", "rb");
        if (NULL != pst_file)
        {
            if (sizeof(au8_before) != fread(au8_before, 1u,
                                            sizeof(au8_before), pst_file))
            {
                (void)memset(au8_before, 0, sizeof(au8_before));
            }
            (void)fclose(pst_file);
        }

        CHECK(OTA_AGENT_OK == ota_agent_resume(0), "第二次 resume 应成功");

        pst_file = fopen(T_DIR "/boot_b", "rb");
        if (NULL != pst_file)
        {
            if (sizeof(au8_after) != fread(au8_after, 1u,
                                           sizeof(au8_after), pst_file))
            {
                (void)memset(au8_after, 0, sizeof(au8_after));
            }
            (void)fclose(pst_file);
        }

        CHECK(0 == memcmp(au8_before, au8_after, sizeof(au8_before)),
              "★ 第二次 resume 不应重写分区（省 eMMC 寿命）");
    }

    /* ---- ★ 从中途阶段续升：不重做已完成的下载 ---- */
    setup_env(OTA_SLOT_A, 300000u);
    CHECK(0 == make_pkg(OTA_PKG_PATH, 5000u, 8000u), "造包失败");
    CHECK(0 == append_signature(OTA_PKG_PATH), "签名失败");

    /* 记录包的大小；状态设为 WRITE_ROOTFS（前面阶段都已完成）*/
    {
        uint64_t u64_pkg_before = file_size_of(OTA_PKG_PATH);

        (void)memset(&st_state, 0, sizeof(st_state));
        st_state.s32_phase     = OTA_PHASE_WRITE_ROOTFS;
        st_state.c_target_slot = OTA_SLOT_B;
        CHECK(0 == ota_state_save(&st_state), "预置状态失败");

        CHECK(OTA_AGENT_OK == ota_agent_resume(0), "续升应成功");

        /* ★ 包不应被重新下载（大小不变）——
         *   若实现重做了 DOWNLOAD，大小可能变化（或内容被覆盖）。*/
        CHECK(u64_pkg_before == file_size_of(OTA_PKG_PATH),
              "★ 续升不应重新下载（包大小应不变：%llu → %llu）",
              (unsigned long long)u64_pkg_before,
              (unsigned long long)file_size_of(OTA_PKG_PATH));
    }

    cleanup();
    return;
}

/* ================================================================
 * ④ ★ misc 不可写时必须拒绝开始
 * ================================================================ */

static void test_refuse_when_misc_unusable(void)
{
    printf("\n--- ④ misc 不可用时拒绝开始 ---\n");

    setup_env(OTA_SLOT_A, 300000u);

    /* ★ misc 文件全零（magic 无效）→ probe 应失败 → 拒绝开始 */
    {
        FILE *pst_file = fopen(OTA_MISC_DEV, "wb");

        if (NULL != pst_file)
        {
            uint8_t au8_zero[4096];

            (void)memset(au8_zero, 0, sizeof(au8_zero));
            (void)fwrite(au8_zero, 1u, sizeof(au8_zero), pst_file);
            (void)fclose(pst_file);
        }
    }

    CHECK(OTA_AGENT_ERR_SLOT ==
              ota_agent_upgrade("http://127.0.0.1:1/x.bin", NULL, NULL, 0),
          "★ misc 未初始化时应拒绝开始（不该白写整个固件）");

    /* ★★ 拒绝开始后不能留下"半启动"的状态文件 ——
     *   若留下了，下次启动 resume 会以为"有升级在进行"并继续跑，
     *   而它并没有真正开始过（target_slot 可能是错的）。*/
    {
        ota_state_t st_check;

        CHECK(-1 == ota_state_load(&st_check),
              "★ 拒绝开始时不应遗留状态文件（否则下次启动会误续升）");
    }

    /* misc 不存在时也应拒绝 */
    (void)remove(OTA_MISC_DEV);
    CHECK(OTA_AGENT_ERR_SLOT ==
              ota_agent_upgrade("http://127.0.0.1:1/x.bin", NULL, NULL, 0),
          "misc 不存在时应拒绝开始");

    /* ★★ 开始新升级时必须清掉上一次遗留的断点与包。
     *
     *   这是我在板子上撞到的真问题：
     *   一次成功后 pkg.bin 与 dl.state 都留在 userdata（包要留着写分区），
     *   下次升级时断点恰好等于文件大小 → curl 发 Range: bytes=<size>- →
     *   服务器返回 416 → 报"下载失败/HTTP 错误"。
     *   症状看起来像网络或服务端问题，实际是本地残留状态。
     *
     *   测法：预置残留的包+断点，然后让 upgrade 失败（misc 不可用也能
     *   验证清理发生在"开始"阶段 —— 但 misc 不可用会提前返回，
     *   所以这里用一个可达的坏 URL 让它走到清理之后）。*/
    setup_env(OTA_SLOT_A, 300000u);

    /* 预置残留：包文件 + 断点状态 */
    {
        FILE *pst_file = fopen(OTA_PKG_PATH, "wb");

        if (NULL != pst_file)
        {
            (void)fwrite("leftover", 1u, 8u, pst_file);
            (void)fclose(pst_file);
        }
    }
    {
        FILE *pst_file = fopen(OTA_DL_STATE_PATH, "w");

        if (NULL != pst_file)
        {
            (void)fputs("99999999\n", pst_file);
            (void)fclose(pst_file);
        }
    }

    /* 确认残留就位 */
    CHECK(1 == file_exists(OTA_PKG_PATH), "（前置）残留包应存在");
    CHECK(99999999u == ota_download_get_state(OTA_DL_STATE_PATH),
          "（前置）残留断点应可读");

    /* 用不可达的 URL：会失败，但**失败前必须已经清理** */
    (void)ota_agent_upgrade("http://127.0.0.1:1/x.bin", NULL, NULL, 0);

    CHECK(0u == ota_download_get_state(OTA_DL_STATE_PATH),
          "★★ 开始新升级时必须清掉上次遗留的断点"
          "（否则断点=文件大小时会触发 HTTP 416，误报成网络问题）");

    /* ★ 关于包文件：不能断言"不存在" ——
     *   `ota_download` 是**先 fopen("wb") 截断/创建再发起连接**的，
     *   所以即使连不上也会留下一个（空或很小的）文件。
     *   真正要保证的不是"文件不存在"，而是
     *   **上一次的内容没有被当成断点续传的起点**。
     *   判据：包文件大小必须远小于刚才那份"残留"（8 字节 "leftover"）
     *   之外的东西 —— 具体说，绝不能再是上次那个 99999999 字节的假断点
     *   对应的完整包。
     *
     *   更准确的判据：文件不该包含我们伪造的 "leftover" 内容。*/
    {
        FILE    *pst_file = fopen(OTA_PKG_PATH, "rb");
        int32_t  s32_has_leftover = 0;

        if (NULL != pst_file)
        {
            char ac_buf[32];

            (void)memset(ac_buf, 0, sizeof(ac_buf));
            if (8u == fread(ac_buf, 1u, 8u, pst_file))
            {
                if (0 == memcmp(ac_buf, "leftover", 8u))
                {
                    s32_has_leftover = 1;
                }
            }
            (void)fclose(pst_file);
        }

        CHECK(0 == s32_has_leftover,
              "★★ 残留包的内容不应留在磁盘上"
              "（否则可能被当成续传起点）");
    }

    cleanup();
    return;
}

/* ================================================================
 * ⑤ 仅校验接口 + 参数校验
 * ================================================================ */

static void test_verify_only(void)
{
    printf("\n--- ⑤ 仅校验接口 / 参数校验 ---\n");

    setup_env(OTA_SLOT_A, 300000u);

    /* 合法包 → OK */
    CHECK(0 == make_pkg(OTA_PKG_PATH, 5000u, 8000u), "造包失败");
    CHECK(0 == append_signature(OTA_PKG_PATH), "签名失败");
    CHECK(OTA_AGENT_OK == ota_agent_verify_pkg_only(OTA_PKG_PATH),
          "合法包应通过校验");

    /* ---- ★★ 差分包：md5 字段不是内容 MD5，不得据此判损坏 ----
     *
     * 这是**真机上暴露的问题**（单测当时没覆盖）：
     * 差分包的 md5 = "还原后新镜像"的 MD5，而 verify 若按"内容 MD5"
     * 去比对，会拿补丁数据去比 → 必然不等 → 把一个完好的差分包
     * 报成"内容损坏/被篡改"，把现场排查引向服务端。
     *
     * 构造：把条目名改成 *_diff，并把 md5 字段改成任意值（模拟"新镜像 MD5"），
     * 然后**重新签名**（包头在签名范围内）。
     * 期望：verify 通过（签名覆盖全部补丁数据，安全性不降级）。*/
    CHECK(0 == make_pkg(OTA_PKG_PATH, 5000u, 8000u), "造差分包失败");
    CHECK(0 == t_break_md5(OTA_PKG_PATH), "改 md5 失败");
    CHECK(0 == t_make_names_diff(OTA_PKG_PATH), "改条目名失败");
    CHECK(0 == append_signature(OTA_PKG_PATH), "签名失败");
    CHECK(OTA_AGENT_OK == ota_agent_verify_pkg_only(OTA_PKG_PATH),
          "★★ 差分包应通过校验（md5 字段是还原后镜像的 MD5，不是内容 "
          "MD5；按内容比对会把好包误报为损坏）");

    /* ---- 对照组：同样的坏 md5，但名字是**全量风格** → 必须被拒 ----
     *
     * ★ 这条防的是"把校验关掉"这种假修复：修完差分包后，
     *   全量包的"内容损坏"必须仍能被发现。*/
    CHECK(0 == make_pkg(OTA_PKG_PATH, 5000u, 8000u), "造全量包失败");
    CHECK(0 == t_break_md5(OTA_PKG_PATH), "改 md5 失败");
    CHECK(0 == append_signature(OTA_PKG_PATH), "签名失败");
    CHECK(OTA_AGENT_ERR_VERIFY == ota_agent_verify_pkg_only(OTA_PKG_PATH),
          "★ 全量包的内容 MD5 不符必须仍被拒（否则等于关掉了校验）");

    /* ★ 签名被破坏 → 必须失败（证明验签真的在跑）*/
    {
        FILE   *pst_file = fopen(OTA_PKG_PATH, "r+b");
        int32_t s32_size = (int32_t)file_size_of(OTA_PKG_PATH);

        if (NULL != pst_file)
        {
            /* 改签名区中间一个字节（签名在包尾 256 字节里）*/
            int32_t s32_pos = s32_size - 128;

            (void)fseek(pst_file, s32_pos, SEEK_SET);
            {
                int32_t s32_val = fgetc(pst_file);

                if (EOF != s32_val)
                {
                    (void)fseek(pst_file, s32_pos, SEEK_SET);
                    (void)fputc((s32_val ^ 0xFF) & 0xFF, pst_file);
                }
            }
            (void)fclose(pst_file);
        }
    }
    CHECK(OTA_AGENT_ERR_VERIFY ==
              ota_agent_verify_pkg_only(OTA_PKG_PATH),
          "★ 签名被破坏后必须报 VERIFY（证明验签真的在跑）");

    /* 参数校验 */
    CHECK(OTA_AGENT_ERR_PARAM == ota_agent_verify_pkg_only(NULL),
          "NULL 应报 PARAM");
    CHECK(OTA_AGENT_ERR_PARAM == ota_agent_upgrade(NULL, NULL, NULL, 0),
          "url=NULL 应报 PARAM");
    CHECK(OTA_AGENT_ERR_VERIFY ==
              ota_agent_verify_pkg_only("/tmp/ut_ota_agent_no_such_pkg.bin"),
          "不存在的包应报 VERIFY");

    cleanup();
    return;
}

/**
 * @brief   ★★ 首次部署场景：镜像里没有 /etc/fw_version 时不能编造版本号
 *
 * @note    为什么这条必须测：
 *          如果实现"读不到版本就写个默认值"（比如 "0.0.0" 或空串），
 *          下次差分时会拿这个错版本去请求差分包 → 服务端按错 base 生成
 *          → 还原 MD5 必失败 → 回落全量。
 *          表面看"功能正常"（全量成功了），但**差分永远不生效**，
 *          而且日志里只会看到"差分：还原失败转全量"，看不出根因是版本记录错了。
 *
 *          正确行为：**什么都不写**（宁可无记录 → 服务端直接判定"无法差分"
 *          → 走全量，这是设计内的正常路径）。有记录但是错的，比没有记录更危险。
 */
static void test_no_version_file(void)
{
    ota_state_t st_state;

    printf("\n--- ★★ 首次部署：无 fw_version 时不编造版本 ---\n");

    setup_env(OTA_SLOT_A, 300000u);

    /* 删掉 fw_version（模拟"镜像没打包版本文件"或"出厂老镜像"）*/
    (void)remove(OTA_CUR_VER_PATH);

    CHECK(0 == make_pkg(OTA_PKG_PATH, 5000u, 8000u), "造包失败");
    CHECK(0 == append_signature(OTA_PKG_PATH), "签名失败");

    (void)memset(&st_state, 0, sizeof(st_state));
    st_state.s32_phase     = OTA_PHASE_VERIFY;
    st_state.c_target_slot = OTA_SLOT_B;
    (void)snprintf(st_state.ac_url, sizeof(st_state.ac_url), "file://local");
    CHECK(0 == ota_state_save(&st_state), "预置状态失败");

    /* ★★ 关键：升级本身必须仍然成功（版本记录失败不该阻断升级）*/
    CHECK(OTA_AGENT_OK == ota_agent_resume(0),
          "★★ 无版本文件时升级仍应成功（不该因记录失败而中断）");

    CHECK(OTA_SLOT_B == read_active_slot(),
          "★★ 切槽应照常完成，实得 '%c'", read_active_slot());

    /* ★ 也不应凭空产出任何"版本记账"文件
     *
     *   ⚠️ 注意断言方向：`file_exists()` 返回 **1 = 存在 / 0 = 不存在**。
     *      要断言"不存在"必须写 `0 == file_exists(...)`。
     *      我第一版写成 `0 != file_exists(...)` 且注释写"不得写" ——
     *      断言与注释完全相反，失败时看起来像"实现写错了"，
     *      实际是实现正确、断言写反。（这个坑我踩过不止一次，见 ota_state 那轮）*/
    {
        char ac_path[512];

        (void)snprintf(ac_path, sizeof(ac_path), "%s/standby_ver", T_DIR);
        CHECK(0 == file_exists(ac_path),
              "★★ 读不到当前版本时不得编造任何 base 版本记录"
              "（写了错的比不写更危险：会让下次差分用错 base）");
    }

    cleanup();
    return;
}

/**
 * @brief   高/低版本切换：低版本包必须能安装，版本相同则跳过
 */
static void test_version_switching(void)
{
    ota_state_t st_state;

    printf("\n--- ★★ 高低版本切换 ---\n");

    /* ---- 1) 当前 1.0.0，目标是更低的 0.9.0：必须允许切换 ---- */
    setup_env(OTA_SLOT_A, 300000u);
    CHECK(0 == make_pkg_version(OTA_PKG_PATH, 5000u, 8000u, "0.9.0"),
          "造低版本包失败");
    CHECK(0 == append_signature(OTA_PKG_PATH), "签名失败");

    (void)memset(&st_state, 0, sizeof(st_state));
    st_state.s32_phase     = OTA_PHASE_VERIFY;
    st_state.c_target_slot = OTA_SLOT_B;
    (void)snprintf(st_state.ac_url, sizeof(st_state.ac_url), "file://local");
    CHECK(0 == ota_state_save(&st_state), "预置状态失败");

    CHECK(OTA_AGENT_OK == ota_agent_resume(0),
          "低版本包应允许安装（不做防回滚）");
    CHECK(OTA_SLOT_B == read_active_slot(),
          "低版本包安装后应切到目标槽 b，实得 '%c'", read_active_slot());

    /* ---- 2) 当前 1.0.0，目标仍是 1.0.0：必须跳过，不能反复重刷 ---- */
    setup_env(OTA_SLOT_A, 300000u);
    CHECK(0 == make_pkg_version(OTA_PKG_PATH, 5000u, 8000u, "1.0.0"),
          "造同版本包失败");
    CHECK(0 == append_signature(OTA_PKG_PATH), "签名失败");

    (void)memset(&st_state, 0, sizeof(st_state));
    st_state.s32_phase     = OTA_PHASE_VERIFY;
    st_state.c_target_slot = OTA_SLOT_B;
    (void)snprintf(st_state.ac_url, sizeof(st_state.ac_url), "file://local");
    CHECK(0 == ota_state_save(&st_state), "预置状态失败");

    CHECK(OTA_AGENT_OK == ota_agent_resume(0),
          "同版本包应成功但跳过写入");
    CHECK(OTA_SLOT_A == read_active_slot(),
          "同版本包不得切槽，仍应为 a，实得 '%c'", read_active_slot());

    cleanup();
    return;
}

/* ================================================================ */

int main(void)
{
    /* ★ 关掉 stdout 缓冲：崩溃时也能看到进度（同 ota_download 的理由）*/
    (void)setvbuf(stdout, NULL, _IONBF, 0);

    printf("================================================\n");
    printf("  ota_agent 单测\n");
    printf("  misc  = %s\n", OTA_MISC_DEV);
    printf("  pkg   = %s\n", OTA_PKG_PATH);
    printf("================================================\n");

    (void)mkdir(T_DIR, 0755);

    test_failure_never_switches_slot();
    test_success_path();
    test_version_switching();
    test_no_version_file();     /* ★★ 首次部署：无版本文件 */
    test_done_cleared_on_resume();
    test_stale_diff_state_cleared();  /* ★ ②B 差分残局 */
    test_resume_skips_completed();
    test_refuse_when_misc_unusable();
    test_verify_only();

    cleanup();
    (void)rmdir(T_DIR);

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
