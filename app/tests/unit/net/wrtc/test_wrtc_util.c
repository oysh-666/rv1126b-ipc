/**
 * @file    test_wrtc_util.c
 * @brief   wrtc_util 单元测试（★ 宿主机可跑）
 * @author  oysh
 * @date    2026-11-01
 *
 * 运行：
 *   sh tools/run_unit_tests.sh wrtc_util
 *
 * ★ 本套件的核心价值：**证明超时真的按毫秒生效**。
 *
 *   拆分时发现原 `wait_finish()` 有个灾难性 bug：
 *   它把「开机以来的毫秒数」当成「相对时长」加到当前墙钟上，
 *   于是 3 秒超时在开机 2 小时的板子上变成「等 2 小时」。
 *
 *   ⇒ 用例 [②] 用一个 **100ms** 的超时 + 断言「实际耗时在 50~2000ms 之间」。
 *      若超时机制坏掉（变成等很久），`elapsed` 会远超 2000ms，断言立刻红。
 *
 *   ⚠️ 断言上界取 2000ms 而不是 150ms 是为了容忍 CI/宿主机调度抖动；
 *      但下界 50ms 是硬的 —— 低于它说明"根本没等"（说明提前返回了）。
 */

#include "lib/net/wrtc/wrtc_util.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* ================================================================
 * 测试框架
 * ================================================================ */

static int32_t g_total_checks  = 0;
static int32_t g_failed_checks = 0;

#define CHECK(condition, message)                                           \
    do                                                                      \
    {                                                                       \
        g_total_checks++;                                                   \
        if (!(condition))                                                   \
        {                                                                   \
            g_failed_checks++;                                              \
            printf("  \033[31mFAIL\033[0m line %d: %s\n", __LINE__,         \
                   (message));                                              \
        }                                                                   \
        else                                                                \
        {                                                                   \
            printf("  \033[32mok\033[0m   %s\n", (message));                \
        }                                                                   \
    } while (0)

/* ================================================================
 * ① 单调时钟
 * ================================================================ */

static void test_clock(void)
{
    uint64_t u64_a;
    uint64_t u64_b;
    uint64_t u64_us_a;
    uint64_t u64_us_b;

    (void)printf("\n[①] 单调时钟\n");

    u64_a = wrtc_now_ms();
    CHECK(u64_a > 0u, "now_ms() > 0");

    /* 睡 50ms，确认单调递增且步长合理 */
    (void)usleep(50000u);

    u64_b = wrtc_now_ms();
    CHECK(u64_b > u64_a, "★ 单调递增");
    CHECK((u64_b - u64_a) >= 40u && (u64_b - u64_a) <= 500u,
          "★ 睡 50ms 后增量在 40~500ms 之间（时钟单位正确）");

    u64_us_a = wrtc_now_us();
    (void)usleep(20000u);
    u64_us_b = wrtc_now_us();
    CHECK(u64_us_b > u64_us_a, "now_us() 单调递增");
    CHECK((u64_us_b - u64_us_a) >= 15000u,
          "★ 睡 20ms 后微秒增量 >= 15000（微秒单位正确，不是毫秒）");

    /* 两个时钟应该一致（同一基准）*/
    CHECK((wrtc_now_us() / 1000u) >= (wrtc_now_ms() - 5u),
          "★ now_us 与 now_ms 同一基准（相差不超过 5ms）");
}

/* ================================================================
 * ② ★★★ 超时真的按毫秒生效
 * ================================================================ */

static void test_timeout(void)
{
    wrtc_wait_t st_wait;
    uint64_t    u64_t0;
    uint64_t    u64_elapsed;
    int32_t     s32_ret;

    (void)printf("\n[②] ★★★ 超时按毫秒生效（原实现会等「开机时长+超时」）\n");

    wrtc_wait_init(&st_wait);

    u64_t0 = wrtc_now_ms();
    s32_ret = wrtc_wait_finish(&st_wait, 100);      /* 100ms 超时，没人 signal */
    u64_elapsed = wrtc_now_ms() - u64_t0;

    (void)printf("        elapsed = %llu ms（期望 ~100ms）\n",
                 (unsigned long long)u64_elapsed);

    CHECK(-1 == s32_ret, "无人 signal -> 返回 -1（超时）");
    CHECK(u64_elapsed >= 50u,
          "★★ 至少等了 50ms（没提前返回）");
    CHECK(u64_elapsed <= 2000u,
          "★★★ 不超过 2000ms —— 若这里红了，说明超时机制坏了"
          "（原 bug 会等「开机时长 + 超时」）");

    wrtc_wait_deinit(&st_wait);
}

/* ================================================================
 * ③ 正常 signal 路径
 * ================================================================ */

static void *signal_after_50ms(void *p_arg)
{
    (void)usleep(50000u);
    wrtc_wait_signal((wrtc_wait_t *)p_arg);

    return NULL;
}

static void test_signal(void)
{
    wrtc_wait_t st_wait;
    pthread_t   st_thr;
    uint64_t    u64_t0;
    uint64_t    u64_elapsed;
    int32_t     s32_ret;

    (void)printf("\n[③] 正常 signal 路径\n");

    wrtc_wait_init(&st_wait);

    CHECK(0 == pthread_create(&st_thr, NULL, signal_after_50ms, &st_wait),
          "起线程（50ms 后 signal）");

    u64_t0 = wrtc_now_ms();
    s32_ret = wrtc_wait_finish(&st_wait, 3000);     /* 3 秒超时，50ms 时会 signal */
    u64_elapsed = wrtc_now_ms() - u64_t0;

    (void)printf("        elapsed = %llu ms（期望 ~50ms）\n",
                 (unsigned long long)u64_elapsed);

    CHECK(0 == s32_ret, "★ 收到 signal -> 返回 0");
    CHECK(u64_elapsed < 2000u, "★ 远早于 3 秒超时（signal 生效，不是等满）");

    (void)pthread_join(st_thr, NULL);
    wrtc_wait_deinit(&st_wait);
}

/* ================================================================
 * ④ 已经 signal 过了再 wait —— 必须立刻返回
 * ================================================================ */

static void test_already_signaled(void)
{
    wrtc_wait_t st_wait;
    uint64_t    u64_t0;
    int32_t     s32_ret;

    (void)printf("\n[④] 已 signal 过再 wait 立刻返回\n");

    wrtc_wait_init(&st_wait);
    wrtc_wait_signal(&st_wait);         /* 先 signal */

    u64_t0 = wrtc_now_ms();
    s32_ret = wrtc_wait_finish(&st_wait, 3000);

    CHECK(0 == s32_ret, "★ 返回 0（不是超时）");
    CHECK((wrtc_now_ms() - u64_t0) < 100u,
          "★ 立刻返回（while 循环条件首次即为假）");

    wrtc_wait_deinit(&st_wait);
}

/* ================================================================
 * ⑤ 边界与参数防御
 * ================================================================ */

static void test_edge(void)
{
    wrtc_wait_t st_wait;
    uint64_t    u64_t0;

    (void)printf("\n[⑤] 边界与参数防御\n");

    /* timeout <= 0 必须立刻超时，而不是"永久等待" */
    wrtc_wait_init(&st_wait);

    u64_t0 = wrtc_now_ms();
    CHECK(-1 == wrtc_wait_finish(&st_wait, 0), "timeout=0 -> -1");
    CHECK((wrtc_now_ms() - u64_t0) < 100u,
          "★★ timeout=0 立刻返回（绝不能变成无限等待）");

    u64_t0 = wrtc_now_ms();
    CHECK(-1 == wrtc_wait_finish(&st_wait, -5), "timeout=-5 -> -1");
    CHECK((wrtc_now_ms() - u64_t0) < 100u,
          "★★ 负超时也立刻返回");

    wrtc_wait_deinit(&st_wait);

    /* NULL 防御 */
    CHECK(-1 == wrtc_wait_finish(NULL, 100), "wait=NULL -> -1");
    wrtc_wait_signal(NULL);
    wrtc_wait_init(NULL);
    wrtc_wait_deinit(NULL);
    CHECK(1, "★ NULL 不崩（init/deinit/signal 都判空）");
}

/* ================================================================
 * ⑥ 多次 signal（幂等）
 * ================================================================ */

static void test_repeat_signal(void)
{
    wrtc_wait_t st_wait;

    (void)printf("\n[⑥] 多次 signal 幂等\n");

    wrtc_wait_init(&st_wait);
    wrtc_wait_signal(&st_wait);
    wrtc_wait_signal(&st_wait);
    wrtc_wait_signal(&st_wait);

    CHECK(0 == wrtc_wait_finish(&st_wait, 1000), "多次 signal 后 wait 返回 0");
    wrtc_wait_deinit(&st_wait);
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    (void)printf("================================================\n");
    (void)printf("  wrtc_util 单元测试\n");
    (void)printf("================================================\n");

    test_clock();
    test_timeout();
    test_signal();
    test_already_signaled();
    test_edge();
    test_repeat_signal();

    (void)printf("\n------------------------------------------------\n");
    if (0 == g_failed_checks)
    {
        (void)printf("  \033[32m全部通过：%d 项检查\033[0m\n",
                     (int)g_total_checks);
    }
    else
    {
        (void)printf("  \033[31m%d/%d 项失败\033[0m\n",
                     (int)g_failed_checks, (int)g_total_checks);
    }
    (void)printf("------------------------------------------------\n");

    return (0 == g_failed_checks) ? 0 : 1;
}
