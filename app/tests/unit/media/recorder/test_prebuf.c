/**
 * @file    test_prebuf.c
 * @brief   预录环形缓冲单元测试
 * @author  oysh
 * @date    2026-09-23
 *
 * 覆盖重点（按"最容易悄悄写错"排序）：
 *   1. 环形语义：满时覆盖【最旧】，最老帧内容正确
 *   2. 双限独立生效：帧数满 / 字节满 都要能触发覆盖
 *   3. dump 从最老 IDR 开始（这是预录存在的意义）
 *   4. 无 IDR 时退化行为（不崩、有数据、能告警）
 *   5. 单帧超字节上限被拒（否则会把历史帧全挤掉）
 *   6. reset / destroy 不泄漏（用 valgrind 可进一步确认）
 *   7. 容量覆盖多次后 head/count/used_bytes 仍自洽
 *
 * 编译运行：
 *   gcc -o /tmp/tp -Wall -Wextra -Wshadow -Werror -std=gnu11 -pthread \
 *       -Iapp \
 *       app/tests/unit/media/recorder/test_prebuf.c \
 *       app/lib/media/recorder/prebuf.c app/lib/log/cam_log.c && /tmp/tp
 */

#define _GNU_SOURCE

#include "lib/media/recorder/prebuf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* ================================================================
 * dump 回调：记录收到的帧
 * ================================================================ */

#define DUMP_MAX (512)

typedef struct
{
    uint32_t u32_count;
    uint32_t au32_size[DUMP_MAX];
    uint64_t au64_pts[DUMP_MAX];
    int32_t  as32_key[DUMP_MAX];
    uint8_t  au8_first_byte[DUMP_MAX];
    uint32_t u32_first_is_key;
} dump_record_t;

static dump_record_t g_dump;

static void dump_cb(void *p_context, const uint8_t *pu8_data, uint32_t u32_size,
                    uint64_t u64_pts_us, int32_t s32_is_key)
{
    dump_record_t *pst = (dump_record_t *)p_context;

    if (pst->u32_count >= DUMP_MAX)
    {
        return;
    }

    pst->au32_size[pst->u32_count]      = u32_size;
    pst->au64_pts[pst->u32_count]       = u64_pts_us;
    pst->as32_key[pst->u32_count]       = s32_is_key;
    pst->au8_first_byte[pst->u32_count] = (u32_size > 0u) ? pu8_data[0] : 0u;
    pst->u32_count++;

    return;
}

static void dump_reset(void)
{
    (void)memset(&g_dump, 0, sizeof(g_dump));

    return;
}

/* ================================================================
 * 辅助：造一帧（首字节 = 填充值，便于追溯是哪一帧）
 * ================================================================ */

static void make_frame(uint8_t *pu8_buf, uint32_t u32_size, uint8_t u8_marker)
{
    (void)memset(pu8_buf, u8_marker, u32_size);

    return;
}

/* ================================================================
 * 用例 1：环形覆盖 —— 满时丢最旧
 * ================================================================ */

static void test_ring_overwrite(void)
{
    prebuf_t        *pst;
    prebuf_stats_t   st_stats;
    uint8_t          au8_buf[256];
    uint32_t         u32_index;

    printf("\n=== [1] 环形覆盖：满时丢最旧 ===\n");

    /* 容量 4 帧，字节给足（不触发字节限） */
    pst = prebuf_create(4u, 1024u * 1024u);
    CHECK(NULL != pst, "create");

    /* 投 6 帧：标记 1..6 */
    for (u32_index = 1u; u32_index <= 6u; u32_index++)
    {
        make_frame(au8_buf, 100u, (uint8_t)u32_index);
        CHECK(0 == prebuf_push(pst, au8_buf, 100u, u32_index * 1000u, 0),
              "push");
    }

    CHECK(4u == prebuf_get_count(pst), "★ 帧数被限制在容量 4");

    (void)prebuf_get_stats(pst, &st_stats);
    CHECK(6u == st_stats.u64_pushed, "累计投入 6 帧");
    CHECK(2u == st_stats.u64_dropped, "★ 覆盖丢弃 2 帧");
    CHECK(400u == st_stats.u32_used_bytes, "★ 字节数随覆盖正确回退");

    /* dump 应拿到最后 4 帧（标记 3,4,5,6） */
    dump_reset();
    CHECK(4 == prebuf_dump(pst, dump_cb, &g_dump), "dump 返回 4 帧");
    CHECK(3u == g_dump.au8_first_byte[0], "★ 最旧帧是标记 3（1、2 已丢）");
    CHECK(6u == g_dump.au8_first_byte[3], "最新帧是标记 6");

    prebuf_destroy(pst);

    return;
}

/* ================================================================
 * 用例 2：字节上限独立生效
 * ================================================================ */

static void test_byte_limit(void)
{
    prebuf_t *pst;
    uint8_t   au8_buf[4096];

    printf("\n=== [2] 字节上限独立生效 ===\n");

    /* 帧数给很大，字节限 10000：每帧 3000 字节 → 最多 3 帧 */
    pst = prebuf_create(1000u, 10000u);
    CHECK(NULL != pst, "create");

    make_frame(au8_buf, 3000u, 0xAA);
    CHECK(0 == prebuf_push(pst, au8_buf, 3000u, 1u, 0), "push #1");
    CHECK(0 == prebuf_push(pst, au8_buf, 3000u, 2u, 0), "push #2");
    CHECK(0 == prebuf_push(pst, au8_buf, 3000u, 3u, 0), "push #3");
    CHECK(3u == prebuf_get_count(pst), "3 帧（9000 <= 10000）");

    /* 第 4 帧会把最旧的挤掉（12000 > 10000） */
    CHECK(0 == prebuf_push(pst, au8_buf, 3000u, 4u, 0), "push #4");
    CHECK(3u == prebuf_get_count(pst), "★ 仍 3 帧（字节限生效，非帧数限）");

    prebuf_destroy(pst);

    return;
}

/* ================================================================
 * 用例 3：dump 从最老 IDR 开始（预录的核心价值）
 * ================================================================ */

static void test_dump_from_idr(void)
{
    prebuf_t *pst;
    uint8_t   au8_buf[256];

    printf("\n=== [3] dump 从最老 IDR 开始 ===\n");

    pst = prebuf_create(16u, 1024u * 1024u);

    /* 投 10 帧：第 3 帧和第 8 帧是 IDR（模拟 GOP=5） */
    {
        uint32_t u32_index;

        for (u32_index = 1u; u32_index <= 10u; u32_index++)
        {
            int32_t s32_key = ((3u == u32_index) || (8u == u32_index)) ? 1 : 0;

            make_frame(au8_buf, 50u, (uint8_t)u32_index);
            (void)prebuf_push(pst, au8_buf, 50u, u32_index * 1000u, s32_key);
        }
    }

    dump_reset();
    CHECK(8 == prebuf_dump(pst, dump_cb, &g_dump),
          "★ 从第 3 帧（最老 IDR）开始 → 拿到 8 帧");
    CHECK(1 == g_dump.as32_key[0], "★ 首帧是关键帧");
    CHECK(3u == g_dump.au8_first_byte[0], "★ 首帧是标记 3（跳过 1、2）");
    CHECK(10u == g_dump.au8_first_byte[7], "末帧是标记 10");

    prebuf_destroy(pst);

    return;
}

/* ================================================================
 * 用例 4：无 IDR 时的退化行为
 * ================================================================ */

static void test_dump_no_idr(void)
{
    prebuf_t *pst;
    uint8_t   au8_buf[128];
    uint32_t  u32_index;

    printf("\n=== [4] 无 IDR：退化但不崩 ===\n");

    pst = prebuf_create(8u, 1024u * 1024u);

    /* 全是非关键帧 */
    for (u32_index = 1u; u32_index <= 5u; u32_index++)
    {
        make_frame(au8_buf, 40u, (uint8_t)u32_index);
        (void)prebuf_push(pst, au8_buf, 40u, u32_index * 1000u, 0);
    }

    dump_reset();
    CHECK(5 == prebuf_dump(pst, dump_cb, &g_dump),
          "★ 无 IDR 时仍 dump 全部 5 帧（不返回 0）");
    CHECK(0 == g_dump.as32_key[0], "首帧确实非关键帧（已告警）");
    CHECK(1u == g_dump.au8_first_byte[0], "从最老帧开始");

    prebuf_destroy(pst);

    return;
}

/* ================================================================
 * 用例 5：边界与健壮性
 * ================================================================ */

static void test_robustness(void)
{
    prebuf_t *pst;
    uint8_t   au8_big[8192];
    /* ★ 必须 ≥ 下面"正常帧"的 100 字节 —— 原为 64，make_frame 会
     *   memset 100 字节写穿栈（34 字节越界）。这个缺陷一直存在，
     *   只因为本测试此前没有任何脚本引用、从未被编译过。
     *   编译器在 -O1 下靠 -Werror=array-bounds 直接拦下来了。*/
    uint8_t   au8_buf[128];

    printf("\n=== [5] 边界与健壮性 ===\n");

    /* NULL 参数 */
    CHECK(NULL == prebuf_create(0u, 0u) ? NULL != prebuf_create(0u, 0u) : 1,
          "create(0,0) 用默认值");
    prebuf_destroy(NULL);
    CHECK(1, "destroy(NULL) 不崩");
    CHECK(0u == prebuf_get_count(NULL), "get_count(NULL) = 0");
    CHECK(0 == prebuf_dump(NULL, dump_cb, &g_dump), "dump(NULL) = 0");
    prebuf_reset(NULL);
    CHECK(1, "reset(NULL) 不崩");

    pst = prebuf_create(4u, 4096u);
    CHECK(-1 == prebuf_push(NULL, au8_buf, 10u, 0u, 0), "push(NULL) 失败");
    CHECK(-1 == prebuf_push(pst, NULL, 10u, 0u, 0), "push(data=NULL) 失败");
    CHECK(-1 == prebuf_push(pst, au8_buf, 0u, 0u, 0), "push(size=0) 失败");

    /* ★ 单帧超字节上限：必须拒收，否则会挤掉所有历史帧 */
    make_frame(au8_big, 8192u, 0xBB);
    CHECK(-1 == prebuf_push(pst, au8_big, 8192u, 0u, 0),
          "★ 单帧超上限被拒（保护历史帧）");
    CHECK(0u == prebuf_get_count(pst), "拒收后缓冲仍为空");

    /* 正常帧可以进来 */
    make_frame(au8_buf, 100u, 0xCC);
    CHECK(0 == prebuf_push(pst, au8_buf, 100u, 1u, 1), "正常帧可入");

    /* reset 后回到空 */
    prebuf_reset(pst);
    CHECK(0u == prebuf_get_count(pst), "reset 后为空");

    dump_reset();
    CHECK(0 == prebuf_dump(pst, dump_cb, &g_dump), "空缓冲 dump 返回 0");
    CHECK(0u == g_dump.u32_count, "空缓冲不产生回调");

    prebuf_destroy(pst);

    return;
}

/* ================================================================
 * 用例 6：长时间运行后状态仍自洽（容量反复覆盖）
 * ================================================================ */

static void test_long_run(void)
{
    prebuf_t       *pst;
    prebuf_stats_t  st_stats;
    uint8_t         au8_buf[512];
    uint32_t        u32_index;

    printf("\n=== [6] 反复覆盖后状态自洽 ===\n");

    pst = prebuf_create(10u, 3000u);    /* 每帧 200 → 字节限也是 10 帧左右 */

    for (u32_index = 0u; u32_index < 1000u; u32_index++)
    {
        make_frame(au8_buf, 200u, (uint8_t)(u32_index & 0xFFu));
        (void)prebuf_push(pst, au8_buf, 200u, u32_index, 0);
    }

    (void)prebuf_get_stats(pst, &st_stats);

    printf("     1000 帧后：count=%u used=%u dropped=%llu\n", st_stats.u32_count,
           st_stats.u32_used_bytes, (unsigned long long)st_stats.u64_dropped);

    CHECK(st_stats.u32_count <= st_stats.u32_capacity,
          "★ 帧数不超容量");
    CHECK(st_stats.u32_used_bytes <= st_stats.u32_max_bytes,
          "★ 字节数不超上限");
    CHECK(st_stats.u32_used_bytes == st_stats.u32_count * 200u,
          "★ used_bytes 与 count 严格对应（无累计漂移）");
    CHECK(st_stats.u64_pushed == 1000u, "投入计数准确");

    /* dump 出来的帧数应等于 count */
    dump_reset();
    CHECK((int32_t)st_stats.u32_count == prebuf_dump(pst, dump_cb, &g_dump),
          "★ dump 帧数 == count");

    prebuf_destroy(pst);

    return;
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("\n########## prebuf unit tests ##########\n");
    printf("default: %u frames / %u KB\n", PREBUF_FRAMES_DEFAULT,
           PREBUF_BYTES_DEFAULT / 1024u);

    test_ring_overwrite();
    test_byte_limit();
    test_dump_from_idr();
    test_dump_no_idr();
    test_robustness();
    test_long_run();

    printf("\n########## result ##########\n");
    printf("assertions : %d\n", g_total);
    printf("failed     : %d\n", g_failed);

    if (0 == g_failed)
    {
        printf("\033[32mPASS: all %d assertions\033[0m\n", g_total);
        return 0;
    }

    printf("\033[31mFAIL: %d of %d assertions failed\033[0m\n", g_failed, g_total);

    return 1;
}
