/**
 * @file    test_cam_log.c
 * @brief   cam_log 自测程序（开发机 x86 上跑，与板端共用同一份源码）
 *
 * @par 用法
 * @code
 *   gcc -Wall -Wextra -O2 -pthread -Iapp \
 *       app/lib/log/cam_log.c app/tests/unit/log/test_cam_log.c \
 *       -o /tmp/test_cam_log
 *   /tmp/test_cam_log
 * @endcode
 *
 * @par 设计
 *   2026-12 重构后 cam_log 通过 syslog() 发送，落盘由板端 rsyslogd 完成。
 *   开发机上不一定有 /dev/log，所以单测通过 cam_log_set_sink() 注入
 *   内存收集器，只验证应用侧职责：
 *     1. 基本格式（时间 / 进程:线程 / 文件:行号 / 消息）
 *     2. 级别映射（CAM_LOG_INFO/ERR/... → syslog 优先级）
 *     3. 多线程并发不丢不乱
 *     4. 线程名区分（pthread_setname_np 后各线程日志可分辨）
 *     5. 关闭开关后无输出
 *
 *   轮转由 rsyslog 的 rotation.sizeLimit 触发，属 shell 脚本逻辑，
 *   在 tools/run_unit_tests.sh 里单独用临时目录验证（不依赖 /dev/log）。
 */

/* pthread_setname_np 是 GNU 扩展，需在包含任何头文件前定义 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lib/log/cam_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>

static int g_fail = 0;

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            printf("  [FAIL] %s:%d  ", __func__, __LINE__);                 \
            printf(__VA_ARGS__);                                            \
            printf("\n");                                                   \
            g_fail++;                                                       \
        } else {                                                            \
            printf("  [ OK ] " __VA_ARGS__);                                \
            printf("\n");                                                   \
        }                                                                   \
    } while (0)

/*------------------------------------------------------------------
 * 内存 sink：收集所有日志行
 *----------------------------------------------------------------*/
#define SINK_MAX    (65536)

static pthread_mutex_t g_sink_mutex = PTHREAD_MUTEX_INITIALIZER;
static char           *g_sink_lines[SINK_MAX];
static int             g_sink_prios[SINK_MAX];
static int             g_sink_cnt = 0;

static void sink_reset(void)
{
    int i;

    (void)pthread_mutex_lock(&g_sink_mutex);
    for (i = 0; i < g_sink_cnt; i++)
    {
        free(g_sink_lines[i]);
        g_sink_lines[i] = NULL;
    }
    g_sink_cnt = 0;
    (void)pthread_mutex_unlock(&g_sink_mutex);
}

static void sink_fn(int s32_prio, const char *str_line)
{
    (void)pthread_mutex_lock(&g_sink_mutex);
    if (g_sink_cnt < SINK_MAX)
    {
        g_sink_lines[g_sink_cnt] = strdup(str_line);
        g_sink_prios[g_sink_cnt] = s32_prio;
        g_sink_cnt++;
    }
    (void)pthread_mutex_unlock(&g_sink_mutex);
}

static void reset_env(void)
{
    cam_log_set_sink(sink_fn);
    sink_reset();
}

/*------------------------------------------------------------------
 * 用例 1：基本格式
 *----------------------------------------------------------------*/
static void test_basic(void)
{
    int i;
    int hit = 0;
    const char *first = NULL;

    printf("\n=== 用例1: 基本格式 ===\n");
    reset_env();

    cam_log_init("test_log");
    CAM_LOG("sensor %dx%d 打开成功", 1280, 720);
    CAM_LOG("普通消息 value=%d", 42);

    CHECK(g_sink_cnt >= 2, "捕获到日志条数 %d >= 2", g_sink_cnt);
    if (g_sink_cnt < 2)
    {
        return;
    }

    first = g_sink_lines[0];
    printf("  | %s\n", first);

    for (i = 0; i < g_sink_cnt; i++)
    {
        if (strstr(g_sink_lines[i], "[test_log/") &&
            strstr(g_sink_lines[i], "[test_cam_log.c:") &&
            strstr(g_sink_lines[i], "sensor 1280x720 打开成功"))
        {
            hit = 1;
            CHECK(LOG_INFO == g_sink_prios[i],
                  "CAM_LOG 映射为 LOG_INFO（实际 %d）", g_sink_prios[i]);
        }
    }
    CHECK(1 == hit, "行内含 进程/线程名、文件:行号、消息");

    /* 开头必须是 [YYYY-MM-DD HH:MM:SS.mmm] */
    {
        int ok = (first[0] == '[') &&
                 (first[1] >= '0') && (first[1] <= '9') &&
                 (first[5] == '-') && (first[8] == '-') &&
                 (first[11] == ' ') && (first[14] == ':') &&
                 (first[17] == ':') && (first[20] == '.') &&
                 (first[24] == ']');
        CHECK(ok, "时间戳格式正确: %.28s", first + 1);
    }
}

/*------------------------------------------------------------------
 * 用例 2：级别映射
 *----------------------------------------------------------------*/
static void test_levels(void)
{
    printf("\n=== 用例2: 级别映射 ===\n");
    reset_env();
    cam_log_init("test_log");

    CAM_LOG_ERR("level err");
    CAM_LOG_WARN("level warn");
    CAM_LOG_NOTICE("level notice");
    CAM_LOG_INFO("level info");
    CAM_LOG_DEBUG("level debug");

    CHECK(g_sink_cnt >= 5, "捕获到 5 条级别日志（实际 %d）", g_sink_cnt);
    if (g_sink_cnt < 5)
    {
        return;
    }

    CHECK(LOG_ERR == g_sink_prios[0], "CAM_LOG_ERR -> LOG_ERR");
    CHECK(LOG_WARNING == g_sink_prios[1], "CAM_LOG_WARN -> LOG_WARNING");
    CHECK(LOG_NOTICE == g_sink_prios[2], "CAM_LOG_NOTICE -> LOG_NOTICE");
    CHECK(LOG_INFO == g_sink_prios[3], "CAM_LOG_INFO -> LOG_INFO");
    CHECK(LOG_DEBUG == g_sink_prios[4], "CAM_LOG_DEBUG -> LOG_DEBUG");
}

/*------------------------------------------------------------------
 * 用例 3：多线程并发
 *----------------------------------------------------------------*/
#define T_THREADS   (4)
#define T_PER_THREAD (2000)

static void *thread_worker(void *arg)
{
    int id = (int)(long)arg;
    int i;

    for (i = 0; i < T_PER_THREAD; i++)
    {
        CAM_LOG("thread=%d seq=%d", id, i);
    }
    return NULL;
}

static void test_multithread(void)
{
    pthread_t th[T_THREADS];
    int       i;

    printf("\n=== 用例3: 多线程并发 (%d 线程 x %d 条) ===\n",
           T_THREADS, T_PER_THREAD);
    reset_env();
    cam_log_init("test_log");

    for (i = 0; i < T_THREADS; i++)
    {
        (void)pthread_create(&th[i], NULL, thread_worker, (void *)(long)i);
    }
    for (i = 0; i < T_THREADS; i++)
    {
        (void)pthread_join(th[i], NULL);
    }

    CHECK((T_THREADS * T_PER_THREAD) == g_sink_cnt,
          "写入行数 = %d（期望 %d）", g_sink_cnt, T_THREADS * T_PER_THREAD);
}

/*------------------------------------------------------------------
 * 用例 4：线程名区分
 *----------------------------------------------------------------*/
#define T_NAME_THREADS  (3)

static const char *g_astr_thread_names[T_NAME_THREADS] = { "enc", "rtsp", "rec" };

static void *named_thread_worker(void *arg)
{
    const char *str_name = (const char *)arg;
    int i;

    /* ★ 线程名必须由线程自己设置，否则 comm 继承进程名 */
    (void)pthread_setname_np(pthread_self(), str_name);

    for (i = 0; i < 3; i++)
    {
        CAM_LOG("%s 第 %d 条", str_name, i);
        (void)usleep(1000);
    }
    return NULL;
}

static void test_thread_name(void)
{
    pthread_t th[T_NAME_THREADS];
    int       i;
    int       k;
    int       s32_hit[T_NAME_THREADS] = {0};

    printf("\n=== 用例4: 线程名区分（%d 个线程）===\n", T_NAME_THREADS);
    reset_env();
    cam_log_init("test_log");
    CAM_LOG("主线程消息");

    for (i = 0; i < T_NAME_THREADS; i++)
    {
        (void)pthread_create(&th[i], NULL, named_thread_worker,
                             (void *)g_astr_thread_names[i]);
    }
    for (i = 0; i < T_NAME_THREADS; i++)
    {
        (void)pthread_join(th[i], NULL);
    }

    for (k = 0; k < g_sink_cnt; k++)
    {
        for (i = 0; i < T_NAME_THREADS; i++)
        {
            if (strstr(g_sink_lines[k], g_astr_thread_names[i]) &&
                strstr(g_sink_lines[k], "第 "))
            {
                s32_hit[i]++;
            }
        }
    }

    for (i = 0; i < T_NAME_THREADS; i++)
    {
        CHECK(3 == s32_hit[i], "线程 %s 的 3 条日志都能被区分出来（实际 %d）",
              g_astr_thread_names[i], s32_hit[i]);
    }
}

/*------------------------------------------------------------------
 * 用例 5：开关
 *----------------------------------------------------------------*/
static void test_enable_switch(void)
{
    int cnt_before, cnt_after;

    printf("\n=== 用例5: 全局开关 ===\n");
    reset_env();
    cam_log_init("test_log");

    CAM_LOG("这条应该被写入");
    cnt_before = g_sink_cnt;

    cam_log_set_enabled(0);
    CAM_LOG("这条不应被写入");
    cnt_after = g_sink_cnt;

    CHECK(cnt_before == cnt_after,
          "关闭后无新增（%d -> %d）", cnt_before, cnt_after);

    cam_log_set_enabled(1);
    CAM_LOG("重新开启后的日志");
    CHECK(g_sink_cnt > cnt_after, "重新开启后恢复写入");
}

/*------------------------------------------------------------------
 * main
 *----------------------------------------------------------------*/
int main(void)
{
    printf("=== cam_log 自测 ===\n");

    test_basic();
    test_levels();
    test_multithread();
    test_thread_name();
    test_enable_switch();

    printf("\n=== 结果: %s ===\n", (0 == g_fail) ? "全部通过" : "有失败项");
    if (0 != g_fail)
    {
        printf("失败 %d 项\n", g_fail);
    }

    sink_reset();
    cam_log_set_sink(NULL);

    return (0 == g_fail) ? 0 : 1;
}
