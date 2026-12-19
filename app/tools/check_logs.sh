#!/bin/sh
# ==============================================================================
# check_logs.sh —— 校验日志字符串是纯 ASCII 英文
# ==============================================================================
#
# 规范见 docs/日志规范.md。本脚本是**唯一**能防止规范腐化的手段 ——
# 只写在文档里的约定，三周后就没人记得了。
#
#   用法：
#     sh tools/check_logs.sh          # 只报违规，有违规则退出码 1
#     sh tools/check_logs.sh -v       # 额外列出扫描了哪些文件
#
#   ★ 为什么不检查 C 注释：
#     注释用中文是**刻意的**（规范第 1 节④）—— 注释给自己人看，
#     日志给所有人看。混在一起检查会逼人删掉有价值的注释。
#
#   ★ 为什么不扫描 printf：
#     `media_config.c` 的 --help 与 `ota_app.c` 的 status 输出是**给人
#     直接读的 CLI 文案**，保留中文更可用（规范第 5 节）。
#     只检查真正落到日志的 CAM_LOG* / srv_log。
#
#   ★ 为什么用 python3 而不是 grep：
#     BusyBox 的 grep 不支持 -P，而 GNU grep -P 的 `[^\x00-\x7F]`
#     在不同 locale 下行为不一致（LC_ALL=C 时按字节，UTF-8 时按字符）。
#     python3 按**字节**判断是唯一明确的做法，且开发机一定有。
#     ⚠️ 本脚本只在**开发机**跑（单测/CI），不在板子上跑，所以可以用 python3。
# ==============================================================================

set -u

APP_DIR=$(cd "$(dirname "$0")/.." && pwd)
cd "$APP_DIR" || exit 1

VERBOSE=0
if [ "${1:-}" = "-v" ]; then
    VERBOSE=1
fi

echo "================================================"
echo "  日志 ASCII 校验（docs/日志规范.md）"
echo "================================================"

python3 - "$VERBOSE" <<'PYEOF'
# -*- coding: utf-8 -*-
"""
逐行扫描 C 源码，找出 CAM_LOG(...) / srv_log(...) 里含有非 ASCII 字节的语句。

★ 为什么按**字节**而不是按字符判断：
  规范要求的是"字符串里不许出现 0x80 以上的字节"。按字符判断需要
  正确解码 UTF-8，而源文件一旦有一处编码问题就会整体解码失败 ——
  那时我们反而看不到真正的违规位置。
  按字节判断：**任何** >= 0x80 的字节就是违规，无需解码，不会漏。
"""

import os
import sys

VERBOSE = (len(sys.argv) > 1 and sys.argv[1] == "1")

# ---- 扫描范围 ----
SCAN_DIRS = ["lib", "src", "third_party"]

# ---- 白名单：CLI 文案，保留中文（规范第 5 节）----
# 只影响 printf/fprintf；这两个文件里的 CAM_LOG 仍然会被检查。
CLI_FILES = {
    "src/media/media_config.c",
    "src/ota/ota_app.c",
}

# ---- 只检查这两类宏（含 2026-12 新增的级别宏）----
LOG_CALLS = (
    "CAM_LOG(",
    "CAM_LOG_ERR(",
    "CAM_LOG_WARN(",
    "CAM_LOG_NOTICE(",
    "CAM_LOG_INFO(",
    "CAM_LOG_DEBUG(",
    "srv_log(",
)

# ---- 不做检查的目录（vendored 第三方代码，不是我们的风格责任）----
SKIP_DIRS = {
    "third_party/gst-sysroot",
    "third_party/gst-runtime",
    "third_party/cjson",       # 上游代码，不改
    "third_party/bsdiff",
    "third_party/speexdsp",
    "third_party/speexdsp-build",
}


def is_ascii(byte_chunk):
    """返回第一个非 ASCII 字节的位置（相对），全 ASCII 返回 -1"""
    for i, b in enumerate(byte_chunk):
        if b >= 0x80:
            return i
    return -1


def strip_line_comment(line_bytes):
    """
    去掉行尾的 `//` 注释。

    ★ 为什么需要：日志语句后面常跟行尾注释，注释里有中文是**允许**的。
       例：
           CAM_LOG("[http] !! bind failed: %s", strerror(errno));  // 端口被占
       不去掉的话会把合法的行判成违规。
    ⚠️ 只处理 `//`，不处理 `/* */`：块注释跨行，逐行扫描无法可靠识别。
       代价是"日志语句所在行的块注释开头"可能漏判 —— 但那属于极少数，
       且漏判方向是**误报**（会提示人看一眼），不会漏掉真违规。
       实际上 CAM_LOG 后面跟 `/* ... */` 的情况在本项目里没有。
    """
    idx = line_bytes.find(b"//")
    # ⚠️ 必须排除字符串里的 "//"（例如 URL "https://..."）
    #    简单判据：如果 "//" 在最后一个 '"' 之前，说明它在字符串内部，不是注释
    last_quote = line_bytes.rfind(b'"')
    if idx >= 0 and (last_quote < 0 or idx > last_quote):
        return line_bytes[:idx]
    return line_bytes


def strip_string_literals(line_bytes):
    """
    把 C 字符串字面量的**内容**替换成空，只保留引号。

    ★ 用途：判断"这条日志语句里有没有非 ASCII"时，我们需要看**字符串内容**；
       但判断"哪一部分是注释/代码"时需要忽略字符串内的 `//`。
       两个需求冲突，所以拆成两个函数各管一件事。
    """
    out = bytearray()
    in_str = False
    escaped = False
    for b in line_bytes:
        if escaped:
            escaped = False
            if not in_str:
                out.append(b)
            continue
        if b == 0x5C and in_str:      # 反斜杠
            escaped = True
            continue
        if b == 0x22:                 # 双引号
            in_str = not in_str
            out.append(b)
            continue
        if not in_str:
            out.append(b)
    return bytes(out)


def strip_comments(src_bytes):
    """
    把 C 源码里的**注释内容**全部换成空格（保留换行，行号不变）。

    ★ 为什么必须做这一步（踩到的）：
        `lib/log/cam_log.c` 的注释里有一句示例：

            /* 若调用方自己也写了（CAM_LOG("msg\\n")）会多出空白行 */

        `CAM_LOG("msg\\n")` 是**注释里的示例代码**，不是真日志。
        第一版脚本只处理 `//` 行注释，于是把它当成违规报了出来。
        ⇒ 必须先剥离 `/* ... */` 块注释。

    ★ 为什么要写成状态机而不是用正则：
        字符串字面量里可能含 `/*`（例如路径 "a/*/b"）或 `//`（URL）。
        正则会把它们误判成注释开头，导致**后面的真代码被当成注释跳过**
        —— 那是"漏检"，比误报危险得多。
        状态机按 C 词法规则走：字符串 > 注释 > 代码，优先级明确。

    ★ 保留换行符：这样每个字节的行号/列位置都不变，
      报违规时行号仍然准确。
    """
    out = bytearray()
    i = 0
    n = len(src_bytes)
    state = 0        # 0=代码 1=行注释 2=块注释 3=字符串 4=字符常量
    while i < n:
        b = src_bytes[i]
        nxt = src_bytes[i + 1] if (i + 1) < n else 0

        if 1 == state:                       # 行注释
            if b == 0x0A:                    # '\n'
                state = 0
                out.append(b)
            else:
                out.append(0x20)
            i += 1
            continue

        if 2 == state:                       # 块注释
            if b == 0x2A and nxt == 0x2F:    # "*/"
                out.append(0x20); out.append(0x20)
                i += 2
                state = 0
                continue
            out.append(b if b == 0x0A else 0x20)
            i += 1
            continue

        if 3 == state:                       # 字符串字面量
            out.append(b)
            if b == 0x5C:                    # 反斜杠：下一个字节原样保留
                if (i + 1) < n:
                    out.append(src_bytes[i + 1])
                    i += 2
                    continue
            elif b == 0x22:                  # '"'
                state = 0
            i += 1
            continue

        if 4 == state:                       # 字符常量
            out.append(b)
            if b == 0x5C:
                if (i + 1) < n:
                    out.append(src_bytes[i + 1])
                    i += 2
                    continue
            elif b == 0x27:                  # '\''
                state = 0
            i += 1
            continue

        # ---- state == 0：代码 ----
        if b == 0x2F and nxt == 0x2F:        # "//"
            out.append(0x20); out.append(0x20)
            i += 2
            state = 1
            continue
        if b == 0x2F and nxt == 0x2A:        # "/*"
            out.append(0x20); out.append(0x20)
            i += 2
            state = 2
            continue
        if b == 0x22:                        # '"'
            out.append(b)
            i += 1
            state = 3
            continue
        if b == 0x27:                        # '\''
            out.append(b)
            i += 1
            state = 4
            continue

        out.append(b)
        i += 1

    return bytes(out)


def main():
    violations = []
    scanned = 0

    for scan_dir in SCAN_DIRS:
        if not os.path.isdir(scan_dir):
            continue
        for root, dirs, files in os.walk(scan_dir):
            rel_root = root.replace(os.sep, "/")
            if rel_root in SKIP_DIRS:
                dirs[:] = []
                continue
            dirs[:] = [d for d in dirs if (rel_root + "/" + d) not in SKIP_DIRS]

            for fname in sorted(files):
                if not fname.endswith(".c"):
                    continue
                path = os.path.join(root, fname).replace(os.sep, "/")
                scanned += 1
                if VERBOSE:
                    print("  scan: %s" % path)

                try:
                    with open(path, "rb") as fh:
                        raw = fh.read()
                except OSError as exc:
                    print("  !! cannot read %s: %s" % (path, exc))
                    continue

                # ★ 先剥注释（保留换行，行号不变）。
                #   注释里出现 CAM_LOG("...") 的示例是**合法**的，
                #   不剥的话会把示例当成真日志误报。
                raw = strip_comments(raw)

                lines = raw.split(b"\n")
                # ★★★ 必须按**完整语句**扫描，不能逐行扫描。
                #
                # 我第一版是逐行扫的：只要某行含 "CAM_LOG(" 就检查那一行。
                # 这个做法有盲区 —— 多行日志的**续行**里没有 "CAM_LOG("，
                # 于是被直接跳过：
                #
                #     CAM_LOG("prefix is ascii here"
                #             "中文在这一行");     ← 漏检！
                #
                # 实测确实漏了一处（wrtc_bridge.c 里 HTTPS 提示的第二行）。
                # ⇒ 改为：从 "CAM_LOG(" 那一行起累积到**分号**为止，
                #   把整条语句当一个单元检查。违规行号报**首行**，
                #   便于直接跳转。
                # ══════════════════════════════════════════════════════
                idx = 0
                while idx < len(lines):
                    if not any(call.encode() in lines[idx] for call in LOG_CALLS):
                        idx += 1
                        continue

                    start = idx
                    stmt_parts = []
                    while idx < len(lines):
                        # ★ 去行尾注释要**按行**做（注释不可能跨行影响判断）
                        stmt_parts.append(strip_line_comment(lines[idx]))
                        if b";" in lines[idx]:
                            break
                        idx += 1

                    stmt = b"\n".join(stmt_parts)
                    idx += 1      # 下一轮从下一条语句开始

                    # 违规判据：整条语句（字符串内容 + 参数）里有非 ASCII
                    if is_ascii(stmt) >= 0:
                        text = stmt.decode("utf-8", "replace").strip()
                        violations.append((path, start + 1, text))

    print()
    if not violations:
        print("  \033[32m★ 全部通过：%d 个 .c 文件，日志语句均为纯 ASCII\033[0m"
              % scanned)
        return 0

    print("  \033[31m✗ 发现 %d 处中文/非 ASCII 日志\033[0m" % len(violations))
    print()
    for path, lineno, text in violations:
        print("  %s:%d" % (path, lineno))
        print("      %s" % text[:200])
    print()
    print("  规范：docs/日志规范.md")
    print("  提示：注释里可以写中文，只有日志字符串必须是英文。")
    return 1


sys.exit(main())
PYEOF
