#!/bin/sh
# ==============================================================================
# gen_ota_dev_key.sh —— 生成开发阶段的 OTA 设备解密密钥对
# ==============================================================================
#
# 用途：
#   · ota_device_public.pem  → 打包机使用，放发布签名私钥同目录，
#                               build_ota_pkg.py / build_ota_diff.py 默认读取；
#   · ota_device_private.pem → 设备使用，放 /userdata/ota/device_private.pem。
#
# ★ 开发阶段方案：私钥是普通 PEM 文件，root 可读即可被 root 读取，
#   不具备 OTP/TEE 的硬件级防护。正式产品应改为每设备唯一密钥并放入
#   OTP/安全存储或 OP-TEE。
#
# ★ 与 OTA 发布签名私钥不得复用同一把密钥：
#   - 发布签名私钥只在打包机/HSM，负责"谁能发布固件"；
#   - 设备解密私钥只在设备，负责"哪台设备能解开 DEK"。
#
# 用法：
#   sh tools/gen_ota_dev_key.sh
#   sh tools/gen_ota_dev_key.sh /path/to/keys
# ==============================================================================

set -eu

OUT_DIR="${1:-$(cd "$(dirname "$0")/.." && pwd)/lib/ota/keys}"
PRIV="$OUT_DIR/ota_device_private.pem"
PUB="$OUT_DIR/ota_device_public.pem"

mkdir -p "$OUT_DIR"

if [ -e "$PRIV" ] || [ -e "$PUB" ]; then
    echo "!! 设备密钥已存在：$PRIV / $PUB"
    echo "   拒绝覆盖；请先备份并确认旧设备是否还需要它。"
    exit 1
fi

echo "[1/2] 生成 RSA-3072 设备密钥（不设口令，开发阶段使用）"
openssl genrsa -out "$PRIV" 3072 2>/dev/null
chmod 600 "$PRIV"

echo "[2/2] 导出设备公钥"
openssl rsa -in "$PRIV" -pubout -out "$PUB" 2>/dev/null
chmod 644 "$PUB"

FINGERPRINT=$(openssl rsa -in "$PRIV" -pubout -outform DER 2>/dev/null \
              | openssl dgst -sha256 | sed 's/^.*= //')

echo ""
echo "  设备私钥（★ 不进 git）: $PRIV"
echo "  设备公钥（打包用）    : $PUB"
echo "  公钥指纹              : SHA256:$FINGERPRINT"
echo ""
echo "  部署到开发板："
echo "    adb shell mkdir -p /userdata/ota"
echo "    adb push \"$PRIV\" /userdata/ota/device_private.pem"
echo "    adb shell chmod 600 /userdata/ota/device_private.pem"
echo ""
echo "  之后打包脚本会自动使用与发布私钥同目录的 ota_device_public.pem。"
