# ==================================================================
# RV1126B 内核本地化（指向 SDK 源码，而非 GitHub 老版本）
# ==================================================================
#
# 背景：
#   原 recipe 指向 github.com/JeffyCN/mirrors branch=kernel-6.1-2024_04_14
#   该分支【没有 rv1126b-alientek.dtsi】→ 必然编译失败
#   且 SDK 本地版含我们的 A/B 改动（dts 8 行 + defconfig 194 行）

inherit externalsrc

EXTERNALSRC = "${TOPDIR}/../sources/kernel"
EXTERNALSRC_BUILD = "${WORKDIR}/build"

# externalsrc 与 SRCREV/SRC_URI 冲突，必须清空
SRCREV = ""
SRC_URI = ""

# ---------- 板级 defconfig（R13）----------
# 必须先确认 linux-rockchip.inc 的 do_kernel_metadata:prepend 不会覆盖它：
#   它先 rm -f ${WORKDIR}/defconfig，然后
#   if [ ! -f "${KBUILD_DEFCONFIG}" ]  → 文件存在则跳过 cat
#   我们的 alientek_rv1126b_defconfig 在源码树里存在 → 跳过 → 用它 ✅
KBUILD_DEFCONFIG = "alientek_rv1126b_defconfig"

# ---------- 去掉 poky 注入的 debug 内核配置（R17）----------
KERNEL_EXTRA_FEATURES:remove = "features/debug/debug-kernel.scc"

# ==================================================================
# 补回被 externalsrc 跳过的 python shebang 修复（阶段 1 实测根因）
# ==================================================================
#
# 现象：
#   内核本体编译成功（OBJCOPY arch/arm64/boot/Image + LZ4C Image.lz4 都有），
#   最后一步失败：
#     ERROR: oe_runmake failed
#     /usr/bin/env: 'python': No such file or directory
#     make: *** [.../arch/arm64/Makefile:224: rv1126b-alientek-mipi720x1280-ipc.img] Error 127
#
# 链路：
#   arch/arm64/Makefile 的 %.img 目标 -> scripts/mkimg
#   -> scripts/bmpconvert（shebang 是 #!/usr/bin/env python）
#   而 logo.bmp / logo_kernel.bmp 都在源码树里 -> 该分支必然走到
#   但 do_compile 的 PATH 里只有 python3（recipe-sysroot-native），没有 python
#
# 为什么 linux-rockchip.inc 自带修复没生效：
#   它的修复挂在 do_patch:append() 里，而 externalsrc.bbclass
#   会设 do_patch[noexec] = "1" -> 那段 sed 从未执行。
#
# 解法：改挂 do_compile:prepend（do_compile 一定会跑）。
#   EXTERNALSRC 指向真实源码树 -> 改一次即持久生效（下次构建也不会重复报错）。
#
# 安全性：已核对 scripts/bmpconvert 为 py2/py3 双兼容
#   （print 已是函数调用形式、无 / 除法），改 shebang 到 python3 无副作用。

do_compile:prepend() {
    for s in `grep -rIl '^#!.*python' ${S}/scripts`; do
        sed -i -e '1s|^#!.*python[23]*|#!/usr/bin/env python3|' $s
    done

    # OP-TEE bring-up: rv1126b.dtsi ships firmware/optee with status=disabled.
    # Enable it for this board; U-Boot's FIT will load rv1126b_bl32_v1.04.bin.
    dts="${S}/arch/arm64/boot/dts/rockchip/rv1126b-alientek-mipi720x1280-ipc.dts"
    if [ -f "$dts" ] && ! grep -q '^&optee {' "$dts"; then
        printf '\n/* OP-TEE: enabled for the RV1126B IPC board. */\n&optee {\n\tstatus = "okay";\n};\n' >> "$dts"
    fi
}

# ==================================================================
# boot.img 必须是 FIT 格式（U-Boot boot_fit 依赖）—— R22
# ==================================================================
#
# 现象（实机串口）：
#   ## Booting FIT Image RK_AB: part.start=0x8000, ... slot=a
#   FIT: No fit blob
#   FIT: No FIT image
#   Unknown command 'boot_android' - try 'help'
#
# 实测证据：
#   我们 boot.img 头 = 41 4e 44 52 4f 49 44 21 ("ANDROID!")
#   SDK 原厂 boot.img 头 = d0 0d fe ed (FDT/FIT)，totalsize=0x600 < 4096
#
# 根因：kernel/scripts/mkimg 末尾是三分支选择器（脚本 250-262 行）
#   if   [ -f "${BOOT_IMG}" ]     -> repack_itb / repack_boot_img
#   elif [ -f "${BOOT_ITS}" ]     -> make_fit_boot_img   ← 需 BOOT_ITS 变量
#   elif [ -x scripts/mkbootimg ] -> make_boot_img       ← 实际落到这里
#   Yocto 的 do_compile 只 make "<dts>.img" 目标，没传 BOOT_ITS/BOOT_IMG，
#   于是产出 Android boot image；U-Boot 的 fit_get_blob() 读不懂，
#   而它内部的失败分支都是 debug() 级（不打印），只留一句 "No fit blob"。
#
# ⚠️ 陷阱：ROCKCHIP_KERNEL_COMPRESSED ??= "1"（rockchip-common.inc:23），
#   linux-rockchip.inc:70-73 的 do_install:prepend 会把
#       arch/${ARCH}/boot/boot.img  ->  ${B}/zboot.img
#   （即 boot.img 实际指向 zboot.img）。所以【两个都要覆盖】，
#   否则 do_deploy 取到的仍是 ANDROID! 那份。
#
# 为什么必须 -E：arch/arm/mach-rockchip/fit.c:47
#   fit_is_ext_type() 要求 fdt_totalsize(fit) < 4K（FIT_FDT_MAX_SIZE），
#   只有 external-data 模式（数据挪到 0x800 偏移外）能满足。
#
# 解法：复现 SDK device/rockchip/common/scripts/mk-fitimage.sh 末行
#   rkbin/tools/mkimage -f <its> -E -p 0x800 <out>
#   ITS 模板用 @占位符@，mk-fitimage.sh 用 sed 换成绝对路径（此处同样处理）。
#
# 用 rkbin 的 mkimage 而非 poky 的 u-boot-tools-native：
#   后者是 U-Boot 2024.01 原生版，ITS 里的 signature 节点会要求密钥。
#   （本板无安全启动，下面 sed 直接删掉 signature 节点。）

RK_MKIMAGE ?= "${S}/../rkbin/tools/mkimage"
BOOT_ITS_TEMPLATE := "${THISDIR}/files/boot.its"

# mkimage 通过 system() 调用外部 dtc（fit_image.c:716，命令名硬编码为 "dtc"），
# 走 PATH 查找。do_compile 的 PATH 里没有 build/tmp/hosttools，故显式给出。
DEPENDS:append = " dtc-native"

do_compile:append() {
    [ -x "${RK_MKIMAGE}" ] || bbfatal "mkimage 不存在或不可执行: ${RK_MKIMAGE}"

    fit="${B}/fit-boot"
    rm -rf "$fit"
    mkdir -p "$fit"

    kimg="${B}/arch/${ARCH}/boot/Image.lz4"
    [ -f "$kimg" ] || kimg="${B}/arch/${ARCH}/boot/Image"
    dtb="${B}/arch/${ARCH}/boot/dts/${KERNEL_DEVICETREE}"
    res="${B}/resource.img"

    [ -f "$kimg" ] || bbfatal "找不到内核镜像: $kimg"
    [ -f "$dtb" ]  || bbfatal "找不到 DTB: $dtb"
    [ -f "$res" ]  || bbfatal "找不到 resource.img: $res"

    cp "$kimg" "$fit/kernel"
    cp "$dtb"  "$fit/fdt"
    cp "$res"  "$fit/resource"

    sed -e "s|@KERNEL_DTB@|$fit/fdt|g" \
        -e "s|@KERNEL_IMG@|$fit/kernel|g" \
        -e "s|@RESOURCE_IMG@|$fit/resource|g" \
        "${BOOT_ITS_TEMPLATE}" > "$fit/boot.its"

    # 无安全启动 -> 去掉 signature 节点，避免 mkimage 缺密钥报错
    sed -i '/signature {/,/};/d' "$fit/boot.its"

    bbnote "重新打包 boot.img 为 FIT 格式（-E -p 0x800）"
    PATH="${STAGING_BINDIR_NATIVE}:$PATH" \
        "${RK_MKIMAGE}" -f "$fit/boot.its" -E -p 0x800 "${B}/boot.img"

    # 陷阱规避：boot.img 与 zboot.img 都换成 FIT
    cp -f "${B}/boot.img" "${B}/zboot.img"

    # 自检：必须是 FDT 魔数 d0 0d fe ed
    magic=$(od -An -tx1 -N4 "${B}/boot.img" | tr -d ' \n')
    [ "$magic" = "d00dfeed" ] || bbfatal "boot.img 仍不是 FIT（magic=$magic）"
    bbnote "boot.img FIT 打包完成（magic=$magic）"
}