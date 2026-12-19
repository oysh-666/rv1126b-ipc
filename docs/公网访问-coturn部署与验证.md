# 公网访问：coturn 部署与验证

> **目标**：让设备在**任何网络**下都能被访问（移动数据 / 另一个局域网）。
> **前置结论**：已实测板子 UDP 可出公网、NAT 为**锥形**、STUN 已验证生效。
> **本文档**：从零到"证明 TURN 真的在工作"的操作手册。
> 每一步都给出**判断依据** —— 不是"跑完就完事"。

---

## 零、为什么必须是 STUN + TURN，而不只是 STUN

| 机制 | 作用 | 不够用的场景 |
|---|---|---|
| **host** | 通告自己的内网 IP | 对端在别的网段 ⇒ 路由不到 |
| **STUN → srflx** | 问服务器"我在公网看起来是什么地址" | 对端是**对称 NAT**（如手机 4G/5G 的 CGNAT）⇒ 打洞失败 |
| **TURN → relay** | 由服务器**中继**媒体流 | 无（但**要花服务器带宽**） |

★★ 关键认知：**"任何场景可访问"物理上只能靠 TURN 兜底**。
   这是 NAT 的数学约束，不是实现问题。
   锥形 NAT 下 P2P 成功率约 85%，剩下 15% 和移动数据全靠 TURN。

### ★★ TURN 的带宽成本（这道题必须提前算）

TURN 中继是**双向**的：设备上行 + 浏览器下行，都要过服务器。

```
30 分钟内、1 路 2 Mbps 视频：
  2 Mbps × 3600 秒 / 8  = 900 MB   （单方向）
  中继双向 + 对端下行  ⇒ 实际约 1.8 GB / 小时
```

⇒ 云服务器如果按流量计费，这里会持续烧钱。
  **产品化必须**：优先 P2P（`srflx` 能通就走 P2P），TURN 只做兜底。

---

## 一、服务器准备

### 1.1 必须有

| 项 | 要求 | 检查命令 |
|---|---|---|
| 公网 IP | 云服务器的弹性公网 IP | `curl -4 ifconfig.me` |
| 安全组/防火墙 | 放行 **TCP 3478 与 UDP 3478** | 控制台里看，或在机器上 `iptables -L -n` |
| 中继端口段 | 放行 **UDP 49152-65535**（可改小） | 同上 |

⚠️ **安全组是最常见的失败点**：机器上 `ufw allow` 开了，
   但云控制台的安全组没开 —— 表现为"服务器本机测通、外面连不上"。

### 1.2 推荐：让 coturn **同时**当 STUN 和 TURN 服务器

一台就够。SDP 里我们会填同一个 IP：
- `--webrtc-stun stun://<IP>:3478`
- `--webrtc-turn turn://user:pass@<IP>:3478`

---

## 二、安装

```sh
# Debian / Ubuntu
sudo apt update && sudo apt install -y coturn

# CentOS / RHEL / Rocky
sudo dnf install -y coturn

# 确认版本（>= 4.5 才支持 use-auth-secret 的现代写法）
turnserver --version
```

### 2.1 启用服务

Debian/Ubuntu 的 turnserver **默认不自启**（`/etc/default/coturn` 里有个开关）：

```sh
sudo sed -i 's/^#TURNSERVER_ENABLED=1/TURNSERVER_ENABLED=1/' /etc/default/coturn
grep TURNSERVER_ENABLED /etc/default/coturn     # 应显示 TURNSERVER_ENABLED=1
```

---

## 三、配置（两种认证模式，**二选一**）

### 模式 A：静态用户名密码（先跑通，最快）

`/etc/turnserver.conf`：

```ini
listening-port=3478
fingerprint
lt-cred-mech

# ---- 服务器公网 IP（必须写对，否则 relay candidate 会通告成内网 IP）----
external-ip=<你的公网IP>

# ---- 静态账号 ----
user=rv1126b:<换成强密码>

# ---- 中继端口范围（缩小范围便于在安全组里精确放行）----
min-port=49160
max-port=49200

# ---- 关闭不需要的 ----
no-cli
no-tls
no-dtls
no-multicast-peers
```

### 模式 B：临时凭证（**产品化必须用这个**）

★★ **为什么不能长期用模式 A**：
   设备的 TURN 用户名/密码要写进固件或启动参数，
   **任何人 dump 固件就能白用你的 TURN 带宽** —— 这是持续的经济损失，
   而且没法吊销（除非改所有设备）。

模式 B 的做法：服务器只存一个**共享密钥**，凭证由服务端按需签发、**带有效期**。

`/etc/turnserver.conf`：

```ini
listening-port=3478
fingerprint

# ★ 不再用 lt-cred-mech + user=，改为共享密钥
use-auth-secret
static-auth-secret=<换成一串足够长的随机值>

external-ip=<你的公网IP>
min-port=49160
max-port=49200
no-cli
no-tls
no-dtls
no-multicast-peers
```

凭证生成规则（RFC 5766 附录 / coturn 约定）：

```
username = 过期时间的 Unix 时间戳（秒）
password = base64(HMAC-SHA1(static-auth-secret, username))
```

生成一条试试：

```sh
SECRET='<你写进配置的那个 secret>'
TTL=3600
USER="$(date +%s | awk -v t=$TTL '{print $1+t}')"
PASS="$(printf '%s' "$USER" | openssl dgst -binary -sha1 -hmac "$SECRET" | base64)"
echo "username=$USER"
echo "password=$PASS"
```

⚠️ **密码里的 `+/=` 在 URL 里要转义**（`+`→`%2B`、`/`→`%2F`、`=`→`%3D`），
   否则 `turn://user:pass@host` 解析会错位。

> 本项目当前阶段：设备端只支持**静态** TURN URL。
> 用模式 B 需要额外写一个"向自家服务端要凭证"的环节 —— 见第七节。

### 2.2 重启并检查

```sh
sudo systemctl restart coturn
sudo systemctl status coturn --no-pager
sudo ss -lunp | grep 3478          # 应有 turnserver 在监听
```

---

## 四、验证（三级，逐级排除）

### ① 服务器本机：STUN 通了没

```sh
# coturn 自带工具
turnutils_stunclient -p 3478 <你的公网IP>
```

期望看到 `Response ... XOR-MAPPED-ADDRESS` 且地址是你的公网 IP。
❌ 若卡住无响应 ⇒ 服务没起 / 端口没放行 / `external-ip` 写错。

### ② 服务器本机：TURN 分配（Allocate）成功了没

这是**比 STUN 更难也更能说明问题**的一步 —— 它真正申请了中继端口。

```sh
turnutils_uclient -v -u rv1126b -w '<密码>' <你的公网IP>
```

期望看到：
```
allocate processed, relay addr = ...
```
❌ `401 Unauthorized` ⇒ 账号密码不对
❌ `Cannot allocate` ⇒ 中继端口段被防火墙挡了（`min-port`/`max-port`）

### ③ 设备侧：真的拿到 `relay` candidate 了没

★ **这一步才是本项目真正关心的**。用我们自己的工具（`stun_probe`）只能测 STUN；
TURN 要用第 6 节的 `--webrtc-ice-relay` 方法验证。

---

## 五、设备端接入

### 5.1 参数

```sh
./media_main ... \
    --webrtc-stun stun://<公网IP>:3478 \
    --webrtc-turn turn://rv1126b:<密码>@<公网IP>:3478
```

⚠️⚠️ **必须填 IP，不能填域名**：
   实测本板 `/etc/resolv.conf` **不存在**（文件都没有），**没有任何 DNS 解析能力**。
   填域名的结果是"静默地拿不到 srflx/relay candidate"，**不报错** ——
   看起来像"配了没生效"。
   启动日志里 `wrtc_ice_check_cfg()` 会明确告警这一点。

### 5.2 启动日志应该看到

```
[wrtc] STUN: stun://<IP>:3478
[wrtc] TURN: turn://rv1126b:***@<IP>:3478 (password masked)
[wrtc] ICE config: OK (local/LAN mode if nothing above)
...
[wrtc] ICE: stun-server = stun://<IP>:3478
[wrtc] ICE: turn-server added = turn://rv1126b:***@<IP>:3478 (password masked)
```

★ 密码在日志里是 `***`（`ice_url_mask()` 脱敏）。**不要**为了"看清配置"
    去掉脱敏 —— 日志经常被整份贴出来排查。

### 5.3 检查 answer 里的 candidate 类型

```sh
curl -sk -X POST --data @offer.json https://<板子IP>:8000/api/offer | \
  python3 -c "import sys,json;print('\n'.join(l for l in json.load(sys.stdin)['sdp'].split('\r\n') if 'a=candidate' in l))"
```

期望能看到 **三种**：

```
... 192.168.0.158 42272 typ host    raddr ...
... 117.147.107.9 3773  typ srflx   raddr 192.168.0.158 rport 42272
... <TURN公网IP>  <随机端口> typ relay raddr <TURN公网IP> rport 0
```

❌ 只有 `host` ⇒ STUN/TURN 都没生效（看 5.2 的日志）
❌ 有 `host`+`srflx` 但没有 `relay` ⇒ TURN 那步失败了（`add-turn-server` 被拒或 Allocate 失败）

---

## 六、★★ 最难的一步：证明 TURN **真的**在工作

**问题**：设备局域网可达时，浏览器会**优先走 host candidate**（延迟最低），
所以"能看到画面"**完全不能证明 TURN 是好的** ——
TURN 坏着也照样出画面，直到你出门用 4G 才发现连不上。

### 验证方法：强制 relay-only

```sh
./media_main ... --webrtc-stun ... --webrtc-turn ... --webrtc-ice-relay
```

`--webrtc-ice-relay` 会把 `ice-transport-policy` 设为 `relay`，
**排除 host 和 srflx** ⇒ 媒体**只能**经 TURN 转发。

判据：
| 结果 | 含义 |
|---|---|
| **能出画面** | ✅ TURN 链路完整可用（SDP / Allocate / Permission / ChannelBind 全通）|
| 连不上 | ❌ TURN 有问题，看服务器日志 `journalctl -u coturn -f` |

★ 这时再看服务器的中继端口，能看到确实有流量：
```sh
sudo ss -lunp | grep -E '4916|4917|4918'      # 有 relay 端口被占用
sudo iftop -nP -f 'udp portrange 49160-49200' # 看实际带宽
```

⚠️ `wrtc_ice_configure()` 里有一道防护：**`--webrtc-ice-relay` 但没配 TURN**
   时会**拒绝** relay-only 并回退到 `all`，同时在日志里说明。
   因为那种组合下一个 candidate 都产不出来 ⇒ 永远连不上，
   而现象是"什么都连不上"，最容易让人以为是别的问题。

---

## 七、常见故障对照表

| 现象 | 最可能的原因 | 判断方法 |
|---|---|---|
| 服务器本机 STUN 通，板子拿不到 srflx | 板子 UDP 出不去 / `external-ip` 错 | 板子跑 `stun_probe <IP> 3478` |
| 板子日志 `ICE config: OK` 但 answer 只有 host | 配的是**域名**但板子没 DNS | 看启动日志有没有 "no /etc/resolv.conf" 告警 |
| 有 srflx 无 relay | `add-turn-server` 返回 FALSE | 搜日志 "add-turn-server REJECTED" |
| `add-turn-server REJECTED` | 密码里有 `:@/+` 等未转义 | URL 转义后再试 |
| relay 有了但连不上 | 安全组没放开中继端口段 | 服务器上 `ss -lunp` 看 relay 端口是否在监听 |
| 局域网正常、4G 连不上 | 正常现象（P2P 打洞失败） | 需要 TURN；确认 relay candidate 存在 |
| 用了几分钟就断 | TURN 凭证过期（模式 B） | 看 coturn 日志 `401` |

---

## 八、当前状态与本项目待办

### ✅ 已完成并实测（2026-11-01）

| 项 | 证据 |
|---|---|
| 板子 UDP 出公网 | `stun_probe` 实测 RTT 29~36ms |
| NAT 类型 | **锥形**（跨目的地映射端口一致）⇒ P2P 约 85% |
| STUN 生效 | answer 出现 `typ srflx`，映射地址与独立探测一致 |
| 对照验证 | 不配 STUN 只有 9 个 host；配了 9 host + 3 srflx |

### ⬜ 待做

- [ ] coturn 部署（本文档 1~4 节）
- [ ] 设备端 `--webrtc-turn` + `--webrtc-ice-relay` 端到端验证（第 6 节）
- [ ] **信令通道反转**（设计稿第一节）：板子主动连公网 WebSocket
      —— ★ 不做这个，媒体通了也没用，因为**浏览器连不上板子的信令端口**
- [ ] TURN 临时凭证接入（模式 B）
- [ ] 板子 DNS 修复（当前只能填 IP）

★★ **注意顺序**：媒体的 TURN 只是**一半**。信令（SDP 交换）走的是
   板子上的 HTTPS 服务（`:8000`）—— 那是个 **server**，公网浏览器
   连不上它。所以公网访问**必须**同时做信令通道反转。
   详见 `docs/公网可达性与双向音频-设计方案.md` 第一节。
