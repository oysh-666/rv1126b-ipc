/**
 * @file    cam_log.h
 * @brief   摄像头项目统一日志接口 —— 自动附带 时间/进程名/文件名/行号
 * @author  oysh
 * @date    2026-09-13
 *
 * @par 输出格式
 * @code
 * [2026-09-13 14:30:00.123] [cam_app/main] [main.c:88] 系统启动完成
 * [2026-09-13 14:30:01.500] [cam_app/enc]  [encoder.c:88] 编码器启动
 *  ^-- 时间(ms)             ^-- 进程/线程  ^-- 文件:行号   ^-- 用户消息
 * @endcode
 *
 * 前三项（时间/进程名/文件名:行号）由宏在编译期注入或库内部填充，
 * 调用方【不需要】手写 __FILE__ / __LINE__ / 时间。
 *
 * 用【进程名】而非模块 tag 做区分：本项目进程数少（规划最多 4 个），
 * 一条日志里出现进程名即可定位来源，不必再维护一套模块枚举。
 * 进程内多线程用【线程名】区分，见 CAM_LOG_SHOW_THREAD。
 *
 * 消息末尾的 '\n' 会自动补上，调用方无需（也不要）自己写。
 *
 * @par 用法
 * @code
 *   #include "lib/log/cam_log.h"
 *
 *   // ★ 建议每个进程在 main() 开头调一次，显式指定自己的名字
 *   cam_log_init("cam_app");
 *
 *   CAM_LOG("sensor %dx%d 打开成功", w, h);          // -> [cam_app/main]
 *
 *   // 子线程入口处设一次线程名，之后该线程的日志都会带上它
 *   static void *encoder_thread(void *arg)
 *   {
 *       (void)pthread_setname_np(pthread_self(), "enc");
 *       CAM_LOG("编码器启动");                        // -> [cam_app/enc]
 *       ...
 *   }
 *
 *   // 程序退出前（可选；已注册 atexit，正常退出会自动调用）
 *   cam_log_close();
 * @endcode
 *
 * @par 进程名建议（全项目 4 个进程）
 *   cam_app    主应用（采集/编码/推流）
 *   media_main  媒体服务（如单独拆分时）
 *   cam_net    网络服务（如 RTSP/ONVIF 单独拆分时）
 *   cam_rec    录像服务（如单独拆分时）
 *
 *   若未调用 cam_log_init()，进程名自动取自 /proc/self/comm，
 *   即二进制的文件名，通常也是正确的。
 *
 * @par 底层：syslog → rsyslogd
 *   本库不再直接写文件，而是通过 syslog(3)（facility LOG_LOCAL0，
 *   ident = 进程名）发送到 /dev/log，由 rsyslogd 统一落盘与轮转：
 *
 *     /userdata/log/<进程名>.log   每个进程自己的文件（按 %programname% 分流）
 *     /userdata/log/debug.log      汇总所有进程
 *
 *   轮转（1MB x 5 份）由 rsyslog omfile 的 rotation.sizeLimit 完成，
 *   不在应用侧实现。
 *
 *   ⚠️ /dev/log 不存在时 syslog() 会静默丢弃消息（不阻塞）。
 *      init 顺序保证 syslog(S11) 先于 cam_app(S92) 启动。
 *
 *   ⚠️ 消息格式保持旧样式：`[时间] [进程/线程] [文件:行号] 消息`，
 *      作为 syslog %msg%；rsyslog 模板只输出 %msg%，兼容旧 grep 习惯。
 */

#ifndef CAM_LOG_H_
#define CAM_LOG_H_

#include <syslog.h>     /* 日志级别常量（LOG_LOCAL0 / LOG_ERR / ...） */

#ifdef __cplusplus
extern "C" {
#endif

/*==================================================================
 * 编译期配置（可用 -D 覆盖）
 *==================================================================*/

/** 日志目录、文件名、轮转参数由 rsyslog 配置管理：
 *    /etc/rsyslog-cam.conf
 *    /etc/rsyslog-cam-fallback.conf
 *    /usr/share/cam/cam-logrotate.sh
 *  应用侧不再感知具体路径与轮转。
 */

/**
 * 单条日志的用户消息上限（超出部分被截断）
 * 防的是"误用 %s 打印超长字符串"导致单条日志撑爆缓冲区。
 */
#ifndef CAM_LOG_MSG_MAX
#define CAM_LOG_MSG_MAX         (512)
#endif

/** 单条日志整行上限（时间+进程名+文件:行号+消息）*/
#ifndef CAM_LOG_LINE_MAX
#define CAM_LOG_LINE_MAX        (768)
#endif

/**
 * 是否在进程名后附上线程名（默认开启）
 *
 * 置 1 时输出形如：
 *     [2026-09-13 15:39:17.443] [cam_app/enc] [encoder.c:88] 编码器启动
 *
 * ★ 线程名必须由线程自己设置，否则一律显示 "main"：
 *     pthread_setname_np(pthread_self(), "enc");
 *   pthread_create 出来的线程默认继承【进程名】，内核不会自动区分，
 *   所以不设的话同一进程内所有线程都显示成 main。
 *
 * 线程名长度上限 15 字符（内核 comm 限制），建议 ≤ 8，如 enc / rtsp / rec / cap。
 */
#ifndef CAM_LOG_SHOW_THREAD
#define CAM_LOG_SHOW_THREAD      (1)
#endif

/**
 * 是否在日志里附上 TID（默认关闭）
 * 置 1 后输出形如 [cam_app/enc.1518317]，用于配合 gdb / top -H 定位线程。
 * 开销可忽略：TID 经 TLS 缓存（实测 0.2ns，直调 syscall 约 70ns）。
 */
#ifndef CAM_LOG_SHOW_TID
#define CAM_LOG_SHOW_TID         (0)
#endif

/*==================================================================
 * 接口
 *==================================================================*/

/**
 * @brief   初始化日志库（可选）
 * @param   str_app  进程名；传 NULL 则自动取 /proc/self/comm
 * @note    不调用本函数也能用：首次 CAM_LOG 时自动完成初始化。
 *          只是进程名会退化成 /proc/self/comm 的值。
 *          多线程环境下建议在 main() 里显式调用一次。
 */
void cam_log_init(const char *str_app);

/**
 * @brief   全局开关（生产环境可一键关闭以消除全部开销）
 * @param   b_enable  0=关闭，非 0=开启；默认开启
 * @note    关闭时 CAM_LOG 首次判断即返回，不取时间、不加锁、不写日志。
 */
void cam_log_set_enabled(int b_enable);

/** @brief 是否开启控制台同步输出（默认按 stdout 是否接终端自动判断）*/
void cam_log_set_console(int b_enable);

/**
 * @brief   兼容接口：syslog 后端无用户态文件缓冲，本函数为空操作
 * @note    保留符号以兼容旧调用方。
 */
void cam_log_flush(void);

/**
 * @brief   关闭 syslog 连接（closelog）
 * @note    注册在 atexit 上，正常退出时自动调用；
 *          之后若仍有 CAM_LOG 调用，会重新 openlog。
 */
void cam_log_close(void);

/**
 * @brief   捕获进程的标准错误输出（stderr）并写入日志
 * @note    创建管道，dup2 到 STDERR_FILENO，后台线程逐行读取并通过
 *          syslog 上报（file 标记为 "stderr"）。
 *          用于承接 GStreamer / glibc 等第三方库的 stderr 输出。
 *          在 main() 里 cam_log_init() 之后调用一次即可；重复调用无副作用。
 *          ⚠️ 不捕获 stdout：ota_main status 等 CLI 输出必须保持可见。
 */
void cam_log_capture_stdio(void);

/**
 * @brief   日志写入底层接口（请使用 CAM_LOG 宏，不要直接调用）
 * @param   s32_prio    syslog 优先级（LOG_ERR / LOG_WARNING / LOG_INFO / ...）
 * @param   str_file    源文件名（由宏注入 __FILE__）
 * @param   s32_line    行号（由宏注入 __LINE__）
 * @param   str_fmt     printf 风格格式串
 */
void cam_log_write_prio(int s32_prio, const char *str_file, int s32_line,
                        const char *str_fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 4, 5)))
#endif
    ;

/**
 * @brief   兼容旧接口（等价于 cam_log_write_prio(LOG_INFO, ...)）
 */
void cam_log_write(const char *str_file, int s32_line,
                   const char *str_fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

/**
 * @brief   测试专用：拦截最终日志输出（传 NULL 恢复 syslog）
 * @param   fn_sink  回调；收到 (优先级, 已格式化整行)
 * @note    生产代码不要调用。单测用它验证格式化/并发/开关行为，
 *          避免依赖开发机上存在 /dev/log。
 */
typedef void (*cam_log_sink_t)(int s32_prio, const char *str_line);
void cam_log_set_sink(cam_log_sink_t fn_sink);

/*==================================================================
 * 对外宏
 *==================================================================*/

/**
 * 推荐用法：CAM_LOG(格式, ...)
 *
 * 自动附带 时间 / 进程名 / 文件名:行号；自动补末尾换行。
 * 进程名来自 cam_log_init() 或 /proc/self/comm，显示在行首第二个方括号内。
 *
 *     CAM_LOG("sensor %dx%d 打开成功", 1280, 720);
 *     -> [2026-09-13 14:30:00.123] [cam_app] [v4l2_device.c:44] sensor 1280x720 打开成功
 */
#define CAM_LOG(fmt, ...) \
    cam_log_write(__FILE__, __LINE__, (fmt), ##__VA_ARGS__)

/* 级别宏：映射到 syslog 优先级，rsyslog 侧可按级别过滤 */
#define CAM_LOG_ERR(fmt, ...) \
    cam_log_write_prio(LOG_ERR, __FILE__, __LINE__, (fmt), ##__VA_ARGS__)

#define CAM_LOG_WARN(fmt, ...) \
    cam_log_write_prio(LOG_WARNING, __FILE__, __LINE__, (fmt), ##__VA_ARGS__)

#define CAM_LOG_NOTICE(fmt, ...) \
    cam_log_write_prio(LOG_NOTICE, __FILE__, __LINE__, (fmt), ##__VA_ARGS__)

#define CAM_LOG_INFO(fmt, ...) \
    cam_log_write_prio(LOG_INFO, __FILE__, __LINE__, (fmt), ##__VA_ARGS__)

#define CAM_LOG_DEBUG(fmt, ...) \
    cam_log_write_prio(LOG_DEBUG, __FILE__, __LINE__, (fmt), ##__VA_ARGS__)

#ifdef __cplusplus
}
#endif

#endif /* CAM_LOG_H */
