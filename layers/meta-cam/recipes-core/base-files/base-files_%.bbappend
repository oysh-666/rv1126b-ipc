# ==================================================================
# base-files: 修正 /etc/nsswitch.conf（passwd: compat -> files）
# ==================================================================
#
# 背景
# ----
# poky 的 base-files 默认装的是 nsswitch.conf，其中：
#     passwd:  compat
#     group:   compat
#     shadow:  compat
#
# 而 Rockchip 的 adbd 是【静态链接】的 buildroot 二进制，运行时仍要 dlopen
# NSS 模块（strings 可见 libnss_files.so.2 / libnss_%s.so%s）。
# `adb shell` 的第一步是 getpwuid(getuid())。
#
# compat 需要 libnss_compat.so.2，而它依赖 /etc/shadow —— 本镜像未装
# shadow 包，无此文件 => getpwuid() 返回 NULL。
# 紧接着 Rockchip 补丁 09 无条件解引用：
#     if (getuid() != pw->pw_uid) { setgid(pw->pw_gid); ... }
# => 子进程崩溃 => adbd 关 socket => 客户端 `error: closed`
#
# 现象特征：adb connect 成功、USB 枚举正常，只有 adb shell <cmd> 失败。
#
# 解法：与 SDK 固件对齐，改用 files（只读 /etc/passwd + /etc/group）。
# 文件内容见 ./files/nsswitch.conf

FILESEXTRAPATHS:prepend := "${THISDIR}/files:"

SRC_URI:append = " file://nsswitch.conf"

do_install:append() {
    install -m 0644 ${WORKDIR}/nsswitch.conf ${D}${sysconfdir}/nsswitch.conf
}

# ==================================================================
# base-files: 增加机器专用 /etc/fstab（挂载 /userdata）
# ==================================================================
#
# 背景
# ----
# poky 的 stock fstab 里【没有 userdata】，而 partition.txt 定义了该分区
# （-@0x001ea000(userdata:grow)，实际约 6.2GB）。缺挂载项导致：
#   ① /userdata 目录不存在（不是"分区没了"）
#   ② cam_log 的 /userdata/log 无处可写
#   ③ 录像 / OTA 包存放没有持久化位置
#
# 现象特征：adb push 到 /userdata 报 "Read-only file system"，
# 但 /proc/partitions 里能看到 mmcblk0p9（约 6547439 blocks）。
#
# 校验依据（板端实测）：
#   - ls /dev/disk/by-partlabel/ => 有 userdata -> ../../mmcblk0p9
#   - mmcblk0p9 偏移 0x438 = 53 ef（ext4 magic），即【已格式化】，
#     无需首次启动 mkfs
#
# 分区表依据：device/rockchip/.chips/rv1126b/parameter.txt
# 对照实现：出厂固件 /etc/fstab 用 "PARTLABEL=userdata /userdata ext4"
# 文件内容见 ./files/fstab
#
# ★ 必须同时建 /userdata 目录：poky 的 base-files 不建该目录，
#   而 mount 一个不存在的挂载点会失败（"mount point does not exist"），
#   fstab 写了也不生效。出厂固件是 buildroot 的 base-files 建的。

SRC_URI:append = " file://fstab"

do_install:append() {
    install -m 0644 ${WORKDIR}/fstab ${D}${sysconfdir}/fstab

    # 挂载点：/userdata 与 /userdata/log（cam_log 的输出目录）
    install -d -m 0755 ${D}/userdata
    install -d -m 0755 ${D}/userdata/log
}