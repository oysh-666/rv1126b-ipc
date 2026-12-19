SUMMARY = "Rockchip prebuilt adbd + usb-gadget (static, from ATK SDK overlay)"
DESCRIPTION = "USB ADB daemon for RV1126B. The adbd binary is statically \
linked, so it has no runtime library dependency."
LICENSE = "Apache-2.0"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/Apache-2.0;md5=89aea4e17d99a7cacdbeed46a0096b10"

FILESEXTRAPATHS:prepend := "${THISDIR}/files:"
SRC_URI = " \
    file://adbd \
    file://usb-gadget \
    file://usb-gadget.sh \
    file://adbd.sh \
    file://61-usb-gadget.rules \
"
S = "${WORKDIR}"

PACKAGE_ARCH = "${MACHINE_ARCH}"

inherit update-rc.d

# usb-gadget 脚本需要 bash(shopt/alias)，以及 ifup+interfaces
RDEPENDS:${PN} = "bash init-ifupdown"

INITSCRIPT_NAME = "usb-gadget.sh"
# 与 SDK 的 Default-Start: S 对齐，排在同为 S 阶段的
# sysfs.sh(02) / devpts.sh(06) / populate-volatile.sh(37) 之后
INITSCRIPT_PARAMS = "start 50 S . stop 20 0 1 6 ."

do_install() {
    install -d ${D}${bindir}
    install -d ${D}${sysconfdir}/init.d
    install -d ${D}${sysconfdir}/profile.d
    install -d ${D}${sysconfdir}/udev/rules.d

    install -m 0755 ${WORKDIR}/adbd           ${D}${bindir}/adbd
    install -m 0755 ${WORKDIR}/usb-gadget     ${D}${bindir}/usb-gadget
    install -m 0755 ${WORKDIR}/usb-gadget.sh  ${D}${sysconfdir}/init.d/usb-gadget.sh
    install -m 0644 ${WORKDIR}/adbd.sh        ${D}${sysconfdir}/profile.d/adbd.sh

    # 关键：USB 重连的触发器。
    # usb-gadget 脚本本身只在开机时建一次 gadget；拔插 USB 后要重新
    # configure/start，靠的就是这条 udev 规则监听 udc 子系统变化，
    # 触发 `usb-gadget update`。缺了它 -> 拔线后永不恢复，
    # 表现为 adbd 每秒刷 "read descriptors" 但主机再也枚举不上。
    install -m 0644 ${WORKDIR}/61-usb-gadget.rules \
        ${D}${sysconfdir}/udev/rules.d/61-usb-gadget.rules
    

    # ★ 补 /sbin/start-stop-daemon：
    #   usb-gadget 脚本硬编 /sbin/start-stop-daemon（它源自 SDK buildroot，
    #   那里 busybox 把该 applet 装在 /sbin）。而 poky 把 busybox applet
    #   装在 /usr/sbin，导致这个路径不存在 ->
    #     usb-gadget: line 364: /sbin/start-stop-daemon: No such file or directory
    #   -> adbd 起不来 -> functionfs 无读者 -> gadget 绑不上 UDC -> 主机无 USB。
    #   直接软链到 busybox（该 applet 已编入 busybox，见 poky defconfig
    #   CONFIG_START_STOP_DAEMON=y），不引入 dpkg。
    install -d ${D}${base_sbindir}
    ln -sf /bin/busybox ${D}${base_sbindir}/start-stop-daemon
}

# 预编译二进制本身就是 strip 过的（Rockchip 官方 release）
# OE 的 already-stripped 检查用于"自己编译的包丢失调试符号"场景，此处不适用
INSANE_SKIP:${PN} += "already-stripped"