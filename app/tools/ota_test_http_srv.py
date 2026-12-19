#!/usr/bin/env python3
"""
ota_test_http_srv.py —— 单测用的 HTTP 服务器（可控 Range 支持）

★ 为什么必须自己写，不能用 `python3 -m http.server`：

  `http.server.SimpleHTTPRequestHandler` **不支持 Range 请求**
  （实测 python 3.8.10：send_head 里没有任何 Range 处理代码）。
  而 OTA 下载模块的核心能力就是"断点续传"，它必须与一个
  **真正支持 206 Partial Content 的服务器**对话才能被验证。

  我一开始误以为标准库支持 Range，导致续传相关的断言全部失败 ——
  排查方向一度指向下载代码（以为是它发的 Range 头不对）。
  写这个脚本把"服务器侧行为"变成**显式可控的**，
  才能分清"代码错"与"环境不具备该能力"。

用法（由 test_ota_download.c fork+exec 调用）：
    python3 ota_test_http_srv.py <port> <dir> [--no-range] [--fail-code N]

  --no-range    永远返回 200 全量，忽略 Range 头
                （模拟反向代理/动态接口不支持续传的真实场景）
  --fail-code N 对所有请求返回状态码 N（测 404 等错误路径）
  --latest VER  为 /ota/latest 返回的版本号（差分升级测试用）
  --diff-dir D  差分包目录：/ota/diff?from=X 会找 D/diff_X.bin（回退 D/diff.bin）
  --req-log F   把每个 /ota/diff 请求（含 from=）追加记录到 F

★ /ota/latest 接口：
    OTA 差分升级的第一步是"查服务端最新版本"。
    没有这个接口，测试就只能用"服务端不可达"的 URL，
    于是永远走不到后面的分支（比如"无备槽版本 → 回落全量"）。

★ /ota/full 接口（全链路验证必需）：
    ota.conf 里的 `url=` 是**服务器基地址**，全量包固定从
    {url}/ota/full 取。没有这个接口，产品模式就只能靠
    `ota_main upgrade <完整包地址>` 手工触发，
    开机自动检查这条路永远测不到。

★★ /ota/diff?from=<ver> 接口（板端差分验证必需）：
    设备用**自己记录的备槽版本**当 from 参数来请求差分包。
    把请求记进 --req-log，就能事后核对「设备上报的版本」
    与「差分包要求的 base」是否一致 —— 这正是差分最易错的一环。
    按版本命名（diff_<from>.bin）可以不改代码就放一个
    "故意错 base"的包，用来验证「base 不匹配必须被拒」。
"""

import http.server
import os
import re
import socketserver
import sys


def make_handler(directory, support_range, fail_code, latest_ver,
                 diff_dir=None, req_log=None, full_path=None):
    class Handler(http.server.BaseHTTPRequestHandler):
        def _read_file(self):
            """按 URL 路径取文件内容；不存在返回 None"""
            # 去掉查询串与开头的 '/'
            path = self.path.split('?')[0].lstrip('/')
            if not path:
                path = 'index.html'
            full = os.path.join(directory, path)
            if not os.path.isfile(full):
                return None
            with open(full, 'rb') as f:
                return f.read()

        def do_GET(self):
            # ---- ★ OTA 版本查询接口（差分升级第一步）----
            #   返回 latest.txt 的内容，或命令行指定的版本号。
            #   没有它就无法测试"服务端可达 + 无备槽版本 → 回落全量"这条分支。
            if self.path.split('?')[0] == '/ota/latest':
                body = (latest_ver or '0.0.0').encode()
                self.send_response(200)
                self.send_header('Content-Type', 'text/plain')
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return

            # ---- ★ /ota/full —— 全量包下载 ----
            #   固定路径，不接受查询串：设备侧拼的就是 {server}/ota/full。
            #   ★ 这里必须走 _serve_data（支持 Range）——
            #     全量包 17MB，断点续传是它的核心能力，
            #     用一个不支持 Range 的响应会让"续传"这条路径永远测不到。
            if self.path.split('?')[0] == '/ota/full':
                self._serve_full()
                return

            # ---- ★★ /ota/diff?from=<ver> —— 差分包下载（板端差分必需）----
            if self.path.split('?')[0] == '/ota/diff':
                self._serve_diff()
                return

            # ---- 指定错误码模式（测 HTTP 错误路径）----
            if fail_code:
                self.send_response(fail_code)
                self.send_header('Content-Length', '0')
                self.end_headers()
                return

            data = self._read_file()
            if data is None:
                self.send_error(404, 'Not Found')
                return

            self._serve_data(data)

        def _serve_full(self):
            """★ /ota/full —— 全量包

            文件来源（按优先级）：
              1. --full <path> 显式指定
              2. <dir>/full.pkg
            ★ 都找不到时返回 404（不是 200 空体）：设备侧 ota_download
              会把非 2xx 判为下载失败，落进"下载未完成、断点已保留"分支。
              返回 200 空体会被当成"下载成功"，然后在校验阶段才炸，
              错误位置离真正原因太远。
            """
            cands = []
            if full_path:
                cands.append(full_path)
            cands.append(os.path.join(directory, 'full.pkg'))

            data = None
            for cand in cands:
                if os.path.isfile(cand):
                    with open(cand, 'rb') as f:
                        data = f.read()
                    break

            if data is None:
                self.send_error(404, 'No full package')
                return

            self._serve_data(data)

        def _serve_diff(self):
            """★★ 差分包接口：按 from（base 版本）取对应的差分包

            ★ 为什么这个接口对板端验证特别重要：
              设备是用**自己记录的备槽版本**作为 from 参数来请求的。
              所以把每次请求的 from 记进日志，就能事后核对
              「设备上报的版本」与「差分包实际要求的 base」是否一致 ——
              这正是差分升级最容易错的一环（base 不匹配 → 还原 MD5 不符）。

            包从 <diff-dir> 里取（优先按版本区分，回退通用名）：
                diff_<from>.bin   按 base 版本命名的差分包
                diff.bin          通用差分包
            ★ 有了按版本命名，就能放一个"故意错 base"的包来验证
              「base 不匹配必须被拒绝」，而不用改代码。
            """
            qs = {}
            if '?' in self.path:
                for kv in self.path.split('?', 1)[1].split('&'):
                    if '=' in kv:
                        k, v = kv.split('=', 1)
                        qs[k] = v

            frm = qs.get('from', '')

            if req_log:
                # ★ 记录请求（含 from），供测试/排查核对设备上报的版本
                with open(req_log, 'a') as f:
                    f.write('%s\tfrom=%s\n' % (self.path, frm))

            cands = []
            if diff_dir and frm:
                cands.append(os.path.join(diff_dir, 'diff_%s.bin' % frm))
            if diff_dir:
                cands.append(os.path.join(diff_dir, 'diff.bin'))

            data = None
            for cand in cands:
                if os.path.isfile(cand):
                    with open(cand, 'rb') as f:
                        data = f.read()
                    break

            if data is None:
                # ★ 返回 404 而不是 200 空体：设备侧 ota_download 会判 HTTP 错误
                #   → 回落全量。这正是"服务端没提供差分包"的正常路径，
                #     必须能测到（否则会误以为"差分永远可用"）。
                self.send_error(404, 'No diff package')
                return

            self._serve_data(data)

        def _serve_data(self, data):
            """按 Range 头提供数据（206 部分内容 / 200 全量）"""
            total = len(data)
            rng = self.headers.get('Range') if support_range else None

            # ---- 解析 "bytes=start-end" / "bytes=start-" ----
            start, end = None, None
            if rng:
                m = re.match(r'bytes=(\d+)-(\d*)', rng)
                if m:
                    start = int(m.group(1))
                    end = int(m.group(2)) if m.group(2) else total - 1

            if start is None:
                # 无 Range（或服务端不支持）→ 200 全量
                self.send_response(200)
                self.send_header('Content-Length', str(total))
                # ★ 即使返回 200 也声明 Accept-Ranges，
                #   以区分"服务器支持但我们没请求"与"根本不支持"两种情况。
                #   test 侧靠 206/200 判断实际行为。
                if support_range:
                    self.send_header('Accept-Ranges', 'bytes')
                self.end_headers()
                self.wfile.write(data)
                return

            # ---- Range 请求 → 206 部分内容 ----
            if start >= total:
                # RFC 7233：不可满足的范围 → 416
                self.send_response(416)
                self.send_header('Content-Range', 'bytes */%d' % total)
                self.send_header('Content-Length', '0')
                self.end_headers()
                return

            if end >= total:
                end = total - 1

            part = data[start:end + 1]
            self.send_response(206)
            self.send_header('Content-Type', 'application/octet-stream')
            self.send_header('Accept-Ranges', 'bytes')
            self.send_header('Content-Range',
                             'bytes %d-%d/%d' % (start, end, total))
            self.send_header('Content-Length', str(len(part)))
            self.end_headers()
            self.wfile.write(part)

        def log_message(self, *args):
            pass        # 静默，避免污染测试输出

    return Handler


def main():
    if len(sys.argv) < 3:
        print('usage: %s <port> <dir> [--no-range] [--fail-code N] '
              '[--latest VER] [--diff-dir DIR] [--req-log FILE] '
              '[--full FILE] [--bind ADDR]'
              % sys.argv[0], file=sys.stderr)
        return 2

    port = int(sys.argv[1])
    directory = sys.argv[2]
    support_range = '--no-range' not in sys.argv
    fail_code = 0
    latest_ver = None
    diff_dir = None
    req_log = None
    full_path = None
    bind_addr = '127.0.0.1'

    if '--full' in sys.argv:
        full_path = sys.argv[sys.argv.index('--full') + 1]
    if '--bind' in sys.argv:
        bind_addr = sys.argv[sys.argv.index('--bind') + 1]
    if '--fail-code' in sys.argv:
        fail_code = int(sys.argv[sys.argv.index('--fail-code') + 1])
    if '--latest' in sys.argv:
        latest_ver = sys.argv[sys.argv.index('--latest') + 1]
    if '--diff-dir' in sys.argv:
        diff_dir = sys.argv[sys.argv.index('--diff-dir') + 1]
    if '--req-log' in sys.argv:
        req_log = sys.argv[sys.argv.index('--req-log') + 1]

    socketserver.TCPServer.allow_reuse_address = True
    handler = make_handler(directory, support_range, fail_code, latest_ver,
                           diff_dir, req_log, full_path)

    # ★ 默认仍绑 127.0.0.1：单测是主机内 fork 出来的客户端，不需要外网。
    #   板端全链路验证要传 --bind 0.0.0.0，否则设备连不上 ——
    #   而症状是"连接超时"，看起来像网络问题，实际是只监听了回环。
    with socketserver.TCPServer((bind_addr, port), handler) as httpd:
        print('serving on %s:%d (dir=%s)' % (bind_addr, port, directory),
              flush=True)
        httpd.serve_forever()

    return 0


if __name__ == '__main__':
    sys.exit(main())
