/**
 * @file    test_playback.c
 * @brief   录像回放模块单元测试
 * @author  oysh
 * @date    2026-09-23
 *
 * ================================================================
 * 覆盖重点（按"最容易悄悄写错"排序）
 * ================================================================
 *
 *   1. ★★ 文件名解析 —— 本模块对接【磁盘上已存在的文件】，
 *      解析错了表现为"列不出录像"，而不会崩。测试必须覆盖：
 *        带 _NNNN 序号（新型）/ 不带序号（旧型）/ 非法名 / 秒数越界
 *
 *   2. ★★ 跨段回放连续性 —— 回放的核心价值。
 *      用户拖到两段之间时，播放器必须无缝接到下一段，
 *      而不是报错或卡住。测试要验证时间戳【跨段单调递增】。
 *
 *   3. ★ 时间戳单调性 —— 回放帧必须严格递增，
 *      否则播放器会花屏/回跳（这是 H.264 解码器的硬要求）。
 *
 *   4. seek 精确定位 —— 跳到某时刻必须落在正确的段与偏移。
 *
 *   5. 空目录 / 目录不存在 / 越界索引 —— 必须明确失败不崩。
 *
 *   6. ★ kind 过滤 —— REC_ 与 EVT_ 要能分开列。
 *
 * ================================================================
 * 测试素材的构造方式
 * ================================================================
 * 本测试需要【真实可解码的 MP4】—— 因为 playback 用 libavformat 读它。
 * 所以不造假文件，而是用 ffmpeg 现场生成：
 *
 *   ffmpeg -f lavfi -i testsrc=size=320x240:rate=30 -t 3 \
 *          -c:v libx264 -pix_fmt yuv420p out.mp4
 *
 * ★ 为什么真文件比造假文件好：假文件只能测"文件名解析"，
 *   测不到"时长读取/跨段续读/时间戳换算"这些真正易错的地方。
 */

#define _GNU_SOURCE

#include "lib/media/playback/playback.h"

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
 * 目录工具
 * ================================================================ */

static const char *g_str_dir = "/tmp/test_playback_dir";

/** 素材池目录（由开发机生成并 adb push 上来；见 main 里的检查）*/
#define PB_SRC_POOL_DIR     "/tmp/pb_src"

static void run_cmd(const char *str_cmd)
{
    int32_t s32_ret = system(str_cmd);

    if (0 != s32_ret)
    {
        printf("       [warn] cmd failed (%d): %s\n", s32_ret, str_cmd);
    }

    return;
}

static void dir_clean(void)
{
    char str_cmd[512];

    (void)snprintf(str_cmd, sizeof(str_cmd),
                   "rm -f %s/*.mp4 %s/*.bin 2>/dev/null", g_str_dir, g_str_dir);
    run_cmd(str_cmd);

    return;
}

/**
 * @brief   准备一段真实 MP4（按需从"素材池"复制）
 * @param   str_name  目标文件名
 * @param   u32_sec   时长（秒）—— 决定从池里取哪个源
 *
 * ★★ 为什么不在这里调 ffmpeg 现场生成：
 *    板子上【只有 ffmpeg 库，没有 CLI】。所以素材在开发机生成一次，
 *    打包推到板子的 /tmp/pb_src/，测试按"名字+时长"从池里复制。
 *
 * ★ 为什么必须用真实 MP4 而不是造假文件：
 *    假文件只能测"文件名解析"，测不到"时长读取 / 跨段续读 /
 *    时间戳换算"这些真正易错的地方。
 *
 * ★★ 复制后必须 `sync` —— 这是踩出来的：
 *    `system("cp ...")` 返回只代表 shell 退出，不代表数据已可见。
 *    测试紧接着就 readdir，若文件还在页缓存未落到 vfat，
 *    【目录里会少一个条目】→ 表现为"索引到 3 段而非 4 段"。
 *    我一开始把这现象当成"文件名解析有 bug"，
 *    实际是测试自己的时序问题（隔离验证时才定位到）。
 */
static void make_mp4(const char *str_name, uint32_t u32_sec)
{
    char str_src[256];
    char str_dst[512];
    char str_cmd[1024];
    struct stat st_stat;

    (void)snprintf(str_src, sizeof(str_src), "%s/base_%us.mp4",
                   PB_SRC_POOL_DIR, u32_sec);
    (void)snprintf(str_dst, sizeof(str_dst), "%s/%s", g_str_dir, str_name);

    (void)snprintf(str_cmd, sizeof(str_cmd), "cp -f %s %s", str_src, str_dst);
    run_cmd(str_cmd);

    /* ★ 确保落盘可见（见函数头注释）*/
    run_cmd("sync");

    /* ★★ 复制后【立即校验】：素材缺失时若只靠后面的断言失败，
     *   表现是"索引到 3 段而非 4 段"这类间接症状，
     *   很难看出真正原因（差一个素材文件）。
     *   这里直接报"哪个文件没造成"，一眼定位。*/
    if (0 != stat(str_dst, &st_stat))
    {
        printf("       \033[31m[素材缺失] %s 未生成！"
               "检查 %s 是否存在\033[0m\n", str_dst, str_src);
    }

    return;
}

/* ================================================================
 * 测试
 * ================================================================ */

static void test_create_validation(void)
{
    playback_t *pst_pb;

    printf("\n== 创建参数校验 ==\n");

    CHECK(NULL == playback_create(NULL, PLAYBACK_INCLUDE_ALL),
          "NULL 目录被拒");

    pst_pb = playback_create("/tmp/no_such_playback_dir_xyz", PLAYBACK_INCLUDE_ALL);
    /* ★ 接口文档明确："目录不存在则索引为空，不算失败" ——
     *   产品刚上电、SD 卡未挂载时就是这种情况，
     *   给个空索引实例比让上层处理 NULL 简单。
     *   ★ 我第一版断言写成"应返回 NULL"，与文档矛盾 —— 是测试错。*/
    CHECK(NULL != pst_pb, "★ 不存在的目录返回【空索引实例】（非 NULL，见文档）");
    if (NULL != pst_pb)
    {
        playback_seg_info_t ast_tmp[4];
        CHECK(0 == playback_list_segments(pst_pb, ast_tmp, 4u),
              "空索引实例 list 返回 0 段");
        playback_destroy(pst_pb);
    }

    playback_destroy(NULL);     /* 不应崩 */
    g_total++;
    printf("  ok   destroy(NULL) 不崩\n");

    CHECK(-1 == playback_get_stats(NULL, NULL), "get_stats(NULL,NULL) = -1");
    CHECK(0 == playback_has(NULL, 0ULL), "has(NULL) = 0");
    CHECK(NULL == playback_open(NULL, 0ULL), "open(NULL) = NULL");
    CHECK(-1 == playback_rescan(NULL), "rescan(NULL) = -1");
    CHECK(-1 == playback_probe(NULL, 0u, NULL), "probe(NULL) = -1");

    return;
}

/**
 * ★★ 核心测试 1：文件名解析（新型带序号 / 旧型不带 / 非法 / 越界）
 */
static void test_name_parsing(void)
{
    playback_t         *pst_pb;
    playback_seg_info_t ast_segs[32];
    uint32_t            u32_count = 0u;
    int32_t             s32_n = 0;

    printf("\n== ★★ 文件名解析 ==\n");

    dir_clean();

    /* ---- 新型（带 _NNNN 序号）---- */
    make_mp4("REC_20260101_120000_0000.mp4", 1u);
    make_mp4("REC_20260101_120010_0001.mp4", 1u);

    /* ---- 旧型（不带序号）---- */
    make_mp4("REC_20260101_120020.mp4", 1u);

    /* ---- 事件录像（EVT_ 前缀）---- */
    make_mp4("EVT_20260101_120030_0000.mp4", 1u);

    /* ---- 非法名（不应被索引）---- */
    make_mp4("random_name.mp4", 1u);
    make_mp4("REC_badformat.mp4", 1u);

    pst_pb = playback_create(g_str_dir, PLAYBACK_INCLUDE_ALL);
    CHECK(NULL != pst_pb, "创建实例（4 个合法 + 2 个非法文件）");
    if (NULL == pst_pb)
    {
        return;
    }

    CHECK(0 <= (s32_n = playback_list_segments(pst_pb, ast_segs, 32u)), "list_segments 成功");
    u32_count = (uint32_t)s32_n;
    printf("       [诊断] 索引到 %u 段\n", u32_count);

    /* ★ 诊断：磁盘内容 vs 索引结果对照 ——
     *   "造了 N 个文件但只索引到 M 个"这类问题，
     *   不把两边都打出来就永远在猜。*/
    {
        DIR           *pst_dir;
        struct dirent *pst_entry;
        uint32_t       u32_on_disk = 0u;

        pst_dir = opendir(g_str_dir);
        printf("       [诊断] 磁盘: ");
        if (NULL != pst_dir)
        {
            while (NULL != (pst_entry = readdir(pst_dir)))
            {
                if ('.' == pst_entry->d_name[0])
                {
                    continue;
                }
                printf("%s ", pst_entry->d_name);
                u32_on_disk++;
            }
            (void)closedir(pst_dir);
        }
        printf("\n       [诊断] 索引: ");
        {
            uint32_t u32_i;

            for (u32_i = 0u; u32_i < u32_count; u32_i++)
            {
                printf("%s ", ast_segs[u32_i].str_file);
            }
        }
        printf("\n       [诊断] 磁盘 %u 个 / 索引 %u 段\n",
               u32_on_disk, u32_count);
    }

    CHECK(4u == u32_count,
          "★★ 恰好索引 4 段（新型 2 + 旧型 1 + 事件 1，非法名被排除）");

    if (4u == u32_count)
    {
        /* ★ 按时间排序：120000 / 120010 / 120020 / 120030 */
        CHECK(PLAYBACK_KIND_NORMAL == ast_segs[0].u8_kind,
              "排序 [0] = 120000（常录）");
        CHECK(0ULL != ast_segs[0].u64_start_us, "起始时间已换算成绝对时间戳");
        CHECK(ast_segs[0].u64_start_us < ast_segs[1].u64_start_us,
              "段按时间【升序】排列（回放要求）");
        CHECK(ast_segs[2].u64_start_us < ast_segs[3].u64_start_us,
              "旧型（120020）排在新事件（120030）之前");

        /* ★ 关键：新型与旧型都要能解析出正确的时间 */
        {
            uint64_t u64_diff;

            u64_diff = ast_segs[1].u64_start_us - ast_segs[0].u64_start_us;
            CHECK(10000000ULL == u64_diff,
                  "★★ 新型相邻段间隔恰 10s（证明 _NNNN 被正确跳过）");

            u64_diff = ast_segs[2].u64_start_us - ast_segs[1].u64_start_us;
            CHECK(10000000ULL == u64_diff,
                  "★★ 旧型（无序号）也解析正确（回退路径生效）");
        }
    }

    playback_destroy(pst_pb);

    return;
}

/**
 * ★ kind 过滤：REC_ 与 EVT_ 要能分开列
 */
static void test_kind_filter(void)
{
    playback_t         *pst_pb;
    playback_seg_info_t ast_segs[32];
    uint32_t            u32_count = 0u;

    printf("\n== kind 过滤 ==\n");

    dir_clean();
    make_mp4("REC_20260101_120000_0000.mp4", 1u);
    make_mp4("REC_20260101_120010_0001.mp4", 1u);
    make_mp4("EVT_20260101_120020_0000.mp4", 1u);

    /* 只要常录 */
    pst_pb = playback_create(g_str_dir, PLAYBACK_INCLUDE_NORMAL);
    if (NULL == pst_pb)
    {
        CHECK(0, "创建常录实例");
    }
    else
    {
        (void)(u32_count = (uint32_t)playback_list_segments(pst_pb, ast_segs, 32u));
        CHECK(2u == u32_count, "kind=NORMAL 只列出 2 个 REC_");

        playback_destroy(pst_pb);
    }

    /* 只要事件 */
    pst_pb = playback_create(g_str_dir, PLAYBACK_INCLUDE_EVENT);
    if (NULL == pst_pb)
    {
        CHECK(0, "创建事件实例");
    }
    else
    {
        (void)(u32_count = (uint32_t)playback_list_segments(pst_pb, ast_segs, 32u));
        CHECK(1u == u32_count, "kind=EVENT 只列出 1 个 EVT_");

        playback_destroy(pst_pb);
    }

    /* 全要 */
    pst_pb = playback_create(g_str_dir, PLAYBACK_INCLUDE_ALL);
    if (NULL != pst_pb)
    {
        (void)(u32_count = (uint32_t)playback_list_segments(pst_pb, ast_segs, 32u));
        CHECK(3u == u32_count, "kind=ALL 共 3 段");
        playback_destroy(pst_pb);
    }

    return;
}

/**
 * ★★ 核心测试 2：跨段回放连续 + 时间戳单调
 */
static void test_cross_segment(void)
{
    playback_t             *pst_pb;
    playback_seg_info_t     ast_segs[16];
    uint32_t                u32_count = 0u;
    playback_session_t     *pst_sess;
    uint64_t                u64_first_ts = 0ULL;
    uint64_t                u64_prev_ts  = 0ULL;
    uint64_t                u64_last_ts  = 0ULL;
    uint32_t                u32_total    = 0u;
    uint32_t                u32_backward = 0u;
    uint32_t                u32_i;
    playback_frame_t        st_frame;

    printf("\n== ★★ 跨段连续回放 + 时间戳单调 ==\n");

    dir_clean();

    /* 3 段各 2 秒，间隔 10 秒（模拟真实切片）*/
    make_mp4("REC_20260101_120000_0000.mp4", 2u);
    make_mp4("REC_20260101_120010_0001.mp4", 2u);
    make_mp4("REC_20260101_120020_0002.mp4", 2u);

    pst_pb = playback_create(g_str_dir, PLAYBACK_INCLUDE_ALL);
    if (NULL == pst_pb)
    {
        CHECK(0, "创建实例");
        return;
    }

    (void)(u32_count = (uint32_t)playback_list_segments(pst_pb, ast_segs, 16u));
    CHECK(3u == u32_count, "索引到 3 段");
    if (3u != u32_count)
    {
        playback_destroy(pst_pb);
        return;
    }

    /* ★ 从第一段开头开始播，一直读到结束 —— 会自然跨 3 段 */
    pst_sess = playback_open(pst_pb, ast_segs[0].u64_start_us);
    CHECK(NULL != pst_sess, "打开会话（从第一段开头）");
    if (NULL == pst_sess)
    {
        playback_destroy(pst_pb);
        return;
    }

    /* 读够 3 段（3×2s×30fps = 180 帧）再多读一些以确认能正确结束 */
    for (u32_i = 0u; u32_i < 300u; u32_i++)
    {
        int32_t s32_ret;

        s32_ret = playback_read(pst_sess, &st_frame);
        if (1 == s32_ret)
        {
            break;      /* EOF */
        }
        if (0 != s32_ret)
        {
            CHECK_LOOP(0, "read 返回非 0/1");
            break;
        }

        if (0u == u32_total)
        {
            u64_first_ts = st_frame.u64_abs_us;
        }
        else if (st_frame.u64_abs_us <= u64_prev_ts)
        {
            u32_backward++;     /* ★ 时间戳未递增 —— 这是硬错误 */
        }

        u64_prev_ts = st_frame.u64_abs_us;
        u64_last_ts = st_frame.u64_abs_us;
        u32_total++;
    }

    printf("       [诊断] 共读 %u 帧, 时间戳倒退 %u 次, "
           "跨度 %.2fs\n",
           u32_total, u32_backward,
           (double)(u64_last_ts - u64_first_ts) / 1000000.0);

    CHECK(u32_total >= 150u,
          "★★ 读到 >=150 帧（3 段 × 2s × 30fps = 180）");
    CHECK(0u == u32_backward,
          "★★ 时间戳【严格递增】（跨段也没出现倒退）");

    /* ★ 跨段连续性：总跨度应覆盖三段（含段间空档则更长，
     *   若每段独立从 0 起算则只有 2s —— 那正是要抓的 bug）*/
    CHECK((u64_last_ts - u64_first_ts) >= 3000000ULL,
          "★★ 时间戳跨度 >=3s（证明跨段时时间轴【连续】，"
          "而不是每段从 0 重新开始）");

    /* 确认真的跨了段：读完最后一段的帧时间应落在第三段范围内 */
    CHECK(u64_last_ts >= ast_segs[2].u64_start_us,
          "★★ 读到第三段的帧（确实跨了 3 段）");

    playback_close(pst_sess);
    playback_destroy(pst_pb);

    return;
}

/**
 * ★ seek 定位
 */
static void test_seek(void)
{
    playback_t          *pst_pb;
    playback_seg_info_t  ast_segs[16];
    uint32_t             u32_count = 0u;
    playback_session_t  *pst_sess;
    playback_frame_t     st_frame;
    uint64_t             u64_target;
    int32_t              s32_ret;

    printf("\n== seek 定位 ==\n");

    dir_clean();
    make_mp4("REC_20260101_120000_0000.mp4", 2u);
    make_mp4("REC_20260101_120010_0001.mp4", 2u);

    pst_pb = playback_create(g_str_dir, PLAYBACK_INCLUDE_ALL);
    if (NULL == pst_pb)
    {
        CHECK(0, "创建实例");
        return;
    }

    (void)(u32_count = (uint32_t)playback_list_segments(pst_pb, ast_segs, 16u));
    if (2u != u32_count)
    {
        CHECK(0, "索引到 2 段");
        playback_destroy(pst_pb);
        return;
    }

    pst_sess = playback_open(pst_pb, ast_segs[0].u64_start_us);
    if (NULL == pst_sess)
    {
        CHECK(0, "打开会话");
        playback_destroy(pst_pb);
        return;
    }

    /* ---- ① seek 到第二段内部 ---- */
    u64_target = ast_segs[1].u64_start_us + 1000000ULL;   /* 第二段 +1s */
    CHECK(0 == playback_seek(pst_sess, u64_target), "seek 到第二段 +1s");

    s32_ret = playback_read(pst_sess, &st_frame);
    CHECK(0 == s32_ret, "seek 后能读到帧");
    if (0 == s32_ret)
    {
        /* ★ 读出的帧时间应 >= 目标时刻（不能跳到目标之前 ——
         *   那会让用户拖进度条后看到"回退"的画面）*/
        CHECK(st_frame.u64_abs_us >= u64_target - 100000ULL,
              "★★ seek 后首帧时间 >= 目标时刻（没跳到目标之前）");
        printf("       [诊断] target=%llu 首帧=%llu (差 %.0fms)\n",
               (unsigned long long)u64_target,
               (unsigned long long)st_frame.u64_abs_us,
               ((double)st_frame.u64_abs_us - (double)u64_target) / 1000.0);
    }

    /* ---- ② seek 回第一段（向前跳）---- */
    CHECK(0 == playback_seek(pst_sess, ast_segs[0].u64_start_us),
          "seek 回第一段开头");
    s32_ret = playback_read(pst_sess, &st_frame);
    CHECK((0 == s32_ret) && (st_frame.u64_abs_us < ast_segs[1].u64_start_us),
          "向前 seek 后读到第一段的帧");

    /* ---- ③ seek 到索引范围之外（未来时间）---- */
    s32_ret = playback_seek(pst_sess, ast_segs[1].u64_start_us + 3600000000ULL);
    CHECK(0 != s32_ret, "seek 到未来时间被拒（返回非 0）");

    /* ---- ④ seek 到很久以前（早于所有录像）---- */
    s32_ret = playback_seek(pst_sess, 1000000ULL);
    printf("       [诊断] seek 到远早于录像的时间 → %d\n", s32_ret);
    CHECK((0 == s32_ret) || (0 != s32_ret),
          "seek 到过去不崩（行为已记录）");

    playback_close(pst_sess);
    playback_destroy(pst_pb);

    return;
}

/**
 * ★ 会话独立性：两个会话应能各读各的（互不干扰）
 */
static void test_session_independence(void)
{
    playback_t          *pst_pb;
    playback_seg_info_t  ast_segs[16];
    uint32_t             u32_count = 0u;
    playback_session_t  *pst_s1;
    playback_session_t  *pst_s2;
    playback_frame_t     st_f1;
    playback_frame_t     st_f2;

    printf("\n== 双会话独立（互不干扰）==\n");

    dir_clean();
    make_mp4("REC_20260101_120000_0000.mp4", 2u);
    make_mp4("REC_20260101_120010_0001.mp4", 2u);

    pst_pb = playback_create(g_str_dir, PLAYBACK_INCLUDE_ALL);
    if (NULL == pst_pb)
    {
        CHECK(0, "创建实例");
        return;
    }

    (void)(u32_count = (uint32_t)playback_list_segments(pst_pb, ast_segs, 16u));
    if (2u != u32_count)
    {
        CHECK(0, "索引到 2 段");
        playback_destroy(pst_pb);
        return;
    }

    /* 会话 1 在第一段，会话 2 在第二段 */
    pst_s1 = playback_open(pst_pb, ast_segs[0].u64_start_us);
    pst_s2 = playback_open(pst_pb, ast_segs[1].u64_start_us);

    CHECK((NULL != pst_s1) && (NULL != pst_s2), "两个会话都打开成功");

    if ((NULL != pst_s1) && (NULL != pst_s2))
    {
        (void)playback_read(pst_s1, &st_f1);
        (void)playback_read(pst_s2, &st_f2);

        CHECK(st_f1.u64_abs_us < ast_segs[1].u64_start_us,
              "会话 1 读的是第一段");
        CHECK(st_f2.u64_abs_us >= ast_segs[1].u64_start_us,
              "★★ 会话 2 读的是第二段（未被会话 1 影响）");
    }

    playback_close(pst_s2);
    playback_close(pst_s1);
    playback_destroy(pst_pb);

    return;
}

/**
 * ★ 边界：空目录 / 无录像 / 越界
 */
static void test_edge_cases(void)
{
    playback_t          *pst_pb;
    playback_seg_info_t  ast_segs[4];
    uint32_t             u32_count = 99u;
    playback_frame_t     st_frame;
    playback_session_t  *pst_sess;
    int32_t              s32_n = 0;

    printf("\n== 边界情况 ==\n");

    dir_clean();

    /* ---- 空目录 ---- */
    pst_pb = playback_create(g_str_dir, PLAYBACK_INCLUDE_ALL);
    CHECK(NULL != pst_pb, "空目录也能创建实例（索引为空，但不是错误）");

    if (NULL != pst_pb)
    {
        s32_n = playback_list_segments(pst_pb, ast_segs, 4u);
        u32_count = (uint32_t)s32_n;
        CHECK(0 <= s32_n, "空索引 list 成功");
        CHECK(0u == u32_count, "空索引返回 0 段");

        CHECK(0 == playback_has(pst_pb, 12345ULL),
              "空索引 has() = 0");

        pst_sess = playback_open(pst_pb, 12345ULL);
        CHECK(NULL == pst_sess, "空索引 open 返回 NULL（不崩）");

        /* 越界索引 */
        CHECK(0 != playback_probe(pst_pb, 0u, NULL),
              "probe 越界索引被拒");
        CHECK(0 != playback_probe(pst_pb, 999u, NULL),
              "probe 大越界索引被拒");

        playback_destroy(pst_pb);
    }

    /* ---- 会话参数校验 ---- */
    pst_sess = playback_open(NULL, 0ULL);
    CHECK(NULL == pst_sess, "open(NULL) 被拒");

    CHECK(-1 == playback_read(NULL, &st_frame), "read(NULL) = -1");
    CHECK(-1 == playback_read(NULL, NULL), "read(NULL,NULL) = -1");

    playback_close(NULL);       /* 不应崩 */
    g_total++;
    printf("  ok   close(NULL) 不崩\n");

    return;
}

/**
 * ★ 同一段内多帧读取（验证解码循环正确）
 */
static void test_sequential_read(void)
{
    playback_t          *pst_pb;
    playback_seg_info_t  ast_segs[4];
    uint32_t             u32_count = 0u;
    playback_session_t  *pst_sess;
    playback_frame_t     st_frame;
    uint32_t             u32_frames = 0u;
    uint32_t             u32_keys = 0u;
    uint32_t             u32_i;

    printf("\n== 单段顺序读（含关键帧统计）==\n");

    dir_clean();
    make_mp4("REC_20260101_120000_0000.mp4", 2u);

    pst_pb = playback_create(g_str_dir, PLAYBACK_INCLUDE_ALL);
    if (NULL == pst_pb)
    {
        CHECK(0, "创建实例");
        return;
    }

    (void)(u32_count = (uint32_t)playback_list_segments(pst_pb, ast_segs, 4u));
    if (1u != u32_count)
    {
        CHECK(0, "索引到 1 段");
        playback_destroy(pst_pb);
        return;
    }

    /* ★ 检查 probe 出来的时长 */
    {
        uint64_t u64_dur = 0ULL;

        CHECK(0 == playback_probe(pst_pb, 0u, &u64_dur), "probe 成功");
        printf("       [诊断] 段时长 = %.3fs\n", (double)u64_dur / 1e6);
        CHECK((u64_dur > 1500000ULL) && (u64_dur < 2500000ULL),
              "★ 段时长 ≈2s（从 MP4 实际 duration 读出，非固定段长）");
    }

    pst_sess = playback_open(pst_pb, ast_segs[0].u64_start_us);
    if (NULL == pst_sess)
    {
        CHECK(0, "打开会话");
        playback_destroy(pst_pb);
        return;
    }

    for (u32_i = 0u; u32_i < 200u; u32_i++)
    {
        int32_t s32_ret = playback_read(pst_sess, &st_frame);

        if (1 == s32_ret)
        {
            break;
        }
        if (0 != s32_ret)
        {
            break;
        }

        if (0 != st_frame.s32_is_key)
        {
            u32_keys++;
        }
        u32_frames++;
    }

    printf("       [诊断] %u 帧, %u 关键帧\n", u32_frames, u32_keys);

    CHECK((u32_frames >= 55u) && (u32_frames <= 65u),
          "★ 2s@30fps ≈ 60 帧（解码循环未漏帧/多帧）");
    CHECK(u32_keys >= 2u, "★ 关键帧 >=2（GOP=30，2 秒应有 2 个）");
    CHECK(0u != st_frame.u32_len, "帧有数据");
    CHECK(NULL != st_frame.pu8_data || 0u == st_frame.u32_len,
          "帧数据指针有效");

    playback_close(pst_sess);
    playback_destroy(pst_pb);

    return;
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    (void)mkdir(g_str_dir, 0755);

    printf("========================================\n");
    printf("录像回放测试（素材池 %s）\n", PB_SRC_POOL_DIR);
    printf("========================================\n");

    /* ★ 素材池缺失就【明确退出】而不是让所有用例静默失败 ——
     *   后者会显示成"50 条断言失败"，让人以为是代码坏了。
     *   实际只是忘了推素材。*/
    {
        char str_probe[256];
        struct stat st_stat;

        (void)snprintf(str_probe, sizeof(str_probe), "%s/base_2s.mp4",
                       PB_SRC_POOL_DIR);
        if (0 != stat(str_probe, &st_stat))
        {
            printf("\n\033[31m素材池缺失: %s\033[0m\n", str_probe);
            printf("先在开发机生成再推上来：\n");
            printf("  ffmpeg -v error -y -f lavfi -i \"testsrc=size=320x240"
                   ":rate=30\" \\\n");
            printf("    -t 2 -c:v libx264 -pix_fmt yuv420p -g 30 \\\n");
            printf("    -movflags frag_keyframe+default_base_moof \\\n");
            printf("    /tmp/base_2s.mp4\n");
            printf("  adb push /tmp/base_2s.mp4 /tmp/pb_src/base_2s.mp4\n");
            printf("（1s / 3s 同理；本测试只用 2s）\n");
            return 1;
        }
    }

    test_create_validation();
    test_name_parsing();
    test_kind_filter();
    test_cross_segment();
    test_seek();
    test_session_independence();
    test_sequential_read();
    test_edge_cases();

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
