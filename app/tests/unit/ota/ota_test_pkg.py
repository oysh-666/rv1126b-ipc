#!/usr/bin/env python3
"""单测用打包脚本：调用生产加密模块生成未签名的 RKOTA02 body。

参数：
    ota_test_pkg.py <out> <version> <hw> <device_pubkey> item:path[:md5hex]...
"""

import os
import sys

_HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.normpath(
    os.path.join(_HERE, "..", "..", "..", "tools")))

import ota_pkg_format  # noqa: E402  (需先把 app/tools 加进 sys.path)


def main(argv):
    if len(argv) < 6:
        print(__doc__, file=sys.stderr)
        return 2

    out_path, version, hw_type, pubkey_path = argv[1:5]
    items = []
    for spec in argv[5:]:
        parts = spec.split(":")
        if len(parts) not in (2, 3) or not parts[0] or not parts[1]:
            print("错误：条目参数格式应为 name:path[:md5hex]：%s" % spec,
                  file=sys.stderr)
            return 2
        with open(parts[1], "rb") as f:
            data = f.read()
        md5 = bytes.fromhex(parts[2]) if len(parts) == 3 else None
        items.append((parts[0], data, md5))

    try:
        body = ota_pkg_format.build_encrypted_body(
            items, version, hw_type, pubkey_path)
    except Exception as exc:  # noqa: BLE001 - 测试工具，打印任何错误
        print("错误：%s" % exc, file=sys.stderr)
        return 1

    with open(out_path, "wb") as f:
        f.write(body)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
