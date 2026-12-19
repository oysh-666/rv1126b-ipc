#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
dtls_srtp_crosscheck.py —— 用【独立实现】解开我们加密的 SRTP 包

用法：
    python3 dtls_srtp_crosscheck.py /tmp/km.hex /tmp/pkt.hex /tmp/plain.hex

==================== 为什么必须这么做 ====================

C 单测（dtls_srtp_test.c）只能证明"拆分偏移符合 RFC 的文字描述"，
但它【用的是我们自己写的模块 + libsrtp】。如果：

  · 我们对 RFC 5764 §4.2 的理解本身就错了
  · 或者 libsrtp 的调用方式错了（policy / IV / ROC 概念搞混）

那 C 单测会【一起错】—— 对称错误互相抵消，看起来"全过"。

这正是关卡 2 里用 Python 交叉验证 STUN 的同一个道理：
**用一个完全独立实现的第三方视角来解同一份数据。**

==================== 本脚本自己实现了什么 ====================

不调 libsrtp、不调任何 SRTP 库，纯手写：

  ① RFC 3711 §B.3  密钥派生（AES-CM PRF）
       k_e = PRF(master_key, master_salt, label=0x00, 16 字节)  加密密钥
       k_a = PRF(master_key, master_salt, label=0x01, 20 字节)  认证密钥
       k_s = PRF(master_key, master_salt, label=0x02, 14 字节)  session salt

  ② RFC 3711 §4.1.1  IV 构造
       IV = (k_s * 2^16) XOR (SSRC * 2^64) XOR (i * 2^16)
       其中 i = 2^16 * ROC + SEQ

  ③ RFC 3711 §4.1.1  AES-CM 密钥流（16 位计数器，只在最后 2 字节递增）
       密文 payload = 明文 payload XOR 密钥流

  ④ RFC 3711 §4.2  认证标签
       M = 完整 SRTP 包（不含标签）‖ ROC_be32     ← ★ 注意是【包在前，ROC 在后】
       tag = HMAC-SHA1(k_a, M) 截断到 80 位（10 字节）

       ★ 这里有个【极易搞反】的点：RFC 3711 §4.2 的文字表述容易让人
         以为 ROC 拼接在前面。实测（对 libsrtp 源码 + 实际输出双重验证）
         确认是 **包在前、ROC 在后**。见 srtp_unprotect() 里的详细注释。

  ⑤ 然后【验证】：
       · 标签能否验证通过          → 证明密钥派生 + 认证算法正确
       · 能否解出原始明文字节      → 证明 IV 构造 + 加密算法正确
       · 逐字节对比明文            → 证明数据流位置（payload 起点）正确

==================== 只依赖标准库 + cryptography ====================
"""

import binascii
import hashlib
import hmac
import sys

try:
    from cryptography.hazmat.backends import default_backend
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
except ImportError:
    print("需要 cryptography 库：pip3 install cryptography")
    sys.exit(1)


# ==============================================================================
#  基础：AES-ECB 单块加密（密钥派生的 PRF 和密钥流的底层原语）
# ==============================================================================

def aes_ecb_encrypt(key: bytes, block: bytes) -> bytes:
    """AES-ECB 加密单个 16 字节块。

    ★ 为什么用 ECB 而不担心它的"不安全"：
       这里只用它当【伪随机函数】（PRF）和【密钥流生成器】。
       ECB 的问题（相同明文块→相同密文块）在 SRTP 的用法下不构成
       泄漏 —— 因为每个块的输入都不同（IV 带计数器 / PRF 带 label）。
    """
    cipher = Cipher(algorithms.AES(key), modes.ECB(), backend=default_backend())
    enc = cipher.encryptor()
    return enc.update(block) + enc.finalize()


# ==============================================================================
#  ⓪ RFC 3711 附录 B.3 官方向量自检 —— 先证明 PRF 本身是对的
# ==============================================================================

# 附录 B.3 的测试密钥（与 B.3 节文字描述一致）
RFC3711_B3_KEY = binascii.unhexlify(
    'E1F97A0D3E018BE0D64FA32C06DE4139')            # 16 字节 master key
RFC3711_B3_SALT = binascii.unhexlify(
    '0EC675AD498AFEEBB6960B3AABE6')                # 14 字节 master salt

# 附录 B.3 给出的期望输出（这三组就是"标准答案"）
RFC3711_B3_EXPECT = {
    0x00: ('C61E7A93744F39EE10734AFE3FF7A087', '加密密钥 k_e'),
    0x01: ('CEBE321F6FF7716B6FD4AB49AF256A15'
           '6D38BAA48F0A0ACF3C34E2359E6CDBCE', '认证密钥 k_a'),
    0x02: ('30CBBC08863D8C85D49DB34A9AE1',   'session salt k_s'),
}


def selftest_prf() -> bool:
    """用 RFC 3711 附录 B.3 的官方测试向量验证 PRF 实现。

    ★★ 为什么必须先做这一步：
       交叉验证失败时有两种可能 ——
         ① 密钥派生（PRF）算错了
         ② 认证消息的拼接顺序错了
       两者的症状一模一样（都是"标签不匹配"）。

       如果不先固定 PRF，就会在错误的方向上改拼接顺序 ——
       改完还是不对，然后开始怀疑一切。

       RFC 3711 附录 B.3 给的是【权威标准答案】，
       拿它当基准就能把变量隔离掉一半。
    """
    print("\n[0] PRF 自检 —— RFC 3711 附录 B.3 官方测试向量")

    all_ok = True
    for label, (expect_hex, name) in sorted(RFC3711_B3_EXPECT.items()):
        out = srtp_prf(RFC3711_B3_KEY, RFC3711_B3_SALT, label,
                       len(expect_hex) // 2)
        got_hex = binascii.hexlify(out).decode().upper()
        expect_hex = expect_hex.upper()
        if got_hex == expect_hex:
            print("    ✅ label=0x%02X %-16s %s" % (label, name, got_hex))
        else:
            all_ok = False
            print("    ✗ label=0x%02X %-16s" % (label, name))
            print("        期望: %s" % expect_hex)
            print("        实际: %s" % got_hex)

    if all_ok:
        print("    → PRF 实现正确（与 RFC 3711 附录 B.3 逐字节一致）")
    else:
        print("    → ★ PRF 有错！后面所有失败都可能是它引起的")
    return all_ok


# ==============================================================================
#  ① RFC 3711 §B.3 —— 密钥派生（AES-CM PRF）
# ==============================================================================

def srtp_prf(master_key: bytes, master_salt: bytes, label: int,
             out_len: int) -> bytes:
    """SRTP 的密钥派生函数（RFC 3711 附录 B.3）。

    算法：
        x = master_salt(14 字节) ‖ 0x0000        ← 补成 16 字节
        x[7] ^= label                            ← ★ 关键：异或在第 7 字节
        for counter = 0, 1, 2, ...:
            x[14..15] = counter (大端)
            out += AES-ECB(master_key, x)
        取前 out_len 字节

    ⚠️ 两个极易写错的点：
       · label 异或的位置是【第 7 字节】，不是第 0 字节
       · 计数器在【最后 2 字节】，且每次都要重新算（x 是累积变量）
    """
    if len(master_salt) != 14:
        raise ValueError("master_salt 必须是 14 字节，实际 %d" % len(master_salt))
    if len(master_key) != 16:
        raise ValueError("master_key 必须是 16 字节，实际 %d" % len(master_key))

    x = bytearray(master_salt) + b'\x00\x00'   # 14 + 2 = 16 字节
    x[7] ^= label                              # ★ label 在第 7 字节

    out = b''
    counter = 0
    while len(out) < out_len:
        x[14] = (counter >> 8) & 0xFF
        x[15] = counter & 0xFF
        out += aes_ecb_encrypt(master_key, bytes(x))
        counter += 1
        if counter > 0xFFFF:
            raise RuntimeError("PRF 计数器溢出（out_len 太大？）")

    return out[:out_len]


# ==============================================================================
#  ② RFC 3711 §4.1.1 —— IV 构造
# ==============================================================================

def build_iv(k_s: bytes, ssrc: int, roc: int, seq: int) -> bytes:
    """构造 AES-CM 的初始计数器块（IV）。

    公式：IV = (k_s * 2^16) XOR (SSRC * 2^64) XOR (i * 2^16)

    展开成字节布局（16 字节）：
        字节 0..13 : k_s（14 字节的 session salt）
        字节 14..15: 0x00 0x00    ← 因为 k_s * 2^16 左移了 16 位

    然后异或到固定位置：
        [4..7]   ^= SSRC（大端 4 字节）
        [8..11]  ^= ROC （大端 4 字节）
        [12..13] ^= SEQ （大端 2 字节）

    ★ 这三个偏移一定要背下来 —— 写错了密钥流就完全不对，
      症状是"解出来全是乱码"，但你无法从结果反推是哪一步错了。
    """
    if len(k_s) != 14:
        raise ValueError("k_s 必须是 14 字节，实际 %d" % len(k_s))

    iv = bytearray(k_s) + b'\x00\x00'   # 16 字节，后两位留给移位

    iv[4] ^= (ssrc >> 24) & 0xFF
    iv[5] ^= (ssrc >> 16) & 0xFF
    iv[6] ^= (ssrc >> 8) & 0xFF
    iv[7] ^= ssrc & 0xFF

    iv[8] ^= (roc >> 24) & 0xFF
    iv[9] ^= (roc >> 16) & 0xFF
    iv[10] ^= (roc >> 8) & 0xFF
    iv[11] ^= roc & 0xFF

    iv[12] ^= (seq >> 8) & 0xFF
    iv[13] ^= seq & 0xFF

    return bytes(iv)


# ==============================================================================
#  ③ RFC 3711 §4.1.1 —— AES-CM 密钥流
# ==============================================================================

def aes_cm_keystream(k_e: bytes, iv: bytes, length: int) -> bytes:
    """生成 AES-CTR 密钥流。

    ★ 与通用 AES-CTR 的区别：**计数器只在最后 2 字节递增**（16 位），
      不是递增整个 128 位块。这是 SRTP 的规定（RFC 3711 §4.1.1）。

      ✓ 正确：  [k_s(14)][SSRC 异或][16 位计数器]
      ✗ 错误：  把整个 IV 当 128 位大整数 +1
    """
    if len(iv) != 16:
        raise ValueError("iv 必须是 16 字节")

    out = b''
    blk = bytearray(iv)
    block_index = 0

    while len(out) < length:
        # 计数器 = IV 里最后 2 字节的初始值 + block_index
        base = (blk[14] << 8) | blk[15]
        v = (base + block_index) & 0xFFFF
        blk[14] = (v >> 8) & 0xFF
        blk[15] = v & 0xFF

        out += aes_ecb_encrypt(k_e, bytes(blk))
        block_index += 1

    return out[:length]


# ==============================================================================
#  从密钥材料拆出单方向密钥（独立实现 —— 用来核对 C 侧拆得对不对）
# ==============================================================================

def extract_direction_key(material: bytes, for_send: bool, is_server: bool):
    """按 RFC 5764 §4.2 拆出某一方向的 master_key ‖ master_salt。

    material 布局（60 字节）：
        [ 0..15] client_write_key
        [16..31] server_write_key
        [32..45] client_write_salt
        [46..59] server_write_salt

    ★ 注意 salt 是【跨过对端 key+salt】才取到的 —— 不是紧跟自己的 key。
      这就是 90% 的人第一次会写错的那一步。
    """
    if len(material) != 60:
        raise ValueError("材料必须是 60 字节（CM profile），实际 %d" % len(material))

    client_key = material[0:16]
    server_key = material[16:32]
    client_salt = material[32:46]
    server_salt = material[46:60]

    # 发用自己角色的，收用对方角色的
    if is_server:
        k, s = (server_key, server_salt) if for_send else (client_key, client_salt)
    else:
        k, s = (client_key, client_salt) if for_send else (server_key, server_salt)

    return k + s    # master_key(16) ‖ master_salt(14) = 30 字节


# ==============================================================================
#  完整解密流程
# ==============================================================================

def srtp_unprotect(master_key: bytes, master_salt: bytes, srtp_pkt: bytes,
                   roc: int) -> bytes:
    """解开一个 SRTP 包，返回明文 RTP 包。

    步骤：
      ① 从包里的明文 RTP 头读 SSRC / SEQ
      ② 派生 k_e / k_a / k_s
      ③ 验证认证标签（★ 先验签再解密 —— 顺序不能反，否则等于给攻击者
         一个解密预言机）
      ④ 构造 IV → 生成密钥流 → 异或解出明文
    """
    if len(srtp_pkt) < 12 + 10:
        raise ValueError("SRTP 包太短（至少要 12 头 + 10 标签）")

    # ---- ① 从明文头里读 SSRC / SEQ ----
    seq = (srtp_pkt[2] << 8) | srtp_pkt[3]
    ssrc = (srtp_pkt[8] << 24) | (srtp_pkt[9] << 16) | \
           (srtp_pkt[10] << 8) | srtp_pkt[11]

    # ---- ② 派生会话密钥 ----
    k_e = srtp_prf(master_key, master_salt, 0x00, 16)
    k_a = srtp_prf(master_key, master_salt, 0x01, 20)
    k_s = srtp_prf(master_key, master_salt, 0x02, 14)

    # ---- ③ 验证认证标签 ----
    tag_len = 10                       # HMAC-SHA1-80
    body = srtp_pkt[:-tag_len]         # 不含标签的部分
    got_tag = srtp_pkt[-tag_len:]

    # ★★ 认证消息的拼接顺序：M = packet ‖ ROC_be32
    #
    # 依据是 libsrtp 的实现（srtp/srtp.c:2432-2445，protect 路径）：
    #
    #     srtp_auth_update(rtp_auth, auth_start, *pkt_octet_len);   ← 先喂【整包】
    #     srtp_auth_compute(rtp_auth, (uint8_t *)&est, 4, auth_tag); ← 再喂【ROC】
    #
    # 而 crypto/hash/hmac.c 的 srtp_hmac_compute() 内部是：
    #     srtp_hmac_update(state, message, msg_octets);   ← 续用同一个上下文
    #     srtp_sha1_final(&state->ctx, H);                ← 不重置！
    #
    # 所以最终哈希的输入是：【整包】后面接上【ROC】，不是相反。
    #
    # ★ 这里的 est 已经不是原始包索引了 —— 上游做过一次移位：
    #       est = be64_to_cpu(est << 16);     // est = ROC<<16 | SEQ
    #   移位后内存里的 8 字节是：
    #       [ROC_be32 (4B)][SEQ_be16 (2B)][0x00 0x00]
    #   而认证只取了【前 4 字节】→ 正好就是 ROC 的大端表示。
    #
    # ⚠️ 这条极易搞反：RFC 3711 §4.2 的文字描述容易让人以为 ROC 在前。
    #    但【与 libsrtp / 浏览器互通】才是硬标准，必须按实现的字节顺序。
    roc_be = roc.to_bytes(4, 'big')
    expect_tag = hmac.new(k_a, body + roc_be, hashlib.sha1).digest()[:tag_len]

    if not hmac.compare_digest(got_tag, expect_tag):
        # 顺便算另一种顺序，便于诊断（若它对上，说明实现与 libsrtp 不同）
        alt_tag = hmac.new(k_a, roc_be + body,
                           hashlib.sha1).digest()[:tag_len]
        hint = ""
        if hmac.compare_digest(got_tag, alt_tag):
            hint = ("\n    ★ 注意：'ROC‖packet' 这个顺序对上了。\n"
                    "      这说明 C 侧用的不是 libsrtp 的默认拼接顺序 ——\n"
                    "      与浏览器互通时会有问题，需要查 C 侧调用。")
        raise ValueError(
            "认证标签不匹配！\n"
            "      期望(packet‖ROC): %s\n"
            "      实际:            %s\n"
            "      (ROC‖packet) 为: %s%s\n"
            "    → 说明 密钥派生 / ROC 值 / 认证范围 有问题"
            % (binascii.hexlify(expect_tag).decode(),
               binascii.hexlify(got_tag).decode(),
               binascii.hexlify(alt_tag).decode(), hint))

    # ---- ④ 解密 payload ----
    hdr_len = 12
    payload_ct = body[hdr_len:]        # 密文 payload（头保持明文）

    iv = build_iv(k_s, ssrc, roc, seq)
    ks = aes_cm_keystream(k_e, iv, len(payload_ct))

    payload_pt = bytes(a ^ b for a, b in zip(payload_ct, ks))

    return body[:hdr_len] + payload_pt


# ==============================================================================
#  main
# ==============================================================================

def read_hex_file(path: str) -> bytes:
    with open(path, 'r') as f:
        return binascii.unhexlify(f.read().strip())


def main():
    if len(sys.argv) < 4:
        print(__doc__)
        print("用法: python3 %s <km.hex> <pkt.hex> <plain.hex>" % sys.argv[0])
        return 2

    km_path, pkt_path, plain_path = sys.argv[1], sys.argv[2], sys.argv[3]

    print("=" * 62)
    print("  DTLS-SRTP 交叉验证 —— 独立实现（Python 手写 RFC 3711）")
    print("=" * 62)

    material = read_hex_file(km_path)
    srtp_pkt = read_hex_file(pkt_path)
    plain_expect = read_hex_file(plain_path)

    # ★ 先自检 PRF —— 把"密钥派生错"与"拼接顺序错"这两个变量分离开
    prf_ok = selftest_prf()
    if not prf_ok:
        print("\n⚠️  PRF 本身就有错，后面的失败可能全是它引起的。"
              "先修 PRF。")
        return 1

    print("\n输入：")
    print("  密钥材料 : %d 字节  %s" % (len(material),
                                        binascii.hexlify(material).decode()))
    print("  密文包   : %d 字节  %s" % (len(srtp_pkt),
                                        binascii.hexlify(srtp_pkt).decode()))
    print("  期望明文 : %d 字节  %s" % (len(plain_expect),
                                        binascii.hexlify(plain_expect).decode()))

    ok = True

    # ---------------------------------------------------------------- 步骤 1
    print("\n[1] 独立拆分密钥材料（验证 C 侧偏移是否与 RFC 一致）")
    try:
        send_key = extract_direction_key(material, for_send=True, is_server=True)
        master_key = send_key[:16]
        master_salt = send_key[16:]
        print("    server 发送方向 key  : %s"
              % binascii.hexlify(master_key).decode())
        print("    server 发送方向 salt : %s"
              % binascii.hexlify(master_salt).decode())
    except Exception as e:
        print("    ✗ 拆分失败：%s" % e)
        return 1

    # ---------------------------------------------------------------- 步骤 2
    print("\n[2] 派生会话密钥（RFC 3711 §B.3，label 0x00/0x01/0x02）")
    k_e = srtp_prf(master_key, master_salt, 0x00, 16)
    k_a = srtp_prf(master_key, master_salt, 0x01, 20)
    k_s = srtp_prf(master_key, master_salt, 0x02, 14)
    print("    k_e (加密密钥, 16B): %s" % binascii.hexlify(k_e).decode())
    print("    k_a (认证密钥, 20B): %s" % binascii.hexlify(k_a).decode())
    print("    k_s (session salt) : %s" % binascii.hexlify(k_s).decode())

    # ---------------------------------------------------------------- 步骤 3
    print("\n[3] 构造 IV（RFC 3711 §4.1.1）")
    seq = (srtp_pkt[2] << 8) | srtp_pkt[3]
    ssrc = (srtp_pkt[8] << 24) | (srtp_pkt[9] << 16) | \
           (srtp_pkt[10] << 8) | srtp_pkt[11]
    roc = 0     # 第一个包，ROC=0
    iv = build_iv(k_s, ssrc, roc, seq)
    print("    从明文头读出： SSRC=0x%08X  SEQ=%d  ROC=%d" % (ssrc, seq, roc))
    print("    IV = %s" % binascii.hexlify(iv).decode())

    # ---------------------------------------------------------------- 步骤 4
    print("\n[4] 验证认证标签 + 解密（这是真正的考验）")
    try:
        plain_got = srtp_unprotect(master_key, master_salt, srtp_pkt, roc)
    except Exception as e:
        print("    ✗ 失败：%s" % e)
        return 1

    print("    ✅ 认证标签验证通过 —— 密钥派生 + HMAC 范围 都正确")
    print("    ✅ 解密完成")
    print("       解得明文: %s" % binascii.hexlify(plain_got).decode())

    # ---------------------------------------------------------------- 步骤 5
    print("\n[5] 逐字节对比明文")
    if plain_got == plain_expect:
        print("    ✅ 完全一致（%d 字节逐字节相同）" % len(plain_got))
    else:
        ok = False
        print("    ✗ 不一致！")
        print("       期望: %s" % binascii.hexlify(plain_expect).decode())
        print("       实际: %s" % binascii.hexlify(plain_got).decode())
        # 找出第一个不同的字节位置 —— 这能提示是"头部起点"还是"密钥流"问题
        for i in range(min(len(plain_got), len(plain_expect))):
            if plain_got[i] != plain_expect[i]:
                print("       第一个不同的字节在第 %d 位（0x%02X vs 0x%02X）"
                      % (i, plain_got[i], plain_expect[i]))
                break

    # ---------------------------------------------------------------- 负路径
    print("\n[6] 负路径：错误的 ROC 必须被拒绝（防止'碰巧对上'）")
    try:
        srtp_unprotect(master_key, master_salt, srtp_pkt, roc + 1)
        print("    ✗ ROC 错了竟然还能通过 —— 认证范围有问题！")
        ok = False
    except ValueError:
        print("    ✅ ROC+1 被正确拒绝（认证确实覆盖了 ROC）")

    # ---------------------------------------------------------------- 结论
    print("\n" + "=" * 62)
    if ok:
        print("  ✅ 交叉验证通过")
        print("=" * 62)
        print("")
        print("  这意味着：我们设备端加密的 SRTP 包，任何【符合 RFC 3711")
        print("  的独立实现】都能解开 —— 包括浏览器的 libwebrtc。")
        print("")
        print("  证明了：")
        print("    · RFC 5764 §4.2 的 60 字节拆分偏移正确（含 salt 的不连续）")
        print("    · RFC 3711 §B.3 的密钥派生（已单独用附录 B.3 官方向量自检）")
        print("    · IV 构造与 AES-CM 密钥流位置正确")
        print("    · 认证标签的范围（整包 ‖ ROC）正确，且确实覆盖 ROC")
        return 0
    else:
        print("  ✗ 交叉验证失败 —— 见上面细节")
        print("=" * 62)
        return 1


if __name__ == '__main__':
    sys.exit(main())
