# ==================================================================
# linux-libc-headers 6.1-custom —— 改用 kernel.org 官方 tarball
# ==================================================================
#
# 背景（已实测）：
#   meta-rockchip 的 linux-libc-headers_6.1-custom.bb 用 `=` 覆盖了
#   linux-libc-headers.inc 里的 kernel.org tarball 源，改成拉
#   git://github.com/JeffyCN/mirrors.git  -> 本环境 GitHub 不可达
#   -> do_fetch 永久挂起（git 无超时，BitBake 一直在重试）
#
# 为什么用 tarball 而不是继续修 git 源：
#   1. linux-libc-headers 只提供 libc 需要的稳定内核 ABI 头，
#      与板级驱动无关（.inc 开头有 OpenEmbedded 官方说明：
#      "You DO NOT [need a custom copy] ... headers are used to build the libc"）
#   2. kernel.org 官方 tarball = 标准 mainline 6.1，符合 recipe 设计意图
#   3. tarball 已在 DL_DIR（无需网络），且 COPYING 的 md5 与 .bb 里的
#      LIC_FILES_CHKSUM 完全一致（已验证：6bc538ed5bd9a7fc9398086aedcd7e46）
#
# PV = "6.1-custom"，所以不能复用 .inc 的
#   SRC_URI = ".../linux-${PV}.tar.xz"   -> 会变成 linux-6.1-custom.tar.xz（不存在）
# 必须显式写 6.1。

SRC_URI = "${KERNELORG_MIRROR}/linux/kernel/v6.x/linux-6.1.tar.xz"
SRC_URI[sha256sum] = "2ca1f17051a430f6fed1196e4952717507171acfd97d96577212502703b25deb"

S = "${WORKDIR}/linux-6.1"
