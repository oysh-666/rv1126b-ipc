#!/bin/sh
# ==============================================================================
# gen_ota_keys.sh —— 生成 OTA 签名密钥对 + 嵌入设备端的公钥头文件
# ==============================================================================
#
# ★★ 为什么必须重新生成，不能沿用旧项目的密钥
#
#   旧项目的 `tools/keys/ota_private.pem` **已经进了 git 历史**
#   （commit 84da97e），且 `openssl rsa -check` 确认是真实有效的私钥。
#   那意味着任何拿到那份仓库的人都能签发"设备会接受的固件"
#   —— 验签机制形同虚设。
#
#   → 新项目必须用全新密钥对，且私钥**永不进仓库**。
#
# ★★ 私钥保管纪律
#   · `ota_private.pem` 只放在打包机上，**加进 .gitignore**
#   · 生产环境应放在 HSM（硬件安全模块）或至少加密存储
#   · 私钥丢了 = 无法再给已出厂设备发布固件（设备只认这个公钥）
#     所以私钥必须异地备份；若真丢了只能靠"出个中间固件换公钥"救
#
# 用法：
#   sh tools/gen_ota_keys.sh             # 在 app/lib/ota/keys/ 下生成
#   sh tools/gen_ota_keys.sh /tmp/xx     # 指定输出目录（测试用）
# ==============================================================================

set -eu

OUT_DIR="${1:-$(cd "$(dirname "$0")/.." && pwd)/lib/ota/keys}"

mkdir -p "$OUT_DIR"

PRIV="$OUT_DIR/ota_private.pem"
PUB_DER="$OUT_DIR/ota_public.der"
PUB_PEM="$OUT_DIR/ota_public.pem"
HDR="$OUT_DIR/ota_public_key.h"
HDR_TMP_BODY="$OUT_DIR/.ota_key_body.tmp"

if [ -f "$PRIV" ]; then
    echo "!! $PRIV 已存在 —— 拒绝覆盖（覆盖会让已出厂设备无法再升级）"
    echo "   若确实要换密钥，请先手动删除并确认后果。"
    exit 1
fi

echo "[1/4] 生成 RSA-2048 私钥（no passphrase —— 设备端不需要私钥，"
echo "      这里不带口令是为了打包脚本能非交互运行；生产环境应改为带口令 + HSM）"
openssl genrsa -out "$PRIV" 2048 2>/dev/null
chmod 600 "$PRIV"

echo "[2/4] 导出公钥（DER / SubjectPublicKeyInfo —— 设备端用 d2i_PUBKEY 解析）"
openssl rsa -in "$PRIV" -pubout -outform DER -out "$PUB_DER" 2>/dev/null
openssl rsa -in "$PRIV" -pubout -out "$PUB_PEM" 2>/dev/null

echo "[3/4] 生成 C 头文件（公钥字节数组 + 长度 + SHA256 指纹）"
# ★ 公钥指纹：把公钥的 SHA256 打出来，便于"确认设备里的公钥
#   与打包机上的一致"。换密钥时靠它一眼比对，不用逐字节 diff。
FINGERPRINT=$(openssl rsa -in "$PRIV" -pubout -outform DER 2>/dev/null \
              | openssl dgst -sha256 | sed 's/^.*= //')

DER_LEN=$(wc -c < "$PUB_DER")

# ★★ 用 python3 生成字节数组，而不是 `xxd -i | sed`。
#
#   为什么换掉 xxd+sed（这是我实际踩到的坑）：
#   `xxd -i` 的输出结构是
#       第 1 行   : unsigned char name[] = {
#       第 2..N 行 : 数据
#       第 N+1 行 : };
#       第 N+2 行 : unsigned int name_len = N;
#   我一开始用 `sed '1d' | sed '$d'` 想掐掉首尾，结果**又少了一行数据**
#   —— 生成的数组比真实 DER 短，而且长度字段仍写着 294。
#   这种"数组长度与声明长度不符"的 bug 在设备上表现为
#   "公钥解析失败 → 所有 OTA 验签失败"，且极难看出是构建脚本的问题。
#
#   → 改用 python 精确生成，并在最后【回读验证】字节数与内容。
python3 - "$PUB_DER" >> "$HDR_TMP_BODY" <<'PYEOF'
import sys
data = open(sys.argv[1], 'rb').read()
print("static const unsigned char gau8_ota_public_key_der[] = {")
for i in range(0, len(data), 12):
    chunk = data[i:i+12]
    print("    " + " ".join("0x%02x," % b for b in chunk))
print("};")
print()
print("static const unsigned int gu32_ota_public_key_der_len = %d;" % len(data))
PYEOF

{
    echo "/*"
    echo " * ota_public_key.h —— OTA 验签公钥（由 tools/gen_ota_keys.sh 自动生成）"
    echo " *"
    echo " * ★★ 这是【公钥】，泄漏无害（它只能验证签名，不能签发）。"
    echo " *    私钥 ota_private.pem 必须在打包机/HSM 上，绝不能进仓库。"
    echo " *"
    echo " * 生成时间 : $(date '+%Y-%m-%d %H:%M:%S')"
    echo " * 公钥指纹 : SHA256:$FINGERPRINT"
    echo " *"
    echo " * 换密钥时的操作："
    echo " *   ① 重新跑 tools/gen_ota_keys.sh 生成新头文件"
    echo " *   ② 比较本文件的指纹与打包机上的 ota_private.pem 是否对应"
    echo " *      （命令：openssl rsa -in ota_private.pem -pubout -outform DER | openssl dgst -sha256）"
    echo " *   ③ 重新构造固件后，还需给已出厂设备发一个带新公钥的中间固件"
    echo " *      —— 否则它们会拒绝后续所有固件（因为只认旧公钥）"
    echo " */"
    echo ""
    echo "#ifndef OTA_PUBLIC_KEY_H_"
    echo "#define OTA_PUBLIC_KEY_H_"
    echo ""
    echo "/* RSA-2048 SubjectPublicKeyInfo (DER)，$DER_LEN 字节 */"
    cat "$HDR_TMP_BODY"
    echo ""
    echo "/* 公钥指纹（便于日志比对）*/"
    echo "#define OTA_PUBLIC_KEY_FINGERPRINT \\"
    echo "    \"$FINGERPRINT\""
    echo ""
    echo "#endif /* OTA_PUBLIC_KEY_H_ */"
} > "$HDR"

rm -f "$HDR_TMP_BODY"

# ★★ 自验证：从生成的头文件里把字节数组解出来，与原 DER 逐字节比对。
#    脚本自己验自己的产物 —— 因为"构建脚本静默产出坏文件"
#    在设备上只会表现为"所有 OTA 都失败"，排查成本极高。
GEN_LEN=$(sed -n 's/^static const unsigned int gu32_ota_public_key_der_len = \([0-9]*\);/\1/p' "$HDR")
if [ "$GEN_LEN" != "$DER_LEN" ]; then
    echo "!! 头文件里的长度 $GEN_LEN != DER 实际长度 $DER_LEN —— 生成失败"
    exit 1
fi

sed -n '/^static const unsigned char gau8_ota_public_key_der\[\] = {/,/^};/p' "$HDR" \
    | sed '1d;$d' | tr -d ' \n' | tr -d ',' | xxd -r -p > "$HDR.verify" 2>/dev/null

if ! cmp -s "$PUB_DER" "$HDR.verify"; then
    echo "!! 头文件里的字节数组与原 DER 不一致 —— 生成失败"
    rm -f "$HDR.verify"
    exit 1
fi
rm -f "$HDR.verify"
echo "      ✓ 自验证通过：头文件字节数组与原 DER 逐字节一致（$DER_LEN 字节）"

echo "[4/4] 完成"
echo ""
echo "  私钥（★ 绝不进仓库）: $PRIV"
echo "  公钥 DER             : $PUB_DER ($(wc -c < "$PUB_DER") 字节)"
echo "  公钥 PEM             : $PUB_PEM"
echo "  设备端头文件         : $HDR"
echo "  公钥指纹             : SHA256:$FINGERPRINT"
