#!/usr/bin/env python3
"""build_ota_pkg.py —— 生成 OTA 升级包（AES-256-GCM 加密 + RSA 签名）

包格式（与设备端 app/lib/ota/ota_pkg.h 严格对应）：
    ┌──────────────────────────────────────┐ 0
    │ 包头 208 字节                          │
    │   magic[8]    "RKOTA02\0"             │
    │   version[16]                         │
    │   hw_type[16]                         │
    │   pkg_size    u32（body 长度，不含签名）│
    │   item_count  u32                     │
    │   items[4] × 40                       │
    │     name[16] / offset(密文) / size(明文)│
    │     md5[16]（明文镜像 MD5）             │
    ├──────────────────────────────────────┤ 208
    │ 加密扩展 532 字节                      │
    │   alg / chunk_size / salt / wrapped   │
    ├──────────────────────────────────────┤
    │ 分块密文（64KiB/块，ciphertext+tag）   │
    ├──────────────────────────────────────┤ body 结束
    │ sig_size u32 (= 256)                  │
    │ signature 256 字节（RSA-2048 SHA256）  │
    └──────────────────────────────────────┘

★★ 加密：每包随机 256-bit DEK，用设备 RSA 公钥做 OAEP-SHA256 包装；
   每个镜像按 64KiB 分块做 AES-256-GCM。nonce/AAD 与设备端 ota_pkg.c
   逐项一致。设备端必须先验签、再解密。

★★ 签名覆盖"包头 + 加密扩展 + 全部密文"（整个 body），**不只是密文**。
   为什么：包头里有各镜像的 MD5。若只签密文，攻击者可以改包头里的
   MD5 去匹配篡改后的数据 —— 校验层就会被误导。
   设备端 ota_verify.c 也是按这个范围验的，两侧必须一致。

★★ 设备解密密钥（开发阶段文件方案）：
   · 设备公钥由 `sh tools/gen_ota_dev_key.sh` 生成，默认放在发布签名
     私钥同目录（ota_device_public.pem）；
   · 私钥文件不进 git，需要部署到设备 /userdata/ota/device_private.pem；
   · 正式产品应把私钥迁到 OTP/TEE/安全存储，开发阶段不要复用发布签名私钥。

★★ 三个子镜像，其中 U-Boot 是**可选**的：

   ┌────────────┬──────────┬──────────────────────────────────────┐
   │ 子镜像名   │ 必需？   │ 说明                                 │
   ├────────────┼──────────┼──────────────────────────────────────┤
   │ uboot      │ 可选     │ 不带则本次不升级 U-Boot              │
   │ boot       │ 必需     │ 缺了设备端报 ERR_WRITE（包不完整）   │
   │ rootfs     │ 必需     │ 同上                                 │
   └────────────┴──────────┴──────────────────────────────────────┘

   设备端 ota_agent.c 的写入顺序是 uboot → boot → rootfs，
   本脚本的条目顺序与之一致（便于日志对照）。

   ⚠️ U-Boot 一旦落后就**很难追回来**：设备端不知道自己装的是哪个
      版本的 U-Boot，无法参与"要不要升"的判断。所以每次发布都带上
      uboot.img 是更安全的做法 —— 它没变化时补丁/包体几乎不增大
      （全量包只多 4MB，差分包只多约 140 字节）。

用法:
    # 带 U-Boot（推荐）
    python3 build_ota_pkg.py --out pkg.bin \
        --uboot out/Image/uboot.img \
        --boot  out/Image/boot.img \
        --rootfs out/Image/rootfs.img \
        --version 1.0.2 --hw RV1126B \
        --key app/lib/ota/keys/ota_private.pem \
        --enc-key app/lib/ota/keys/ota_device_public.pem

    # 不带 U-Boot（纯应用升级，设备端会跳过 uboot 阶段）
    python3 build_ota_pkg.py --out pkg.bin \
        --boot b.img --rootfs r.img --version 1.0.2 --hw RV1126B \
        --key app/lib/ota/keys/ota_private.pem

    # 不传 --enc-key 时，默认使用发布签名私钥同目录的
    # ota_device_public.pem。

    # 不签名（仅开发调试；设备端会报"未签名"而拒绝）
    python3 build_ota_pkg.py --out pkg.bin --boot b.img --rootfs r.img \
        --no-sign
"""

import argparse
import hashlib
import os
import struct
import sys

import ota_pkg_format


def build_pkg(items, version, hw_type, out_path, priv_key, no_sign,
              enc_key_path):
    """生成加密包 body 并处理签名。

    items: [(name, data_bytes), ...]
    """
    body = ota_pkg_format.build_encrypted_body(
        [(name, data, None) for name, data in items],
        version, hw_type, enc_key_path)
    body_size = len(body)

    with open(out_path, 'wb') as f:
        f.write(body)

    print('  加密: AES-256-GCM（64KiB 分块），DEK RSA-OAEP-SHA256 包装')

    if no_sign:
        print('  ⚠️ 未签名（设备端会以"格式错误"拒绝，仅开发调试用）')
        return body_size

    # 签名仍使用 openssl CLI：它是打包机的必需依赖，也避免宿主 Python
    # cryptography 版本差异影响签名接口。
    import subprocess
    import tempfile

    with tempfile.NamedTemporaryFile(delete=False) as tf:
        tf.write(body)
        body_tmp = tf.name
    sig_tmp = body_tmp + '.sig'

    try:
        subprocess.run(
            ['openssl', 'dgst', '-sha256', '-sign', priv_key,
             '-out', sig_tmp, body_tmp],
            check=True, stderr=subprocess.PIPE)
        with open(sig_tmp, 'rb') as f:
            sig = f.read()
    finally:
        for p in (body_tmp, sig_tmp):
            try:
                os.unlink(p)
            except OSError:
                pass

    if len(sig) != 256:
        raise ValueError('签名长度 %d != 256（密钥不是 RSA-2048？）' % len(sig))

    with open(out_path, 'ab') as f:
        f.write(struct.pack('<I', len(sig)))
        f.write(sig)

    print('  签名: %d 字节（RSA-2048 SHA256，PKCS#1 v1.5）' % len(sig))
    return body_size


def warn_if_stale(src_paths, out_path):
    """
    ★★ 提醒"包内容可能不是最新固件"—— 这是我实际犯过的错。

    背景（真实事故）：
        21:39 造 OTA 包（用当时的 rootfs.img，14.6MB，无 cam-app）
        21:55 build-update-img.sh 重新生成 rootfs.img（16.9MB，含 cam-app）
        然后烧录 → 两个槽都是新镜像
        再用 21:39 的旧包升级 → 把旧 rootfs 写进 rootfs_b
        → 重启后那个槽跑的是旧镜像，/usr/bin/ota_main 不存在

    根因：**OTA 包与烧录的固件不同源**。
    正确顺序是「先打包固件，再用同一批镜像造 OTA 包」。

    这里做的是"事后提醒"而不是"自动修正"：
    我们不知道调用方想不想用旧镜像（调试时可能故意如此），
    所以只把时间戳差异摆出来，让决定权留给人。
    """
    if not os.path.exists(out_path):
        return

    pkg_mtime = os.path.getmtime(out_path)

    for p in src_paths:
        if not os.path.exists(p):
            continue
        if os.path.getmtime(p) > pkg_mtime:
            print('')
            print('  ⚠️⚠️ 注意：%s' % p)
            print('        比已有包 %s 更新' % out_path)
            print('        → 说明固件在这之后重新打包过。')
            print('        → ★ 若那个包已用于升级，设备上会是**旧镜像**！')
            print('        → 正确顺序：先 ./scripts/build-update-img.sh，')
            print('          再用 out/Image/ 里的镜像造 OTA 包。')
            print('')


def main():
    ap = argparse.ArgumentParser(description='生成 OTA 升级包')
    ap.add_argument('--out', required=True, help='输出包路径')
    ap.add_argument('--uboot', help='uboot.img 路径（可选；不带则本次不升级 U-Boot）')
    ap.add_argument('--boot', help='boot.img 路径')
    ap.add_argument('--rootfs', help='rootfs.img 路径')
    ap.add_argument('--version', default='1.0.0', help='版本号字符串')
    ap.add_argument('--hw', default='RV1126B', help='硬件型号（设备端会校验）')
    ap.add_argument('--key', default=None, help='RSA 签名私钥（PEM）')
    ap.add_argument('--enc-key', default=None,
                    help='设备加密公钥（PEM/DER）；默认取签名私钥同目录的 '
                         'ota_device_public.pem')
    ap.add_argument('--no-sign', action='store_true',
                    help='不签名（仅开发调试）')
    args = ap.parse_args()

    enc_key = args.enc_key
    if not enc_key:
        enc_key = ota_pkg_format.default_device_pubkey_path(args.key)
    if not os.path.isfile(enc_key):
        print('错误：找不到设备加密公钥 %s' % enc_key, file=sys.stderr)
        print('      请先运行 sh tools/gen_ota_dev_key.sh，或传入 --enc-key',
              file=sys.stderr)
        return 1

    # ★ 先检查"是不是用了过期的源镜像"（见函数注释里的事故描述）
    warn_if_stale([x for x in (args.uboot, args.boot, args.rootfs) if x], args.out)

    items = []
    # ★ 顺序：uboot 放最前，与设备端的写入顺序一致（便于日志对照）。
    #   设备端是按名字查条目、不依赖顺序，所以这只是可读性考虑。
    # 注意 uboot + boot + rootfs = 3，不超过 MAX_ITEMS(4)。
    if args.uboot:
        with open(args.uboot, 'rb') as f:
            items.append(('uboot', f.read()))
    if args.boot:
        with open(args.boot, 'rb') as f:
            items.append(('boot', f.read()))
    if args.rootfs:
        with open(args.rootfs, 'rb') as f:
            items.append(('rootfs', f.read()))

    if not items:
        print('错误：至少要给 --uboot / --boot / --rootfs 中的一个',
              file=sys.stderr)
        return 1

    print('打包 %s' % args.out)
    for name, data in items:
        print('  %-8s %10d 字节  md5=%s'
              % (name, len(data), hashlib.md5(data).hexdigest()[:16]))

    body_size = build_pkg(items, args.version, args.hw, args.out,
                          args.key, args.no_sign, enc_key)

    total = os.path.getsize(args.out)
    print('  body   = %d 字节' % body_size)
    print('  总计   = %d 字节（%.1f MB）' % (total, total / 1024 / 1024))
    return 0


if __name__ == '__main__':
    sys.exit(main())
