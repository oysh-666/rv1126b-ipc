/* ============================================================================
 * test_bspatch.c —— bsdiff 差分还原单测
 * ============================================================================
 *
 * ★★ 本测试的核心策略：**用真实 `bsdiff` CLI 生成补丁**，而不是手工造。
 *
 *   为什么必须这样：
 *   BSDIFF40 的补丁里有 bzip2 流、有符号 int64、有"往回跳"的负偏移 ——
 *   手工造一个"格式正确"的补丁几乎不可能，而且手工造的补丁
 *   只能验证"我理解的格式"，不能验证"真实 bsdiff 的格式"。
 *   一旦两者有偏差（比如那个非标准的符号位布局），
 *   手工测试会通过而**现场必然失败**。
 *
 *   → 用真 bsdiff 生成、用 bspatch 还原、**逐字节比对**。
 *     这是唯一能证明"我们与上游工具链兼容"的方法。
 *
 * ★ 覆盖的关键点：
 *   ① 小文件（走单次读路径）
 *   ② ★ 大文件（> 256KB 输出缓冲，强制走多次循环 —— 缓冲边界 bug 高发区）
 *   ③ ★ 内容"有插入/删除"（bsdiff 会产生**负 z**，即旧文件往回跳）
 *        —— 这是最容易写错的地方（符号位解析错会必然失败）
 *   ④ 空旧文件 / 旧文件全同（极端但合法）
 *   ⑤ 补丁损坏（magic 错、截断）→ 必须拒绝
 *   ⑥ 还原失败时不留半成品
 *
 * ★ 编译运行见 tools/run_unit_tests.sh 的 bspatch_test 条目。
 *   需要 -lbz2（bzip2）。
 * ============================================================================
 */

#include "bspatch.h"
#include "lib/log/cam_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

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

#define T_DIR       "/tmp/ut_bspatch"
#define F_OLD       T_DIR "/old.bin"
#define F_NEW       T_DIR "/new.bin"
#define F_PATCH     T_DIR "/patch.bin"
#define F_GOT       T_DIR "/got.bin"

/* ============================ 工具 ============================ */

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
 * @brief   写一个"确定但像随机"的文件
 * @param   u64_size   字节数
 * @param   u8_seed    变化种子
 */
static int32_t write_pseudo_file(const char *str_path, uint64_t u64_size,
                                 uint8_t u8_seed)
{
    FILE    *pst_file = fopen(str_path, "wb");
    uint8_t  au8_buf[8192];
    uint64_t u64_left = u64_size;
    uint64_t u64_off = 0u;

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
            uint64_t u64_pos = u64_off + st_i;

            au8_buf[st_i] = (uint8_t)(((u64_pos * 31u) ^ (u64_pos >> 7))
                                      + u8_seed + (u64_pos >> 3));
        }

        if (st_now != fwrite(au8_buf, 1u, st_now, pst_file))
        {
            (void)fclose(pst_file);
            return -1;
        }

        u64_off += st_now;
        u64_left -= st_now;
    }

    (void)fclose(pst_file);
    return 0;
}

/**
 * @brief   读文件到内存
 */
static uint8_t *read_all(const char *str_path, uint64_t *pu64_size)
{
    FILE    *pst_file = fopen(str_path, "rb");
    uint64_t u64_size;
    uint8_t *pu8_buf;

    if (NULL == pst_file)
    {
        return NULL;
    }

    (void)fseek(pst_file, 0, SEEK_END);
    u64_size = (uint64_t)ftell(pst_file);
    (void)fseek(pst_file, 0, SEEK_SET);

    pu8_buf = (uint8_t *)malloc((u64_size > 0u) ? (size_t)u64_size : 1u);
    if (NULL == pu8_buf)
    {
        (void)fclose(pst_file);
        return NULL;
    }

    if ((u64_size > 0u) &&
        (u64_size != fread(pu8_buf, 1u, (size_t)u64_size, pst_file)))
    {
        free(pu8_buf);
        (void)fclose(pst_file);
        return NULL;
    }
    (void)fclose(pst_file);

    *pu64_size = u64_size;
    return pu8_buf;
}

/**
 * @brief   逐字节比对两个文件
 * @return  1 相同；0 不同（并打印首个差异位置）
 */
static int32_t files_identical(const char *str_a, const char *str_b)
{
    uint64_t u64_a = 0u;
    uint64_t u64_b = 0u;
    uint8_t *pu8_a = read_all(str_a, &u64_a);
    uint8_t *pu8_b = read_all(str_b, &u64_b);
    int32_t  s32_same = 1;

    if ((NULL == pu8_a) || (NULL == pu8_b))
    {
        free(pu8_a);
        free(pu8_b);
        return 0;
    }

    if (u64_a != u64_b)
    {
        printf("  （大小不同：%llu vs %llu）\n",
               (unsigned long long)u64_a, (unsigned long long)u64_b);
        s32_same = 0;
    }
    else if (0 != memcmp(pu8_a, pu8_b, (size_t)u64_a))
    {
        uint64_t u64_i;

        for (u64_i = 0u; u64_i < u64_a; u64_i++)
        {
            if (pu8_a[u64_i] != pu8_b[u64_i])
            {
                printf("  （首个差异在偏移 %llu：0x%02X vs 0x%02X）\n",
                       (unsigned long long)u64_i,
                       pu8_a[u64_i], pu8_b[u64_i]);
                break;
            }
        }
        s32_same = 0;
    }

    free(pu8_a);
    free(pu8_b);

    return s32_same;
}

/**
 * @brief   跑 bsdiff 生成补丁
 * @return  0 成功；-1 失败（bsdiff 不可用或执行失败）
 */
static int32_t make_patch(const char *str_old, const char *str_new,
                          const char *str_patch)
{
    char ac_cmd[512];
    int32_t s32_n;

    s32_n = snprintf(ac_cmd, sizeof(ac_cmd),
                     "bsdiff %s %s %s 2>/dev/null",
                     str_old, str_new, str_patch);
    if ((s32_n < 0) || ((size_t)s32_n >= sizeof(ac_cmd)))
    {
        return -1;
    }

    return (0 == system(ac_cmd)) ? 0 : -1;
}

static int32_t have_bsdiff(void)
{
    return (0 == system("command -v bsdiff >/dev/null 2>&1")) ? 1 : 0;
}

/* ================================================================
 * ① 基本还原（小文件）
 * ================================================================ */

static void test_small(void)
{
    printf("\n--- ① 小文件还原 ---\n");

    /* 旧 4KB，新 6KB（有增有改）*/
    CHECK(0 == write_pseudo_file(F_OLD, 4096u, 1u), "写 old 失败");
    CHECK(0 == write_pseudo_file(F_NEW, 6144u, 2u), "写 new 失败");
    CHECK(0 == make_patch(F_OLD, F_NEW, F_PATCH), "bsdiff 失败");

    {
        uint64_t u64_new_size = 0u;

        CHECK(0 == bspatch_check(F_PATCH), "补丁头应合法");
        CHECK(0 == bspatch_new_size(F_PATCH, &u64_new_size),
              "读新文件大小应成功");
        CHECK(6144u == u64_new_size,
              "补丁声明的新大小 = %llu，期望 6144",
              (unsigned long long)u64_new_size);
    }

    CHECK(0 == bspatch_file(F_OLD, F_GOT, F_PATCH), "还原应成功");
    CHECK(6144u == file_size_of(F_GOT),
          "还原结果大小 = %llu，期望 6144",
          (unsigned long long)file_size_of(F_GOT));
    CHECK(1 == files_identical(F_NEW, F_GOT),
          "★ 还原结果必须与目标文件逐字节一致");

    return;
}

/* ================================================================
 * ② ★ 大文件（跨 256KB 输出缓冲，强制多次循环）
 * ================================================================ */

static void test_large(void)
{
    printf("\n--- ② 大文件（跨输出缓冲）---\n");

    /* ★ 3MB：约 12 个 256KB 缓冲，强制走多次分块循环。
     *   缓冲边界的 bug（比如 st_out_used 没清零、
     *   或者分块时 old_pos 没跟着推进）只在这种规模下才暴露。*/
    CHECK(0 == write_pseudo_file(F_OLD, 3u * 1024u * 1024u, 3u),
          "写大 old 失败");
    CHECK(0 == write_pseudo_file(F_NEW, 3u * 1024u * 1024u + 100000u, 4u),
          "写大 new 失败");
    CHECK(0 == make_patch(F_OLD, F_NEW, F_PATCH), "bsdiff 失败");

    {
        /* 顺便验证补丁确实"小"（说明 bsdiff 真的在复用旧数据）*/
        printf("  （旧 %llu / 新 %llu / 补丁 %llu 字节）\n",
               (unsigned long long)file_size_of(F_OLD),
               (unsigned long long)file_size_of(F_NEW),
               (unsigned long long)file_size_of(F_PATCH));
    }

    CHECK(0 == bspatch_file(F_OLD, F_GOT, F_PATCH), "大文件还原应成功");
    CHECK(file_size_of(F_NEW) == file_size_of(F_GOT),
          "还原结果大小 = %llu，期望 %llu",
          (unsigned long long)file_size_of(F_GOT),
          (unsigned long long)file_size_of(F_NEW));
    CHECK(1 == files_identical(F_NEW, F_GOT),
          "★ 大文件还原结果必须逐字节一致（跨缓冲边界）");

    return;
}

/* ================================================================
 * ③ ★★ 触发"负 z"的场景（旧文件往回跳）
 *
 *   这是 bsdiff 相对复杂的部分，也是符号位解析写错时【必然】失败的场景。
 *   构造方法：让新文件 = 旧文件的一部分 + 前面内容的重复
 *   （bsdiff 会为重复片段产生 z<0 的"往回跳"指令）。
 * ================================================================ */

static void test_negative_z(void)
{
    printf("\n--- ③ ★ 负偏移（旧文件往回跳）---\n");

    /* 构造：新文件 = 旧文件的 [0, 100000) + 旧文件的 [0, 100000) 再来一遍
     *   → 后半段必须"跳回文件开头"去取数据 → bsdiff 产生 z < 0 */
    {
        FILE    *pst_old = fopen(F_OLD, "wb");
        FILE    *pst_new = fopen(F_NEW, "wb");
        uint8_t *pu8_seg = (uint8_t *)malloc(100000u);
        uint32_t u32_i;

        CHECK((NULL != pst_old) && (NULL != pst_new) && (NULL != pu8_seg),
              "创建文件失败");

        if ((NULL != pst_old) && (NULL != pst_new) && (NULL != pu8_seg))
        {
            for (u32_i = 0u; u32_i < 100000u; u32_i++)
            {
                /* 用一段"低熵但有结构"的数据：bsdiff 才容易找到重复匹配 */
                pu8_seg[u32_i] = (uint8_t)((u32_i / 100u) & 0xFFu);
            }

            /* 旧 = seg（10 万字节）*/
            (void)fwrite(pu8_seg, 1u, 100000u, pst_old);

            /* 新 = seg + seg（重复一遍 → 必须往回跳）*/
            (void)fwrite(pu8_seg, 1u, 100000u, pst_new);
            (void)fwrite(pu8_seg, 1u, 100000u, pst_new);
        }

        if (NULL != pst_old) { (void)fclose(pst_old); }
        if (NULL != pst_new) { (void)fclose(pst_new); }
        free(pu8_seg);
    }

    CHECK(0 == make_patch(F_OLD, F_NEW, F_PATCH), "bsdiff 失败");

    /* ★ 验证补丁确实含负 z —— 否则这个测试没测到想测的东西。
     *   做法：补丁应该远小于新文件（说明大量复用了旧数据）。
     *   若补丁 ≈ 新文件大小，说明 bsdiff 没找到匹配（数据太随机），
     *   那样就绕过了 z<0 的路径 → 测试形同虚设。*/
    {
        uint64_t u64_patch = file_size_of(F_PATCH);
        uint64_t u64_new = file_size_of(F_NEW);

        printf("  （新 %llu / 补丁 %llu 字节，压缩比 %.1f%%）\n",
               (unsigned long long)u64_new, (unsigned long long)u64_patch,
               (u64_new > 0u) ? (100.0 * (double)u64_patch / (double)u64_new)
                              : 0.0);

        CHECK(u64_patch < (u64_new / 2u),
              "★ 补丁应远小于新文件（%llu < %llu/2）——"
              "否则说明没走到「复用旧数据」（负 z）的路径",
              (unsigned long long)u64_patch, (unsigned long long)u64_new);
    }

    CHECK(0 == bspatch_file(F_OLD, F_GOT, F_PATCH), "还原应成功");
    CHECK(1 == files_identical(F_NEW, F_GOT),
          "★★ 含负偏移的补丁必须正确还原"
          "（符号位解析错会在这里必然失败）");

    return;
}

/* ================================================================
 * ④ 极端但合法的情况
 * ================================================================ */

static void test_edge_cases(void)
{
    printf("\n--- ④ 极端情况 ---\n");

    /* ---- 4a. 新文件比旧文件小很多（大量删除）---- */
    CHECK(0 == write_pseudo_file(F_OLD, 500000u, 5u), "写 old 失败");
    CHECK(0 == write_pseudo_file(F_NEW, 1000u, 6u), "写 new 失败");
    CHECK(0 == make_patch(F_OLD, F_NEW, F_PATCH), "bsdiff 失败");
    CHECK(0 == bspatch_file(F_OLD, F_GOT, F_PATCH), "还原应成功");
    CHECK(1 == files_identical(F_NEW, F_GOT),
          "新文件远小于旧文件时应正确还原（大量删除）");

    /* ---- 4b. 旧文件只有 1 字节 ---- */
    CHECK(0 == write_pseudo_file(F_OLD, 1u, 7u), "写 old 失败");
    CHECK(0 == write_pseudo_file(F_NEW, 100u, 8u), "写 new 失败");
    CHECK(0 == make_patch(F_OLD, F_NEW, F_PATCH), "bsdiff 失败");
    CHECK(0 == bspatch_file(F_OLD, F_GOT, F_PATCH), "1 字节旧文件应能还原");
    CHECK(1 == files_identical(F_NEW, F_GOT), "1 字节旧文件结果应一致");

    /* ---- 4c. 新旧完全相同（补丁几乎为空）---- */
    CHECK(0 == write_pseudo_file(F_OLD, 200000u, 9u), "写 old 失败");
    {
        /* 直接复制成 new */
        uint8_t *pu8_data = NULL;
        uint64_t u64_size = 0u;
        FILE    *pst_out;

        pu8_data = read_all(F_OLD, &u64_size);
        CHECK(NULL != pu8_data, "读 old 失败");
        if (NULL != pu8_data)
        {
            pst_out = fopen(F_NEW, "wb");
            if (NULL != pst_out)
            {
                (void)fwrite(pu8_data, 1u, (size_t)u64_size, pst_out);
                (void)fclose(pst_out);
            }
            free(pu8_data);
        }
    }
    CHECK(0 == make_patch(F_OLD, F_NEW, F_PATCH), "bsdiff 失败");
    CHECK(0 == bspatch_file(F_OLD, F_GOT, F_PATCH), "相同文件应能还原");
    CHECK(1 == files_identical(F_NEW, F_GOT), "相同文件结果应一致");

    return;
}

/* ================================================================
 * ⑤ 损坏的补丁必须被拒
 * ================================================================ */

static void test_corrupt_patch(void)
{
    printf("\n--- ⑤ 损坏补丁必须被拒 ---\n");

    CHECK(0 == write_pseudo_file(F_OLD, 50000u, 10u), "写 old 失败");
    CHECK(0 == write_pseudo_file(F_NEW, 60000u, 11u), "写 new 失败");
    CHECK(0 == make_patch(F_OLD, F_NEW, F_PATCH), "bsdiff 失败");

    /* ---- 5a. magic 错 ---- */
    {
        FILE *pst_file = fopen(F_PATCH, "r+b");

        if (NULL != pst_file)
        {
            (void)fputc('X', pst_file);     /* 破坏首字节 */
            (void)fclose(pst_file);
        }
    }
    CHECK(-1 == bspatch_check(F_PATCH), "坏 magic 应被 bspatch_check 拒绝");
    CHECK(-1 == bspatch_file(F_OLD, F_GOT, F_PATCH),
          "坏 magic 应被 bspatch_file 拒绝");

    /* ★ 关于"不留半成品"的断言要分情况说清（我第一版写错了）：
     *
     *   · magic 检查发生在**创建输出文件之前** —— 所以此时
     *     F_GOT 根本不该被创建。但要断言"不存在"，必须先确保
     *     它原本不存在（上一轮测试会留下它）。
     *   · 真正需要"删掉半成品"的是**写到一半才失败**的情况
     *     （补丁在 diff 流中途损坏）。那种情况才需要 unlink 清理。
     *
     *   → 这里分两步测：
     *     ① 先删掉 F_GOT，验证"magic 错时不会创建文件"
     *     ② 另造一个"中途损坏"的补丁，验证"失败后不留半成品"*/
    (void)remove(F_GOT);
    CHECK(0u == file_size_of(F_GOT),
          "magic 错时不应创建输出文件");

    /* ---- 5a-2. 中途损坏：补丁正文被改（能通过头检查，但解压会失败）----
     *   构造方法：保留合法头，破坏后面的数据区。
     *   → 这样会走到"创建了 F_GOT 并写了一些数据后失败"的路径，
     *     考验失败清理逻辑。*/
    CHECK(0 == make_patch(F_OLD, F_NEW, F_PATCH), "重新生成补丁失败");
    {
        uint64_t u64_size = file_size_of(F_PATCH);

        if (u64_size > 100u)
        {
            FILE *pst_file = fopen(F_PATCH, "r+b");

            if (NULL != pst_file)
            {
                /* 篡改中间偏后的一字节（在 control/diff 数据区里）*/
                (void)fseek(pst_file, (long)(u64_size / 2u), SEEK_SET);
                {
                    int32_t s32_val = fgetc(pst_file);

                    if (EOF != s32_val)
                    {
                        (void)fseek(pst_file, (long)(u64_size / 2u), SEEK_SET);
                        (void)fputc((s32_val ^ 0xFF) & 0xFF, pst_file);
                    }
                }
                (void)fclose(pst_file);
            }
        }
    }
    (void)remove(F_GOT);
    {
        int32_t s32_ret = bspatch_file(F_OLD, F_GOT, F_PATCH);

        CHECK(-1 == s32_ret, "正文被篡改的补丁应还原失败，实得 %d", s32_ret);
        CHECK(0u == file_size_of(F_GOT),
              "★ 中途失败的还原必须删掉半成品"
              "（留着会被误当成功，且占 /tmp 空间）");
    }

    /* ---- 5b. 截断的补丁（只留前 20 字节）---- */
    CHECK(0 == make_patch(F_OLD, F_NEW, F_PATCH), "重新生成补丁失败");
    {
        FILE *pst_in = fopen(F_PATCH, "rb");
        FILE *pst_out;

        if (NULL != pst_in)
        {
            uint8_t au8_buf[20];
            size_t st_got = fread(au8_buf, 1u, sizeof(au8_buf), pst_in);

            (void)fclose(pst_in);

            pst_out = fopen(F_PATCH, "wb");
            if (NULL != pst_out)
            {
                (void)fwrite(au8_buf, 1u, st_got, pst_out);
                (void)fclose(pst_out);
            }
        }
    }
    CHECK(-1 == bspatch_check(F_PATCH),
          "★ 截断的补丁应被拒（下载不完整是最常见的现场故障）");

    /* ---- 5c. 补丁不存在 ---- */
    CHECK(-1 == bspatch_check("/tmp/ut_bspatch_no_such_patch.bin"),
          "不存在的补丁应被拒");
    CHECK(-1 == bspatch_file(F_OLD, F_GOT,
                             "/tmp/ut_bspatch_no_such_patch.bin"),
          "不存在的补丁应被拒");

    /* ---- 5d. 旧文件不存在 ---- */
    CHECK(0 == make_patch(F_OLD, F_NEW, F_PATCH), "重新生成补丁失败");
    CHECK(-1 == bspatch_file("/tmp/ut_bspatch_no_such_old.bin", F_GOT, F_PATCH),
          "不存在的旧文件应被拒");

    /* ---- 5e. 参数校验 ---- */
    CHECK(-1 == bspatch_file(NULL, F_GOT, F_PATCH), "old=NULL 应被拒");
    CHECK(-1 == bspatch_file(F_OLD, NULL, F_PATCH), "new=NULL 应被拒");
    CHECK(-1 == bspatch_file(F_OLD, F_GOT, NULL), "patch=NULL 应被拒");
    CHECK(-1 == bspatch_new_size(F_PATCH, NULL), "out=NULL 应被拒");

    return;
}

/* ================================================================
 * ⑥ ★ 用「真实镜像」规模的数据验证（模拟 OTA 实际场景）
 * ================================================================ */

static void test_realistic_scale(void)
{
    printf("\n--- ⑥ 真实规模（~14MB，模拟 rootfs）---\n");

    /* ★ 为什么值得单独测：OTA 里的镜像就是 14~17MB。
     *   这个规模下：分块循环要走 ~60 次、旧文件 seek 会很频繁。
     *   小规模测试通过不代表这个规模也通过。
     *   （时间上：bsdiff 14MB 要几秒，可接受。）*/

    CHECK(0 == write_pseudo_file(F_OLD, 14u * 1024u * 1024u, 12u),
          "写 14MB old 失败");

    /* 新文件：前半相同 + 中间改一点 + 尾部追加（模拟真实的镜像演进：
     * 大部分内容不变，只有局部差异）*/
    {
        uint8_t *pu8_old = NULL;
        uint64_t u64_size = 0u;
        FILE    *pst_new;

        pu8_old = read_all(F_OLD, &u64_size);
        CHECK(NULL != pu8_old, "读 14MB old 失败");

        if (NULL != pu8_old)
        {
            uint32_t u32_i;

            /* 改中间 1KB */
            for (u32_i = 7u * 1024u * 1024u;
                 (u32_i < (7u * 1024u * 1024u + 1024u)) &&
                 (u32_i < (uint32_t)u64_size);
                 u32_i++)
            {
                pu8_old[u32_i] ^= 0xFFu;
            }

            pst_new = fopen(F_NEW, "wb");
            if (NULL != pst_new)
            {
                (void)fwrite(pu8_old, 1u, (size_t)u64_size, pst_new);
                /* 尾部追加 64KB 新内容 */
                for (u32_i = 0u; u32_i < 65536u; u32_i++)
                {
                    (void)fputc((int32_t)(u32_i & 0xFFu), pst_new);
                }
                (void)fclose(pst_new);
            }
            free(pu8_old);
        }
    }

    CHECK(0 == make_patch(F_OLD, F_NEW, F_PATCH), "bsdiff 14MB 失败");

    {
        uint64_t u64_patch = file_size_of(F_PATCH);

        printf("  （旧 14MB / 新 %llu / 补丁 %llu 字节 = %.2f%%）\n",
               (unsigned long long)file_size_of(F_NEW),
               (unsigned long long)u64_patch,
               (100.0 * (double)u64_patch /
                (double)file_size_of(F_NEW)));

        /* ★ 这是差分升级的"价值证明"：补丁应该只有新文件的百分之几。
         *   旧项目实测：42.7MB → 7.7MB（省 84%）。
         *   这里的数据是合成的（伪随机），压缩比不如真实镜像，
         *   所以放宽到 50%。*/
        CHECK(u64_patch < (file_size_of(F_NEW) / 2u),
              "★ 14MB 规模的补丁应远小于新文件（差分升级的价值所在）");
    }

    CHECK(0 == bspatch_file(F_OLD, F_GOT, F_PATCH), "14MB 还原应成功");
    CHECK(1 == files_identical(F_NEW, F_GOT),
          "★★ 14MB 规模必须逐字节一致（OTA 的真实工作点）");

    return;
}

/* ================================================================ */

int main(void)
{
    /* ★ 关掉 stdout 缓冲：崩溃/超时也能看到进度 */
    (void)setvbuf(stdout, NULL, _IONBF, 0);

    printf("================================================\n");
    printf("  bspatch 单测\n");
    printf("================================================\n");

    (void)mkdir(T_DIR, 0755);

    if (0 == have_bsdiff())
    {
        printf("\n  ⚠️ 未找到 bsdiff 命令 → 跳过全部测试\n");
        printf("     安装：sudo apt install bsdiff\n");
        printf("     ★ 本测试**必须**用真实 bsdiff 生成补丁，\n");
        printf("       手工造补丁无法验证与上游工具链的兼容性。\n");
        return 0;       /* 不算失败（环境缺依赖）*/
    }

    test_small();
    test_large();
    test_negative_z();
    test_edge_cases();
    test_corrupt_patch();
    test_realistic_scale();

    /* 清理 */
    (void)remove(F_OLD);
    (void)remove(F_NEW);
    (void)remove(F_PATCH);
    (void)remove(F_GOT);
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
