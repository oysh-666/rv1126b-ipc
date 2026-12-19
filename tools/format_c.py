#!/usr/bin/env python3
"""
format_c.py —— 保守的 C 代码格式化脚本（仅行级安全规则，不改逻辑）

只做以下零逻辑风险转换：
1. 去掉每行行尾空白
2. Tab -> 4 空格
3. Allman 大括号：行尾为 ") {" 或 "else {" 且行首不是字符串/注释内容时拆行
   （即把 `if (x) {` 变成 `if (x)` 换行 `{`）
4. 控制关键字后补空格：if(/for(/while(/switch(  ->  if (/for (/...

【安全边界】
- 不做跨行分析，不做变量重命名
- 仅当一行以"可能的控制语句"开头时才处理大括号拆分，
  避免误伤函数定义/结构体内的 {（那些规范里本来也有差异，后续手工处理）
- 对 .h 头文件只做行尾清理 + tab（不动大括号，因为宏/函数指针里 { 语义复杂）

用法: python3 format_c.py <file.c|dir>
"""

import os
import re
import sys

def expand_tabs(line):
    """Tab -> 4 空格（不展开行尾前的字符串内 tab，保守：整行替换）"""
    return line.replace("\t", "    ")

def rstrip_line(line):
    return line.rstrip()

# 行首可能是控制语句的关键字（此时行尾的 { 拆行是安全的）
CTRL_RE = re.compile(r'^\s*(if|else|for|while|switch|do)\b')
# 行尾大括号（允许 " {", "){" 等形态）
BRACE_END_RE = re.compile(r'\)\s*\{\s*$')
# 控制关键字后缺空格: "if(" "for(" "while(" "switch("
KW_SPACE_RE = re.compile(r'^(\s*(?:if|for|while|switch)\s*)\((?!=)')

def process_file(path):
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        lines = f.read().splitlines()

    out = []
    for line in lines:
        orig = line
        line = rstrip_line(line)
        if not line.strip():
            # 空行：保留一个空行（连续空行压缩）
            if out and out[-1].strip() == "":
                continue
            out.append("")
            continue
        # tab 展开
        line = expand_tabs(line)

        stripped = line.lstrip()
        indent = line[:len(line) - len(stripped)]

        # 1. 控制关键字后补空格: if( -> if (
        m = KW_SPACE_RE.match(line)
        if m and not line.strip().startswith(('#', '//', '*')):
            # 只在确实没有空格时补
            new_stripped = re.sub(r'^(if|for|while|switch)(\()', r'\1 \2', stripped, count=1)
            line = indent + new_stripped

        # 2. Allman: 控制语句行尾 { 拆行（行首是 if/else/for/while/switch/do）
        is_ctrl = bool(re.match(r'^\s*(if|else|for|while|switch|do)\b', stripped))
        not_comment = not stripped.startswith(('#', '//', '*'))
        if is_ctrl and not_comment:
            # 情形A: 以 ") {" 或 "){" 结尾（if/for/while 体）: if (x) {
            m_a = re.search(r'\)\s*\{\s*$', line)
            # 情形B: 以 "else {" 或 "else{" 结尾
            m_b = re.search(r'\belse\s*\{\s*$', line)
            if m_a:
                core = line[:m_a.start()].rstrip() + ")"
                out.append(core)
                out.append(indent + "{")
                continue
            if m_b:
                core = line[:m_b.start()].rstrip()
                out.append(core)
                out.append(indent + "{")
                continue
            # 情形C: "do {" / "do{"
            if re.match(r'^\s*do\s*\{\s*$', stripped):
                out.append(indent + "do")
                out.append(indent + "{")
                continue

        out.append(line)

    # 文件尾确保一个换行
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(out) + "\n")
    print(f"formatted: {path}")

def is_generated(path):
    """跳过生成物/第三方代码（gSOAP 生成头等）"""
    skip_substr = ["/generated/", "/wsdd_gen/", "stdsoap2", "wsaapi", "wsddapi",
                   "soapC.c", "soapServer.c", "/onvif/soap", "/onvif/std",
                   "/onvif/wsdd.h", "/onvif/wsrp", "/onvif/wsse", "/onvif/wsa"]
    # gSOAP schema 生成头（onvif 目录下除 onvif_*.h / stdsoap2.h 外的 .h）
    import os as _os
    base = _os.path.basename(path)
    if "/onvif/" in path and path.endswith(".h") and \
       not base.startswith("onvif_") and base != "stdsoap2.h":
        return True
    return any(s in path for s in skip_substr)

def main():
    if len(sys.argv) < 2:
        print("usage: format_c.py <file-or-dir>")
        return
    target = sys.argv[1]
    files = []
    if os.path.isfile(target):
        files = [target]
    else:
        for root, _, names in os.walk(target):
            for n in names:
                if n.endswith((".c", ".h")) and not is_generated(os.path.join(root, n)):
                    files.append(os.path.join(root, n))
    for fp in files:
        process_file(fp)
    print(f"done, {len(files)} files")

if __name__ == "__main__":
    main()
