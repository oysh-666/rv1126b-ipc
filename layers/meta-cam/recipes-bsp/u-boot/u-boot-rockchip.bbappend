# ==================================================================
# RV1126B U-Boot 本地化（指向 SDK 源码 + 本地 rkbin，不碰 GitHub）
# ==================================================================
#
# 背景（实测依据）：
#   原 recipe SRC_URI 有两个 git 源，都指向 github.com/JeffyCN/mirrors：
#       git://.../mirrors.git;branch=u-boot           -> SRCREV a93658f8
#       git://.../mirrors.git;branch=rkbin;destsuffix=rkbin -> SRCREV c41b714c
#   GitHub 在本环境不可达，且 git 没有超时 -> 会挂死
#
# ---------------------------------------------------------------
# 🔴 不要去动 B（上一版 bbappend 把 B 设成 S，是错的）
# ---------------------------------------------------------------
#   u-boot-common.inc 原本就是 out-of-tree build：
#       S = "${WORKDIR}/git"
#       B = "${WORKDIR}/build"
#   而 u-boot/Makefile:1334 的 prepare3 明确禁止
#   「OOT 构建 + 源码树里有 .config / include/config」：
#       ifneq ($(KBUILD_SRC),)
#           if [ -f $(srctree)/.config -o -d $(srctree)/include/config ]; then
#               echo "$(srctree) is not clean" >&2; /bin/false; fi
#       endif
#   Yocto 的 u-boot.inc:112 又【永远】带 O=${B}。
#   所以若令 B == S，则 O=${S} + ${S}/.config 存在 -> 必然 /bin/false。
#   => 必须保持 B = ${WORKDIR}/build（OOT），不要覆盖 EXTERNALSRC_BUILD。
#
# ---------------------------------------------------------------
# 🔴 rkbin 的供法（关键）
# ---------------------------------------------------------------
#   do_compile:append() 会 cd ${B} 然后跑 ./make.sh，
#   而 u-boot/make.sh:14 用【相对路径】找 rkbin：
#       RKBIN_TOOLS=../rkbin/tools
#   ${B} = ${WORKDIR}/build  ->  ../rkbin = ${WORKDIR}/rkbin
#
#   原 recipe 的 SRC_URI 用 `destsuffix=rkbin` 把 rkbin 解到那里，
#   我们现在改用本地 sources/rkbin，用软链接补上这个位置。
#
# ---------------------------------------------------------------

inherit externalsrc

EXTERNALSRC = "${TOPDIR}/../sources/u-boot"

# ⚠️ 故意【不设】EXTERNALSRC_BUILD —— 保持 u-boot-common.inc 的
#    B = "${WORKDIR}/build"（OOT 构建，U-Boot Makefile 强制要求）

# externalsrc 与 SRCREV/SRC_URI 冲突；清空 SRC_URI 也就绕开了两个 GitHub 源
SRCREV = ""
SRC_URI = ""

# ---------- 板级 U-Boot 配置（对齐 SDK output/.config 实测值）----------
# SDK: RK_UBOOT_CFG="alientek_rv1126b"
# recipe 默认取 ${RK_SOC_FAMILY}="rv1126b" -> 会编错板子
RK_UBOOT_CFG = "alientek_rv1126b"

# SDK: RK_UBOOT_SPL=y -> 用 U-Boot 自带 SPL（./make.sh <cfg> --spl-new）
RK_UBOOT_SPL = "1"

# recipe 用它 sed 改写 make.sh 的 PLAT=xxx
RK_SOC_FAMILY = "rv1126b"


# ---------- 用本地 rkbin 顶上 SRC_URI 里被去掉的那个 git 源 ----------
# ${B}/../rkbin = ${WORKDIR}/rkbin  <- make.sh 要的位置
#
# ⚠️ 不能用 do_unpack:append()：do_unpack 是 python 任务
#    （base.bbclass:160 = "python base_do_unpack()"），
#    在里面写 shell 会被当 Python 解析 -> SyntaxError
#
# 用 do_configure:prepend()（shell 任务，且在 do_compile 之前执行）
do_configure:prepend() {
    ln -sfn ${TOPDIR}/../sources/rkbin ${WORKDIR}/rkbin

    # NOTE: do NOT enable CONFIG_SPL_OPTEE on ARM64:
    #   common/spl/spl_optee.S is ARM32 assembly and fails to compile.
    #   The SPL_ATF path already passes the OP-TEE entry point from the FIT
    #   (/fit-images) to BL31, so BL32 only needs to be packed into the FIT.
}

# rkbin's RV1126BTRUST.ini ships BL32_OPTION SEC=0, which makes make.sh omit
# BL32 from uboot.img. Set it to 1 so the prebuilt rv1126b_bl32_v1.04.bin is
# copied to tee.bin and packed into the FIT.
do_compile:prepend() {
    trust_ini="${WORKDIR}/rkbin/RKTRUST/RV1126BTRUST.ini"
    if [ -f "$trust_ini" ]; then
        sed -i '/^\[BL32_OPTION\]/,/^\[/ s/^SEC=0$/SEC=1/' "$trust_ini"
    fi
}

# ---------------------------------------------------------------
# 压掉 GCC13 对 U-Boot 2017.09 的 maybe-uninitialized 误报
# ---------------------------------------------------------------
# 现象（log.do_compile 实测）：
#   common/edid.c:2934: error: 'hdmi_len' may be used uninitialized
#                       [-Werror=maybe-uninitialized]
#   cc1: all warnings being treated as errors
#   make[2]: *** [.../scripts/Makefile.build:280: common/edid.o] Error 1
#
# 根因：
#   ① u-boot/Makefile:370 有 `KBUILD_CFLAGS += -fshort-wchar -Werror`
#      -> 任何警告都变成错误
#   ② 本环境编译器是 gcc 13.4.0（SDK 用的 gcc-linaro-6.3.1 是 2017 年版）
#      GCC13 新增的跨循环流分析推不出 edid.c 里 hdmi/hdmi_len 的同生同死关系
#      -> 误报（已核对源码：两者在同一分支赋值，且只有 hdmi 非空才使用 hdmi_len）
#
# 为什么 meta-rockchip 自带的 0003-Revert-Makefile-enable-Werror-option.patch 没生效：
#   它靠 `inherit auto-patch` 在 do_patch 阶段打，而 externalsrc.bbclass
#   会把 do_patch / do_fetch 设成 noexec -> patch 从未被应用。
#
# 解法：用 KCFLAGS 注入（u-boot/Makefile:632 有 `KBUILD_CFLAGS += $(KCFLAGS)`）。
#   只压这一个具体警告，比去掉整个 -Werror 更保守。
#   若后续暴露出其他 GCC13 误报，再逐个加 -Wno-error=xxx。



# ⚠️ 注意：不能只写 `KCFLAGS:append = ...`
#    bitbake 变量默认【不会】自动传给 make，u-boot.inc 里只透传 EXTRA_OEMAKE。
#    实测：只设 KCFLAGS 时，run.do_compile 生成的 make 命令行里没有 KCFLAGS=，
#          编译参数里也没出现 -Wno-error=...，依旧报错。
#    必须通过 EXTRA_OEMAKE 传进去（u-boot/Makefile:632 会 `KBUILD_CFLAGS += $(KCFLAGS)`）。
#
# ---------- 为什么用【整个 -Wno-error】而不是逐个 -Wno-error=xxx ----------
# 实测已撞到两个 GCC13 新增的 -Werror 误报（U-Boot 2017.09 与 GCC13 错配）：
#   ① -Werror=maybe-uninitialized   common/edid.c:2934
#   ② -Werror=enum-int-mismatch     common/command.c:504
# 这两个都是 GCC13 新增/收紧的警告，U-Boot 2017.09 代码本身没问题。
# 逐个加会变成打地鼠（每撞一个要重跑几分钟）。
#
# 这正是 meta-rockchip 自带 patch 的意图：
#   u-boot-rockchip/0003-Revert-Makefile-enable-Werror-option.patch
#   作用 = 把 Makefile:370 的 `-fshort-wchar -Werror` 改回 `-fshort-wchar`
# 但它靠 `inherit auto-patch` 在 do_patch 打，而 externalsrc 把 do_patch 设成 noexec
# -> patch 从未应用。所以这里用 KCFLAGS 达到同样效果。
#
# u-boot/Makefile 的行序保证我们的参数在 -Werror 之后：
#   370 行: KBUILD_CFLAGS += -fshort-wchar -Werror
#   632 行: KBUILD_CFLAGS += $(KCFLAGS)      <- 我们的在这里，能覆盖 -Werror
EXTRA_OEMAKE:append = " KCFLAGS='-Wno-error'"