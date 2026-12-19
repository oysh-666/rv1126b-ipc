#!/usr/bin/env python3
"""build_ota_diff.py —— 生成 OTA 差分包（AES-256-GCM 加密 + bsdiff + RSA 签名）

★★ 与全量包的关键差异：条目内容不是"镜像"而是"bsdiff 补丁"，
   且条目的 md5 字段含义是 **"还原后【新镜像】应有的 MD5"**，
   不是"补丁内容的 MD5"。

   为什么：设备端还原完必须有个"验收标准"来确认 base 用对了。
   bsdiff 算法本身不校验 base —— 用错 base 会静默产出错误结果。
   所以把"期望的新镜像 MD5"放进包头，设备还原后比对。
   设备端提取补丁必须用 ota_pkg_extract_raw（不做补丁 MD5 比对）；
   补丁内容的完整性由 AES-GCM tag + 外层 RSA 签名保证。

包格式（与全量包完全相同，见 app/lib/ota/ota_pkg.h）：
    ┌──────────────────────────┐
    │ 包头 208B（RKOTA02）       │
    ├──────────────────────────┤
    │ 加密扩展 532B              │
    ├──────────────────────────┤
    │ uboot_diff / boot_diff /  │
    │ rootfs_diff 的加密补丁     │
    ├──────────────────────────┤
    │ sig_size u32 + 签名 256B   │
    └──────────────────────────┘

★★ 加密：与全量包一致，每包随机 DEK，64KiB 分块 AES-256-GCM，
   DEK 用设备 RSA 公钥 OAEP-SHA256 包装。设备先验签、再解密。

★★ U-Boot 必须包含在每次升级里（差分包也不例外）原因：
   设备的 SPL 从 `uboot_<槽>` 读 U-Boot。若某次升级只更新了
   boot/rootfs 而没更新 U-Boot，切槽后启动的是【旧 U-Boot + 新 rootfs】。
   这通常能启动，于是**失败是静默的** —— 用户以为升级成功，
   实际 U-Boot 的改动全部丢失，现场只能靠 `strings uboot.img` 找版本号。

   ⚠️ 曾经的错误设计：只在"U-Boot 有变化"时才把它放进包。
      那样 U-Boot 一旦落后就**永远追不回来**（后续版本都判为"无变化"
      是相对服务端上一版而言，不是相对设备实际状态）。
      设备端不知道自己的 U-Boot 是哪个版本，无法参与判断。

   ★ 成本可接受：U-Boot 未变化时 bsdiff 只产出约 140 字节的补丁
     （实测：4MB 相同文件的补丁 = 140 字节），
     即使每次带上也几乎不增加下载量。

用法:
    python3 build_ota_diff.py <base_uboot> <base_boot> <base_rootfs> \
                              <new_uboot>  <new_boot>  <new_rootfs> \
                              <from_ver> <to_ver> <out_pkg> [私钥] [设备加密公钥]

    # 设备加密公钥省略时，默认取私钥同目录的 ota_device_public.pem。
    # 两者都由 app/tools/gen_ota_dev_key.sh 生成；设备私钥不进 git。

    # 例：
    python3 app/tools/build_ota_diff.py \
        versions/1.0.1/uboot.img  versions/1.0.1/boot.img  versions/1.0.1/rootfs.img \
        out/Image/uboot.img       out/Image/boot.img      out/Image/rootfs.img \
        1.0.1 1.0.2 /tmp/diff_1.0.1_to_1.0.2.bin \
        app/lib/ota/keys/ota_private.pem \
        app/lib/ota/keys/ota_device_public.pem
"""

import hashlib
import os
import struct
import subprocess
import sys
import tempfile

import ota_pkg_format

def md5_digest(data):
    return hashlib.md5(data).digest()


def bsdiff_file(base_path, new_path):
    """跑系统 bsdiff，返回补丁二进制

    ★ 用系统 bsdiff 而不是 Python 实现：bsdiff 算法有多个变体
      （原版/bsdiff4/xdelta），补丁格式必须与设备端 bspatch.h
      描述的 BSDIFF40 严格一致。
      用 Debian 包里的 `bsdiff` 命令是原版 Colin Percival 算法，
      与设备端 bspatch.c 匹配。
    """
    with tempfile.NamedTemporaryFile(delete=False) as tf:
        out = tf.name
    try:
        r = subprocess.run(["bsdiff", base_path, new_path, out],
                           capture_output=True)
        if r.returncode != 0:
            raise RuntimeError("bsdiff failed: %s"
                               % r.stderr.decode(errors="replace"))
        with open(out, "rb") as f:
            return f.read()
    finally:
        try:
            os.unlink(out)
        except OSError:
            pass


def sign_body(body, key_path):
    """对 body 做 RSA-2048 SHA256 签名（用 openssl CLI）

    ★ 与 build_ota_pkg.py 保持一致：用 openssl CLI 而不是 Python
      cryptography（后者在环境里是 2.8，API 与新版不兼容）。
    """
    with tempfile.NamedTemporaryFile(delete=False) as tf:
        tf.write(body)
        body_f = tf.name
    sig_f = body_f + ".sig"
    try:
        subprocess.run(["openssl", "dgst", "-sha256", "-sign", key_path,
                        "-out", sig_f, body_f],
                       check=True, stderr=subprocess.PIPE)
        with open(sig_f, "rb") as f:
            sig = f.read()
    finally:
        for p in (body_f, sig_f):
            try:
                os.unlink(p)
            except OSError:
                pass

    if len(sig) != 256:
        raise ValueError("签名长度 %d != 256（不是 RSA-2048？）" % len(sig))

    return sig


def build(base_uboot, base_boot, base_rootfs,
      new_uboot, new_boot, new_rootfs,
      from_ver, to_ver, out_path, key_path, enc_key_path):
    print("差分包 %s → %s" % (from_ver, to_ver))

    # ---- ① 生成三个补丁 ----
    # ★ U-Boot 放最前，与设备端的写入顺序一致（便于日志对照）。
    print("  bsdiff uboot  ...")
    uboot_diff = bsdiff_file(base_uboot, new_uboot)

    print("  bsdiff boot   ...")
    boot_diff = bsdiff_file(base_boot, new_boot)

    print("  bsdiff rootfs ...")
    rootfs_diff = bsdiff_file(base_rootfs, new_rootfs)

    # ---- ② 计算"还原后新镜像"的 MD5（设备端验收标准）----
    with open(new_uboot, "rb") as f:
        new_uboot_data = f.read()
    with open(new_boot, "rb") as f:
        new_boot_data = f.read()
    with open(new_rootfs, "rb") as f:
        new_rootfs_data = f.read()

    items = [
        # ★ md5 字段 = 【还原后新镜像】的 md5，不是补丁的 md5！
        ("uboot_diff", uboot_diff, md5_digest(new_uboot_data)),
        ("boot_diff", boot_diff, md5_digest(new_boot_data)),
        ("rootfs_diff", rootfs_diff, md5_digest(new_rootfs_data)),
    ]

    # ---- ③ 生成与全量包相同的加密 body ----
    body = ota_pkg_format.build_encrypted_body(
        items, to_ver, "RV1126B", enc_key_path)
    body_size = len(body)

    # ---- ④ 签名并写出 ----
    with open(out_path, "wb") as f:
        f.write(body)
        if key_path:
            sig = sign_body(body, key_path)
            f.write(struct.pack("<I", len(sig)))
            f.write(sig)

    for name, data, expect_md5 in items:
        print("  %-12s 补丁 %8d 字节  →  期望新镜像 md5=%s"
              % (name, len(data), expect_md5.hex()[:16]))

    total = os.path.getsize(out_path)
    print("  body = %d / 总计 = %d 字节 (%.2f MB)"
          % (body_size, total, total / 1024 / 1024))
    print("  加密: AES-256-GCM（64KiB 分块），DEK RSA-OAEP-SHA256 包装")

    # ---- ⑤ 报告"省了多少"（差分升级的价值证明）----
    full_size = (len(new_uboot_data) + len(new_boot_data)
                 + len(new_rootfs_data))
    print("  ★ 全量需下载 %d 字节 (%.2f MB)，差分只需 %d 字节 → 省 %.1f%%"
          % (full_size, full_size / 1024 / 1024, total,
             100.0 * (1 - total / (full_size + body_size)) if full_size
             else 0))

    return 0


def main():
    if len(sys.argv) < 10:
        print(__doc__)
        return 2

    base_uboot, base_boot, base_rootfs = sys.argv[1], sys.argv[2], sys.argv[3]
    new_uboot, new_boot, new_rootfs = sys.argv[4], sys.argv[5], sys.argv[6]
    from_ver, to_ver = sys.argv[7], sys.argv[8]
    out_path = sys.argv[9]
    key_path = sys.argv[10] if len(sys.argv) > 10 else None
    enc_key_path = sys.argv[11] if len(sys.argv) > 11 else None
    if not enc_key_path:
        enc_key_path = ota_pkg_format.default_device_pubkey_path(key_path)
    if not os.path.isfile(enc_key_path):
        print("错误：找不到设备加密公钥 %s" % enc_key_path, file=sys.stderr)
        print("      请先运行 sh tools/gen_ota_dev_key.sh，或把公钥路径"
              "作为第 11 个参数传入", file=sys.stderr)
        return 1

    for p in (base_uboot, base_boot, base_rootfs,
              new_uboot, new_boot, new_rootfs):
        if not os.path.isfile(p):
            print("错误：找不到 %s" % p, file=sys.stderr)
            return 1

    if not key_path or not os.path.isfile(key_path):
        print("⚠️ 未提供有效私钥 → 生成【未签名】差分包", file=sys.stderr)
        print("   设备端会以'格式错误'拒绝，仅用于调试。", file=sys.stderr)
        key_path = None

    try:
        return build(base_uboot, base_boot, base_rootfs,
                     new_uboot, new_boot, new_rootfs,
                     from_ver, to_ver, out_path, key_path, enc_key_path)
    except Exception as e:      # noqa: BLE001 - CLI 工具，打印任何错误
        print("错误：%s" % e, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
