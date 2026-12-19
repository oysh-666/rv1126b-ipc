/* ============================================================================
 * audio_ring_test.c —— 音频环形缓冲宿主机单测（关卡 10）
 * ============================================================================
 *
 * ★★ 本测试盯住两个"错了也能跑，但音质会坏"的语义：
 *
 *   ① **满了丢最老的**（不是丢最新的）
 *      丢最新 → 当前时刻音频缺失 → 断续咔哒声
 *      丢最老 → 位置略前跳 → 极短"跳过"
 *
 *      ⚠️ 这两种行为**都能让程序跑起来**，
 *         靠耳朵很难判断是这里错了。所以必须用测试钉死。
 *
 *   ② **pop 不足量时一个都不取**
 *      部分取出 → Opus 收到 <320 样本 → 编码失败
 *                → 且破坏"时间戳增量恒定 960"的前提
 *
 * ★ 还要覆盖环形缓冲最容易出 bug 的地方：**绕回（wrap-around）**。
 *   下标回到 0 时的边界算术，是环形缓冲 bug 的经典来源。
 *
 * ★ 编译运行：
 *     gcc -std=gnu11 -O2 -Wall -Wextra -Werror -Wshadow \
 *         tools/audio/audio_ring_test.c lib/media/audio/ring.c \
 *         -Ilib/media -o /tmp/audio_ring_test
 * ============================================================================ */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "lib/media/audio/ring.h"

/* ============================ 测试框架 ============================ */

static int32_t g_pass = 0;
static int32_t g_fail = 0;

#define CHECK(cond, fmt, ...)                                                 \
    do                                                                        \
    {                                                                         \
        if (cond)                                                             \
        {                                                                     \
            g_pass++;                                                         \
        }                                                                     \
        else                                                                  \
        {                                                                     \
            g_fail++;                                                         \
            printf("  ✗ [%s:%d] " fmt "\n", __FILE__, __LINE__,               \
                   ##__VA_ARGS__);                                            \
        }                                                                     \
    } while (0)

/* ============================ 测试 1：基本读写 ============================ */

static void test_basic(void)
{
    int16_t      ai16_buf[16];
    audio_ring_t st_ring;
    int16_t      ai16_in[8];
    int16_t      ai16_out[8];
    int32_t      i;

    printf("\n[1] 基本读写\n");

    CHECK(0 == audio_ring_init(&st_ring, ai16_buf, 16u), "init 失败");
    CHECK(1 == audio_ring_is_empty(&st_ring), "新建时应为空");
    CHECK(0u == audio_ring_count(&st_ring), "新建时 count 应为 0");

    /* ---- 写 4 个 ---- */
    for (i = 0; i < 4; i++) { ai16_in[i] = (int16_t)(100 + i); }
    audio_ring_push(&st_ring, ai16_in, 4u);

    CHECK(4u == audio_ring_count(&st_ring), "写入 4 个后 count 应为 4，实为 %u",
          audio_ring_count(&st_ring));
    CHECK(0 == audio_ring_is_empty(&st_ring), "有数据时不该为空");

    /* ---- 取 4 个，内容应完全一致（FIFO）---- */
    (void)memset(ai16_out, 0, sizeof(ai16_out));
    CHECK(1 == audio_ring_pop(&st_ring, ai16_out, 4u), "pop 4 个应成功");

    for (i = 0; i < 4; i++)
    {
        CHECK((int16_t)(100 + i) == ai16_out[i],
              "第 %d 个样本应为 %d，实为 %d（FIFO 顺序错）",
              i, 100 + i, ai16_out[i]);
    }

    CHECK(0u == audio_ring_count(&st_ring), "取空后 count 应为 0");
    CHECK(1 == audio_ring_is_empty(&st_ring), "取空后应为空");
}

/* ============================ 测试 2：pop 不足量 ============================ */

static void test_pop_insufficient(void)
{
    int16_t      ai16_buf[16];
    audio_ring_t st_ring;
    int16_t      ai16_in[3] = { 1, 2, 3 };
    int16_t      ai16_out[8];

    printf("\n[2] ★ pop 不足量时一个都不取\n");

    (void)audio_ring_init(&st_ring, ai16_buf, 16u);
    audio_ring_push(&st_ring, ai16_in, 3u);

    /* ---- 要 8 个但只有 3 个 → 必须失败且【不动】缓冲 ---- */
    (void)memset(ai16_out, 0x7F, sizeof(ai16_out));
    CHECK(0 == audio_ring_pop(&st_ring, ai16_out, 8u),
          "只有 3 个却要 8 个，pop 应返回 0");

    CHECK(3u == audio_ring_count(&st_ring),
          "★ pop 失败后 count 必须仍是 3（不能部分取出），实为 %u",
          audio_ring_count(&st_ring));

    CHECK((int16_t)0x7F7F == ai16_out[0],
          "★ pop 失败时不该写目标缓冲（实为 %d）", ai16_out[0]);

    /* ---- 再要恰好 3 个，应该成功 ---- */
    CHECK(1 == audio_ring_pop(&st_ring, ai16_out, 3u), "恰好 3 个应成功");
    CHECK(1 == ai16_out[0], "第 0 个应为 1，实为 %d", ai16_out[0]);
    CHECK(3 == ai16_out[2], "第 2 个应为 3，实为 %d", ai16_out[2]);
    CHECK(0u == audio_ring_count(&st_ring), "取完后应为空");
}

/* ============================ 测试 3：满了丢最老的 ★★ ============================ */

static void test_overflow_drops_oldest(void)
{
    int16_t      ai16_buf[8];       /* 容量只有 8，便于测满 */
    audio_ring_t st_ring;
    int16_t      ai16_in[8];
    int16_t      ai16_out[8];
    uint64_t     u64_dropped = 0, u64_overflows = 0;
    int32_t      i;

    printf("\n[3] ★★ 满了丢【最老的】（不是最新的）\n");

    (void)audio_ring_init(&st_ring, ai16_buf, 8u);

    /* ---- 先填满 8 个：值 = 10,11,...,17 ---- */
    for (i = 0; i < 8; i++) { ai16_in[i] = (int16_t)(10 + i); }
    audio_ring_push(&st_ring, ai16_in, 8u);
    CHECK(8u == audio_ring_count(&st_ring), "应满 8 个");

    /* ---- 再写 2 个：值 = 20,21 → 应挤掉最老的 10,11 ---- */
    ai16_in[0] = 20;
    ai16_in[1] = 21;
    audio_ring_push(&st_ring, ai16_in, 2u);

    CHECK(8u == audio_ring_count(&st_ring),
          "满了之后 count 仍应是 8（容量上限），实为 %u",
          audio_ring_count(&st_ring));

    audio_ring_get_stats(&st_ring, NULL, NULL, &u64_dropped, &u64_overflows);
    CHECK(2u == u64_dropped, "应丢弃 2 个样本，实为 %llu",
          (unsigned long long)u64_dropped);

    /* ★★ 核心断言：取出来的第一批应该是 12（最老的 10,11 已被丢弃）*/
    CHECK(1 == audio_ring_pop(&st_ring, ai16_out, 8u), "应能取 8 个");

    CHECK(12 == ai16_out[0],
          "★ 最老的应为 12（10,11 被丢了），实为 %d —— "
          "若是 10 说明丢的是最新的（错）", ai16_out[0]);
    CHECK(17 == ai16_out[5], "第 5 个应为 17，实为 %d", ai16_out[5]);
    CHECK(20 == ai16_out[6], "第 6 个应为 20（新写入的），实为 %d", ai16_out[6]);
    CHECK(21 == ai16_out[7], "第 7 个应为 21（新写入的），实为 %d", ai16_out[7]);

    printf("      丢 2 个最老的、保留最新写入的 ✓\n");
}

/* ============================ 测试 4：绕回边界 ★ ============================ */

static void test_wraparound(void)
{
    int16_t      ai16_buf[8];
    audio_ring_t st_ring;
    int16_t      ai16_in[4];
    int16_t      ai16_out[4];
    int32_t      round;
    int32_t      s32_bad = 0;

    printf("\n[4] ★ 绕回（wrap-around）边界\n");

    (void)audio_ring_init(&st_ring, ai16_buf, 8u);

    /* ================================================================
     * 反复"写 3 个、读 3 个"，让 head/tail 多次绕过 0 点。
     *
     * ★ 为什么必须测：环形缓冲的经典 bug 全在绕回时 ——
     *     head/tail 的取模算术、跨边界的 memcpy 拆分，
     *     在"没绕回"时都正常，一绕回就错位。
     *
     *   这里用"值可预测"的序列：第 round 轮写 1000+round*3 + i，
     *   读回来必须完全一致。任何错位都会被逐值比对抓到。
     * ================================================================ */
    for (round = 0; round < 20; round++)
    {
        int32_t i;

        for (i = 0; i < 3; i++)
        {
            ai16_in[i] = (int16_t)(1000 + round * 3 + i);
        }

        audio_ring_push(&st_ring, ai16_in, 3u);

        if (0 != audio_ring_pop(&st_ring, ai16_out, 3u))
        {
            for (i = 0; i < 3; i++)
            {
                if (ai16_out[i] != (int16_t)(1000 + round * 3 + i))
                {
                    s32_bad++;
                    if (s32_bad <= 3)
                    {
                        printf("      ✗ 第 %d 轮第 %d 个：期望 %d，实为 %d\n",
                               round, i, 1000 + round * 3 + i, ai16_out[i]);
                    }
                }
            }
        }
        else
        {
            s32_bad++;
            printf("      ✗ 第 %d 轮 pop 失败（明明刚写了 3 个）\n", round);
        }

        CHECK(0u == audio_ring_count(&st_ring),
              "第 %d 轮读完应为空", round);
    }

    CHECK(0 == s32_bad, "绕回测试有 %d 个值错位", s32_bad);

    /* ---- 另一种绕回：保持半满，让 tail 先绕回 ---- */
    {
        int32_t s32_bad2 = 0;

        for (round = 0; round < 20; round++)
        {
            int32_t i;

            /* 写 5 个（容量 8，不会满）*/
            for (i = 0; i < 5; i++)
            {
                ai16_in[i < 4 ? i : 0] = (int16_t)(2000 + round * 5 + i);
            }
            {
                int16_t ai16_tmp[5];
                for (i = 0; i < 5; i++) { ai16_tmp[i] = (int16_t)(2000 + round * 5 + i); }
                audio_ring_push(&st_ring, ai16_tmp, 5u);
            }

            /* 只读 3 个 → 留下 2 个，让 tail 逐渐落后并绕回 */
            if (0 != audio_ring_pop(&st_ring, ai16_out, 3u))
            {
                for (i = 0; i < 3; i++)
                {
                    if (ai16_out[i] != (int16_t)(2000 + round * 5 + i))
                    {
                        s32_bad2++;
                    }
                }
            }
            else
            {
                s32_bad2++;
            }

            /* 再读掉剩下的 2 个，回到干净状态 */
            if (0 != audio_ring_pop(&st_ring, ai16_out, 2u))
            {
                for (i = 0; i < 2; i++)
                {
                    if (ai16_out[i] != (int16_t)(2000 + round * 5 + 3 + i))
                    {
                        s32_bad2++;
                    }
                }
            }
            else
            {
                s32_bad2++;
            }

            (void)audio_ring_reset(&st_ring);
        }

        CHECK(0 == s32_bad2, "半满绕回测试有 %d 个值错位", s32_bad2);
        printf("      40 轮读写，head/tail 多次绕回，值全部正确 ✓\n");
    }
}

/* ============================ 测试 5：超大批量 ============================ */

static void test_oversized_push(void)
{
    int16_t      ai16_buf[8];
    audio_ring_t st_ring;
    int16_t      ai16_in[20];
    int16_t      ai16_out[8];
    uint64_t     u64_dropped = 0;
    int32_t      i;

    printf("\n[5] 单次写入超过容量\n");

    (void)audio_ring_init(&st_ring, ai16_buf, 8u);

    for (i = 0; i < 20; i++) { ai16_in[i] = (int16_t)(300 + i); }

    /* 容量 8，写 20 个 → 应只保留最后 8 个（312..319）*/
    audio_ring_push(&st_ring, ai16_in, 20u);

    CHECK(8u == audio_ring_count(&st_ring),
          "写入 20 超过容量 8 后 count 应为 8，实为 %u",
          audio_ring_count(&st_ring));

    audio_ring_get_stats(&st_ring, NULL, NULL, &u64_dropped, NULL);
    CHECK(12u == u64_dropped, "应丢弃 12 个（20-8），实为 %llu",
          (unsigned long long)u64_dropped);

    CHECK(1 == audio_ring_pop(&st_ring, ai16_out, 8u), "应能取 8 个");
    CHECK(312 == ai16_out[0],
          "★ 第一个应是 312（300..311 被丢弃），实为 %d", ai16_out[0]);
    CHECK(319 == ai16_out[7], "最后一个应是 319，实为 %d", ai16_out[7]);
}

/* ============================ 测试 6：参数与统计 ============================ */

static void test_param_and_stats(void)
{
    int16_t      ai16_buf[16];
    audio_ring_t st_ring;
    int16_t      ai16_in[4] = { 1, 2, 3, 4 };
    int16_t      ai16_out[4];
    uint64_t     u64_pushed = 0, u64_popped = 0;

    printf("\n[6] 参数校验与统计\n");

    CHECK(-1 == audio_ring_init(NULL, ai16_buf, 16u), "NULL 结构应返回 -1");
    CHECK(-1 == audio_ring_init(&st_ring, NULL, 16u), "NULL 缓冲应返回 -1");
    CHECK(-1 == audio_ring_init(&st_ring, ai16_buf, 0u), "容量 0 应返回 -1");

    /* ---- NULL 安全性（不该崩）---- */
    audio_ring_reset(NULL);
    audio_ring_push(NULL, ai16_in, 4u);
    CHECK(0 == audio_ring_pop(NULL, ai16_out, 4u), "NULL 应返回 0");
    CHECK(0u == audio_ring_count(NULL), "NULL count 应为 0");
    CHECK(1 == audio_ring_is_empty(NULL), "NULL 应视为空");
    audio_ring_get_stats(NULL, NULL, NULL, NULL, NULL);
    g_pass += 4;    /* 上面 4 个 NULL 调用没崩，记通过 */

    /* ---- 统计累计 ---- */
    (void)audio_ring_init(&st_ring, ai16_buf, 16u);
    audio_ring_push(&st_ring, ai16_in, 4u);
    (void)audio_ring_pop(&st_ring, ai16_out, 4u);
    audio_ring_push(&st_ring, ai16_in, 4u);

    audio_ring_get_stats(&st_ring, &u64_pushed, &u64_popped, NULL, NULL);
    CHECK(8u == u64_pushed, "累计写入应为 8，实为 %llu",
          (unsigned long long)u64_pushed);
    CHECK(4u == u64_popped, "累计取出应为 4，实为 %llu",
          (unsigned long long)u64_popped);

    /* ---- reset 只清数据、不清统计 ---- */
    audio_ring_reset(&st_ring);
    CHECK(0u == audio_ring_count(&st_ring), "reset 后应清空");

    audio_ring_get_stats(&st_ring, &u64_pushed, &u64_popped, NULL, NULL);
    CHECK(8u == u64_pushed,
          "★ reset 不该清统计（累计写入应仍为 8，实为 %llu）",
          (unsigned long long)u64_pushed);
}

/* ============================ main ============================ */

int main(void)
{
    printf("\n");
    printf("==============================================================\n");
    printf("  audio_ring 单元测试（关卡 10）\n");
    printf("==============================================================\n");

    test_basic();
    test_pop_insufficient();
    test_overflow_drops_oldest();    /* ★★ 核心 */
    test_wraparound();               /* ★ 环形缓冲 bug 高发区 */
    test_oversized_push();
    test_param_and_stats();

    printf("\n");
    printf("==============================================================\n");
    if (0 == g_fail)
    {
        printf("  ✅ 全部通过（%d 个断言）\n", g_pass);
    }
    else
    {
        printf("  ❌ 失败 %d 个（通过 %d）\n", g_fail, g_pass);
    }
    printf("==============================================================\n\n");

    return (0 == g_fail) ? 0 : 1;
}
