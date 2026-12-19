/**
 * @file    test_recorder.c
 * @brief   常录模块单元测试
 * @author  oysh
 * @date    2026-09-23
 *
 * 覆盖重点（按"最容易悄悄写错"排序）：
 *   1. NAL 扫描 IDR 判定 —— 本模块最隐蔽的坑。必须覆盖
 *      "SPS+PPS+IDR 三 NAL 连排"（只看第一个 NAL 会误判为非关键帧）
 *      与"3/4 字节起始码混排"（按 3 字节步进会重复计数 NAL）。
 *      ★ 判错的后果：fragmented MP4 不落 fragment → 文件只有几十字节。
 *   2. 真实写文件：MP4 真的生成且非空 —— 纯逻辑测试证明不了 muxer 配置对。
 *   3. 切片：帧数达标换文件，且每段帧数正确（帧计数不能错位）。
 *   4. 切片不重名：★ 这条抓出过一个真实缺陷 —— 文件名只有秒级时间戳时，
 *      同秒内两次切片会互相覆盖，录像【静默丢失】。
 *   5. 配额：超限删最旧，且【先删 REC_ 再删 EVT_】（事件更值得保留）。
 *   6. 目录不可用必须【明确失败】，不能静默不录。
 *   7. 未 start 时 feed 被拒（防"以为在录其实没录"）。
 *
 * 编译运行（宿主机）：
 *   gcc -o /tmp/tr -Wall -Wextra -Wshadow -Werror -std=gnu11 -pthread \
 *       -Iapp \
 *       app/tests/unit/media/recorder/test_recorder.c \
 *       app/lib/media/recorder/recorder.c app/lib/log/cam_log.c \
 *       -lavformat -lavcodec -lavutil && /tmp/tr
 */

#define _GNU_SOURCE

#include "lib/media/recorder/recorder.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ================================================================
 * 断言框架
 * ================================================================ */

static int g_total = 0;
static int g_failed = 0;

#define CHECK(cond, msg)                                                      \
    do                                                                        \
    {                                                                         \
        g_total++;                                                            \
        if (cond)                                                             \
        {                                                                     \
            printf("  ok   %s\n", (msg));                                     \
        }                                                                     \
        else                                                                  \
        {                                                                     \
            g_failed++;                                                       \
            printf("\033[31m  FAIL %s  (%s:%d)\033[0m\n", (msg),              \
                   __FILE__, __LINE__);                                       \
        }                                                                     \
    } while (0)

/** 循环内断言：无论成败都不刷屏（避免几十行 ok 淹没结果）*/
#define CHECK_LOOP(cond, msg)                                                 \
    do                                                                        \
    {                                                                         \
        g_total++;                                                            \
        if (!(cond))                                                          \
        {                                                                     \
            g_failed++;                                                       \
            printf("\033[31m  FAIL %s  (%s:%d)\033[0m\n", (msg),              \
                   __FILE__, __LINE__);                                       \
        }                                                                     \
    } while (0)

/* ================================================================
 * 测试素材：最小 Annex-B 码流
 * ================================================================ */

/** 4 字节起始码 + SPS(type 7) */
static const uint8_t g_au8_sps[] = { 0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x28 };
/** 3 字节起始码 + PPS(type 8) */
static const uint8_t g_au8_pps[] = { 0x00, 0x00, 0x01, 0x68, 0xEE, 0x3C, 0x80 };
/** 3 字节起始码 + IDR slice(type 5) */
static const uint8_t g_au8_idr[] = { 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21 };
/** 3 字节起始码 + 非 IDR slice(type 1) */
static const uint8_t g_au8_slice[] = { 0x00, 0x00, 0x01, 0x41, 0x9A, 0x24 };

/**
 * @brief   造一段合成码流（SPS + PPS + [IDR | slice]）
 * @note    ★ 刻意让 SPS 用 4 字节起始码、PPS/IDR 用 3 字节 ——
 *          这正是真实编码器输出的样子，也是 NAL 步进最容易写错的场景。
 */
static uint32_t make_stream(uint8_t *pu8_out, int32_t s32_with_idr)
{
    uint32_t u32_off = 0u;

    (void)memcpy(pu8_out + u32_off, g_au8_sps, sizeof(g_au8_sps));
    u32_off += (uint32_t)sizeof(g_au8_sps);
    (void)memcpy(pu8_out + u32_off, g_au8_pps, sizeof(g_au8_pps));
    u32_off += (uint32_t)sizeof(g_au8_pps);

    if (0 != s32_with_idr)
    {
        (void)memcpy(pu8_out + u32_off, g_au8_idr, sizeof(g_au8_idr));
        u32_off += (uint32_t)sizeof(g_au8_idr);
    }
    else
    {
        (void)memcpy(pu8_out + u32_off, g_au8_slice, sizeof(g_au8_slice));
        u32_off += (uint32_t)sizeof(g_au8_slice);
    }

    return u32_off;
}

/* ================================================================
 * 目录工具
 * ================================================================ */

static const char *g_str_dir = "/tmp/test_recorder_dir";

/** 路径拼接（集中一处，避免到处 snprintf 长度写错）*/
static void join_path(char *str_out, size_t st_size, const char *str_name)
{
    (void)snprintf(str_out, st_size, "%s/%s", g_str_dir, str_name);

    return;
}

/** 删掉目录下所有文件（保留目录本身）*/
static void dir_clean(void)
{
    DIR           *pst_dir;
    struct dirent *pst_entry;
    char           str_path[512];

    pst_dir = opendir(g_str_dir);
    if (NULL == pst_dir)
    {
        return;
    }

    while (NULL != (pst_entry = readdir(pst_dir)))
    {
        if ((0 == strcmp(pst_entry->d_name, ".")) ||
            (0 == strcmp(pst_entry->d_name, "..")))
        {
            continue;
        }
        join_path(str_path, sizeof(str_path), pst_entry->d_name);
        (void)unlink(str_path);
    }

    (void)closedir(pst_dir);

    return;
}

/** 统计某前缀的文件数，并返回总字节数 */
static uint32_t dir_count(const char *str_prefix, uint64_t *pu64_bytes)
{
    DIR           *pst_dir;
    struct dirent *pst_entry;
    uint32_t       u32_count = 0u;
    uint64_t       u64_bytes = 0u;

    pst_dir = opendir(g_str_dir);
    if (NULL == pst_dir)
    {
        return 0u;
    }

    while (NULL != (pst_entry = readdir(pst_dir)))
    {
        struct stat st_stat;
        char        str_path[512];

        if (0 != strncmp(pst_entry->d_name, str_prefix, strlen(str_prefix)))
        {
            continue;
        }

        join_path(str_path, sizeof(str_path), pst_entry->d_name);
        if (0 != stat(str_path, &st_stat))
        {
            continue;
        }
        u32_count++;
        u64_bytes += (uint64_t)st_stat.st_size;
    }

    (void)closedir(pst_dir);

    if (NULL != pu64_bytes)
    {
        *pu64_bytes = u64_bytes;
    }

    return u32_count;
}

/** 造一个指定大小的假文件（配额测试用，不必真写码流）*/
static void make_fake_file(const char *str_name, uint32_t u32_size)
{
    char     str_path[512];
    uint8_t  au8_buf[4096];
    FILE    *pst_file;

    join_path(str_path, sizeof(str_path), str_name);

    pst_file = fopen(str_path, "wb");
    if (NULL == pst_file)
    {
        return;
    }

    (void)memset(au8_buf, 0xAA, sizeof(au8_buf));
    while (u32_size > 0u)
    {
        size_t st_chunk = (u32_size < sizeof(au8_buf)) ? (size_t)u32_size
                                                       : sizeof(au8_buf);
        (void)fwrite(au8_buf, 1u, st_chunk, pst_file);
        u32_size -= (uint32_t)st_chunk;
    }

    (void)fclose(pst_file);

    return;
}

static recorder_t *make_recorder(uint32_t u32_seg_sec, uint64_t u64_max_bytes)
{
    recorder_config_t st_cfg;

    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    (void)snprintf(st_cfg.str_dir, sizeof(st_cfg.str_dir), "%s", g_str_dir);
    st_cfg.u32_width     = 640u;
    st_cfg.u32_height    = 480u;
    st_cfg.u32_fps       = 30u;
    st_cfg.u32_seg_sec   = u32_seg_sec;
    st_cfg.u64_max_bytes = u64_max_bytes;
    st_cfg.s32_is_h265   = 0;

    return recorder_create(&st_cfg);
}

/* ================================================================
 * 测试
 * ================================================================ */

static void test_create_validation(void)
{
    recorder_config_t st_cfg;
    recorder_t       *pst_recorder;

    printf("\n== 创建参数校验 ==\n");

    CHECK(NULL == recorder_create(NULL), "NULL 配置被拒");

    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    (void)snprintf(st_cfg.str_dir, sizeof(st_cfg.str_dir), "%s", g_str_dir);
    st_cfg.u32_height = 480u;
    st_cfg.u32_fps    = 30u;
    CHECK(NULL == recorder_create(&st_cfg), "宽为 0 被拒（否则写不出 0 宽轨）");

    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    (void)snprintf(st_cfg.str_dir, sizeof(st_cfg.str_dir), "%s", g_str_dir);
    st_cfg.u32_width  = 640u;
    st_cfg.u32_height = 480u;
    CHECK(NULL == recorder_create(&st_cfg), "帧率为 0 被拒（否则除零）");

    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    st_cfg.u32_width  = 640u;
    st_cfg.u32_height = 480u;
    st_cfg.u32_fps    = 30u;
    CHECK(NULL == recorder_create(&st_cfg), "空目录被拒");

    /* 0 值走默认 */
    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    (void)snprintf(st_cfg.str_dir, sizeof(st_cfg.str_dir), "%s", g_str_dir);
    st_cfg.u32_width     = 640u;
    st_cfg.u32_height    = 480u;
    st_cfg.u32_fps       = 30u;
    st_cfg.u32_seg_sec   = 0u;      /* → 默认 */
    st_cfg.u64_max_bytes = 0ULL;    /* → 默认 */

    pst_recorder = recorder_create(&st_cfg);
    CHECK(NULL != pst_recorder, "seg_sec/quota 为 0 时用默认值并创建成功");
    if (NULL != pst_recorder)
    {
        recorder_stats_t st_stats;

        (void)recorder_get_stats(pst_recorder, &st_stats);
        CHECK(RECORDER_SEG_SEC_DEFAULT == st_stats.u32_seg_sec,
              "默认段时长已生效");
        CHECK(RECORDER_MAX_BYTES_DEFAULT == st_stats.u64_max_bytes,
              "默认配额已生效");
        recorder_destroy(pst_recorder);
    }

    return;
}

static void test_start_requires_dir(void)
{
    recorder_config_t st_cfg;
    recorder_t       *pst_recorder;
    uint8_t           au8_buf[64];
    uint32_t          u32_len;

    printf("\n== 目录不可用时必须明确失败 ==\n");

    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    (void)snprintf(st_cfg.str_dir, sizeof(st_cfg.str_dir),
                   "/tmp/no_such_dir_%d", (int)getpid());
    st_cfg.u32_width  = 640u;
    st_cfg.u32_height = 480u;
    st_cfg.u32_fps    = 30u;

    pst_recorder = recorder_create(&st_cfg);
    CHECK(NULL != pst_recorder, "配置合法即创建成功（创建时不碰文件系统）");
    if (NULL == pst_recorder)
    {
        return;
    }

    CHECK(-2 == recorder_start(pst_recorder),
          "目录不存在 → start 返回 -2（而非静默成功）");
    CHECK(0 == recorder_is_active(pst_recorder), "start 失败后 is_active = 0");

    /* ★ 防"以为在录其实没录"的最后一道闸 */
    u32_len = make_stream(au8_buf, 1);
    CHECK(-1 == recorder_feed(pst_recorder, au8_buf, u32_len, 1),
          "未 start 时 feed 被拒");

    recorder_destroy(pst_recorder);

    return;
}

static void test_real_write(void)
{
    recorder_t      *pst_recorder;
    uint8_t          au8_buf[128];
    uint32_t         u32_len;
    uint32_t         u32_index;
    recorder_stats_t st_stats;
    uint64_t         u64_bytes = 0u;

    printf("\n== 真实写 MP4 文件 ==\n");

    dir_clean();

    pst_recorder = make_recorder(300u, 100ULL * 1024ULL * 1024ULL);
    CHECK(NULL != pst_recorder, "创建常录实例");
    if (NULL == pst_recorder)
    {
        return;
    }

    CHECK(0 == recorder_start(pst_recorder), "start 成功");
    CHECK(1 == recorder_is_active(pst_recorder), "is_active = 1");

    /* 60 帧，每 30 帧一个 IDR（模拟每秒一个关键帧） */
    for (u32_index = 0u; u32_index < 60u; u32_index++)
    {
        int32_t s32_key = (0 == (u32_index % 30u)) ? 1 : 0;

        u32_len = make_stream(au8_buf, s32_key);
        CHECK_LOOP(0 == recorder_feed(pst_recorder, au8_buf, u32_len, s32_key),
                   "feed 返回 0");
    }

    (void)recorder_get_stats(pst_recorder, &st_stats);
    CHECK(60ULL == st_stats.u64_total_frames, "累计写入 60 帧");
    CHECK(60u == st_stats.u32_cur_frames, "当前段 60 帧");

    CHECK(0 == recorder_stop(pst_recorder), "stop 成功");
    CHECK(0 == recorder_is_active(pst_recorder), "stop 后 is_active = 0");

    CHECK(1u == dir_count(RECORDER_PREFIX_NORMAL, &u64_bytes),
          "生成 1 个 REC_ 文件");
    /* ★ 关键：若 NAL 扫描判错 IDR → fragmented 模式不落 fragment →
     *   文件只有几十字节。这条断言就是在测 NAL 判定。*/
    CHECK(u64_bytes > 500u,
          "★ 文件 > 500 字节（证明 IDR 被识别、fragment 已落盘）");

    recorder_destroy(pst_recorder);

    return;
}

static void test_rotation(void)
{
    recorder_t      *pst_recorder;
    uint8_t          au8_buf[128];
    uint32_t         u32_len;
    uint32_t         u32_index;
    recorder_stats_t st_stats;
    uint32_t         u32_files;
    uint64_t         u64_bytes = 0u;

    printf("\n== 按帧数切片 ==\n");

    dir_clean();

    /* 段长 1 秒 = 30 帧；喂 90 帧 → 切 2 次 + 最后一段（stop 时收起）= 3 文件 */
    pst_recorder = make_recorder(1u, 100ULL * 1024ULL * 1024ULL);
    CHECK(NULL != pst_recorder, "创建常录实例");
    if (NULL == pst_recorder)
    {
        return;
    }

    CHECK(0 == recorder_start(pst_recorder), "start 成功");

    for (u32_index = 0u; u32_index < 90u; u32_index++)
    {
        int32_t s32_key = (0 == (u32_index % 30u)) ? 1 : 0;

        u32_len = make_stream(au8_buf, s32_key);
        CHECK_LOOP(0 == recorder_feed(pst_recorder, au8_buf, u32_len, s32_key),
                   "feed 返回 0");
    }

    (void)recorder_get_stats(pst_recorder, &st_stats);
    CHECK(2ULL == st_stats.u64_segments, "喂 90 帧触发 2 次切片");
    CHECK(30u == st_stats.u32_cur_frames, "第 3 段恰好 30 帧（帧计数未错位）");

    (void)recorder_stop(pst_recorder);

    /* ★★ 这条抓出过真实缺陷：文件名只有秒级时间戳时，同秒内的
     *    多次切片会重名互相覆盖 → 文件数会 < 3。*/
    u32_files = dir_count(RECORDER_PREFIX_NORMAL, &u64_bytes);
    CHECK(3u == u32_files,
          "★★ 磁盘上 3 个文件（同秒切片不重名、不互相覆盖）");

    recorder_destroy(pst_recorder);

    return;
}

static void test_quota_prefers_event(void)
{
    recorder_t *pst_recorder;

    printf("\n== 配额回收：先删常录，保住事件 ==\n");

    dir_clean();

    /* 3 常录 + 3 事件，各 1MB，总 6MB；配额 3MB。
     * → 只删 3 个常录就已达标，事件必须一个不少。*/
    make_fake_file("REC_20260101_000001_0000.mp4", 1024u * 1024u);
    make_fake_file("REC_20260101_000002_0000.mp4", 1024u * 1024u);
    make_fake_file("REC_20260101_000003_0000.mp4", 1024u * 1024u);
    make_fake_file("EVT_20260101_000001_0000.mp4", 1024u * 1024u);
    make_fake_file("EVT_20260101_000002_0000.mp4", 1024u * 1024u);
    make_fake_file("EVT_20260101_000003_0000.mp4", 1024u * 1024u);

    CHECK((3u == dir_count(RECORDER_PREFIX_NORMAL, NULL)) &&
          (3u == dir_count(RECORDER_PREFIX_EVENT, NULL)),
          "初始 3 常录 + 3 事件");

    /* start 内部会先清一次配额 —— 正是要触发它 */
    pst_recorder = make_recorder(300u, 3ULL * 1024ULL * 1024ULL);
    CHECK(NULL != pst_recorder, "创建实例");
    if (NULL == pst_recorder)
    {
        return;
    }

    CHECK(0 == recorder_start(pst_recorder), "start 成功（内部清配额）");

    CHECK(3u == dir_count(RECORDER_PREFIX_EVENT, NULL),
          "★ 3 个事件录像全部保住");
    /* ★ 注意：start 一定会开一个新段，所以 REC_ 不可能为 0 ——
     *   剩下的那 1 个就是【当前正在写的段】。
     *   ★★ 这条同时验证了 enforce_quota 跳过当前段：
     *      若不跳过，当前段会被 unlink，而它恰恰是我们正在写的那一个。*/
    CHECK(1u == dir_count(RECORDER_PREFIX_NORMAL, NULL),
          "★ 3 个旧常录被删，只剩 1 个当前段（当前段未被误删）");

    (void)recorder_stop(pst_recorder);
    recorder_destroy(pst_recorder);

    return;
}

static void test_quota_second_pass(void)
{
    recorder_t      *pst_recorder;
    recorder_stats_t st_stats;

    printf("\n== 配额回收：常录不够时第二轮删事件 ==\n");

    dir_clean();

    /* 只有 2 个事件各 1MB；配额 1MB。
     * 第一轮（无 REC_ 可删）删不到东西 → 必须靠第二轮删事件才达标。*/
    make_fake_file("EVT_20260101_000001_0000.mp4", 1024u * 1024u);
    make_fake_file("EVT_20260101_000002_0000.mp4", 1024u * 1024u);

    pst_recorder = make_recorder(300u, 1ULL * 1024ULL * 1024ULL);
    CHECK(NULL != pst_recorder, "创建实例");
    if (NULL == pst_recorder)
    {
        return;
    }

    CHECK(0 == recorder_start(pst_recorder), "start 成功");

    CHECK(1u == dir_count(RECORDER_PREFIX_EVENT, NULL),
          "★ 第二轮生效：事件被删到只剩 1 个（删的是最旧的那个）");

    (void)recorder_get_stats(pst_recorder, &st_stats);
    CHECK(st_stats.u64_quota_deleted >= 1ULL, "配额删除计数已累加");

    (void)recorder_stop(pst_recorder);
    recorder_destroy(pst_recorder);

    return;
}

static void test_current_segment_protected(void)
{
    recorder_t      *pst_recorder;
    uint8_t          au8_buf[128];
    uint32_t         u32_len;
    uint32_t         u32_index;
    recorder_stats_t st_stats;
    uint32_t         u32_files;
    uint64_t         u64_bytes = 0u;

    printf("\n== ★ 配额小于单段时，当前段不能被误删 ==\n");

    dir_clean();

    /* ★★ 缺陷复现条件（用探针实测出来的，不是猜的）：
     *    配额必须【小于一个新段的文件头体积 = 28 字节】。
     *
     *    实测数据（probe_rec）：
     *      seg_open 之后、还没写任何帧时，文件已经有 28 字节
     *      （ftyp + moov 头）。
     *    而 enforce_quota 的循环条件是 u64_total > quota：
     *      切完片后 u64_total ≈ 28（只有当前段），旧段已被删干净。
     *      若 quota >= 28，循环【直接不进入】→ 碰不到当前段。
     *      只有 quota < 28 时，循环才会继续并把手伸向当前段。
     *
     *    ⚠️ 所以这个"误删当前段"在生产配置（配额以 GB 计）下【不会发生】。
     *      但它验证的是 enforce_quota 的一个【不变量】：
     *      "任何情况下都不得删除正在写入的文件"。
     *      这个不变量在 event_rec 接入后会变成真问题 ——
     *      event_rec 正在写的 EVT_ 文件会被 recorder 的配额回收
     *      当成普通旧文件删掉（unlink 已打开的 fd 不报错，
     *      数据写进无目录项的 inode，文件关闭即消失）。
     *      现在把不变量测出来，等于给跨模块场景先上好保险。*/
    pst_recorder = make_recorder(1u, 10ULL);
    CHECK(NULL != pst_recorder, "创建实例（配额 10B < 段头 28B）");
    if (NULL == pst_recorder)
    {
        return;
    }

    CHECK(0 == recorder_start(pst_recorder), "start 成功");

    /* 喂 5 段（150 帧）→ 触发 4 次切片 + 4 次配额回收 */
    for (u32_index = 0u; u32_index < 150u; u32_index++)
    {
        int32_t s32_key = (0 == (u32_index % 30u)) ? 1 : 0;

        u32_len = make_stream(au8_buf, s32_key);
        CHECK_LOOP(0 == recorder_feed(pst_recorder, au8_buf, u32_len, s32_key),
                   "feed 返回 0（配额过小也不应中断录制）");
    }

    (void)recorder_get_stats(pst_recorder, &st_stats);
    CHECK(4ULL == st_stats.u64_segments, "触发 4 次切片");
    CHECK(1 == recorder_is_active(pst_recorder),
          "★ 配额持续超标但录制仍在继续（未被误判为失败）");

    (void)recorder_stop(pst_recorder);

    /* ★★ 核心断言：stop 后当前段必须【真的存在且非空】。
     *    无保护版本实测：目录【空】—— 当前段被 unlink，
     *    而它的 fd 一直开着，所以连报错都没有。*/
    u32_files = dir_count(RECORDER_PREFIX_NORMAL, &u64_bytes);
    CHECK(1u == u32_files,
          "★★ 停止后当前段文件【存在】（未被 unlink 成幽灵文件）");
    CHECK(u64_bytes > 500u,
          "★★ 当前段【有真实数据】（>500B，不是只剩 28B 的文件头）");

    recorder_destroy(pst_recorder);

    return;
}

static void test_rotate_api(void)
{
    recorder_t      *pst_recorder;
    uint8_t          au8_buf[128];
    uint32_t         u32_len;
    recorder_stats_t st_stats;

    printf("\n== 手动切片 ==\n");

    dir_clean();

    pst_recorder = make_recorder(300u, 100ULL * 1024ULL * 1024ULL);
    if (NULL == pst_recorder)
    {
        CHECK(0, "创建实例");
        return;
    }

    u32_len = make_stream(au8_buf, 1);

    CHECK(-1 == recorder_rotate(pst_recorder), "未开始录像时 rotate 被拒");

    CHECK(0 == recorder_start(pst_recorder), "start 成功");
    CHECK(0 == recorder_feed(pst_recorder, au8_buf, u32_len, 1), "feed 一帧");
    CHECK(0 == recorder_rotate(pst_recorder), "手动 rotate 成功");

    (void)recorder_get_stats(pst_recorder, &st_stats);
    CHECK(1ULL == st_stats.u64_segments, "段计数 +1");
    CHECK(0u == st_stats.u32_cur_frames, "新段帧数归零");

    (void)recorder_stop(pst_recorder);
    recorder_destroy(pst_recorder);

    return;
}

static void test_arg_validation(void)
{
    recorder_t *pst_recorder;
    uint8_t     au8_buf[64];

    printf("\n== 参数校验 ==\n");

    CHECK(0 == recorder_is_active(NULL), "is_active(NULL) = 0");
    CHECK(-1 == recorder_get_stats(NULL, NULL), "get_stats(NULL, NULL) = -1");
    CHECK(-1 == recorder_feed(NULL, NULL, 0u, 0), "feed(NULL,...) = -1");
    CHECK(-1 == recorder_rotate(NULL), "rotate(NULL) = -1");
    CHECK(-1 == recorder_stop(NULL), "stop(NULL) = -1");

    recorder_destroy(NULL);     /* 不应崩 */
    g_total++;
    printf("  ok   destroy(NULL) 不崩\n");

    pst_recorder = make_recorder(300u, 0ULL);
    if (NULL != pst_recorder)
    {
        CHECK(-1 == recorder_feed(pst_recorder, NULL, 10u, 0),
              "data=NULL 被拒");
        CHECK(-1 == recorder_feed(pst_recorder, au8_buf, 0u, 0),
              "size=0 被拒");
        recorder_destroy(pst_recorder);
    }

    return;
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    (void)mkdir(g_str_dir, 0755);

    test_create_validation();
    test_start_requires_dir();
    test_real_write();
    test_rotation();
    test_quota_prefers_event();
    test_quota_second_pass();
    test_current_segment_protected();
    test_rotate_api();
    test_arg_validation();

    dir_clean();

    printf("\n================================\n");
    if (0 == g_failed)
    {
        printf("PASS: all %d assertions\n", g_total);
    }
    else
    {
        printf("\033[31mFAIL: %d of %d assertions failed\033[0m\n", g_failed,
               g_total);
    }

    return (0 == g_failed) ? 0 : 1;
}
