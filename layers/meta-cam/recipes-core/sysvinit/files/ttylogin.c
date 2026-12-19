/*
 * ttylogin —— 串口免登录壳：建立控制终端后 exec root shell
 *
 * ==================================================================
 * 为什么需要它
 * ==================================================================
 * 本镜像的 init 是 sysvinit，其 respawn 动作只做 setsid()，不做
 * TIOCSCTTY（见 sysvinit 源码 init.c：只有 runlevel 属于 "*#sS"
 * 的 wait 分支才会「force the console to be its controlling tty」）。
 *
 * 后果：串口 shell 的 tty_nr=0、tpgid=-1 —— 没有控制终端。
 *   内核产生 SIGINT 的路径是：
 *       tty 收到 0x03 -> 查该 tty 的前台进程组 -> 向该组发信号
 *   tpgid=-1 表示没有前台进程组，于是【信号根本不会产生】，
 *   Ctrl+C / Ctrl+Z 全部失效。
 *
 * 对照 SDK 原固件：它用 busybox init，支持 inittab 里的前导 '-' 写法
 *   ::respawn:-/bin/sh
 *   busybox init 见到 '-' 就调 ioctl(STDIN_FILENO, TIOCSCTTY, 0)
 *   （见 busybox init/init.c 的 FEATURE_INIT_SCTTY）。所以那边能用。
 *
 * ==================================================================
 * 为什么不能用 busybox 的 setsid 来代替本程序
 * ==================================================================
 * busybox setsid.c 在 setsid() 失败（自己是进程组组长）时会 fork，
 * 且【父进程立即 return】，而 inittab 的动作是 respawn ——
 * init 每看到一次退出就重新拉起，于是每轮留下一个无控制终端的孤儿
 * shell，多个孤儿同时抢读串口，表现为满屏重复 prompt、输入被拆成
 * 单字符命令（如 ls 变成 "l: command not found"）。
 *
 * 本程序【不 fork】：直接就地建会话、设控制终端，然后 exec 掉自己。
 * 进程数与 inittab 期望的一一对应，respawn 语义保持正确。
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <termios.h>

/** 诊断信息输出文件（/userdata 可写；便于 adb 侧排查）*/
#define TTYLOGIN_DEBUG_PATH "/userdata/ttylogin.log"

static void ttylogin_debug(const char *pstr_message)
{
    FILE *pst_file = fopen(TTYLOGIN_DEBUG_PATH, "a");

    if (NULL == pst_file)
    {
        return;
    }

    (void)fprintf(pst_file, "[ttylogin] %s\n", pstr_message);
    (void)fclose(pst_file);

    return;
}

int main(int argc, char **argv)
{
    const char *str_tty = (argc > 1) ? argv[1] : "/dev/ttyFIQ0";
    const char *str_shell = (argc > 2) ? argv[2] : "/bin/sh";
    char        str_message[256];
    int32_t     s32_fd;
    pid_t       pid_self;
    int32_t     s32_rc;

    pid_self = getpid();

    (void)unlink(TTYLOGIN_DEBUG_PATH);

    /* ------------------------------------------------------------------
     * ① 新建会话，成为会话首进程
     *    - 成功：脱离原会话（若原会话有控制终端则同时丢弃）
     *    - 失败（EPERM，说明自己已是进程组组长）：说明已被 init
     *      放进独立进程组，直接继续即可，不影响后续 TIOCSCTTY。
     * ------------------------------------------------------------------ */
    errno = 0;
    s32_rc = setsid();
    (void)snprintf(str_message, sizeof(str_message),
                   "setsid()=%d errno=%d(%s)", s32_rc, errno, strerror(errno));
    ttylogin_debug(str_message);

    /* ------------------------------------------------------------------
     * ② 打开 tty 作为标准输入输出
     *    O_NOCTTY：此刻不要因为打开就自动认领控制终端 ——
     *    我们要用下面的 TIOCSCTTY 显式指定，顺序更可控。
     * ------------------------------------------------------------------ */
    s32_fd = open(str_tty, O_RDWR | O_NOCTTY);
    if (s32_fd < 0)
    {
        (void)snprintf(str_message, sizeof(str_message),
                       "open(%s) failed: errno=%d(%s)",
                       str_tty, errno, strerror(errno));
        ttylogin_debug(str_message);
        return 1;
    }

    /* ★ dup2 成功时返回的是【新的 fd 号】而非 0：
     *     dup2(src, STDOUT_FILENO) 成功返回 1。
     *   所以必须判 `< 0`，写成 `!= 0` 会把成功误判为失败。 */
    if ((dup2(s32_fd, STDIN_FILENO) < 0) ||
        (dup2(s32_fd, STDOUT_FILENO) < 0) ||
        (dup2(s32_fd, STDERR_FILENO) < 0))
    {
        (void)snprintf(str_message, sizeof(str_message),
                       "dup2 failed: errno=%d(%s)", errno, strerror(errno));
        ttylogin_debug(str_message);
        return 1;
    }

    if (s32_fd > STDERR_FILENO)
    {
        (void)close(s32_fd);
    }

    /* ------------------------------------------------------------------
     * ③ 设为控制终端 —— 这是本程序存在的理由
     *    参数 1 = force/steal：即使该 tty 已被别的会话占为控制终端
     *    也抢过来。参数 0 只在"尚无会话认领"时成功。
     *    （busybox getty 用的是 1；busybox init 的 SCTTY 用的是 0）
     * ------------------------------------------------------------------ */
    errno = 0;
    s32_rc = ioctl(STDIN_FILENO, TIOCSCTTY, 1);
    (void)snprintf(str_message, sizeof(str_message),
                   "TIOCSCTTY(force=1)=%d errno=%d(%s)",
                   s32_rc, errno, strerror(errno));
    ttylogin_debug(str_message);

    /* ------------------------------------------------------------------
     * ④ 把自己设为该 tty 的前台进程组
     *    控制终端有了还不够：内核发 SIGINT 是发给【前台进程组】的，
     *    这一步不做的话 tpgid 仍可能指向别处。
     * ------------------------------------------------------------------ */
    errno = 0;
    s32_rc = tcsetpgrp(STDIN_FILENO, pid_self);
    (void)snprintf(str_message, sizeof(str_message),
                   "tcsetpgrp(%d)=%d errno=%d(%s)",
                   (int32_t)pid_self, s32_rc, errno, strerror(errno));
    ttylogin_debug(str_message);

    /* 记录最终状态，便于 adb 侧核对（tty_nr 应为 64768，tpgid 应为自身） */
    {
        char  str_stdout[1024] = { 0 };
        FILE *pst_pipe = popen(
            "awk '{print \"tty_nr=\"$7\" tpgid=\"$8\" pgrp=\"$5\" sid=\"$6}' "
            "/proc/self/stat", "r");

        if (NULL != pst_pipe)
        {
            (void)fgets(str_stdout, sizeof(str_stdout), pst_pipe);
            (void)pclose(pst_pipe);
            ttylogin_debug(str_stdout);
        }
    }

    /* ------------------------------------------------------------------
     * ⑤ exec 成 shell（替换自己，不再多一个进程）
     *    argv[0] 以 '-' 开头 = login shell（会读 /etc/profile 等）
     * ------------------------------------------------------------------ */
    if (0 != setenv("HOME", "/home/root", 1) ||
        0 != setenv("USER", "root", 1) ||
        0 != setenv("LOGNAME", "root", 1) ||
        0 != setenv("SHELL", str_shell, 1))
    {
        ttylogin_debug("setenv failed (non-fatal)");
    }

    if (0 != chdir("/home/root"))
    {
        (void)chdir("/");
    }

    {
        char str_argv0[64];
        int32_t s32_len;

        s32_len = (int32_t)strlen(str_shell);
        if ((s32_len + 2) < (int32_t)sizeof(str_argv0))
        {
            str_argv0[0] = '-';
            (void)memcpy(&str_argv0[1], str_shell, (size_t)s32_len);
            str_argv0[s32_len + 1] = '\0';
        }
        else
        {
            (void)snprintf(str_argv0, sizeof(str_argv0), "%s", str_shell);
        }

        execl(str_shell, str_argv0, (char *)NULL);
    }

    (void)snprintf(str_message, sizeof(str_message),
                   "exec(%s) failed: errno=%d(%s)",
                   str_shell, errno, strerror(errno));
    ttylogin_debug(str_message);

    return 1;
}
