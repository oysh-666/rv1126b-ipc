#!/usr/bin/env python3
"""
生成自签 TLS 证书，**notBefore 回溯到 2020-01-01**。

为什么不用 `openssl req -x509 -days N`：
    它把 notBefore 固定成"现在"。而本项目的板子是 RV1126B，
    **没有 RTC 电池**，上电后系统时间停在默认值（实测 2021-01-01），
    于是 OpenSSL 校验直接报
        `certificate is not yet valid`
    —— 症状是 curl 只说 "SSL peer certificate ... not OK"，
    极容易被误判成"证书路径错了/CA 没生效"。

    所以这里显式把 notBefore 提前到 2020，让"时间错但不太离谱"的
    设备也能通过校验。

用法：
    python3 make_cert.py <IP或域名> [输出目录]
产物：
    srv.crt  srv.key
"""
import datetime
import ipaddress
import sys

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa
from cryptography.x509.oid import NameOID

# ★ 回溯起点：早于所有可能出现的板子时间
NOT_BEFORE = datetime.datetime(2020, 1, 1, 0, 0, 0)
# ★ 终结点：10 年后。⭐ 必须 > 部署生命周期，且板子时间不会超前
NOT_AFTER = datetime.datetime(2036, 1, 1, 0, 0, 0)


def build_san(host):
    """host 是 IP 就进 IPAddress，否则进 DNSName。

    ⚠️ 用 DNSName 填一个 IP 是**无效**的：OpenSSL 的 hostname 校验
       对 IP 字面量走的是 iPAddress 分支，两者不通用。
    """
    san = [x509.DNSName("localhost")]
    for candidate in [host, "127.0.0.1"]:
        try:
            san.append(x509.IPAddress(ipaddress.ip_address(candidate)))
        except ValueError:
            san.append(x509.DNSName(candidate))
    # 去重（顺序保留），否则 cryptography 会因重复条目报错
    seen, uniq = set(), []
    for item in san:
        key = (type(item).__name__, str(item.value))
        if key not in seen:
            seen.add(key)
            uniq.append(item)
    return uniq


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    host = sys.argv[1]
    outdir = sys.argv[2] if len(sys.argv) > 2 else "."

    key = rsa.generate_private_key(public_exponent=65537, key_size=2048)

    subject = x509.Name([
        x509.NameAttribute(NameOID.COUNTRY_NAME, "CN"),
        x509.NameAttribute(NameOID.ORGANIZATION_NAME, "rv1126b-ipc"),
        x509.NameAttribute(NameOID.COMMON_NAME, host),
    ])

    # ★ 自签：subject == issuer，自己签自己 ⇒ 它同时是信任根和叶证书
    cert = (
        x509.CertificateBuilder()
        .subject_name(subject)
        .issuer_name(subject)
        .public_key(key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(NOT_BEFORE)
        .not_valid_after(NOT_AFTER)
        .add_extension(
            x509.SubjectAlternativeName(build_san(host)),
            critical=False,
        )
        # ★ CA:TRUE 是自签证书被浏览器"作为信任根安装"的前提
        .add_extension(
            x509.BasicConstraints(ca=True, path_length=None),
            critical=True,
        )
        .add_extension(
            x509.KeyUsage(
                digital_signature=True, key_encipherment=True,
                key_cert_sign=True, crl_sign=False,
                content_commitment=False, data_encipherment=False,
                key_agreement=False, encipher_only=False, decipher_only=False,
            ),
            critical=True,
        )
        .sign(key, hashes.SHA256())
    )

    crt_path = f"{outdir}/srv.crt"
    key_path = f"{outdir}/srv.key"
    with open(key_path, "wb") as f:
        f.write(key.private_bytes(
            encoding=serialization.Encoding.PEM,
            format=serialization.PrivateFormat.TraditionalOpenSSL,
            encryption_algorithm=serialization.NoEncryption(),
        ))
    with open(crt_path, "wb") as f:
        f.write(cert.public_bytes(serialization.Encoding.PEM))

    # ★ 用 *_utc 属性：cryptography 42+ 已弃用返回 naive datetime 的旧名
    print(f"notBefore = {cert.not_valid_before_utc} UTC")
    print(f"notAfter  = {cert.not_valid_after_utc} UTC")
    print(f"SAN       = {cert.extensions.get_extension_for_class(x509.SubjectAlternativeName).value}")
    print(f"written   = {crt_path} {key_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
