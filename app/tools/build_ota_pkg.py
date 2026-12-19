#!/usr/bin/env python3
"""
build_ota_pkg.py —— 生成 OTA 升级包（含 RSA 签名）

包格式（与设备端 app/lib/ota/ota_pkg.h 严格对应）：
    ┌──────────────────────────────────────┐ 0
    │ 包头 208 字节                          │
    │   magic[8]    "RKOTA01\\0"             │
    │   version[16]                         │
    │   hw_type[16]                         │
    │   pkg_size    u32（不含签名区）         │
    │   item_count  u32                     │
    │   items[4] × 40                       │
    │     name[16] / offset u32 / size u32  │
    │     md5[16]                           │
    ├──────────────────────────────────────┤ 208
    │ 子镜像数据（uboot.img / boot.img /     │
    │            rootfs.img，按 items 顺序） │
    ├──────────────────────────────────────┤ body 结束
    │ sig_size u32 (= 256)                  │
    │ signature 256 字节（RSA-2048 SHA256）  │
    └──────────────────────────────────────┘

★★ 签名覆盖"包头 + 全部镜像数据"（即 body），**不只是镜像**。
   为什么：包头里有各镜像的 MD5。若只签镜像，攻击者可以改包头里的 MD5
   让它匹配篡改后的数据 —— MD5 校验就形同虚设。
   设备端 ota_verify.c 也是按这个范围验的，两侧必须一致。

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
    python3 build_ota_pkg.py --out pkg.bin \\
        --uboot out/Image/uboot.img \\
        --boot  out/Image/boot.img \\
        --rootfs out/Image/rootfs.img \\
        --version 1.0.2 --hw RV1126B \\
        --key app/lib/ota/keys/ota_private.pem

    # 不带 U-Boot（纯应用升级，设备端会跳过 uboot 阶段）
    python3 build_ota_pkg.py --out pkg.bin \\
        --boot b.img --rootfs r.img --version 1.0.2 --hw RV1126B \\
        --key app/lib/ota/keys/ota_private.pem

    # 不签名（仅开发调试；设备端会报"未签名"而拒绝）
    python3 build_ota_pkg.py --out pkg.bin --boot b.img --rootfs r.img --no-sign
"""

import argparse
import hashlib
import os
import struct
import sys

MAGIC = b'RKOTA01\0'
HDR_SIZE = 208
ITEM_SIZE = 40
NAME_LEN = 16
MAX_ITEMS = 4


def build_pkg(items, version, hw_type, out_path, priv_key, no_sign):
    """
    items: [(name, data_bytes), ...]
    """
    if not items:
        raise ValueError('至少需要一个子镜像')
    if len(items) > MAX_ITEMS:
        raise ValueError('子镜像最多 %d 个' % MAX_ITEMS)

    # ---- 布局：先算各镜像在包内的偏移 ----
    offset = HDR_SIZE
    entries = []
    for name, data in items:
        entries.append({
            'name': name,
            'offset': offset,
            'size': len(data),
            'md5': hashlib.md5(data).digest(),
        })
        offset += len(data)

    body_size = offset      # body = 包头 + 全部镜像数据

    # ---- 打包头 ----
    # ★ 格式串 "<8s16s16sII" = magic + version + hw_type + pkg_size + item_count
    #   → 8+16+16+4+4 = 48 字节，与设备端 ota_pkg_header_t 的前 48 字节一致。
    ver = version.encode()[:15]
    hw = hw_type.encode()[:15]

    hdr = struct.pack('<8s16s16sII',
                      MAGIC,
                      ver + b'\0' * (16 - len(ver)),
                      hw + b'\0' * (16 - len(hw)),
                      body_size,
                      len(entries))

    for e in entries:
        name = e['name'].encode()[:NAME_LEN]
        # ★ 名字是定长 16 字节，不足补 0
        #   ⚠️ 必须用 "<16sII16s" 而不是把 md5 塞进 format ——
        #      struct 会在 16s 之后**不加 padding**（因为用了 '<' 前缀），
        #      所以 16 + 4 + 4 + 16 = 40，与设备端 packed 结构完全一致。
        hdr += struct.pack('<16sII16s',
                           name + b'\0' * (NAME_LEN - len(name)),
                           e['offset'],
                           e['size'],
                           e['md5'])

    # ★★ 补零到固定的 MAX_ITEMS 个条目 —— 包头必须是【定长】208 字节。
    #
    #   为什么不能只写"实际条目数 × 40"：
    #   设备端的 ota_pkg_header_t 里 ast_items 是定长数组
    #   （4 × 40 = 160 字节），整个结构固定 208。
    #   若打包侧只写 2 个条目（48 + 80 = 128），
    #   设备端读 208 字节会**多读 80 字节的镜像数据**当条目，
    #   后面所有 offset/size 判断都基于错位的数据。
    #   （这个错我在写脚本时就犯了，靠下面那句 assert 当场抓住。）
    for _ in range(MAX_ITEMS - len(entries)):
        hdr += struct.pack('<16sII16s', b'\0' * NAME_LEN, 0, 0, b'\0' * 16)

    assert len(hdr) == HDR_SIZE, \
        '包头长度 %d != %d（与设备端不一致！）' % (len(hdr), HDR_SIZE)

    # ---- 写文件（先写 body，再决定是否追加签名）----
    with open(out_path, 'wb') as f:
        f.write(hdr)
        for _, data in items:
            f.write(data)

    if no_sign:
        print('  ⚠️ 未签名（设备端会以"格式错误"拒绝，仅开发调试用）')
        return body_size

    # ---- 签名 ----
    # ★★ 用 `openssl` 命令行而不是 Python 的 cryptography 库。
    #
    #   两个原因：
    #   ① 环境里的 cryptography 是 2.8（2019 年），
    #      `load_pem_private_key()` 需要显式传 backend 参数，
    #      新老版本 API 不一致 —— 为了兼容要写一堆版本判断。
    #   ② openssl CLI 是构建设备端固件的必需工具（生成密钥对就用它），
    #      所以**一定存在**，不引入额外 Python 依赖。
    #
    #   ★ 但必须让 openssl 对"body"（不是整个文件）签名 ——
    #     做法：先把 body 写到临时文件，对临时文件签名。
    import subprocess
    import tempfile

    with open(out_path, 'rb') as f:
        body = f.read()
    assert len(body) == body_size, 'body 长度不符'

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

    # 追加 [sig_size u32 小端][signature]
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
    ap.add_argument('--key', default=None, help='RSA 私钥（PEM）')
    ap.add_argument('--no-sign', action='store_true',
                    help='不签名（仅开发调试）')
    args = ap.parse_args()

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
                          args.key, args.no_sign)

    total = os.path.getsize(args.out)
    print('  body   = %d 字节' % body_size)
    print('  总计   = %d 字节（%.1f MB）' % (total, total / 1024 / 1024))
    return 0


if __name__ == '__main__':
    sys.exit(main())
