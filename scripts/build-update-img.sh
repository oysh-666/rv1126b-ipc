#!/bin/bash
# ==================================================================
# RV1126B IPC —— 纯本地生成 update.img（完全不依赖 SDK 目录）
# ==================================================================
# 用法: ./scripts/build-update-img.sh
#
# package-file 格式【逐字对照 SDK 真实产物】：
#   /home/oysh/linux6.1_sdk_rv1126b/.../output/update/package-file
#   关键点：A/B 分区【共用同一个镜像文件】
#     uboot_a -> uboot.img    uboot_b -> uboot.img
#     boot_a  -> boot.img     boot_b  -> boot.img
#     rootfs_a-> rootfs.img   rootfs_b-> rootfs.img
#   且【没有 oem】（分区表里也没 oem）
#
# 打包两步（对照 SDK mk-updateimg.sh:107-113）：
#   TAG=RK$(dd if=MiniLoaderAll.bin bs=1 count=4 skip=21 | rev)
#   afptool -pack ./ update.raw.img
#   rkImageMaker -$TAG MiniLoaderAll.bin update.raw.img update.img -os_type:androidos
# ==================================================================

set -euo pipefail

PROJ="$(cd "$(dirname "$(realpath "$0")")/.." && pwd)"
DEPLOY="$PROJ/build/tmp/deploy/images/rv1126b-alientek"
CHIPDIR="$PROJ/device/rockchip/.chips/rv1126b"
PACKTOOL="$PROJ/tools/pack"
OUT="$PROJ/out"
IMGDIR="$OUT/Image"

msg() { echo -e "\e[36m[build-update-img] $*\e[0m"; }
die() { echo -e "\e[31m[ERROR] $*\e[0m" >&2; exit 1; }

# ---------- 0. 前置检查 ----------
[ -x "$PACKTOOL/afptool" ]      || die "缺少 $PACKTOOL/afptool"
[ -x "$PACKTOOL/rkImageMaker" ] || die "缺少 $PACKTOOL/rkImageMaker"
[ -r "$CHIPDIR/parameter.txt" ] || die "缺少 $CHIPDIR/parameter.txt"

# MiniLoaderAll.bin 的来源（实测依据）：
#   u-boot-rockchip.bb 的 do_deploy:append() 只部署三样：
#       idblock.img / loader.bin / trust.img
#   （它【不】部署 rv1126b_spl_loader_*.bin —— 那个文件只存在 work 构建目录，
#     而本工程 INHERIT+="rm_work"，work 目录早已被清理）
#
#   而 do_compile:append() 里有：
#       ln -sf *_loader*.bin "${RK_LOADER_BIN}"      # RK_LOADER_BIN="loader.bin"
#   对照 SDK 的 mk-loader.sh：
#       LOADER="$(echo u-boot/*_loader_*.bin | head -1)"
#       ln -rsf "$LOADER" "$RK_FIRMWARE_DIR"/MiniLoaderAll.bin
#   => Yocto 的 loader.bin 就是 SDK 的 *_loader_*.bin（= rv1126b_spl_loader_v1.09.105.bin）
#
# 兼容两种来源，优先用部署出来的 loader.bin
LOADER=""
for cand in "$DEPLOY/loader.bin" "$DEPLOY"/rv1126b_spl_loader_*.bin; do
    if [ -s "$cand" ]; then
        LOADER="$cand"
        break
    fi
done
[ -n "$LOADER" ] || die "找不到 loader（试过 $DEPLOY/loader.bin 和 rv1126b_spl_loader_*.bin）"
msg "MiniLoaderAll 源 = $LOADER ($(du -h "$cand" | cut -f1))"

fn_uboot="$DEPLOY/uboot.img"
fn_boot="$DEPLOY/boot.img"
fn_rootfs="$DEPLOY/core-image-minimal-rv1126b-alientek.rootfs.squashfs"

for f in "$fn_uboot" "$fn_boot" "$fn_rootfs"; do
    [ -s "$(readlink -f "$f")" ] || die "缺少或为空：$f"
done

# ---------- 1. 准备输出目录 ----------
msg "清理并创建 $IMGDIR"
rm -rf "$OUT"
mkdir -p "$IMGDIR"
cd "$IMGDIR"

# ---------- 2. 铺放镜像 ----------
msg "铺放镜像"
cp -L "$LOADER"   MiniLoaderAll.bin
cp -a "$CHIPDIR/parameter.txt" parameter.txt
cp -L "$fn_uboot" uboot.img
cp -L "$fn_boot"  boot.img
cp -L "$fn_rootfs" rootfs.img
msg "  MiniLoaderAll.bin <- $(basename "$LOADER")"
msg "  uboot.img / boot.img / rootfs.img"

# misc：分区表 0x00002000 扇区 = 8192*512 = 4 MiB
#
# 依据（实测）：
#   ① SDK 的 output/.config 里是 `# RK_MISC is not set` -> SDK 不生成 misc.img
#      （它 output/update/Image/ 里那个 misc.img 是 9月10日 的旧构建残留）
#   ② 但 parameter.txt 定义了 misc 分区（0x2000 扇区 = 4 MiB）
#   ③ U-Boot fit.c:179  分区不存在 -> "No misc partition" + return -1（失败）
#      U-Boot fit.c:197  magic 不匹配 -> 自动写 slot=a 的 BCB（"Init A/B BCB to slot a"）
#   => 分区必须存在（由 parameter.txt 保证），内容全零是【正常】的，
#      U-Boot 首次启动会自己初始化。这里显式刷一份干净的零填充，
#      是为了避免继承板子上旧的 BCB 状态（例如残留在 b 槽）。
msg "  misc.img  (4 MiB 零填充，U-Boot 首次启动会自动初始化 BCB)"
truncate -s 4M misc.img

# userdata：分区表是 --grow，打包时给最小 ext4，首次挂载自动扩容
# msg "  userdata.img (8 MiB ext4，grow 分区首次挂载会扩容)"
msg "  userdata.img (1 MiB ext4，grow 分区首次挂载会扩容)"
truncate -s 1M userdata.img
if command -v mke2fs >/dev/null 2>&1; then
    mke2fs -q -t ext4 -F -L userdata -m 0 userdata.img
else
    msg "  ⚠️ 无 mke2fs，userdata 用零填充占位（首次挂载可能需要手动 mkfs）"
fi

# ---------- 3. package-file（逐字对照 SDK 真实产物）----------
msg "生成 package-file"
cat > package-file <<'EOF'
# NAME	PATH
package-file	package-file
parameter	parameter.txt
bootloader	MiniLoaderAll.bin
uboot_a	uboot.img
uboot_b	uboot.img
misc	misc.img
boot_a	boot.img
boot_b	boot.img
rootfs_a	rootfs.img
rootfs_b	rootfs.img
userdata	userdata.img
EOF
cat package-file

# ---------- 4. 打包 ----------
TAG="RK$(dd if=MiniLoaderAll.bin bs=1 count=4 skip=21 status=none | rev)"
msg "TAG = $TAG"

msg "afptool -pack"
"$PACKTOOL/afptool" -pack ./ update.raw.img

msg "rkImageMaker -$TAG"
"$PACKTOOL/rkImageMaker" -"$TAG" MiniLoaderAll.bin update.raw.img update.img -os_type:androidos

# ---------- 5. 收尾 ----------
mv -f update.img "$OUT/update.img"
cd "$OUT"
rm -f Image/update.img

msg "=========================================="
msg "完成"
ls -lh "$OUT/update.img"
msg "中间件保留在 $IMGDIR（便于排查）"
msg "=========================================="