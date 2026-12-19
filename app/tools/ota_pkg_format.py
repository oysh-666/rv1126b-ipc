#!/usr/bin/env python3
"""OTA v2 加密包格式（与 app/lib/ota/ota_pkg.h 严格对应）。

包结构：
    [基础包头 208B][加密扩展 532B][各镜像分块密文][签名区]

基础包头保持 208 字节，后接固定长度的加密扩展。每个镜像按 64 KiB 分块，
每块用 AES-256-GCM 加密，密文后附 16 字节 tag；DEK 每包随机生成，用
设备 RSA 公钥做 OAEP-SHA256 包装。

本模块只生成 body；签名和追加 [sig_size][signature] 由调用脚本完成。
"""

import hashlib
import os
import struct

_CRYPTO_IMPORT_ERROR = None
try:
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import padding, rsa
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
except ImportError as exc:  # pragma: no cover - 依赖缺失时的提示路径
    _CRYPTO_IMPORT_ERROR = exc

MAGIC = b'RKOTA02\0'
HDR_SIZE = 208
ITEM_SIZE = 40
NAME_LEN = 16
MAX_ITEMS = 4

ENC_ALG_AES256_GCM_RSA_OAEP = 1
ENC_CHUNK_SIZE = 64 * 1024
ENC_SALT_LEN = 8
ENC_TAG_LEN = 16
ENC_WRAPPED_KEY_MAX = 512
ENC_EXT_SIZE = 4 + 4 + ENC_SALT_LEN + 4 + ENC_WRAPPED_KEY_MAX

_EXT_FORMAT = '<II8sI512s'
_AAD_TAIL_FORMAT = '<III'


def default_device_pubkey_path(sign_key_path=None):
    """返回默认的设备加密公钥路径。

    有发布签名私钥时优先放在它旁边；否则使用 app/lib/ota/keys/ 下的默认名。
    """
    if sign_key_path:
        key_dir = os.path.dirname(os.path.abspath(sign_key_path))
    else:
        key_dir = os.path.normpath(os.path.join(
            os.path.dirname(os.path.abspath(__file__)),
            '..', 'lib', 'ota', 'keys'))
    return os.path.join(key_dir, 'ota_device_public.pem')


def _require_crypto():
    if _CRYPTO_IMPORT_ERROR is not None:
        raise RuntimeError(
            '生成加密 OTA 包需要 Python cryptography 库：%s'
            % _CRYPTO_IMPORT_ERROR)


def load_device_public_key(str_path):
    """读取设备 RSA 公钥（PEM 或 DER）。"""
    _require_crypto()
    if not os.path.isfile(str_path):
        raise FileNotFoundError(
            '找不到设备加密公钥：%s；请先运行 '
            'app/tools/gen_ota_dev_key.sh，或显式指定 --enc-key' % str_path)

    with open(str_path, 'rb') as f:
        data = f.read()

    try:
        try:
            # cryptography >= 3.5 不再需要 backend 参数。
            if b'-----BEGIN' in data:
                key = serialization.load_pem_public_key(data)
            else:
                key = serialization.load_der_public_key(data)
        except TypeError:
            # cryptography 2.8（本项目宿主机环境）必须显式传 backend。
            from cryptography.hazmat.backends import default_backend
            if b'-----BEGIN' in data:
                key = serialization.load_pem_public_key(data, default_backend())
            else:
                key = serialization.load_der_public_key(data, default_backend())
    except Exception as exc:
        raise ValueError('设备加密公钥格式无效：%s' % str_path) from exc

    if not isinstance(key, rsa.RSAPublicKey):
        raise ValueError('设备加密公钥必须是 RSA 公钥：%s' % str_path)
    if key.key_size < 2048:
        raise ValueError('设备加密公钥至少需要 2048 位（当前 %d 位）'
                         % key.key_size)

    return key


def _fixed_bytes(str_value, u32_len, str_what):
    data = str_value.encode('ascii')
    if len(data) > (u32_len - 1):
        raise ValueError('%s 太长（最多 %d 字节）：%s'
                         % (str_what, u32_len - 1, str_value))
    return data + b'\0' * (u32_len - len(data))


def _calc_cipher_size(u32_plain_size):
    chunks = (u32_plain_size + ENC_CHUNK_SIZE - 1) // ENC_CHUNK_SIZE
    return u32_plain_size + chunks * ENC_TAG_LEN


def build_encrypted_body(items, version, hw_type, device_pubkey_path):
    """生成 RKOTA02 body（包头 + 加密扩展 + 分块密文）。

    items: [(name, data, expected_md5_or_None), ...]
      - expected_md5_or_None 为 None 时计算明文 MD5；
      - 差分包传入"还原后新镜像"的 MD5，保持与设备端 diff 语义一致。
    """
    _require_crypto()
    if not items:
        raise ValueError('至少需要一个子镜像')
    if len(items) > MAX_ITEMS:
        raise ValueError('子镜像最多 %d 个' % MAX_ITEMS)

    entries = []
    u32_item_count = len(items)
    u32_off = HDR_SIZE + ENC_EXT_SIZE
    for u32_i, item in enumerate(items):
        name, data, md5_expect = item
        if not name or len(data) == 0:
            raise ValueError('条目名不能为空，且镜像不能为空字节')
        name_b = name.encode('ascii')
        if len(name_b) > (NAME_LEN - 1):
            raise ValueError('条目名太长（最多 %d 字节）：%s'
                             % (NAME_LEN - 1, name))
        if md5_expect is None:
            md5_expect = hashlib.md5(data).digest()
        if len(md5_expect) != 16:
            raise ValueError('条目 %s 的 MD5 必须是 16 字节' % name)

        cipher_size = _calc_cipher_size(len(data))
        entries.append({
            'name': name,
            'name_b': name_b,
            'data': data,
            'md5': md5_expect,
            'chunks': (len(data) + ENC_CHUNK_SIZE - 1) // ENC_CHUNK_SIZE,
            'offset': u32_off,
            'size': len(data),
            'cipher_size': cipher_size,
        })
        u32_off += cipher_size

    if u32_off > 0xFFFFFFFF:
        raise ValueError('包体超过 4GB 上限')

    ver_b = _fixed_bytes(version, 16, 'version')
    hw_b = _fixed_bytes(hw_type, 16, 'hw_type')

    hdr = struct.pack('<8s16s16sII', MAGIC, ver_b, hw_b,
                      u32_off, u32_item_count)
    for entry in entries:
        hdr += struct.pack(
            '<16sII16s',
            entry['name_b'] + b'\0' * (NAME_LEN - len(entry['name_b'])),
            entry['offset'], entry['size'], entry['md5'])
    hdr += struct.pack('<16sII16s', b'\0' * NAME_LEN, 0, 0, b'\0' * 16) * (
        MAX_ITEMS - len(entries))
    if len(hdr) != HDR_SIZE:
        raise AssertionError('base header %d != %d' % (len(hdr), HDR_SIZE))

    dek = os.urandom(32)
    salt = os.urandom(ENC_SALT_LEN)
    device_key = load_device_public_key(device_pubkey_path)
    wrapped = device_key.encrypt(
        dek,
        padding.OAEP(mgf=padding.MGF1(algorithm=hashes.SHA256()),
                     algorithm=hashes.SHA256(), label=None))
    if len(wrapped) > ENC_WRAPPED_KEY_MAX:
        raise ValueError('包装后的 DEK 超过 %d 字节' % ENC_WRAPPED_KEY_MAX)

    ext = struct.pack(
        _EXT_FORMAT,
        ENC_ALG_AES256_GCM_RSA_OAEP,
        ENC_CHUNK_SIZE,
        salt,
        len(wrapped),
        wrapped + b'\0' * (ENC_WRAPPED_KEY_MAX - len(wrapped)))
    if len(ext) != ENC_EXT_SIZE:
        raise AssertionError('encryption extension %d != %d'
                             % (len(ext), ENC_EXT_SIZE))

    aead = AESGCM(dek)
    ciphertexts = []
    for u32_i, entry in enumerate(entries):
        data = entry['data']
        for u32_chunk in range(entry['chunks']):
            start = u32_chunk * ENC_CHUNK_SIZE
            plain = data[start:start + ENC_CHUNK_SIZE]
            nonce = (salt + bytes([u32_i]) +
                     u32_chunk.to_bytes(3, 'big'))
            aad = ext + struct.pack(_AAD_TAIL_FORMAT, u32_i, u32_chunk,
                                    len(plain))
            ciphertexts.append(aead.encrypt(nonce, plain, aad))

    body = hdr + ext + b''.join(ciphertexts)
    if len(body) != u32_off:
        raise AssertionError('body size %d != %d' % (len(body), u32_off))

    return body
