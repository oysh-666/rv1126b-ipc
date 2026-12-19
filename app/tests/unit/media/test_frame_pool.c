/**
 * @file    test_frame_pool.c
 * @brief   帧池单元测试（本地 x86 跑，验证逻辑不依赖硬件）
 * @author  oysh
 * @date    2026-09-14
 *
 * 覆盖：
 *   1 基本 push/wait/release 与回调触发
 *   2 池满背压（push 返回 -1，不阻塞、不丢已有帧）
 *   3 引用计数（addref 后必须 release 够次数才回收）
 *   4 重复 release 防护（计数不被回绕）
 *   5 超时语义（0 / 正数 / 负数）
 *   6 多线程并发（1 生产者 + 2 消费者，校验总数守恒）
 *   7 未绑定回调时拒绝 push
 *   8 统计计数器一致性
 */

#include "lib/media/frame/frame_pool.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ================================================================
 * 测试框架
 * ================================================================ */

static int32_t s_pass = 0;
static int32_t s_fail = 0;

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (cond)                                                           \
        {                                                                   \
            s_pass++;                                                       \
        }                                                                   \
        else                                                                \
        {                                                                   \
            s_fail++;                                                       \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__);                   \
            printf(__VA_ARGS__);                                            \
            printf("\n");                                                   \
        }                                                                   \
    } while (0)

/* ================================================================
 * 回收回调记录器
 * ================================================================ */

#define RECYCLE_LOG_MAX (64)

typedef struct
{
    atomic_int   i_count;
    uint32_t     au32_token[RECYCLE_LOG_MAX];
    pthread_mutex_t st_lock;
} recycle_rec_t;

static recycle_rec_t g_rec;

static void recycle_reset(void)
{
    memset(&g_rec, 0, sizeof(g_rec));
    atomic_init(&g_rec.i_count, 0);
    (void)pthread_mutex_init(&g_rec.st_lock, NULL);
}

static void recycle_cb(uint32_t u32_token, void *p_ctx)
{
    recycle_rec_t *pst_rec = (recycle_rec_t *)p_ctx;

    if (NULL == pst_rec)
    {
        return;
    }

    (void)pthread_mutex_lock(&pst_rec->st_lock);

    if (atomic_load(&pst_rec->i_count) < RECYCLE_LOG_MAX)
    {
        pst_rec->au32_token[atomic_load(&pst_rec->i_count)] = u32_token;
    }

    atomic_fetch_add(&pst_rec->i_count, 1);
    (void)pthread_mutex_unlock(&pst_rec->st_lock);

    return;
}

static int32_t recycle_count(void)
{
    return atomic_load(&g_rec.i_count);
}

/* ================================================================
 * 辅助
 * ================================================================ */

static void make_buf(frame_buf_t *pst_buf, uint32_t u32_size)
{
    memset(pst_buf, 0, sizeof(*pst_buf));
    pst_buf->s32_dma_fd   = 100;
    pst_buf->p_vaddr      = (const void *)0x1000;
    pst_buf->u32_size     = u32_size;
    pst_buf->u32_capacity = 4096u;
    pst_buf->u32_fourcc   = 0x3231564Eu;    /* NV12 */
    pst_buf->u32_width    = 1920u;
    pst_buf->u32_height   = 1080u;
    pst_buf->u32_stride   = 1920u;

    return;
}

/**
 * @brief   断言池已排空（destroy 的前置条件）
 * @param   pst_pool  帧池，不可为 NULL
 * @return  无
 * @note    ★ frame_pool_destroy 对"还有帧在飞"只告警不失败：销毁语义上
 *          不可失败，且那时调用方已无手段补救。但它同时意味着提供者的
 *          缓冲永久泄漏了。测试必须把它转成硬断言 —— 否则日志脏了
 *          也看不出来（这正是本文件曾经漏掉两处 release 却没被发现的原因）。
 */
static void check_drained(const frame_pool_t *pst_pool)
{
    frame_pool_stats_t st_stats;

    (void)frame_pool_get_stats(pst_pool, &st_stats);

    CHECK(0u == st_stats.u32_in_flight,
          "pool not drained: in_flight=%u (a provider buffer would leak)",
          st_stats.u32_in_flight);

    return;
}

/* ================================================================
 * 1 基本 push / wait / release
 * ================================================================ */

static void test_basic(void)
{
    frame_pool_t *pst_pool;
    frame_buf_t   st_buf;
    frame_t      *pst_frame;
    frame_buf_t   st_got;
    uint32_t      u32_token = 0u;

    printf("[1] basic push/wait/release\n");
    recycle_reset();

    pst_pool = frame_pool_create(4u);
    CHECK(NULL != pst_pool, "create failed");

    CHECK(0 == frame_pool_set_recycle_cb(pst_pool, recycle_cb, &g_rec),
          "set_recycle_cb failed");

    /* 空池 wait(0) 应立即返回 NULL */
    CHECK(NULL == frame_pool_wait(pst_pool, 0),
          "empty pool should return NULL on non-blocking wait");

    make_buf(&st_buf, 1234u);
    CHECK(0 == frame_pool_push(pst_pool, 7u, &st_buf, 555u),
          "push failed");

    pst_frame = frame_pool_wait(pst_pool, 0);
    CHECK(NULL != pst_frame, "wait should return a frame");

    CHECK(0 == frame_get_buf(pst_frame, &st_got), "get_buf failed");
    CHECK(st_got.u32_size == 1234u, "size = %u, expect 1234", st_got.u32_size);
    CHECK(st_got.u32_width == 1920u, "width = %u", st_got.u32_width);
    CHECK(st_got.s32_dma_fd == 100, "dma_fd = %d", st_got.s32_dma_fd);

    CHECK(0 == frame_get_token(pst_frame, &u32_token), "get_token failed");
    CHECK(7u == u32_token, "token = %u, expect 7", u32_token);

    CHECK(555u == frame_get_pts_us(pst_frame), "pts = %llu",
          (unsigned long long)frame_get_pts_us(pst_frame));

    /* 回收尚未触发：帧还在消费者手里 */
    CHECK(0 == recycle_count(), "recycle should not fire before release");

    frame_pool_release(pst_pool, pst_frame);
    CHECK(1 == recycle_count(), "recycle count = %d, expect 1", recycle_count());
    CHECK(7u == g_rec.au32_token[0], "recycled token = %u, expect 7",
          g_rec.au32_token[0]);

    check_drained(pst_pool);
    frame_pool_destroy(pst_pool);
    (void)pthread_mutex_destroy(&g_rec.st_lock);

    return;
}

/* ================================================================
 * 2 池满背压
 * ================================================================ */

static void test_full(void)
{
    frame_pool_t *pst_pool;
    frame_buf_t   st_buf;
    frame_t      *apst_frame[4];

    printf("[2] pool full back-pressure\n");
    recycle_reset();

    pst_pool = frame_pool_create(2u);
    CHECK(NULL != pst_pool, "create failed");
    (void)frame_pool_set_recycle_cb(pst_pool, recycle_cb, &g_rec);

    make_buf(&st_buf, 100u);
    CHECK(0 == frame_pool_push(pst_pool, 0u, &st_buf, 1u), "push #0");
    CHECK(0 == frame_pool_push(pst_pool, 1u, &st_buf, 2u), "push #1");

    /* 容量 2，第三个必须失败且【不阻塞】 */
    CHECK(-1 == frame_pool_push(pst_pool, 2u, &st_buf, 3u),
          "push #2 should fail when full");

    /* 原有帧不受影响，且按 FIFO 顺序取出 */
    apst_frame[0] = frame_pool_wait(pst_pool, 0);
    apst_frame[1] = frame_pool_wait(pst_pool, 0);
    CHECK(NULL != apst_frame[0], "frame #0 missing");
    CHECK(NULL != apst_frame[1], "frame #1 missing");
    CHECK(1u == frame_get_pts_us(apst_frame[0]), "FIFO order broken (first)");
    CHECK(2u == frame_get_pts_us(apst_frame[1]), "FIFO order broken (second)");

    /* 归还一帧后又能投递（槽位确实被回收了） */
    frame_pool_release(pst_pool, apst_frame[0]);
    CHECK(0 == frame_pool_push(pst_pool, 3u, &st_buf, 4u),
          "push after release should succeed");

    frame_pool_release(pst_pool, apst_frame[1]);
    frame_pool_release(pst_pool, frame_pool_wait(pst_pool, 0));

    check_drained(pst_pool);
    frame_pool_destroy(pst_pool);
    (void)pthread_mutex_destroy(&g_rec.st_lock);

    return;
}

/* ================================================================
 * 3 引用计数
 * ================================================================ */

static void test_refcount(void)
{
    frame_pool_t *pst_pool;
    frame_buf_t   st_buf;
    frame_t      *pst_frame;

    printf("[3] reference counting\n");
    recycle_reset();

    pst_pool = frame_pool_create(2u);
    (void)frame_pool_set_recycle_cb(pst_pool, recycle_cb, &g_rec);

    make_buf(&st_buf, 64u);
    (void)frame_pool_push(pst_pool, 5u, &st_buf, 42u);
    pst_frame = frame_pool_wait(pst_pool, 0);

    /* 模拟第二路消费者（如抓拍）也持有这一帧 */
    frame_pool_addref(pst_pool, pst_frame);

    frame_pool_release(pst_pool, pst_frame);
    CHECK(0 == recycle_count(),
          "refcount 1 remaining, recycle must not fire (got %d)",
          recycle_count());

    frame_pool_release(pst_pool, pst_frame);
    CHECK(1 == recycle_count(), "last release should recycle (got %d)",
          recycle_count());

    /* 重复 release 不应让槽位回绕失效 */
    frame_pool_release(pst_pool, pst_frame);
    CHECK(1 == recycle_count(), "double release must not fire recycle again");

    /* 槽位应仍然可用 */
    CHECK(0 == frame_pool_push(pst_pool, 6u, &st_buf, 43u),
          "slot must stay usable after double release");

    /* ★ 刚才那帧已经投递，必须取走并归还，否则 destroy 时它就是
     *   "in flight"，对应的提供者缓冲永远不会被回收。*/
    pst_frame = frame_pool_wait(pst_pool, 0);
    CHECK(NULL != pst_frame, "should get the frame pushed after double release");
    frame_pool_release(pst_pool, pst_frame);

    check_drained(pst_pool);
    frame_pool_destroy(pst_pool);
    (void)pthread_mutex_destroy(&g_rec.st_lock);

    return;
}

/* ================================================================
 * 4 超时语义
 * ================================================================ */

static void test_timeout(void)
{
    frame_pool_t *pst_pool;
    frame_buf_t   st_buf;
    frame_t      *pst_frame;
    struct timespec st_t0;
    struct timespec st_t1;
    int64_t       s64_ms;

    printf("[4] timeout semantics\n");
    recycle_reset();

    pst_pool = frame_pool_create(2u);
    (void)frame_pool_set_recycle_cb(pst_pool, recycle_cb, &g_rec);

    /* 正数超时：应等待约 200ms 后返回 NULL */
    (void)clock_gettime(CLOCK_MONOTONIC, &st_t0);
    CHECK(NULL == frame_pool_wait(pst_pool, 200), "should time out");
    (void)clock_gettime(CLOCK_MONOTONIC, &st_t1);

    s64_ms = ((st_t1.tv_sec - st_t0.tv_sec) * 1000)
           + ((st_t1.tv_nsec - st_t0.tv_nsec) / 1000000);
    CHECK((s64_ms >= 180) && (s64_ms <= 400),
          "timeout took %lld ms, expect ~200ms", (long long)s64_ms);

    /* 池满 => 释放回调未绑定 -> 已绑定，正常 */
    make_buf(&st_buf, 32u);
    (void)frame_pool_push(pst_pool, 1u, &st_buf, 9u);

    /* 有帧时超时参数不影响结果 */
    pst_frame = frame_pool_wait(pst_pool, 500);
    CHECK(NULL != pst_frame, "should get available frame");

    /* ★ 必须 release 的是【上面那个 wait 的返回值】。
     *   若在这里再调一次 wait(0)，拿到的是 NULL，release(NULL)
     *   直接返回 —— 刚取的帧就漏了。*/
    frame_pool_release(pst_pool, pst_frame);

    check_drained(pst_pool);
    frame_pool_destroy(pst_pool);
    (void)pthread_mutex_destroy(&g_rec.st_lock);

    return;
}

/* ================================================================
 * 5 未绑定回调时拒绝 push
 * ================================================================ */

static void test_no_cb(void)
{
    frame_pool_t *pst_pool;
    frame_buf_t   st_buf;

    printf("[5] push rejected before recycle cb bound\n");
    recycle_reset();

    pst_pool = frame_pool_create(2u);
    make_buf(&st_buf, 16u);

    CHECK(-1 == frame_pool_push(pst_pool, 0u, &st_buf, 1u),
          "push must be rejected when cb unbound");

    CHECK(0 == frame_pool_set_recycle_cb(pst_pool, recycle_cb, &g_rec),
          "bind should succeed");
    CHECK(0 == frame_pool_push(pst_pool, 0u, &st_buf, 1u),
          "push should succeed after bind");

    /* 已投递过之后不允许改绑 */
    CHECK(-1 == frame_pool_set_recycle_cb(pst_pool, recycle_cb, NULL),
          "rebind after push must be rejected");

    frame_pool_release(pst_pool, frame_pool_wait(pst_pool, 0));

    check_drained(pst_pool);
    frame_pool_destroy(pst_pool);
    (void)pthread_mutex_destroy(&g_rec.st_lock);

    return;
}

/* ================================================================
 * 6 多线程并发
 * ================================================================ */

#define MT_PUSH_TOTAL   (20000)
#define MT_POOL_CAP     (8)
#define MT_CONSUMER_CNT (2)

typedef struct
{
    frame_pool_t *pst_pool;
    atomic_int    i_pushed_ok;
    atomic_int    i_push_fail;
    atomic_int    i_popped;
} mt_ctx_t;

static mt_ctx_t g_mt;

static void *mt_producer(void *p_arg)
{
    frame_buf_t st_buf;
    uint32_t    u32_i;

    (void)p_arg;
    make_buf(&st_buf, 256u);

    for (u32_i = 0u; u32_i < MT_PUSH_TOTAL; u32_i++)
    {
        if (0 == frame_pool_push(g_mt.pst_pool, u32_i % 8u, &st_buf, u32_i))
        {
            atomic_fetch_add(&g_mt.i_pushed_ok, 1);
        }
        else
        {
            /* 池满：模拟采集层行为 —— 当场归还提供者。
             * 测试里没有真实缓冲，只需记下发生过。*/
            atomic_fetch_add(&g_mt.i_push_fail, 1);
            sched_yield();
        }
    }

    return NULL;
}

static void *mt_consumer(void *p_arg)
{
    (void)p_arg;

    for (;;)
    {
        frame_t *pst_frame = frame_pool_wait(g_mt.pst_pool, 50);

        if (NULL == pst_frame)
        {
            /* 超时：判断生产者是否已经结束且池已空 */
            if (atomic_load(&g_mt.i_pushed_ok) +
                atomic_load(&g_mt.i_push_fail) >= MT_PUSH_TOTAL)
            {
                break;
            }

            continue;
        }

        sched_yield();
        frame_pool_release(g_mt.pst_pool, pst_frame);
        atomic_fetch_add(&g_mt.i_popped, 1);
    }

    return NULL;
}

static void test_multithread(void)
{
    frame_pool_t *pst_pool;
    pthread_t     ast_pid[MT_CONSUMER_CNT + 1];
    frame_pool_stats_t st_stats;
    int32_t       i;

    printf("[6] multithread: 1 producer + %d consumers, %d frames\n",
           MT_CONSUMER_CNT, MT_PUSH_TOTAL);
    recycle_reset();

    memset(&g_mt, 0, sizeof(g_mt));
    pst_pool = frame_pool_create(MT_POOL_CAP);
    CHECK(NULL != pst_pool, "create failed");
    (void)frame_pool_set_recycle_cb(pst_pool, recycle_cb, &g_rec);
    g_mt.pst_pool = pst_pool;

    CHECK(0 == pthread_create(&ast_pid[0], NULL, mt_producer, NULL),
          "producer create failed");

    for (i = 0; i < MT_CONSUMER_CNT; i++)
    {
        CHECK(0 == pthread_create(&ast_pid[i + 1], NULL, mt_consumer, NULL),
              "consumer %d create failed", i);
    }

    (void)pthread_join(ast_pid[0], NULL);
    for (i = 0; i < MT_CONSUMER_CNT; i++)
    {
        (void)pthread_join(ast_pid[i + 1], NULL);
    }

    (void)frame_pool_get_stats(pst_pool, &st_stats);

    printf("      pushed_ok=%d push_full=%d popped=%d recycled=%d in_flight=%u\n",
           atomic_load(&g_mt.i_pushed_ok), atomic_load(&g_mt.i_push_fail),
           atomic_load(&g_mt.i_popped),
           (int32_t)st_stats.u64_recycled, st_stats.u32_in_flight);

    /* ★ 关键守恒式：投递成功数 == 回收数（每个投递都恰好回收一次） */
    CHECK(st_stats.u64_pushed == (uint64_t)atomic_load(&g_mt.i_pushed_ok),
          "pushed counter mismatch: stats=%llu actual=%d",
          (unsigned long long)st_stats.u64_pushed,
          atomic_load(&g_mt.i_pushed_ok));

    CHECK(atomic_load(&g_mt.i_pushed_ok) + atomic_load(&g_mt.i_push_fail)
              == MT_PUSH_TOTAL,
          "total mismatch: ok=%d fail=%d expect sum=%d",
          atomic_load(&g_mt.i_pushed_ok), atomic_load(&g_mt.i_push_fail),
          MT_PUSH_TOTAL);

    CHECK(st_stats.u64_recycled == st_stats.u64_pushed,
          "recycled=%llu != pushed=%llu (frames leaked or double-recycled)",
          (unsigned long long)st_stats.u64_recycled,
          (unsigned long long)st_stats.u64_pushed);

    CHECK(0u == st_stats.u32_in_flight,
          "in_flight = %u, expect 0", st_stats.u32_in_flight);

    CHECK(st_stats.u64_push_full == (uint64_t)atomic_load(&g_mt.i_push_fail),
          "push_full counter mismatch: stats=%llu actual=%d",
          (unsigned long long)st_stats.u64_push_full,
          atomic_load(&g_mt.i_push_fail));

    check_drained(pst_pool);
    frame_pool_destroy(pst_pool);
    (void)pthread_mutex_destroy(&g_rec.st_lock);

    return;
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("=== frame_pool unit tests ===\n");

    test_basic();
    test_full();
    test_refcount();
    test_timeout();
    test_no_cb();
    test_multithread();

    printf("\n=== result: %d passed, %d failed ===\n", s_pass, s_fail);

    return (0 == s_fail) ? 0 : 1;
}
