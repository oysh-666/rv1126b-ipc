# 信令 TLS（自签证书）部署与验证

> 目标：把 `ws://` 换成 `wss://`，让访问码、token、SDP 不再明文过公网，
> 同时让浏览器进入**安全上下文**（麦克风对讲只在这个条件下可用）。
>
> 完成日期：2026-11-02

---

## 一、为什么选自签证书

| 方案 | 成本 | 问题 |
|---|---|---|
| Let's Encrypt + 真实域名 | 免费 | 需要 **域名 ICP 备案**（域名 + 解析到大陆 IP 就触发） |
| Cloudflare Tunnel | 免费 | 要改整套入口拓扑，且板子那条反向 WS 还得单独处理 |
| **自签证书** | 0 | 每个客户端要**手动装一次**证书 |

当前是个人项目、单台设备、少量观看端 ⇒ 手装一次的代价可以接受。
将来要给别人用，再换正规证书（服务端换成 `--cert/--key` 指向新文件即可，
板子端把新证书推到同一路径，代码零改动）。

> ⚠️ 澄清一个常见误解：nginx + 真实域名"不用证书"是**错觉**。
> 它照样有证书，只是签发者是浏览器**预装的根 CA**（ISRG Root X1）。
> 自签证书的差别只在于"签发者不在信任库里"，所以要多一步安装。

---

## 二、生成的证书长什么样

用 `app/tools/net/wrtc/make_cert.py`（**不要**用 `openssl req -x509 -days`，
理由见下面坑 ① 和坑 ②）。

```sh
python3 make_cert.py 139.196.177.95 /opt/signaling
```

产物：

```
notBefore = 2020-01-01 00:00:00 UTC
notAfter  = 2036-01-01 00:00:00 UTC
SAN       = DNS:localhost, IP:139.196.177.95, IP:127.0.0.1
BasicConstraints: critical, CA:TRUE
KeyUsage: critical, digitalSignature/keyEncipherment/keyCertSign
```

三个关键点：

1. **SAN 里必须是 `IP:` 类型**。把 IP 填进 `DNS:` 是无效的 ——
   OpenSSL 对 IP 字面量走 `iPAddress` 分支校验，两者不通用。
2. **`CA:TRUE`**：自签证书要能被"装进信任库当根"，必须带这个扩展。
3. **自己签自己** ⇒ 它同时是信任根和叶证书，一个文件就够，
   不需要 chain（`srv.crt` 单文件既是 CA bundle 又是服务器证书）。

---

## 三、服务端配置

证书放 `/opt/signaling/`，**私钥 0600**：

```sh
/opt/signaling/srv.crt    0644   # 服务器证书 = 板子的 CA = 手机要装的那个
/opt/signaling/srv.key    0600   # 私钥，绝不能进 static/
/opt/signaling/static/srv.crt    # 页面下载用（同一个文件）
```

systemd unit 里加两行：

```ini
--cert /opt/signaling/srv.crt \
--key  /opt/signaling/srv.key  \
```

`signaling_server.py` 内部：

```python
ssl_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ssl_ctx.load_cert_chain(args.cert, args.key)
```

一个端口 8443 同时提供三件事：

| 路径 | 用途 |
|---|---|
| `https://…:8443/` | 观看页面 |
| `https://…:8443/srv.crt` | 证书下载（装进客户端信任库） |
| `wss://…:8443/ws` | 信令 |

### 验证顺序（**梯子式**，每步失败原因都不同）

```sh
# ① 不带 -k：应该 exit=60（证书不受信）—— 证明 TLS 真的开了
curl -s -o /dev/null -w '%{http_code}\n' https://139.196.177.95:8443/api/ping

# ② -k：忽略校验，只看业务是否正常
curl -sk https://139.196.177.95:8443/api/ping

# ③ ★ 关键的一步：用自带证书【严格校验】
curl -s --cacert /opt/signaling/srv.crt https://139.196.177.95:8443/api/ping
```

第 ③ 步返回 200 才有意义 —— 它同时证明了
**证书链能串上** + **SAN 里的 IP 和 URL 里的 IP 对得上**。
只测第 ② 步（`-k`）会漏掉这两个问题。

---

## 四、板子端改动

### 4.1 为什么必须显式给 CA

板子 rootfs **没有 ca-certificates 包**（连 `/etc/ssl/certs/` 目录都不存在），
curl 零信任根 ⇒ wss 必然失败。所以要把服务端证书推到板子：

```sh
adb push srv.crt /userdata/webrtc/srv.crt    # 0644
```

配置 `/userdata/webrtc/signal.conf`：

```sh
WRTC_WS_URL=wss://139.196.177.95:8443/ws
WRTC_WS_CA=/userdata/webrtc/srv.crt
WRTC_WS_TOKEN=<token>
WRTC_WS_ID=cam-01
WRTC_TURN=turn://board-cam01:<pw>@139.196.177.95:3478
```

### 4.2 代码改动

`wrtc_ws.h` / `wrtc_ws.c` 新增 `psz_ca_file`，只在 `wss://` 时生效：

```c
if (0 == strncmp(ac_url, "wss://", 6u))
{
    if ('\0' != pst_ws->ac_ca_file[0])
    {
        (void)curl_easy_setopt(pst_curl, CURLOPT_CAINFO, pst_ws->ac_ca_file);
        (void)curl_easy_setopt(pst_curl, CURLOPT_SSL_VERIFYPEER, 1L);
        (void)curl_easy_setopt(pst_curl, CURLOPT_SSL_VERIFYHOST, 2L);
    }
}
```

> **刻意不用 `CURLOPT_SSL_VERIFYPEER=0`。**
> 那等于把 wss 降级成"只加密不认证"：中间人可以随意冒充服务器，
> 而信令里走的是访问码和 SDP —— 拿到 SDP 就能旁路推流。
> 既然能推一个 1.2 KB 的文件上去，就没有理由关验证。

另外加了三条**前置检查**（都在 `wrtc_ws_create()`，报错早于握手）：

- `wss://` 但没配 CA → 明确提示"本板没有 CA bundle，握手必失败"
- CA 文件不可读 → 打印 errno（`access()` 先查，不等 curl 报含糊错误）
- `ws://` 却配了 CA → 提示会被忽略

配置入口有三处，都已打通：
`--webrtc-ws-ca`（CLI）→ `str_webrtc_ws_ca`（config）→ `psz_ca_file`（ws cfg）→
`WRTC_WS_CA`（`/userdata/webrtc/signal.conf`）。

### 4.3 验证

```sh
adb shell "grep -aE 'wrtc_ws' /userdata/log/cam.log | tail -5"
```

期望：

```
[wrtc_ws] connecting to wss://139.196.177.95:8443/ws?role=device&id=cam-01
[wrtc_ws] connected (#1), sending hello
[wrtc_ws] <- welcome (server accepted us)
```

服务端对应：

```
INFO  listening on wss://0.0.0.0:8443 (ws path /ws, static /opt/signaling/static)
INFO  device registered: cam-01 (peer 117.147.107.9:3602)
```

---

## 五、踩的坑

### 坑 ① 重复的 critical 扩展 ⇒ Python 拒绝加载证书

第一次生成时用了：

```sh
openssl req -x509 ... -addext "basicConstraints=critical,CA:TRUE" \
                       -addext "keyUsage=critical,..."
```

现象：

```
ssl.SSLError: [X509] unknown error (_ssl.c:3851)
```

`openssl x509 -text` 一看，`Basic Constraints` 出现了**两次**：

```
X509v3 Basic Constraints: critical
    CA:TRUE
X509v3 Subject Alternative Name: ...
X509v3 Basic Constraints: critical     ← 重复！
    CA:TRUE
```

原因：`openssl req -x509` 自己已经加了 basicConstraints，`-addext` 是**追加**不是覆盖。
OpenSSL 3.0 遇到重复的 critical 扩展直接拒绝加载。

> 排查技巧：`openssl x509 -in srv.crt -noout -text | grep -E "X509v3 .*:" | sort | uniq -c`
> 每项都应该是 1。

### 坑 ② 板子没有 RTC 电池 ⇒ `certificate is not yet valid`

这是最值得记的一条。

现象：板子换 wss 后一直重连，日志只有一行含糊的错误：

```
[wrtc_ws] !! connect failed: SSL peer certificate or SSH remote key was not OK
```

`curl_easy_strerror()` 只给**类别**不给**原因**。加上 `CURLOPT_ERRORBUFFER`
才看到真话：

```
[wrtc_ws]    detail: SSL certificate problem: certificate is not yet valid
```

根因：

```
板子系统时间  = Fri Jan  1 12:07:14 UTC 2021
证书 notBefore = Nov  2 01:43:27 2026 GMT     ← 在板子眼里"还没生效"
```

板子 `/dev/rtc0` 里存的**就是** 2021-01-01（出厂默认值），kernel 开机时
`rockchip-rtc: setting system clock to 2021-01-01T12:00:00 UTC (1609502400)`。
没有电池、没有 `ntpd/ntpdate`，所以时间永远是它。

修法：把 `notBefore` 回溯到 **2020-01-01**（`make_cert.py` 已内置），
覆盖"时间错但不太离谱"的所有情况。

> ⚠️ 这一条对**任何**要校验证书的嵌入式项目都成立：
> 设备时钟不可信时，"证书有效期"是第一个炸的地方。
> 指纹固定（certificate pinning）或放宽 notBefore 都是常规解法。

### 坑 ③ 只测 `curl -k` 会漏掉一半问题

`-k` 只证明"加密通道能建立"，不证明：
- 证书链能不能串到信任根
- SAN 里的地址和实际访问的地址是否一致

必须用 `--cacert <证书>` 做严格校验，才是板子/浏览器真实遇到的条件。

---

## 六、客户端安装证书

### 浏览器（桌面）

访问 `https://139.196.177.95:8443/` → 警告页点「高级」→「继续前往」
→ 下载 `https://139.196.177.95:8443/srv.crt` → 双击 → 安装到
**「受信任的根证书颁发机构」** → 重启浏览器。

> ⭐ 有意思的是：**不装也能用麦克风**。
> Chrome 对"用户已确认例外的 HTTPS 页面"，`isSecureContext` 仍然是 `true`。
> 装证书只是为了消掉每次访问的红色警告 + 地址栏"不安全"字样。

### 手机

**iOS**：
1. Safari 打开 `https://139.196.177.95:8443/srv.crt` → 允许下载描述文件
2. 设置 → 已下载描述文件 → 安装
3. ⚠️ **必须再做一步**：设置 → 通用 → 关于本机 → **证书信任设置** → 打开开关
   （漏了这步 99% 的人会以为装失败）

**Android**：
设置 → 安全 → 加密与凭据 → 安装证书 → **CA 证书** → 选择下载的 `srv.crt`

---

## 七、验证记录（2026-11-02）

| 检查项 | 结果 |
|---|---|
| 服务端不带 `-k` 访问 | `exit=60`（证书不受信）✅ 符合预期 |
| `curl -sk /api/ping` | `200 {"ok":true,...}` |
| `curl --cacert srv.crt /api/ping` | `200` ✅ 链 + SAN 都对 |
| `https://…/srv.crt` | `200, 1269 B`（后改为 1204 B 回溯版） |
| `https://…/` | `200, 73734 B` |
| 板子日志 | `connected (#1), sending hello` + `<- welcome` |
| 服务端日志 | `listening on wss://` + `device registered: cam-01` |
| Python 端到端（严格校验） | `api/ping 200` → `api/auth token len=144` → `wss open (TLS verified)` → `authed` |

### 控制组（证明校验真在起作用）

| 客户端信任配置 | 结果 |
|---|---|
| 用系统 CA（无自签证书） | `CERTIFICATE_VERIFY_FAILED: self signed certificate` ✅ 拒绝 |
| 给错误的"证书"（拿私钥冒充） | `NO_CERTIFICATE_OR_CRL_FOUND` ✅ 拒绝 |
| 给正确的 `srv.crt` | `200` ✅ 通过 |

---

## 八、遗留问题

### 板子系统时间错误（未修，独立问题）

```
date                 → Fri Jan  1 12:07:14 UTC 2021
/sys/class/rtc/rtc0  → 2021-01-01 12:07:44
busybox 有           → date -s / rdate / wget / nc
busybox 没有         → ntpd / ntpdate / chronyc / hwclock
```

影响面：

1. **日志时间戳全是 2021** —— 排查问题时极具误导性
2. **录像文件名/目录时间会是 2021** —— 回放列表按时间排序会全乱
3. 证书有效期校验（已用回溯 notBefore 绕过，但治标不治本）

可行的修法（按侵入性排序）：

- **A. 启动时用 `wget` 取服务端时间**
  服务端加 `GET /api/time` 返回纯文本 epoch，板子
  `wget --no-check-certificate -q -O - https://<ip>:8443/api/time` 然后 `date -s @<epoch>`。
  ⚠️ 这里**允许**跳过证书校验：时间引导是"先有鸡还是先有蛋"的问题
  （验证证书需要正确时间），业界惯例就是用明文 NTP。取到的只是一个整数，无敏感性。
- **B. 换块带电池的 RTC / 焊电池座**
- **C. 装 `ntpdate` + 指定 IP 的 NTP 服务器**（板子无 DNS，必须用 IP）

当前选择：**未做**，因为不影响音视频链路，且需要动服务端接口。
先用回溯证书保通，把时间问题单独立项。
