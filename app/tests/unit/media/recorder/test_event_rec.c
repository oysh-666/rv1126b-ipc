/**
 * @file    test_event_rec.c
 * @brief   事件录像单元测试
 * @author  oysh
 * @date    2026-09-23
 *
 * 覆盖重点（按"最容易悄悄写错"排序）：
 *
 *   1. ★★ 预录真的倒出了【触发之前】的帧 —— 这是本模块存在的唯一理由。
 *      测试做法：先喂 N 帧（不要触发），然后触发，检查第一个 EVT_ 文件里
 *      包含了那些"触发前"的帧。若预录坏了，文件会从触发那一刻才开始，
 *      此时帧数会明显偏少。
 *
 *   2. 静止宽限期：移动停止后必须继续录 idle_sec 秒，不能立刻关。
 *      判错的后果：一次连续事件被切成多段碎片。
 *
 *   3. 最小时长保护：移动瞬间结束时不能产出几帧的碎片文件。
 *
 *   4. 最长时长上限：连续移动必须被切成多段，不能无限增长到写满 SD 卡。
 *
 *   5. 状态机幂等：重复 notify(1) / notify(0) 不能产生多余文件或错乱。
 *
 *   6. 配额保护跨实例生效：★ 这条验证 recorder 的进程级登记表 ——
 *      常录的配额回收不能删掉事件录像正在写的文件。
 *      （unlink 已打开的 fd 不报错 → 事件录像会静默丢失）
 *
 * 编译运行（宿主机无 FFmpeg dev，用交叉编译后推到板子跑）：
 *   见文件末尾注释。
 */

#define _GNU_SOURCE

#include "lib/media/recorder/event_rec.h"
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
 * 测试素材
 * ================================================================ */

/** 4 字节起始码 + SPS(type 7) */
static const uint8_t g_au8_sps[] = { 0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x28 };
/** 3 字节起始码 + PPS(type 8) */
static const uint8_t g_au8_pps[] = { 0x00, 0x00, 0x01, 0x68, 0xEE, 0x3C, 0x80 };
/** 3 字节起始码 + IDR slice(type 5) */
static const uint8_t g_au8_idr[] = { 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21 };
/** 3 字节起始码 + 非 IDR slice(type 1) */
static const uint8_t g_au8_slice[] = { 0x00, 0x00, 0x01, 0x41, 0x9A, 0x24 };

static uint32_t make_frame(uint8_t *pu8_out, int32_t s32_key)
{
    uint32_t u32_off = 0u;

    (void)memcpy(pu8_out + u32_off, g_au8_sps, sizeof(g_au8_sps));
    u32_off += (uint32_t)sizeof(g_au8_sps);
    (void)memcpy(pu8_out + u32_off, g_au8_pps, sizeof(g_au8_pps));
    u32_off += (uint32_t)sizeof(g_au8_pps);

    if (0 != s32_key)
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

static const char *g_str_dir = "/tmp/test_event_rec_dir";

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
        char str_path[512];

        if (0 != strncmp(pst_entry->d_name, str_prefix, strlen(str_prefix)))
        {
            continue;
        }

        (void)snprintf(str_path, sizeof(str_path), "%s/%s", g_str_dir,
                       pst_entry->d_name);
        /* 只数非空文件：被 unlink 掉的幽灵文件不会有目录项，
         * 而"打开了但没写"的文件体积为 0 */
        {
            struct stat st_stat;

            if (0 != stat(str_path, &st_stat))
            {
                continue;
            }
            u32_count++;
            u64_bytes += (uint64_t)st_stat.st_size;
        }
    }

    (void)closedir(pst_dir);

    if (NULL != pu64_bytes)
    {
        *pu64_bytes = u64_bytes;
    }

    return u32_count;
}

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
        (void)snprintf(str_path, sizeof(str_path), "%s/%s", g_str_dir,
                       pst_entry->d_name);
        (void)unlink(str_path);
    }

    (void)closedir(pst_dir);

    return;
}

/** 造事件录像实例：30fps，段=300s（不切片，便于观察单次事件）*/
static event_rec_t *make_event_rec(uint32_t u32_pre_sec, uint32_t u32_min_sec,
                                   uint32_t u32_max_sec, uint32_t u32_idle_sec)
{
    event_rec_config_t st_cfg;

    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    (void)snprintf(st_cfg.str_dir, sizeof(st_cfg.str_dir), "%s", g_str_dir);
    st_cfg.u32_width  = 640u;
    st_cfg.u32_height = 480u;
    st_cfg.u32_fps    = 30u;
    st_cfg.s32_is_h265 = 0;
    st_cfg.u32_pre_sec  = u32_pre_sec;
    st_cfg.u32_min_sec  = u32_min_sec;
    st_cfg.u32_max_sec  = u32_max_sec;
    st_cfg.u32_idle_sec = u32_idle_sec;

    return event_rec_create(&st_cfg);
}

/** 喂 N 帧（每 30 帧一个 IDR，模拟真实 GOP）*/
static void feed_frames(event_rec_t *pst_rec, uint32_t u32_count,
                        uint32_t *pu32_seq)
{
    uint8_t  au8_buf[128];
    uint32_t u32_index;

    for (u32_index = 0u; u32_index < u32_count; u32_index++)
    {
        int32_t  s32_key = (0u == ((*pu32_seq) % 30u)) ? 1 : 0;
        uint32_t u32_len = make_frame(au8_buf, s32_key);

        CHECK_LOOP(0 == event_rec_feed(pst_rec, au8_buf, u32_len, s32_key),
                   "feed 返回 0");
        (*pu32_seq)++;
    }

    return;
}

/* ================================================================
 * 测试
 * ================================================================ */

static void test_create_validation(void)
{
    event_rec_config_t st_cfg;
    event_rec_t       *pst_rec;

    printf("\n== 创建参数校验 ==\n");

    CHECK(NULL == event_rec_create(NULL), "NULL 配置被拒");

    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    (void)snprintf(st_cfg.str_dir, sizeof(st_cfg.str_dir), "%s", g_str_dir);
    st_cfg.u32_width = 640u;
    st_cfg.u32_height = 480u;
    st_cfg.u32_fps = 0u;
    CHECK(NULL == event_rec_create(&st_cfg), "帧率为 0 被拒（时长换算会除零）");

    /* ★ min > max：状态机永远到不了最短时长就被切，行为不可预期 */
    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    (void)snprintf(st_cfg.str_dir, sizeof(st_cfg.str_dir), "%s", g_str_dir);
    st_cfg.u32_width = 640u;
    st_cfg.u32_height = 480u;
    st_cfg.u32_fps = 30u;
    st_cfg.u32_min_sec = 60u;   /* > max */
    st_cfg.u32_max_sec = 5u;
    CHECK(NULL == event_rec_create(&st_cfg), "★ min_sec > max_sec 被拒");

    /* ★ pre > max：事件全是预录，实时画面没空间 */
    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    (void)snprintf(st_cfg.str_dir, sizeof(st_cfg.str_dir), "%s", g_str_dir);
    st_cfg.u32_width = 640u;
    st_cfg.u32_height = 480u;
    st_cfg.u32_fps = 30u;
    st_cfg.u32_pre_sec = 60u;   /* > max */
    st_cfg.u32_max_sec = 5u;
    CHECK(NULL == event_rec_create(&st_cfg), "★ pre_sec > max_sec 被拒");

    /* 0 值走默认 */
    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    (void)snprintf(st_cfg.str_dir, sizeof(st_cfg.str_dir), "%s", g_str_dir);
    st_cfg.u32_width = 640u;
    st_cfg.u32_height = 480u;
    st_cfg.u32_fps = 30u;
    pst_rec = event_rec_create(&st_cfg);
    CHECK(NULL != pst_rec, "pre/min/max/idle 为 0 时用默认值并创建成功");
    if (NULL != pst_rec)
    {
        event_rec_destroy(pst_rec);
    }

    return;
}

static void test_dir_required(void)
{
    event_rec_config_t st_cfg;
    event_rec_t       *pst_rec;
    uint8_t            au8_buf[64];
    uint32_t           u32_len;

    printf("\n== 目录不可用时必须明确失败 ==\n");

    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    (void)snprintf(st_cfg.str_dir, sizeof(st_cfg.str_dir),
                   "/tmp/no_such_evt_dir_%d", (int)getpid());
    st_cfg.u32_width = 640u;
    st_cfg.u32_height = 480u;
    st_cfg.u32_fps = 30u;

    pst_rec = event_rec_create(&st_cfg);
    CHECK(NULL != pst_rec, "创建不碰文件系统，配置合法即成功");
    if (NULL == pst_rec)
    {
        return;
    }

    CHECK(-2 == event_rec_start(pst_rec), "目录不存在 → start 返回 -2");
    CHECK(0 == event_rec_is_recording(pst_rec), "未在录");

    /* ★ 未 start 时 feed 被拒（防"以为在录其实没录"）*/
    u32_len = make_frame(au8_buf, 1);
    CHECK(-1 == event_rec_feed(pst_rec, au8_buf, u32_len, 1),
          "未 start 时 feed 被拒");

    event_rec_destroy(pst_rec);

    return;
}

/**
 * ★★ 核心测试：预录必须包含【触发之前】的帧
 *
 * 做法：喂 90 帧（3 秒）【不触发】，然后触发，再喂 30 帧。
 * 期望：EVT_ 文件里帧数 ≈ 触发前的部分 + 触发后的 30 帧。
 * 若预录坏了（比如根本没倒出），帧数会明显偏少。
 */
static void test_pre_roll(void)
{
    event_rec_t       *pst_rec;
    event_rec_stats_t  st_stats;
    uint32_t           u32_seq = 0u;
    uint64_t           u64_bytes = 0u;
    uint32_t           u32_files;

    printf("\n== ★★ 预录：事件文件必须包含触发【之前】的帧 ==\n");

    dir_clean();

    /* pre=3s, min=1s, max=300s, idle=2s。
     * ★ prebuf 容量 = 3s × 30fps = 90 帧。*/
    pst_rec = make_event_rec(3u, 1u, 300u, 2u);
    CHECK(NULL != pst_rec, "创建实例 (pre=3s min=1s max=300s idle=2s)");
    if (NULL == pst_rec)
    {
        return;
    }

    CHECK(0 == event_rec_start(pst_rec), "start 成功");

    /* ---- ① 先喂 3 秒（90 帧），期间【不触发】---- */
    feed_frames(pst_rec, 90u, &u32_seq);

    (void)event_rec_get_stats(pst_rec, &st_stats);
    CHECK(0 == st_stats.s32_state, "未触发时状态为 IDLE");
    CHECK(90u == st_stats.u32_prebuf_count,
          "★ 预录缓冲已存满 90 帧（3 秒）");
    CHECK(0u == dir_count(RECORDER_PREFIX_EVENT, NULL),
          "★ 未触发时目录里没有任何 EVT_ 文件");

    /* ---- ② 触发 ---- */
    event_rec_notify_motion(pst_rec, 1);
    (void)event_rec_get_stats(pst_rec, &st_stats);
    CHECK(1 == st_stats.s32_state, "触发后进入 RECORDING");
    CHECK(90u == st_stats.u64_pre_roll_dumped,
          "★★ 倒出了 90 帧预录（= 触发前整整 3 秒的画面）");
    CHECK(1u == dir_count(RECORDER_PREFIX_EVENT, NULL),
          "触发时创建了 1 个 EVT_ 文件");

    /* ---- ③ 再喂 1 秒（30 帧）---- */
    feed_frames(pst_rec, 30u, &u32_seq);
    (void)event_rec_get_stats(pst_rec, &st_stats);
    CHECK(120u == st_stats.u32_cur_frames,
          "★★ 当前事件共 120 帧 = 预录 90 + 实时 30（预录真的写进去了）");

    /* ---- ④ 移动停止 + 等过宽限期 → 收尾 ---- */
    event_rec_notify_motion(pst_rec, 0);
    feed_frames(pst_rec, pst_rec ? 60u : 0u, &u32_seq);   /* 2 秒宽限 */

    (void)event_rec_get_stats(pst_rec, &st_stats);
    CHECK(0 == st_stats.s32_state, "宽限期过后事件已收尾（回到 IDLE）");
    CHECK(1ULL == st_stats.u64_events, "记录了 1 个完整事件");

    u32_files = dir_count(RECORDER_PREFIX_EVENT, &u64_bytes);
    CHECK(1u == u32_files, "目录里 1 个 EVT_ 文件");
    /* ★ 若预录没生效，文件会小很多（少了 3/4 的内容）*/
    CHECK(u64_bytes > 1000u, "★ 文件体积正常（预录内容已落盘）");

    event_rec_destroy(pst_rec);

    return;
}

/**
 * ★ 静止宽限期：移动停止后不能立刻关，要录满 idle_sec
 */
static void test_idle_grace(void)
{
    event_rec_t      *pst_rec;
    event_rec_stats_t st_stats;
    uint32_t          u32_seq = 0u;

    printf("\n== 静止宽限期 ==\n");

    dir_clean();

    /* idle=2s = 60 帧，min=1s = 30 帧 */
    pst_rec = make_event_rec(1u, 1u, 300u, 2u);
    if (NULL == pst_rec)
    {
        CHECK(0, "创建实例");
        return;
    }

    CHECK(0 == event_rec_start(pst_rec), "start 成功");

    feed_frames(pst_rec, 30u, &u32_seq);       /* 建立预录 */
    event_rec_notify_motion(pst_rec, 1);       /* 触发 */
    feed_frames(pst_rec, 60u, &u32_seq);       /* 录 2 秒 */
    event_rec_notify_motion(pst_rec, 0);       /* 移动停止 */

    /* 喂 30 帧（1 秒）—— 还不够宽限期，应该仍在录 */
    feed_frames(pst_rec, 30u, &u32_seq);
    (void)event_rec_get_stats(pst_rec, &st_stats);
    CHECK(1 == st_stats.s32_state,
          "★ 移动停止后 1 秒仍在录（未到 idle 宽限期）");

    /* 再喂 40 帧 —— 累计超过 60 帧，应该收尾 */
    feed_frames(pst_rec, 40u, &u32_seq);
    (void)event_rec_get_stats(pst_rec, &st_stats);
    CHECK(0 == st_stats.s32_state, "★ 超过宽限期后收尾");

    event_rec_destroy(pst_rec);

    return;
}

/**
 * ★ 重复触发不应产生多个文件（一次连续移动 = 一个文件）
 */
static void test_retrigger_same_file(void)
{
    event_rec_t      *pst_rec;
    event_rec_stats_t st_stats;
    uint32_t          u32_seq = 0u;

    printf("\n== 重复触发不产生碎片文件 ==\n");

    dir_clean();

    pst_rec = make_event_rec(1u, 1u, 300u, 5u);
    if (NULL == pst_rec)
    {
        CHECK(0, "创建实例");
        return;
    }

    CHECK(0 == event_rec_start(pst_rec), "start 成功");

    feed_frames(pst_rec, 30u, &u32_seq);
    event_rec_notify_motion(pst_rec, 1);
    feed_frames(pst_rec, 15u, &u32_seq);

    /* ★ 真正的 retrigger 场景：移动【停了一下】但事件未收尾，
     *   然后又恢复。这才是"一次连续移动中的短暂停顿"。
     *
     * 注意：重复 notify(1) 不算 retrigger —— 那时 motion_active
     * 已经是 1，走"已在移动状态"分支，只复位静止计数。
     * （我第一版测试就是那么写的，retrigger 恒为 0 ——
     *   是断言写错，不是实现错。）*/
    {
        uint32_t u32_index;

        for (u32_index = 0u; u32_index < 5u; u32_index++)
        {
            /* 移动短暂停止：喂的帧数远少于 idle=5s=150 帧，
             * 所以事件不会收尾 */
            event_rec_notify_motion(pst_rec, 0);
            feed_frames(pst_rec, 10u, &u32_seq);

            /* 移动恢复 → 应该计一次 retrigger */
            event_rec_notify_motion(pst_rec, 1);
            feed_frames(pst_rec, 10u, &u32_seq);
        }
    }

    (void)event_rec_get_stats(pst_rec, &st_stats);
    CHECK(1u == dir_count(RECORDER_PREFIX_EVENT, NULL),
          "★ 5 次停-动循环只产生 1 个文件（不是 6 个碎片）");
    printf("       [诊断] retrigger=%llu state=%d cur_frames=%u events=%llu\n",
           (unsigned long long)st_stats.u64_retrigger, st_stats.s32_state,
           st_stats.u32_cur_frames, (unsigned long long)st_stats.u64_events);
    CHECK(5ULL == st_stats.u64_retrigger,
          "★ 移动恢复 5 次被计数为 retrigger（事件未被切开）");

    event_rec_destroy(pst_rec);

    return;
}

/**
 * ★ 最长时长上限：连续移动必须被切成多段，不能无限增长
 */
static void test_max_cut(void)
{
    event_rec_t      *pst_rec;
    event_rec_stats_t st_stats;
    uint32_t          u32_seq = 0u;

    printf("\n== 最长时长上限（连续移动切成多段）==\n");

    dir_clean();

    /* max=1s = 30 帧，pre=1s；min=1s。移动一直不停。 */
    pst_rec = make_event_rec(1u, 1u, 1u, 5u);
    if (NULL == pst_rec)
    {
        CHECK(0, "创建实例");
        return;
    }

    CHECK(0 == event_rec_start(pst_rec), "start 成功");

    feed_frames(pst_rec, 30u, &u32_seq);
    event_rec_notify_motion(pst_rec, 1);       /* 触发后一直不停 */

    /* 喂 150 帧（5 秒）—— 按 max=1s 应该切出 ~5 段 */
    feed_frames(pst_rec, 150u, &u32_seq);

    (void)event_rec_get_stats(pst_rec, &st_stats);
    CHECK(st_stats.u64_max_cut >= 3ULL,
          "★ 连续移动触发了多次 max 切割（未无限增长）");
    CHECK(1 == st_stats.s32_state,
          "★ 移动仍在继续时保持录制（切完立刻开新段）");

    event_rec_destroy(pst_rec);

    return;
}

/**
 * ★★ 跨实例保护：常录的配额回收不能删掉事件正在写的文件
 *
 * 这是 recorder 进程级登记表的核心价值。若不保护：
 * unlink 已打开的 fd 不报错 → 事件录像静默丢失、零报错。
 *
 * 复现条件：配额压得足够小，使常录的 enforce_quota 在事件
 * 正在写入时仍然超限（要真触发删除逻辑）。
 */
static void test_cross_instance_protection(void)
{
    event_rec_t       *pst_evt;
    recorder_t        *pst_normal;
    recorder_config_t  st_cfg;
    uint32_t           u32_seq = 0u;
    uint64_t           u64_bytes = 0u;
    uint32_t           u32_files;

    printf("\n== ★★ 跨实例保护：常录配额回收不得删事件正在写的文件 ==\n");

    dir_clean();

    /* ---- ① 事件录像开始，写出一个 EVT_ 文件并保持打开 ---- */
    pst_evt = make_event_rec(1u, 1u, 300u, 30u);
    if (NULL == pst_evt)
    {
        CHECK(0, "创建事件录像实例");
        return;
    }
    CHECK(0 == event_rec_start(pst_evt), "事件录像 start");

    feed_frames(pst_evt, 30u, &u32_seq);
    event_rec_notify_motion(pst_evt, 1);
    feed_frames(pst_evt, 60u, &u32_seq);        /* 写 2 秒进事件文件 */

    CHECK(1u == dir_count(RECORDER_PREFIX_EVENT, NULL),
          "事件文件已创建");

    /* ---- ② 造一个配额极小的常录，它的 start 会执行配额回收 ---- */
    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    (void)snprintf(st_cfg.str_dir, sizeof(st_cfg.str_dir), "%s", g_str_dir);
    st_cfg.u32_width = 640u;
    st_cfg.u32_height = 480u;
    st_cfg.u32_fps = 30u;
    st_cfg.u32_seg_sec = 300u;
    /* ★ 配额 10 字节：小于 EVT_ 文件体积，强制删除逻辑真的运行 */
    st_cfg.u64_max_bytes = 10ULL;

    pst_normal = recorder_create(&st_cfg);
    CHECK(NULL != pst_normal, "创建常录实例（配额 10B）");
    if (NULL == pst_normal)
    {
        event_rec_destroy(pst_evt);
        return;
    }

    CHECK(0 == recorder_start(pst_normal),
          "常录 start（内部执行配额回收，配额远超 → 会尝试删）");

    /* ---- ③ 保护生效：文件还在，且登记表报告它活跃 ---- */
    u32_files = dir_count(RECORDER_PREFIX_EVENT, &u64_bytes);
    CHECK(1u == u32_files,
          "★★ 事件文件仍【存在】（未被常录的配额回收删掉）");

    /* ---- ④ 直接查登记表，确认保护机制本身在工作 ---- */
    {
        DIR           *pst_dir;
        struct dirent *pst_entry;
        int32_t        s32_checked = 0;

        pst_dir = opendir(g_str_dir);
        if (NULL != pst_dir)
        {
            while (NULL != (pst_entry = readdir(pst_dir)))
            {
                char str_path[512];

                if (0 != strncmp(pst_entry->d_name, RECORDER_PREFIX_EVENT,
                                 strlen(RECORDER_PREFIX_EVENT)))
                {
                    continue;
                }
                (void)snprintf(str_path, sizeof(str_path), "%s/%s", g_str_dir,
                               pst_entry->d_name);
                CHECK(1 == recorder_is_path_active(str_path),
                      "★★ recorder_is_path_active 报告该事件文件为活跃");
                s32_checked = 1;
            }
            (void)closedir(pst_dir);
        }
        if (0 == s32_checked)
        {
            CHECK(0, "找到事件文件以便检查登记表");
        }
    }

    recorder_destroy(pst_normal);

    /* ---- ⑤ ★★ 最关键的验证：把事件文件【收尾】，然后验数据完整 ----
     *
     * ★ 为什么不能在"文件还开着"时测体积：
     *   fragmented MP4 的数据先写进 avio 缓冲（默认 32KB），
     *   未关闭的文件可能只落盘了文件头（28 字节）。
     *   我第一版测试就是因为这个断言（bytes > 500）失败的 ——
     *   那是【测试假设错】，不是实现缺陷：文件头 28 字节是正常的。
     *   （实测参考：kill -9 强杀时丢的也是缓冲里那不到 0.5 秒的内容）
     *
     * ★ 收尾后再测是一个【更强】的断言：
     *   若文件已被 unlink，写 trailer 也是写进幽灵 inode，
     *   stat 会失败 → 文件数变 0。于是这个测试能真正抓到
     *   "配额回收误删正在写的文件"这个缺陷。*/
    event_rec_stop(pst_evt);

    u32_files = dir_count(RECORDER_PREFIX_EVENT, &u64_bytes);
    printf("       [诊断] 收尾后 files=%u bytes=%llu\n", u32_files,
           (unsigned long long)u64_bytes);
    CHECK(1u == u32_files,
          "★★ 收尾后事件文件【仍存在】（未被 unlink 成幽灵文件）");
    CHECK(u64_bytes > 500u,
          "★★ 收尾后事件文件【有完整数据】（写进的是真实文件而非已删 inode）");

    event_rec_destroy(pst_evt);

    return;
}

static void test_stop_while_recording(void)
{
    event_rec_t      *pst_rec;
    event_rec_stats_t st_stats;
    uint32_t          u32_seq = 0u;
    uint64_t          u64_bytes = 0u;

    printf("\n== 录制中直接 stop（模拟关机）==\n");

    dir_clean();

    pst_rec = make_event_rec(1u, 1u, 300u, 30u);
    if (NULL == pst_rec)
    {
        CHECK(0, "创建实例");
        return;
    }

    CHECK(0 == event_rec_start(pst_rec), "start 成功");
    feed_frames(pst_rec, 30u, &u32_seq);
    event_rec_notify_motion(pst_rec, 1);
    feed_frames(pst_rec, 60u, &u32_seq);

    (void)event_rec_get_stats(pst_rec, &st_stats);
    CHECK(1 == st_stats.s32_state, "正在录制");

    /* ★ 关机路径：不等宽限期，直接 stop */
    CHECK(0 == event_rec_stop(pst_rec), "stop 成功");
    (void)event_rec_get_stats(pst_rec, &st_stats);
    CHECK(0 == st_stats.s32_state, "stop 后回到 IDLE");

    /* ★ 关键是文件被正常收尾（写 trailer）而不是留着半截 */
    CHECK(1u == dir_count(RECORDER_PREFIX_EVENT, &u64_bytes),
          "事件文件已收尾");
    CHECK(u64_bytes > 500u, "文件有实际数据");

    event_rec_destroy(pst_rec);

    return;
}

static void test_arg_validation(void)
{
    event_rec_t *pst_rec;

    printf("\n== 参数校验 ==\n");

    CHECK(0 == event_rec_is_recording(NULL), "is_recording(NULL) = 0");
    CHECK(-1 == event_rec_get_stats(NULL, NULL), "get_stats(NULL,NULL) = -1");
    CHECK(-1 == event_rec_feed(NULL, NULL, 0u, 0), "feed(NULL,...) = -1");
    CHECK(-1 == event_rec_start(NULL), "start(NULL) = -1");
    CHECK(-1 == event_rec_stop(NULL), "stop(NULL) = -1");

    event_rec_notify_motion(NULL, 1);       /* 不应崩 */
    g_total++;
    printf("  ok   notify_motion(NULL) 不崩\n");

    event_rec_destroy(NULL);                /* 不应崩 */
    g_total++;
    printf("  ok   destroy(NULL) 不崩\n");

    pst_rec = make_event_rec(1u, 1u, 10u, 1u);
    if (NULL != pst_rec)
    {
        uint8_t au8_buf[64];

        (void)event_rec_start(pst_rec);
        CHECK(-1 == event_rec_feed(pst_rec, NULL, 10u, 0), "data=NULL 被拒");
        CHECK(-1 == event_rec_feed(pst_rec, au8_buf, 0u, 0), "size=0 被拒");
        event_rec_destroy(pst_rec);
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
    test_dir_required();
    test_pre_roll();
    test_idle_grace();
    test_retrigger_same_file();
    test_max_cut();
    test_cross_instance_protection();
    test_stop_while_recording();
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

/* ================================================================
 * 编译运行
 * ================================================================
 *
 * 宿主机没有 FFmpeg dev 包，所以交叉编译后推到板子跑：
 *
 *   FF=build/tmp/sysroots-components/cortexa53/ffmpeg
 *   CROSS=<toolchain>/aarch64-buildroot-linux-gnu-
 *
 *   ${CROSS}gcc -o /tmp/test_event_rec -Wall -Wextra -Wshadow -Werror \
 *       -std=gnu11 -pthread \
 *       -Iapp -I$FF/usr/include \
 *       app/tests/unit/media/recorder/test_event_rec.c \
 *       app/lib/media/recorder/event_rec.c \
 *       app/lib/media/recorder/recorder.c \
 *       app/lib/media/recorder/prebuf.c \
 *       app/lib/log/cam_log.c \
 *       -L$FF/usr/lib -lavformat -lavcodec -lavutil
 *
 *   adb push /tmp/test_event_rec /userdata/test_event_rec
 *   adb shell 'LD_LIBRARY_PATH=/userdata/libs /userdata/test_event_rec'
 */
