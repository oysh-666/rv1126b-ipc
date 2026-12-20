#!/bin/sh
#
# Rebuild the OP-TEE hello test TA/CA and refresh the prebuilt artifacts used
# by the Yocto optee-test recipe. The TA is signed with the SDK's test OEM key.
#
set -e

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
SDK_DIR=${SDK_DIR:-/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk}
CA_TOOLCHAIN=${CA_TOOLCHAIN:-$SDK_DIR/buildroot/output/alientek_rv1126b/host/bin/aarch64-buildroot-linux-gnu-}
TA_TOOLCHAIN=${TA_TOOLCHAIN:-$SDK_DIR/prebuilts/gcc/linux-x86/arm/gcc-arm-10.3-2021.07-x86_64-arm-none-linux-gnueabihf/bin/arm-none-linux-gnueabihf-}
TA_KIT=${TA_KIT:-$SDK_DIR/external/security/rk_tee_user/v2/export-ta_arm32}
OPTEECLIENT=${OPTEECLIENT:-$SDK_DIR/external/security/rk_tee_user/v2/client_export}
LIBTEEC_DIR=${LIBTEEC_DIR:-$SDK_DIR/external/security/bin/optee_v2/lib/arm64}
OUT=${OUT:-$SCRIPT_DIR/out}

if ! python3 -c 'from Crypto.Signature import pss' >/dev/null 2>&1; then
    echo "Missing Python Crypto module (pycryptodome) required by the TA signer." >&2
    echo "Install it and, if installed to a custom directory, export PYTHONPATH." >&2
    exit 1
fi

mkdir -p "$OUT/ta"

make -C "$SCRIPT_DIR/ta/hello" \
    O="$OUT/ta" \
    CROSS_COMPILE="$TA_TOOLCHAIN" \
    TA_DEV_KIT_DIR="$TA_KIT" \
    -j"$(nproc)"

"${CA_TOOLCHAIN}gcc" -O2 -Wall -Wextra -Werror \
    -I"$OPTEECLIENT/public" \
    -I"$SCRIPT_DIR/ta/hello/include" \
    -L"$LIBTEEC_DIR" \
    -o "$OUT/hello_ca" \
    "$SCRIPT_DIR/ca/hello/hello_ca.c" \
    -lteec -lpthread

install -m 0644 "$OUT/ta/e8f3a1c2-4b5d-4f6e-9a7b-1c2d3e4f5a6b.ta" \
    "$SCRIPT_DIR/prebuilt/"
install -m 0755 "$OUT/hello_ca" "$SCRIPT_DIR/prebuilt/hello_ca"
install -m 0755 "$LIBTEEC_DIR/tee-supplicant" "$SCRIPT_DIR/prebuilt/tee-supplicant"
install -m 0644 "$LIBTEEC_DIR/libteec.so.1.0.0" \
    "$SCRIPT_DIR/prebuilt/libteec.so.1.0.0"

echo "OP-TEE test TA/CA refreshed in $SCRIPT_DIR/prebuilt"
