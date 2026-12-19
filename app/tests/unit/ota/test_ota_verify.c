/* ============================================================================
 * test_ota_verify.c —— OTA 包签名验签单测
 * ============================================================================
 *
 * ★★ 验签是最不能"大概对"的模块：它的错误有两种，都是灾难级 ——
 *
 *   · 假阴性（好包被拒）→ 设备永远无法升级，现场会去查服务端/网络，
 *     排查方向全错
 *   · 假阳性（坏包被接受）→ **任意远程代码执行**（OTA 写 boot/rootfs
 *     并在重启后执行）。这是整个系统的最高风险点。
 *
 *   所以测试必须同时覆盖正例和**多种负例**：
 *     ① 正确签名的包 → 必须通过
 *     ② 改一个字节的数据 → 必须拒绝
 *     ③ 改一个字节的包头（含 MD5 字段）→ 必须拒绝  ← 证明包头也在签名范围内
 *     ④ 改签名本身 → 必须拒绝
 *     ⑤ 用【别的私钥】签的包 → 必须拒绝        ← 证明公钥确实参与验证
 *     ⑥ 截断的包（下载不完整）→ 报"格式错误"而非"签名不匹配"
 *     ⑦ 未签名的包（sig_size=0）→ 报"格式错误"
 *     ⑧ 硬件型号不匹配 → 必须拒绝
 *
 * ★ 密钥**在测试运行时现场生成**（调用 openssl CLI），不复用任何仓库里的密钥。
 *   这样测试独立于实现，也不会把私钥固化进仓库。
 *   （旧项目的私钥曾泄漏进 git 历史，这个教训必须落到做法上。）
 *
 * ★ 编译运行见 tools/run_unit_tests.sh 的 ota_verify_test 条目。
 *   需要 -lcrypto。
 * ============================================================================
 */

#include "lib/ota/ota_verify.h"
#include "lib/ota/ota_pkg.h"
#include "lib/ota/ota_md5.h"
#include "lib/log/cam_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 测试专用：把内置公钥"换成"现场生成的，以便验证正例。
 * ★ 做法：不用内置公钥走 ota_verify_pkg()，而是用 ota_verify_pkg_ex()
 *   显式传入现场生成的公钥 —— 这样内置公钥的正确性由 selftest 单独覆盖。*/
#include "lib/ota/keys/ota_public_key.h"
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

/* ============================ 测试密钥与包 ============================ */

#define KEY_DIR      "/tmp/ut_ota_keys"
#define KEY_A_PRIV   KEY_DIR "/a_private.pem"
#define KEY_A_DER    KEY_DIR "/a_public.der"
#define KEY_B_PRIV   KEY_DIR "/b_private.pem"
#define KEY_B_DER    KEY_DIR "/b_public.der"
#define PKG_PATH     "/tmp/ut_ota_verify_pkg.bin"
#define CMD_BUF      512

/**
 * @brief   跑一条 shell 命令，返回其退出码（失败会打印）
 */
static int32_t run_cmd(const char *str_cmd)
{
    int32_t s32_rc = system(str_cmd);

    if (0 != s32_rc)
    {
        printf("  （命令失败 rc=%d: %s）\n", s32_rc, str_cmd);
    }
    return s32_rc;
}

/**
 * @brief   现场生成两对 RSA-2048 密钥（A 用于正常签名，B 用于"别的私钥"负例）
 * @return  0 成功；-1 失败
 */
static int32_t setup_keys(void)
{
    char str_cmd[CMD_BUF];

    (void)snprintf(str_cmd, sizeof(str_cmd), "mkdir -p %s", KEY_DIR);
    if (0 != run_cmd(str_cmd))
    {
        return -1;
    }

    /* A 对 */
    (void)snprintf(str_cmd, sizeof(str_cmd),
                   "openssl genrsa -out %s 2048 2>/dev/null", KEY_A_PRIV);
    if (0 != run_cmd(str_cmd))
    {
        return -1;
    }
    (void)snprintf(str_cmd, sizeof(str_cmd),
                   "openssl rsa -in %s -pubout -outform DER -out %s 2>/dev/null",
                   KEY_A_PRIV, KEY_A_DER);
    if (0 != run_cmd(str_cmd))
    {
        return -1;
    }

    /* B 对 */
    (void)snprintf(str_cmd, sizeof(str_cmd),
                   "openssl genrsa -out %s 2048 2>/dev/null", KEY_B_PRIV);
    if (0 != run_cmd(str_cmd))
    {
        return -1;
    }
    (void)snprintf(str_cmd, sizeof(str_cmd),
                   "openssl rsa -in %s -pubout -outform DER -out %s 2>/dev/null",
                   KEY_B_PRIV, KEY_B_DER);
    if (0 != run_cmd(str_cmd))
    {
        return -1;
    }

    return 0;
}

/**
 * @brief   读文件到内存（malloc）
 * @return  0 成功；-1 失败
 */
static int32_t read_file(const char *str_path, uint8_t **ppu8_data,
                         uint32_t *pu32_size)
{
    FILE    *pst_file;
    long     s64_len;
    uint8_t *pu8_buf;

    pst_file = fopen(str_path, "rb");
    if (NULL == pst_file)
    {
        return -1;
    }
    (void)fseek(pst_file, 0, SEEK_END);
    s64_len = ftell(pst_file);
    (void)fseek(pst_file, 0, SEEK_SET);

    if (s64_len <= 0)
    {
        (void)fclose(pst_file);
        return -1;
    }

    pu8_buf = (uint8_t *)malloc((size_t)s64_len);
    if (NULL == pu8_buf)
    {
        (void)fclose(pst_file);
        return -1;
    }
    if ((size_t)s64_len != fread(pu8_buf, 1u, (size_t)s64_len, pst_file))
    {
        free(pu8_buf);
        (void)fclose(pst_file);
        return -1;
    }
    (void)fclose(pst_file);

    *ppu8_data = pu8_buf;
    *pu32_size = (uint32_t)s64_len;

    return 0;
}

/**
 * @brief   造一个"包 body"（包头 208 字节 + 两个子镜像）并写文件
 * @param   str_path     输出路径
 * @param   str_hw       包头里的 hw_type
 * @param   u32_pad      body 尾部额外填充字节数（用于验证流式跨越缓冲边界）
 * @return  body 长度（不含签名区）；0 表示失败
 * @note    ★ 用**独立实现**构造（硬编码 208/48/40），不走 ota_pkg.c 的常量，
 *          避免"自己验自己"。格式正确性由 ota_pkg_test 覆盖，
 *          这里只关心"签名是否能发现任何改动"。
 */
static uint32_t make_body(const char *str_path, const char *str_hw,
                          uint32_t u32_pad)
{
    const uint32_t u32_boot_size   = 4096u;
    const uint32_t u32_rootfs_size = 20000u;
    uint8_t       *pu8_boot;
    uint8_t       *pu8_rootfs;
    uint8_t        au8_hdr[208];
    uint8_t       *pu8_pad;
    FILE          *pst_file;
    uint32_t       u32_off;
    int32_t        s32_i;

    pu8_boot   = (uint8_t *)malloc(u32_boot_size);
    pu8_rootfs = (uint8_t *)malloc(u32_rootfs_size);
    if ((NULL == pu8_boot) || (NULL == pu8_rootfs))
    {
        free(pu8_boot);
        free(pu8_rootfs);
        return 0u;
    }

    for (s32_i = 0; s32_i < (int32_t)u32_boot_size; s32_i++)
    {
        pu8_boot[s32_i] = (uint8_t)((s32_i * 3) & 0xFF);
    }
    for (s32_i = 0; s32_i < (int32_t)u32_rootfs_size; s32_i++)
    {
        pu8_rootfs[s32_i] = (uint8_t)((s32_i * 5 + 1) & 0xFF);
    }

    (void)memset(au8_hdr, 0, sizeof(au8_hdr));
    (void)memcpy(&au8_hdr[0], "RKOTA01\0", 8u);
    (void)memcpy(&au8_hdr[8], "9.9.9", 5u);
    (void)memcpy(&au8_hdr[24], str_hw, strlen(str_hw));

    u32_off = 208u + u32_boot_size + u32_rootfs_size + u32_pad;

    /* pkg_size（含 pad）*/
    (void)memcpy(&au8_hdr[40], &u32_off, 4u);
    {
        uint32_t u32_cnt = 2u;

        (void)memcpy(&au8_hdr[44], &u32_cnt, 4u);
    }

    /* item 0 = boot */
    {
        uint8_t  au8_md5[16];
        uint32_t u32_item_off = 208u;

        (void)memcpy(&au8_hdr[48], "boot", 5u);
        (void)memcpy(&au8_hdr[48 + 16], &u32_item_off, 4u);
        (void)memcpy(&au8_hdr[48 + 20], &u32_boot_size, 4u);
        ota_md5_buffer(pu8_boot, u32_boot_size, au8_md5);
        (void)memcpy(&au8_hdr[48 + 24], au8_md5, 16u);
    }

    /* item 1 = rootfs */
    {
        uint8_t  au8_md5[16];
        uint32_t u32_item_off = 208u + u32_boot_size;

        (void)memcpy(&au8_hdr[88], "rootfs", 7u);
        (void)memcpy(&au8_hdr[88 + 16], &u32_item_off, 4u);
        (void)memcpy(&au8_hdr[88 + 20], &u32_rootfs_size, 4u);
        ota_md5_buffer(pu8_rootfs, u32_rootfs_size, au8_md5);
        (void)memcpy(&au8_hdr[88 + 24], au8_md5, 16u);
    }

    pst_file = fopen(str_path, "wb");
    if (NULL == pst_file)
    {
        free(pu8_boot);
        free(pu8_rootfs);
        return 0u;
    }

    (void)fwrite(au8_hdr, 1u, 208u, pst_file);
    (void)fwrite(pu8_boot, 1u, u32_boot_size, pst_file);
    (void)fwrite(pu8_rootfs, 1u, u32_rootfs_size, pst_file);

    /* pad：用于验证"签名对象跨越读缓冲边界"时也正确。
     * ★ 这是必要的：实现用 256KB 缓冲，若 body 远小于缓冲，
     *   就永远走不到"多次 fread"的路径。
     *   这里传 pad=600000（> 256KB）可以强制走多次循环。*/
    if (u32_pad > 0u)
    {
        pu8_pad = (uint8_t *)malloc(u32_pad);
        if (NULL == pu8_pad)
        {
            (void)fclose(pst_file);
            free(pu8_boot);
            free(pu8_rootfs);
            return 0u;
        }
        for (s32_i = 0; s32_i < (int32_t)u32_pad; s32_i++)
        {
            pu8_pad[s32_i] = (uint8_t)((s32_i * 11 + 3) & 0xFF);
        }
        (void)fwrite(pu8_pad, 1u, u32_pad, pst_file);
        free(pu8_pad);
    }

    (void)fclose(pst_file);
    free(pu8_boot);
    free(pu8_rootfs);

    return u32_off;
}

/**
 * @brief   对已存在的包文件追加签名（用指定私钥）
 * @param   str_pkg_path  包路径（body 已存在）
 * @param   u32_body_len  body 长度
 * @param   str_priv_key  私钥路径
 * @return  0 成功；-1 失败
 */
static int32_t sign_pkg(const char *str_pkg_path, uint32_t u32_body_len,
                        const char *str_priv_key)
{
    char str_cmd[CMD_BUF];
    char str_sig_path[128];
    char str_tmp[128];
    uint8_t *pu8_sig = NULL;
    uint32_t u32_sig_len = 0u;
    FILE    *pst_out;
    uint8_t  au8_sig_size_le[4];
    int32_t  s32_ret = -1;

    (void)snprintf(str_sig_path, sizeof(str_sig_path), "%s.sig", str_pkg_path);
    (void)snprintf(str_tmp, sizeof(str_tmp), "%s.body", str_pkg_path);

    /* ① 把 body 部分单独截出来（openssl dgst 对整个文件算，我们只要 body）*/
    (void)snprintf(str_cmd, sizeof(str_cmd),
                   "dd if=%s of=%s bs=1 count=%u 2>/dev/null",
                   str_pkg_path, str_tmp, u32_body_len);
    if (0 != run_cmd(str_cmd))
    {
        return -1;
    }

    /* ② 用私钥对 body 做 SHA256 + RSA 签名 */
    (void)snprintf(str_cmd, sizeof(str_cmd),
                   "openssl dgst -sha256 -sign %s -out %s %s 2>/dev/null",
                   str_priv_key, str_sig_path, str_tmp);
    if (0 != run_cmd(str_cmd))
    {
        (void)remove(str_tmp);
        return -1;
    }
    (void)remove(str_tmp);

    /* ③ 读签名并追加 [sig_size u32][sig 256] */
    if (0 != read_file(str_sig_path, &pu8_sig, &u32_sig_len))
    {
        (void)remove(str_sig_path);
        return -1;
    }
    if (OTA_SIG_SIZE != u32_sig_len)
    {
        printf("  （签名长度 %u 不是 %u）\n", u32_sig_len, OTA_SIG_SIZE);
        free(pu8_sig);
        (void)remove(str_sig_path);
        return -1;
    }

    /* 小端写 256 */
    au8_sig_size_le[0] = (uint8_t)(u32_sig_len & 0xFFu);
    au8_sig_size_le[1] = (uint8_t)((u32_sig_len >> 8) & 0xFFu);
    au8_sig_size_le[2] = (uint8_t)((u32_sig_len >> 16) & 0xFFu);
    au8_sig_size_le[3] = (uint8_t)((u32_sig_len >> 24) & 0xFFu);

    pst_out = fopen(str_pkg_path, "ab");
    if (NULL != pst_out)
    {
        (void)fwrite(au8_sig_size_le, 1u, 4u, pst_out);
        (void)fwrite(pu8_sig, 1u, u32_sig_len, pst_out);
        (void)fclose(pst_out);
        s32_ret = 0;
    }

    free(pu8_sig);
    (void)remove(str_sig_path);

    return s32_ret;
}

/**
 * @brief   造一个已签名的完整包
 * @return  0 成功；-1 失败
 */
static int32_t build_signed_pkg(const char *str_hw, uint32_t u32_pad,
                                const char *str_priv_key)
{
    uint32_t u32_body_len = make_body(PKG_PATH, str_hw, u32_pad);

    if (0u == u32_body_len)
    {
        return -1;
    }

    return sign_pkg(PKG_PATH, u32_body_len, str_priv_key);
}

/**
 * @brief   改包里的某一个字节
 */
static void flip_byte(const char *str_path, uint32_t u32_offset)
{
    FILE   *pst_file = fopen(str_path, "r+b");
    int32_t s32_val;

    if (NULL == pst_file)
    {
        return;
    }
    if (0 != fseek(pst_file, (long)u32_offset, SEEK_SET))
    {
        (void)fclose(pst_file);
        return;
    }
    s32_val = fgetc(pst_file);
    if (EOF != s32_val)
    {
        (void)fseek(pst_file, (long)u32_offset, SEEK_SET);
        (void)fputc((s32_val ^ 0xFF) & 0xFF, pst_file);
    }
    (void)fclose(pst_file);

    return;
}

/* ================================================================
 * ① 自检（内置公钥可用性）
 * ================================================================ */

static void test_selftest(void)
{
    printf("\n--- ① 内置公钥自检 ---\n");

    /* 内置公钥存在且能被 OpenSSL 解析 */
    CHECK(294u == gu32_ota_public_key_der_len ||
          (0u < gu32_ota_public_key_der_len &&
           gu32_ota_public_key_der_len < 1024u),
          "内置公钥长度 %u 不合理（RSA-2048 SPKI 应约 294 字节）",
          gu32_ota_public_key_der_len);

    /* ★ DER 必须是 SEQUENCE：首字节 0x30。
     *   若生成脚本出错（比如把 PEM 文本嵌进来），首字节会是 'M'(0x4D)，
     *   自检就会失败 —— 这正是它要抓的问题。*/
    CHECK(0x30u == gau8_ota_public_key_der[0],
          "内置公钥首字节 = 0x%02X，期望 0x30（DER SEQUENCE）"
          " —— 头文件生成有问题",
          gau8_ota_public_key_der[0]);

    CHECK(OTA_VERIFY_OK == ota_verify_selftest(),
          "内置公钥自检应通过，实得 %d", ota_verify_selftest());

    return;
}

/* ================================================================
 * ② 正例：正确签名的包必须通过
 * ================================================================ */

static void test_positive(void)
{
    uint8_t *pu8_der = NULL;
    uint32_t u32_der_len = 0u;
    int32_t  s32_ret;

    printf("\n--- ② 正例（正确签名）---\n");

    if (0 != read_file(KEY_A_DER, &pu8_der, &u32_der_len))
    {
        printf("  SKIP 读公钥失败\n");
        return;
    }

    /* ---- 2a. 小包（body 远小于 256KB 缓冲）---- */
    if (0 == build_signed_pkg("RV1126B", 0u, KEY_A_PRIV))
    {
        s32_ret = ota_verify_pkg_ex(PKG_PATH, pu8_der, u32_der_len, "RV1126B");
        CHECK(OTA_VERIFY_OK == s32_ret,
              "正确签名的包应通过，实得 %d", s32_ret);
    }
    else
    {
        CHECK(0, "构造签名包失败");
    }

    /* ---- 2b. ★ 大包（body > 256KB → 强制走多次 fread 的流式路径）----
     *   这一条很重要：若流式实现只处理了"第一次读"就 Finish，
     *   小包场景能过、大包会失败。*/
    if (0 == build_signed_pkg("RV1126B", 600000u, KEY_A_PRIV))
    {
        s32_ret = ota_verify_pkg_ex(PKG_PATH, pu8_der, u32_der_len, "RV1126B");
        CHECK(OTA_VERIFY_OK == s32_ret,
              "大包（body>256KB，跨读缓冲）应通过，实得 %d", s32_ret);
    }
    else
    {
        CHECK(0, "构造大签名包失败");
    }

    /* ---- 2c. 传 NULL 期望型号 → 跳过型号检查 ---- */
    if (0 == build_signed_pkg("ANYTHING", 0u, KEY_A_PRIV))
    {
        s32_ret = ota_verify_pkg_ex(PKG_PATH, pu8_der, u32_der_len, NULL);
        CHECK(OTA_VERIFY_OK == s32_ret,
              "hw_type 传 NULL 时应跳过检查并通过，实得 %d", s32_ret);
    }

    free(pu8_der);
    return;
}

/* ================================================================
 * ③ 负例：任何改动都必须被拒
 * ================================================================ */

static void test_negative_tampering(void)
{
    uint8_t *pu8_der = NULL;
    uint32_t u32_der_len = 0u;
    uint32_t u32_body_len;
    int32_t  s32_ret;

    printf("\n--- ③ 负例（篡改检测）---\n");

    if (0 != read_file(KEY_A_DER, &pu8_der, &u32_der_len))
    {
        printf("  SKIP 读公钥失败\n");
        return;
    }

    /* ---- 3a. 改镜像数据的一个字节（偏移 500，落在 boot 镜像里）---- */
    u32_body_len = make_body(PKG_PATH, "RV1126B", 0u);
    if ((0u != u32_body_len) && (0 == sign_pkg(PKG_PATH, u32_body_len, KEY_A_PRIV)))
    {
        /* 先确认未改动时能通过 */
        CHECK(OTA_VERIFY_OK ==
                  ota_verify_pkg_ex(PKG_PATH, pu8_der, u32_der_len, "RV1126B"),
              "（前置）未改动时应通过");

        flip_byte(PKG_PATH, 500u);
        s32_ret = ota_verify_pkg_ex(PKG_PATH, pu8_der, u32_der_len, "RV1126B");
        CHECK(OTA_VERIFY_ERR_MISMATCH == s32_ret,
              "改了镜像数据应报 MISMATCH，实得 %d", s32_ret);
    }

    /* ---- 3b. ★★ 改【包头】里一个字节（版本号字段偏移 8）----
     *   这条证明"包头也在签名范围内"。
     *   若实现只签镜像数据（不签包头），攻击者就能改包头里的 MD5
     *   来匹配篡改后的数据 —— MD5 校验形同虚设。*/
    u32_body_len = make_body(PKG_PATH, "RV1126B", 0u);
    if ((0u != u32_body_len) && (0 == sign_pkg(PKG_PATH, u32_body_len, KEY_A_PRIV)))
    {
        flip_byte(PKG_PATH, 8u);        /* 版本号 '9' → 变一个字节 */
        s32_ret = ota_verify_pkg_ex(PKG_PATH, pu8_der, u32_der_len, "RV1126B");
        CHECK(OTA_VERIFY_ERR_MISMATCH == s32_ret,
              "改了包头应报 MISMATCH（证明包头在签名范围内），实得 %d",
              s32_ret);
    }

    /* ---- 3c. ★★ 改【包头里的 MD5 字段】（item 0 的 md5，偏移 48+24=72）----
     *   这是最"有威胁"的改动：它让 MD5 校验与篡改后的数据匹配。
     *   只有"包头被签名覆盖"才能挡住它。*/
    u32_body_len = make_body(PKG_PATH, "RV1126B", 0u);
    if ((0u != u32_body_len) && (0 == sign_pkg(PKG_PATH, u32_body_len, KEY_A_PRIV)))
    {
        flip_byte(PKG_PATH, 72u);
        s32_ret = ota_verify_pkg_ex(PKG_PATH, pu8_der, u32_der_len, "RV1126B");
        CHECK(OTA_VERIFY_ERR_MISMATCH == s32_ret,
              "改了包头里的 MD5 字段应报 MISMATCH，实得 %d", s32_ret);
    }

    /* ---- 3d. 改签名本身 ---- */
    u32_body_len = make_body(PKG_PATH, "RV1126B", 0u);
    if ((0u != u32_body_len) && (0 == sign_pkg(PKG_PATH, u32_body_len, KEY_A_PRIV)))
    {
        /* 签名在 body 之后 4 字节处，长度 256 → 改中间一个字节 */
        flip_byte(PKG_PATH, u32_body_len + 4u + 128u);
        s32_ret = ota_verify_pkg_ex(PKG_PATH, pu8_der, u32_der_len, "RV1126B");
        CHECK(OTA_VERIFY_ERR_MISMATCH == s32_ret,
              "改了签名应报 MISMATCH，实得 %d", s32_ret);
    }

    /* ---- 3e. ★★ 换【另一对密钥】签的包 → 必须拒绝 ----
     *   这条证明"公钥确实参与了验证"，而不是只比对摘要长度之类。*/
    u32_body_len = make_body(PKG_PATH, "RV1126B", 0u);
    if ((0u != u32_body_len) && (0 == sign_pkg(PKG_PATH, u32_body_len, KEY_B_PRIV)))
    {
        /* 用 A 的公钥去验 B 签的包 → 必须失败 */
        s32_ret = ota_verify_pkg_ex(PKG_PATH, pu8_der, u32_der_len, "RV1126B");
        CHECK(OTA_VERIFY_ERR_MISMATCH == s32_ret,
              "用别的私钥签的包应报 MISMATCH，实得 %d", s32_ret);

        /* 用 B 的公钥去验 B 签的包 → 应该通过（反向确认签名本身是好的）*/
        {
            uint8_t *pu8_der_b = NULL;
            uint32_t u32_der_b_len = 0u;

            if (0 == read_file(KEY_B_DER, &pu8_der_b, &u32_der_b_len))
            {
                s32_ret = ota_verify_pkg_ex(PKG_PATH, pu8_der_b,
                                            u32_der_b_len, "RV1126B");
                CHECK(OTA_VERIFY_OK == s32_ret,
                      "用配对的公钥验应通过（证明签名本身有效），实得 %d",
                      s32_ret);
                free(pu8_der_b);
            }
        }
    }

    /* ---- 3f. 硬件型号不匹配 ---- */
    u32_body_len = make_body(PKG_PATH, "RV1126BX", 0u);     /* 注意结尾多一个 X */
    if ((0u != u32_body_len) && (0 == sign_pkg(PKG_PATH, u32_body_len, KEY_A_PRIV)))
    {
        s32_ret = ota_verify_pkg_ex(PKG_PATH, pu8_der, u32_der_len, "RV1126B");
        CHECK(OTA_VERIFY_ERR_HW == s32_ret,
              "hw_type 不匹配应报 HW 错误，实得 %d", s32_ret);

        /* ★★ 这条是关键：期望串是包内型号的【前缀】时也必须拒绝。
         *   若实现用 strncmp(包内, 期望, strlen(期望)) 就会漏过 ——
         *   那意味着"RV1126BX 的固件能被刷进 RV1126B"。*/
        s32_ret = ota_verify_pkg_ex(PKG_PATH, pu8_der, u32_der_len, "RV1126");
        CHECK(OTA_VERIFY_ERR_HW == s32_ret,
              "期望型号是包内型号的前缀时也应拒绝（不能用前缀比较），"
              "实得 %d", s32_ret);
    }

    free(pu8_der);
    return;
}

/* ================================================================
 * ④ 负例：格式/IO 错误必须与"签名不匹配"区分开
 * ================================================================ */

static void test_format_errors(void)
{
    uint8_t *pu8_der = NULL;
    uint32_t u32_der_len = 0u;
    uint32_t u32_body_len;
    int32_t  s32_ret;

    printf("\n--- ④ 格式/IO 错误（须与 MISMATCH 区分）---\n");

    if (0 != read_file(KEY_A_DER, &pu8_der, &u32_der_len))
    {
        printf("  SKIP 读公钥失败\n");
        return;
    }

    /* ---- 4a. 文件不存在 ---- */
    s32_ret = ota_verify_pkg_ex("/tmp/ut_ota_no_such_pkg_zzz.bin",
                                pu8_der, u32_der_len, "RV1126B");
    CHECK(OTA_VERIFY_ERR_IO == s32_ret,
          "不存在的包应报 IO 错误，实得 %d", s32_ret);

    /* ---- 4b. 未签名的包（body 后面没有签名区）----
     *   ★ 必须报 FORMAT 而不是 MISMATCH：
     *     报 MISMATCH 会让现场以为是"安全事件（被篡改）"，
     *     实际只是"打包时没签名"。两种情况处理方式完全不同。*/
    u32_body_len = make_body(PKG_PATH, "RV1126B", 0u);
    if (0u != u32_body_len)
    {
        s32_ret = ota_verify_pkg_ex(PKG_PATH, pu8_der, u32_der_len, "RV1126B");
        CHECK(OTA_VERIFY_ERR_FORMAT == s32_ret,
              "未签名的包应报 FORMAT（不是 MISMATCH），实得 %d", s32_ret);
    }

    /* ---- 4c. sig_size = 0（打包脚本在私钥缺失时的行为）---- */
    u32_body_len = make_body(PKG_PATH, "RV1126B", 0u);
    if (0u != u32_body_len)
    {
        uint8_t  au8_zero[4] = { 0u, 0u, 0u, 0u };
        uint8_t  au8_dummy[OTA_SIG_SIZE];
        FILE    *pst_file;

        (void)memset(au8_dummy, 0x5Au, sizeof(au8_dummy));
        pst_file = fopen(PKG_PATH, "ab");
        if (NULL != pst_file)
        {
            (void)fwrite(au8_zero, 1u, 4u, pst_file);
            (void)fwrite(au8_dummy, 1u, OTA_SIG_SIZE, pst_file);
            (void)fclose(pst_file);
        }

        s32_ret = ota_verify_pkg_ex(PKG_PATH, pu8_der, u32_der_len, "RV1126B");
        CHECK(OTA_VERIFY_ERR_FORMAT == s32_ret,
              "sig_size=0 应报 FORMAT（明确表示未签名），实得 %d", s32_ret);
    }

    /* ---- 4d. sig_size 是别的值（96 = 非法长度）---- */
    u32_body_len = make_body(PKG_PATH, "RV1126B", 0u);
    if (0u != u32_body_len)
    {
        uint8_t  au8_bad_sz[4] = { 96u, 0u, 0u, 0u };
        uint8_t  au8_dummy[OTA_SIG_SIZE];
        FILE    *pst_file;

        (void)memset(au8_dummy, 0x5Au, sizeof(au8_dummy));
        pst_file = fopen(PKG_PATH, "ab");
        if (NULL != pst_file)
        {
            (void)fwrite(au8_bad_sz, 1u, 4u, pst_file);
            (void)fwrite(au8_dummy, 1u, OTA_SIG_SIZE, pst_file);
            (void)fclose(pst_file);
        }

        s32_ret = ota_verify_pkg_ex(PKG_PATH, pu8_der, u32_der_len, "RV1126B");
        CHECK(OTA_VERIFY_ERR_FORMAT == s32_ret,
              "sig_size=96 应报 FORMAT，实得 %d", s32_ret);
    }

    /* ---- 4e. ★ 包比"包头+签名区"还短 → 报 FORMAT ----
     *   这条是对边界算术的检查：实现里要做
     *   `body_len = file_size - 260`，若 file_size < 260 会下溢。*/
    {
        FILE *pst_file = fopen(PKG_PATH, "wb");

        if (NULL != pst_file)
        {
            uint8_t au8_tiny[100];

            (void)memset(au8_tiny, 0x11u, sizeof(au8_tiny));
            (void)fwrite(au8_tiny, 1u, sizeof(au8_tiny), pst_file);
            (void)fclose(pst_file);
        }

        s32_ret = ota_verify_pkg_ex(PKG_PATH, pu8_der, u32_der_len, "RV1126B");
        CHECK(OTA_VERIFY_ERR_FORMAT == s32_ret,
              "过短的包应报 FORMAT（长度减法下溢防护），实得 %d", s32_ret);
    }

    /* ---- 4f. 空文件 ---- */
    {
        FILE *pst_file = fopen(PKG_PATH, "wb");

        if (NULL != pst_file)
        {
            (void)fclose(pst_file);
        }
        s32_ret = ota_verify_pkg_ex(PKG_PATH, pu8_der, u32_der_len, "RV1126B");
        CHECK(OTA_VERIFY_ERR_FORMAT == s32_ret ||
              OTA_VERIFY_ERR_IO == s32_ret,
              "空文件应报 FORMAT 或 IO，实得 %d", s32_ret);
    }

    /* ---- 4g. 坏公钥（垃圾 DER）→ 报 KEY 错误 ---- */
    {
        uint8_t au8_garbage[64];

        (void)memset(au8_garbage, 0xABu, sizeof(au8_garbage));

        u32_body_len = make_body(PKG_PATH, "RV1126B", 0u);
        if ((0u != u32_body_len) &&
            (0 == sign_pkg(PKG_PATH, u32_body_len, KEY_A_PRIV)))
        {
            s32_ret = ota_verify_pkg_ex(PKG_PATH, au8_garbage,
                                        sizeof(au8_garbage), "RV1126B");
            CHECK(OTA_VERIFY_ERR_KEY == s32_ret,
                  "坏公钥应报 KEY 错误（区别于包的问题），实得 %d", s32_ret);
        }
    }

    /* ---- 4h. 参数校验 ---- */
    CHECK(OTA_VERIFY_ERR_IO == ota_verify_pkg_ex(NULL, pu8_der, u32_der_len,
                                                 "RV1126B"),
          "包路径 NULL 应报 IO");
    CHECK(OTA_VERIFY_ERR_IO == ota_verify_pkg_ex(PKG_PATH, NULL, u32_der_len,
                                                 "RV1126B"),
          "公钥 NULL 应报 IO");
    CHECK(OTA_VERIFY_ERR_IO == ota_verify_pkg_ex(PKG_PATH, pu8_der, 0u,
                                                 "RV1126B"),
          "公钥长度 0 应报 IO");

    free(pu8_der);
    return;
}

/* ================================================================
 * ⑤ SHA256 hex 辅助
 * ================================================================ */

static void test_sha256_hex(void)
{
    char str_hex[65];

    printf("\n--- ⑤ SHA256 hex ---\n");

    /* 空串的 SHA256（标准值）*/
    CHECK(0 == ota_verify_sha256_hex((const uint8_t *)"", 0u, str_hex),
          "空串 SHA256 应成功");
    CHECK(0 == strcmp(str_hex,
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"),
          "空串 SHA256 = %s（标准值应为 e3b0c442...）", str_hex);

    /* "abc" 的 SHA256（标准值）*/
    CHECK(0 == ota_verify_sha256_hex((const uint8_t *)"abc", 3u, str_hex),
          "\"abc\" SHA256 应成功");
    CHECK(0 == strcmp(str_hex,
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"),
          "\"abc\" SHA256 = %s（标准值应为 ba7816bf...）", str_hex);

    CHECK(-1 == ota_verify_sha256_hex(NULL, 0u, str_hex), "data=NULL 应失败");
    CHECK(-1 == ota_verify_sha256_hex((const uint8_t *)"x", 1u, NULL),
          "out=NULL 应失败");

    return;
}

/* ================================================================ */

int main(void)
{
    printf("================================================\n");
    printf("  ota_verify 单测\n");
    printf("================================================\n");

    (void)remove(PKG_PATH);

    if (0 != setup_keys())
    {
        printf("\n  FATAL 生成测试密钥失败（需要 openssl CLI）\n");
        return 2;
    }

    test_selftest();
    test_positive();
    test_negative_tampering();
    test_format_errors();
    test_sha256_hex();

    /* 清理：私钥不能留在临时目录之外的地方
     * ★ 测试生成的私钥只用于本次运行，用完删掉 ——
     *   避免"测试密钥意外被提交"这类问题（旧项目真实发生过）。*/
    {
        char str_cmd[CMD_BUF];

        (void)snprintf(str_cmd, sizeof(str_cmd), "rm -rf %s", KEY_DIR);
        (void)run_cmd(str_cmd);
    }
    (void)remove(PKG_PATH);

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
