/* ============================================================================
 * test_ota_diff.c —— OTA 差分升级单测
 * ============================================================================
 *
 * ★★ 本测试要钉死的核心语义（每条都对应一类会让升级失败或变砖的 bug）：
 *
 *   ① **版本号比较必须按数值而非字符串**
 *      "1.0.10" > "1.0.9"（字符串比较会得出相反结论）
 *      → 判错会导致"永远认为已是最新，不升级"或"反复降级"
 *
 *   ② **无法差分时必须返回 NEED_FULL（而不是 ERROR）**
 *      首次部署（读不到当前版本）/ 还原 MD5 不符 → 应回落全量。
 *      这是**正常流程的一部分**，不是失败。
 *      若返回错误码，上层会当成"升级失败"而不去走全量 → 设备永远升不了级。
 *
 *   ③ ★★ **还原 MD5 不符必须被检出**
 *      这是唯一能发现"base 用错了"的关口（bsdiff 不校验 base）。
 *      检出后应回落全量，**绝不能**把错误结果写进分区（会变砖）。
 *
 *   ④ **当前运行版本必须能正确读回**
 *      它同时是"要不要升级"的判据和"差分 base 的版本号" ——
 *      读不到就不能差分（无法告诉服务端 base 是什么）。
 *
 *   ⑤ **网络不可达时应回落全量**（不是报错终止）
 *
 *   ⑥ ★★ **差分 base 必须取【当前运行槽】**（2026-11 修正）
 *      旧设计取备槽，代价是：首次部署永远差分不了、回滚后必然回落全量、
 *      写盘掉电后重试也必然回落全量。改取当前槽后三条都不存在了 ——
 *      因为当前槽全程只读，它的字节永远稳定。
 *      ★ 上报给服务端的 from= 也必须是**当前运行版本**，与 base 同源。
 *
 * ★ 测试策略：用临时文件模拟分区与版本文件（-D 覆盖所有路径），
 *   用真实 bsdiff 生成补丁打进差分包，让还原逻辑真的跑起来。
 *   ★★ 关键：验证"错 base 被拒"时，base 必须与正确 base 有【实质差异】
 *      （用随机数据）—— 微小差异会被 bsdiff 的鲁棒性掩盖，
 *      导致测试假通过（我实际踩过这个坑）。
 *
 * ★ 编译运行见 tools/run_unit_tests.sh 的 ota_diff_test 条目。
 * ============================================================================
 */

#include "lib/ota/ota_diff.h"
#include "lib/ota/ota_pkg.h"
#include "lib/ota/ota_md5.h"
#include "lib/ota/ota_verify.h"
#include "lib/ota/ota_state.h"
#include "lib/ota/ota_slot.h"
#include "lib/ota/ota_version.h"
#include "lib/log/cam_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stddef.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>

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

#define T_DIR       "/tmp/ut_ota_diff"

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
 * @brief   写"伪随机"数据文件（用 getpid+时间做种子，每次运行都不同 ——
 *          这正是验证"错 base 被拒"需要的实质差异）
 */
static int32_t write_random_file(const char *str_path, uint64_t u64_size,
                                 uint32_t u32_seed)
{
    FILE    *pst_file = fopen(str_path, "wb");
    uint8_t  au8_buf[4096];
    uint64_t u64_left = u64_size;
    uint32_t u32_state = u32_seed * 2654435761u + 1u;

    if (NULL == pst_file)
    {
        return -1;
    }

    while (u64_left > 0u)
    {
        size_t st_now = (u64_left < sizeof(au8_buf)) ? (size_t)u64_left
                                                     : sizeof(au8_buf);
        size_t st_i;

        for (st_i = 0u; st_i < st_now; st_i++)
        {
            /* xorshift：确定但散布良好 */
            u32_state ^= u32_state << 13;
            u32_state ^= u32_state >> 17;
            u32_state ^= u32_state << 5;
            au8_buf[st_i] = (uint8_t)(u32_state & 0xFFu);
        }

        if (st_now != fwrite(au8_buf, 1u, st_now, pst_file))
        {
            (void)fclose(pst_file);
            return -1;
        }
        u64_left -= st_now;
    }

    (void)fclose(pst_file);
    return 0;
}

/**
 * @brief   把文件 A 拷成 B，并**逐字节微调**一段（模拟"相邻版本"）
 *
 * @note    ★ 为什么用微调而不是随机填充：
 *          这是为了让 bsdiff 走 diff 块（与 base 叠加）而不是 extra 块
 *          （直接拷新数据）—— 后者会让"错 base 也能还原成功"，
 *          使测试失去意义。
 *          （真实固件演进也是"大部分相同、局部改动"，与此一致。）
 */
static int32_t make_prev_version(const char *str_src, const char *str_dst,
                                 uint64_t u64_off, uint64_t u64_len)
{
    FILE    *pst_in = fopen(str_src, "rb");
    FILE    *pst_out;
    uint8_t  au8_buf[4096];
    uint64_t u64_pos = 0u;
    uint64_t u64_end;

    if (NULL == pst_in)
    {
        return -1;
    }

    (void)fseek(pst_in, 0, SEEK_END);
    u64_end = (uint64_t)ftell(pst_in);
    (void)fseek(pst_in, 0, SEEK_SET);

    pst_out = fopen(str_dst, "wb");
    if (NULL == pst_out)
    {
        (void)fclose(pst_in);
        return -1;
    }

    while (u64_pos < u64_end)
    {
        size_t st_want = (size_t)((u64_end - u64_pos < sizeof(au8_buf))
                                  ? (u64_end - u64_pos) : sizeof(au8_buf));
        size_t st_got = fread(au8_buf, 1u, st_want, pst_in);
        size_t st_i;

        if (0u == st_got)
        {
            break;
        }

        for (st_i = 0u; st_i < st_got; st_i++)
        {
            uint64_t u64_at = u64_pos + st_i;

            if ((u64_at >= u64_off) && (u64_at < (u64_off + u64_len)))
            {
                au8_buf[st_i] = (uint8_t)((au8_buf[st_i] + 1u) & 0xFFu);
            }
        }

        if (st_got != fwrite(au8_buf, 1u, st_got, pst_out))
        {
            (void)fclose(pst_in);
            (void)fclose(pst_out);
            return -1;
        }
        u64_pos += st_got;
    }

    (void)fclose(pst_in);
    (void)fclose(pst_out);
    return 0;
}

/**
 * @brief   造一个差分包（两个补丁 + 期望新镜像 MD5）
 *
 * @param   str_base_boot     base（旧）boot
 * @param   str_base_rootfs   base（旧）rootfs
 * @param   str_new_boot      目标（新）boot
 * @param   str_new_rootfs    目标（新）rootfs
 * @param   str_out           输出差分包路径
 * @return  0 成功；-1 失败
 *
 * @note    ★ 本函数在测试里自己实现打包（不调 python 脚本），
 *          这样测试只依赖 bsdiff CLI，不依赖 python 工具链的正确性。
 *          格式正确性由 test_ota_pkg 覆盖。
 *          ⚠️ 但要与 build_ota_diff.py 保持一致：
 *             条目名 boot_diff/rootfs_diff，
 *             且 md5 字段是【还原后新镜像】的 MD5（不是补丁的）。
 */
static int32_t make_diff_pkg(const char *str_base_boot,
                             const char *str_base_rootfs,
                             const char *str_new_boot,
                             const char *str_new_rootfs,
                             const char *str_out);

/**
 * @brief   造带 U-Boot 的差分包（3 个条目：uboot_diff / boot_diff / rootfs_diff）
 * @param   str_base_uboot  旧 uboot.img
 * @param   str_new_uboot   新 uboot.img
 * @note    条目顺序与 build_ota_diff.py 一致（uboot 在前），
 *          与设备端写入顺序也对齐 —— 三者必须一致才便于对照日志。
 */
static int32_t make_diff_pkg_ub(const char *str_base_uboot,
                                const char *str_base_boot,
                                const char *str_base_rootfs,
                                const char *str_new_uboot,
                                const char *str_new_boot,
                                const char *str_new_rootfs,
                                const char *str_out)
{
    char     ac_cmd[1024];
    char     ac_pu[512];
    uint8_t  au8_hdr[208];
    struct
    {
        uint8_t  au8_name[16];
        uint32_t u32_off;
        uint32_t u32_sz;
        uint8_t  au8_md5[16];
    }        ast_old[2];
    uint8_t *pu8_pu = NULL;
    uint32_t u32_pu = 0u;
    FILE    *pst_pkg;
    FILE    *pst_new;
    FILE    *pst_pu;
    long     s64_pkg_size;
    uint32_t u32_off;
    int32_t  s32_n;
    int32_t  s32_ret = -1;
    uint8_t *pu8_body = NULL;

    (void)snprintf(ac_pu, sizeof(ac_pu), "%s.pu", str_out);

    /* ---- ① 生成 uboot 补丁 ---- */
    s32_n = snprintf(ac_cmd, sizeof(ac_cmd), "bsdiff %s %s %s 2>/dev/null",
                     str_base_uboot, str_new_uboot, ac_pu);
    if ((s32_n < 0) || ((size_t)s32_n >= sizeof(ac_cmd)) ||
        (0 != system(ac_cmd)))
    {
        return -1;
    }

    /* ---- ② 读 uboot 补丁 ---- */
    {
        struct stat st;

        if ((0 != stat(ac_pu, &st)) || (0 == st.st_size))
        {
            goto out;
        }
        u32_pu = (uint32_t)st.st_size;
        pu8_pu = (uint8_t *)malloc(u32_pu);
        if (NULL == pu8_pu)
        {
            goto out;
        }
        pst_pu = fopen(ac_pu, "rb");
        if ((NULL == pst_pu) ||
            (u32_pu != fread(pu8_pu, 1u, u32_pu, pst_pu)))
        {
            if (NULL != pst_pu) { (void)fclose(pst_pu); }
            goto out;
        }
        (void)fclose(pst_pu);
    }

    /* ---- ③ 先把【两条目】版的包造出来，再改写头部 ---- */
    if (0 != make_diff_pkg(str_base_boot, str_base_rootfs,
                           str_new_boot, str_new_rootfs, str_out))
    {
        goto out;
    }

    /* ---- ④ 重排：把 uboot 补丁插到最前，改写头部与偏移 ---- */
    {
        uint8_t au8_md5[16];

        pst_pkg = fopen(str_out, "rb");
        if (NULL == pst_pkg)
        {
            goto out;
        }
        (void)fseek(pst_pkg, 0, SEEK_END);
        s64_pkg_size = ftell(pst_pkg);
        (void)fseek(pst_pkg, 0, SEEK_SET);
        if (s64_pkg_size <= 208)
        {
            (void)fclose(pst_pkg);
            goto out;
        }

        pu8_body = (uint8_t *)malloc((size_t)s64_pkg_size);
        if (NULL == pu8_body)
        {
            (void)fclose(pst_pkg);
            goto out;
        }
        if ((size_t)s64_pkg_size != fread(pu8_body, 1u, (size_t)s64_pkg_size,
                                          pst_pkg))
        {
            (void)fclose(pst_pkg);
            goto out;
        }
        (void)fclose(pst_pkg);

        /* 新头部：3 条目 */
        (void)memcpy(au8_hdr, pu8_body, 208u);

        /* ★★ 必须先把原两个条目【读出来】，再改写头部。
         *   原因：原两条目包布局 item0@48 / item1@88，
         *   而新布局要把 uboot 写到 48、原 item0 挪到 88。
         *   若先写 uboot 到 48 再读原 item0，读到的就是 uboot 自身
         *   —— dump 头部才发现三个条目全叫 uboot_diff。
         *   中间变量 ast_old 把原值保住就能避开这个自覆盖。*/
        {
            uint32_t u32_i;

            for (u32_i = 0u; u32_i < 2u; u32_i++)
            {
                uint32_t u32_src = 48u + u32_i * 40u;

                (void)memcpy(ast_old[u32_i].au8_name, &au8_hdr[u32_src], 16u);
                (void)memcpy(&ast_old[u32_i].u32_off,
                             &au8_hdr[u32_src + 16], 4u);
                (void)memcpy(&ast_old[u32_i].u32_sz,
                             &au8_hdr[u32_src + 20], 4u);
                (void)memcpy(ast_old[u32_i].au8_md5,
                             &au8_hdr[u32_src + 24], 16u);
            }
        }

        u32_off = 208u + u32_pu + (uint32_t)(s64_pkg_size - 208);
        (void)memcpy(&au8_hdr[40], &u32_off, 4u);
        {
            uint32_t u32_cnt = 3u;

            (void)memcpy(&au8_hdr[44], &u32_cnt, 4u);
        }

        /* item0 = uboot_diff */
        {
            uint32_t u32_item_off = 208u;

            (void)memset(&au8_hdr[48], 0, 40u);
            (void)memcpy(&au8_hdr[48], "uboot_diff", 10u);
            (void)memcpy(&au8_hdr[48 + 16], &u32_item_off, 4u);
            (void)memcpy(&au8_hdr[48 + 20], &u32_pu, 4u);
            if (0 != ota_md5_file(str_new_uboot, au8_md5))
            {
                goto out;
            }
            (void)memcpy(&au8_hdr[48 + 24], au8_md5, 16u);
        }

        /* item1/item2 = 原 boot_diff / rootfs_diff，偏移整体后移 u32_pu
         *
         * ★★ 必须先**全部读出**再**全部写入**：
         *   原两条目包布局是 item0@48 / item1@88。
         *   我第一版"边读边写" —— 写 item1 到 88 之后，
         *   读 item2 时源地址也是 88，于是读到刚写进去的 uboot 数据，
         *   结果三个条目全叫 uboot_diff（dump 头部才发现）。
         *   中间变量先把两个条目都存下来就能避开。*/
        {
            uint32_t u32_i;

            /* ---- 再全部写入（目标：88 / 128）---- */
            for (u32_i = 0u; u32_i < 2u; u32_i++)
            {
                uint32_t u32_dst = 88u + u32_i * 40u;
                uint32_t u32_new_off = ast_old[u32_i].u32_off + u32_pu;

                (void)memset(&au8_hdr[u32_dst], 0, 40u);
                (void)memcpy(&au8_hdr[u32_dst], ast_old[u32_i].au8_name, 16u);
                (void)memcpy(&au8_hdr[u32_dst + 16], &u32_new_off, 4u);
                (void)memcpy(&au8_hdr[u32_dst + 20],
                             &ast_old[u32_i].u32_sz, 4u);
                (void)memcpy(&au8_hdr[u32_dst + 24],
                             ast_old[u32_i].au8_md5, 16u);
            }
        }

        /* 写出：新头部 + uboot 补丁 + 原 body（从 208 开始）*/
        pst_new = fopen(str_out, "wb");
        if (NULL == pst_new)
        {
            goto out;
        }
        (void)fwrite(au8_hdr, 1u, 208u, pst_new);
        (void)fwrite(pu8_pu, 1u, u32_pu, pst_new);
        (void)fwrite(pu8_body + 208u, 1u, (size_t)s64_pkg_size - 208u,
                     pst_new);
        (void)fclose(pst_new);
    }

    s32_ret = 0;

out:
    free(pu8_pu);
    free(pu8_body);
    (void)unlink(ac_pu);
    return s32_ret;
}

static int32_t make_diff_pkg(const char *str_base_boot,
                             const char *str_base_rootfs,
                             const char *str_new_boot,
                             const char *str_new_rootfs,
                             const char *str_out)
{
    char     ac_cmd[1024];
    char     ac_pb[512];
    char     ac_pr[512];
    uint8_t  au8_hdr[208];
    uint8_t *pu8_pb = NULL;
    uint8_t *pu8_pr = NULL;
    uint32_t u32_pb = 0u;
    uint32_t u32_pr = 0u;
    uint8_t  au8_md5[16];
    FILE    *pst_file;
    uint32_t u32_off;
    int32_t  s32_n;
    int32_t  s32_ret = -1;

    (void)snprintf(ac_pb, sizeof(ac_pb), "%s.pb", str_out);
    (void)snprintf(ac_pr, sizeof(ac_pr), "%s.pr", str_out);

    /* ---- ① 生成两个补丁 ---- */
    s32_n = snprintf(ac_cmd, sizeof(ac_cmd), "bsdiff %s %s %s 2>/dev/null",
                     str_base_boot, str_new_boot, ac_pb);
    if ((s32_n < 0) || ((size_t)s32_n >= sizeof(ac_cmd)) ||
        (0 != system(ac_cmd)))
    {
        return -1;
    }

    s32_n = snprintf(ac_cmd, sizeof(ac_cmd), "bsdiff %s %s %s 2>/dev/null",
                     str_base_rootfs, str_new_rootfs, ac_pr);
    if ((s32_n < 0) || ((size_t)s32_n >= sizeof(ac_cmd)) ||
        (0 != system(ac_cmd)))
    {
        (void)unlink(ac_pb);
        return -1;
    }

    /* ---- ② 读补丁 ---- */
    {
        struct stat st;

        if ((0 != stat(ac_pb, &st)) || (0 == st.st_size))
        {
            goto out;
        }
        u32_pb = (uint32_t)st.st_size;
        pu8_pb = (uint8_t *)malloc(u32_pb);
        if (NULL == pu8_pb)
        {
            goto out;
        }
        pst_file = fopen(ac_pb, "rb");
        if ((NULL == pst_file) ||
            (u32_pb != fread(pu8_pb, 1u, u32_pb, pst_file)))
        {
            if (NULL != pst_file) { (void)fclose(pst_file); }
            goto out;
        }
        (void)fclose(pst_file);

        if ((0 != stat(ac_pr, &st)) || (0 == st.st_size))
        {
            goto out;
        }
        u32_pr = (uint32_t)st.st_size;
        pu8_pr = (uint8_t *)malloc(u32_pr);
        if (NULL == pu8_pr)
        {
            goto out;
        }
        pst_file = fopen(ac_pr, "rb");
        if ((NULL == pst_file) ||
            (u32_pr != fread(pu8_pr, 1u, u32_pr, pst_file)))
        {
            if (NULL != pst_file) { (void)fclose(pst_file); }
            goto out;
        }
        (void)fclose(pst_file);
    }

    /* ---- ③ 组包头 ---- */
    (void)memset(au8_hdr, 0, sizeof(au8_hdr));
    (void)memcpy(&au8_hdr[0], "RKOTA01\0", 8u);
    (void)memcpy(&au8_hdr[8], "9.9.9", 5u);
    (void)memcpy(&au8_hdr[24], "RV1126B", 7u);

    u32_off = 208u + u32_pb + u32_pr;
    (void)memcpy(&au8_hdr[40], &u32_off, 4u);
    {
        uint32_t u32_cnt = 2u;

        (void)memcpy(&au8_hdr[44], &u32_cnt, 4u);
    }

    /* item0 = boot_diff，md5 = 还原后新 boot 的 MD5 */
    {
        uint8_t  au8_new[16];
        uint32_t u32_item_off = 208u;

        (void)memcpy(&au8_hdr[48], "boot_diff", 10u);
        (void)memcpy(&au8_hdr[48 + 16], &u32_item_off, 4u);
        (void)memcpy(&au8_hdr[48 + 20], &u32_pb, 4u);

        /* ★ 这里算的是【新镜像】的 MD5 —— 与全量包语义不同！ */
        if (0 != ota_md5_file(str_new_boot, au8_new))
        {
            goto out;
        }
        (void)memcpy(&au8_hdr[48 + 24], au8_new, 16u);
    }

    /* item1 = rootfs_diff */
    {
        uint8_t  au8_new[16];
        uint32_t u32_item_off = 208u + u32_pb;

        (void)memcpy(&au8_hdr[88], "rootfs_diff", 12u);
        (void)memcpy(&au8_hdr[88 + 16], &u32_item_off, 4u);
        (void)memcpy(&au8_hdr[88 + 20], &u32_pr, 4u);

        if (0 != ota_md5_file(str_new_rootfs, au8_new))
        {
            goto out;
        }
        (void)memcpy(&au8_hdr[88 + 24], au8_new, 16u);
    }

    (void)memcpy(au8_md5, &au8_hdr[0], 16u);    /* 未用，避免告警 */

    /* ---- ④ 写出（无签名版：本测试只验证编排，签名由 test_ota_verify 覆盖）---- */
    pst_file = fopen(str_out, "wb");
    if (NULL == pst_file)
    {
        goto out;
    }
    (void)fwrite(au8_hdr, 1u, 208u, pst_file);
    (void)fwrite(pu8_pb, 1u, u32_pb, pst_file);
    (void)fwrite(pu8_pr, 1u, u32_pr, pst_file);
    (void)fclose(pst_file);

    s32_ret = 0;

out:
    free(pu8_pb);
    free(pu8_pr);
    (void)unlink(ac_pb);
    (void)unlink(ac_pr);
    return s32_ret;
}

static int32_t have_bsdiff(void)
{
    return (0 == system("command -v bsdiff >/dev/null 2>&1")) ? 1 : 0;
}

/* ================================================================
 * 测试用 HTTP 服务器（只为 /ota/latest 服务版本号）
 *
 * ★★ 为什么必须有它（这是测试设计上的一个必要补丁）：
 *
 *   我第一版的"无备槽版本 → NEED_FULL"测试用的是**不可达的 URL**，
 *   结果它永远在**第一步**"查最新版本"就失败返回了，
 *   根本走不到"读备槽版本"那一段 —— 于是那条断言**没测到东西**。
 *   证据：我把那段代码故意改成返回 ERROR，测试**依然全绿**。
 *
 *   → 要真正测到后续分支，服务端必须"可达且能返回版本号"。
 * ================================================================ */

#ifndef OTA_DIFF_TEST_SRV_PORT
#define OTA_DIFF_TEST_SRV_PORT  39077u
#endif

static pid_t g_s32_srv_pid = -1;

static int32_t probe_port(uint16_t u16_port)
{
    struct sockaddr_in st_addr;
    int32_t            s32_fd;
    int32_t            s32_ok;

    s32_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s32_fd < 0)
    {
        return 0;
    }

    (void)memset(&st_addr, 0, sizeof(st_addr));
    st_addr.sin_family      = AF_INET;
    st_addr.sin_port        = htons(u16_port);
    st_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    s32_ok = (0 == connect(s32_fd, (struct sockaddr *)&st_addr,
                           sizeof(st_addr))) ? 1 : 0;
    (void)close(s32_fd);
    return s32_ok;
}

static int32_t start_ver_server(const char *str_latest)
{
    char ac_port[16];
    int32_t s32_i;

    g_s32_srv_pid = fork();
    if (g_s32_srv_pid < 0)
    {
        return -1;
    }

    if (0 == g_s32_srv_pid)
    {
        const char *str_srv = getenv("OTA_TEST_SRV");

        /* ★ 重定向标准流：否则服务器继承父进程 stdout，
         *   只要它还活着管道写端就不关 —— 用 `test | tail` 调试时会永久卡住。
         *   （这个坑我在 ota_download 测试里踩过一次）*/
        {
            int32_t s32_devnull = open("/dev/null", O_WRONLY);

            if (s32_devnull >= 0)
            {
                (void)dup2(s32_devnull, STDOUT_FILENO);
                (void)dup2(s32_devnull, STDERR_FILENO);
                if (s32_devnull > STDERR_FILENO)
                {
                    (void)close(s32_devnull);
                }
            }
        }

        if (NULL == str_srv)
        {
            str_srv = "../tools/ota_test_http_srv.py";
        }

        (void)snprintf(ac_port, sizeof(ac_port), "%u",
                       (unsigned)OTA_DIFF_TEST_SRV_PORT);

        (void)execlp("python3", "python3", str_srv, ac_port, ".",
                     "--latest", str_latest, (char *)NULL);
        _exit(127);
    }

    for (s32_i = 0; s32_i < 40; s32_i++)
    {
        usleep(100000);
        if (0 != probe_port((uint16_t)OTA_DIFF_TEST_SRV_PORT))
        {
            return 0;
        }
    }

    (void)kill(g_s32_srv_pid, SIGKILL);
    (void)waitpid(g_s32_srv_pid, NULL, 0);
    g_s32_srv_pid = -1;
    return -1;
}

static void stop_ver_server(void)
{
    if (g_s32_srv_pid > 0)
    {
        (void)kill(g_s32_srv_pid, SIGKILL);
        (void)waitpid(g_s32_srv_pid, NULL, 0);
        g_s32_srv_pid = -1;
    }
}

static void cleanup(void)
{
    char ac_cmd[256];

    (void)snprintf(ac_cmd, sizeof(ac_cmd),
                   "rm -f %s/* 2>/dev/null", T_DIR);
    if (0 != system(ac_cmd))
    {
        /* 目录空/不存在都无所谓 */
    }
}

/* ================================================================
 * ① 版本号比较（纯逻辑，最容易写错）
 * ================================================================ */

static void test_ver_cmp(void)
{
    printf("\n--- ① 版本号比较 ---\n");

    /* 相等 */
    CHECK(0 == ota_version_cmp("1.0.0", "1.0.0"), "1.0.0 == 1.0.0");
    CHECK(0 == ota_version_cmp("1.0.2", "1.0.2"), "1.0.2 == 1.0.2");

    /* ★★ 关键：多位数必须按数值比，不能按字符串
     *   字符串比较 "1.0.10" < "1.0.9"（因为 '1' < '9'），是错的 */
    CHECK(1 == ota_version_cmp("1.0.10", "1.0.9"),
          "★ 1.0.10 > 1.0.9（按数值，不能按字符串）");
    CHECK(-1 == ota_version_cmp("1.0.9", "1.0.10"),
          "★ 1.0.9 < 1.0.10");
    CHECK(1 == ota_version_cmp("1.10.0", "1.9.0"),
          "★ 1.10.0 > 1.9.0");
    CHECK(1 == ota_version_cmp("10.0.0", "9.0.0"),
          "★ 10.0.0 > 9.0.0（两位主版本号）");

    /* 各段独立 */
    CHECK(1 == ota_version_cmp("2.0.0", "1.99.99"), "主版本优先");
    CHECK(1 == ota_version_cmp("1.1.0", "1.0.99"), "次版本优先");
    CHECK(1 == ota_version_cmp("1.0.1", "1.0.0"), "修订号优先");

    /* 缺段（"1.0" 当作 1.0.0）*/
    CHECK(0 == ota_version_cmp("1.0", "1.0.0"), "1.0 == 1.0.0（缺段补 0）");
    CHECK(1 == ota_version_cmp("1.0.1", "1.0"), "1.0.1 > 1.0");

    /* NULL 容错（不应崩）*/
    CHECK(0 == ota_version_cmp(NULL, NULL), "NULL 应容错为相等");
    CHECK(0 == ota_version_cmp("", ""), "空串应容错为相等");

    return;
}

/* ================================================================
 * ② 当前运行版本读取（差分 base 的版本号来源）
 * ================================================================ */

static void test_version_files(void)
{
    char ac_buf[OTA_VER_LEN];

    printf("\n--- ② 当前运行版本读取 ---\n");

    cleanup();

    /* ---- 不存在时应失败（全新设备/镜像里没写 fw_version）---- */
    CHECK(-1 == ota_version_get_current(ac_buf, sizeof(ac_buf)),
          "无版本文件时应返回 -1（差分必须回落全量）");

    /* ---- 正常读取 ---- */
    {
        FILE *pst_file = fopen(OTA_CUR_VER_PATH, "w");

        CHECK(NULL != pst_file, "写版本文件应成功");
        if (NULL != pst_file)
        {
            (void)fputs("1.0.5\n", pst_file);
            (void)fclose(pst_file);
        }
    }
    CHECK(0 == ota_version_get_current(ac_buf, sizeof(ac_buf)),
          "读版本应成功");
    CHECK(0 == strcmp(ac_buf, "1.0.5"),
          "读回的版本应为 1.0.5，实得 \"%s\"", ac_buf);

    /* ---- 带 \r\n 的文件（Windows 编辑过 / 服务端返回 CRLF）应去尾 ---- */
    {
        FILE *pst_file = fopen(OTA_CUR_VER_PATH, "wb");

        if (NULL != pst_file)
        {
            (void)fputs("3.0.0\r\n", pst_file);
            (void)fclose(pst_file);
        }
    }
    CHECK(0 == ota_version_get_current(ac_buf, sizeof(ac_buf)),
          "读带 \\r\\n 的文件应成功");
    CHECK(0 == strcmp(ac_buf, "3.0.0"),
          "★ 应去掉 \\r\\n，实得 \"%s\"", ac_buf);

    /* ---- 空文件应失败（不能把空串当版本号）---- */
    {
        FILE *pst_file = fopen(OTA_CUR_VER_PATH, "w");

        if (NULL != pst_file)
        {
            (void)fclose(pst_file);
        }
    }
    CHECK(-1 == ota_version_get_current(ac_buf, sizeof(ac_buf)),
          "空版本文件应返回 -1");

    /* ---- 参数校验 ---- */
    CHECK(-1 == ota_version_get_current(NULL, 32u), "out=NULL 应被拒");
    CHECK(-1 == ota_version_get_current(ac_buf, 0u), "cap=0 应被拒");

    return;
}

/* ================================================================
 * ③ ★★ 离线自测：正确 base 通过、错误 base 被拒
 * ================================================================ */

static void test_selftest(void)
{
    const uint64_t u64_boot_size = 512u * 1024u;    /* 512KB */
    const uint64_t u64_rootfs_size = 1024u * 1024u; /* 1MB */
    char  ac_new_boot[256];
    char  ac_new_rootfs[256];
    char  ac_prev_boot[256];
    char  ac_prev_rootfs[256];
    char  ac_garbage[256];
    char  ac_pkg[256];
    int32_t s32_ret;

    printf("\n--- ③ ★★ 离线自测（正确/错误 base）---\n");

    cleanup();

    (void)snprintf(ac_new_boot, sizeof(ac_new_boot), "%s/new_boot.img", T_DIR);
    (void)snprintf(ac_new_rootfs, sizeof(ac_new_rootfs),
                   "%s/new_rootfs.img", T_DIR);
    (void)snprintf(ac_prev_boot, sizeof(ac_prev_boot),
                   "%s/prev_boot.img", T_DIR);
    (void)snprintf(ac_prev_rootfs, sizeof(ac_prev_rootfs),
                   "%s/prev_rootfs.img", T_DIR);
    (void)snprintf(ac_garbage, sizeof(ac_garbage), "%s/garbage.img", T_DIR);
    (void)snprintf(ac_pkg, sizeof(ac_pkg), "%s/diff.bin", T_DIR);

    /* ---- 造新版本（随机数据，保证有"实质内容"）---- */
    CHECK(0 == write_random_file(ac_new_boot, u64_boot_size, 11u),
          "造 new_boot 失败");
    CHECK(0 == write_random_file(ac_new_rootfs, u64_rootfs_size, 22u),
          "造 new_rootfs 失败");

    /* ---- 造"上一版本"：逐字节微调一段（与新版高度相似）---- */
    CHECK(0 == make_prev_version(ac_new_boot, ac_prev_boot,
                                 u64_boot_size / 2u, 4096u),
          "造 prev_boot 失败");
    CHECK(0 == make_prev_version(ac_new_rootfs, ac_prev_rootfs,
                                 u64_rootfs_size / 2u, 65536u),
          "造 prev_rootfs 失败");

    /* ★ 造"垃圾 base"：与正确 base 有【实质差异】
     *   （用随机数据 —— 这就是验证"错 base 会被拒"的关键：
     *    若用"微小改动"的版本，bsdiff 的鲁棒性会掩盖差异 → 测试假通过）*/
    CHECK(0 == write_random_file(ac_garbage, u64_boot_size, 999u),
          "造 garbage 失败");

    /* ---- 造差分包（base = prev）---- */
    CHECK(0 == make_diff_pkg(ac_prev_boot, ac_prev_rootfs,
                             ac_new_boot, ac_new_rootfs, ac_pkg),
          "造差分包失败");

    {
        printf("  （新 boot %llu / 新 rootfs %llu / 差分包 %llu 字节）\n",
               (unsigned long long)file_size_of(ac_new_boot),
               (unsigned long long)file_size_of(ac_new_rootfs),
               (unsigned long long)file_size_of(ac_pkg));
    }

    /* ---- ③-a 正确 base → 必须通过 ---- */
    s32_ret = ota_diff_selftest(ac_pkg, ac_prev_boot, ac_prev_rootfs);
    CHECK(OTA_DIFF_OK == s32_ret,
          "正确 base 应自测通过，实得 %d", s32_ret);

    /* ---- ③-b ★★ 垃圾 base → 必须被拒（MD5 验收关口）---- */
    s32_ret = ota_diff_selftest(ac_pkg, ac_garbage, ac_garbage);
    CHECK(OTA_DIFF_ERR_RESTORE == s32_ret,
          "★★ 用垃圾 base 必须报 ERR_RESTORE（MD5 不符），实得 %d", s32_ret);

    /* ---- ③-c 参数校验 ---- */
    CHECK(OTA_DIFF_ERR_PARAM == ota_diff_selftest(NULL, ac_prev_boot,
                                                  ac_prev_rootfs),
          "pkg=NULL 应报 PARAM");
    CHECK(OTA_DIFF_ERR_PARAM == ota_diff_selftest(ac_pkg, NULL,
                                                  ac_prev_rootfs),
          "base_boot=NULL 应报 PARAM");

    /* ---- ③-d 包不存在 ---- */
    CHECK(OTA_DIFF_ERR_VERIFY ==
              ota_diff_selftest("/tmp/ut_ota_diff_no_such.bin",
                                ac_prev_boot, ac_prev_rootfs),
          "包不存在应报 VERIFY");

    return;
}

/* ================================================================
 * ④ ★ 读不到当前运行版本时必须 NEED_FULL（不能报 ERROR）
 * ================================================================ */

static void test_need_full_when_no_current_version(void)
{
    int32_t s32_ret;

    printf("\n--- ④ ★ 无当前运行版本 → NEED_FULL ---\n");

    cleanup();

    /* ★★ 场景：镜像里没有 /etc/fw_version（打包流程漏写）。
     *   当前版本既是"要不要升级"的判据，也是差分的 base 版本号 ——
     *   读不到就没法告诉服务端 base 是什么，只能走全量。
     *   必须返回 NEED_FULL（让上层走全量），
     *   若返回 ERROR，上层会当成"升级失败"而不去走全量 → 设备永远升不了级。
     *
     * ⚠️ 服务器必须【可达且能返回版本号】！
     *    我第一版用不可达 URL，结果在"查最新版本"那一步就返回了，
     *    根本走不到"读当前版本" —— 于是把那段代码故意改坏，测试依然全绿。
     *    （测试自己也要能分辨"没测到"与"测到了且通过"。）*/
    if (g_s32_srv_pid <= 0)
    {
        printf("  SKIP 版本服务器未起（无法测到该分支）\n");
        return;
    }

    s32_ret = ota_diff_upgrade("http://127.0.0.1:39077", 0);

    CHECK(OTA_DIFF_NEED_FULL == s32_ret,
          "★★ 服务端可达但无当前版本 → NEED_FULL（不是错误），实得 %d",
          s32_ret);

    cleanup();
    return;
}

/* ================================================================
 * ⑤ ★ 网络不可达 → NEED_FULL（不是 ERROR）
 * ================================================================ */

static void test_need_full_when_server_down(void)
{
    int32_t s32_ret;

    printf("\n--- ⑤ ★ 服务端不可达 → NEED_FULL ---\n");

    cleanup();

    /* 有当前版本（所以流程会往下走到查最新版本）*/
    {
        FILE *pst_ver = fopen(OTA_CUR_VER_PATH, "w");

        CHECK(NULL != pst_ver, "写运行中版本失败");
        if (NULL != pst_ver)
        {
            (void)fputs("1.0.0\n", pst_ver);
            (void)fclose(pst_ver);
        }
    }

    /* ★★ 服务端不可达时也必须回落全量：
     *   差分是"优化"，没有它全量一样能升级。
     *   若因为"查不到最新版本"就报 ERROR，设备会在网络稍差时
     *   完全无法升级 —— 这与"差分是可选优化"的定位矛盾。*/
    s32_ret = ota_diff_upgrade("http://127.0.0.1:1/none", 0);

    CHECK(OTA_DIFF_NEED_FULL == s32_ret,
          "★ 服务端不可达应返回 NEED_FULL（回落全量），实得 %d", s32_ret);

    cleanup();
    return;
}

/* ================================================================
 * ⑥ 已是最新版本 → UP_TO_DATE
 * ================================================================ */

static void test_up_to_date(void)
{
    /* ★ 这条需要一个"能返回版本号"的服务端，本测试里没法起 HTTP 服务。
     *   所以只验证**纯逻辑**部分：版本比较判"已最新"。
     *   完整的"服务端返回最新版本 → 判定 UP_TO_DATE"由
     *   板子上的端到端测试覆盖（那里有真实服务端）。*/
    printf("\n--- ⑥ 已是最新（纯逻辑）---\n");

    /* ⚠️ 参数顺序是 `ver_cmp(a, b)` → 返回 a>b:1。
     *    我第一版把顺序写反了（按"备槽, 最新"去理解 ），
     *    结果断言全反 —— 这类"参数顺序约定记错"的失败
     *    很容易被误当成"代码有 bug"，先把契约写清楚。*/
    {
        /* ★ 判定逻辑是 `ver_cmp(latest, current) <= 0` 表示无需升级。
         *   比较对象是**当前运行版本**，不是别的槽 —— 用错对象会让设备
         *   每次开机都升一遍（真机实测过：latest=1.0.2 vs standby=1.0.0，
         *   于是无限重刷重启）。*/
        CHECK(ota_version_cmp("1.0.2", "1.0.2") <= 0,
              "最新 == 当前运行 → 应判定无需升级");
        CHECK(ota_version_cmp("1.0.2", "1.0.3") <= 0,
              "最新 < 当前运行 → 应判定无需升级（不降级）");
        CHECK(ota_version_cmp("1.0.2", "1.0.1") > 0,
              "最新 > 当前运行 → 应升级");
    }

    return;
}

/* ================================================================
 * ⑦ ★★ 差分 base 取【当前运行槽】（2026-11 设计修正）
 * ================================================================
 *
 * 旧设计取备槽，三条实际代价：
 *   ① 首次部署：没有 standby_ver 记录 → 每次都回落全量
 *   ② 回滚之后：备槽里是"起不来的坏固件" → base 不匹配 → 回落全量
 *      （而刚回滚的设备恰恰最需要差分省流量）
 *   ③ 写盘掉电：备槽被写了半截 → 重试必然不匹配 → 回落全量
 *
 * 换用当前运行槽后，三条都不会发生 —— 因为当前槽**全程只读**，
 * 它的字节在整个升级过程中恒定不变。
 *
 * 本用例用日志断言这个选择：⑤ 步的日志必须出现 `slot <当前槽>`。
 * （分区内容级的验证在板级脚本里做，宿主机没有块设备。）
 */
/* ================================================================
 * ⑧ ★★ U-Boot 差分还原（本次新增路径）
 *
 * 为什么这个用例必须存在：
 *   U-Boot 的还原是**唯一新增**的路径，而且它的 base 来自
 *   `uboot_<槽>` 分区（真升级路径，长度固定 4MB），
 *   最容易出"长度取错"这类错 —— bspatch 对 base 长度敏感，
 *   差一点会让块偏移全部错位，还原结果必然错。
 *
 *   ⚠️ 本用例用**文件**当 base（b_base_is_file=1），所以验证的是
 *      "补丁 + 正确 base → 正确结果"以及"错 base → 必须被拒"。
 *      分区路径（part_to_file + 固定长度）只能靠板级验证覆盖。
 */

static void test_uboot_diff(void)
{
    const uint64_t u64_uboot_size  = 256u * 1024u;   /* 256KB，够仿真 */
    const uint64_t u64_boot_size   = 256u * 1024u;
    const uint64_t u64_rootfs_size = 512u * 1024u;
    char  ac_new_uboot[256];
    char  ac_prev_uboot[256];
    char  ac_new_boot[256];
    char  ac_prev_boot[256];
    char  ac_new_rootfs[256];
    char  ac_prev_rootfs[256];
    char  ac_garbage[256];
    char  ac_pkg3[256];
    char  ac_pkg2[256];
    int32_t s32_ret;

    printf("\n--- ⑧ ★★ U-Boot 差分还原 ---\n");

    cleanup();

    (void)snprintf(ac_new_uboot, sizeof(ac_new_uboot),
                   "%s/new_uboot.img", T_DIR);
    (void)snprintf(ac_prev_uboot, sizeof(ac_prev_uboot),
                   "%s/prev_uboot.img", T_DIR);
    (void)snprintf(ac_new_boot, sizeof(ac_new_boot), "%s/new_boot.img", T_DIR);
    (void)snprintf(ac_prev_boot, sizeof(ac_prev_boot),
                   "%s/prev_boot.img", T_DIR);
    (void)snprintf(ac_new_rootfs, sizeof(ac_new_rootfs),
                   "%s/new_rootfs.img", T_DIR);
    (void)snprintf(ac_prev_rootfs, sizeof(ac_prev_rootfs),
                   "%s/prev_rootfs.img", T_DIR);
    (void)snprintf(ac_garbage, sizeof(ac_garbage), "%s/ub_garbage.img", T_DIR);
    (void)snprintf(ac_pkg3, sizeof(ac_pkg3), "%s/diff3.bin", T_DIR);
    (void)snprintf(ac_pkg2, sizeof(ac_pkg2), "%s/diff2.bin", T_DIR);

    /* ---- 造新版本三个镜像 ---- */
    CHECK(0 == write_random_file(ac_new_uboot, u64_uboot_size, 77u),
          "造 new_uboot 失败");
    CHECK(0 == write_random_file(ac_new_boot, u64_boot_size, 11u),
          "造 new_boot 失败");
    CHECK(0 == write_random_file(ac_new_rootfs, u64_rootfs_size, 22u),
          "造 new_rootfs 失败");

    /* ---- 造"上一版本"（微调一段，模拟真实的增量变化）---- */
    CHECK(0 == make_prev_version(ac_new_uboot, ac_prev_uboot,
                                 u64_uboot_size / 3u, 2048u),
          "造 prev_uboot 失败");
    CHECK(0 == make_prev_version(ac_new_boot, ac_prev_boot,
                                 u64_boot_size / 2u, 4096u),
          "造 prev_boot 失败");
    CHECK(0 == make_prev_version(ac_new_rootfs, ac_prev_rootfs,
                                 u64_rootfs_size / 2u, 65536u),
          "造 prev_rootfs 失败");

    /* 垃圾 uboot base：与正确 base 有实质差异 */
    CHECK(0 == write_random_file(ac_garbage, u64_uboot_size, 888u),
          "造 uboot garbage 失败");

    /* ---- ① 带 U-Boot 的包：selftest_ex 应通过 ---- */
    CHECK(0 == make_diff_pkg_ub(ac_prev_uboot, ac_prev_boot, ac_prev_rootfs,
                                ac_new_uboot, ac_new_boot, ac_new_rootfs,
                                ac_pkg3),
          "造带 uboot 的差分包失败");

    {
        uint64_t u64_sz = file_size_of(ac_pkg3);

        CHECK(u64_sz > 208u, "三条目包应大于 208 字节，实得 %llu",
              (unsigned long long)u64_sz);
    }

    s32_ret = ota_diff_selftest_ex(ac_pkg3, ac_prev_uboot,
                                   ac_prev_boot, ac_prev_rootfs);
    CHECK(OTA_DIFF_OK == s32_ret,
          "正确 base 时 selftest_ex 应通过（含 uboot），实得 %d", s32_ret);

    /* ---- ② ★★ 垃圾 uboot base → 必须被拒（MD5 验收关口）----
     *
     *   bsdiff 不校验 base —— 用错 base 会静默产出错误结果。
     *   这条断言证明"uboot 的还原结果确实经过了 MD5 校验"。
     *   若把 restore_one 里的 MD5 比对删掉，这条会失败。*/
    s32_ret = ota_diff_selftest_ex(ac_pkg3, ac_garbage,
                                   ac_prev_boot, ac_prev_rootfs);
    CHECK(OTA_DIFF_ERR_RESTORE == s32_ret,
          "★★ 垃圾 uboot base 必须报 ERR_RESTORE，实得 %d", s32_ret);

    /* ---- ③ 不带 U-Boot 的包 + 要求测 U-Boot → 必须失败（不能静默通过）----
     *
     *   ★ 这条防的是"包里没 uboot_diff 时被当成成功"。
     *     真实升级里若包内缺 uboot_diff，restore_one 找不到条目
     *     会返回 ERR_VERIFY → NEED_FULL → 走全量。验证这个行为。*/
    CHECK(0 == make_diff_pkg(ac_prev_boot, ac_prev_rootfs,
                             ac_new_boot, ac_new_rootfs, ac_pkg2),
          "造两条目包失败");

    s32_ret = ota_diff_selftest_ex(ac_pkg2, ac_prev_uboot,
                                   ac_prev_boot, ac_prev_rootfs);
    CHECK(OTA_DIFF_ERR_VERIFY == s32_ret,
          "★ 包里缺 uboot_diff 时必须报 VERIFY（→ 上层走全量），实得 %d",
          s32_ret);

    /* ---- ④ uboot=NULL → 跳过 U-Boot 部分，等价于旧接口 ---- */
    s32_ret = ota_diff_selftest_ex(ac_pkg2, NULL, ac_prev_boot,
                                   ac_prev_rootfs);
    CHECK(OTA_DIFF_OK == s32_ret,
          "uboot=NULL 时应跳过 U-Boot 检查并通过，实得 %d", s32_ret);

    /* ---- ⑤ 参数校验 ---- */
    CHECK(OTA_DIFF_ERR_PARAM == ota_diff_selftest_ex(NULL, ac_prev_uboot,
                                                     ac_prev_boot,
                                                     ac_prev_rootfs),
          "pkg=NULL 应报 PARAM");
    CHECK(OTA_DIFF_ERR_PARAM == ota_diff_selftest_ex(ac_pkg3, ac_prev_uboot,
                                                     NULL, ac_prev_rootfs),
          "base_boot=NULL 应报 PARAM");

    cleanup();
    return;
}

/* ================================================================
 * ⑨ ★★ 本地已有完整签名包 → 跳过下载（断电重跑不重下）
 *
 * 场景：上次"下载完了但还没还原/还原到一半"就断电。
 *      包在**持久分区**（/userdata/ota），重启后还在。
 *      此时重新下载是纯浪费（最坏 30MB，几十秒）。
 *
 * ★★ 这条测试钉死的判据："用验签判断包是否完整"，而不是"文件是否存在"。
 *    为什么不能用存在性：
 *      · 下载中断会留下**半截文件** —— 存在但不完整
 *      · 包头在文件开头，下到 10% 也能解析
 *      用它当判据会拿半截包去 bspatch → 还原 MD5 不符 →
 *      每次都回落全量，而真因（包是半截的）完全看不出来。
 *
 * 测试手法：造一个**已签名**的完整包放到持久目录，
 *          然后请求一个**不可达的服务器** ——
 *          若实现去下载就会失败，若实现了本地复用就会成功。
 *          这样"有没有真的跳过下载"是可判定的，而不是靠看日志。
 * ================================================================ */

    /* ★ 持久目录的路径要自己拼 —— OTA_DIFF_PKG_PATH 是 ota_diff.c 的私有宏。
     *   范围宏 OTA_DIR 在 ota_diff.h 里公开，
     *   且单测通过 -D 覆盖成 /tmp/ut_ota_diff。*/
#define T_PKG_PATH  OTA_DIR "/ota_diff_pkg.bin"
#define T_DL_STATE  OTA_DIR "/ota_diff_dl.state"

/* ★ 日志路径同样要自己拼：OTA_LOG_FILE 是 ota_state.c 的私有宏，
 *   但它由 OTA_DIR 派生（路径 = OTA_DIR "/last_ota.log"）。*/
#define T_LOG_PATH  OTA_DIR "/last_ota.log"

/**
 * @brief   造一个"已初始化"的 misc 分区文件（AVB 格式）
 * @param   c_active  当前应生效的槽（用 priority 高低表达）
 *
 * ★ 为什么本文件需要它：test_reuse_local_pkg 走的是**完整升级流程**
 *   （ota_diff_upgrade），流程第④步会调 ota_slot_probe() 读 misc。
 *   没有合法的 misc 就会在那里提前返回 NEED_FULL，
 *   根本走不到"下载 or 复用"的判断 —— 用例会"通过"但什么都没测到。
 *   （我第一版就是这样：日志显示"misc 不可读写，转全量"。）
 *
 * ★ 简洁起见只造必需字段：本测试不验证槽位逻辑（那是 test_ota_slot
 *   的职责），只需要一份**能被 ota_slot_probe 接受**的合法结构。
 */
static void make_misc_min(char c_active)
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

    /* 两槽都健康；当前槽 priority 更高。
     * ★ (successful=1, tries=0) 是合法组合 —— 写成 tries>0 会被
     *   SPL 的 slot_normalize 判为非法。*/
    st_ab.ast_slots[0].u8_priority        = (OTA_SLOT_A == c_active) ? 15u : 14u;
    st_ab.ast_slots[0].u8_tries_remaining = 0u;
    st_ab.ast_slots[0].u8_successful_boot = 1u;

    st_ab.ast_slots[1].u8_priority        = (OTA_SLOT_B == c_active) ? 15u : 14u;
    st_ab.ast_slots[1].u8_tries_remaining = 0u;
    st_ab.ast_slots[1].u8_successful_boot = 1u;

    st_ab.u8_last_boot = (OTA_SLOT_A == c_active) ? 0u : 1u;

    /* ★ crc32 必须大端（与 libavb 的 avb_htobe32 一致）*/
    u32_crc = ota_slot_crc32(&st_ab, offsetof(ota_ab_data_t, u32_crc32));

    {
        uint8_t au8_be[4];

        au8_be[0] = (uint8_t)((u32_crc >> 24) & 0xFFu);
        au8_be[1] = (uint8_t)((u32_crc >> 16) & 0xFFu);
        au8_be[2] = (uint8_t)((u32_crc >> 8) & 0xFFu);
        au8_be[3] = (uint8_t)(u32_crc & 0xFFu);
        (void)memcpy(&st_ab.u32_crc32, au8_be, 4u);
    }

    s32_fd = open(OTA_MISC_DEV, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (s32_fd < 0)
    {
        printf("  FATAL 无法创建 %s\n", OTA_MISC_DEV);
        return;
    }

    if (sizeof(au8_pre) != (size_t)write(s32_fd, au8_pre, sizeof(au8_pre)))
    {
        printf("  FATAL 写前置区失败\n");
        (void)close(s32_fd);
        return;
    }
    if (sizeof(st_ab) != (size_t)write(s32_fd, &st_ab, sizeof(st_ab)))
    {
        printf("  FATAL 写元数据失败\n");
        (void)close(s32_fd);
        return;
    }
    (void)close(s32_fd);

    return;
}

static void test_reuse_local_pkg(void)
{
    const uint64_t u64_size = 256u * 1024u;
    char  ac_new[256];
    char  ac_prev[256];
    char  ac_pkg[256];
    /* ★ 2048 而不是 1024：命令里要拼 4 个完整路径（其中 OTA_TEST_PRIV_KEY
     *   来自编译宏，可能很长），1024 会被 GCC 判定"可能截断"而报错
     *   （-Werror=format-truncation）。*/
    char  ac_cmd[2048];
    char  ac_body[512];
    char  ac_sig[512];
    int32_t s32_ret;

    printf("\n--- ⑨ ★★ 本地完整包复用（不重下）---\n");

    cleanup();

    /* ★ 前置条件：运行中版本必须可读。
     *
     *   The diff path decides "needs upgrade?" by comparing the server's
     *   version against the RUNNING version (not the standby one -- comparing
     *   against the standby made the device re-upgrade on every boot). Without
     *   this file the decision cannot be made, the call falls back to the full
     *   path, and the reuse logic this test exists for is never reached.
     *
     *   cleanup() wipes T_DIR, so the file has to be re-created here even
     *   though an earlier test wrote it. */
    {
        FILE *pst_ver = fopen(OTA_CUR_VER_PATH, "w");

        CHECK(NULL != pst_ver, "写运行中版本文件应成功");
        if (NULL != pst_ver)
        {
            (void)fputs("1.0.0\n", pst_ver);
            (void)fclose(pst_ver);
        }
    }

    (void)snprintf(ac_new, sizeof(ac_new), "%s/reuse_new.img", T_DIR);
    (void)snprintf(ac_prev, sizeof(ac_prev), "%s/reuse_prev.img", T_DIR);
    (void)snprintf(ac_pkg, sizeof(ac_pkg), "%s/reuse_pkg.bin", T_DIR);
    (void)snprintf(ac_body, sizeof(ac_body), "%s.body", ac_pkg);
    (void)snprintf(ac_sig, sizeof(ac_sig), "%s.sig", ac_pkg);

    /* ---- 造一个【已签名】的差分包，放到持久目录（= OTA_DIFF_PKG_PATH）---- */
    CHECK(0 == write_random_file(ac_new, u64_size, 55u), "造 new 失败");
    CHECK(0 == make_prev_version(ac_new, ac_prev, u64_size / 2u, 2048u),
          "造 prev 失败");

    CHECK(0 == make_diff_pkg(ac_prev, ac_prev, ac_new, ac_new, ac_pkg),
          "造差分包失败");

    /* 追加签名（用仓库私钥 —— 与内置公钥配对）*/
    {
        /* ① 复制成 body（原包无签名区，整个文件都是 body）*/
        (void)snprintf(ac_cmd, sizeof(ac_cmd),
                       "cp %s %s 2>/dev/null", ac_pkg, ac_body);
        CHECK(0 == system(ac_cmd), "复制 body 失败");

        /* ② openssl 签 body */
        (void)snprintf(ac_cmd, sizeof(ac_cmd),
                       "openssl dgst -sha256 -sign %s -out %s %s 2>/dev/null",
                       OTA_TEST_PRIV_KEY, ac_sig, ac_body);
        CHECK(0 == system(ac_cmd), "签名失败（需要 openssl 与私钥）");

        /* ③ 组装 [body][sig_size=256 LE][sig] 写到持久目录 */
        (void)snprintf(ac_cmd, sizeof(ac_cmd),
                       "printf '\\000\\001\\000\\000' >> %s 2>/dev/null",
                       ac_body);
        CHECK(0 == system(ac_cmd), "追加 sig_size 失败");

        (void)snprintf(ac_cmd, sizeof(ac_cmd),
                       "cat %s >> %s 2>/dev/null && mv %s %s",
                       ac_sig, ac_body, ac_body, T_PKG_PATH);
        CHECK(0 == system(ac_cmd), "组装签名包失败");

        (void)unlink(ac_sig);
    }

    /* ★ 前置条件：这个包必须能通过验签 —— 否则本测试毫无意义 */
    CHECK(OTA_VERIFY_OK == ota_verify_pkg(T_PKG_PATH),
          "★★ 前置条件失败：造出的包没通过验签，测试前提不成立");

    /* ---- 造一个"半截包"做对照：它必须**不能**通过验签 ---- */
    {
        char       ac_trunc[512];
        uint64_t   u64_pkg_sz = file_size_of(T_PKG_PATH);

        (void)snprintf(ac_trunc, sizeof(ac_trunc), "%s.trunc", T_DIR);
        (void)snprintf(ac_cmd, sizeof(ac_cmd),
                       "head -c %llu %s > %s 2>/dev/null",
                       (unsigned long long)(u64_pkg_sz / 2u),
                       T_PKG_PATH, ac_trunc);
        CHECK(0 == system(ac_cmd), "造半截包失败");
        CHECK(OTA_VERIFY_OK != ota_verify_pkg(ac_trunc),
              "★★ 半截包必须验签失败（否则\"用验签判完整性\"这个判据不成立）");
        (void)unlink(ac_trunc);
    }

    /* ---- ★★ 核心断言：服务器不可达，但本地包完整 → 不应去下载 ----
     *
     * ⚠️ 不能用返回值区分！两种情况都返回 NEED_FULL：
     *    · 复用了本地包 → 还原时 MD5 不符（包是"自己对自己的补丁"）
     *                    → NEED_FULL
     *    · 没复用、去下载 → 服务器不可达 → 下载失败 → NEED_FULL
     *   我第一版用返回值断言，结果**把实现改成"永不复用"测试依然全绿**
     *   —— 典型的"测了但没测到"。
     *
     * ★ 改用**日志内容**做判据：日志是行为的直接证据，
     *   而且它区分"下载失败"与"本地复用"这两条互斥路径。
     *   日志由 ota_state_log 写到 OTA_LOG_FILE（本测试覆盖成
     *   /tmp/ut_ota_diff/last_ota.log）。*/
    ota_state_clear();      /* 清掉旧日志的干扰：clear 会写一条 */
    (void)remove(T_LOG_PATH);

    /* ★ 必须先造好 misc：流程第④步会 ota_slot_probe()，
     *   不合法就会在那里提前 NEED_FULL，走不到下载判断。*/
    make_misc_min(OTA_SLOT_A);

    /* ★ 当前运行版本已在函数开头写好（1.0.0）；它就是差分的 base 版本，
     *   不需要任何额外的 standby 记录。*/

    /* ★★ 必须用**可达**的测试服务器（它返回 9.9.9）。
     *
     *   我第一版传了不可达地址 127.0.0.1:1，结果流程在
     *   **第①步"查最新版本"**就失败了，根本走不到下载判断 ——
     *   日志里只有"查最新版本失败"，测不到本用例要测的东西。
     *
     *   ⚠️ 这个服务器**只提供版本号接口**，不提供 /ota/diff。
     *      所以若实现真的去下载，会拿到 404 或连接失败 →
     *      日志出现"下载失败"。这正是我们要区分的两条路径。*/
    if (g_s32_srv_pid <= 0)
    {
        printf("  SKIP 版本服务器未起（无法测到该分支）\n");
        cleanup();
        return;
    }

    {
        char ac_srv[64];

        (void)snprintf(ac_srv, sizeof(ac_srv), "http://127.0.0.1:%u",
                       (unsigned)OTA_DIFF_TEST_SRV_PORT);
        s32_ret = ota_diff_upgrade(ac_srv, 0);
        printf("  （返回 %d）\n", s32_ret);
    }

    /* ★★ 决定性判据：日志里必须出现"本地已有完整包"，
     *    且**不能**出现"下载失败"。*/
    {
        FILE *pst_log = fopen(T_LOG_PATH, "r");
        char  ac_buf[8192];
        size_t st_got = 0u;
        int32_t b_reused = 0;
        int32_t b_dl_fail = 0;
        int32_t b_base_current = 0;

        if (NULL != pst_log)
        {
            st_got = fread(ac_buf, 1u, sizeof(ac_buf) - 1u, pst_log);
            (void)fclose(pst_log);
            ac_buf[st_got] = '\0';

            /* ★ 匹配的是 ota_diff.c 里的英文日志，改日志措辞必须同步这里 */
            if (NULL != strstr(ac_buf, "local package is already complete"))
            {
                b_reused = 1;
            }
            if (NULL != strstr(ac_buf, "download failed"))
            {
                b_dl_fail = 1;
            }

            /* ★★ ⑥ 差分 base 必须取【当前运行槽】：
             *    日志里要出现 "(base=1.0.0, slot a)" —— 1.0.0 是 fw_version
             *    的内容，a 是 misc 里记的当前槽。
             *    若有人把 base 改回备槽，这里会变成 b 或别的版本号 → 立即失败。*/
            if (NULL != strstr(ac_buf, "base=1.0.0, slot a"))
            {
                b_base_current = 1;
            }
        }

        CHECK(1 == b_base_current,
              "★★ base 必须取当前运行槽（日志应有 \"base=1.0.0, slot a\"）"
              " —— 日志内容：%.400s", ac_buf);

        CHECK(1 == b_reused,
              "★★ 应走本地复用（日志里应有\"local package is already"
              " complete\"） —— 日志内容：%.400s", ac_buf);
        CHECK(0 == b_dl_fail,
              "★★ 不应尝试下载（服务器不可达，日志里不该有\"download"
              " failed\"） —— 说明没用本地包");
    }

    /* 返回值仍需在合理范围内（不是崩了）*/
    CHECK(OTA_DIFF_NEED_FULL == s32_ret || OTA_DIFF_ERR_VERIFY == s32_ret ||
          OTA_DIFF_ERR_RESTORE == s32_ret,
          "不可达服务器 + 本地完整包：应在还原阶段失败（而非崩），实得 %d",
          s32_ret);

    /* ---- 清理 ---- */
    (void)remove(T_PKG_PATH);
    (void)remove(T_DL_STATE);
    cleanup();
    return;
}

static void test_commit_standby(void)
{
    char ac_buf[OTA_VER_LEN];
    FILE *pst_file;

    printf("\n--- ⑦ ★★ 差分 base = 当前运行版本（已废 standby_ver）---\n");

    cleanup();

    /* ★★ 旧设计靠一个 standby_ver 文件记“下次差分的 base 版本”。
     *   现在 base 版本 = /etc/fw_version，它就在正在运行的 squashfs 里，
     *   与 base 字节天生一致 —— 不需要也不应该再维护一份副本。
     *
     *   本用例锁住两件事：
     *     ① 不依赖任何额外文件：只要 fw_version 可读，base 版本就有；
     *     ② 读到的值就是 fw_version 本身（不做任何推断/转换）。*/

    /* ---- ① 没有版本文件时读不到（差分只能回落全量）---- */
    CHECK(-1 == ota_version_get_current(ac_buf, sizeof(ac_buf)),
          "★ 无版本文件时应返回 -1（不能编造版本号）");

    /* ---- ② 有版本文件时，读到的就是它 ---- */
    pst_file = fopen(OTA_CUR_VER_PATH, "w");
    CHECK(NULL != pst_file, "写当前版本文件应成功");
    if (NULL != pst_file)
    {
        (void)fputs("1.0.0\n", pst_file);
        (void)fclose(pst_file);
    }

    CHECK(0 == ota_version_get_current(ac_buf, sizeof(ac_buf)),
          "有版本文件时应能读回");
    CHECK(0 == strcmp(ac_buf, "1.0.0"),
          "★★ base 版本必须就是当前运行版本 1.0.0，实得 \"%s\"", ac_buf);

    /* ---- ③ 关键反例：base 不能是服务端“最新版本” ----
     *   若实现把 ac_latest 当 base 上报，这里会得到 9.9.9。*/
    CHECK(0 != strcmp(ac_buf, "9.9.9"),
          "★★ 绝不能把“服务端最新版本”当成 base（那会让补丁按错 base 生成）");

    /* ---- ④ 带 \r\n 的版本文件要被去尾 ----
     *   否则拼进 URL 会变成 "/ota/diff?from=1.0.2%0D" → 服务端查不到。*/
    pst_file = fopen(OTA_CUR_VER_PATH, "wb");
    if (NULL != pst_file)
    {
        (void)fputs("1.0.2\r\n", pst_file);
        (void)fclose(pst_file);
    }
    CHECK(0 == ota_version_get_current(ac_buf, sizeof(ac_buf)),
          "读回带 \\r\\n 的版本应成功");
    CHECK(0 == strcmp(ac_buf, "1.0.2"),
          "★★ 应去掉 \\r\\n（否则拼 URL 会带上 %%0D），实得 \"%s\"", ac_buf);

    /* ---- ⑤ 反向断言：整个模块不再产出 standby_ver ----
     *   旧设计会把这个文件写到 OTA_DIR 下。base 改读 fw_version 之后，
     *   任何"又把它写回来"的改动都应该在这里被拦下。*/
    {
        char ac_path[512];

        (void)snprintf(ac_path, sizeof(ac_path), "%s/standby_ver", T_DIR);
        CHECK(0 == file_exists(ac_path),
              "★ 不应产出 standby_ver（base 已改为读 /etc/fw_version）");
    }

    cleanup();
    return;
}

/* ================================================================ */

int main(void)
{
    (void)setvbuf(stdout, NULL, _IONBF, 0);

    printf("================================================\n");
    printf("  ota_diff 单测\n");
    printf("  fw_version = %s（= 差分 base 版本）\n", OTA_CUR_VER_PATH);
    printf("================================================\n");

    if (0 != mkdir(T_DIR, 0755))
    {
        /* 已存在则忽略 */
    }

    /* ★ 起一个"能返回版本号"的本地服务端。
     *   没有它，"无当前版本→回落全量"这类测试会因为
     *   "查最新版本"先失败而**永远走不到**目标分支（我实际踩过）。*/
    if (0 != start_ver_server("9.9.9"))
    {
        printf("\n  ⚠️ 测试服务端未起来 → 部分断言会 SKIP\n");
        printf("     （需要 python3 与 tools/ota_test_http_srv.py）\n");
    }
    else
    {
        printf("  （测试服务端已就绪，端口 %u）\n",
               (unsigned)OTA_DIFF_TEST_SRV_PORT);
    }

    if (0 == have_bsdiff())
    {
        printf("\n  ⚠️ 未找到 bsdiff → 跳过需要它的测试（③）\n");
        printf("     ★ 安装：sudo apt install bsdiff\n");
        test_ver_cmp();
        test_version_files();
    }
    else
    {
        test_ver_cmp();
        test_version_files();
        test_selftest();
        test_uboot_diff();      /* ★ ⑧ U-Boot 差分还原 */
        test_reuse_local_pkg(); /* ★ ⑨ 本地包复用 */
    }

    test_need_full_when_no_current_version();
    test_need_full_when_server_down();
    test_up_to_date();
    test_commit_standby();      /* ★ ⑦ base = 当前运行版本 */

    stop_ver_server();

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
