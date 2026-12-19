#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
stun_probe.py —— STUN 客户端探测脚本（开发机用，独立于 C 实现）

用途：
  ① 用 Python 的 hashlib/hmac 独立算 HMAC-SHA1 与 CRC32
     → 与你的 C 实现交叉验证（防止"对称错误互相抵消"）
  ② 构造带正确 MESSAGE-INTEGRITY 的请求
     → 补上 C 单测没能覆盖的【MI 正路径】
  ③ 打印十六进制
     → 方便与 Wireshark 对照

用法：
  # 本机测试（先跑 C 服务器）
  python3 stun_probe.py --port 3478

  # 指定 ICE 密码（服务器也要设成同一个）
  python3 stun_probe.py --port 3478 --pwd MyIcePwd123456789012

  # 不设密码（服务器也没设时用）
  python3 stun_probe.py --port 3478 --no-integrity

  # 反复发，观察统计
  python3 stun_probe.py --port 3478 --count 5

⚠️ 不能跨网段用：开发机 192.168.37.x 与板子 192.168.0.158 不通，
   且 adb forward 只转 TCP、不转 UDP。板子上验用别的方式（见文档）。
"""

import argparse
import binascii
import hashlib
import hmac
import os
import socket
import struct
import sys

# ============================ 常量（与 stun_message.h 对齐）============================

MAGIC_COOKIE = 0x2112A442

# Message Type：method 与 class 交织在 14 bit 里（RFC 5389 §6）
#   Binding = 0x001，class: Request=0, SuccessResponse=2, ErrorResponse=3
TYPE_BINDING_REQUEST        = 0x0001
TYPE_BINDING_SUCCESS_RESP   = 0x0101
TYPE_BINDING_ERROR_RESP     = 0x0111

# 属性 Type
ATTR_USERNAME           = 0x0006
ATTR_MESSAGE_INTEGRITY  = 0x0008
ATTR_XOR_MAPPED_ADDRESS = 0x0020
ATTR_PRIORITY           = 0x0024
ATTR_USE_CANDIDATE      = 0x0025
ATTR_SOFTWARE           = 0x8022
ATTR_FINGERPRINT        = 0x8028
ATTR_ICE_CONTROLLED     = 0x8029
ATTR_ICE_CONTROLLING    = 0x802A

ATTR_NAMES = {
    ATTR_USERNAME:           "USERNAME",
    ATTR_MESSAGE_INTEGRITY:  "MESSAGE-INTEGRITY",
    ATTR_XOR_MAPPED_ADDRESS: "XOR-MAPPED-ADDRESS",
    ATTR_PRIORITY:           "PRIORITY",
    ATTR_USE_CANDIDATE:      "USE-CANDIDATE",
    ATTR_SOFTWARE:           "SOFTWARE",
    ATTR_FINGERPRINT:        "FINGERPRINT",
    ATTR_ICE_CONTROLLED:     "ICE-CONTROLLED",
    ATTR_ICE_CONTROLLING:    "ICE-CONTROLLING",
}

TYPE_NAMES = {
    TYPE_BINDING_REQUEST:      "Binding Request",
    TYPE_BINDING_SUCCESS_RESP: "Binding Success Response",
    TYPE_BINDING_ERROR_RESP:   "Binding Error Response",
}


# ============================ 工具 ============================

def hexdump(data, indent="    "):
    """打印十六进制 + ASCII，方便与 Wireshark 对照"""
    for off in range(0, len(data), 16):
        chunk = data[off:off + 16]
        groups = [chunk[i:i + 4] for i in range(0, len(chunk), 4)]
        hexs = "  ".join("".join("%02x" % b for b in g) for g in groups)
        asci = "".join(chr(b) if 32 <= b < 127 else "." for b in chunk)
        print("%s%04x  %-40s  %s" % (indent, off, hexs, asci))


def hmac_sha1(key: bytes, data: bytes) -> bytes:
    """HMAC-SHA1 —— 用标准库，与 C 实现完全独立"""
    return hmac.new(key, data, hashlib.sha1).digest()


def crc32_stun(data: bytes) -> int:
    """FINGERPRINT 用的值 = CRC32(data) XOR 0x5354554e（'STUN'）"""
    return (binascii.crc32(data) & 0xFFFFFFFF) ^ 0x5354554E


# ============================ 构造属性 ============================

def pad4(b: bytes) -> bytes:
    """补齐到 4 字节对齐（padding 填 0，不计入 Length）"""
    r = len(b) % 4
    return b + (b"\x00" * (4 - r) if r else b"")


def attr(type_: int, value: bytes) -> bytes:
    """构造一个普通属性：Type(2) + Length(2) + Value + padding"""
    return struct.pack("!HH", type_, len(value)) + pad4(value)


def build_binding_request(txid: bytes,
                          ice_pwd: bytes = None,
                          software: str = "py-stun-probe/1.0",
                          username: str = None,
                          priority: int = None,
                          use_candidate: bool = False,
                          ice_control: int = None,
                          add_fingerprint: bool = True) -> bytes:
    """
    构造一个 Binding Request。

    ★ 关键：MESSAGE-INTEGRITY 和 FINGERPRINT 的 Length 字段处理。

      计算 MI 时，头里的 Length 要写成 "当前属性区长度 + 24"（含 MI 自身），
      但参与 HMAC 的【数据】只到 MI 属性之前 —— 这个不对称是规范故意的。

      计算 FP 时同理，Length = "当前 + 8"（含 FP 自身），
      数据只到 FP 之前。
    """
    assert len(txid) == 12

    # ---- 先攒属性（MI 和 FP 要特殊处理，放最后）----
    attrs = b""
    if software:
        attrs += attr(ATTR_SOFTWARE, software.encode("utf-8"))
    if username:
        attrs += attr(ATTR_USERNAME, username.encode("utf-8"))
    if priority is not None:
        attrs += attr(ATTR_PRIORITY, struct.pack("!I", priority))
    if use_candidate:
        attrs += attr(ATTR_USE_CANDIDATE, b"")
    if ice_control is not None:
        # ICE-CONTROLLING (0x802A)：值是 8 字节 tie-breaker
        # ICE-CONTROLLED  (0x8029)：RFC 8445 里也是 8 字节
        attrs += attr(ATTR_ICE_CONTROLLED, struct.pack("!Q", ice_control))

    def make_header(length: int) -> bytes:
        return struct.pack("!HHI", TYPE_BINDING_REQUEST, length,
                           MAGIC_COOKIE) + txid

    # ---- MESSAGE-INTEGRITY ----
    if ice_pwd is not None:
        # 当前 attr 区长度 = len(attrs)；MI 占 24 字节
        mi_len = len(attrs) + 24
        buf = make_header(mi_len) + attrs
        mac = hmac_sha1(ice_pwd, buf)      # ★ 注意：算的是 buf，不含 MI 属性
        attrs += attr(ATTR_MESSAGE_INTEGRITY, mac)

    # ---- FINGERPRINT ----
    if add_fingerprint:
        fp_len = len(attrs) + 8
        buf = make_header(fp_len) + attrs
        fp = crc32_stun(buf)
        attrs += attr(ATTR_FINGERPRINT, struct.pack("!I", fp))

    # ---- 最终头 ----
    return make_header(len(attrs)) + attrs


# ============================ 解析 ============================

def parse_message(data: bytes) -> dict:
    """解析 STUN 报文，返回 dict（不做校验，只拆字段）"""
    if len(data) < 20:
        raise ValueError("报文过短：%d 字节" % len(data))

    mtype, mlen, magic = struct.unpack("!HHI", data[:8])
    if magic != MAGIC_COOKIE:
        raise ValueError("Magic Cookie 不对：0x%08X" % magic)

    txid = data[8:20]

    attrs = []
    off = 20
    end = 20 + mlen
    while off + 4 <= end:
        atype, alen = struct.unpack("!HH", data[off:off + 4])
        value = data[off + 4:off + 4 + alen]
        attrs.append({
            "type": atype,
            "name": ATTR_NAMES.get(atype, "0x%04X" % atype),
            "len": alen,
            "value": value,
            "offset": off,
        })
        off += 4 + alen
        off += (4 - (alen % 4)) % 4      # 跳过 padding

    return {
        "type": mtype,
        "type_name": TYPE_NAMES.get(mtype, "0x%04X" % mtype),
        "length": mlen,
        "magic": magic,
        "txid": txid,
        "attrs": attrs,
    }


def decode_xor_mapped_address(attr_: dict, txid: bytes):
    """解析 XOR-MAPPED-ADDRESS → (ip_str, port)"""
    v = attr_["value"]
    family = v[1]
    port_xor = struct.unpack("!H", v[2:4])[0]
    port = port_xor ^ (MAGIC_COOKIE >> 16)

    if family == 0x01:
        ip_xor = v[4:8]
        key = struct.pack("!I", MAGIC_COOKIE)
        ip = bytes(a ^ b for a, b in zip(ip_xor, key))
        return socket.inet_ntoa(ip), port
    elif family == 0x02:
        ip_xor = v[4:20]
        key = struct.pack("!I", MAGIC_COOKIE) + txid
        ip = bytes(a ^ b for a, b in zip(ip_xor, key))
        return socket.inet_ntop(socket.AF_INET6, ip), port
    else:
        raise ValueError("未知地址族：%d" % family)


def verify_response_fingerprint(data: bytes, msg: dict):
    """验证响应的 FINGERPRINT（返回 True/False）"""
    for a in msg["attrs"]:
        if a["type"] == ATTR_FINGERPRINT:
            # ★ 计算时 Length 要写成"含 FP 自身"的值
            fake_len = a["offset"] - 20 + 8
            buf = bytearray(data[:a["offset"]])
            struct.pack_into("!H", buf, 2, fake_len)
            expect = crc32_stun(bytes(buf))
            actual = struct.unpack("!I", a["value"])[0]
            return expect == actual, expect, actual
    return None, None, None


def verify_response_integrity(data: bytes, msg: dict, key: bytes):
    """验证响应的 MESSAGE-INTEGRITY（返回 True/False）"""
    for a in msg["attrs"]:
        if a["type"] == ATTR_MESSAGE_INTEGRITY:
            fake_len = a["offset"] - 20 + 24
            buf = bytearray(data[:a["offset"]])
            struct.pack_into("!H", buf, 2, fake_len)
            mac = hmac_sha1(key, bytes(buf))
            return mac == a["value"], mac, a["value"]
    return None, None, None


# ============================ 主流程 ============================

def run_one(sock, server, port, ice_pwd, use_integrity,
            add_fingerprint, verbose, timeout):
    """发一次请求，收响应，做全套校验。返回 True/False"""
    txid = os.urandom(12)

    req = build_binding_request(
        txid,
        ice_pwd=ice_pwd if use_integrity else None,
        add_fingerprint=add_fingerprint,
        # 加几个 ICE 属性，更接近 Chrome 发的样子
        priority=2130706431 if use_integrity else None,
        ice_control=None,
    )

    print("\n--- 发送请求（%d 字节，txid=%s）---" % (len(req), txid.hex()))
    if verbose:
        hexdump(req)

    sock.sendto(req, (server, port))

    try:
        data, addr = sock.recvfrom(2048)
    except socket.timeout:
        print("  ✗ 超时（%ss）—— 服务器没响应" % timeout)
        if use_integrity:
            print("    可能原因：服务器设的 ICE 密码与此脚本不同")
        return False

    print("\n--- 收到响应（%d 字节，来自 %s:%d）---" % (len(data), addr[0], addr[1]))
    if verbose:
        hexdump(data)

    ok = True

    try:
        msg = parse_message(data)
    except ValueError as e:
        print("  ✗ 解析失败：%s" % e)
        return False

    print("  Type       : 0x%04X (%s)" % (msg["type"], msg["type_name"]))
    print("  Length     : %d" % msg["length"])
    print("  txid       : %s" % msg["txid"].hex())

    # ① Type 必须是 Binding Success Response
    if msg["type"] != TYPE_BINDING_SUCCESS_RESP:
        print("  ✗ Type 应为 0x0101")
        ok = False
    else:
        print("  ✓ Type 正确")

    # ② txid 必须原样回显
    if msg["txid"] != txid:
        print("  ✗ txid 未回显！期望 %s 实际 %s" % (txid.hex(), msg["txid"].hex()))
        ok = False
    else:
        print("  ✓ Transaction ID 原样回显")

    # ③ 列属性
    print("  属性：")
    for a in msg["attrs"]:
        extra = ""
        if a["type"] == ATTR_XOR_MAPPED_ADDRESS:
            try:
                ip, p = decode_xor_mapped_address(a, msg["txid"])
                extra = "  →  %s:%d" % (ip, p)
            except ValueError as e:
                extra = "  →  解码失败: %s" % e
                ok = False
        elif a["type"] == ATTR_SOFTWARE:
            extra = "  →  %r" % a["value"].decode("utf-8", "replace")
        elif a["type"] == ATTR_FINGERPRINT:
            extra = "  →  0x%08X" % struct.unpack("!I", a["value"])[0]
        elif a["type"] == ATTR_MESSAGE_INTEGRITY:
            extra = "  →  %s" % a["value"].hex()
        print("    0x%04X %-22s len=%-3d%s"
              % (a["type"], a["name"], a["len"], extra))

    # ④ FINGERPRINT 校验（Python 独立实现）
    if any(a["type"] == ATTR_FINGERPRINT for a in msg["attrs"]):
        good, expect, actual = verify_response_fingerprint(data, msg)
        if good:
            print("  ✓ FINGERPRINT 正确（Python 独立计算 0x%08X）" % expect)
        else:
            print("  ✗ FINGERPRINT 错误：期望 0x%08X 实际 0x%08X" % (expect, actual))
            ok = False
    else:
        print("  - 响应无 FINGERPRINT")

    # ⑤ MESSAGE-INTEGRITY 校验（Python 独立实现）
    if use_integrity:
        if any(a["type"] == ATTR_MESSAGE_INTEGRITY for a in msg["attrs"]):
            good, expect, actual = verify_response_integrity(data, msg, ice_pwd)
            if good:
                print("  ✓ MESSAGE-INTEGRITY 正确（Python 独立算的 HMAC 匹配）")
                print("      ★ 这是关键证据：两边实现一致")
            else:
                print("  ✗ MESSAGE-INTEGRITY 错误")
                print("      期望 %s" % expect.hex())
                print("      实际 %s" % actual.hex())
                ok = False
        else:
            print("  ✗ 请求带了 MI，但响应没有 MI —— Chrome 会丢弃这种响应")
            ok = False
    else:
        if any(a["type"] == ATTR_MESSAGE_INTEGRITY for a in msg["attrs"]):
            print("  - 响应有 MI（但请求没带，未校验）")

    return ok


def main():
    ap = argparse.ArgumentParser(
        description="STUN 客户端探测（独立于 C 实现的交叉验证）",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__)
    ap.add_argument("--server", default="127.0.0.1", help="服务器地址（默认 127.0.0.1）")
    ap.add_argument("--port", type=int, default=3478, help="服务器端口（默认 3478）")
    ap.add_argument("--pwd", default="test-ice-pwd-abcdefghij",
                    help="ICE 密码（对应 SDP 的 a=ice-pwd，默认与 C 单测一致）")
    ap.add_argument("--no-integrity", action="store_true",
                    help="不带 MESSAGE-INTEGRITY（服务器也没设密码时用）")
    ap.add_argument("--no-fingerprint", action="store_true",
                    help="不带 FINGERPRINT")
    ap.add_argument("--count", type=int, default=1, help="发送次数（默认 1）")
    ap.add_argument("--timeout", type=float, default=2.0, help="接收超时秒数")
    ap.add_argument("-v", "--verbose", action="store_true", help="打印完整十六进制")
    args = ap.parse_args()

    ice_pwd = args.pwd.encode("utf-8")
    use_integrity = not args.no_integrity

    print("=" * 66)
    print(" STUN 客户端探测")
    print("=" * 66)
    print("  目标        : %s:%d" % (args.server, args.port))
    print("  MESSAGE-INTEGRITY : %s" % ("开" if use_integrity else "关"))
    print("  FINGERPRINT       : %s" % ("关" if args.no_fingerprint else "开"))
    if use_integrity:
        print("  ICE 密码    : %r（%d 字节）" % (args.pwd, len(ice_pwd)))

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(args.timeout)

    try:
        sock.bind(("0.0.0.0", 0))
        print("  本地端口    : %d" % sock.getsockname()[1])
    except OSError as e:
        print("  绑定失败：%s" % e)
        return 1

    n_ok = 0
    for i in range(args.count):
        if args.count > 1:
            print("\n" + "=" * 66)
            print(" 第 %d / %d 次" % (i + 1, args.count))
            print("=" * 66)
        if run_one(sock, args.server, args.port, ice_pwd, use_integrity,
                   not args.no_fingerprint, args.verbose, args.timeout):
            n_ok += 1

    sock.close()

    print("\n" + "=" * 66)
    if n_ok == args.count:
        print(" 全部通过（%d/%d）" % (n_ok, args.count))
        if use_integrity:
            print(" ★ 关键结论：Python 独立算的 HMAC/CRC32 与 C 实现完全一致")
            print("   → stun_message.c 的 MI 计算范围正确，不是\"对称错误抵消\"")
        return 0
    else:
        print(" 失败 %d 项（%d/%d 通过）" % (args.count - n_ok, n_ok, args.count))
        return 1


if __name__ == "__main__":
    sys.exit(main())