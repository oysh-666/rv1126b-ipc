# 重构归档：lib/net/wrtc/{wrtc_http, wrtc_tls}

**日期**：2026-11-01
**原因**：这两个模块并不属于 WebRTC，它们是**通用 HTTP/HTTPS 服务端能力**，
却因为历史原因（第一个用 HTTP 的地方就是 wrtc）埋在 `lib/net/wrtc/` 下。

## 为什么必须搬

1. **职责错位**：`wrtc_http` 与 WebRTC 毫无关系。任何人都能理解
   "HTTP 服务器"是什么，但要在 `lib/net/wrtc/` 下找它，得先知道
   "哦，我们第一次做 HTTP 是在做 WebRTC 时"。
2. **无法复用**：后续功能（OTA 状态页、配置页、debug 页面）都要 HTTP。
   如果它们是 `wrtc_http_*`，那要么被迫依赖 WebRTC，
   要么复制一份 —— 而**复制一份 HTTP 服务器是灾难的开始**。
3. **测试不可达**：解析函数原本是 `wrtc_http.c` 里的 `static`，
   单测根本调不到。搬到 `lib/net/http/` 后才拆成纯函数
   （`http_request.c` / `http_url.c` 等），现在有 200+ 项单测。

## 原文件内容

| 文件 | 行数 | 去向 |
|---|---|---|
| `wrtc_http.c` | 1069 | 拆成 `lib/net/http/` 下 8 个模块 |
| `wrtc_http.h` | 210 | 拆成 `http_server.h` / `http_request.h` / `http_response.h` / `http_router.h` |
| `wrtc_tls.c` | 826 | → `lib/net/http/http_tls.c`（改名，逻辑未动）|
| `wrtc_tls.h` | 165 | → `lib/net/http/http_tls.h`（改名，逻辑未动）|

## 拆解映射（`wrtc_http.c` → 新模块）

| 原内容 | 新位置 | 变化 |
|---|---|---|
| `url_decode()` / `hex_val()` | `http_url.c` | **修了栈越界读**（`%` 结尾时 `strchr` 判空失败）|
| 请求行/头部解析 | `http_request.c` | 变成**纯函数**，可用字符串直接测 |
| `send_response()` | `http_response.c` | 变成**纯函数** `http_resp_build()`；`Connection` 不再写死 close |
| 路由 `strcmp` 精确匹配 | `http_router.c` | 支持 `:param` 捕获 + 查询串 |
| `conn_send` / `conn_recv` | `http_conn.c` | TLS 改**函数指针注入** ⇒ 该模块零 OpenSSL 依赖 |
| `serve_static()` | `http_static.c` | 路径检查拆成纯函数；`st_size` 成为唯一真相 |
| `accept_thread` / `conn_thread` | `http_server.c` | **keep-alive 循环**、`Expect: 100-continue`、body 按需分配 |
| `wrtc_tls.c` 整份 | `http_tls.c` | 仅改名前缀；新增 `http_tls_default_io()` / `http_tls_accept_ctx()` |

## 行为差异（不是纯搬移）

| 项 | 旧 | 新 |
|---|---|---|
| `Connection` 响应头 | 写死 `close` | 由 `b_keep_alive` 决定，**支持 keep-alive** |
| `Expect: 100-continue` | 未处理（curl POST 白等 1 秒）| 已处理 |
| body 缓冲 | 每连接常驻 128 KB | 按 `Content-Length` 分配 |
| TLS 依赖 | HTTP 层硬依赖 OpenSSL | 零依赖（函数指针注入）|
| 响应 body 所有权 | 必须 malloc，库负责 free | 默认不拥有；`b_own_body = 1` 时才接管 |

## 回退方法

```sh
cd app
cp archive/refactor-2026-11-01/lib-net-wrtc/* lib/net/wrtc/
git checkout -- lib/net/wrtc/wrtc_bridge.c   # 若已提交
```

⚠️ 回退后需要同时把 `wrtc_bridge.c` 里的 `http_server_*` 调用改回
`wrtc_http_*`（共约 10 处）。**不能只还原文件**。

## 当前状态（2026-11-01）

- 新模块：7 个 `.c` 全部进构建，交叉编译 0 error 0 warning
- 单测：`http_url_test`(42) + `http_request_test`(106) + `http_static_test`(56)
  + `http_server_test`(76) + `wrtc_sdp_test`(38) + `cjson_smoke_test`(30)
- **尚未上板验证**：介质流是否正常（只验证了编译与单测）
