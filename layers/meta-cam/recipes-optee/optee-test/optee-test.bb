# ==================================================================
# optee-test —— OP-TEE 用户态与最小测试 TA（开发验证用）
# ==================================================================
#
# 包含：
#   - libteec.so.1 / tee-supplicant：ALIENTEK SDK 预编译件
#   - /lib/optee_armtz 下的 hello 测试 TA
#   - /usr/bin/hello_ca：调用测试 TA 打印 TEE 随机数
#   - /etc/init.d/tee-supplicant：开机启动 supplicant
#
# 测试 TA 的源码在仓库 optee/ta、optee/ca，构建方式见 optee/README.md。
# 本轮只用于验证 OP-TEE 用户态链路；生产设备密钥 TA 需要另行替换。

SUMMARY = "OP-TEE client/supplicant and hello test TA/CA"
LICENSE = "BSD-2-Clause"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/BSD-2-Clause;md5=cb641bc04cda31daea161b1bc15da69f"

# 直接从仓库 optee/prebuilt 安装，不走网络/unpack。
SRC_URI = ""
S = "${WORKDIR}"

OPTEEDIR = "${THISDIR}/../../../../optee"

# 测试 TA 已签名，绝不能被 Yocto 的 strip 流程再次改写。
INHIBIT_PACKAGE_STRIP = "1"

inherit update-rc.d

# 在 userdata(09) 之后、cam_app(92) 之前启动；停止时晚于 cam_app(08)。
INITSCRIPT_NAME = "tee-supplicant"
INITSCRIPT_PARAMS = "start 91 S . stop 09 0 1 6 ."

do_install() {
    install -d ${D}${sbindir}
    install -d ${D}${libdir}
    install -d ${D}${bindir}
    install -d ${D}${sysconfdir}/init.d
    install -d ${D}/lib/optee_armtz

    install -m 0755 ${OPTEEDIR}/prebuilt/tee-supplicant ${D}${sbindir}/tee-supplicant
    install -m 0644 ${OPTEEDIR}/prebuilt/libteec.so.1.0.0 ${D}${libdir}/libteec.so.1.0.0
    ln -sf libteec.so.1.0.0 ${D}${libdir}/libteec.so.1

    install -m 0644 ${OPTEEDIR}/prebuilt/e8f3a1c2-4b5d-4f6e-9a7b-1c2d3e4f5a6b.ta \
        ${D}/lib/optee_armtz/
    install -m 0755 ${OPTEEDIR}/prebuilt/hello_ca ${D}${bindir}/hello_ca
    install -m 0755 ${OPTEEDIR}/init/tee-supplicant \
        ${D}${sysconfdir}/init.d/tee-supplicant

    # OP-TEE secure storage (and its TA storage lookup) uses /data/tee.
    # /data does not exist in the minimal rootfs; point it at the writable
    # userdata partition, which is mounted before tee-supplicant starts.
    ln -sfn /userdata ${D}/data
}

# 这些是仓库里的预编译输入文件；显式登记后，文件变化才会触发重打包。
do_install[file-checksums] += " \
    ${OPTEEDIR}/prebuilt/tee-supplicant:True \
    ${OPTEEDIR}/prebuilt/libteec.so.1.0.0:True \
    ${OPTEEDIR}/prebuilt/e8f3a1c2-4b5d-4f6e-9a7b-1c2d3e4f5a6b.ta:True \
    ${OPTEEDIR}/prebuilt/hello_ca:True \
    ${OPTEEDIR}/init/tee-supplicant:True \
"

FILES:${PN} += " \
    ${sbindir}/tee-supplicant \
    ${libdir}/libteec.so.1.0.0 \
    ${libdir}/libteec.so.1 \
    /lib/optee_armtz/e8f3a1c2-4b5d-4f6e-9a7b-1c2d3e4f5a6b.ta \
    ${bindir}/hello_ca \
    ${sysconfdir}/init.d/tee-supplicant \
    /data \
"
