/* ============================================================================
 * test_ota_pkg.c —— OTA 包解析 + 分区写入单测
 * ============================================================================
 *
 * ★★ 本模块的两类风险，测试必须各自覆盖：
 *
 *   ① **包解析的越界** —— offset/size 来自网络，被篡改后可能
 *      指向包外。必须在写任何字节之前就拒掉。
 *      旧实现在这里没有检查，能读到包外的堆内存。
 *
 *   ② **分区回读校验的"只算写入长度"** —— 分区比镜像大，
 *      回读整分区算 MD5 必然不匹配。旧项目踩过这个坑。
 *      测试必须证明"只写了 N 字节的分区"能被正确校验通过。
 *
 * ★ 另外测一个容易忽略的点：ota_partition_used_size（差分升级的 base）
 *   必须按"尾部零裁剪"给出长度，而不是"第一个零之前"。
 *   镜像内部本来就有零字节，从前往后扫是错的。
 *
 * ★ 编译运行见 tools/run_unit_tests.sh 的 ota_pkg_test 条目。
 * ============================================================================
 */

#include "lib/ota/ota_pkg.h"
#include "tests/unit/ota/ota_test_pkg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* ============================ 造包工具 ============================ */

#define TMP_PKG      "/tmp/ut_ota_pkg.bin"
#define TMP_PART     "/tmp/ut_ota_part.img"

/**
 * @brief   构造一个内容确定的镜像数据
 * @param   st_len   字节数
 * @param   u8_seed  变化种子的（让不同镜像内容不同）
 */
static uint8_t *make_image(uint32_t st_len, uint8_t u8_seed)
{
    uint8_t *pu8 = (uint8_t *)malloc(st_len);

    if (NULL == pu8)
    {
        return NULL;
    }
    for (uint32_t i = 0u; i < st_len; i++)
    {
        pu8[i] = (uint8_t)((i * 13u + u8_seed) & 0xffu);
    }
    return pu8;
}

/**
 * @brief   用测试打包脚本写一个 v2 加密包（未签名）
 * @param   str_path       输出路径
 * @param   ac_names[]     条目名数组
 * @param   apu8_datas[]   条目数据数组
 * @param   au32_sizes[]   条目长度数组
 * @param   u32_count      条目数
 * @note    v2 包必须包含加密扩展和分块密文，因此这里复用测试打包器
 *          （其底层调用生产加密模块）；测试随后可独立篡改包头/密文。
 */
static void write_pkg(const char *str_path,
                      const char *ast_names[],
                      const uint8_t *apu8_datas[],
                      const uint32_t au32_sizes[],
                      uint32_t u32_count)
{
    ota_test_item_t ast_items[4];
    uint32_t        u32_i;

    if (u32_count > 4u)
    {
        printf("  FATAL 条目数超过 4\n");
        exit(2);
    }

    memset(ast_items, 0, sizeof(ast_items));
    for (u32_i = 0u; u32_i < u32_count; u32_i++)
    {
        ast_items[u32_i].str_name = ast_names[u32_i];
        ast_items[u32_i].pu8_data = apu8_datas[u32_i];
        ast_items[u32_i].u32_size = au32_sizes[u32_i];
        ast_items[u32_i].str_md5_hex = NULL;
    }

    if (0 != ota_test_pkg_write(str_path, "1.0.1", "RV1126B",
                                ast_items, u32_count))
    {
        printf("  FATAL 无法创建 %s\n", str_path);
        exit(2);
    }

    return;
}

/* ================================================================
 * ① 正常包解析 + 提取
 * ================================================================ */

static void test_parse_and_extract(void)
{
    const uint32_t u32_boot_size   = 1000u;
    const uint32_t u32_rootfs_size = 3000u;
    uint8_t       *pu8_boot   = make_image(u32_boot_size, 1u);
    uint8_t       *pu8_rootfs = make_image(u32_rootfs_size, 2u);
    const char    *ast_names[]   = { "boot", "rootfs" };
    const uint8_t *apu8_datas[]  = { pu8_boot, pu8_rootfs };
    const uint32_t au32_sizes[]  = { u32_boot_size, u32_rootfs_size };
    ota_pkg_header_t st_hdr;
    int32_t          s32_ret;

    printf("\n--- ① 正常包解析 + 提取 ---\n");

    write_pkg(TMP_PKG, ast_names, apu8_datas, au32_sizes, 2u);

    /* 包头大小必须与打包脚本一致 */
    CHECK(208u == OTA_PKG_HDR_SIZE,
          "OTA_PKG_HDR_SIZE = %u，期望 208", OTA_PKG_HDR_SIZE);
    CHECK(208u == sizeof(ota_pkg_header_t),
          "sizeof(ota_pkg_header_t) = %zu，期望 208（packed 未生效？）",
          sizeof(ota_pkg_header_t));
    CHECK(40u == sizeof(ota_pkg_item_t),
          "sizeof(ota_pkg_item_t) = %zu，期望 40", sizeof(ota_pkg_item_t));

    s32_ret = ota_pkg_parse(TMP_PKG, &st_hdr);
    CHECK(0 == s32_ret, "parse 应成功，实得 %d", s32_ret);
    CHECK(2u == st_hdr.u32_item_count, "item_count = %u，期望 2",
          st_hdr.u32_item_count);
    {
        uint32_t u32_boot_cipher = u32_boot_size +
            ((u32_boot_size + OTA_PKG_ENC_CHUNK_SIZE - 1u) /
             OTA_PKG_ENC_CHUNK_SIZE) * OTA_CRYPTO_GCM_TAG_LEN;
        uint32_t u32_rootfs_cipher = u32_rootfs_size +
            ((u32_rootfs_size + OTA_PKG_ENC_CHUNK_SIZE - 1u) /
             OTA_PKG_ENC_CHUNK_SIZE) * OTA_CRYPTO_GCM_TAG_LEN;
        uint32_t u32_expect_size = OTA_PKG_HDR_SIZE + OTA_PKG_ENC_EXT_SIZE +
                                   u32_boot_cipher + u32_rootfs_cipher;

        CHECK(u32_expect_size == st_hdr.u32_pkg_size,
              "pkg_size = %u，期望 %u", st_hdr.u32_pkg_size,
              u32_expect_size);
    }

    /* 提取并逐字节比对 */
    {
        uint8_t *pu8_out = NULL;
        uint32_t u32_out = 0u;

        s32_ret = ota_pkg_extract(TMP_PKG, "boot", &pu8_out, &u32_out);
        CHECK(0 == s32_ret, "提取 boot 应成功，实得 %d", s32_ret);
        CHECK(u32_boot_size == u32_out, "boot 长度 %u，期望 %u",
              u32_out, u32_boot_size);
        CHECK((NULL != pu8_out) &&
              (0 == memcmp(pu8_out, pu8_boot, u32_boot_size)),
              "boot 内容不一致");
        free(pu8_out);

        s32_ret = ota_pkg_extract(TMP_PKG, "rootfs", &pu8_out, &u32_out);
        CHECK(0 == s32_ret, "提取 rootfs 应成功，实得 %d", s32_ret);
        CHECK(u32_rootfs_size == u32_out, "rootfs 长度 %u，期望 %u",
              u32_out, u32_rootfs_size);
        CHECK((NULL != pu8_out) &&
              (0 == memcmp(pu8_out, pu8_rootfs, u32_rootfs_size)),
              "rootfs 内容不一致");
        free(pu8_out);

        /* 不存在的条目必须失败 */
        s32_ret = ota_pkg_extract(TMP_PKG, "nosuch", &pu8_out, &u32_out);
        CHECK(-1 == s32_ret, "提取不存在的条目应失败，实得 %d", s32_ret);
    }

    free(pu8_boot);
    free(pu8_rootfs);
    (void)remove(TMP_PKG);
    return;
}

/* ================================================================
 * ①B 可选镜像探测（ota_pkg_has_item）+ 分区容量查询
 * ================================================================ */

static void test_has_item_and_capacity(void)
{
    const uint32_t u32_uboot_size  = 500u;
    const uint32_t u32_boot_size   = 700u;
    uint8_t       *pu8_uboot  = make_image(u32_uboot_size, 4u);
    uint8_t       *pu8_boot   = make_image(u32_boot_size, 5u);
    const char    *ast_names[]  = { "uboot", "boot" };
    const uint8_t *apu8_datas[] = { pu8_uboot, pu8_boot };
    const uint32_t au32_sizes[] = { u32_uboot_size, u32_boot_size };
    const char    *ast_only_boot[]  = { "boot" };
    const uint8_t *apu8_only_boot[] = { pu8_boot };
    const uint32_t au32_only_boot[] = { u32_boot_size };
    uint64_t       u64_cap = 0u;

    printf("\n--- ①B 可选镜像探测 + 分区容量 ---\n");

    /* ---- 带 uboot 的包：has_item 应为 1 ---- */
    write_pkg(TMP_PKG, ast_names, apu8_datas, au32_sizes, 2u);
    CHECK(1 == ota_pkg_has_item(TMP_PKG, "uboot"),
          "带 uboot 的包里 has_item(\"uboot\") 应为 1");
    CHECK(1 == ota_pkg_has_item(TMP_PKG, "boot"), "has_item(\"boot\") 应为 1");
    CHECK(0 == ota_pkg_has_item(TMP_PKG, "rootfs"),
          "包里没有 rootfs，has_item 应为 0（★ 不是 -1：调用方靠这个"
          "区分\"可选镜像缺失\"与\"包损坏\"）");
    CHECK(0 == ota_pkg_has_item(TMP_PKG, "nosuch"), "不存在的名字应为 0");
    (void)remove(TMP_PKG);

    /* ---- ★★ 纯应用升级包（无 uboot）：has_item 应为 0，
     *      这正是"跳过 U-Boot 写入"的判据 ---- */
    write_pkg(TMP_PKG, ast_only_boot, apu8_only_boot, au32_only_boot, 1u);
    CHECK(0 == ota_pkg_has_item(TMP_PKG, "uboot"),
          "★ 纯应用升级包里 has_item(\"uboot\") 应为 0 → 调用方跳过写 U-Boot");
    CHECK(1 == ota_pkg_has_item(TMP_PKG, "boot"), "boot 应存在");
    /* ★ 此时 extract 会失败，但 has_item 能正确区分原因 */
    {
        uint8_t *pu8_out = NULL;
        uint32_t u32_out = 0u;

        CHECK(-1 == ota_pkg_extract(TMP_PKG, "uboot", &pu8_out, &u32_out),
              "extract 不存在的 uboot 应失败");
        CHECK(1 == ota_pkg_has_item(TMP_PKG, "uboot") ? 0 : 1,
              "★ 先探 has_item 才能知道\"不是包损坏，只是没这个镜像\"");
    }
    (void)remove(TMP_PKG);

    /* ---- 包不存在：has_item 应为 0（不崩）---- */
    CHECK(0 == ota_pkg_has_item(TMP_PKG, "boot"),
          "包不存在时 has_item 应返回 0");
    CHECK(0 == ota_pkg_has_item(NULL, "boot"), "NULL 路径应返回 0");
    CHECK(0 == ota_pkg_has_item(TMP_PKG, NULL), "NULL 名字应返回 0");

    /* ---- 分区容量：普通文件不是块设备 → 应返回 -1（让调用方跳过校验）----
     *
     * ★ 这里验证的是"失败而不是猜一个值"。真机上分区都是块设备，
     *   这条分支只在单测里生效；但它的正确性很重要 ——
     *   若返回一个假值，uboot.img 超容量时就不会被拦下，
     *   会越界覆盖紧邻分区。*/
    CHECK(-1 == ota_partition_capacity(TMP_PKG, &u64_cap),
          "普通文件不是块设备，capacity 应返回 -1（不能猜值）");
    CHECK(-1 == ota_partition_capacity("/nonexistent/part", &u64_cap),
          "打不开的路径应返回 -1");
    CHECK(-1 == ota_partition_capacity(NULL, &u64_cap), "NULL 参数应返回 -1");

    free(pu8_uboot);
    free(pu8_boot);
    return;
}

/* ================================================================
 * ② 篡改/损坏的包必须被拒（越界防护）
 * ================================================================ */

static void test_corrupt_pkg_rejected(void)
{
    const uint32_t u32_size = 500u;
    uint8_t       *pu8_data = make_image(u32_size, 3u);
    const char    *ast_names[]  = { "boot" };
    const uint8_t *apu8_datas[] = { pu8_data };
    const uint32_t au32_sizes[] = { u32_size };
    ota_pkg_header_t st_hdr;
    int32_t          s32_ret;

    printf("\n--- ② 损坏包必须被拒 ---\n");

    /* --- 2a. 坏 magic --- */
    write_pkg(TMP_PKG, ast_names, apu8_datas, au32_sizes, 1u);
    {
        FILE *pst_file = fopen(TMP_PKG, "r+b");
        CHECK(NULL != pst_file, "打开包失败");
        if (NULL != pst_file)
        {
            (void)fputc('X', pst_file);     /* 破坏 magic 首字节 */
            (void)fclose(pst_file);
        }
    }
    s32_ret = ota_pkg_parse(TMP_PKG, &st_hdr);
    CHECK(-1 == s32_ret, "坏 magic 应被拒，实得 %d", s32_ret);

    /* --- 2b. item_count = 0 --- */
    write_pkg(TMP_PKG, ast_names, apu8_datas, au32_sizes, 1u);
    {
        uint32_t u32_zero = 0u;
        FILE *pst_file = fopen(TMP_PKG, "r+b");
        if (NULL != pst_file)
        {
            (void)fseeko(pst_file, 44, SEEK_SET);
            (void)fwrite(&u32_zero, 4u, 1u, pst_file);
            (void)fclose(pst_file);
        }
    }
    CHECK(-1 == ota_pkg_parse(TMP_PKG, &st_hdr), "item_count=0 应被拒");

    /* --- 2c. item_count 超上限 → 越界遍历防护 --- */
    write_pkg(TMP_PKG, ast_names, apu8_datas, au32_sizes, 1u);
    {
        uint32_t u32_big = 99u;
        FILE *pst_file = fopen(TMP_PKG, "r+b");
        if (NULL != pst_file)
        {
            (void)fseeko(pst_file, 44, SEEK_SET);
            (void)fwrite(&u32_big, 4u, 1u, pst_file);
            (void)fclose(pst_file);
        }
    }
    CHECK(-1 == ota_pkg_parse(TMP_PKG, &st_hdr),
          "item_count=99 应被拒（否则遍历越界读）");

    /* --- 2d. size 越界（offset+size 超出 pkg_size）--- */
    write_pkg(TMP_PKG, ast_names, apu8_datas, au32_sizes, 1u);
    {
        uint32_t u32_huge = 0x7fffffffu;
        FILE *pst_file = fopen(TMP_PKG, "r+b");
        if (NULL != pst_file)
        {
            /* 条目 0 的 size 在偏移 48+20 = 68 */
            (void)fseeko(pst_file, 68, SEEK_SET);
            (void)fwrite(&u32_huge, 4u, 1u, pst_file);
            (void)fclose(pst_file);
        }
    }
    CHECK(-1 == ota_pkg_parse(TMP_PKG, &st_hdr), "size 越界应被拒");

    /* --- 2e. ★★ offset+size 的 uint32 溢出（关键是别用加法判）---
     * 构造 offset = 0xFFFFFF00, size = 0x00000200。
     * 加法会算成 0x00000100（回绕）→ 看似"在包内"而通过检查。
     * 正确实现（先判 offset >= pkg_size）必须拒掉它。*/
    write_pkg(TMP_PKG, ast_names, apu8_datas, au32_sizes, 1u);
    {
        uint32_t u32_off = 0xFFFFFF00u;
        uint32_t u32_sz  = 0x00000200u;
        FILE *pst_file = fopen(TMP_PKG, "r+b");
        if (NULL != pst_file)
        {
            (void)fseeko(pst_file, 64, SEEK_SET);
            (void)fwrite(&u32_off, 4u, 1u, pst_file);
            (void)fseeko(pst_file, 68, SEEK_SET);
            (void)fwrite(&u32_sz, 4u, 1u, pst_file);
            (void)fclose(pst_file);
        }
    }
    CHECK(-1 == ota_pkg_parse(TMP_PKG, &st_hdr),
          "offset+size 溢出应被拒（不能用加法判越界）");

    /* --- 2f. offset 落在包头内部 --- */
    write_pkg(TMP_PKG, ast_names, apu8_datas, au32_sizes, 1u);
    {
        uint32_t u32_off = 100u;    /* < 208 */
        FILE *pst_file = fopen(TMP_PKG, "r+b");
        if (NULL != pst_file)
        {
            (void)fseeko(pst_file, 64, SEEK_SET);
            (void)fwrite(&u32_off, 4u, 1u, pst_file);
            (void)fclose(pst_file);
        }
    }
    CHECK(-1 == ota_pkg_parse(TMP_PKG, &st_hdr),
          "offset 落在包头内应被拒");

    /* --- 2g. 内容 MD5 不符（数据被改）--- */
    write_pkg(TMP_PKG, ast_names, apu8_datas, au32_sizes, 1u);
    {
        FILE *pst_file = fopen(TMP_PKG, "r+b");
        if (NULL != pst_file)
        {
            /* 改第一个条目密文中的一个字节（数据从加密扩展之后开始）*/
            (void)fseeko(pst_file,
                         OTA_PKG_HDR_SIZE + OTA_PKG_ENC_EXT_SIZE, SEEK_SET);
            (void)fputc(0xAB, pst_file);
            (void)fclose(pst_file);
        }
    }
    {
        uint8_t *pu8_out = NULL;
        uint32_t u32_out = 0u;

        s32_ret = ota_pkg_extract(TMP_PKG, "boot", &pu8_out, &u32_out);
        CHECK(-1 == s32_ret,
              "内容被改后 extract 应失败（MD5 校验），实得 %d", s32_ret);
        CHECK(NULL == pu8_out, "失败时不应返回缓冲（会泄漏/误用）");
    }

    /* --- 2h. 文件不存在 --- */
    CHECK(-1 == ota_pkg_parse("/tmp/ut_ota_no_such_pkg.bin", &st_hdr),
          "不存在的包应失败");

    /* --- 2i. 文件太短（读不到完整包头）--- */
    {
        FILE *pst_file = fopen(TMP_PKG, "wb");
        if (NULL != pst_file)
        {
            (void)fwrite("RKOTA02", 1u, 7u, pst_file);
            (void)fclose(pst_file);
        }
    }
    CHECK(-1 == ota_pkg_parse(TMP_PKG, &st_hdr), "短文件应失败");

    free(pu8_data);
    (void)remove(TMP_PKG);
    return;
}

/* ================================================================
 * ②B 加密格式边界：多块、扩展字段、GCM tag、错误设备密钥
 * ================================================================ */

static void test_encrypted_format_edges(void)
{
    const uint32_t   u32_size = 130000u;    /* > 2 个 64KiB 块 */
    uint8_t         *pu8_data;
    uint8_t         *pu8_out = NULL;
    uint32_t         u32_out_size = 0u;
    ota_test_item_t  st_item;
    ota_pkg_header_t st_hdr;
    FILE            *pst_file;
    char             ac_cmd[512];
    const char      *str_wrong_priv = "/tmp/ut_ota_wrong_priv.pem";
    const char      *str_wrong_pub = "/tmp/ut_ota_wrong_pub.pem";
    int32_t          s32_ret;
    int32_t          s32_n;

    printf("\n--- ②B 加密格式边界 ---\n");

    pu8_data = make_image(u32_size, 0x5Au);
    st_item.str_name = "boot";
    st_item.pu8_data = pu8_data;
    st_item.u32_size = u32_size;
    st_item.str_md5_hex = NULL;

    /* 多块解密：64KiB + 64KiB + 剩余 16 字节，验证分块循环与尾部块 */
    CHECK(0 == ota_test_pkg_write(TMP_PKG, "1.0.0", "RV1126B",
                                  &st_item, 1u), "造多块包失败");
    if (0 == ota_pkg_parse(TMP_PKG, &st_hdr))
    {
        uint32_t u32_expect = OTA_PKG_HDR_SIZE + OTA_PKG_ENC_EXT_SIZE +
                              u32_size + 2u * OTA_CRYPTO_GCM_TAG_LEN;

        CHECK(u32_expect == st_hdr.u32_pkg_size,
              "多块包 pkg_size = %u，期望 %u", st_hdr.u32_pkg_size,
              u32_expect);
        CHECK(0 == ota_pkg_extract(TMP_PKG, "boot", &pu8_out,
                                   &u32_out_size),
              "多块包应能正确解密");
        CHECK((u32_size == u32_out_size) &&
              (0 == memcmp(pu8_data, pu8_out, u32_size)),
              "多块解密内容应与明文一致");
    }
    else
    {
        CHECK(0, "多块包应能解析");
    }
    free(pu8_out);
    pu8_out = NULL;

    /* 加密扩展 alg 被改：必须在解析阶段拒绝 */
    CHECK(0 == ota_test_pkg_write(TMP_PKG, "1.0.0", "RV1126B",
                                  &st_item, 1u), "造包失败");
    pst_file = fopen(TMP_PKG, "r+b");
    if (NULL != pst_file)
    {
        (void)fseeko(pst_file, OTA_PKG_HDR_SIZE, SEEK_SET);
        (void)fputc(2, pst_file);
        (void)fclose(pst_file);
    }
    CHECK(-1 == ota_pkg_parse(TMP_PKG, &st_hdr), "alg 非法应被拒绝");

    /* 改第一块 GCM tag（密文首块 tag 紧跟 64KiB 明文密文） */
    CHECK(0 == ota_test_pkg_write(TMP_PKG, "1.0.0", "RV1126B",
                                  &st_item, 1u), "造包失败");
    pst_file = fopen(TMP_PKG, "r+b");
    if (NULL != pst_file)
    {
        (void)fseeko(pst_file,
                     OTA_PKG_HDR_SIZE + OTA_PKG_ENC_EXT_SIZE +
                     OTA_PKG_ENC_CHUNK_SIZE, SEEK_SET);
        (void)fputc(0x00, pst_file);
        (void)fclose(pst_file);
    }
    s32_ret = ota_pkg_extract(TMP_PKG, "boot", &pu8_out, &u32_out_size);
    free(pu8_out);
    pu8_out = NULL;
    CHECK(-1 == s32_ret, "篡改 GCM tag 应拒绝解密");

    /* 用另一把设备公钥加密的包：本机设备私钥必须解不开 */
    s32_n = snprintf(ac_cmd, sizeof(ac_cmd),
                     "openssl genrsa -out %s 2048 2>/dev/null && "
                     "openssl rsa -in %s -pubout -out %s 2>/dev/null",
                     str_wrong_priv, str_wrong_priv, str_wrong_pub);
    CHECK((s32_n > 0) && ((size_t)s32_n < sizeof(ac_cmd)),
          "生成错误密钥命令过长");
    CHECK(0 == system(ac_cmd), "生成错误设备密钥失败");
    CHECK(0 == ota_test_pkg_write_key(TMP_PKG, "1.0.0", "RV1126B",
                                      &st_item, 1u, str_wrong_pub),
          "错误公钥包应能打包（格式合法）");
    s32_ret = ota_pkg_extract(TMP_PKG, "boot", &pu8_out, &u32_out_size);
    free(pu8_out);
    pu8_out = NULL;
    CHECK(-1 == s32_ret, "错误设备私钥应无法解包");

    (void)remove(str_wrong_priv);
    (void)remove(str_wrong_pub);
    (void)remove(TMP_PKG);
    free(pu8_data);
    return;
}

/* ================================================================
 * ③ 分区写入 + 回读校验（★ 只算写入长度，不是整个"分区"）
 * ================================================================ */

static void test_write_partition_and_verify(void)
{
    /* ★ 关键：模拟"分区比镜像大"。
     *   真实场景是 boot 分区 64M、boot.img 14M。
     *   这里用 8KB 的"分区"装 1KB 的"镜像"，先填满垃圾数据，
     *   再写镜像 —— 回读校验必须只算 1KB。*/
    const uint32_t u32_part_size = 8u * 1024u;
    const uint32_t u32_img_size  = 1024u;
    uint8_t       *pu8_img;
    FILE          *pst_file;
    int32_t        s32_ret;
    uint32_t       u32_i;

    printf("\n--- ③ 分区写入 + 回读校验 ---\n");

    pu8_img = make_image(u32_img_size, 7u);

    /* 造一个"分区"：填满非零垃圾（这样"回读整分区算 MD5"必然失败）*/
    pst_file = fopen(TMP_PART, "wb");
    CHECK(NULL != pst_file, "创建模拟分区失败");
    if (NULL == pst_file)
    {
        free(pu8_img);
        return;
    }
    for (u32_i = 0u; u32_i < u32_part_size; u32_i++)
    {
        (void)fputc((int32_t)(0xEEu), pst_file);
    }
    (void)fclose(pst_file);

    /* 写入镜像 → 必须成功（回读只算 1KB）*/
    s32_ret = ota_write_partition(TMP_PART, pu8_img, u32_img_size);
    CHECK(0 == s32_ret,
          "写入应成功（回读只验 %u 字节，而非整个 %u 字节分区）",
          u32_img_size, u32_part_size);

    /* 校验内容 */
    {
        uint8_t *pu8_read = (uint8_t *)malloc(u32_img_size);

        pst_file = fopen(TMP_PART, "rb");
        if ((NULL != pst_file) && (NULL != pu8_read))
        {
            size_t st_got = fread(pu8_read, 1u, u32_img_size, pst_file);
            CHECK(u32_img_size == st_got, "回读短读 %zu", st_got);
            CHECK(0 == memcmp(pu8_read, pu8_img, u32_img_size),
                  "写入的内容与镜像不符");
        }
        (void)fclose(pst_file);
        free(pu8_read);
    }

    /* ota_partition_matches：一致 → 0 */
    s32_ret = ota_partition_matches(TMP_PART, pu8_img, u32_img_size);
    CHECK(0 == s32_ret, "内容一致时应返回 0，实得 %d", s32_ret);

    /* ota_partition_matches：不一致 → 1（注意不是 -1，不是 0）*/
    pu8_img[100] ^= 0xFFu;
    s32_ret = ota_partition_matches(TMP_PART, pu8_img, u32_img_size);
    CHECK(1 == s32_ret, "内容不一致时应返回 1，实得 %d", s32_ret);
    pu8_img[100] ^= 0xFFu;      /* 改回来 */

    /* 写入失败路径：分区路径不存在 */
    s32_ret = ota_write_partition("/tmp/ut_no_such_part", pu8_img, u32_img_size);
    CHECK(-1 == s32_ret, "不存在的分区应失败，实得 %d", s32_ret);

    /* 参数校验：size=0 应被拒 */
    s32_ret = ota_write_partition(TMP_PART, pu8_img, 0u);
    CHECK(-1 == s32_ret, "size=0 应被拒，实得 %d", s32_ret);

    free(pu8_img);
    (void)remove(TMP_PART);
    return;
}

/* ================================================================
 * ④ ota_partition_used_size（差分升级的 base 长度）
 * ================================================================ */

static void test_used_size(void)
{
    /* ★★ 这一条测的是"扫描方向"。
     *   镜像内部**本来就有零字节** —— 如果实现从前往后扫到第一个零
     *   就返回，会得出一个远小于真实值的长度。
     *   这里在镜像前部埋零字节，后部放数据，专门验证实现是从后往前扫。*/
    const uint32_t u32_part_size = 16u * 1024u;
    const uint32_t u32_data_end  = 5000u;   /* 数据实到 5000 字节 */
    uint8_t       *pu8_part;
    FILE          *pst_file;
    uint64_t       u64_size = 0u;
    int32_t        s32_ret;

    printf("\n--- ④ 分区有效长度（差分 base 用）---\n");

    pu8_part = (uint8_t *)calloc(u32_part_size, 1u);    /* 全零 */
    CHECK(NULL != pu8_part, "分配失败");
    if (NULL == pu8_part)
    {
        return;
    }

    /* 前 5000 字节放数据，其中**第 100 字节故意是零**
     * （模拟镜像内部的零字节，如对齐 padding）*/
    for (uint32_t i = 0u; i < u32_data_end; i++)
    {
        pu8_part[i] = (uint8_t)((i % 251u) + 1u);
    }
    pu8_part[100] = 0x00u;      /* ★ 内部的零字节 */
    pu8_part[4999] = 0x01u;     /* 最后一个非零 */

    pst_file = fopen(TMP_PART, "wb");
    if (NULL != pst_file)
    {
        (void)fwrite(pu8_part, 1u, u32_part_size, pst_file);
        (void)fclose(pst_file);
    }

    s32_ret = ota_partition_used_size(TMP_PART, &u64_size);
    CHECK(0 == s32_ret, "used_size 应成功，实得 %d", s32_ret);
    CHECK(u32_data_end == u64_size,
          "有效长度 = %llu，期望 %u（若是 100 说明从头扫到第一个零，方向错了）",
          (unsigned long long)u64_size, u32_data_end);

    /* 全零分区 → 报错（不是返回 0 长度）*/
    memset(pu8_part, 0, u32_part_size);
    pst_file = fopen(TMP_PART, "wb");
    if (NULL != pst_file)
    {
        (void)fwrite(pu8_part, 1u, u32_part_size, pst_file);
        (void)fclose(pst_file);
    }
    s32_ret = ota_partition_used_size(TMP_PART, &u64_size);
    CHECK(-1 == s32_ret, "全零分区应报错，实得 %d", s32_ret);

    free(pu8_part);
    (void)remove(TMP_PART);

    /* ---- 边界：数据恰好结束在"扫描块"的边界上 ----
     * ★ 实现在内部按 64KB 块从后往前扫。前一个用例的"分区"只有 16KB
     *   （小于一个扫描块），走不到"多块扫描"的路径，
     *   所以这里必须单独造一个**大于扫描块**的分区。
     *   我第一版直接在小缓冲区里写下标 65535 → 堆越界。*/
    {
        const uint32_t u32_big_part = 192u * 1024u;   /* 3 个扫描块 */
        uint32_t       u32_mark_at  = (64u * 1024u) - 1u;  /* 第一块最后一字节 */
        uint8_t       *pu8_big = (uint8_t *)calloc(u32_big_part, 1u);

        CHECK(NULL != pu8_big, "分配大分区缓冲失败");
        if (NULL != pu8_big)
        {
            pu8_big[u32_mark_at] = 0x7Fu;   /* 只在这一处放非零 */

            pst_file = fopen(TMP_PART, "wb");
            if (NULL != pst_file)
            {
                (void)fwrite(pu8_big, 1u, u32_big_part, pst_file);
                (void)fclose(pst_file);
            }

            u64_size = 0u;
            s32_ret = ota_partition_used_size(TMP_PART, &u64_size);
            CHECK(0 == s32_ret, "边界场景应成功，实得 %d", s32_ret);
            CHECK((uint64_t)(u32_mark_at + 1u) == u64_size,
                  "有效长度 = %llu，期望 %u",
                  (unsigned long long)u64_size, u32_mark_at + 1u);

            free(pu8_big);
        }
        (void)remove(TMP_PART);
    }

    return;
}

/* ================================================================
 * ⑤ 分区备份
 * ================================================================ */

static void test_backup(void)
{
    const char *str_bak = "/tmp/ut_ota_backup.img";
    const uint32_t u32_part_size = 4096u;
    uint8_t    *pu8_part;
    int32_t     s32_ret;
    FILE       *pst_file;
    off_t       s64_bak_size;

    printf("\n--- ⑤ 分区备份 ---\n");

    pu8_part = make_image(u32_part_size, 9u);
    pst_file = fopen(TMP_PART, "wb");
    if (NULL != pst_file)
    {
        (void)fwrite(pu8_part, 1u, u32_part_size, pst_file);
        (void)fclose(pst_file);
    }

    s32_ret = ota_backup_partition(TMP_PART, str_bak);
    CHECK(0 == s32_ret, "备份应成功，实得 %d", s32_ret);

    /* 备份文件大小必须等于分区大小（不是有效数据长度）——
     * 恢复时用 dd 直接写回，长度必须一致
     * ★ 这里是先写的测试假设、再验证实现：我改实现去满足它，
     *   因为"恢复用 dd 需要等长"是真实需求。*/
    pst_file = fopen(str_bak, "rb");
    CHECK(NULL != pst_file, "备份文件应存在");
    if (NULL != pst_file)
    {
        (void)fseeko(pst_file, 0, SEEK_END);
        s64_bak_size = ftello(pst_file);
        CHECK((off_t)u32_part_size == s64_bak_size,
              "备份大小 %ld，期望 %u（dd 恢复需要等长）",
              (long)s64_bak_size, u32_part_size);
        (void)fclose(pst_file);
    }

    /* 备份内容一致 */
    {
        uint8_t *pu8_bak = (uint8_t *)malloc(u32_part_size);
        pst_file = fopen(str_bak, "rb");
        if ((NULL != pst_file) && (NULL != pu8_bak))
        {
            size_t st_got = fread(pu8_bak, 1u, u32_part_size, pst_file);
            CHECK(u32_part_size == st_got, "读备份短读 %zu", st_got);
            CHECK(0 == memcmp(pu8_bak, pu8_part, u32_part_size),
                  "备份内容与原分区不一致");
        }
        (void)fclose(pst_file);
        free(pu8_bak);
    }

    /* 源不存在 → 失败 */
    CHECK(-1 == ota_backup_partition("/tmp/ut_no_part_xyz", str_bak),
          "源不存在应失败");

    free(pu8_part);
    (void)remove(TMP_PART);
    (void)remove(str_bak);
    return;
}

/* ================================================================ */

int main(void)
{
    printf("================================================\n");
    printf("  ota_pkg 单测\n");
    printf("================================================\n");

    test_parse_and_extract();
    test_has_item_and_capacity();
    test_corrupt_pkg_rejected();
    test_encrypted_format_edges();
    test_write_partition_and_verify();
    test_used_size();
    test_backup();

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
