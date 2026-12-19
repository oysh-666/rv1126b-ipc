# ==================================================================
# meta-cam-init: 摄像头项目的机器专用启动脚本
# ==================================================================
#
# 现状有四个：
#   userdata —— 挂载 /userdata 并首次扩容
#   sdcard   —— 识别 SD 卡控制器并挂载到 /mnt/sdcard
#   cam_app  —— 开机拉起摄像头应用框架（cam_mgr）
#   core     —— 开启 core dump，把 core 文件保存到 /userdata/log/core
#
# 摄像头相关的 init 都放这里（cam_app 自启动就是这么加进来的）。

SUMMARY = "Machine specific init scripts for RV1126B IPC"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

SRC_URI = "file://userdata \
           file://sdcard \
           file://cam_app \
           file://core \
           file://core-handler.sh \
"

S = "${WORKDIR}"

# ★★ update-rc.d 的机制：它靠【全局 INITSCRIPT_NAME】工作 ——
#    一个 recipe 只能直接注册【一个】脚本。
#    要注册多个，必须用 INITSCRIPT_PACKAGES 列出承载脚本的包，
#    再用 INITSCRIPT_NAME:<包名> 给每个包分别指定。
#
#    （我第一版直接写了 INITSCRIPT_PARAMS:userdata / :sdcard
#      并删掉了 INITSCRIPT_NAME —— 解析期直接报
#      "inherits update-rc.d but doesn't set INITSCRIPT_NAME"。
#      这个 bbclass 在 parse 阶段就强制要求 INITSCRIPT_NAME 存在。）
#
#    所以这里把两个脚本拆成两个子包：${PN}-userdata / ${PN}-sdcard。
#    拆包还有个额外好处：用户可以只装其中一个（比如不需要 SD 卡支持）。
#
#    ⚠️ INITSCRIPT_PACKAGES 里【不能】再放 ${PN}（主包）——
#       主包里没有 init.d 脚本，放进去会让 update-rc.d 去找
#       /etc/init.d/${INITSCRIPT_NAME} 而找不到（或误装到主包）。
inherit update-rc.d

INITSCRIPT_PACKAGES = "${PN}-userdata ${PN}-sdcard ${PN}-app ${PN}-core"

# ---- userdata ----
# ★ "start 09 S" 的含义：rcS.d 下软链名 S09userdata。
#   必须满足：udev(04) < userdata(09) < read-only-rootfs-hook(29)
#     S03mountall.sh  -> 挂 /run、/var/volatile（tmpfs），【必须】早于 udev
#     S04udev         -> 创建 /dev/disk/by-partlabel/userdata
#     S09userdata     -> 挂载 /userdata 并首次扩容（fstab 里标了 noauto）
#   实测依据：板端 ls /etc/rcS.d/ 得到 S03mountall.sh / S04udev
INITSCRIPT_NAME:${PN}-userdata = "userdata"
INITSCRIPT_PARAMS:${PN}-userdata = "start 09 S . stop 60 0 1 6 ."

# ---- sdcard ----
# ★ "start 10 S"：必须在 udev(04) 之后 —— 依赖 udev 创建 /dev/mmcblk*，
#   且要等内核 mmc 探测完成、sysfs 里的 type 属性可读。
#   放在 userdata(09) 之后：SD 挂载优先级低于 /userdata
#   （/userdata 是系统必需，SD 是可选存储；万一 SD 挂载耗时，
#    也不能耽误 /userdata 被挂上 —— 它是日志与升级状态的落点）。
#   仍必须在 read-only-rootfs-hook(29) 之前。
INITSCRIPT_NAME:${PN}-sdcard = "sdcard"
INITSCRIPT_PARAMS:${PN}-sdcard = "start 10 S . stop 61 0 1 6 ."

# ---- cam_app ----
# ★ "start 92 S"：放在 rcS 的末段。
#     下界：必须在 userdata(09) 之后 —— 要启动的 cam_mgr / media_main /
#           ota_main 全在 /userdata 上，分区没挂上就无从谈起。
#     上界：没有任何东西依赖它，所以尽量靠后，不要挡住 usb-gadget(50)
#           等更基础的初始化（adb 出不来会直接影响现场排查）。
#   实测板端 ls /etc/rcS.d/ 最大是 S50usb-gadget.sh。
# ★ stop 08：关机时**早于**其它脚本停（08 比 S09userdata 的 stop 60 更靠前）——
#   先把应用停干净，再让文件系统卸载，避免日志/状态写到一半被拔掉。
INITSCRIPT_NAME:${PN}-app = "cam_app"
INITSCRIPT_PARAMS:${PN}-app = "start 92 S . stop 08 0 1 6 ."

# ---- core ----
# ★ "start 12 S"：
#     下界：必须在 userdata(09) 之后 —— core 目录在 /userdata/log/core
#     上界：在 cam_app(92) 之前，保证应用第一次崩溃就能抓到 core
#   stop 05：关机时只需恢复 core_pattern，不碰磁盘，可较早停。
INITSCRIPT_NAME:${PN}-core = "core"
INITSCRIPT_PARAMS:${PN}-core = "start 12 S . stop 05 0 1 6 ."

do_install() {
    install -d ${D}${sysconfdir}/init.d
    install -m 0755 ${WORKDIR}/userdata ${D}${sysconfdir}/init.d/userdata
    install -m 0755 ${WORKDIR}/sdcard   ${D}${sysconfdir}/init.d/sdcard
    install -m 0755 ${WORKDIR}/cam_app  ${D}${sysconfdir}/init.d/cam_app
    install -m 0755 ${WORKDIR}/core     ${D}${sysconfdir}/init.d/core

    # core dump 保存脚本（/etc/init.d/core 写入 core_pattern 时引用）
    install -d ${D}/usr/share/cam
    install -m 0755 ${WORKDIR}/core-handler.sh ${D}/usr/share/cam/core-handler.sh

    # ★★ 预建 /mnt/sdcard 挂载点（在只读根上做成空目录）
    #
    #   为什么必须在【构建期】建：根是只读 squashfs，运行时 mkdir 必然失败。
    #   若让 init 脚本去 mkdir，会出现"mkdir 失败被忽略 → 挂到不存在的目录
    #   → 报错指向 mount 而不是缺目录"，白白绕一圈排查。
    #
    #   ★ 属主 root:root、权限 0755：挂载上来后此目录会被覆盖，
    #     卡内权限由 vfat 的挂载选项决定，与这里无关。
    install -d ${D}/mnt/sdcard
}

# ---- 子包内容划分 ----
#
# ★★ 必须先把子包加进 PACKAGES。
#    Yocto 默认 PACKAGES 只有主包（+ -dbg/-dev/-doc/… 等自动生成的），
#    写 FILES:${PN}-userdata 并不会自动创建该包 ——
#    实测漏了这行时 `bitbake -e` 的 PACKAGES 里【没有】这两个子包，
#    而 local.conf 里 CORE_IMAGE_EXTRA_INSTALL 装了它们 →
#    报 "Nothing RPROVIDES 'meta-cam-init-sdcard'"。
PACKAGES =+ "${PN}-userdata ${PN}-sdcard ${PN}-app ${PN}-core"

# ★ 必须显式声明，否则 update-rc.d 找不到 /etc/init.d/<name>
#   （它按 INITSCRIPT_NAME 去 ${D}${INIT_D_DIR}/ 下找文件）。
FILES:${PN}-userdata = "${sysconfdir}/init.d/userdata"
FILES:${PN}-sdcard   = "${sysconfdir}/init.d/sdcard /mnt/sdcard"
FILES:${PN}-app      = "${sysconfdir}/init.d/cam_app"
FILES:${PN}-core     = "${sysconfdir}/init.d/core /usr/share/cam/core-handler.sh"

# ★ 主包不再包含任何脚本 —— 让 ${PN} 保持空壳
#   （否则 PACKAGES 默认包含 ${PN}，会把文件重复打包，
#     Yocto 会报 "文件同时被多个包包含"）。
FILES:${PN} = ""

# resize2fs 提供 /userdata 扩容能力；不需要 e2fsck（见脚本内注释）
RDEPENDS:${PN}-userdata += "e2fsprogs-resize2fs"

# ★★ dosfstools 提供 fsck.vfat
#
#   为什么需要：SD 卡是 vfat，而 vfat 在【掉电】后容易被标记为脏
#   （FAT 表首簇被清零等）。录像机断电是常态，若不清脏标志，
#   内核会拒绝挂载（或只读挂载），表现为"卡好好的但挂不上"。
#   fsck.vfat -a 能自动修复这类问题。
#
#   ★ 代价约 60KB（包内含 fsck.vfat 与 mkfs.vfat，我们只用前者，
#     dosfstools 无法只装一半）。对比收益（掉电后自愈 vs 需现场手动处理）
#     值得。
RDEPENDS:${PN}-sdcard += "dosfstools"

