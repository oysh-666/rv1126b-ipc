#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gen_dtls_cert.py —— 生成 DTLS 用自签证书，可指定任意有效期

为什么需要这个脚本：
  · OpenSSL 1.1.1f（Ubuntu 20.04）不支持 -not_before/-not_after
    （那是 3.x 才有的），写不出"已过期"的证书
  · cryptography 库可以精确控制每一个字段

用途：风险 #1 受控实验 —— 验证 Chrome 是否校验证书有效期

用法：
  # ① 尚未生效（模拟"板子时钟停在过去"）
  python3 gen_dtls_cert.py --out /tmp/dtls-future \
      --not-before "2030-01-01" --not-after "2040-01-01"

  # ② 已过期
  python3 gen_dtls_cert.py --out /tmp/dtls-expired \
      --not-before "2019-01-01" --not-after "2020-01-01"

  # ③ 正常（默认 2000-2100，覆盖板子 2021 年时钟的情况）
  python3 gen_dtls_cert.py --out /tmp/dtls-normal

生成两个文件：
  <out>.crt   PEM 证书
  <out>.key   PEM 私钥（PKCS#8，无密码）

同时打印 SDP 里要用的 a=fingerprint 值。
"""

import argparse
import datetime
import ipaddress
import os
import sys

try:
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import rsa
    from cryptography.x509.oid import NameOID
except ImportError:
    print("缺少 cryptography 库。安装：", file=sys.stderr)
    print("    pip3 install --user cryptography", file=sys.stderr)
    sys.exit(1)


def _gen_rsa_key(bits):
    """
    生成 RSA 私钥，兼容 cryptography < 3.0（需要显式 backend 参数）
    ⚠️ Ubuntu 20.04 自带的是 2.8，必须走 except 分支
    """
    try:
        return rsa.generate_private_key(public_exponent=65537, key_size=bits)
    except TypeError:
        from cryptography.hazmat.backends import default_backend
        return rsa.generate_private_key(public_exponent=65537, key_size=bits,
                                        backend=default_backend())


def _sign(builder, key):
    """签名，兼容 cryptography < 3.0"""
    try:
        return builder.sign(key, hashes.SHA256())
    except TypeError:
        from cryptography.hazmat.backends import default_backend
        return builder.sign(key, hashes.SHA256(), default_backend())


def parse_date(s):
    """解析 YYYY-MM-DD，返回 UTC datetime"""
    return datetime.datetime.strptime(s, "%Y-%m-%d").replace(
        tzinfo=datetime.timezone.utc)


def gen_cert(out_prefix, not_before, not_after, cn, key_bits):
    crt_path = out_prefix + ".crt"
    key_path = out_prefix + ".key"

    try:
        import cryptography
        print("  cryptography 版本：%s" % cryptography.__version__)
    except Exception:
        pass

    # ---- 私钥 ----
    print("[1/4] 生成 RSA %d 位私钥…" % key_bits, end="", flush=True)
    key = _gen_rsa_key(key_bits)
    print(" 完成")

    # ---- 主体 ----
    subject = x509.Name([
        x509.NameAttribute(NameOID.COUNTRY_NAME, "CN"),
        x509.NameAttribute(NameOID.ORGANIZATION_NAME, "rv1126b-ipc"),
        x509.NameAttribute(NameOID.COMMON_NAME, cn),
    ])

    # ---- 证书 ----
    print("[2/4] 签发自签证书…", end="", flush=True)
    builder = (
        x509.CertificateBuilder()
        .subject_name(subject)
        .issuer_name(subject)                          # 自签
        .public_key(key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(not_before)
        .not_valid_after(not_after)
        .add_extension(
            x509.SubjectAlternativeName([
                x509.DNSName(cn),
                x509.DNSName("localhost"),
                x509.IPAddress(ipaddress.IPv4Address("127.0.0.1")),
            ]),
            critical=False,
        )
        .add_extension(
            x509.BasicConstraints(ca=True, path_length=None),
            critical=True,
        )
    )
    cert = _sign(builder, key)
    print(" 完成")

    # ---- 写文件 ----
    print("[3/4] 写文件…", end="", flush=True)
    with open(key_path, "wb") as f:
        f.write(key.private_bytes(
            encoding=serialization.Encoding.PEM,
            format=serialization.PrivateFormat.PKCS8,
            encryption_algorithm=serialization.NoEncryption(),
        ))
    os.chmod(key_path, 0o600)

    with open(crt_path, "wb") as f:
        f.write(cert.public_bytes(serialization.Encoding.PEM))
    print(" 完成")

    # ---- 指纹 ----
    print("[4/4] 提取指纹…")
    fp = cert.fingerprint(hashes.SHA256())
    fp_hex = fp.hex()
    fp_colon = ":".join(fp_hex[i:i + 2] for i in range(0, len(fp_hex), 2))

    now = datetime.datetime.now(datetime.timezone.utc)

    print()
    print("=" * 70)
    print(" 证书已生成")
    print("=" * 70)
    print("  证书文件 : %s" % crt_path)
    print("  私钥文件 : %s" % key_path)
    print("  主体     : CN=%s" % cn)
    print("  notBefore: %s" % not_before.strftime("%Y-%m-%d %H:%M:%S UTC"))
    print("  notAfter : %s" % not_after.strftime("%Y-%m-%d %H:%M:%S UTC"))
    print()

    if now < not_before:
        print("  ⚠️  当前时间 %s 早于 notBefore —— 证书【尚未生效】"
              % now.strftime("%Y-%m-%d"))
        print("      （模拟：板子时钟滞后于证书签发时间）")
    elif now > not_after:
        print("  ⚠️  当前时间 %s 晚于 notAfter —— 证书【已过期】"
              % now.strftime("%Y-%m-%d"))
        print("      （模拟：时钟乱跳导致证书被判定过期）")
    else:
        print("  ✓ 当前时间落在有效期内")

    print()
    print("  SHA-256 指纹（SDP 里 a=fingerprint 用）：")
    print("    %s" % fp_colon)
    print()
    print("  SDP 里写：")
    print("    a=fingerprint:sha-256 %s" % fp_colon)
    print("=" * 70)

    return 0


def main():
    ap = argparse.ArgumentParser(
        description="生成 DTLS 自签证书（可指定任意有效期）",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__)

    ap.add_argument("--out", default="/tmp/dtls-cert",
                    help="输出前缀（生成 <out>.crt 和 <out>.key）")
    ap.add_argument("--not-before", default="2000-01-01",
                    help="生效日期 YYYY-MM-DD（默认 2000-01-01，尽量早）")
    ap.add_argument("--not-after", default="2100-01-01",
                    help="失效日期 YYYY-MM-DD（默认 2100-01-01，尽量晚）")
    ap.add_argument("--cn", default="rv1126b-ipc.local", help="Common Name")
    ap.add_argument("--key-bits", type=int, default=2048,
                    help="RSA 位数（默认 2048）")

    args = ap.parse_args()

    try:
        nb = parse_date(args.not_before)
        na = parse_date(args.not_after)
    except ValueError as e:
        print("日期格式错误（要 YYYY-MM-DD）：%s" % e, file=sys.stderr)
        return 1

    if na <= nb:
        print("notAfter 必须晚于 notBefore", file=sys.stderr)
        return 1

    return gen_cert(args.out, nb, na, args.cn, args.key_bits)


if __name__ == "__main__":
    sys.exit(main())
