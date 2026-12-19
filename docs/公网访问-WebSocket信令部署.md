# 公网访问 · WebSocket 反向信令部署与验证

> 本文是「公网信令」的**操作手册 + 踩坑记录**。
> 协议细节看 `docs/公网信令-WebSocket协议.md`；
> TURN 服务器部署看 `docs/公网访问-coturn部署与验证.md`。

---

## 1. 为什么需要它（要解决什么问题）

板子在家庭/企业内网里，**没有公网 IP**。三种让外面看到画面的办法：

| 方案 | 是否需要改路由器 | 问题 |
|---|---|---|
| 端口映射 | 需要 | 要进路由器配置；运营商 NAT 下根本做不了 |
| DDNS | 需要 | 同上，还要求公网 IP |
| **反向长连接（本方案）** | **不需要** | 板子主动连服务器，天然穿透 NAT |

做法：**板子作为 WebSocket 客户端主动连公网信令服务器并保持长连接**。
浏览器要画面时，offer 经服务器转发到这条长连接上，answer 原路返回。
媒体流不走服务器（除非用 TURN 中继）。

```
   ┌──────────┐   ① WS 长连（板子主动发起）
   │  RV1126B │────────────────────────────┐
   │  板子    │                            ▼
   └────┬─────┘                    ┌────────────────┐
        │                          │  公网 ECS      │
        │  ③ 媒体（P2P 或 TURN）   │  signaling     │
        │                          │  :8443         │
        │                          │  coturn :3478  │
        │                          └───────┬────────┘
        │                                  │ ② WS（浏览器发起）
        ▼                                  ▼
   ┌──────────────────────────────────────────┐
   │              浏览器（手机 4G / 异地）      │
   └──────────────────────────────────────────┘
```

---

## 2. 服务器部署（已完成的）

### 2.1 服务清单

| 服务 | 端口 | 说明 |
|---|---|---|
| `signaling.service` | 8443/TCP | Python WebSocket 信令中转，**同时提供 index.html 静态页** |
| `coturn.service` | 3478/TCP+UDP | STUN/TURN |

### 2.2 关键文件

```
/opt/signaling/
├── signaling_server.py      # 信令服务本体
├── env                      # 设备预共享 token（不在仓库里）
└── static/
    ├── index.html           # 监控页面
    └── pub.html             # 一键跳转（手机直接打开这个）
```

### 2.3 为什么静态页塞进 8443，而不是另开 8080

最初我起了个 `python3 -m http.server 8080`，结果**连不上** ——
阿里云安全组没放行 8080。

这里有个教训：**每多一个端口，就多一处云安全组 / 防火墙要放行**，
而这一步恰恰最容易漏，且浏览器只给一个"连接失败"，什么都不说。

所以改成用 `websockets.serve(..., process_request=...)`：
非 `/ws` 路径返回静态文件，`/ws` 走 WebSocket 升级。
**一个端口解决两个需求**，将来上 `wss` 也只要一份证书。

```python
async with websockets.serve(
        dispatch, host, port,
        process_request=_make_process_request(),   # ← 静态文件
        ...
```

> ⚠️ `process_request` 的签名在 websockets 13.x 和 14+ 中**完全不同**：
> - 13.x: `cb(path: str, request_headers) -> (status, headers, body)`
> - 14+:  `cb(connection, request) -> Response`
>
> 开发机是 13.1、服务器是 16.1.1，写死任一边都会"本地测过、上线就崩"。
> 代码里用 `_WS_NEW_API` 分支同时支持（见 `_make_process_request()`）。

### 2.4 端口放行清单（阿里云安全组）

| 端口 | 协议 | 来源 |
|---|---|---|
| 8443 | TCP | `0.0.0.0/0` |
| 3478 | TCP + UDP | `0.0.0.0/0` |

> ⚠️ 来源必须写成 `0.0.0.0/0`，**不能只写 `0.0.0.0`** ——
> 控制台会把它当成 `/32`（单主机），校验直接失败。
> 当时的现象很迷惑：同批规则里带 `/0` 的那条成功、没带的失败。

---

## 3. 板子侧配置

### 3.1 用配置文件，不写死在启动脚本里

`/userdata/webrtc/signal.conf`（**不入库**，因为含 token）：

```sh
WRTC_WS_URL=ws://139.196.177.95:8443/ws
WRTC_WS_TOKEN=<设备 token>
WRTC_WS_ID=cam-01
WRTC_STUN=stun://139.196.177.95:3478
WRTC_TURN=turn://rv1126b:<密码>@139.196.177.95:3478
```

`start_media_main.sh` 读到这个文件就自动追加对应命令行参数；
**删除该文件，固件行为退化为"只有局域网"**，不需要改脚本、不需要重编译。

### 3.2 手动启动（排障用）

```sh
LD_LIBRARY_PATH=/userdata/webrtc/lib:/userdata/gst/lib ./media_main \
  --sub-encode --webrtc --webrtc-http-port 8000 \
  --webrtc-static /userdata/wrtc/static --webrtc-tls \
  --webrtc-stun stun://139.196.177.95:3478 \
  --webrtc-turn turn://rv1126b:PASS@139.196.177.95:3478 \
  --webrtc-ws ws://139.196.177.95:8443/ws \
  --webrtc-ws-token TOKEN --webrtc-ws-id cam-01
```

正常日志：

```
[wrtc_ws] connecting to ws://...:8443/ws?role=device&id=cam-01 (...)
[wrtc_ws] connected (#1), sending hello
[wrtc_ws] <- welcome (server accepted us)
```

---

## 4. 使用方式

### 4.1 手机 / 异地电脑

打开：**http://139.196.177.95:8443/** （**不需要任何 URL 参数**）

页面会自己识别处在"公网模式"，弹出访问码输入框。
输入访问码后即可观看，凭证存 localStorage，**8 小时内不用重复输入**。

> ★ 为什么会话时间比页面刷新还长：凭证带 `exp`，刷新只是重新读 localStorage。
>   过期后会自动弹回输入框。

| 参数（可选） | 作用 |
|---|---|
| `device` | 要看哪台板子，默认 `cam-01` |
| `relay=1` | 强制所有媒体走 TURN 中继（验证 / 穿透对称 NAT） |
| `sig` | 手动指定信令地址（一般不用，页面自动取同源） |

### 4.2 为什么地址栏是干净的

早期版本把 STUN/TURN 地址、**TURN 密码**都写在 URL 里，形如：

```
?stun=stun%3A...&turn=turn%3A...&turnuser=rv1126b&turnpass=K3lRb...&relay=1
```

**这是错的**：URL 会进浏览器历史、书签、Referer、代理日志、截图。
密码一旦泄漏就长期可用，而且改密码要通知所有人。

现在改成：

| 项 | 从哪来 | 存哪 |
|---|---|---|
| 信令地址 | 页面同源自动推导 | 内存 |
| ICE 服务器 | `GET /api/turn`（需 viewer token） | 内存，每次连接现取 |
| viewer 凭证 | `GET /api/auth`（用访问码换） | localStorage，8h |
| 设备 token | `/userdata/webrtc/signal.conf`（0600） | 只在板子 |

### 4.3 `relay=1` 为什么必须有

**这是最容易自欺欺人的地方。**

浏览器和板子在同一局域网时，ICE 一定选 `host` 候选直连 ——
信令确实走了公网，但**媒体根本没跨网**。统计里永远是：

```
remote: { type: "host", addr: "192.168.0.158:45751" }
```

看起来"公网通了"，其实什么都没验证。

加上 `relay=1`（浏览器 `iceTransportPolicy: 'relay'`）后，
本地候选只剩 relay，此时 `localCandidateKinds: {relay: 2}` 才证明
媒体真的过了公网服务器。

（板子不需要重启，它的 answer 里一直都带 relay 候选。）

### 4.4 麦克风（对讲上行）

`getUserMedia()` 只在**安全上下文**里可用：
`https://` / `http://localhost` / `http://127.0.0.1`。

通过 `http://139.196.177.95:8443` 访问时：
- **画面和声音（板子→浏览器）完全正常**
- **浏览器→板子 的麦克风被禁用**，页面日志会明确写出原因

开发期最快的解法是 Chrome 白名单：
`chrome://flags/#unsafely-treat-insecure-origin-as-secure` → 填 `http://139.196.177.95:8443`。
正式做法是上 `wss://` + 可信证书。

> 曾经把这个误判成"页面 bug"，实际是浏览器策略。
> 现在页面在加载时就会做 `enumerateDevices()` 预检，
> 把「API 存在但没有设备」和「非安全上下文」区分开，不再靠猜。

---

## 5. 观看者认证

### 5.1 设计要点

**为什么不直接把固定口令放 URL 里**：等于没有认证（理由见 4.2）。

**采用的方案**：访问码 → 短期 session token

```
① 用户输入一次「访问码」
② 服务端用 HMAC-SHA256 签发 token（含 exp，默认 8 小时）
③ WebSocket **连接后第一条消息**提交 token（不放 URL）
④ 过期后重新输码
```

token 结构：

```
base64url({"sub":"viewer","iat":..,"exp":..,"jti":".."}) + "." + base64url(HMAC)
```

> ★★ **验证顺序必须是「先验签、再解析」**。反过来（先 `json.loads`
> 再验签）会让未经验证的数据先进入程序，一旦解析有副作用就是漏洞。

### 5.2 接口

| 接口 | 认证方式 | 说明 |
|---|---|---|
| `GET /api/ping` | 无 | 页面用它识别"信令服务器 vs 板子"。**不参与限速** |
| `GET /api/auth` | `Authorization: Bearer <访问码>` | 换 token |
| `GET /api/turn` | `Authorization: Bearer <token>` | 取 TURN 凭据 |
| `WS /ws?role=device` | `X-Device-Token` 头 | 设备侧，不变 |
| `WS /ws?role=viewer` | 首条消息 `{"type":"auth","token":...}` | 认证前拒绝一切业务消息 |

> ⚠️ `/api/ping` 特意不参与限速 —— 否则页面加载时探测一下
> 就把自己计入失败次数了。

### 5.3 安全默认

**不配 `--access-code` ⇒ 拒绝所有 viewer 连接**（不是放开）。
状态码 503，页面会显示"服务器未启用观看认证"。

### 5.4 暴力破解限速

同一来源连续失败 5 次 → 锁 60 秒。锁定期内**正确访问码也被拒**
（否则限速可以被"混着试"绕过）。

> 🔴 这里踩过一个真 bug：`_rate_locked()` 里把
> "还没锁过"的哨兵值 `until == 0` 当成"锁已到期"，
> 每次检查都把失败计数 `pop` 掉 ⇒ 7 次错误访问码全返回 401，**限速从未生效**。
> 是单测里"连续失败后应出现 429"这一条抓出来的。

---

## 6. TURN 凭据下发

### 6.1 为什么不用 coturn 的 `use-auth-secret`

那个方案（TURN REST API）更漂亮：`username = "<expiry>:<id>"`，
`password = base64(HMAC-SHA1(secret, username))`，凭据自带有效期。

**但它与静态 `user=` 互斥。** 实测后果：

```
开 use-auth-secret 前：answer 候选 {host:9, srflx:3, relay:1}   ✅
开 use-auth-secret 后：answer 候选 {host:9}                     ❌ 板子账号失效
```

而板子是嵌入式固件，要做到"定期重新申请凭据 + 在会话进行中刷新
TURN allocation"成本很高（GStreamer 的 `turn-server` 只能在建会话前设置）。

### 6.2 实际采用：按角色分两个静态用户

```conf
# /etc/turnserver.conf
user=board-cam01:<板子密码>      # 只存在板子的 /userdata/webrtc/signal.conf
user=viewer-rw:<浏览器密码>      # 只存在服务器的 /opt/signaling/turn_viewer_pass
```

- 浏览器那组**只通过 `/api/turn` 下发**，而该接口要求 viewer token
- 两组分离 ⇒ 哪组泄漏就只改哪组，不影响另一边
- 代价：凭据本身不过期（但只有认证用户能拿到，且可随时吊销）

> ⚠️ 别把这两行写反 —— 板子的密码一旦进了服务器配置文件，
> 就等于把固件凭据暴露在任何能读服务器的人眼前。

---

## 7. 验证记录（2026-11-01）

### 7.1 信令层（无浏览器）

```
连接 ws://139.196.177.95:8443/ws?role=viewer&device=cam-01
已连接，发送 offer…
  <- answer (1958 字节 sdp)
★ 通过
```

### 7.2 认证自测（`test_auth.py`，31 项）

| 组 | 覆盖 |
|---|---|
| ① `/api/auth` | 正确/错误访问码、无头、非 Bearer、token 结构 |
| ② 合法 token | 收到 authed、认证后业务正常 |
| ③ 非法 token | 篡改签名、伪造 payload（把 exp 改到 2100 年）、空 token、无分隔点 |
| ④ 首条消息 | 直接发 offer 被拒、不发消息 2s 超时 |
| ⑤ 过期 | 2s 后同一 token 失效 |
| ⑥ 限速 | 5 次失败后 429，锁定期内正确码也 429 |
| ⑦ 设备侧 | 不受影响，offer/answer 正常转发 |
| ⑧ 未配访问码 | 503 + viewer 连接被拒 |

**对照组**（关键，否则测试可能是"什么都拒绝"的假绿）：

| 注入的缺陷 | 结果 |
|---|---|
| 短路验签 (`if False and ...`) | 精确 2 项变红（篡改签名 / 伪造 payload） |
| 短路访问码校验 | 精确 6 项变红（401 系列 + 限速系列） |
| `_rate_locked` 恢复 bug 版 | 限速 3 项变红 |

### 7.3 浏览器端到端

| 场景 | 结果 |
|---|---|
| 未登录 | 访问码框显示、"开始"禁用、`/api/auth` 401 显示"访问码不对" |
| 登录后 | 认证框隐藏、"开始"解禁、令牌 8h 有效 |
| 刷新页面 | 从 localStorage 恢复，**不用重新输码** |
| **强制 relay** | `localCandidateKinds: {relay: 2}` / RTT 25ms / 596 帧 / 30fps / 1.99Mbps / 卡顿 0 / 音频 1109 包丢 0 |
| 板子候选 | `{host:9, srflx:3, relay:1}`（`board-cam01` 生效） |
| 浏览器候选 | `{relay:2, srflx:1, host:4}`（`viewer-rw` 生效） |

---

## 8. 踩过的坑

### 8.1 `libcurl` 有 `curl_ws_*` 符号，但 `ws://` 不能用

```
$ nm -D libcurl.so.4 | grep curl_ws
curl_ws_send / curl_ws_recv / curl_ws_meta        ← 3 个符号都在

$ ./curl_caps
supported protocols: file ftp ftps http https     ← 没有 ws
ws:// : NO
```

**原因分两层，必须分清：**
- `curl_ws_*` 是 **API 层**（函数符号），永远编译进去
- `ws://` 是 **协议处理器**，需要 `--enable-websockets` 才会编译

poky 的 curl 配方里**根本没有** `PACKAGECONFIG[websocket]` 这个选项，
所以无论怎么配置都不会有 ws。

修法：`layers/meta-cam/recipes-support/curl/curl_%.bbappend`

```bitbake
PACKAGECONFIG[websocket] = "--enable-websockets,--disable-websockets"
PACKAGECONFIG:append = " websocket"
```

验证方式不是看符号，而是**看协议表**：

```
supported protocols: file ftp ftps http https ws wss
ws:// : YES
```

> **结论：符号存在 ≠ 功能存在。** 判断能力要看行为，不看符号表。
>
> 当时的另一个错误：我第一反应是手写 400 行 WebSocket 传输层来绕开。
> 正确做法是改配方重编 curl —— 对这个项目来说，重编 + 刷机是**常规操作**，
> 不是高风险动作。

### 8.2 连上了但服务器当成 viewer

板子日志正常（`connected, sending hello`），但服务器显示：

```
viewer connected (peer ..., wants device='')
```

**根因**：服务器在 **HTTP 升级阶段**就用 URL query 的 `role` 分流了，
默认值是 `viewer`。板子只连了 `ws://host:8443/ws`，没带 `?role=device&id=xx`。

应用层的 hello 消息救不了 —— 角色在握手那一刻就定了。

修法：`wrtc_ws.c` 在连接前把 query 拼上。

### 8.3 认证必须卡在"第一条消息"

一开始我想用 URL query 传 token（简单），但有三个问题：

1. token 进 URL ⇒ 进历史/日志
2. 服务端在 `process_request` 阶段**拿不到请求体**
   （body 还在 socket 里没读，要读就得越过框架内部 API）
3. bfcache / 预连接场景下 URL 会被提前请求

最终：**连接后第一条消息**。这样既不进 URL，也不依赖 body。
代价：必须先连上才知道有没有权限（多一个 RTT），可接受。

> ⚠️ 由此带来的兼容性要求：**老前端（一上来就发 offer）会被直接断开**。
> 这是有意的 —— 如果"忽略非 auth 消息继续"，就等于没认证。

### 8.4 BusyBox 的 `head` 不支持 `-n` / `-1` / `-c`

```
$ head -1 file
head: invalid option -- '1'
$ head -c 40 file
head: invalid option -- 'c'
```

**任何 `| head -N` 的命令在板子上都会失败。** 用 `sed -n '1,Np'` 代替。

同理板子上没有 `nm` / `readelf`（`strings` 有）。

### 8.5 板子没有 `/etc/resolv.conf`

**完全没有任何 DNS 解析能力。** 任何主机名都会静默失败
（不报错，只是拿不到 srflx/relay 候选，ICE 永远停在 checking）。

⇒ 所有地址必须用 IP。`wrtc_ice_check_cfg()` 里加了检测并打警告。

### 8.6 杀进程不干净导致 554 端口占用

```
[rtsp_server.c] bind port 554 failed: errno=98(Address already in use)
[media_main.c] !! pipeline create failed
```

`kill` 一次不够 —— 进程在收尾。用循环 + `kill -9`：

```sh
for i in 1 2 3; do for p in $(pidof media_main); do kill -9 $p; done; sleep 1; done
```

### 8.7 bitbake 要求 umask ≥ 022

```
ERROR: Please use a umask which allows a+rx and u+rwx
```

我之前创建凭据文件时把 umask 设成了 `077`（同一个 shell 会话里残留），
导致 bitbake 拒绝运行。**跑 bitbake 前先 `umask 022`。**

---

## 9. 还没做的（产品化前必须补）

| 项 | 现状 | 风险 |
|---|---|---|
| TLS（`wss://`） | **未启用**，SDP、访问码、token 全部明文传输 | **严重** |
| 中继带宽 | 每路 2 Mbps 全走服务器，按流量计费 | 成本 |
| 多设备管理 | 只有 `device=cam-01`，无列表/绑定 | 中 |
| 访问码轮换 | 改文件 + 重启服务（所有 token 立即失效） | 低 |
| TURN 凭据有效期 | 静态，不过期（只能靠改密码吊销） | 中 |
| 审计日志 | 只有 `journalctl`，无持久化 | 低 |

> **下一步应该先做 TLS。** 现在访问码和 viewer token 都是明文过公网的，
> 认证做得再严，旁边有人抓包就白做了。

