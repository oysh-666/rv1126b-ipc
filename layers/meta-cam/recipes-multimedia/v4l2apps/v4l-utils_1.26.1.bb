# ==================================================================
# v4l-utils 1.26.1 —— V4L2 / media controller 调试工具集
# ==================================================================
#
# ★ 为什么板端需要它
#
#   本项目排查摄像头链路时，缺两个"无法替代"的工具：
#
#   | 工具       | 缺了就没法做的事                                  |
#   |------------|---------------------------------------------------|
#   | media-ctl  | 看/改 media topology（entity / pad / link 状态）   |
#   | v4l2-ctl   | 看格式、看能力、dump 一帧、试采集                  |
#
#   而且——media 框架【不向 sysfs 导出任何拓扑信息】：
#     · mc-devnode.c 全程无 class_register  ⇒ /sys/class/media 不存在
#     · mc-device.c:744 只创建一个属性 dev_attr_model（一个字符串）
#     · 拓扑唯一出口是 ioctl: MEDIA_IOC_ENUM_ENTITIES / ENUM_LINKS
#   ⇒ 没有 media-ctl，拓扑在板上【完全不可见】。
#     唯一替代方案是自写 ENTITIES/ENUM_LINKS 的 ioctl 程序。
#
# ★ 本项目为自包含 Yocto 工程
#
#   源码在 sources/v4l-utils（vendored，无 .git），用 externalsrc 引入。
#   与 libsrtp / libopus / mpp / linux-rga 完全一致。
#   → 拷走整个 rv1126b-ipc 目录即可构建，不依赖网络与外部路径。
#   见 sources/v4l-utils/README.vendored.md（含上游 URL / commit / 升级步骤）。
#
# ★ 为什么不直接用 meta-openembedded 的 v4l-utils_1.26.1.bb
#
#   那个 recipe 的 SRC_URI 是 git://git.linuxtv.org/...，构建时需要联网
#   或依赖 build/downloads 预热缓存。本项目要求源码进仓库目录。
#   本 recipe 保留它的编译选项语义，只把源码来源换成本地。
#
# ★ 不写 SRC_URI / SRCREV / S
#   externalsrc.bbclass 会把 S 指向 EXTERNALSRC、B 指向 EXTERNALSRC_BUILD。
#   留着 SRCREV 会让 bb.fetch.get_hashvalue 去解析 git 版本。
#
# ⚠️⚠️ 但【不能】指望 externalsrc 自动屏蔽补丁（实测 2026-11-23）：
#   本 poky 版本的 externalsrc 只替换 SRC_URI，**没有**把 do_patch 置 noexec。
#   而 meta-rockchip 的 v4l-utils_%.bbappend 里 `inherit auto-patch` 会在
#   anonymous python 阶段把三个 libv4l 补丁 append 进 SRC_URI ⇒
#   bitbake -e 实测 SRC_URI 只剩这三个补丁、也没有 `file://${EXTERNALSRC}`。
#   若不拦，do_patch 会【直接改 sources/v4l-utils 这棵真实源码树】
#   ⇒ 第一次构建后源码被污染，第二次构建 quilt 报 already applied 而失败。
#
#   ⇒ 这里显式 `do_patch[noexec] = "1"` 把补丁彻底挡住（双保险再清空 SRC_URI）。
#   这三个补丁只改 libv4l 插件层，而 media-ctl 完全不走 libv4l、
#   v4l2-ctl 默认也不走（只有加 --libv4l 才走）⇒ 对我们无影响。
#   详见 sources/v4l-utils/README.vendored.md。
SRC_URI:forcevariable = ""
do_patch[noexec] = "1"

SUMMARY = "V4L2 and IR applications (media-ctl, v4l2-ctl, ...)"
DESCRIPTION = "Toolset for Video4Linux: media-ctl (media controller topology), \
v4l2-ctl (format/capability/streaming), v4l2-compliance, libv4l."
HOMEPAGE = "https://linuxtv.org/wiki/index.php/V4l-utils"
SECTION = "console/utils"

LICENSE = "GPL-2.0-only & LGPL-2.1-only"
# ★ 两项都必须提供：v4l-utils 主程序是 GPL-2.0，libv4l 是 LGPL-2.1。
#   md5 取自本 vendored 源码树（`md5sum COPYING COPYING.libv4l`），
#   与 meta-oe recipe 记录的值一致（同 commit）。
LIC_FILES_CHKSUM = "file://COPYING;md5=48da9957849056017dc568bbc43d8975 \
                    file://COPYING.libv4l;md5=d749e86a105281d7a44c2328acebc4b0"

# media-ctl 是独立包；CORE_IMAGE_EXTRA_INSTALL 里写它就能装。
# （depend 侧若有人写 DEPENDS = "media-ctl"，由 PROVIDES 满足。）
PROVIDES = "libv4l media-ctl"

inherit externalsrc
EXTERNALSRC = "${TOPDIR}/../sources/v4l-utils"
EXTERNALSRC_BUILD = "${WORKDIR}/build"

# ★ meson：上游 1.26 用 meson 构建（0.54+，scarthgap 的 meson 满足）
# ★ pkgconfig：meson 找依赖需要
# ★ gettext：源码树里有 po/ 目录，i18n.gettext() 需要 msgfmt
inherit meson pkgconfig gettext

# ==================================================================
# 依赖 —— ★ 目标是【零新增外部包】
# ==================================================================
#
# meta-oe 原 recipe 是：
#     DEPENDS = "jpeg ... udev"
#     PACKAGECONFIG 里压着 qv4l2 / qvidcap / v4l2-tracer（要 Qt / json-c）
#
# 那些依赖全部可以去掉，因为它们是可选的：
#
#   meson.build:253  dep_jpeg      = dependency('libjpeg', required : option 'jpeg')
#   meson.build:276  dep_libudev   = dependency('libudev', required : option 'libdvbv5')
#   meson.build:283  dep_udev      = dependency('udev',     required : false)
#
# 关掉对应 feature 后它们都变成 optional ⇒ 找不到也不报错。
# 于是最终外部依赖 = 只有 libc + 工具链（jpeg / udev / bpf / Qt 全不需要）。
#
# ⚠️ 若将来要开 ir-keytable 的 BPF 协议解码（遥控器），才需要 libbpf。
#   本项目的场景是摄像头链路，不需要。

# ==================================================================
# 编译选项 —— 逐项说明为什么
# ==================================================================
#
# ★ -Dudevdir=：只是 udev rules 的【安装路径字符串】，不引入 libudev 依赖。
#   （meson.build:281-289：显式传值后就不再探测 udev pkgconfig）
#
# ★ -Dgconv=disabled：
#   上游默认会装 gconv-modules，而它【会覆盖 glibc 的 gconv 配置
#   ⇒ 破坏其它程序的字符集转换】。Debian/Arch 都显式关掉，我们也关。
#
# ★ -Djpeg=disabled：
#   只要 qv4l2（Qt GUI 预览）与 libv4lconvert 的部分转换需要。
#   板端没有 Qt，也不做格式转换 ⇒ 关掉省掉 libjpeg-turbo 的构建。
#
# ★ -Dqv4l2=disabled / -Dqvidcap=disabled / -Dv4l2-tracer=disabled：
#   都是 Qt / json-c 重型依赖的 GUI/追踪工具，板端不用。
#
# ★ -Dbpf=disabled：
#   IR 遥控器的 BPF 协议解码，需要 libbpf。板端不用遥控器。
#
# ★ -Dlibdvbv5=disabled：
#   DVB（数字电视）支持。视频监控用不到，且它是 libudev 依赖的唯一来源。
#
# ★ -Dv4l2-compliance-32=false / -Dv4l2-ctl-32=false：
#   32 位兼容版本（x86 上测 32 位 ioctl 结构体用），aarch64 不需要。
#   保留 meta-oe 的写法，避免默认值变化。
#
# ★ 保留 libdvbv5（不 disable）的理由：
#   本 recipe 只在 jpeg/udev/bpf/Qt 上收缩；libdvbv5 关掉要多验证
#   subdir('libdvbv5-po') 等分支，收益（几十 KB）不值当。
EXTRA_OEMESON = " \
    -Dudevdir=${base_libdir}/udev \
    -Dgconv=disabled \
    -Djpeg=disabled \
    -Dqv4l2=disabled \
    -Dqvidcap=disabled \
    -Dv4l2-tracer=disabled \
    -Dbpf=disabled \
    -Dv4l2-compliance-32=false \
    -Dv4l2-ctl-32=false \
"

# ==================================================================
# 打包 —— 只切出我们真正要的两个入口
# ==================================================================
#
# 上游 PACKAGES 里已经有 media-ctl / libv4l / ir-keytable / rc-keymaps。
# 这里显式声明，保证包名存在（CORE_IMAGE_EXTRA_INSTALL 直接按名装）。
PACKAGES =+ "media-ctl libv4l"

FILES:media-ctl = "${bindir}/media-ctl ${libdir}/libmediactl.so.*"

# v4l2-ctl / v4l2-compliance / ir-keytable 等都在主包里（上游定义
# FILES:${PN} = "${bindir} ${sbindir}"）。无法按二进制再细分，
# 除非自写 recipe 逐个 PACKAGES —— 收益很小（每个几十 KB），先接受。

FILES:libv4l = "\
    ${libdir}/libv4l*${SOLIBS} \
    ${libdir}/libv4l/*.so \
    ${libdir}/libv4l/plugins/*.so \
    ${libdir}/libdvbv5*${SOLIBS} \
    ${libdir}/libv4l/*-decomp \
    ${libdir}/libv4l2tracer.so \
"

# libv4l2.so 是 dev 符号链接，但 Rockchip 的 chromium 会 dlopen 它
# ⇒ 保留在运行时包里，并跳过 dev-so 检查（与 meta-rockchip bbappend 一致）。
INSANE_SKIP:libv4l:append = " dev-so"
FILES:libv4l:append = " ${libdir}/libv4l2.so"

# v4l-utils 源文件较多，并行加速
PARALLEL_MAKE = "-j 8"
