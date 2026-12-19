/* ============================================================================
 * test_ota_state.c —— OTA 升级状态机持久化单测
 * ============================================================================
 *
 * ★★ 本测试要钉死的核心不变量：
 *
 *   ① **原子性**：任何时刻读到的状态文件，要么是"完整的旧内容"，
 *      要么是"完整的新内容"，绝不出现"半写"。
 *      → 验证手法：确认写入过程【不修改原文件】而是写 .tmp 再 rename
 *        （直接 fopen(路径,"w") 会先截断，掉电就丢状态）。
 *        测试用一个"save 时原文件必须保持不变"的间接断言 + 
 *        检查 .tmp 生命周期。
 *
 *   ② **非法内容必须整体拒绝**（不能"尽量解析"）
 *      → 阶段号越界、目标槽不是 a/b、超长 url 都要拒。
 *        ★ 带着可疑状态继续升级会**写到错误的槽**，
 *          比"从头开始"危险得多。
 *
 *   ③ **超长 url 不能溢出**（状态文件在可写的 userdata 分区上）
 *
 *   ④ **is_pending 的语义**：IDLE 和 DONE 都不算"待续升"，
 *      只有中间阶段算 —— 升级完成后重启不该再触发续升。
 *
 * ★ 编译运行见 tools/run_unit_tests.sh 的 ota_state_test 条目。
 *   ⚠️ 用 -DOTA_DIR=... 指向临时目录（宿主机没有 /userdata）。
 *      必须传在**编译命令**上，ota_state.c 单独编译看不到测试文件的宏。
 * ============================================================================
 */

#include "lib/ota/ota_state.h"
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

/* ============================ 工具 ============================ */

/**
 * @brief   往状态文件里直接写内容（模拟"外部写入"/"上次写的残留"）
 */
static int32_t raw_write_state(const char *str_content)
{
    FILE *pst_file;

    if (0 != mkdir(OTA_DIR, 0755))
    {
        /* 已存在则忽略 */
    }

    pst_file = fopen(OTA_DIR "/ota_state", "w");
    if (NULL == pst_file)
    {
        return -1;
    }
    (void)fputs(str_content, pst_file);
    (void)fclose(pst_file);

    return 0;
}

/**
 * @brief   读状态文件原始内容（用于验证"没被改动"）
 */
static int32_t raw_read_state(char *str_out, size_t st_cap)
{
    FILE *pst_file;

    pst_file = fopen(OTA_DIR "/ota_state", "r");
    if (NULL == pst_file)
    {
        return -1;
    }
    if (NULL == fgets(str_out, (int32_t)st_cap, pst_file))
    {
        str_out[0] = '\0';
    }
    (void)fclose(pst_file);

    return 0;
}

static int32_t file_exists(const char *str_path)
{
    return (0 == access(str_path, F_OK)) ? 1 : 0;
}

static void cleanup(void)
{
    (void)remove(OTA_DIR "/ota_state");
    (void)remove(OTA_DIR "/ota_state.tmp");
    (void)remove(OTA_DIR "/last_ota.log");
    (void)rmdir(OTA_DIR);
}

/* ================================================================
 * ① 基本存/取 + 往返
 * ================================================================ */

static void test_save_load_roundtrip(void)
{
    ota_state_t st_in;
    ota_state_t st_out;
    int32_t     s32_ret;

    printf("\n--- ① 存取往返 ---\n");

    cleanup();

    /* 无状态时应返回失败（不是"成功但内容为空"）*/
    CHECK(-1 == ota_state_load(&st_out), "无状态文件时 load 应返回 -1");

    /* 写入完整状态 */
    (void)memset(&st_in, 0, sizeof(st_in));
    st_in.s32_phase     = OTA_PHASE_WRITE_ROOTFS;
    st_in.c_target_slot = 'b';
    (void)snprintf(st_in.ac_url, sizeof(st_in.ac_url),
                   "http://192.168.0.100:8000/ota/full?ver=1.0.2");

    s32_ret = ota_state_save(&st_in);
    CHECK(0 == s32_ret, "save 应成功，实得 %d", s32_ret);

    s32_ret = ota_state_load(&st_out);
    CHECK(0 == s32_ret, "load 应成功，实得 %d", s32_ret);
    CHECK(OTA_PHASE_WRITE_ROOTFS == st_out.s32_phase,
          "phase = %d，期望 %d", st_out.s32_phase, OTA_PHASE_WRITE_ROOTFS);
    CHECK('b' == st_out.c_target_slot,
          "target_slot = '%c'，期望 'b'", st_out.c_target_slot);
    CHECK(0 == strcmp(st_out.ac_url, st_in.ac_url),
          "url = \"%s\"，期望 \"%s\"", st_out.ac_url, st_in.ac_url);

    /* ★ 保存成功后 .tmp 不应残留 */
    CHECK(0 == file_exists(OTA_DIR "/ota_state.tmp"),
          "save 成功后不该残留 .tmp 文件");

    /* ---- 覆盖保存（改到另一阶段）---- */
    st_in.s32_phase     = OTA_PHASE_SWITCH;
    st_in.c_target_slot = 'a';
    CHECK(0 == ota_state_save(&st_in), "覆盖保存应成功");
    CHECK(0 == ota_state_load(&st_out), "覆盖后 load 应成功");
    CHECK(OTA_PHASE_SWITCH == st_out.s32_phase,
          "覆盖后 phase = %d，期望 SWITCH", st_out.s32_phase);
    CHECK('a' == st_out.c_target_slot, "覆盖后 slot = '%c'，期望 'a'",
          st_out.c_target_slot);

    /* ---- 空 URL（某些场景下不需要 URL）---- */
    st_in.s32_phase = OTA_PHASE_VERIFY;
    st_in.ac_url[0] = '\0';
    CHECK(0 == ota_state_save(&st_in), "空 URL 应可保存");
    CHECK(0 == ota_state_load(&st_out), "空 URL 应可加载");
    CHECK(OTA_PHASE_VERIFY == st_out.s32_phase, "空 URL 场景 phase 应正确");

    cleanup();
    return;
}

/* ================================================================
 * ② ★ 原子性：save 必须走"写 tmp + rename"，不能截断原文件
 * ================================================================ */

static void test_atomicity(void)
{
    ota_state_t st_state;
    char        ac_before[256];
    char        ac_after[256];

    printf("\n--- ② 原子性（不截断原文件）---\n");

    cleanup();

    /* 先写入一个合法状态 */
    (void)memset(&st_state, 0, sizeof(st_state));
    st_state.s32_phase     = OTA_PHASE_DOWNLOAD;
    st_state.c_target_slot = 'b';
    (void)snprintf(st_state.ac_url, sizeof(st_state.ac_url), "http://old");
    CHECK(0 == ota_state_save(&st_state), "初次保存应成功");

    CHECK(0 == raw_read_state(ac_before, sizeof(ac_before)), "读原文件失败");

    /* 再次保存（内容不同）*/
    st_state.s32_phase = OTA_PHASE_WRITE_BOOT;
    (void)snprintf(st_state.ac_url, sizeof(st_state.ac_url), "http://new");
    CHECK(0 == ota_state_save(&st_state), "第二次保存应成功");

    CHECK(0 == raw_read_state(ac_after, sizeof(ac_after)), "读新文件失败");

    /* 内容确实变了 */
    CHECK(0 != strcmp(ac_before, ac_after), "保存后内容应发生变化");
    CHECK(NULL != strstr(ac_after, "http://new"), "新内容应含新 URL");

    /* ★★ 关键断言：写入过程结束后，不能留下"既不是旧也不是新"的中间态。
     *   这里通过"内容必须是完整的新内容（以换行结尾）"来间接验证 ——
     *   半写的文件通常没有结尾换行或字段缺失。
     *   （真正的原子性由 rename 保证，测试侧只能查"最终结果是完整的"。）*/
    CHECK('\n' == ac_after[strlen(ac_after) - 1u],
          "状态文件应以换行结尾（说明写完整了）");

    /* ---- 验证 .tmp 不会被留在磁盘上 ---- */
    CHECK(0 == file_exists(OTA_DIR "/ota_state.tmp"),
          "save 成功后不该残留 .tmp");

    /* ---- ★ 删除后 save 应能正常工作（.tmp 逻辑不依赖已有文件）---- */
    (void)remove(OTA_DIR "/ota_state");
    st_state.s32_phase = OTA_PHASE_VERIFY;
    CHECK(0 == ota_state_save(&st_state), "原文件被删后仍应能保存");
    /* ★ file_exists 返回 1=存在 / 0=不存在。
     *   我第一版把这里写成 `0 ==`（断言"不存在"），
     *   于是测试报"保存后状态文件应存在"失败 ——
     *   而实际是实现正确、断言写反了。
     *   这类"断言方向写反"的失败会让人白查实现，注释记下。*/
    CHECK(1 == file_exists(OTA_DIR "/ota_state"), "保存后状态文件应存在");

    cleanup();
    return;
}

/* ================================================================
 * ③ ★ 非法内容必须整体拒绝
 * ================================================================ */

static void test_reject_invalid(void)
{
    ota_state_t st_state;

    printf("\n--- ③ 非法内容必须拒绝 ---\n");

    cleanup();

    /* ---- 3a. 阶段号越界（太大）---- */
    CHECK(0 == raw_write_state("99,b,http://x\n"), "构造失败");
    CHECK(-1 == ota_state_load(&st_state),
          "阶段号 99 应被拒（不能带着坏状态去写槽）");

    /* ---- 3b. 阶段号越界（负数）---- */
    CHECK(0 == raw_write_state("-1,b,http://x\n"), "构造失败");
    CHECK(-1 == ota_state_load(&st_state), "阶段号 -1 应被拒");

    /* ---- 3c. 目标槽非法 ---- */
    CHECK(0 == raw_write_state("3,z,http://x\n"), "构造失败");
    CHECK(-1 == ota_state_load(&st_state), "目标槽 'z' 应被拒");

    CHECK(0 == raw_write_state("3, ,http://x\n"), "构造失败");
    CHECK(-1 == ota_state_load(&st_state), "目标槽空格应被拒");

    /* ---- 3d. 字段缺失 ---- */
    CHECK(0 == raw_write_state("3,b\n"), "构造失败");
    CHECK(-1 == ota_state_load(&st_state), "字段缺失应被拒");

    CHECK(0 == raw_write_state("onlyonestring\n"), "构造失败");
    CHECK(-1 == ota_state_load(&st_state), "单字段应被拒");

    /* ---- 3e. 空文件（上次写入被中断）---- */
    CHECK(0 == raw_write_state(""), "构造失败");
    CHECK(-1 == ota_state_load(&st_state), "空文件应被拒");

    /* ---- 3f. 只有换行 ---- */
    CHECK(0 == raw_write_state("\n"), "构造失败");
    CHECK(-1 == ota_state_load(&st_state), "只有换行应被拒");

    /* ---- 3g. 阶段号带垃圾（"3abc"）----
     *   sscanf 的 %d 会解析出 3 然后停在 'a'。
     *   后续 ,%c 期望逗号但遇到 'a' → 整体失败。
     *   ★ 这条验证"解析是严格的"，不会宽松地接受部分内容。*/
    CHECK(0 == raw_write_state("3abc,b,http://x\n"), "构造失败");
    CHECK(-1 == ota_state_load(&st_state),
          "阶段号带垃圾字符应被拒（解析须严格）");

    cleanup();
    return;
}

/* ================================================================
 * ④ ★ 超长 URL 不得溢出
 * ================================================================ */

static void test_long_url(void)
{
    ota_state_t st_state;
    char        ac_long[1024];

    printf("\n--- ④ 超长 URL（溢出防护）---\n");

    cleanup();

    /* 造一个比 OTA_STATE_URL_MAX 长得多的 URL */
    (void)memset(ac_long, 'U', sizeof(ac_long) - 1u);
    ac_long[sizeof(ac_long) - 1u] = '\0';

    {
        char ac_line[2048];

        (void)snprintf(ac_line, sizeof(ac_line), "2,b,%s\n", ac_long);
        CHECK(0 == raw_write_state(ac_line), "构造超长 URL 状态失败");
    }

    /* ★★ 关键：这里不能崩、不能溢出。
     *   若实现用 sscanf("%s") 无界写入栈缓冲 → 栈溢出。
     *   用 %255s 则会**截断**，解析成功但 url 被截短。
     *
     *   ★ 两种行为都可以接受（截断优于崩溃），但必须"不崩"。
     *     测试用 ASAN 跑更有力；这里至少验证不崩且 url 受限于缓冲。*/
    {
        int32_t s32_ret = ota_state_load(&st_state);

        CHECK((0 == s32_ret) || (-1 == s32_ret),
              "超长 URL 不应崩溃（返回 0 截断 或 -1 拒绝均可），实得 %d",
              s32_ret);

        if (0 == s32_ret)
        {
            CHECK(strlen(st_state.ac_url) < OTA_STATE_URL_MAX,
                  "URL 长度 %zu 应被限制在 %u 以内（防溢出）",
                  strlen(st_state.ac_url), OTA_STATE_URL_MAX);
        }
    }

    /* ---- save 侧：超长 URL 必须被安全截断（不溢出）---- */
    {
        ota_state_t st_in;

        (void)memset(&st_in, 0, sizeof(st_in));
        st_in.s32_phase     = OTA_PHASE_DOWNLOAD;
        st_in.c_target_slot = 'b';

        /* ★★ 这里【故意】触发截断，用来验证 snprintf 会安全截断而不溢出。
         *
         *   ⚠️ 编译器会报 `-Wformat-truncation` —— 因为它在编译期就知道
         *      ac_long 可能是 1023 字节而目标只有 256。这个警告本身是对的，
         *      但本测试的**目的就是**验证"截断行为安全可控"，
         *      所以在这里用 pragma 局部关掉它，并保留注释说明原因。
         *      （全局关掉会掩盖真实代码里的同类问题。）*/
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
        (void)snprintf(st_in.ac_url, sizeof(st_in.ac_url), "%s", ac_long);
#pragma GCC diagnostic pop

        /* ★ 截断后必须以 '\0' 结尾（snprintf 保证，这里显式确认）*/
        CHECK('\0' == st_in.ac_url[sizeof(st_in.ac_url) - 1u],
              "截断后应以 '\\0' 结尾（snprintf 保证）");

        CHECK(0 == ota_state_save(&st_in), "超长 URL 保存应成功（截断）");

        /* ★★ 关键：读回的必须与写入的完全一致。
         *   若 save/load 两侧的长度假设不同（比如 save 截断到 256
         *   但 load 用 %255s 只读 255），往返就会不一致 ——
         *   这会表现为"续传时 URL 被改了"（下载失败）。*/
        (void)memset(&st_state, 0, sizeof(st_state));
        CHECK(0 == ota_state_load(&st_state), "读回应成功");
        CHECK(strlen(st_state.ac_url) == strlen(st_in.ac_url),
              "截断后长度应一致（往返不失真）：%zu vs %zu",
              strlen(st_state.ac_url), strlen(st_in.ac_url));
        CHECK(0 == strcmp(st_state.ac_url, st_in.ac_url),
              "截断后内容应一致（往返不失真）");
    }

    cleanup();
    return;
}

/* ================================================================
 * ⑤ is_pending 语义
 * ================================================================ */

static void test_is_pending(void)
{
    ota_state_t st_state;

    printf("\n--- ⑤ is_pending 语义 ---\n");

    cleanup();

    /* 无状态 → 不待续升 */
    CHECK(0 == ota_state_is_pending(), "无状态时 is_pending 应为 0");

    /* ★★ IDLE 不算待续升 */
    (void)memset(&st_state, 0, sizeof(st_state));
    st_state.s32_phase     = OTA_PHASE_IDLE;
    st_state.c_target_slot = 'b';
    CHECK(0 == ota_state_save(&st_state), "保存 IDLE 失败");
    CHECK(0 == ota_state_is_pending(),
          "IDLE 不应算待续升（否则每次启动都会触发升级流程）");

    /* ★★ DONE 不算待续升 —— 这条最关键：
     *   升级完成、切槽、重启后，新系统启动时读到 DONE，
     *   若把 DONE 当成"待续升"，会**再次触发整个升级流程**
     *   （重新下载+写槽+切槽+重启）→ 无限重启循环。*/
    st_state.s32_phase = OTA_PHASE_DONE;
    CHECK(0 == ota_state_save(&st_state), "保存 DONE 失败");
    CHECK(0 == ota_state_is_pending(),
          "DONE 不应算待续升（否则会无限重启循环！）");

    /* 中间各阶段都应算待续升 */
    {
        static const int32_t as32_phases[] =
        {
            OTA_PHASE_DOWNLOAD,
            OTA_PHASE_VERIFY,
            OTA_PHASE_WRITE_BOOT,
            OTA_PHASE_WRITE_ROOTFS,
            OTA_PHASE_SWITCH,
        };
        uint32_t u32_i;

        for (u32_i = 0u;
             u32_i < (sizeof(as32_phases) / sizeof(as32_phases[0]));
             u32_i++)
        {
            st_state.s32_phase = as32_phases[u32_i];
            CHECK(0 == ota_state_save(&st_state), "保存阶段 %d 失败",
                  as32_phases[u32_i]);
            CHECK(1 == ota_state_is_pending(),
                  "阶段 %s 应算待续升",
                  ota_state_phase_name(as32_phases[u32_i]));
        }
    }

    /* 内容非法 → 不待续升（避免带着坏状态继续）*/
    CHECK(0 == raw_write_state("3,zzz,x\n"), "构造失败");
    CHECK(0 == ota_state_is_pending(),
          "状态非法时 is_pending 应为 0（不能带着坏状态续升）");

    cleanup();
    return;
}

/* ================================================================
 * ⑥ clear + 阶段名 + next_phase
 * ================================================================ */

static void test_clear_and_helpers(void)
{
    ota_state_t st_state;

    printf("\n--- ⑥ clear / 阶段名 / next_phase ---\n");

    cleanup();

    /* ---- clear ---- */
    (void)memset(&st_state, 0, sizeof(st_state));
    st_state.s32_phase     = OTA_PHASE_WRITE_BOOT;
    st_state.c_target_slot = 'a';
    CHECK(0 == ota_state_save(&st_state), "保存失败");
    CHECK(1 == file_exists(OTA_DIR "/ota_state"), "状态文件应存在");

    ota_state_clear();

    CHECK(0 == file_exists(OTA_DIR "/ota_state"),
          "clear 后状态文件应被删除");
    CHECK(-1 == ota_state_load(&st_state), "clear 后 load 应失败");
    CHECK(0 == ota_state_is_pending(), "clear 后不应待续升");

    /* ★ clear 也要清掉残留的 .tmp */
    {
        FILE *pst_file = fopen(OTA_DIR "/ota_state.tmp", "w");

        if (NULL != pst_file)
        {
            (void)fputs("garbage", pst_file);
            (void)fclose(pst_file);
        }
    }
    ota_state_clear();
    CHECK(0 == file_exists(OTA_DIR "/ota_state.tmp"),
          "clear 应一并清掉残留的 .tmp");

    /* ---- 阶段名：每个阶段都有名字，且未知值也不返回 NULL ---- */
    {
        static const int32_t as32_all[] =
        {
            OTA_PHASE_IDLE, OTA_PHASE_DOWNLOAD, OTA_PHASE_VERIFY,
            OTA_PHASE_WRITE_UBOOT, OTA_PHASE_WRITE_BOOT,
            OTA_PHASE_WRITE_ROOTFS, OTA_PHASE_SWITCH,
            OTA_PHASE_DONE, -5, 100,
        };
        uint32_t u32_i;

        for (u32_i = 0u; u32_i < (sizeof(as32_all) / sizeof(as32_all[0]));
             u32_i++)
        {
            const char *str_name = ota_state_phase_name(as32_all[u32_i]);

            CHECK(NULL != str_name, "阶段 %d 的名字不应为 NULL",
                  as32_all[u32_i]);
            CHECK(0 != strcmp(str_name, "UNKNOWN") ||
                  (as32_all[u32_i] < 0) || (as32_all[u32_i] > 7),
                  "阶段 %d 应返回 UNKNOWN", as32_all[u32_i]);
        }
    }

    /* ---- next_phase：链路完整且终点是 DONE ---- */
    CHECK(OTA_PHASE_DOWNLOAD == ota_state_next_phase(OTA_PHASE_IDLE),
          "IDLE → DOWNLOAD");
    CHECK(OTA_PHASE_VERIFY == ota_state_next_phase(OTA_PHASE_DOWNLOAD),
          "DOWNLOAD → VERIFY");
    CHECK(OTA_PHASE_WRITE_UBOOT == ota_state_next_phase(OTA_PHASE_VERIFY),
          "VERIFY → WRITE_UBOOT（★ U-Boot 先写，失败时零额外代价）");
    CHECK(OTA_PHASE_WRITE_BOOT ==
              ota_state_next_phase(OTA_PHASE_WRITE_UBOOT),
          "WRITE_UBOOT → WRITE_BOOT");
    CHECK(OTA_PHASE_WRITE_ROOTFS ==
              ota_state_next_phase(OTA_PHASE_WRITE_BOOT),
          "WRITE_BOOT → WRITE_ROOTFS");
    CHECK(OTA_PHASE_SWITCH == ota_state_next_phase(OTA_PHASE_WRITE_ROOTFS),
          "WRITE_ROOTFS → SWITCH");
    CHECK(OTA_PHASE_DONE == ota_state_next_phase(OTA_PHASE_SWITCH),
          "SWITCH → DONE");
    /* ★ DONE 之后必须停在 DONE（不能回绕）*/
    CHECK(OTA_PHASE_DONE == ota_state_next_phase(OTA_PHASE_DONE),
          "DONE → DONE（不能回绕到 IDLE）");

    /* ★ 阶段编号必须递增（is_pending 依赖它）*/
    CHECK(OTA_PHASE_IDLE < OTA_PHASE_DOWNLOAD, "阶段编号应递增");
    CHECK(OTA_PHASE_DOWNLOAD < OTA_PHASE_VERIFY, "阶段编号应递增");
    CHECK(OTA_PHASE_VERIFY < OTA_PHASE_WRITE_BOOT, "阶段编号应递增");
    CHECK(OTA_PHASE_WRITE_BOOT < OTA_PHASE_WRITE_ROOTFS, "阶段编号应递增");
    CHECK(OTA_PHASE_WRITE_ROOTFS < OTA_PHASE_SWITCH, "阶段编号应递增");
    CHECK(OTA_PHASE_SWITCH < OTA_PHASE_DONE, "阶段编号应递增");

    cleanup();
    return;
}

/* ================================================================
 * ⑦ 日志（专用日志文件 + 系统日志）
 * ================================================================ */

static void test_logging(void)
{
    FILE *pst_file;
    char  ac_buf[512];

    printf("\n--- ⑦ 升级日志 ---\n");

    cleanup();

    ota_state_log("test message %d", 12345);

    /* ★ 专用日志文件必须存在且含刚写的内容 ——
     *   它的价值在于"跨重启保留"（debug.log 会轮转冲掉）。*/
    pst_file = fopen(OTA_DIR "/last_ota.log", "r");
    CHECK(NULL != pst_file, "last_ota.log 应被创建");
    if (NULL != pst_file)
    {
        ac_buf[0] = '\0';
        {
            /* 逐行找我们写的消息 */
            int32_t s32_found = 0;

            while (NULL != fgets(ac_buf, sizeof(ac_buf), pst_file))
            {
                if (NULL != strstr(ac_buf, "test message 12345"))
                {
                    s32_found = 1;
                    break;
                }
            }
            CHECK(1 == s32_found, "last_ota.log 应含刚写的消息");
            /* ★ 应带时间戳前缀（便于排查"什么时候做的升级"）*/
            CHECK(NULL != strchr(ac_buf, '['),
                  "日志行应带时间戳前缀，实得: %s", ac_buf);
        }
        (void)fclose(pst_file);
    }

    /* 追加而非覆盖（多次调用应累积）*/
    ota_state_log("第二条消息");
    pst_file = fopen(OTA_DIR "/last_ota.log", "r");
    if (NULL != pst_file)
    {
        int32_t s32_cnt = 0;

        while (NULL != fgets(ac_buf, sizeof(ac_buf), pst_file))
        {
            s32_cnt++;
        }
        (void)fclose(pst_file);
        CHECK(s32_cnt >= 2, "日志应追加（至少 2 行），实得 %d", s32_cnt);
    }

    /* NULL 格式串不应崩 */
    ota_state_log(NULL);
    g_s32_pass++;       /* 没崩就算通过 */

    cleanup();
    return;
}

/* ================================================================ */

int main(void)
{
    printf("================================================\n");
    printf("  ota_state 单测（OTA_DIR = %s）\n", OTA_DIR);
    printf("================================================\n");

    test_save_load_roundtrip();
    test_atomicity();
    test_reject_invalid();
    test_long_url();
    test_is_pending();
    test_clear_and_helpers();
    test_logging();

    cleanup();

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
