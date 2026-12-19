#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
@file    gen_offer_fixture.py
@brief   从真实抓包的 offer.sdp 生成 C 语言夹具头（tests/unit/net/wrtc/offer_fixture.h）

用法：
    python3 tools/net/wrtc/gen_offer_fixture.py [--src <offer.sdp>] [--dst <header.h>]

★ 为什么"生成"而不是把 SDP 读文件：
  单测要能在任何目录、任何机器上跑（CI、板端、别人的机器）。
  依赖相对路径读文件会在"cd 到别处执行"时静默失败 ——
  而失败方式是"测试通过但什么都没测"，比报错更危险。
  编译进二进制就没有这个问题。

★ 为什么用真实抓包而不是手搓 SDP：
  真实 offer 里有 10 条 H264/90000、39 个 payload、CRLF、video 在 m-line 1。
  手搓的简化版会把这些全部抹平，于是测不出任何真实问题。
"""

import argparse
import os
import sys

DEFAULT_SRC = "/home/oysh/rv1126b-ipc/docs/webrtc-sdp-抓包/offer.sdp"
DEFAULT_DST = "tests/unit/net/wrtc/offer_fixture.h"

HEADER_TMPL = '''/**
 * @file    offer_fixture.h
 * @brief   真实 Chrome offer SDP 夹具（★ 不要手改，用脚本重新生成）
 * @author  自动生成
 * @date    {date}
 *
 * 来源：{src}
 *       {nbytes} 字节 / {nlines} 行，换行符 = {eol}
 *
 * ★★ 为什么必须在测试里用**真实**的 offer，而不是手搓一个简化版：
 *
 *   手搓的"最小 SDP"会漏掉真实数据里最容易出错的特征：
 *     · video 段里有 **10 条 H264/90000**（不同 profile-level-id
 *       与 packetization-mode 的各种组合）
 *     · 一共 **39 个 payload type**，H264 只是其中一部分
 *     · 每行都是 **CRLF** 结尾（不是 LF）
 *     · m-line 顺序是 audio(0) → video(1)，即 video 不在首位
 *     · 前面还有若干 RTX（与各自 codec 配对）
 *
 *   实测结果：正是这个"10 条 H264"，让原实现返回了 pt=121（最后一条），
 *   而设备 answer 里协商的是 103（第一条）—— 手搓的简化 SDP 抓不到它。
 *
 * ⚠️ 重新生成：
 *     python3 tools/net/wrtc/gen_offer_fixture.py
 */

#ifndef OFFER_FIXTURE_H_
#define OFFER_FIXTURE_H_

/** 真实 Chrome offer 原文（{nbytes} 字节，{eol}）*/
static const char *const g_psz_offer_sdp =
'''


def c_escape(line: str) -> str:
    return line.replace("\\", "\\\\").replace('"', '\\"')


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default=DEFAULT_SRC)
    ap.add_argument("--dst", default=DEFAULT_DST)
    ap.add_argument("--date", default="")
    opt = ap.parse_args()

    if not os.path.exists(opt.src):
        sys.stderr.write("源文件不存在: %s\n" % opt.src)
        return 1

    raw = open(opt.src, "rb").read().decode("utf-8")
    if not raw.endswith("\r\n"):
        sys.stderr.write("★ 期望 CRLF 换行的真实抓包，实际末尾不是 \\r\\n\n")
        return 1

    lines = [ln for ln in raw.split("\r\n") if ln != ""]

    import datetime
    date = opt.date or datetime.date.today().isoformat()

    body = [HEADER_TMPL.format(src=opt.src, nbytes=len(raw),
                               nlines=len(lines), eol="CRLF", date=date)]
    for ln in lines:
        body.append('    "%s\\r\\n"\n' % c_escape(ln))

    body.append("    ;\n\n#endif /* OFFER_FIXTURE_H_ */\n")

    os.makedirs(os.path.dirname(opt.dst) or ".", exist_ok=True)
    with open(opt.dst, "w", encoding="utf-8") as f:
        f.write("".join(body))

    print("生成 %s（%d 字节 / %d 行）" % (opt.dst, len(raw), len(lines)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
