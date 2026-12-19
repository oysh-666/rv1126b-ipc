/**
 * @file    cam_log.c
 * @brief   摄像头项目统一日志库实现（syslog → rsyslogd 后端）
 * @author  oysh
 * @date    2026-09-13
 *
 * @par 架构（2026-12 重构）
 *
 *   cam_log 只负责格式化消息，不再自己写文件：
 *
 *     CAM_LOG(...) -> 组装 "[时间] [进程/线程] [文件:行号] 消息"
 *                  -> syslog(LOG_LOCAL0, "%s", line)
 *                  -> /dev/log
 *                  -> rsyslogd 按 %programname% 分流：
 *                       /userdata/log/<进程名>.log
 *                       /userdata/log/debug.log
 *
 *   轮转（1MB x 5 份）由 rsyslog omfile rotation.sizeLimit 完成。
 *   这样所有进程输出格式统一、每个进程一个文件，且轮转逻辑集中在一处。
 *
 * @par 性能
 *   单条日志: vsnprintf + syslog（sendmsg 到 /dev/log）。
 *   无用户态文件缓冲；syslog 在 /dev/log 不存在时快速失败不阻塞。
 *   时间戳仍按秒缓存；线程名/TID 仍 TLS 缓存。
 *
 * @par 线程安全
 *   格式化与时间戳缓存由一把互斥锁保护；syslog(3) 本身线程安全。
 *   stderr 捕获线程复用同一把锁。
 *
 * @par fork 安全
 *   注册了 pthread_atfork：子进程重新初始化互斥锁，并重置时间戳缓存。
 */

#include "lib/log/cam_log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <stdint.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/syscall.h>    /* syscall(SYS_gettid)：取线程 TID */

/*==================================================================
 * 内部常量
 *==================================================================*/

/** 时间戳缓冲："2026-09-13 14:30:00.123" 共 23 字符 */
#define LOG_TS_LEN          (23)

/** 进程名最长（/proc/self/comm 上限 16，留点余量）*/
#define LOG_APP_LEN         (32)

/** 线程名最长。内核 comm 上限 16 字节（含 '\0'），故取 16。*/
#define LOG_THREAD_LEN      (16)

/*==================================================================
 * 内部状态
 *==================================================================*/

/** 保护以下所有状态 */
static pthread_mutex_t g_log_mutex = PTHREAD_MUTEX_INITIALIZER;

/** 全局总开关：0 关闭后 CAM_LOG 立即返回 */
static int             g_log_enabled = 1;

/** 控制台同步输出：-1=自动(按 isatty)，0=强制关，1=强制开 */
static int             g_log_console_mode = -1;
static int             g_log_console_on = 0;

/** 进程名（init 时缓存，避免每条日志读 /proc）*/
static char            g_log_app[LOG_APP_LEN] = {0};

/** 时间戳按秒缓存 */
static time_t          g_log_last_sec = 0;
static char            g_log_ts[LOG_TS_LEN + 1] = {0};

/** 一次性初始化标志 */
static int             g_log_inited = 0;

/** 是否已 capture stderr */
static int             g_log_stdio_captured = 0;

/** 测试注入的输出回调（生产为 NULL → 走 syslog）*/
static cam_log_sink_t  g_log_sink = NULL;

/*==================================================================
 * 内部函数
 *==================================================================*/

/* fork 处理器（定义在文件末尾，这里先声明，供 cam_log_init 注册）*/
static void log_atfork_prepare(void);
static void log_atfork_parent(void);
static void log_atfork_child(void);

/**
 * @brief   取进程名（截断，去掉尾部换行）
 * @param   str_out  输出缓冲，长度不小于 LOG_APP_LEN
 */
static void log_read_app_name(char *str_out)
{
    FILE *pf = NULL;
    size_t u_len = 0;

    str_out[0] = '\0';

    /* comm 里是线程组名，通常就是可执行文件名 */
    pf = fopen("/proc/self/comm", "r");
    if (NULL == pf)
    {
        return;
    }

    if (NULL != fgets(str_out, LOG_APP_LEN, pf))
    {
        u_len = strlen(str_out);
        while ((u_len > 0) && (('\n' == str_out[u_len - 1]) || ('\r' == str_out[u_len - 1])))
        {
            str_out[--u_len] = '\0';
        }
    }

    (void)fclose(pf);
}

/*------------------------------------------------------------------
 * 线程标识
 *----------------------------------------------------------------*/

/**
 * @brief   取当前线程的 TID（TLS 缓存）
 * @return  TID（恒为正数）
 *
 * 为什么用 TLS 缓存：
 *   线程的 TID 在生命周期内不变，而 syscall(SYS_gettid) 是真正的系统调用，
 *   实测约 70ns；缓存后只需读一次 TLS 变量，约 0.2ns（快 300 倍）。
 *   线程退出时 TLS 随栈一起销毁，不会跨线程串味。
 *
 * 为什么不用 pthread_self()：
 *   它返回的是 pthread_t（可能是指针或结构体），
 *   无法直接对应 /proc/self/task/<tid>/ 与 gdb / top -H 的显示值。
 */
static int32_t log_get_tid(void)
{
    static __thread int32_t s_s32_tid = 0;

    if (0 == s_s32_tid)
    {
        s_s32_tid = (int32_t)syscall(SYS_gettid);
        if (s_s32_tid <= 0)
        {
            /* 理论上不会失败；兜底成 1，避免每次调用都重试 syscall */
            s_s32_tid = 1;
        }
    }

    return s_s32_tid;
}

/**
 * @brief   取当前线程名（TLS 缓存，每线程只读一次 /proc）
 * @return  线程名；未设置过则返回 "main"
 *
 * 读的是 /proc/self/task/<tid>/comm，该值是 pthread_setname_np() 设置的结果。
 *
 * ★ 线程名需由线程自己设置：
 *     pthread_setname_np(pthread_self(), "enc");
 *   pthread_create 出来的线程默认【继承进程名】，内核不会自动区分，
 *   因此不设的话本函数对所有线程都返回进程名，而非 "main"。
 *   （实测：3 个子线程的 comm 全都是进程名。）
 *
 * 缓存理由同 log_get_tid()：读 /proc 需 open+read+close，约 5~10us，
 * 比一次日志写入还贵；而线程名设置后不再变化。
 */
static const char *log_thread_name(void)
{
    static __thread char s_str_name[LOG_THREAD_LEN] = {0};

    char  str_path[64];
    FILE *pf = NULL;
    int   s32_n;

    if ('\0' != s_str_name[0])
    {
        return s_str_name;
    }

    s32_n = snprintf(str_path, sizeof(str_path), "/proc/self/task/%ld/comm",
                     (long)log_get_tid());
    if ((s32_n <= 0) || (s32_n >= (int)sizeof(str_path)))
    {
        (void)snprintf(s_str_name, sizeof(s_str_name), "%s", "main");
        return s_str_name;
    }

    pf = fopen(str_path, "r");
    if (NULL != pf)
    {
        if (NULL != fgets(s_str_name, (int)sizeof(s_str_name), pf))
        {
            size_t u_len = strlen(s_str_name);
            while ((u_len > 0) &&
                   (('\n' == s_str_name[u_len - 1]) || ('\r' == s_str_name[u_len - 1])))
            {
                s_str_name[--u_len] = '\0';
            }
        }
        (void)fclose(pf);
    }

    if ('\0' == s_str_name[0])
    {
        (void)snprintf(s_str_name, sizeof(s_str_name), "%s", "main");
    }

    return s_str_name;
}

/**
 * @brief   一次性初始化（进程名、控制台策略、atfork 注册）
 * @note    调用前必须持有 g_log_mutex
 */
static void log_ensure_inited(void)
{
    if (0 != g_log_inited)
    {
        return;
    }
    g_log_inited = 1;

    if ('\0' == g_log_app[0])
    {
        log_read_app_name(g_log_app);
        if ('\0' == g_log_app[0])
        {
            (void)snprintf(g_log_app, sizeof(g_log_app), "%s", "app");
        }
    }

    /* 控制台：未显式设置时按 stdout 是否接终端自动判断。
     * 被 init/监控进程拉起时 stdout 不是 tty -> 不写控制台，
     * 避免同一份日志在终端重复输出；rsyslog 已负责落盘。*/
    if (g_log_console_mode < 0)
    {
        g_log_console_on = isatty(STDOUT_FILENO) ? 1 : 0;
    }
    else
    {
        g_log_console_on = g_log_console_mode;
    }

    /* 确保退出时关闭 syslog 连接 */
    (void)atexit(cam_log_close);
}

/**
 * @brief   确保 openlog 已调用（closelog 后需重新打开）
 * @note    调用前必须持有 g_log_mutex
 */
static int g_log_opened = 0;

static void log_ensure_opened(void)
{
    if (0 == g_log_opened)
    {
        openlog(g_log_app, LOG_PID | LOG_NDELAY, LOG_LOCAL0);
        g_log_opened = 1;
    }
}

/**
 * @brief   把时间戳写入 g_log_ts（含毫秒），同一秒内复用
 * @param   s64_sec  秒
 * @param   s32_ms   毫秒（0~999）
 * @note    调用前必须持有 g_log_mutex
 *
 * 用 strftime 而非 snprintf 生成日期部分：
 *   1) 不解析格式串，更快；
 *   2) 目标缓冲足够大，不会触发 -Wformat-truncation。
 * 毫秒部分直接按位填字符，避免 snprintf("%03d") 的截断告警。
 */
static void log_format_ts(time_t s64_sec, int s32_ms)
{
    struct tm st_tm;

    if (s64_sec != g_log_last_sec)
    {
        (void)localtime_r(&s64_sec, &st_tm);
        (void)strftime(g_log_ts, LOG_TS_LEN + 1, "%Y-%m-%d %H:%M:%S", &st_tm);
        g_log_last_sec = s64_sec;
    }

    if (s32_ms < 0)
    {
        s32_ms = 0;
    }
    else if (s32_ms > 999)
    {
        s32_ms = 999;
    }

    /* ".mmm" 覆盖在第 19~22 字节，第 23 字节收尾 */
    g_log_ts[19] = '.';
    g_log_ts[20] = (char)('0' + ((s32_ms / 100) % 10));
    g_log_ts[21] = (char)('0' + ((s32_ms / 10) % 10));
    g_log_ts[22] = (char)('0' + (s32_ms % 10));
    g_log_ts[23] = '\0';
}

/*==================================================================
 * 公开接口
 *==================================================================*/

void cam_log_init(const char *str_app)
{
    (void)pthread_mutex_lock(&g_log_mutex);

    if ((NULL != str_app) && ('\0' != str_app[0]))
    {
        (void)snprintf(g_log_app, sizeof(g_log_app), "%s", str_app);
    }

    log_ensure_inited();
    log_ensure_opened();

    /* fork 处理：子进程重置互斥锁与时间戳缓存 */
    (void)pthread_atfork(log_atfork_prepare, log_atfork_parent, log_atfork_child);

    (void)pthread_mutex_unlock(&g_log_mutex);
}

void cam_log_set_enabled(int b_enable)
{
    g_log_enabled = (0 != b_enable) ? 1 : 0;
}

void cam_log_set_console(int b_enable)
{
    (void)pthread_mutex_lock(&g_log_mutex);
    g_log_console_mode = (0 != b_enable) ? 1 : 0;
    g_log_console_on = g_log_console_mode;
    (void)pthread_mutex_unlock(&g_log_mutex);
}

void cam_log_flush(void)
{
    /* syslog 后端无用户态文件缓冲；每条消息已交给 /dev/log */
}

void cam_log_close(void)
{
    (void)pthread_mutex_lock(&g_log_mutex);
    if (0 != g_log_opened)
    {
        closelog();
        g_log_opened = 0;
    }
    (void)pthread_mutex_unlock(&g_log_mutex);
}

void cam_log_set_sink(cam_log_sink_t fn_sink)
{
    (void)pthread_mutex_lock(&g_log_mutex);
    g_log_sink = fn_sink;
    (void)pthread_mutex_unlock(&g_log_mutex);
}

/**
 * @brief   组装并输出一条日志（核心实现）
 * @note    g_log_mutex 在内部获取；调用方不要持锁
 */
static void log_vwrite(int s32_prio, const char *str_file, int s32_line,
                       const char *str_fmt, va_list st_ap)
{
    struct timespec st_ts;
    char            str_line[CAM_LOG_LINE_MAX];
    char            str_msg[CAM_LOG_MSG_MAX];
    const char     *str_base = str_file;
    const char     *str_slash = NULL;
    int              s32_len;
    int              s32_ms;

    /* 快速路径：关闭状态零开销返回 */
    if (0 == g_log_enabled)
    {
        return;
    }

    if ((NULL == str_fmt) || ('\0' == str_fmt[0]))
    {
        return;
    }

    if (NULL == str_base)
    {
        str_base = "?";
    }

    /* 1) 格式化用户消息（栈上，无分配）*/
    (void)vsnprintf(str_msg, sizeof(str_msg), str_fmt, st_ap);

    /* 1.1) 剥掉末尾换行/回车 —— 落盘时按行，控制台会补 '\n' */
    {
        size_t u_len = strlen(str_msg);
        while ((u_len > 0) &&
               (('\n' == str_msg[u_len - 1]) || ('\r' == str_msg[u_len - 1])))
        {
            str_msg[--u_len] = '\0';
        }
    }

    /* 2) __FILE__ 去目录，只保留文件名 */
    str_slash = strrchr(str_base, '/');
    if (NULL != str_slash)
    {
        str_base = str_slash + 1;
    }

    /* 3) 取时间（CLOCK_REALTIME 走 vDSO，约 20ns）*/
    (void)clock_gettime(CLOCK_REALTIME, &st_ts);
    s32_ms = (int)(st_ts.tv_nsec / 1000000L);

    (void)pthread_mutex_lock(&g_log_mutex);

    log_ensure_inited();
    log_ensure_opened();
    log_format_ts(st_ts.tv_sec, s32_ms);

    /* 4) 组装整行：时间 进程/线程 文件:行号 消息 */
    {
        const char *str_thread = "main";
        char        str_src[LOG_APP_LEN + LOG_THREAD_LEN + 16];

#if CAM_LOG_SHOW_THREAD
        str_thread = log_thread_name();
#endif

#if CAM_LOG_SHOW_TID
        (void)snprintf(str_src, sizeof(str_src), "%s/%s.%ld",
                       g_log_app, str_thread, (long)log_get_tid());
#elif CAM_LOG_SHOW_THREAD
        (void)snprintf(str_src, sizeof(str_src), "%s/%s", g_log_app, str_thread);
#else
        (void)snprintf(str_src, sizeof(str_src), "%s", g_log_app);
#endif

        if (s32_line > 0)
        {
            s32_len = snprintf(str_line, sizeof(str_line),
                               "[%s] [%s] [%s:%d] %s",
                               g_log_ts, str_src, str_base, s32_line, str_msg);
        }
        else
        {
            s32_len = snprintf(str_line, sizeof(str_line),
                               "[%s] [%s] [%s] %s",
                               g_log_ts, str_src, str_base, str_msg);
        }
    }
    if (s32_len < 0)
    {
        (void)pthread_mutex_unlock(&g_log_mutex);
        return;
    }
    if (s32_len >= (int)sizeof(str_line))
    {
        s32_len = (int)sizeof(str_line) - 1;
    }

    /* 5) 输出 */
    if (NULL != g_log_sink)
    {
        /* 测试注入：不写 syslog（开发机可能没有 /dev/log）*/
        cam_log_sink_t fn = g_log_sink;
        (void)pthread_mutex_unlock(&g_log_mutex);
        fn(s32_prio, str_line);
        return;
    }

    syslog(s32_prio, "%s", str_line);

    /* 6) 控制台（默认仅在 stdout 是终端时输出）*/
    if (0 != g_log_console_on)
    {
        (void)fwrite(str_line, 1, (size_t)s32_len, stdout);
        (void)fputc('\n', stdout);
        (void)fflush(stdout);
    }

    (void)pthread_mutex_unlock(&g_log_mutex);
}

void cam_log_write_prio(int s32_prio, const char *str_file, int s32_line,
                        const char *str_fmt, ...)
{
    va_list st_ap;

    va_start(st_ap, str_fmt);
    log_vwrite(s32_prio, str_file, s32_line, str_fmt, st_ap);
    va_end(st_ap);
}

void cam_log_write(const char *str_file, int s32_line,
                   const char *str_fmt, ...)
{
    va_list st_ap;

    va_start(st_ap, str_fmt);
    log_vwrite(LOG_INFO, str_file, s32_line, str_fmt, st_ap);
    va_end(st_ap);
}

/*==================================================================
 * stderr 捕获
 *==================================================================*/

static void *log_stdio_thread(void *arg)
{
    int    s32_fd = (int)(intptr_t)arg;
    char   ac_buf[512];
    char   ac_line[CAM_LOG_MSG_MAX];
    size_t u_used = 0;
    ssize_t s64_n;
    ssize_t s64_i;

    for (;;)
    {
        s64_n = read(s32_fd, ac_buf, sizeof(ac_buf));
        if (s64_n <= 0)
        {
            break;
        }

        for (s64_i = 0; s64_i < s64_n; s64_i++)
        {
            char ch = ac_buf[s64_i];

            if (('\n' == ch) || ('\r' == ch))
            {
                if (u_used > 0)
                {
                    ac_line[u_used] = '\0';
                    cam_log_write_prio(LOG_INFO, "stderr", 0, "%s", ac_line);
                    u_used = 0;
                }
            }
            else if (u_used < (sizeof(ac_line) - 1))
            {
                ac_line[u_used++] = ch;
            }
            else
            {
                ac_line[u_used] = '\0';
                cam_log_write_prio(LOG_INFO, "stderr", 0, "%s", ac_line);
                u_used = 0;
            }
        }
    }

    (void)close(s32_fd);
    return NULL;
}

void cam_log_capture_stdio(void)
{
    int       s32_fd[2];
    pthread_t st_th;

    if (0 != g_log_stdio_captured)
    {
        return;
    }

    if (0 != pipe(s32_fd))
    {
        return;
    }

    /* 如果 stderr 原本是关闭的，pipe() 可能直接返回 fd=2，
     * 必须先把占用 fd 2 的那一端挪走，否则下面的 dup2 会把读端冲掉。*/
    if (STDERR_FILENO == s32_fd[0])
    {
        int s32_nfd = fcntl(s32_fd[0], F_DUPFD, STDERR_FILENO + 1);
        if (s32_nfd < 0)
        {
            (void)close(s32_fd[0]);
            (void)close(s32_fd[1]);
            return;
        }
        (void)close(s32_fd[0]);
        s32_fd[0] = s32_nfd;
    }
    if (STDERR_FILENO == s32_fd[1])
    {
        int s32_nfd = fcntl(s32_fd[1], F_DUPFD, STDERR_FILENO + 1);
        if (s32_nfd < 0)
        {
            (void)close(s32_fd[0]);
            (void)close(s32_fd[1]);
            return;
        }
        (void)close(s32_fd[1]);
        s32_fd[1] = s32_nfd;
    }

    /* 注意：dup2 成功时返回新的 fd（即 STDERR_FILENO），失败才返回 -1 */
    if (STDERR_FILENO != dup2(s32_fd[1], STDERR_FILENO))
    {
        (void)close(s32_fd[0]);
        (void)close(s32_fd[1]);
        return;
    }
    (void)close(s32_fd[1]);

    g_log_stdio_captured = 1;

    if (0 != pthread_create(&st_th, NULL, log_stdio_thread,
                            (void *)(intptr_t)s32_fd[0]))
    {
        /* 线程创建失败：不能让写 stderr 阻塞在无读者的管道上，
         * 把 stderr 改回 /dev/null 并关闭读端。*/
        int s32_devnull = open("/dev/null", O_WRONLY);
        if (s32_devnull >= 0)
        {
            (void)dup2(s32_devnull, STDERR_FILENO);
            (void)close(s32_devnull);
        }
        (void)close(s32_fd[0]);
        g_log_stdio_captured = 0;
        return;
    }

    (void)pthread_detach(st_th);
}

/*==================================================================
 * fork 支持
 *==================================================================*/

static void log_atfork_prepare(void)
{
    (void)pthread_mutex_lock(&g_log_mutex);
}

static void log_atfork_parent(void)
{
    (void)pthread_mutex_unlock(&g_log_mutex);
}

static void log_atfork_child(void)
{
    /* 子进程里锁可能停在"被其他线程持有"的中间态，必须重新初始化 */
    (void)pthread_mutex_init(&g_log_mutex, NULL);

    /* 时间戳缓存也重置，避免子进程复用父进程的秒缓存 */
    g_log_last_sec = 0;
}
