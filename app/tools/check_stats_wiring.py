#!/usr/bin/env python3
"""
check_stats_wiring.py —— 检查 stats 字段是否在所有消费者里都被处理

============================ 为什么需要这个脚本 ============================

本项目**三次**踩了同一类坑：给 `webrtc_session_stats_t` 加了字段，
却漏了某个"消费者"—— 于是 status 里永远是 0，而 0 会被误读成
"功能没工作"，导致去排查完全无关的地方。

| # | 漏的地方 | 误判成的现象 |
|---|---|---|
| ① | `webrtc_http.c` 的单会话 JSON | 板子跑 multi，新字段看不到 |
| ② | `webrtc_server.c` 的 ACC() 聚合 | `estimate`/`thresh` 永远是 0 → 以为"梯度完全没工作" |
| ③ | 同上（`u32_nack_buf_slots` 等瞬态字段）| 以为"nack_buffer 从未被写入" |

★ 这个脚本把"字段是否被处理"变成**可机械检查**的，避免再靠人眼。

============================ 检查什么 ============================

`webrtc_session_stats_t` 的每个字段，必须在以下 **3 处**出现：

    ① `lib/net/webrtc/session/webrtc_session.c` 的 `webrtc_session_get_stats()`
       —— 赋值的源头（否则永远是 memset 的 0）

    ② `lib/net/webrtc/server/webrtc_server.c` 的聚合
       —— 要么在 `ACC(...)` 里（累加型），要么显式拷贝（瞬态型）

    ③ `lib/net/webrtc/http/webrtc_http.c` 的**两处** JSON
       —— multi 模式 + 单会话模式

⚠️ 例外：`kbps` 之类的"仅由调用方填"的字段可以豁免（见 EXEMPT）。

用法：
    python3 tools/check_stats_wiring.py
    # 退出码 0 = 全部一致；1 = 有遗漏
"""

import re
import sys
import os

# ---- 相对项目根的路径 ----
FILES = {
    "header": "lib/net/webrtc/session/webrtc_session.h",
    "get_stats": "lib/net/webrtc/session/webrtc_session.c",
    "aggregate": "lib/net/webrtc/server/webrtc_server.c",
    "http": "lib/net/webrtc/http/webrtc_http.c",
}

# ---- 豁免字段：这些不需要全链路（写明理由，避免被当成"漏了"）----
EXEMPT = {
    # 以下字段【有意】不出现在 HTTP JSON 里（不是遗漏）
    "u64_answer_built":        "不在 status 里输出（无排障价值）",
    "u64_answer_build_failed": "同上（只看 offer_received / parse_failed 就够）",
    "u64_dtls_attempts":       "同上（dtls_ok / dtls_failed 已足够）",
    "u64_srtcp_failed":        "同上（recv_srtcp 已足够）",
}

# ---- ★ JSON key 覆盖表 ----
#
#  ⚠️ 有些字段在 JSON 里用的 key 与"去类型前缀"不同，
#     必须显式声明 —— 否则检查器会误报。
#   ★ 但更重要的是：**这个表本身就是"命名是否一致"的审计结果**。
#     如果某个字段在 multi 与 single 两处用了**不同**的 key，
#     说明代码里有不一致（客户端会困惑）→ 应该修正代码，而不是加进这个表。
JSON_KEY_OVERRIDE = {
    # 字段名 : JSON key
    "u64_twcc_packets_ok":    "twcc_pkts_ok",     # ★ 代码里用的是短名
    "u64_twcc_packets_lost":  "twcc_pkts_lost",
    "u64_gcc_over_count":     "gcc_over",          # ★ 故意短名（旧字段沿用）
    "u64_gcc_under_count":    "gcc_under",
    "u64_gcc_send_hist_miss": "send_hist_miss",
    "u64_nack_buf_stored":    "nackbuf_stored",
    "u64_nack_buf_evicted":   "nackbuf_evicted",
    "u64_nack_buf_hit":       "nackbuf_hit",
    "u32_nack_buf_slots":     "nackbuf_slots",

    # ★ 未命中原因分解（关卡 9 NACK 排障，见 webrtc_session.h 的说明）
    "u64_nack_buf_miss_never": "nackbuf_miss_never",
    "u64_nack_buf_miss_old":   "nackbuf_miss_old",
    "u64_nack_buf_miss_new":   "nackbuf_miss_new",
    "u64_nack_buf_miss_len":   "nackbuf_miss_len",
    "u32_nack_buf_miss_slot_seq": "nackbuf_miss_slot_seq",

    # ★ 丢包注入统计（排障用）
    "u64_fake_loss_dropped":   "fake_loss_dropped",
    "u64_pacer_send_errors":  "pacer_send_errors",
    "u32_pacer_queue_len":    "pacer_queue",
    "u32_last_sent_seq":      "last_sent_seq",
    "u32_last_nack_req_seq":  "last_nack_req_seq",
}


def read(path):
    with open(path, "r", encoding="utf-8") as f:
        return f.read()


def extract_struct_fields(text, struct_name):
    """从 typedef struct { ... } struct_name; 里抽出字段名"""
    # 找到结构体起止
    m = re.search(
        r"typedef\s+struct\s*\{(.*?)\}\s*" + re.escape(struct_name) + r"\s*;",
        text,
        re.S,
    )
    if not m:
        return []

    body = m.group(1)
    fields = []

    # 逐行找 "类型 名字;"（忽略注释行和函数指针）
    for line in body.splitlines():
        # 去掉行注释
        line = re.sub(r"/\*.*?\*/", "", line)
        line = re.sub(r"//.*$", "", line)
        line = line.strip()

        if not line or line.startswith("*") or "(" in line:
            continue

        # 形如 "uint64_t u64_xxx;" 或 "uint32_t u32_xxx;"
        m2 = re.match(r"^[A-Za-z_][A-Za-z0-9_]*\s+([A-Za-z_][A-Za-z0-9_]*)\s*;", line)
        if m2:
            fields.append(m2.group(1))

    return fields


def main():
    # 脚本在 app/tools/ 下 -> 项目根是 app/
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    os.chdir(root)

    for k, v in FILES.items():
        if not os.path.exists(v):
            print(f"[!] 缺文件：{v}")
            return 1

    header = read(FILES["header"])
    fields = extract_struct_fields(header, "webrtc_session_stats_t")

    if not fields:
        print("[!] 没解析出字段 —— 结构体名或格式变了？")
        return 1

    print(f"webrtc_session_stats_t 共 {len(fields)} 个字段\n")

    texts = {k: read(v) for k, v in FILES.items() if k != "header"}

    # ---- 逐处检查 ----
    #
    #  ⚠️ 关键：JSON 的 key 是**去掉类型前缀**的字段名！
    #     字段 `u64_nack_requested`  ->  JSON key `"nack_requested"`
    #     （见 webrtc_http.c 里的写法）
    #  所以检查 JSON 时要用去前缀后的名字。
    def json_key(field):
        if field in JSON_KEY_OVERRIDE:
            return JSON_KEY_OVERRIDE[field]
        for pfx in ("u64_", "u32_", "s64_", "s32_", "u16_", "s16_", "u8_", "s8_",
                    "f32_", "f64_", "b_"):
            if field.startswith(pfx):
                return field[len(pfx):]
        return field

    problems = []

    def count_occurrences(text, name):
        return len(re.findall(r"\b" + re.escape(name) + r"\b", text))

    for f in fields:
        if f in EXEMPT:
            continue

        miss = []
        key = json_key(f)

        # ① 源头：get_stats 里必须出现（否则永远是 memset 的 0）
        if count_occurrences(texts["get_stats"], f) == 0:
            miss.append("get_stats(源头赋值)")

        # ② 聚合：ACC(f) 或 显式 f 出现
        if count_occurrences(texts["aggregate"], f) == 0:
            miss.append("server 聚合")

        # ③ http：两处 JSON 的【参数列表】各出现一次 -> 共 2 次
        #    ★ 这里只检查参数列表（用字段全名），因为 JSON key 是去前缀的
        n_http = count_occurrences(texts["http"], f)
        if n_http < 2:
            miss.append(f"http JSON 参数（只 {n_http} 次，应 2：multi + single）")

        # ④ http：JSON key 也要出现（否则字段传了但没输出）
        # ⚠️ C 源码里的 JSON key 写作  \\"name\\"  （转义引号）
        #    用 "在源码里查找 name 且前后是转义引号" 的方式匹配
        esc_q = chr(92) + '"'          # 即两个字符： 反斜杠 引号
        pattern = esc_q + key + esc_q
        n_key = texts["http"].count(pattern)
        if n_key < 2:
            miss.append("http JSON key " + key + " (found " + str(n_key) + ", need 2)")

        if miss:
            problems.append((f, miss))

    # ---- 报告 ----
    if not problems:
        print("\033[32m✅ 全部字段在三处消费者里都已处理\033[0m")
        return 0

    print(f"\033[31m✗ {len(problems)} 个字段有遗漏：\033[0m\n")
    for f, miss in problems:
        print(f"  {f}")
        for m in miss:
            print(f"      ✗ 缺：{m}")

    print()
    print("  ⚠️ 这类遗漏的症状是「status 里永远是 0」——")
    print("     而 0 会被误读成「功能没工作」，导致排查完全无关的方向。")
    print("  ★ 检查清单（本项目 3 处）：")
    print("     ① webrtc_session.c 的 webrtc_session_get_stats()")
    print("     ② webrtc_server.c 的 ACC() / 瞬态字段拷贝")
    print("     ③ webrtc_http.c 的 multi JSON + 单会话 JSON")

    return 1


if __name__ == "__main__":
    sys.exit(main())
