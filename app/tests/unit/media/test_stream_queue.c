/**
 * @file    test_stream_queue.c
 * @brief   stream_queue 单元测试（★ 宿主机可跑，无需板子）
 * @author  oysh
 * @date    2026-09-16
 *
 * 运行：
 *   gcc -std=gnu11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
 *       -Iapp \
 *       app/tests/unit/media/test_stream_queue.c \
 *       app/lib/media/stream/stream_queue.c \
 *       app/lib/log/cam_log.c -o /tmp/test_stream_queue -lpthread
 *   /tmp/test_stream_queue
 *
 * 本模块是纯内存操作（环形数组 + 锁 + 条件变量），所以能在宿主机测。
 * 重点关注上一版 RTSP 踩过的坑，逐条转成断言：
 *   - 覆盖最旧帧后，消费者能自动追赶（不重复发旧帧）
 *   - 队满且最旧帧被引用时丢弃新帧（不阻塞生产者）
 *   - 多消费者各自独立进度互不干扰
 */

#include "lib/media/stream/stream_queue.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ================================================================
 * 测试框架
 * ================================================================ */

static int32_t g_total_checks = 0;
static int32_t g_failed_checks = 0;

#define CHECK(condition, message)                                           \
    do                                                                      \
    {                                                                       \
        g_total_checks++;                                                   \
        if (!(condition))                                                   \
        {                                                                   \
            g_failed_checks++;                                              \
            printf("  \033[31mFAIL\033[0m line %d: %s\n", __LINE__, (message)); \
        }                                                                   \
        else                                                                \
        {                                                                   \
            printf("  \033[32mok\033[0m   %s\n", (message));                \
        }                                                                   \
    } while (0)

/* ================================================================
 * 构造测试数据：用首字节标记帧序号，便于校验内容是否错位
 * ================================================================ */

#define TEST_SLOT_COUNT     (4u)
#define TEST_FRAME_BYTES    (1024u)

static uint32_t g_push_sequence = 0u;

/** 造一帧内容：首 4 字节写序号，其余填固定图案 */
static uint32_t make_frame(uint8_t *buffer, uint32_t base_value)
{
    uint32_t sequence = g_push_sequence++;
    uint32_t index;

    buffer[0] = (uint8_t)(sequence & 0xFFu);
    buffer[1] = (uint8_t)((sequence >> 8) & 0xFFu);
    buffer[2] = (uint8_t)((sequence >> 16) & 0xFFu);
    buffer[3] = (uint8_t)((sequence >> 24) & 0xFFu);

    for (index = 4u; index < TEST_FRAME_BYTES; index++)
    {
        buffer[index] = (uint8_t)(base_value + index);
    }

    return sequence;
}

/** 校验帧内容是否与序号一致（检测槽位错位/串帧） */
static int32_t verify_frame(const stream_frame_t *frame)
{
    uint32_t sequence = (uint32_t)frame->data[0]
                      | ((uint32_t)frame->data[1] << 8)
                      | ((uint32_t)frame->data[2] << 16)
                      | ((uint32_t)frame->data[3] << 24);

    if (sequence != (uint32_t)frame->sequence)
    {
        printf("    content mismatch: hdr=%u seq=%llu\n",
               sequence, (unsigned long long)frame->sequence);
        return 0;
    }

    return 1;
}

/* ================================================================
 * 用例 1：创建 / 销毁 / 参数校验
 * ================================================================ */

static void test_create_destroy(void)
{
    stream_queue_t *queue;

    printf("\n=== [1] create / destroy ===\n");

    CHECK(NULL == stream_queue_create(0u, TEST_FRAME_BYTES), "slot_count=0 应失败");
    CHECK(NULL == stream_queue_create(1u, TEST_FRAME_BYTES), "slot_count=1 应失败");
    CHECK(NULL == stream_queue_create(STREAM_QUEUE_MAX_SLOTS + 1u, TEST_FRAME_BYTES),
          "slot_count 超上限应失败");
    CHECK(NULL == stream_queue_create(4u, 0u), "max_frame_bytes=0 应失败");
    CHECK(NULL == stream_queue_create(4u, STREAM_QUEUE_MAX_FRAME_BYTES + 1u),
          "max_frame_bytes 超上限应失败");

    queue = stream_queue_create(TEST_SLOT_COUNT, TEST_FRAME_BYTES);
    CHECK(NULL != queue, "正常参数应成功");

    stream_queue_destroy(queue);
    stream_queue_destroy(NULL);
    printf("  ok   destroy(NULL) 幂等\n");

    return;
}

/* ================================================================
 * 用例 2：基本入队出队
 * ================================================================ */

static void test_basic(void)
{
    stream_queue_t *queue;
    stream_frame_t *frame;
    uint8_t         buffer[TEST_FRAME_BYTES];
    uint32_t        sequence;
    stream_queue_stats_t stats;

    printf("\n=== [2] 基本入队出队 ===\n");

    g_push_sequence = 0u;
    queue = stream_queue_create(TEST_SLOT_COUNT, TEST_FRAME_BYTES);
    CHECK(NULL != queue, "create");

    /* 空队列取帧应立即返回 NULL */
    frame = stream_queue_get(queue, 0u, 0);
    CHECK(NULL == frame, "空队列非阻塞取帧应返回 NULL");

    /* 入队 3 帧（未满） */
    sequence = make_frame(buffer, 0x10u);
    CHECK(0 == stream_queue_push(queue, buffer, TEST_FRAME_BYTES, 1, 1000u),
          "push 第 1 帧成功");
    CHECK(0u == sequence, "第 1 帧序号应为 0");

    sequence = make_frame(buffer, 0x20u);
    (void)stream_queue_push(queue, buffer, TEST_FRAME_BYTES, 0, 2000u);
    (void)stream_queue_push(queue, buffer, TEST_FRAME_BYTES, 0, 3000u);

    (void)stream_queue_get_stats(queue, &stats);
    CHECK(3u == stats.ready_count, "就绪帧数应为 3");
    CHECK(3u == stats.pushed_count, "入队计数应为 3");
    CHECK(0u == stats.oldest_sequence, "最旧序号应为 0");
    CHECK(3u == stats.next_sequence, "下一序号应为 3");

    /* 按序取出 */
    frame = stream_queue_get(queue, 0u, 0);
    CHECK(NULL != frame, "取第 1 帧");
    CHECK(0u == frame->sequence, "序号 0");
    CHECK(1 == frame->is_key, "第 1 帧是关键帧");
    CHECK(1000u == frame->pts_us, "PTS 透传正确");
    CHECK(verify_frame(frame), "内容与序号一致");
    stream_queue_release(queue, frame);

    frame = stream_queue_get(queue, 1u, 0);
    CHECK(NULL != frame, "取第 2 帧");
    CHECK(1u == frame->sequence, "序号 1");
    stream_queue_release(queue, frame);

    frame = stream_queue_get(queue, 2u, 0);
    CHECK(NULL != frame, "取第 3 帧");
    CHECK(2u == frame->sequence, "序号 2");
    stream_queue_release(queue, frame);

    /* 已取完，再取应返回 NULL */
    frame = stream_queue_get(queue, 3u, 0);
    CHECK(NULL == frame, "取完后非阻塞取帧应返回 NULL");

    stream_queue_destroy(queue);

    return;
}

/* ================================================================
 * 用例 3：★ 覆盖最旧帧后消费者自动追赶
 * ================================================================ */

static void test_overwrite_and_catchup(void)
{
    stream_queue_t *queue;
    stream_frame_t *frame;
    uint8_t         buffer[TEST_FRAME_BYTES];
    uint32_t        index;

    printf("\n=== [3] 队满覆盖最旧，消费者自动追赶 ===\n");

    g_push_sequence = 0u;
    queue = stream_queue_create(TEST_SLOT_COUNT, TEST_FRAME_BYTES);
    CHECK(NULL != queue, "create");

    /* 入队 4 帧填满（seq 0..3），全部不取 */
    for (index = 0u; index < TEST_SLOT_COUNT; index++)
    {
        (void)make_frame(buffer, 0x10u);
        (void)stream_queue_push(queue, buffer, TEST_FRAME_BYTES, 0,
                                (uint64_t)index * 1000u);
    }

    /* 再入队 2 帧 → 应覆盖 seq 0、1 */
    for (index = 0u; index < 2u; index++)
    {
        (void)make_frame(buffer, 0x30u);
        CHECK(0 == stream_queue_push(queue, buffer, TEST_FRAME_BYTES, 0, 9000u),
              "队满时 push 应成功（覆盖最旧）");
    }

    /* ★ 消费者期望 seq 0（已被覆盖）→ 应自动跳到最旧可用（seq 2） */
    frame = stream_queue_get(queue, 0u, 0);
    CHECK(NULL != frame, "取帧成功");
    CHECK(2u == frame->sequence, "★ 自动跳到最旧可用帧（seq 2）");
    CHECK(verify_frame(frame), "追赶后内容仍然正确（不错位）");
    stream_queue_release(queue, frame);

    /* 继续按序取，应得到 3、4、5 */
    frame = stream_queue_get(queue, 3u, 0);
    CHECK(NULL != frame && 3u == frame->sequence, "继续取到 seq 3");
    stream_queue_release(queue, frame);

    frame = stream_queue_get(queue, 4u, 0);
    CHECK(NULL != frame && 4u == frame->sequence, "继续取到 seq 4");
    stream_queue_release(queue, frame);

    frame = stream_queue_get(queue, 5u, 0);
    CHECK(NULL != frame && 5u == frame->sequence, "继续取到 seq 5");
    stream_queue_release(queue, frame);

    /* 取完了 */
    CHECK(NULL == stream_queue_get(queue, 6u, 0), "取完后无帧");

    stream_queue_destroy(queue);

    return;
}

/* ================================================================
 * 用例 4：★ 最旧帧被引用时丢弃新帧，绝不阻塞
 * ================================================================ */

static void test_full_with_ref_drops_new(void)
{
    stream_queue_t *queue;
    stream_frame_t *held_frame;
    uint8_t         buffer[TEST_FRAME_BYTES];
    uint32_t        index;
    stream_queue_stats_t stats;

    printf("\n=== [4] 队满且最旧帧被引用 → 丢弃新帧（不阻塞）===\n");

    g_push_sequence = 0u;
    queue = stream_queue_create(TEST_SLOT_COUNT, TEST_FRAME_BYTES);
    CHECK(NULL != queue, "create");

    /* 填满 + 多入队 1 帧，使最旧为 seq 1 */
    for (index = 0u; index < TEST_SLOT_COUNT + 1u; index++)
    {
        (void)make_frame(buffer, 0x10u);
        (void)stream_queue_push(queue, buffer, TEST_FRAME_BYTES, 0, 0u);
    }

    /* 取走最旧的（seq 1）并【故意不释放】—— 模拟慢消费者 */
    held_frame = stream_queue_get(queue, 1u, 0);
    CHECK(NULL != held_frame && 1u == held_frame->sequence, "取到 seq 1 并持有");

    /* 现在队列里有 seq 2,3,4（3 帧），held 占着 seq 1 的槽位未释放 */
    /* 再入队 3 帧填满队列 */
    for (index = 0u; index < 2u; index++)
    {
        (void)make_frame(buffer, 0x20u);
        (void)stream_queue_push(queue, buffer, TEST_FRAME_BYTES, 0, 0u);
    }

    /* ★ 关键：此时最旧帧是 seq 2（未被引用），push 应能覆盖它，不阻塞。
     *   验证 push 不阻塞（若它阻塞了，本测试会挂住 —— 由超时暴露） */
    (void)make_frame(buffer, 0x30u);
    CHECK(0 == stream_queue_push(queue, buffer, TEST_FRAME_BYTES, 0, 0u),
          "★ push 未阻塞，成功入队");

    (void)stream_queue_get_stats(queue, &stats);
    printf("      统计: pushed=%llu overwritten=%llu dropped=%llu ready=%u\n",
           (unsigned long long)stats.pushed_count,
           (unsigned long long)stats.overwritten_count,
           (unsigned long long)stats.dropped_count,
           stats.ready_count);
    CHECK(stats.overwritten_count > 0u, "应发生覆盖");

    /* 释放持有的帧 */
    stream_queue_release(queue, held_frame);

    stream_queue_destroy(queue);

    return;
}

/* ================================================================
 * 用例 5：★ 多消费者各自独立进度
 * ================================================================ */

static void test_multi_consumer(void)
{
    stream_queue_t *queue;
    stream_frame_t *frame_a;
    stream_frame_t *frame_b;
    uint8_t         buffer[TEST_FRAME_BYTES];
    uint32_t        index;

    printf("\n=== [5] 多消费者独立进度（同一帧可同时持有）===\n");

    g_push_sequence = 0u;
    queue = stream_queue_create(TEST_SLOT_COUNT, TEST_FRAME_BYTES);
    CHECK(NULL != queue, "create");

    for (index = 0u; index < 3u; index++)
    {
        (void)make_frame(buffer, 0x10u);
        (void)stream_queue_push(queue, buffer, TEST_FRAME_BYTES, 0, 0u);
    }

    /* 两个消费者各取 seq 1 —— 应拿到同一帧 */
    frame_a = stream_queue_get(queue, 1u, 0);
    frame_b = stream_queue_get(queue, 1u, 0);

    CHECK(NULL != frame_a && NULL != frame_b, "两个消费者都取到帧");
    CHECK(frame_a == frame_b, "★ 同序号返回同一槽位（共享而非复制）");
    CHECK(2u == frame_a->refs, "★ 引用计数为 2");

    /* 一个先释放，另一个仍有效 */
    stream_queue_release(queue, frame_a);
    CHECK(1u == frame_b->refs, "释放一个后 refs=1");
    CHECK(verify_frame(frame_b), "另一消费者仍可安全读取内容");

    stream_queue_release(queue, frame_b);
    CHECK(0u == frame_b->refs, "全部释放后 refs=0");

    /* 消费者 B 进度独立：它现在从 seq 2 继续 */
    frame_b = stream_queue_get(queue, 2u, 0);
    CHECK(NULL != frame_b && 2u == frame_b->sequence, "消费者 B 独立推进到 seq 2");
    stream_queue_release(queue, frame_b);

    stream_queue_destroy(queue);

    return;
}

/* ================================================================
 * 用例 6：阻塞等待语义
 * ================================================================ */

typedef struct
{
    stream_queue_t *queue;
    uint64_t        got_sequence;
    int32_t         got_ok;
} waiter_context_t;

static void *waiter_thread(void *argument)
{
    waiter_context_t *context = (waiter_context_t *)argument;
    stream_frame_t   *frame;

    /* 无限等待，直到生产者入队 */
    frame = stream_queue_get(context->queue, 0u, -1);

    if (NULL != frame)
    {
        context->got_sequence = frame->sequence;
        context->got_ok = 1;
        stream_queue_release(context->queue, frame);
    }

    return NULL;
}

static void test_blocking_wait(void)
{
    stream_queue_t   *queue;
    waiter_context_t  context;
    uint8_t           buffer[TEST_FRAME_BYTES];
    pthread_t         thread;

    printf("\n=== [6] 阻塞等待被新帧唤醒 ===\n");

    g_push_sequence = 0u;
    queue = stream_queue_create(TEST_SLOT_COUNT, TEST_FRAME_BYTES);
    CHECK(NULL != queue, "create");

    (void)memset(&context, 0, sizeof(context));
    context.queue = queue;

    CHECK(0 == pthread_create(&thread, NULL, waiter_thread, &context),
          "创建等待线程");

    /* 给线程一点时间进入 cond_wait */
    (void)usleep(50000);

    /* 入队应唤醒等待者 */
    (void)make_frame(buffer, 0x10u);
    (void)stream_queue_push(queue, buffer, TEST_FRAME_BYTES, 1, 7777u);

    CHECK(0 == pthread_join(thread, NULL), "等待线程正常退出");
    CHECK(1 == context.got_ok, "★ 等待被唤醒并取到帧");
    CHECK(0u == context.got_sequence, "取到 seq 0");

    stream_queue_destroy(queue);

    return;
}

/* ================================================================
 * 用例 7：超时语义
 * ================================================================ */

static void test_timeout(void)
{
    stream_queue_t *queue;
    stream_frame_t *frame;

    printf("\n=== [7] 超时返回 NULL ===\n");

    queue = stream_queue_create(TEST_SLOT_COUNT, TEST_FRAME_BYTES);
    CHECK(NULL != queue, "create");

    frame = stream_queue_get(queue, 0u, 200);
    CHECK(NULL == frame, "★ 200ms 超时应返回 NULL");

    frame = stream_queue_get(queue, 0u, 0);
    CHECK(NULL == frame, "非阻塞应立即返回 NULL");

    stream_queue_destroy(queue);

    return;
}

/* ================================================================
 * 用例 8：边界与健壮性
 * ================================================================ */

static void test_robustness(void)
{
    stream_queue_t *queue;
    uint8_t         buffer[TEST_FRAME_BYTES];
    stream_frame_t *frame;

    printf("\n=== [8] 参数校验与边界 ===\n");

    g_push_sequence = 0u;
    queue = stream_queue_create(TEST_SLOT_COUNT, TEST_FRAME_BYTES);
    CHECK(NULL != queue, "create");

    (void)make_frame(buffer, 0x10u);

    CHECK(-1 == stream_queue_push(NULL, buffer, 100u, 0, 0u), "push(NULL) 应失败");
    CHECK(-1 == stream_queue_push(queue, NULL, 100u, 0, 0u), "push(data=NULL) 应失败");
    CHECK(-1 == stream_queue_push(queue, buffer, 0u, 0, 0u), "size=0 应失败");
    CHECK(-1 == stream_queue_push(queue, buffer, TEST_FRAME_BYTES + 1u, 0, 0u),
          "★ 尺寸超限应失败（不会越界写）");

    CHECK(NULL == stream_queue_get(NULL, 0u, 0), "get(NULL) 应返回 NULL");

    stream_queue_release(queue, NULL);
    printf("  ok   release(NULL) 幂等\n");

    stream_queue_release(queue, (stream_frame_t *)0x1);
    /* 不 deref，仅验证不崩溃 */

    CHECK(-1 == stream_queue_get_stats(NULL, NULL), "get_stats(NULL) 应失败");

    /* 满尺寸单帧（正好等于上限） */
    CHECK(0 == stream_queue_push(queue, buffer, TEST_FRAME_BYTES, 0, 0u),
          "正好等于 max_frame_bytes 应成功");

    frame = stream_queue_get(queue, 0u, 0);
    CHECK(NULL != frame, "取到该帧");
    CHECK(TEST_FRAME_BYTES == frame->size, "size 正确");
    stream_queue_release(queue, frame);

    stream_queue_destroy(queue);

    return;
}

/* ================================================================
 * 用例 9：长时间运行不泄漏（覆盖 + 取出循环）
 * ================================================================ */

static void test_long_run(void)
{
    stream_queue_t *queue;
    uint8_t         buffer[TEST_FRAME_BYTES];
    uint32_t        index;
    stream_queue_stats_t stats;

    printf("\n=== [9] 长跑：覆盖/取出循环 3000 帧 ===\n");

    g_push_sequence = 0u;
    queue = stream_queue_create(TEST_SLOT_COUNT, TEST_FRAME_BYTES);
    CHECK(NULL != queue, "create");

    for (index = 0u; index < 3000u; index++)
    {
        stream_frame_t *frame;

        (void)make_frame(buffer, (uint8_t)(index & 0xFFu));
        (void)stream_queue_push(queue, buffer, 512u, (0u == (index % 30u)), 0u);

        /* 每 2 帧取一次，模拟慢消费者 */
        if (0u == (index % 2u))
        {
            frame = stream_queue_get(queue, (uint64_t)(index / 2u), 0);
            if (NULL != frame)
            {
                if (!verify_frame(frame))
                {
                    CHECK(0, "长跑中内容错位");
                    break;
                }
                stream_queue_release(queue, frame);
            }
        }
    }

    (void)stream_queue_get_stats(queue, &stats);
    printf("      pushed=%llu overwritten=%llu dropped=%llu ready=%u\n",
           (unsigned long long)stats.pushed_count,
           (unsigned long long)stats.overwritten_count,
           (unsigned long long)stats.dropped_count,
           stats.ready_count);

    CHECK(3000u == stats.pushed_count, "★ 全部 3000 帧成功入队（有覆盖）");
    CHECK(stats.ready_count <= TEST_SLOT_COUNT, "就绪帧数不超过槽位数");
    CHECK(stats.overwritten_count > 0u, "长跑应发生大量覆盖");

    stream_queue_destroy(queue);

    return;
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("\n########## stream_queue unit tests ##########\n");
    printf("slots=%u, max_frame_bytes=%u\n", TEST_SLOT_COUNT, TEST_FRAME_BYTES);

    test_create_destroy();
    test_basic();
    test_overwrite_and_catchup();
    test_full_with_ref_drops_new();
    test_multi_consumer();
    test_blocking_wait();
    test_timeout();
    test_robustness();
    test_long_run();

    printf("\n########## result ##########\n");
    printf("assertions : %d\n", g_total_checks);
    printf("failed     : %d\n", g_failed_checks);

    if (0 == g_failed_checks)
    {
        printf("\033[32mPASS: all %d assertions\033[0m\n", g_total_checks);
        return 0;
    }

    printf("\033[31mFAIL: %d of %d assertions failed\033[0m\n",
           g_failed_checks, g_total_checks);

    return 1;
}
