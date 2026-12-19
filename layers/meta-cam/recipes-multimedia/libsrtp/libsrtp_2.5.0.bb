# ==================================================================
# libsrtp 2.5.0 —— SRTP 实现（RFC 3711）
# ==================================================================
#
# ★ 本项目为自包含 Yocto 工程：源码在 sources/libsrtp，不走 GitHub。
#   改用 externalsrc，与 meta-cam 里 linux-rockchip / u-boot-rockchip、
#   meta-rockchip 里 rockchip-mpp / rockchip-librga 保持一致。
#
# ★ 为什么不用 meta-multimedia 里的 libsrtp_2.5.0.bb：
#   该 layer 未挂到 bblayers.conf（只挂了 meta-oe）。与其改 layer 拓扑，
#   不如照 rockchip-mpp 的惯例写完整 recipe，完全自主。
#
# ★ 不写 SRC_URI / SRCREV / S：
#   externalsrc.bbclass 会覆盖三者 —— SRC_URI 收窄为本地 file:// 项、
#   S 强制改为 EXTERNALSRC、B 改为 EXTERNALSRC_BUILD。
#   留着 SRCREV 会让 bb.fetch.get_hashvalue 去解析 git 版本。

SUMMARY = "Library implementing Secure RTP (RFC 3711)"
SECTION = "libs"
LICENSE = "BSD-3-Clause"
LIC_FILES_CHKSUM = "file://LICENSE;md5=2909fcf6f09ffff8430463d91c08c4e1"

inherit externalsrc
EXTERNALSRC = "${TOPDIR}/../sources/libsrtp"
EXTERNALSRC_BUILD = "${WORKDIR}/build"

inherit meson pkgconfig

# openssl：让 AES 走 OpenSSL（可用 ARM crypto 扩展），而不是 libsrtp 内置
#          的纯 C 实现。SRTP 是每包都加密的热路径，这里值得开。
PACKAGECONFIG ??= "openssl"
PACKAGECONFIG[openssl] = "-Dcrypto-library=openssl,,openssl"

# 关掉测试程序（会引入 libpcap 依赖；我们要的测试在开发机上跑）
EXTRA_OEMESON = " -Dtests=disabled -Ddoc=disabled "