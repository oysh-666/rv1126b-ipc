# ==================================================================
# 串口免登录（RV1126B）
# ==================================================================
#
# 为什么不用 poky 自带的 serial-autologin-root：
#   rootfs-postcommands.bbclass:294-306 的 serial_autologin_root() 给
#   start_getty 加 `--autologin root`，注释明说是 "util-linux getty only"。
#   而本镜像 /sbin/getty -> /bin/busybox.nosuid，busybox getty 不支持该参数。
#
# SDK buildroot 的做法（rootfs_analyze/etc/inittab）：
#   ::respawn:-/bin/sh
#   前面那个 '-' 靠 busybox init 的 FEATURE_INIT_SCTTY 拿到控制终端
#   （init 见 '-' 就 ioctl(STDIN_FILENO, TIOCSCTTY, 0)）。
#   但本镜像的 init 是 sysvinit，不支持该写法 ——
#   sysvinit 的 respawn 分支只 setsid()、不设控制终端。
#
# 保留 ttyrun 这一层：它负责"tty 设备不存在时不要反复 respawn"。
# 它只打开 tty 并 exec，不碰会话/控制终端，与本方案不冲突。
#
# 把 ttylogin.c 纳入源码树，好在 do_compile 里编译它。
#
# ★ 必须先把本 bbappend 所在目录的 files/ 加进 FILESPATH：
#   bitbake【不会】自动搜索 bbappend 自己的目录，只会按原 recipe 的
#   FILESPATH（指向 poky 那边）去找 —— 缺这行会报
#   "Unable to get checksum for ... SRC_URI entry ttylogin.c: file could not be found"。
FILESEXTRAPATHS:prepend := "${THISDIR}/files:"

SRC_URI += "file://ttylogin.c"
#
# ==================================================================
# 历史踩坑（都验证过，勿重复）
# ==================================================================
#
# ① 只 exec /bin/sh -l ——【能登录，但没有控制终端】
#    实测 shell 的 tty_nr=0、tpgid=-1。
#    内核产生 SIGINT 的路径是「tty 收到 0x03 → 查该 tty 的前台进程组
#    → 向该组发信号」，tpgid=-1 则【信号根本不产生】，
#    故 Ctrl+C / Ctrl+Z / Ctrl+\ 全部失效。
#    注：这不是 isig 的问题 —— termios 里 isig/intr/susp 一直是对的。
#    另：sysvinit 的 respawn 分支只做 setsid()、不做 TIOCSCTTY
#    （只有 runlevel 属于 "*#sS" 的 wait 分支才 force 控制终端），
#    所以指望 init 代劳是行不通的。
#
# ② exec setsid -c ... ——【灾难，导致 respawn 死循环】
#    busybox setsid.c 在 setsid() 失败（自己是进程组组长）时会 fork，
#    且【父进程立即 return】；而 inittab 的动作是 respawn，
#    init 每看到一次退出就重新拉起 → 每轮留下一个无控制终端的孤儿
#    shell，多个孤儿同时抢读串口，表现为满屏重复 prompt、
#    输入被拆成单字符（ls 变成 "l: command not found"）。
#    ⛔ 本方案【绝不可】使用 busybox 的 setsid。
#
# ③ busybox getty —— 逻辑正确但在此平台失败
#    getty.c 里确实做了 setsid + TIOCSCTTY(force=1) + tcsetpgrp（写法可参考），
#    但实测在 ttyFIQ0（fiq_debugger 驱动）上 exit=1 且无输出，
#    疑与其 alarm(5)+tcdrain() 以及 modem 相关 ioctl 有关，未深究。
#
# ==================================================================
# 本方案：ttylogin（自写小程序）
# ==================================================================
# files/ttylogin.c 做四件事，然后 exec 成 login shell：
#     1. setsid()                    建新会话
#     2. open(tty) + dup2 到 0/1/2   stdio 接到串口
#     3. ioctl(TIOCSCTTY, 1)         ★ 设为控制终端（force/steal）
#     4. tcsetpgrp(0, getpid())      ★ 设为该 tty 的前台进程组
#
# 为什么必须是独立程序：shell 脚本调不了 ioctl/tcsetpgrp；
#   而借外部命令（setsid/getty）代劳就会踩上面 ②③ 两个坑。
#
# 为什么不能 fork（程序内注释亦已说明）：
#   inittab 是 respawn，进程一退出 init 就重启它。
#   本程序全程不 fork、最后 exec 掉自己，进程数与 inittab 期望一一对应。
#
# 实测验证（adb 侧模拟 inittab 调用）：
#     [ttylogin] setsid()=0 ok
#     [ttylogin] TIOCSCTTY(force=1)=0 ok
#     [ttylogin] tcsetpgrp(1832)=0 ok
#     [ttylogin] tty_nr=64768 tpgid=1832 pgrp=1832 sid=1832  ← 控制终端已建立
#   对照：
#     仅 exec /bin/sh -l            -> tty_nr=0     tpgid=-1
#     setsid+重定向（无 TIOCSCTTY） -> tty_nr=0     tpgid=-1
#     ttylogin                    -> tty_nr=64768 tpgid=自身  ✓

# ★ 原 recipe 带 INHIBIT_DEFAULT_DEPS = "1"（它本来只装脚本，不需编译器）。
#   这里要编译 ttylogin.c，必须显式引入工具链依赖：
#     - gcc / libc          提供编译器与头文件
#     - libgcc             链接期需要（缺它会报 "cannot find -lgcc_s"）
#   否则 do_compile 报 "aarch64-poky-linux-gcc: not found"（exit 127）。
DEPENDS += "virtual/${TARGET_PREFIX}gcc virtual/libc libgcc"

# ★ 原 recipe 的 FILES 只列了 inittab 与 start_getty，
#   不加这一行的话 /sbin/ttylogin 会触发 QA 错误：
#   "installed and not shipped files. [installed-vs-shipped]"
FILES:${PN} += "${base_sbindir}/ttylogin"

do_compile() {
    ${CC} ${CFLAGS} ${LDFLAGS} -o ${WORKDIR}/ttylogin ${WORKDIR}/ttylogin.c
}

do_install:append() {
    # ① 安装 ttylogin
    install -d ${D}${base_sbindir}
    install -m 0755 ${WORKDIR}/ttylogin ${D}${base_sbindir}/ttylogin

    # ② start_getty 改为调用 ttylogin
    #    参数顺序与 inittab 一致：$1=速度 $2=设备 $3=TERM
    #    速度/TERM 此处不用：termios 由 shell 与上层应用按需设置。
    cat > ${D}${base_bindir}/start_getty <<'SHEOF'
#!/bin/sh
# RV1126B 串口免登录 —— 交给 ttylogin 建立控制终端后 exec login shell
#
# ⚠️ 不要在此脚本里调用 busybox 的 setsid：它在 setsid() 失败时会 fork
#    且父进程立即退出，而 inittab 是 respawn，会无限重启并留下孤儿 shell。
#    详见 recipes-core/sysvinit/sysvinit-inittab_%.bbappend 顶部说明。
SPEED=$1
DEVICE=$2
TERM=$3

exec /sbin/ttylogin "/dev/${DEVICE}" /bin/sh
SHEOF
    chmod 0755 ${D}${base_bindir}/start_getty
}
