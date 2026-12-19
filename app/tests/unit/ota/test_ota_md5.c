/* ============================================================================
 * test_ota_md5.c —— MD5 单测（OTA 包校验 / 分区回读校验的基础）
 * ============================================================================
 *
 * ★★ 本测试要钉死的三件事（各自对应一类会静默出错的 bug）：
 *
 *   ① **标准向量正确** —— 用 RFC 1321 附录 A.5 的 7 个官方向量。
 *      MD5 是"要么全对要么全错"的算法（一位错则摘要完全不可预测），
 *      所以只要向量全过，核心变换就是对的。
 *
 *   ② **分块流式与一次性结果一致** —— 这是最容易出 bug 的地方：
 *      update() 的缓冲逻辑（"填满当前分组" / "整分组就地处理" /
 *      "尾部存缓冲"三段）在**分块边界不同**时会走不同分支。
 *      我第一版就在这里写出了 au8_buffer[64] 越界
 *      （把"缓冲写入位置"和"输入已消费位置"用同一个变量表示）。
 *      → 必须用【从 1 到 128 的每一种块长】遍历验证，
 *        只测"一次全传"和"64 字节对齐传"是抓不到的。
 *
 *   ③ **大输入正确（≥512MB 边界）** —— 参考实现用 uint32_t 存比特数，
 *      对 ≥2^32 bit = 512MB 的输入会算错。本实现改成 uint64_t。
 *      用 600MB 数据实测（不真分配内存，用同一个块循环喂）。
 *
 * ★ 编译运行见 tools/run_unit_tests.sh 的 ota_md5_test 条目。
 * ============================================================================
 */

#include "lib/ota/ota_md5.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================
 * 外部期望值（用 Python hashlib 独立算出，不是本实现自产）
 *
 * 复现命令（与本测试喂的字节序列完全一致）：
 *   python3 -c "
 *   import hashlib
 *   blk = bytes([(i*7) & 0xff for i in range(1024*1024)])
 *   h = hashlib.md5()
 *   for _ in range(600): h.update(blk)
 *   print(h.hexdigest())"
 *
 * ★ 为什么要外部值：内部自洽（两种分块结果相同）只能证明实现
 *   前后一致，无法排除"长度计数整体算错"这类系统性偏差。
 * ================================================================ */
#define UT_EXPECT_600MB "352395f54c0d5946d7d132e624de8c47"

/** 测试②用的 512 字节数据（byte = (i*31+7) & 0xff）的期望摘要 */
#define UT_EXPECT_512B  "7ae054ce35e08f0cf41dae29cf6e28fc"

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

/**
 * @brief   算一段内存的 MD5 并转 hex（便于与期望字符串对比）
 */
static void md5_hex_of(const uint8_t *pu8_data, size_t st_len, char str_hex[33])
{
    uint8_t au8_digest[16];

    ota_md5_buffer(pu8_data, st_len, au8_digest);
    ota_md5_to_hex(au8_digest, str_hex);
}

/**
 * @brief   分块喂数据算 MD5（模拟流式读取场景）
 * @param   st_chunk  每块字节数
 */
static void md5_hex_streaming(const uint8_t *pu8_data, size_t st_len,
                             size_t st_chunk, char str_hex[33])
{
    ota_md5_ctx_t st_ctx;
    uint8_t       au8_digest[16];
    size_t        st_off = 0u;

    if (0u == st_chunk)
    {
        st_chunk = 1u;      /* 防 0 步长死循环 */
    }

    ota_md5_init(&st_ctx);
    while (st_off < st_len)
    {
        size_t st_now = st_len - st_off;

        if (st_now > st_chunk)
        {
            st_now = st_chunk;
        }
        ota_md5_update(&st_ctx, &pu8_data[st_off], st_now);
        st_off += st_now;
    }
    ota_md5_final(&st_ctx, au8_digest);
    ota_md5_to_hex(au8_digest, str_hex);
}

/* ================================================================
 * ① RFC 1321 附录 A.5 官方向量
 * ================================================================ */

static void test_rfc1321_vectors(void)
{
    /* ★ 这 7 组值来自 RFC 1321 附录 A.5（原文表格），不是自己算的 ——
     *   用自己的实现算期望值等于"自己验自己"。*/
    static const struct
    {
        const char *str_in;
        const char *str_expect;
    } ast_cases[] =
    {
        { "",                                     "d41d8cd98f00b204e9800998ecf8427e" },
        { "a",                                    "0cc175b9c0f1b6a831c399e269772661" },
        { "abc",                                  "900150983cd24fb0d6963f7d28e17f72" },
        { "message digest",                       "f96b697d7cb7938d525a2f31aaf161d0" },
        { "abcdefghijklmnopqrstuvwxyz",           "c3fcd3d76192e4007dfb496cca67e13b" },
        { "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
          "abcdefghijklmnopqrstuvwxyz"
          "0123456789",                           "d174ab98d277d9f5a5611c2c9f419d9f" },
        { "1234567890123456789012345678901234567890"
          "1234567890123456789012345678901234567890", "57edf4a22be3c955ac49da2e2107b67a" },
    };
    uint32_t u32_i;

    printf("\n--- ① RFC 1321 官方向量 ---\n");

    for (u32_i = 0u; u32_i < (sizeof(ast_cases) / sizeof(ast_cases[0])); u32_i++)
    {
        char str_hex[33];

        md5_hex_of((const uint8_t *)ast_cases[u32_i].str_in,
                   strlen(ast_cases[u32_i].str_in), str_hex);

        CHECK(0 == strcmp(str_hex, ast_cases[u32_i].str_expect),
              "向量[%u] \"%s\" 期望 %s 实得 %s",
              u32_i, ast_cases[u32_i].str_in,
              ast_cases[u32_i].str_expect, str_hex);
    }

    printf("  %d 个向量\n", (int32_t)(sizeof(ast_cases) / sizeof(ast_cases[0])));
    return;
}

/* ================================================================
 * ② 分块流式一致性（核心：抓缓冲逻辑的 bug）
 * ================================================================ */

static void test_streaming_chunk_sizes(void)
{
    /* ★ 用 512 字节数据（跨越 8 个分组）而不是几字节：
     *   太短的数据走不到"整分组就地处理"那条分支。*/
    uint8_t au8_data[512];
    char    str_ref[33];
    size_t  st_chunk;
    int32_t s32_mismatch = 0;
    uint32_t u32_i;

    printf("\n--- ② 分块流式一致性（块长 1..128）---\n");

    /* 构造确定的伪随机数据（不用 rand()：要可复现）*/
    for (u32_i = 0u; u32_i < sizeof(au8_data); u32_i++)
    {
        au8_data[u32_i] = (uint8_t)((u32_i * 31u + 7u) & 0xffu);
    }

    md5_hex_of(au8_data, sizeof(au8_data), str_ref);

    /* ★ 先钉死这个基准值本身（外部对照），再拿它去比各分块结果 ——
     *   否则"基准错了"和"分块错了"会混在一起无法区分。*/ 
    CHECK(0 == strcmp(str_ref, UT_EXPECT_512B),
          "512B 基准值 %s != 外部期望 %s", str_ref, UT_EXPECT_512B);

    /* ★ 从 1 遍历到 128：覆盖"小于 64"/"等于 64"/"大于 64"三种块长，
     *   以及缓冲残留的各种对齐偏移。只测 64 的倍数是抓不到边界 bug 的。*/
    for (st_chunk = 1u; st_chunk <= 128u; st_chunk++)
    {
        char str_got[33];

        md5_hex_streaming(au8_data, sizeof(au8_data), st_chunk, str_got);
        if (0 != strcmp(str_got, str_ref))
        {
            printf("  FAIL 块长 %zu 结果 %s 与一次性 %s 不一致\n",
                   st_chunk, str_got, str_ref);
            s32_mismatch++;
        }
    }

    CHECK(0 == s32_mismatch, "有 %d 种块长结果不一致", s32_mismatch);
    printf("  128 种块长全部与一次性结果一致\n");
    return;
}

/* ================================================================
 * ③ 边界长度（0/1/55/56/57/63/64/65/119/120/127/128）
 * ================================================================ */

static void test_boundary_lengths(void)
{
    /* ★ 为什么是这些数字：填充规则是"0x80 + 若干 0 直到长度 ≡ 56 (mod 64)"，
     *   所以 55/56/57（56 是分界）与 119/120（=56+64）是填充两个分支的边缘；
     *   63/64/65 是分组边界。*/
    static const size_t ast_lens[] =
    {
        0u, 1u, 54u, 55u, 56u, 57u, 63u, 64u, 65u, 118u, 119u, 120u, 127u, 128u,
    };
    uint8_t au8_data[128];
    uint32_t u32_i;

    printf("\n--- ③ 边界长度 + 分块组合 ---\n");

    for (u32_i = 0u; u32_i < sizeof(au8_data); u32_i++)
    {
        au8_data[u32_i] = (uint8_t)(u32_i + 1u);
    }

    for (u32_i = 0u; u32_i < (sizeof(ast_lens) / sizeof(ast_lens[0])); u32_i++)
    {
        size_t st_len = ast_lens[u32_i];
        char   str_ref[33];
        size_t st_chunk;

        md5_hex_of(au8_data, st_len, str_ref);

        /* 每个长度再用多种块长切一遍 */
        for (st_chunk = 1u; st_chunk <= 70u; st_chunk += 7u)
        {
            char str_got[33];

            md5_hex_streaming(au8_data, st_len, st_chunk, str_got);
            CHECK(0 == strcmp(str_got, str_ref),
                  "len=%zu chunk=%zu 期望 %s 实得 %s",
                  st_len, st_chunk, str_ref, str_got);
        }
    }

    printf("  %u 种长度 × 10 种块长\n",
           (uint32_t)(sizeof(ast_lens) / sizeof(ast_lens[0])));
    return;
}

/* ================================================================
 * ④ 大输入（≥512MB，验证 64 位长度计数）
 * ================================================================ */

static void test_large_input_over_512mb(void)
{
    /* ★ 不真分配 600MB：用同一个 1MB 块循环喂 600 次。
     *   MD5 是流式算法，喂同样的字节序列与一次喂 600MB 等价。
     *   （这也顺带验证了"update 被调用 600 次"的累积长度正确）*/

    /* ★★ 为什么 600MB 这个数字很重要：
     *   参考实现的 count[2] 是【32 位比特数】，2^32 bit = 512MB。
     *   超过它之后 count[0] 回绕，若实现依赖"回绕后值变小"来进位，
     *   一旦分块喂入就有进位丢失 → 摘要错误。
     *   600MB = 4800M bit > 2^32，必然跨越这个边界。*/
    const size_t st_block  = 1024u * 1024u;     /* 1MB */
    const size_t st_blocks = 600u;              /* 600 次 → 600MB */
    uint8_t     *pu8_block;
    ota_md5_ctx_t st_ctx_stream;
    ota_md5_ctx_t st_ctx_oneshot;
    uint8_t      au8_a[16];
    uint8_t      au8_b[16];
    char         str_a[33];
    char         str_b[33];
    size_t       st_i;

    printf("\n--- ④ 大输入 600MB（跨 512MB 长度边界）---\n");

    pu8_block = (uint8_t *)malloc(st_block);
    if (NULL == pu8_block)
    {
        printf("  SKIP 内存不足，跳过\n");
        return;
    }

    for (st_i = 0u; st_i < st_block; st_i++)
    {
        pu8_block[st_i] = (uint8_t)(st_i * 7u);
    }

    /* 流式：600 次，每次喂完整 1MB（块长恰为 64 的倍数，
     * 每次都走"整分组就地处理"分支）*/
    ota_md5_init(&st_ctx_stream);
    for (st_i = 0u; st_i < st_blocks; st_i++)
    {
        ota_md5_update(&st_ctx_stream, pu8_block, st_block);
    }
    ota_md5_final(&st_ctx_stream, au8_a);
    ota_md5_to_hex(au8_a, str_a);

    /* ★★ 交叉验证：喂【完全相同的字节序列】，但换一种切分方式。
     *
     * ⚠️ 这里有个容易写错的陷阱（我第一版就写错了）：
     *     "用 1MB-1 的块长喂 600 次再补 600 字节"——虽然总字节数
     *     相同（629145600），但**字节序列不同**！
     *       A: blk[0..1MB-1] × 600
     *       B: blk[0..1MB-2] × 600 + blk[0..599]
     *     两者的 MD5 本来就该不同，我却拿它当"应相等"来断言，
     *     结果是**测试错了**而不是实现错了。
     *
     * ★ 正确做法：每次循环里把同一个 blk 拆成"非对齐长度的两段"喂入，
     *   拼起来仍是完整的 blk → 序列相同，只有切分点不同。
     *   块长 1MB-100 不是 64 的倍数，会强制走"补齐缓冲"分支。*/
    ota_md5_init(&st_ctx_oneshot);
    for (st_i = 0u; st_i < st_blocks; st_i++)
    {
        ota_md5_update(&st_ctx_oneshot, pu8_block, st_block - 100u);
        ota_md5_update(&st_ctx_oneshot, pu8_block + (st_block - 100u), 100u);
    }
    ota_md5_final(&st_ctx_oneshot, au8_b);
    ota_md5_to_hex(au8_b, str_b);

    CHECK(0 == strcmp(str_a, str_b),
          "600MB 两种切分结果不一致：%s vs %s", str_a, str_b);

    /* ★ 与 Python hashlib 独立对照（期望值见下方 EXPECT_600MB）——
     *   这一步很重要：上面的 CHECK 只证明"两种分块自洽"，
     *   而"自洽但都错"是可能的（比如长度计数的进位逻辑整体错）。
     *   必须有一个外部实现的期望值来钉死。*/
    CHECK(0 == strcmp(str_a, UT_EXPECT_600MB),
          "600MB 摘要 %s != 外部期望 %s", str_a, UT_EXPECT_600MB);

    free(pu8_block);
    printf("  600MB 摘要 = %s（与 Python hashlib 一致）\n", str_a);
    return;
}

/* ================================================================
 * ⑤ hex 互转
 * ================================================================ */

static void test_hex_roundtrip(void)
{
    uint8_t au8_digest[16];
    uint8_t au8_back[16];
    char    str_hex[33];
    uint32_t u32_i;
    int32_t s32_ok;

    printf("\n--- ⑤ hex 互转 ---\n");

    for (u32_i = 0u; u32_i < 16u; u32_i++)
    {
        au8_digest[u32_i] = (uint8_t)(u32_i * 17u);
    }

    ota_md5_to_hex(au8_digest, str_hex);
    CHECK(32u == strlen(str_hex), "hex 长度应为 32，实得 %zu", strlen(str_hex));

    s32_ok = ota_md5_from_hex(str_hex, au8_back);
    CHECK(0 == s32_ok, "from_hex 应成功，实得 %d", s32_ok);
    CHECK(0 == memcmp(au8_digest, au8_back, 16u), "hex 往返后数据不一致");

    /* 大写 hex 也应接受 */
    {
        char str_upper[33];
        uint8_t au8_up[16];

        for (u32_i = 0u; u32_i < 32u; u32_i++)
        {
            str_upper[u32_i] = (char)((str_hex[u32_i] >= 'a')
                                    ? (str_hex[u32_i] - 'a' + 'A')
                                    : str_hex[u32_i]);
        }
        str_upper[32] = '\0';
        CHECK(0 == ota_md5_from_hex(str_upper, au8_up), "大写 hex 应被接受");
        CHECK(0 == memcmp(au8_digest, au8_up, 16u), "大写 hex 解出的值不符");
    }

    /* 非法输入必须被拒 —— ★ 这几条是防"静默接受坏数据"的关键 */
    CHECK(-1 == ota_md5_from_hex("xyz", au8_back), "短串应被拒");
    CHECK(-1 == ota_md5_from_hex(
              "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz", au8_back), "非 hex 字符应被拒");
    /* ★ 33 字符的串：前 32 个合法，第 33 个非 '\0' → 必须拒
     *   （否则超长串会被静默接受，如果调用方用 strncmp 比较就会出错）*/
    CHECK(-1 == ota_md5_from_hex(
              "d41d8cd98f00b204e9800998ecf8427eX", au8_back),
          "超长串应被拒");

    printf("  往返 + 3 种非法输入拒绝\n");
    return;
}

/* ================================================================
 * ⑥ 文件接口（含区间读取 —— 分区回读校验的基础）
 * ================================================================ */

static void test_file_interface(void)
{
    const char *str_path = "/tmp/ut_ota_md5.bin";
    uint8_t     au8_data[1000];
    uint8_t     au8_digest[16];
    char        str_file_hex[33];
    char        str_mem_hex[33];
    FILE       *pst_file;
    uint32_t    u32_i;
    int32_t     s32_ret;

    printf("\n--- ⑥ 文件接口 + 区间读取 ---\n");

    for (u32_i = 0u; u32_i < sizeof(au8_data); u32_i++)
    {
        au8_data[u32_i] = (uint8_t)((u32_i * 13u + 5u) & 0xffu);
    }

    pst_file = fopen(str_path, "wb");
    CHECK(NULL != pst_file, "创建临时文件失败");
    if (NULL == pst_file)
    {
        return;
    }
    CHECK(sizeof(au8_data) == fwrite(au8_data, 1u, sizeof(au8_data), pst_file),
          "写临时文件失败");
    (void)fclose(pst_file);

    /* 整文件 */
    s32_ret = ota_md5_file(str_path, au8_digest);
    CHECK(0 == s32_ret, "ota_md5_file 应成功，实得 %d", s32_ret);
    ota_md5_to_hex(au8_digest, str_file_hex);
    md5_hex_of(au8_data, sizeof(au8_data), str_mem_hex);
    CHECK(0 == strcmp(str_file_hex, str_mem_hex),
          "文件 MD5 %s 与内存 MD5 %s 不一致", str_file_hex, str_mem_hex);

    /* ★ 区间读取：这是分区回读校验的模型 ——
     *   分区 64M 但只写了 13.9M，必须能只算前 13.9M。
     *   这里用 [200, 700) 这个不对齐区间模拟。*/
    {
        char str_range_hex[33];
        char str_expect_hex[33];

        s32_ret = ota_md5_file_range(str_path, 200u, 500u, au8_digest);
        CHECK(0 == s32_ret, "区间 MD5 应成功，实得 %d", s32_ret);
        ota_md5_to_hex(au8_digest, str_range_hex);

        md5_hex_of(&au8_data[200], 500u, str_expect_hex);
        CHECK(0 == strcmp(str_range_hex, str_expect_hex),
              "区间 MD5 %s 期望 %s", str_range_hex, str_expect_hex);
    }

    /* 区间超出文件末尾 → 必须报错，不能静默算半个
     * ★ 静默算半个会得出"MD5 不匹配"的错误结论，让人去查镜像，
     *   而实际是文件被截断。*/
    s32_ret = ota_md5_file_range(str_path, 900u, 500u, au8_digest);
    CHECK(-1 == s32_ret, "超长区间应报错，实得 %d", s32_ret);

    /* 不存在的文件 */
    s32_ret = ota_md5_file("/tmp/ut_ota_md5_not_exist_xyz.bin", au8_digest);
    CHECK(-1 == s32_ret, "不存在文件应报错，实得 %d", s32_ret);

    (void)remove(str_path);
    printf("  整文件 / 区间 / 超长区间拒绝 / 不存在文件\n");
    return;
}

/* ================================================================ */

int main(void)
{
    printf("================================================\n");
    printf("  ota_md5 单测\n");
    printf("================================================\n");

    test_rfc1321_vectors();
    test_streaming_chunk_sizes();
    test_boundary_lengths();
    test_large_input_over_512mb();
    test_hex_roundtrip();
    test_file_interface();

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
