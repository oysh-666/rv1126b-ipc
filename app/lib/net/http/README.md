# lib/net/http —— 项目内通用 HTTP/1.1 服务端

**状态**：起步阶段（2026-11-01）。目前只有 `http_url.{h,c}`；
其余文件按本文件第 4 节的计划逐个搬入。

---

## 1. 它存在的原因

这不是"为了架构好看"而抽的层，起因是两个具体的、无法回避的事实：

### ① 原来的 `wrtc_http.c` 有可从外网触发的 bug

```c
/* 修复前（wrtc_http.c） */
if (('%' == p_src[0]) &&
    (NULL != strchr("0123456789abcdefABCDEF", (unsigned char)p_src[1])) &&
    (NULL != strchr("0123456789abcdefABCDEF", (unsigned char)p_src[2])))
```

`strchr(s, '\0')` 返回**指向终止符的非 NULL 指针**，所以 `%` 后面跟 `'\0'`
（URL 以 `%` 结尾）或单个字符（`%A`）时，判断**通过**，下一行读 `p_src[2]`
越过字符串边界。ASan 实测：

```
==ERROR: AddressSanitizer: stack-buffer-overflow
READ of size 1 at ... in url_decode
```

触发方式：`GET /api/%`，**不需要认证**。

修掉它只需要改 3 行，但那个函数是 `static` 埋在 1086 行里 ——
**想测只能把整个服务器跑起来**，所以从来没人测过。

### ② 下一步功能被现有实现卡住

要做 trickle ICE，需要 `GET /api/candidates?sid=3&since=10`。而现在的实现：

```c
if (0 != strcmp(pst_route->sz_path, asz_path)) { continue; }   /* 只能精确匹配 */
```

查询串在 `read_request()` 里被**直接丢弃**（那段 `u32_q` 是死变量）。
⇒ 这个接口**根本写不出来**。

---

## 2. 做什么（v1 范围）

```
✓ HTTP/1.1 请求解析：请求行 + 头部表 + Content-Length body
✓ 路径与查询串分离（查询串保留原文）
✓ URL 百分比编解码（正确处理非法转义与 %00）
✓ 路由：静态匹配 + :param 路径参数 + 方法区分
✓ 响应构造（status / content-type / body）
✓ keep-alive 连接复用
✓ 静态文件服务 + 路径穿越防护
✓ TLS（复用现有 wrtc_tls，重命名为 http_tls）
✓ Expect: 100-continue
✓ 每请求超时 + 连接数上限
```

## 3. 永不做什么

**这不是能力不足，是刻意的范围声明。** 想加任何一条，先改这份 README 并说明理由。

| 不支持 | 理由 |
|---|---|
| **chunked transfer-encoding** | 有 Content-Length 就够。真要流式，应该用 WebSocket 或分片拉取，而不是 chunked |
| **HTTP/2 / HTTP/3** | 依赖 HPACK / QUIC，与"单进程小内存（RV1126B 4×A73）"目标冲突 |
| **gzip 压缩** | 内网 + 视频已占满带宽，压缩的 CPU 换不来收益 |
| **CGI / 反向代理 / 虚拟主机** | 本项目是设备端服务，不是网站托管 |
| **multipart/form-data 通用解析** | OTA 上传若有需求，按"固定 offset 流式写盘"单独实现。通用解析是内存炸弹 |
| **Cookie / Session / 认证框架** | 设备在局域网内，认证应在网络层或应用层单独做，不该混进 HTTP 库 |
| **重定向 / 缓存协商（ETag/If-Modified-Since）** | 静态文件只有 index.html，值不回代码量 |

### WebSocket 怎么算

**不在本库范围内。** WebSocket 是正交的关注点（帧格式、掩码、ping/pong、
分片重组都是另一套），塞进 HTTP 库会让两边都变糟。

v1 **不预留** `http_add_upgrade()` 钩子 —— 因为"预留但没人用"的接口
必然会和真实需求错位。等真的要做时再加，那时才知道需要什么形状。

---

## 4. 文件划分（目标状态）

```
lib/net/http/
├── README.md          ← 本文件（边界声明）
├── http_url.h/.c      ✅ decode / encode              [已完成，42 项单测]
├── http_request.h/.c  ✅ 请求解析（http_req_t 对象化） [已完成]
├── http_response.h/.c ✅ 响应构造（纯函数）            [已完成]
├── http_router.h/.c   ✅ 路由 + :param + 查询串        [已完成]
├── http_static.h/.c     静态文件 + 穿越防护            [待搬]
├── http_conn.h/.c       单连接 I/O（明文/TLS 统一抽象）[待搬]
├── http_server.h/.c     accept 循环 + 生命周期         [待搬]
└── http_tls.h/.c        （从 lib/net/wrtc/wrtc_tls 搬入）[待搬]
```

请求 / 响应 / 路由三个模块已由 `tests/unit/net/http/test_http_request.c`
（106 项断言）覆盖。**它们原本是 `wrtc_http.c` 里的一段，
既没法单独测也没法单独改。**

### 已修的第二个 bug：冲突检测逻辑写反

`http_router_add()` 用 `same_structure()` 做注册期冲突检测
（`/api/x/:sid` 与 `/api/x/:id` 的匹配集合完全相同，后者永远命中不了）。
但调用处写成了：

```c
if (0 != same_structure(...)) { continue; }   /* ← 错 */
```

`same_structure` 返回 **1 = 相同**，于是"相同"被当成"不同"跳过，
**冲突检测从未触发过**。单测里两条断言同时红才暴露。

⇒ 这条经验写在这里：**返回 1 表示"真"的函数，用 `if (0 != f())` 判断
依赖的是"1 是 truthy"的 C 习惯；一旦语义是"相同/不同"，
就会和 `strcmp` 的 `0 = 相等` 习惯打架。**
现在实现里对两种约定都加了显式注释。

第 4 节之后新增/搬迁的每个文件，按同样风格：
**头文件写清"为什么这样设计"，实现文件只写"这段为什么这么写"。**

---

## 5. 硬约束（不许为了"通用"而让步）

这些数字是嵌入式设备的现实，不是保守：

| 约束 | 值 | 出处 |
|---|---|---|
| 单请求 body 上限 | 128 KB | `WRTC_HTTP_BODY_MAX`，防御性；实际最大是 7.5 KB 的 offer |
| 并发连接数 | 24 | thread-per-conn 模型，每连接约 16 KB 栈 |
| 静态文件上限 | 4 MB | `WRTC_HTTP_FILE_MAX` |
| 头部缓冲 | 16 KB | `WRTC_HTTP_HDR_MAX` |
| 路由条数 | 8（可调） | 现在只用了 2 条 |
| 每连接读超时 | 10 s | 否则半个连接能永久占住一个线程 |

**不用 libevent / libuv / 任何 HTTP 框架。** 依赖只允许：
libc + pthread + OpenSSL（经 `http_tls`）。

否则它就不是"项目内标准库"，而是又一份要 vendoring 的第三方。

---

## 6. 单测要求

**每个能从字符串或字节流解析出东西的函数都必须有宿主机单测。**

```bash
sh tools/run_unit_tests.sh http     # 跑本目录相关的测试
```

现有：

| 测试 | 覆盖 |
|---|---|
| `tests/unit/net/http/test_http_url.c` | 42 项：正常解码 / UTF-8 多字节 / 7 种非法转义 / `%00` / 编码 / 舍入 / 往返 |
| `tests/unit/net/http/test_http_request.c` | 106 项：请求行 / 路径与查询串 / 头部表 / Content-Length / keep-alive / 响应构造 / 路由（`:param` + 冲突检测 + 参数不残留）|
| `tests/unit/net/http/test_cjson_smoke.c` | 30 项：vendored cJSON 的 `\r\n` 与 `\uXXXX` 处理 |

**测试要能复现曾经出过的 bug。** 例如 `test_http_url.c` 里这三条：

```c
CHECK(0 != decode_copy("/api/%", ...), "★★ 以单个 '%' 结尾 → 报错（修复前：栈越界读）");
CHECK(0 != decode_copy("/x/%A",  ...), "★★ 只有一个十六进制位 '%A' → 报错");
CHECK(0 != decode_copy("%",      ...), "★★ 仅一个 '%' → 报错");
```

它们在修复前会让 ASan 直接 abort —— 这就是"测试有价值"的定义。

---

## 7. 迁移顺序（每步独立可回滚）

```
步骤 1  ✅ 修 url_decode + 抽出 http_url.c + 单测
步骤 2  ✅ 抽出 http_request / http_response / http_router（接口对象化 + :param）
步骤 3    搬 http_static / http_conn / http_server（accept 循环）
步骤 4    wrtc 侧改调新 API，删除 wrtc_http.{h,c}
步骤 5    加 keep-alive / Expect: 100-continue / body 按需分配
```

**每步都必须通过**：

```bash
make -j4                                          # 0 error 0 warning
sh tools/run_unit_tests.sh                        # 全绿
python3 tools/net/wrtc/wrtc_check.py              # 上板 23 项全绿
```

---

## 8. 已知的使用者

| 使用者 | 状态 |
|---|---|
| `lib/net/wrtc`（WebRTC 信令） | 当前唯一使用者 |

**潜在**（尚未实现，列出是为了说明"抽出来有依据"）：

- `/snapshot.jpg` —— IPC 标配的快照接口
- `/api/config` —— PTZ 预置位、编码参数、网络配置
- `PUT /firmware` —— 从网页推 OTA 包（比现有"设备去拉"模式更灵活）

> ⚠️ 抽出来的库，验收标准 **不是** "能被别人用"，而是
> **"wrtc 的问题真的解决了"**。第二使用者是半年后的事，
> 现在为它做设计只会做出错误的抽象。
