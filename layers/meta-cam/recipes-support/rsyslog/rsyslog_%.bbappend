# ==================================================================
# rsyslog: 摄像头项目日志系统定制
# ==================================================================
#
# 目标：
#   · 各进程通过 syslog(LOG_LOCAL0, ident=进程名) 上报日志
#   · rsyslogd 按 %programname% 分流：
#       /userdata/log/<进程名>.log  （每个进程自己的文件）
#       /userdata/log/debug.log     （汇总）
#   · 轮转使用 rsyslog 内置的 omfile rotation.sizeLimit + 自定义脚本，
#     不依赖 cron / logrotate
#   · /userdata/log 不可写时 init 脚本切换 /tmp/log 兜底配置
#
# 配置与启动脚本的详细说明见共享文档：
#   日志系统rsyslog重构方案.md
#
# ★ 启动顺序：
#     S09 userdata  ->  S11 syslog  ->  S92 cam_app
#   应用依赖 /dev/log 存在，否则 syslog() 会静默丢弃。
#
# ★ 停止顺序（K 编号升序执行）：
#     K08 cam_app  ->  K10 syslog  ->  K60 userdata
#   先停应用，再停 rsyslog，最后卸载 /userdata。

FILESEXTRAPATHS:prepend := "${THISDIR}/files:"

SRC_URI:append = " \
    file://rsyslog-cam.conf \
    file://rsyslog-cam-fallback.conf \
    file://syslog.init \
    file://cam-logrotate.sh \
"

# 精简功能（减小 rootfs 体积）：
#   保留 rsyslogd/rsyslogrt（核心）、regexp（规则匹配，体积小）；
#   去掉网络/加密/数据库/HTTP/imfile 等本项目不用的模块。
PACKAGECONFIG:remove = " \
    fmhttp \
    imdiag \
    openssl \
    libgcrypt \
    uuid \
    libcap-ng \
    imfile \
    inet \
    klog \
"

# 我们使用 rsyslog 内置轮转（rotation.sizeLimit），不需要 logrotate 工具。
RDEPENDS:${PN}:remove = "logrotate"

# 启动/停止顺序（见文件头注释）
INITSCRIPT_PARAMS = "start 11 S . stop 10 0 1 6 ."

do_install:append() {
    install -d ${D}${sysconfdir}
    install -m 0644 ${WORKDIR}/rsyslog-cam.conf \
        ${D}${sysconfdir}/rsyslog-cam.conf
    install -m 0644 ${WORKDIR}/rsyslog-cam-fallback.conf \
        ${D}${sysconfdir}/rsyslog-cam-fallback.conf

    # 覆盖 poky 配方安装的 /etc/init.d/syslog
    install -d ${D}${sysconfdir}/init.d
    install -m 0755 ${WORKDIR}/syslog.init ${D}${sysconfdir}/init.d/syslog

    install -d ${D}/usr/share/cam
    install -m 0755 ${WORKDIR}/cam-logrotate.sh \
        ${D}/usr/share/cam/cam-logrotate.sh
}

FILES:${PN} += "${sysconfdir}/rsyslog-cam.conf \
                ${sysconfdir}/rsyslog-cam-fallback.conf \
                /usr/share/cam/cam-logrotate.sh"
