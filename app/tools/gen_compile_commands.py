#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
@file    gen_compile_commands.py
@brief   为 media_main 工程生成 compile_commands.json（供 clangd / cpptools 索引）

────────────────────────────────────────────────────────────────────────────
为什么不用 bear / compiledb
────────────────────────────────────────────────────────────────────────────
本工程是**裸 Makefile**（不是 CMake），bear 那类工具靠 LD_PRELOAD 拦截
execve 来记录编译命令。它有两个缺点：

  ① 要完整跑一遍编译（或 make clean 后重跑），索引才能全 —— 为了"点一个
     函数能跳转"而重编整个工程，代价太大；
  ② 本工程用交叉工具链，bear 会把 `aarch64-...-gcc` 的原样命令记下来。
     这本身没问题，但一旦工程里出现"条件编译 / 变量覆盖"，
     拦截到的只是**本次**的那一套，与源码里可能的其他分支不一致。

改为**直接从 Makefile 的变量生成**：Makefile 里的 SRCS / CFLAGS / INCLUDES
本来就是"唯一权威"，脚本只是把它翻译成 JSON。好处：

  · 不用编译，秒级生成；
  · 改了 Makefile（加源文件、加 -I）只要重新 make compile_commands 即可，
    不会出现"索引说能跳、实际编不过"的漂移；
  · 源码位置、头文件搜索路径、宏定义与真实编译**逐字一致**。

────────────────────────────────────────────────────────────────────────────
为什么要把旧项目的索引一起合并（--extra-db / --workspace-out）
────────────────────────────────────────────────────────────────────────────
本工作区（/home/oysh）下有多个工程：新项目 rv1126b-ipc、旧项目
smart-camera-platform/backend。VS Code 的 C/C++ 扩展在**工作区根目录**
找 compile_commands.json，只会自动加载**一个**。

若把根目录那个直接换成新项目的索引，旧项目的文件就失去索引；
反之亦然。所以这里做**合并**：新项目条目在前（同名文件以新项目为准），
旧项目条目追加 —— 两边的文件都能跳转，用户不用切换配置。
"""

import argparse
import json
import os
import sys


def split_flags(text):
    """按空白切分编译参数。

    ★ 本工程的 CFLAGS / INCLUDES 里没有含空格的路径，所以简单切分就够。
      若将来出现带空格的路径，这里要换成 shlex.split —— 但那时
      Makefile 本身也得给路径加引号，属于同一处修改，不会漏。
    """
    return [tok for tok in text.split() if tok]


def build_entries(cc, cflags, includes, sources, directory):
    """把 Makefile 变量翻译成 compile_commands.json 的条目列表。

    ★ 同时输出 command 与 arguments：前者兼容性最好（老工具只认它），
      后者免去 shell 转义歧义。官方规范里两者同时存在时以 arguments 为准，
      所以不会冲突。
    """
    common = [cc] + cflags + includes
    entries = []

    for src in sources:
        abs_src = os.path.abspath(src)

        # 源文件不存在就跳过：Makefile 里的 SRCS 可能含"计划中但还没写"的
        # 文件，硬塞进去会让索引工具报一堆 "file not found" 噪音。
        if not os.path.isfile(abs_src):
            print("  skip (not found): %s" % abs_src, file=sys.stderr)
            continue

        args = common + ["-c", abs_src, "-o", "/dev/null"]
        entries.append({
            "directory": directory,
            "file": abs_src,
            "arguments": args,
            # 路径无空格，直接空格连接即可（见 split_flags 的说明）
            "command": " ".join(args),
        })

    return entries


def load_extra(path):
    """读取一个已有的 compile_commands.json，失败时返回空表（不中断生成）。"""
    try:
        with open(path, "r", encoding="utf-8") as fp:
            data = json.load(fp)
        if isinstance(data, list):
            return data
        print("  warn: %s 不是条目数组，忽略" % path, file=sys.stderr)
    except (OSError, ValueError) as exc:
        print("  warn: 读取 %s 失败（%s），忽略" % (path, exc), file=sys.stderr)
    return []


def main():
    parser = argparse.ArgumentParser(
        description="生成 media_main 的 compile_commands.json")
    parser.add_argument("--cc", required=True, help="编译器绝对路径")
    parser.add_argument("--cflags", default="", help="CFLAGS 原文")
    parser.add_argument("--includes", default="", help="-I 列表原文")
    parser.add_argument("--directory", default=".", help="工作目录（JSON 的 directory 字段）")
    parser.add_argument("--out", required=True, help="输出路径（新项目自己的索引）")
    parser.add_argument("--extra-db", action="append", default=[],
                        help="额外合并进来的索引（可重复，如旧项目）")
    parser.add_argument("--workspace-out", default="",
                        help="把（新项目 + extra-db）合并写到这个路径，"
                             "给 VS Code 在工作区根目录自动加载")
    parser.add_argument("sources", nargs="+", help="源文件列表（绝对路径）")
    opt = parser.parse_args()

    directory = os.path.abspath(opt.directory)

    entries = build_entries(
        opt.cc,
        split_flags(opt.cflags),
        split_flags(opt.includes),
        opt.sources,
        directory,
    )

    with open(opt.out, "w", encoding="utf-8") as fp:
        json.dump(entries, fp, indent=2, ensure_ascii=False)
        fp.write("\n")
    print("  wrote %d entries -> %s" % (len(entries), opt.out))

    if not opt.workspace_out:
        return 0

    # ---- 合并：新项目条目优先（同 file 的旧条目丢弃）----
    merged = list(entries)
    seen = {entry.get("file") for entry in merged}

    for db_path in opt.extra_db:
        extra = load_extra(db_path)
        added = 0
        for entry in extra:
            key = entry.get("file")
            # ★ 用 file 去重而不是"整体覆盖"：同一个 .c 在两个索引里
            #   只应留一份，且应当留**当前在用的**（新项目）那一份。
            if key in seen:
                continue
            seen.add(key)
            merged.append(entry)
            added += 1
        print("  merged +%d from %s" % (added, db_path))

    with open(opt.workspace_out, "w", encoding="utf-8") as fp:
        json.dump(merged, fp, indent=2, ensure_ascii=False)
        fp.write("\n")
    print("  wrote %d entries -> %s (workspace root)" % (len(merged),
                                                         opt.workspace_out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
