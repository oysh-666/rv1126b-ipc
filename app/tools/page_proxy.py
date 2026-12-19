#!/usr/bin/env python3
"""
本地 HTTP → 板子 HTTPS 的反向代理（仅用于调试）

## 为什么需要它

板子的 Web 服务是**自签证书的 HTTPS**，而 VS Code 内置浏览器不接受
`ERR_CERT_AUTHORITY_INVALID`，无法打开页面做人工观察。

在 VM 上装根证书需要 root（`certutil` 也没有），改用这个思路：
  浏览器 ──http://127.0.0.1:8080──> 本脚本 ──https(不验证)──> 板子:8000

## 为什么这不会破坏 WebRTC

- 只有 **HTTP API**（`/`、`/api/ping`、`/api/offer`、`/api/turn`）经过代理。
- 媒体流走 **SDP 里的 ICE candidate（UDP 直连板子）**，与代理无关。
- `http://127.0.0.1` 属于 **secure context**（W3C 对 localhost 的豁免），
  所以 `RTCPeerConnection` 照常可用，不需要 HTTPS。

## 已知限制

- 只处理 GET/POST，不转发 WebSocket（局域网模式不用 WS 信令）。
- 不转发 chunked 以外的特殊响应特性，够用即可。
"""

import http.server
import socketserver
import ssl
import sys
import urllib.error
import urllib.request

UPSTREAM = "https://192.168.0.158:8000"
LISTEN_PORT = 8080

# 上游是自签证书，必须跳过验证 —— 只在本机回环监听，不对外网暴露
SSL_CTX = ssl.create_default_context()
SSL_CTX.check_hostname = False
SSL_CTX.verify_mode = ssl.CERT_NONE


class ProxyHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        sys.stderr.write("[proxy] " + (fmt % args) + "\n")

    def _forward(self, method):
        url = UPSTREAM + self.path
        length = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(length) if length else None

        req = urllib.request.Request(url, data=body, method=method)
        # 透传关键头（Origin 决定服务端的 CORS 判断）
        for h in ("Content-Type", "Accept", "Origin", "User-Agent"):
            if self.headers.get(h):
                req.add_header(h, self.headers[h])

        try:
            with urllib.request.urlopen(req, context=SSL_CTX,
                                        timeout=30) as resp:
                data = resp.read()
                self.send_response(resp.status)
                for k, v in resp.headers.items():
                    if k.lower() in ("transfer-encoding", "connection",
                                     "content-length"):
                        continue
                    self.send_header(k, v)
                self.send_header("Content-Length", str(len(data)))
                self.send_header("Access-Control-Allow-Origin", "*")
                self.end_headers()
                self.wfile.write(data)
        except urllib.error.HTTPError as e:
            data = e.read()
            self.send_response(e.code)
            # 透传服务端的 CORS 头，否则浏览器会把错误响应也拦掉，
            # 页面上只会显示 "Failed to fetch"，看不到真实原因
            self.send_header("Content-Type",
                             e.headers.get("Content-Type", "text/plain"))
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Access-Control-Allow-Origin", "*")
            self.end_headers()
            self.wfile.write(data)
        except Exception as e:                      # noqa: BLE001
            msg = f"proxy error: {e}".encode()
            self.send_response(502)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(msg)))
            self.end_headers()
            self.wfile.write(msg)

    def do_GET(self):
        self._forward("GET")

    def do_POST(self):
        self._forward("POST")

    def do_OPTIONS(self):
        # 预检请求直接本机应答，不去打扰板子
        self.send_response(204)
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "*")
        self.send_header("Content-Length", "0")
        self.end_headers()


class ThreadingServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


if __name__ == "__main__":
    with ThreadingServer(("127.0.0.1", LISTEN_PORT), ProxyHandler) as httpd:
        print(f"proxy: http://127.0.0.1:{LISTEN_PORT}/  ->  {UPSTREAM}/")
        httpd.serve_forever()
