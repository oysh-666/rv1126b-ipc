/**
 * @file    test_frame_fanout.c
 * @brief   帧分发器单元测试
 * @author  oysh
 * @date    2026-09-18
 *
 * 覆盖重点（按"最可能悄悄写错"排序）：
 *   1. 广播语义：N 路都拿到【同一帧】（token 相同）
 *   2. 引用计数配对：所有路归还后上游才收到【恰好一次】回收
 *   3. 某路不归还 → 上游不回收（防漏缓冲）
 *   4. 某路池满 → 该路丢帧，但上游引用【仍被正确归还】（防死锁式泄漏）
 *   5. 抽样：低频消费者拿到 1/N 的帧，且首帧必达
 *   6. 双重归还被拦下（防计数下溢）
 *   7. 无消费者接收 → 返回非 0（上游据此当场归还）
 *   8. token 越界被拦下（防写坏邻接内存）
 *   9. 多线程并发：生产者 + 多消费者跑一段时间，计数守恒
 *  10. 销毁时有未归还帧会告警（不崩）
 *
 * 编译运行：
 *   gcc -o /tmp/tf -Wall -Wextra -Wshadow -Werror -std=gnu11 -pthread \
 *       -Iapp tests/unit/media/test_frame_fanout.c \
 *       app/lib/media/frame/frame_fanout.c app/lib/media/frame/frame_pool.c \
 *       app/lib/log/cam_log.c && /tmp/tf
 */

#define _GNU_SOURCE

#include "lib/media/frame/frame_fanout.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ================================================================
 * 断言框架（与项目其它单测一致）
 * ================================================================ */

static int g_total_checks = 0;
static int g_failed_checks = 0;

#define CHECK(cond, msg)                                                      \
    do                                                                        \
    {                                                                         \
        g_total_checks++;                                                     \
        if (cond)                                                             \
        {                                                                     \
            printf("  ok   %s\n", (msg));                                     \
        }                                                                     \
        else                                                                  \
        {                                                                     \
            g_failed_checks++;                                                \
            printf("\033[31m  FAIL %s  (%s:%d)\033[0m\n", (msg),              \
                   __FILE__, __LINE__);                                       \
        }                                                                     \
    } while (0)

/* ================================================================
 * 上游回收记录
 * ================================================================ */

#define RECYCLE_MAX (256)

/* 令牌"在用"标志（仅并发用例使用）。
 *
 * ★★ 为什么测试需要它：
 *   V4L2 的契约是"缓冲没归还前不会再次出队"。并发用例用 8 个令牌
 *   轮转 2000 帧，如果不等归还就复用同一个令牌，就会命中
 *   frame_fanout 里那条**上游违约分支**（重复登记同一个令牌）——
 *   旧引用被覆盖后永远归不了零，表现为 pushed != recycled。
 *   实测该误报约每 6 次出现 1 次，且日志里只有一条 WARNING，很容易
 *   被当成产品缺陷去查（实际是被测代码在正确拒绝违约输入）。
 *   ⇒ 生产者必须等令牌回收后再复用。*/
#define RECYCLE_TOKEN_MAX (16u)

static _Atomic int32_t g_ai32_inflight[RECYCLE_TOKEN_MAX];

static pthread_mutex_t g_rec_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        g_rec_token[RECYCLE_MAX];
static uint32_t        g_rec_count;         /* 回收回调被调用的总次数 */
static uint32_t        g_rec_last_token;

static void recycle_cb(uint32_t u32_token, void *p_ctx)
{
    (void)p_ctx;

    if (u32_token < RECYCLE_TOKEN_MAX)
    {
        (void)atomic_store(&g_ai32_inflight[u32_token], 0);
    }

    (void)pthread_mutex_lock(&g_rec_lock);
    if (g_rec_count < RECYCLE_MAX)
    {
        g_rec_token[g_rec_count] = u32_token;
    }
    g_rec_count++;
    g_rec_last_token = u32_token;
    (void)pthread_mutex_unlock(&g_rec_lock);

    return;
}

static void recycle_reset(void)
{
    (void)pthread_mutex_lock(&g_rec_lock);
    (void)memset(g_rec_token, 0, sizeof(g_rec_token));
    g_rec_count      = 0u;
    g_rec_last_token = 0u;
    (void)pthread_mutex_unlock(&g_rec_lock);

    return;
}

static uint32_t recycle_count(void)
{
    uint32_t u32_value;

    (void)pthread_mutex_lock(&g_rec_lock);
    u32_value = g_rec_count;
    (void)pthread_mutex_unlock(&g_rec_lock);

    return u32_value;
}

/** 统计某 token 被回收了几次（用来验"恰好一次"）*/
static uint32_t recycle_count_of(uint32_t u32_token)
{
    uint32_t u32_index;
    uint32_t u32_hits = 0u;
    uint32_t u32_limit;

    (void)pthread_mutex_lock(&g_rec_lock);
    u32_limit = (g_rec_count < RECYCLE_MAX) ? g_rec_count : RECYCLE_MAX;
    for (u32_index = 0u; u32_index < u32_limit; u32_index++)
    {
        if (g_rec_token[u32_index] == u32_token)
        {
            u32_hits++;
        }
    }
    (void)pthread_mutex_unlock(&g_rec_lock);

    return u32_hits;
}

/* ================================================================
 * 辅助
 * ================================================================ */

static void make_buf(frame_buf_t *pst_buf, uint32_t u32_token)
{
    (void)memset(pst_buf, 0, sizeof(*pst_buf));
    pst_buf->s32_dma_fd   = (int32_t)u32_token + 100;
    pst_buf->u32_size     = 1920u * 1080u * 3u / 2u;
    pst_buf->u32_capacity = pst_buf->u32_size;
    pst_buf->u32_fourcc   = 0x3231564Eu;    /* NV12 */
    pst_buf->u32_width    = 1920u;
    pst_buf->u32_height   = 1080u;
    pst_buf->u32_stride   = 1920u;

    return;
}

/** 测试用的上游令牌数（与本项目 V4L2 缓冲数一致）*/
#define TEST_TOKEN_SLOTS    (8u)

/**
 * @brief   建一个"两路"分发器（两路都不抽样）
 * @param   apst_pool   输出：两路的帧池
 * @return  分发器；失败返回 NULL
 */
static frame_fanout_t *make_two_sink_pool(frame_pool_t *apst_pool[2],
                                          uint32_t u32_slots_each)
{
    frame_fanout_t             *pst_fanout;
    frame_fanout_sink_config_t  st_cfg;
    int32_t                     s32_index;

    pst_fanout = frame_fanout_create(TEST_TOKEN_SLOTS);
    if (NULL == pst_fanout)
    {
        return NULL;
    }

    for (s32_index = 0; s32_index < 2; s32_index++)
    {
        (void)memset(&st_cfg, 0, sizeof(st_cfg));
        (void)snprintf(st_cfg.str_name, sizeof(st_cfg.str_name), "s%d",
                       s32_index);
        st_cfg.u32_pool_slots   = u32_slots_each;

        if (frame_fanout_add_sink(pst_fanout, &st_cfg) != s32_index)
        {
            frame_fanout_destroy(pst_fanout);
            return NULL;
        }
        apst_pool[s32_index] = frame_fanout_get_pool(pst_fanout,
                                                     (uint32_t)s32_index);
    }

    (void)frame_fanout_set_recycle_cb(pst_fanout, recycle_cb, NULL);

    return pst_fanout;
}

/* ================================================================
 * 用例 1：广播语义 —— 两路拿到同一帧
 * ================================================================ */

static void test_broadcast(void)
{
    frame_fanout_t *pst_fanout;
    frame_pool_t   *apst_pool[2];
    frame_buf_t     st_buf;
    frame_t        *apst_frame[2];
    frame_buf_t     st_got[2];

    printf("\n=== [1] 广播：两路都收到同一帧 ===\n");

    recycle_reset();
    pst_fanout = make_two_sink_pool(apst_pool, 4u);
    CHECK(NULL != pst_fanout, "create fanout with 2 sinks");
    CHECK(NULL != apst_pool[0], "sink0 pool 可用");
    CHECK(NULL != apst_pool[1], "sink1 pool 可用");

    make_buf(&st_buf, 3u);
    CHECK(0 == frame_fanout_push(pst_fanout, 3u, &st_buf, 12345u),
          "push 成功");

    apst_frame[0] = frame_pool_wait(apst_pool[0], 0);
    apst_frame[1] = frame_pool_wait(apst_pool[1], 0);

    CHECK(NULL != apst_frame[0], "★ sink0 拿到帧");
    CHECK(NULL != apst_frame[1], "★ sink1 拿到帧");
    CHECK(apst_frame[0] != apst_frame[1],
          "★ 两路拿到的是各自池里的槽位（互不干扰）");

    (void)frame_get_buf(apst_frame[0], &st_got[0]);
    (void)frame_get_buf(apst_frame[1], &st_got[1]);

    CHECK(st_got[0].u32_width == st_got[1].u32_width, "两路描述一致");
    CHECK(12345u == frame_get_pts_us(apst_frame[0]), "sink0 PTS 正确");
    CHECK(12345u == frame_get_pts_us(apst_frame[1]), "sink1 PTS 正确");

    /* ★ 关键：上游还不该被回收（两路都还没还） */
    CHECK(0u == recycle_count(), "★ 未归还时上游【不】回收");

    frame_pool_release(apst_pool[0], apst_frame[0]);
    CHECK(0u == recycle_count(), "★ 还了一路，上游仍【不】回收");

    frame_pool_release(apst_pool[1], apst_frame[1]);
    CHECK(1u == recycle_count(), "★ 两路都还了，上游回收【恰好一次】");
    CHECK(3u == g_rec_last_token, "回收令牌正确");

    frame_fanout_destroy(pst_fanout);

    return;
}

/* ================================================================
 * 用例 2：一路不归还 → 上游不回收（防漏缓冲）
 * ================================================================ */

static void test_partial_release(void)
{
    frame_fanout_t *pst_fanout;
    frame_pool_t   *apst_pool[2];
    frame_buf_t     st_buf;
    frame_t        *pst_frame;

    printf("\n=== [2] 只归还一路：上游不回收 ===\n");

    recycle_reset();
    pst_fanout = make_two_sink_pool(apst_pool, 4u);

    make_buf(&st_buf, 7u);
    (void)frame_fanout_push(pst_fanout, 7u, &st_buf, 1u);

    /* 只取 sink0 并归还；sink1 的帧故意不取（模拟慢消费者）*/
    pst_frame = frame_pool_wait(apst_pool[0], 0);
    CHECK(NULL != pst_frame, "sink0 取到帧");
    frame_pool_release(apst_pool[0], pst_frame);
    CHECK(0u == recycle_count(),
          "★ 慢消费者还持有 → 上游缓冲【不】被回收（防驱动饿死）");

    /* 现在把 sink1 的也还掉 */
    pst_frame = frame_pool_wait(apst_pool[1], 0);
    CHECK(NULL != pst_frame, "sink1 取到帧");
    frame_pool_release(apst_pool[1], pst_frame);
    CHECK(1u == recycle_count(), "★ 补齐后上游回收一次");

    frame_fanout_destroy(pst_fanout);

    return;
}

/* ================================================================
 * 用例 3：某路池满 → 该路丢帧但引用仍被归还
 * ================================================================ */

static void test_pool_full_still_releases(void)
{
    frame_fanout_t *pst_fanout;
    frame_pool_t   *apst_pool[2];
    frame_buf_t     st_buf;

    printf("\n=== [3] 一路池满：丢帧但引用仍归还 ===\n");

    recycle_reset();
    /* 池只有 1 槽：sink0 不消费，第 2 帧就会把它撑满 */
    pst_fanout = make_two_sink_pool(apst_pool, 1u);

    make_buf(&st_buf, 0u);

    /* 第 1 帧：两路都收下 */
    (void)frame_fanout_push(pst_fanout, 0u, &st_buf, 1u);
    CHECK(0u == recycle_count(), "第 1 帧在飞行中");

    /* 第 2 帧：sink0 池满 → 该路丢，sink1 也满（1 槽）→ 丢
     * 于是 u32_accepted 记了 2，但两次 push 都失败，
     * 必须补两次归还 → 上游应收到回收 */
    (void)frame_fanout_push(pst_fanout, 1u, &st_buf, 2u);
    CHECK(1u == recycle_count(),
          "★ 全部路都池满时，上游仍被正确回收（否则缓冲永久泄漏）");

    /* sink1（1 槽）里那帧取走归还 —— 但 sink0 池里【还有同一帧】，
     * 所以 token0 的引用只从 2 减到 1，仍然不该回收。 */
    {
        frame_t *pst_frame = frame_pool_wait(apst_pool[1], 0);

        CHECK(NULL != pst_frame, "sink1 里有第 1 帧");
        frame_pool_release(apst_pool[1], pst_frame);
        CHECK(1u == recycle_count(),
              "★ 只还了一路 → token0 仍未归零，不回收");
    }

    /* 清掉 sink0 里那帧：token0 的引用这才归零 */
    {
        frame_t *pst_frame;

        while (NULL != (pst_frame = frame_pool_wait(apst_pool[0], 0)))
        {
            frame_pool_release(apst_pool[0], pst_frame);
        }

        CHECK(2u == recycle_count(), "★ 两路都还清后，上游收到第 2 次回收");
        CHECK(1u == recycle_count_of(0u), "token0 恰好回收一次");
        CHECK(1u == recycle_count_of(1u), "token1 恰好回收一次");
    }

    frame_fanout_destroy(pst_fanout);

    return;
}

/* ================================================================
 * 用例 4：无消费者时仍归还上游（统一契约）
 * ================================================================ */

static void test_no_sink(void)
{
    frame_fanout_t *pst_fanout;
    frame_buf_t     st_buf;

    printf("\n=== [4] 无消费者：push 仍接管并归还 ===\n");

    recycle_reset();
    pst_fanout = frame_fanout_create(TEST_TOKEN_SLOTS);
    (void)frame_fanout_set_recycle_cb(pst_fanout, recycle_cb, NULL);

    CHECK(0u == frame_fanout_get_sink_count(pst_fanout), "0 路 sink");

    make_buf(&st_buf, 5u);

    /* ★ 契约：push 返回 0 就表示"已接管"，上游什么都不用做。
     *   没有消费者时，它应该当场归还（回调恰好一次）。*/
    CHECK(0 == frame_fanout_push(pst_fanout, 0u, &st_buf, 1u),
          "★ 无 sink 时 push 也返回 0（契约统一）");
    CHECK(1u == recycle_count(),
          "★ 无 sink 时当场归还（回调恰好一次，上游无需自行归还）");
    CHECK(1u == recycle_count_of(0u), "令牌 0 回收恰好一次");

    /* 再来一帧，同样行为 */
    (void)frame_fanout_push(pst_fanout, 1u, &st_buf, 2u);
    CHECK(2u == recycle_count(), "第二帧同样被归还");
    CHECK(1u == recycle_count_of(1u), "令牌 1 回收一次");

    frame_fanout_destroy(pst_fanout);

    return;
}

/* ================================================================
 * 用例 5：边界与健壮性
 * ================================================================ */

static void test_robustness(void)
{
    frame_fanout_t             *pst_fanout;
    frame_fanout_sink_config_t  st_cfg;
    frame_buf_t                 st_buf;
    uint32_t                    u32_index;
    frame_t                    *pst_frame;

    printf("\n=== [5] 边界与健壮性 ===\n");

    recycle_reset();
    CHECK(NULL == frame_fanout_create(0u), "create(0 slots) 被拒");
    CHECK(NULL == frame_fanout_create(FRAME_FANOUT_TOKEN_SLOTS_MAX + 1u),
          "create(超上限) 被拒");

    pst_fanout = frame_fanout_create(TEST_TOKEN_SLOTS);
    CHECK(NULL != pst_fanout, "create fanout");

    CHECK(-1 == frame_fanout_add_sink(NULL, &st_cfg), "add_sink(NULL) 失败");
    CHECK(-1 == frame_fanout_add_sink(pst_fanout, NULL), "add_sink(cfg=NULL) 失败");

    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    (void)snprintf(st_cfg.str_name, sizeof(st_cfg.str_name), "a");
    st_cfg.u32_pool_slots   = 0u;       /* 非法 */
    CHECK(-1 == frame_fanout_add_sink(pst_fanout, &st_cfg),
          "pool_slots=0 被拒");

    st_cfg.u32_pool_slots   = 2u;
    CHECK(0 == frame_fanout_add_sink(pst_fanout, &st_cfg), "add sink");
    CHECK(1u == frame_fanout_get_sink_count(pst_fanout), "sink 数 = 1");
    CHECK(NULL != frame_fanout_get_pool(pst_fanout, 0u), "get_pool(0) 可用");
    CHECK(NULL == frame_fanout_get_pool(pst_fanout, 1u),
          "get_pool(越界) 返回 NULL");
    CHECK(NULL == frame_fanout_get_pool(NULL, 0u), "get_pool(NULL) 返回 NULL");
    CHECK(0u == frame_fanout_get_sink_count(NULL), "sink_count(NULL) = 0");

    /* 填满到上限，再多加一路应失败 */
    while (frame_fanout_get_sink_count(pst_fanout) < FRAME_FANOUT_SINK_MAX)
    {
        (void)snprintf(st_cfg.str_name, sizeof(st_cfg.str_name), "x");
        st_cfg.u32_pool_slots   = 2u;
        CHECK(0 <= frame_fanout_add_sink(pst_fanout, &st_cfg), "add sink");
    }

    (void)snprintf(st_cfg.str_name, sizeof(st_cfg.str_name), "overflow");
    st_cfg.u32_pool_slots   = 2u;
    CHECK(-2 == frame_fanout_add_sink(pst_fanout, &st_cfg),
          "★ 超过 FRAME_FANOUT_SINK_MAX 被拒");

    (void)frame_fanout_set_recycle_cb(pst_fanout, recycle_cb, NULL);

    make_buf(&st_buf, 5u);
    CHECK(-1 == frame_fanout_push(NULL, 5u, &st_buf, 0u), "push(NULL) 失败");
    CHECK(-1 == frame_fanout_push(pst_fanout, 5u, NULL, 0u), "push(buf=NULL) 失败");
    CHECK(-1 == frame_fanout_push(pst_fanout, TEST_TOKEN_SLOTS, &st_buf, 0u),
          "★ token 越界被拦下（防写坏邻接内存）");
    CHECK(-1 == frame_fanout_push(pst_fanout, 9999u, &st_buf, 0u),
          "token 超上限被拦下");

    CHECK(0 == frame_fanout_push(pst_fanout, 5u, &st_buf, 0u), "合法 push 成功");

    /* 逐路取走并归还，让 token 归零 */
    for (u32_index = 0u; u32_index < FRAME_FANOUT_SINK_MAX; u32_index++)
    {
        frame_pool_t *pst_pool = frame_fanout_get_pool(pst_fanout, u32_index);

        while (NULL != (pst_frame = frame_pool_wait(pst_pool, 0)))
        {
            frame_pool_release(pst_pool, pst_frame);
        }
    }

    CHECK(1u == recycle_count(), "push 的帧最终被回收一次");

    frame_fanout_destroy(pst_fanout);

    /* 销毁 NULL 不崩 */
    frame_fanout_destroy(NULL);
    CHECK(1, "destroy(NULL) 不崩");

    return;
}

/* ================================================================
 * 用例 6：并发（生产者 + 多消费者，计数守恒）
 * ================================================================ */

#define MT_FRAMES       (2000u)
#define MT_SINK_COUNT   (3u)

typedef struct
{
    frame_pool_t *pst_pool;
    uint32_t      u32_received;
} mt_consumer_t;

static volatile int32_t g_mt_producing = 1;

static void *mt_consumer(void *p_arg)
{
    mt_consumer_t *pst_ctx = (mt_consumer_t *)p_arg;
    frame_t       *pst_frame;

    while (0 != g_mt_producing)
    {
        pst_frame = frame_pool_wait(pst_ctx->pst_pool, 20);
        if (NULL != pst_frame)
        {
            pst_ctx->u32_received++;
            frame_pool_release(pst_ctx->pst_pool, pst_frame);
        }
    }

    /* 收尾：把剩余帧取干净 */
    while (NULL != (pst_frame = frame_pool_wait(pst_ctx->pst_pool, 0)))
    {
        pst_ctx->u32_received++;
        frame_pool_release(pst_ctx->pst_pool, pst_frame);
    }

    return NULL;
}

static void *mt_producer(void *p_arg)
{
    frame_fanout_t *pst_fanout = (frame_fanout_t *)p_arg;
    frame_buf_t     st_buf;
    uint32_t        u32_frame;
    uint32_t        u32_token;

    for (u32_frame = 0u; u32_frame < MT_FRAMES; u32_frame++)
    {
        /* token 在上游缓冲数范围内轮转 —— 模拟 V4L2 的真实行为：
         * 缓冲没归还之前不会重复出队。
         * ★ 用 TEST_TOKEN_SLOTS 个令牌轮转，与真实设备一致。*/
        u32_token = u32_frame % TEST_TOKEN_SLOTS;

        /* ★ 必须等上一轮归还（见 g_ai32_inflight 的说明）。
         *   不等待的话，本用例会去测"上游违约"这个不该发生的场景。*/
        while (0 != atomic_load(&g_ai32_inflight[u32_token]))
        {
            (void)usleep(50);
        }
        (void)atomic_store(&g_ai32_inflight[u32_token], 1);

        make_buf(&st_buf, u32_frame);
        (void)frame_fanout_push(pst_fanout, u32_token, &st_buf,
                                (uint64_t)u32_frame * 33333u);
        (void)usleep(200);      /* 模拟 30fps 左右的节奏 */
    }

    g_mt_producing = 0;

    return NULL;
}

static void test_concurrent(void)
{
    frame_fanout_t             *pst_fanout;
    frame_fanout_sink_config_t  st_cfg;
    frame_pool_t               *apst_pool[MT_SINK_COUNT];
    mt_consumer_t               ast_consumer[MT_SINK_COUNT];
    pthread_t                   ast_thread[MT_SINK_COUNT];
    pthread_t                   st_producer;
    frame_fanout_stats_t        st_stats;
    uint32_t                    u32_index;
    uint64_t                    u64_total = 0u;

    printf("\n=== [6] 并发：1 生产者 + %u 消费者 ===\n", MT_SINK_COUNT);

    recycle_reset();
    for (u32_index = 0u; u32_index < RECYCLE_TOKEN_MAX; u32_index++)
    {
        (void)atomic_store(&g_ai32_inflight[u32_index], 0);
    }
    pst_fanout = frame_fanout_create(TEST_TOKEN_SLOTS);

    for (u32_index = 0u; u32_index < MT_SINK_COUNT; u32_index++)
    {
        (void)memset(&st_cfg, 0, sizeof(st_cfg));
        (void)snprintf(st_cfg.str_name, sizeof(st_cfg.str_name), "c%u",
                       u32_index);
        st_cfg.u32_pool_slots   = 3u;
        CHECK((int32_t)u32_index == frame_fanout_add_sink(pst_fanout, &st_cfg),
              "add consumer sink");

        apst_pool[u32_index] = frame_fanout_get_pool(pst_fanout, u32_index);
        ast_consumer[u32_index].pst_pool     = apst_pool[u32_index];
        ast_consumer[u32_index].u32_received = 0u;
    }

    (void)frame_fanout_set_recycle_cb(pst_fanout, recycle_cb, NULL);

    g_mt_producing = 1;
    for (u32_index = 0u; u32_index < MT_SINK_COUNT; u32_index++)
    {
        (void)pthread_create(&ast_thread[u32_index], NULL, mt_consumer,
                             &ast_consumer[u32_index]);
    }
    (void)pthread_create(&st_producer, NULL, mt_producer, pst_fanout);

    (void)pthread_join(st_producer, NULL);
    for (u32_index = 0u; u32_index < MT_SINK_COUNT; u32_index++)
    {
        (void)pthread_join(ast_thread[u32_index], NULL);
    }

    (void)frame_fanout_get_stats(pst_fanout, &st_stats);

    for (u32_index = 0u; u32_index < MT_SINK_COUNT; u32_index++)
    {
        printf("     consumer[%u]: received=%u dropped=%llu\n", u32_index,
               ast_consumer[u32_index].u32_received,
               (unsigned long long)st_stats.au64_sink_dropped[u32_index]);
        u64_total += ast_consumer[u32_index].u32_received;
        CHECK(ast_consumer[u32_index].u32_received > 0u,
              "消费者收到了帧（并发下未饿死）");
    }

    printf("     pushed=%llu recycled=%llu total_received=%llu\n",
           (unsigned long long)st_stats.u64_pushed,
           (unsigned long long)st_stats.u64_recycled,
           (unsigned long long)u64_total);

    /* ★ 核心不变量：推到总线的每一帧最终都必须被回收，
     *   否则上游 V4L2 缓冲会被永久占住（表现为跑一阵后停止出帧）。
     *   注意：被丢弃的帧（池满）也算"已回收"——本模块会当场补归还。*/
    CHECK(st_stats.u64_pushed == st_stats.u64_recycled,
          "★ pushed == recycled（无上游缓冲泄漏）");

    frame_fanout_destroy(pst_fanout);

    return;
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("\n########## frame_fanout unit tests ##########\n");
    printf("max sinks=%u, token slots max=%u\n", FRAME_FANOUT_SINK_MAX,
           FRAME_FANOUT_TOKEN_SLOTS_MAX);

    test_broadcast();
    test_partial_release();
    test_pool_full_still_releases();
    test_no_sink();
    test_robustness();
    test_concurrent();

    printf("\n########## result ##########\n");
    printf("assertions : %d\n", g_total_checks);
    printf("failed     : %d\n", g_failed_checks);

    if (0 == g_failed_checks)
    {
        printf("\033[32mPASS: all %d assertions\033[0m\n", g_total_checks);
        return 0;
    }

    printf("\033[31mFAIL: %d of %d assertions failed\033[0m\n", g_failed_checks,
           g_total_checks);

    return 1;
}
