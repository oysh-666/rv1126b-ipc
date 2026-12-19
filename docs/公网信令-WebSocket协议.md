# 公网信令协议（WebSocket 反向连接）

> **状态**：设计定稿，待实现
> **前置**：STUN/TURN 已端到端验证通过（见 `公网访问-coturn部署与验证.md`）
> **本文档**：板端（C）与服务端（Python）**唯一的接口契约**。
> 两边必须严格按此实现，否则表现是"连上了但换不了 SDP"。

---

## 一、为什么要反向连接（问题本质）

现在板子上的信令是 **HTTP server**：

```
浏览器 ──连不上──► 板子 https://192.168.0.158:8000/api/offer
                            ▲
                            │ 板子在 NAT 后，没有公网 IP
```

媒体层面已经有 TURN 兜底了，但**信令这一步就过不去** ——
SDP 换不了，后面的 ICE/TURN 根本轮不到用。

### 解法：让板子主动连出去

```
                    ┌─────────────────────┐
   板子 ──WS(出向)──►│   公网服务器         │◄──WS── 手机浏览器
 (NAT 后，能出不能进) │  (有公网 IP)         │
                    └─────────────────────┘
```

★ **关键点**：板子**不需要公网 IP** —— 它只是"连出去"，
  而所有 NAT 都允许出向连接。这是整套方案成立的基础。

★ 这也顺带解决了 **NAT 映射保活**：WebSocket 长连接本身就是心跳，
  NAT 表项不会因为空闲而过期。

---

## 二、角色划分（★ 最容易搞错的地方）

| 角色 | 谁 | 职责 |
|---|---|---|
| **信令服务端** | 公网服务器（Python） | 配对设备与浏览器、**纯转发**，不看/不改 SDP |
| **设备端** | RV1126B（C） | 连出去、**生成 answer**、喂媒体 |
| **浏览器** | 手机/PC | 加载页面、**生成 offer**、显示/对讲 |

### ★★ 为什么由**浏览器**生成 offer（而不是板子）

1. **与局域网路径一致**：现在就是浏览器 offer → 板子 answer。
   反过来会让两条路径的协商方向不同，等于维护两套心智模型。
2. **webrtcbin 当 answerer 已经验证过**（板子上
   `on-negotiation-needed` 被显式忽略，注释写着 "ignored as answerer"）。
   改成 offerer 要重新验证一遍，纯属自找麻烦。
3. **浏览器更清楚自己要什么**：摄像头分辨率、是否开麦、编解码偏好，
   这些本来就在浏览器侧决定。

**所以：**

```
浏览器 createOffer() ──► 服务器转发 ──► 板子（wrtc_negotiate）──► answer ──► 转发回浏览器
```

---

## 三、连接与认证

### 3.1 设备连接

```
板子 ──wss://<服务器>:8443/ws?role=device&id=<设备ID>──► 服务器
     Header: X-Device-Token: <共享密钥>
```

| 参数 | 说明 |
|---|---|
| `role` | 固定 `device` |
| `id` | 设备唯一 ID。★ 现阶段用**配置文件里的字符串**（如 `cam-01`），不做硬件指纹 |
| `X-Device-Token` | 预共享密钥，服务器校验。**不是**可选项 |

★ **为什么放 Header 而不是 query**：query 会进各级访问日志/代理日志，
  等于把密钥写进日志。Header 不会（虽然**仍然**会进服务器自己的日志，
  所以服务器侧也要注意脱敏）。

### 3.2 浏览器连接

```
浏览器 ──wss://<服务器>:8443/ws?role=viewer&device=<设备ID>──► 服务器
```

不带 token —— 浏览器侧的身份认证是另一个话题（现在先不做，
**但这意味着任何人都能看你的摄像头**，见第十节风险）。

---

## 四、消息格式

**统一用 JSON 文本帧。** 每条消息必须有 `type` 字段。

### 4.1 设备 → 服务器

#### `hello`（连接后**必须立即**发）

```json
{ "type": "hello", "id": "cam-01", "version": "1.0" }
```

#### `answer`（回应 offer）

```json
{
  "type": "answer",
  "session": "a1b2c3d4",
  "sdp": "v=0\r\no=- ...",
  "status": 200
}
```

失败时：

```json
{ "type": "error", "session": "a1b2c3d4", "status": 400,
  "reason": "offer has no supported video m-line" }
```

★ `status` 与 `wrtc_negotiate()` 输出的 `ps32_status` **一一对应**，
  服务器原样透传给浏览器。

#### `pong`（心跳应答）

```json
{ "type": "pong", "ts": 1730000000123 }
```

### 4.2 服务器 → 设备

#### `welcome`

```json
{ "type": "welcome", "heartbeat": 20 }
```

`heartbeat` = 秒，设备按此周期发 ping。★ 由服务器下发而不是写死，
  方便不改固件就调心跳频率。

#### `offer`

```json
{
  "type": "offer",
  "session": "a1b2c3d4",
  "sdp": "v=0\r\no=- ...",
  "type_sdp": "offer"
}
```

★ `session` 是服务器生成的**本次协商**标识，设备必须原样带回 answer。
  有了它，服务器才能知道这个 answer 对应哪个浏览器。

#### `ping`

```json
{ "type": "ping", "ts": 1730000000123 }
```

#### `bye`（浏览器离开）

```json
{ "type": "bye", "session": "a1b2c3d4" }
```

设备收到后**应当**结束对应会话（释放扬声器、停喂帧线程）。
★ 不做的话，僵尸会话要靠 15 秒活性检测兜底 —— 期间扬声器一直被占。

### 4.3 服务器 → 浏览器

#### `offer-answer` / `error`

```json
{ "type": "answer", "sdp": "v=0\r\n...", "status": 200 }
{ "type": "error",  "status": 400, "reason": "..." }
```

#### `device-offline`

```json
{ "type": "device-offline" }
```

设备断开时通知浏览器（前端应显示"设备离线，正在重连"）。

---

## 五、★ 心跳与重连（这两个不做就等于没做）

### 5.1 为什么必须有心跳

TCP 连接"看着还在、其实已死"是最常见的故障：

| 场景 | TCP 状态 | 多久才发现 |
|---|---|---|
| 手机切 WiFi→4G | 已断 | 立刻（RST） |
| 拔网线 | 不知道 | **2 小时**（keepalive 默认） |
| NAT 映射过期 | 不知道 | 永远（直到发数据失败） |
| 服务器重启 | 已断 | 立刻 |

后两种靠 TCP 自身完全无效。**必须应用层心跳。**

### 5.2 参数

| 项 | 值 | 理由 |
|---|---|---|
| 服务器发 `ping` 周期 | 20 s | 比常见 NAT UDP 超时（30s）短，但 WS 走 TCP 不受此限 |
| 设备判定超时 | **45 s** | = 2 个周期 + 余量。太短会在弱网误判 |
| 设备重连退避 | 1,2,4,8,15,30,30... | 上限 30 s。★ 不能无限指数增长，否则断网恢复后要等很久 |
| 重连抖动 | ±20% | 多设备同时重连时错开，避免服务器被瞬间打满 |

### 5.3 ★★ 重连后必须重新 `hello`

服务器在设备断开时会**清掉它的注册**。重连后若不重新 hello，
服务器会认为这个连接"身份不明"，后续 offer 不会被路由过来 ——
表现是"连上了，但永远收不到 offer"。

### 5.4 ★ 不要让重连影响现有会话

重连时**不要**销毁已有 WebRTC 会话。
浏览器侧可能还在正常收发（媒体走 UDP，和信令无关）。
★ 只有收到 `bye` 或活性检测判死时才回收会话。

---

## 六、完整时序

```
板子                          服务器                        浏览器
 │                              │                             │
 ├──WS connect (role=device)───►│                             │
 ├──hello {id:cam-01}──────────►│  注册 cam-01                │
 │◄────────welcome {heartbeat}──┤                             │
 │                              │◄──WS connect (role=viewer)──┤
 │                              │◄──want-device {cam-01}──────┤
 │◄────────offer {session,sdp}──┤                             │
 │                              │                             │
 │  wrtc_negotiate(offer)       │                             │
 │      ↓ 380 行协商            │                             │
 │      产出 answer SDP         │                             │
 │                              │                             │
 ├──answer {session,sdp}───────►├───answer {sdp}─────────────►│
 │                              │                             │
 │                              │   ★ 之后双方各自做 ICE      │
 │◄═══════════ 媒体：P2P 或 TURN 中继（不经服务器信令）══════►│
 │                              │                             │
 ├──ping───────────────────────►│                             │
 │◄─────────────────────pong────┤                             │
 │                              │◄──WS close─────────────────┤
 │◄─────────────────────bye─────┤  清除浏览器                 │
 │  （可选）回收对应会话        │                             │
```

---

## 七、错误处理约定

| 情况 | 设备行为 | 服务器行为 |
|---|---|---|
| offer 的 SDP 解析失败 | 回 `error` status=400 | 透传给浏览器 |
| 会话表满（>8） | 回 `error` status=503 | 透传（浏览器可重试） |
| 内部失败（GStreamer） | 回 `error` status=500 | 透传 |
| **收到看不懂的 type** | **忽略 + 记日志，不断连** | 同上 |

★★ 最后一条很重要：**协议演进时新旧版本必须能共存**。
  如果遇到未知消息就断开，将来给协议加个字段就会让老固件全部掉线。

---

## 八、★ 服务器端"只看不改"

服务端**不解析 SDP**，只做 `session` 的映射：

```
session_id ──► 哪个 viewport 连接
           ──► 哪个 device 连接
```

★ 为什么不让服务器碰 SDP：
  · SDP 很大（8 KB），解析是纯浪费
  · 更重要的：**服务器改 SDP 会引入一类极难查的 bug**
    （改错一个 attribute 就可能让 ICE 静默失败）
  · 产品化时 SDP 里可能带敏感信息（内网 IP、指纹），
    少碰 = 少泄漏面

---

## 九、可观测性（排查靠这个）

### 设备侧日志必须包含

```
[wrtc_ws] connecting to wss://<host>/ws?id=cam-01
[wrtc_ws] connected (hello sent)
[wrtc_ws] <- offer session=a1b2c3d4 (sdp 7558 bytes)
[wrtc]    negotiating offer (SDP 7558 bytes)      ← 来自 wrtc_negotiate
[wrtc]    session 3 ready (answer 8201 bytes...)
[wrtc_ws] -> answer session=a1b2c3d4 (8201 bytes)
[wrtc_ws] ping sent / pong ok (rtt 42 ms)
[wrtc_ws] disconnected: <curl 错误串>; reconnecting in 4s (attempt 3)
```

### 服务器侧日志

```
device registered: cam-01 (peer 1.2.3.4)
viewer joined for cam-01: session a1b2c3d4
forwarded offer -> cam-01 (7558 bytes)
forwarded answer -> viewer (8201 bytes)
device cam-01 disconnected (heartbeat timeout)
```

★ 两边的 `session` ID **必须能对上** —— 这是排查"消息去哪了"的唯一线索。

---

## 十、⬜ 已知未做（必须在产品化前解决）

| 项 | 风险 | 说明 |
|---|---|---|
| **浏览器侧无认证** | 🔴 任何人知道设备 ID 就能看画面 | 至少要加 token / 密码 |
| **设备 ID 写死在配置里** | 多台设备需手工区分 | 可以用 MAC 或烧录时写入 |
| **无 TLS 强制** | 🔴 明文传 SDP 和 token | 必须 `wss://`，服务器配证书 |
| **无消息大小上限** | 恶意 client 可发超大帧打爆内存 | 服务器侧加 max_size |
| **无速率限制** | 恶意 client 可刷 offer 打满会话槽 | 同上 |
| **服务器日志可能记录 token** | 密钥泄漏 | 日志里脱敏 |

---

## 十一、与本项目已有代码的关系

| 已有 | 复用方式 |
|---|---|
| `wrtc_negotiate()`（本轮新抽） | **板子直接用**，无需改动 |
| `wrtc_json.{h,c}` | 板子用来解析/生成 JSON 消息 |
| `wrtc_util.h` 的 `wrtc_now_ms()` | 心跳计时 |
| `http_tls.{h,c}` | ★ 不直接用（那是 server 侧），WS 客户端的 TLS 交给 libcurl |
| `libcurl`（已在链接） | `curl_ws_send/recv`，**零新依赖** |

---

## 十二、为什么用 libcurl 而不是 Boost.Beast

| | libcurl ws | Boost.Beast |
|---|---|---|
| 语言 | C（与现有 30+ 个 `.c` 一致） | C++（项目目前**零个** `.cpp`） |
| 依赖 | **已在链接 `-lcurl`** | 需引入 Boost 头（Yocto 里从未构建过） |
| 构建改动 | 无 | 要改 Makefile 支持 C/C++ 混编 |
| 帧处理（掩码/分片/控制帧） | curl 全包 | Beast 也全包 |
| 板端体积 | 无增长 | 未知 |

**结论**：两者在"写业务代码"上都很简单，差别在**工程代价**。
本项目选 libcurl。

★ 若将来需要"服务端也由我们用 C++ 写"，那时引入 Beast 是合理的；
  现在为了一处 WS 客户端改整个构建体系，不划算。
