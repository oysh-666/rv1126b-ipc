# 跨公网 P2P 连通性验证

> 这是 `docs/公网访问-WebSocket信令部署.md` 的配套验证记录。
> 那份文档讲"怎么部署"，这份专讲**"到底通不通、走的是哪条路"**。

---

## 1. 为什么单独要做这件事

之前的全部验证都是在**开发机**上做的，而开发机和板子**在同一个 NAT 后面**
（STUN 实测两者公网出口都是 `117.147.107.9`）。

那种情况下：

- ICE 必然选 `host` 候选直连 → **信令走了公网，媒体根本没跨网**
- 看起来"通了"，但什么都没证明

而"强制 relay"能证明公网可通 —— **但那恰好关掉了 P2P**。

所以「P2P 能不能跨公网打洞」这条最常用的路径，一直没被验证。本文补上。

---

## 2. 第一个坑：客户端不配 TURN，媒体照样走 TURN

这是最反直觉、也最重要的一条。

### 错误的推理（我一开始就是这么想的）

> "客户端只配 STUN，没配 TURN，所以它用不了对端的 relay 候选 ——
> 因为没有 credentials，申请不了 allocation。"

### 实测结果（抓包直接证伪）

环境：板子配 TURN，客户端（ECS 上的 aiortc）**只配 STUN**。

```
=== ④ 停止抓包 ===
pcap 大小: 749207 字节
=== ⑤ 分析 ===
   1631 117.147.107.9.3733 -> 172.24.30.216.49183
=== ⑥ 逐条判定 ===
  端口 49183 : ★ 被 turnserver 持有 → 走 TURN 中继
```

**媒体全部落在 turnserver 的中继端口上。**

### 机制

板子自己配了 TURN 并建立了 allocation。当板子通过它的 relay 候选向客户端
发 STUN binding request 时，**TURN 服务器会自动为那个对端地址建立 permission**。
于是客户端打向 `139.196.177.95:49183` 的包能穿过中继。

换句话说：**只要有一端配了 TURN，另一端的 relay 候选就"活"了。**

### 后果

| 现象 | 说明 |
|---|---|
| ICE 0.1 秒完成 | 因为在走现成的中继通道，**根本没打洞** |
| 看起来一切正常 | 协商、DTLS、媒体全部 OK |
| 但每路 2 Mbps 全算服务器流量 | 按云主机流量计费，这是真金白银 |

⇒ **验证 P2P 时必须把两端的 TURN 都去掉。** 只关一端等于没测。

---

## 3. 第二个坑：`track` 事件不是媒体证据

`aiortc` 的 `on("track")` 在 `setRemoteDescription` 之后就会触发
（因为 offer 声明 `recvonly`、answer 对应 `sendonly`，接收器就建好了），
**不需要真的收到任何 RTP**。

实测：对照组（ICE 停在 `checking`、DTLS 从未 connected）**同样**打印
`tracks = ['audio','video']`。

⇒ 我一开始把"收到 track"当成了"连上了"，差点又是一次假绿。
真正的媒体证据只能看 `inbound-rtp` 的 `packetsReceived`，或者抓包。

---

## 4. 第三个坑：`getStats()` 里没有 ICE 层

`aiortc 1.15` 的 `RTCPeerConnection.getStats()` 只聚合 sender/receiver：

```python
merged = RTCStatsReport()
coros = [x.getStats() for x in self.getSenders()] + [
    x.getStats() for x in self.getReceivers()   # ← 只有这些
]
```

**没有 `candidate-pair` / `local-candidate`**（规范里有，aiortc 没实现）。
而 `pc._transport._connection` 这条私有路径在 1.15 里也没了。

⇒ 拿"选中的候选对"只能靠抓包看端口归属，比猜内部结构可靠得多。

---

## 5. 第四个坑：本机多网卡会造出"假可用"候选

服务器上有 `docker0`（172.17.0.1）。`aioice` 会给**每个网卡**都建候选：

```
host/172.24.30.216:36348    ← eth0，真的可用
host/172.17.0.1:56743       ← docker0
srflx/139.196.177.95:56743  ← 绑在 docker0 的 socket 上
srflx/139.196.177.95:36348  ← 绑在 eth0 的 socket 上，真的可用
```

绑在 docker0 上的那些：出向仍走 eth0 并被 SNAT（所以 **STUN 能拿到正确的
公网映射地址**），但回包进来时目的地址是 eth0 的地址、socket 绑在 docker0
⇒ **收不到**。

表现就是"有 srflx 候选却打不通，最后退到 relay"。

修法：把地址收集限死到一个网卡（`--bind-ip`）。

```python
import aioice.ice as _ai
_ai.get_host_addresses = lambda **_kw: ["172.24.30.216"]
```

> ⚠️ 用 `**_kw` 接参：aioice 是**按关键字**调用的
> （`get_host_addresses(use_ipv4=..., use_ipv6=...)`），写成位置参数名会 TypeError。

---

## 6. 第五个坑：`tcpdump -i any` vs `-i eth0`

实测这台 ECS 上：

| 用法 | 结果 |
|---|---|
| `-i eth0` | **抓不到** EIP 入向的 UDP（pcap 里一个公网包都没有） |
| `-i any` | 能抓到 `117.147.107.9.xxxx > 172.24.30.216.xxxx` |

第一次用 `-i eth0` 时，pcap 只有 11 个包（全 DNS），
而板子日志显示它推了 **558 帧视频** —— 差点又得出"没有外部流量"的错误结论。

⇒ 对外网流量一律用 `-i any`，并且**先确认 pcap 大小合理**再看结论。

还有一个更隐蔽的坑：脚本里 `kill $TCPDUMP_PID` 如果没杀掉（PID 是子 shell），
**上一次的 pcap 会被当成这一次的结果**。第一次就拿到了完全相同的
"1631 包"却又以为是新抓的。

⇒ 必须 `pkill -9 tcpdump` + `timeout` 双保险 + 检查 pcap 大小。

---

## 7. 正确做法与结果

### 7.1 测试条件

| 项 | 客户端（ECS） | 板子 |
|---|---|---|
| STUN | `stun:139.196.177.95:3478` | 同 |
| TURN | **不给** | **不配** |
| 公网出口 | `139.196.177.95`（EIP） | `117.147.107.9`（家庭 NAT） |
| 网卡 | 限定 `172.24.30.216` | — |

### 7.2 结果

```
本地候选   : {'host': 2, 'srflx': 2}
             ['host/172.24.30.216:53827', 'srflx/139.196.177.95:53827', ...]
设备候选   : {'host': 9, 'srflx': 3}          ← 无 relay
ICE 状态   : completed（0.10s）
DTLS/连接  : connected  轨迹=['connecting', 'connected', 'closed']
实际收到   : audio 312 包 / video 1158 包
```

抓包：

```
   1738 117.147.107.9.3674 > 172.24.30.216.53827
     18 172.24.30.216.53827 > 117.147.107.9.3674
```

| 判据 | 值 |
|---|---|
| 板子公网 IP 出现次数 | **1756** |
| 目的端口 53827 归属 | **未被 turnserver 持有**（只有 3478） |
| 两端 relay 候选 | 都没有 |
| 实际媒体 | 1470 个 RTP 包 |

**⇒ 跨公网 P2P 成立。** 板子的公网 IP 直接与服务器通信，全程无中继。

### 7.3 对照组

```
python3 p2p_probe.py --no-ice
```
不给任何 ICE 服务器 ⇒ 双方只剩**对端不可达的 host 候选**
（服务器 `172.24.30.216`，板子 `192.168.0.158`）：

```
本地候选   : {'host': 2}
ICE 状态   : checking
DTLS/连接  : new  轨迹=['connecting', 'closed']
```

按预期失败。⇒ 正例的"能连上"确实来自 srflx 候选，不是碰巧。

---

## 8. 结论与运维含义

### 8.1 已证实

| 项 | 结论 |
|---|---|
| STUN 打洞 | ✅ 两端都不配 TURN 时，0.1s 建立 P2P，媒体直连 |
| TURN 兜底 | ✅ 任一端配 TURN 都能连通（对称 NAT 场景可用） |
| 信令 | ✅ WebSocket 反向连接，板子无需公网 IP |

### 8.2 需要注意的成本风险

**板子配了 TURN 时，实测媒体会走中继**（抓包看到 1976 个包落在
turnserver 的 49192 端口上），而不是先尝试 P2P。

这意味着：

- 每路观看 2 Mbps 全部计入云主机流量
- 即使双方 NAT 允许打洞也一样

**建议**：生产部署时按场景决定：

| 场景 | 建议 |
|---|---|
| 家庭/小型 IPC，双方 NAT 友好 | 板子**不配** TURN，靠 STUN；失败时用户加 `relay=1` 再试 |
| 需要"一定能看" | 配 TURN，接受流量成本 |

> ⚠️ 本轮**没有**查清"为什么配了 TURN 就优先走中继"（按 RFC 8445，
> srflx 的 type preference 100 高于 relay 的 0，理论上应优先直连）。
> 实测现象明确，机制待查。查法：读 `GStreamer webrtcbin` 的候选排序，
> 或抓 ICE 检查阶段的 STUN binding request 看它先试哪个 pair。

---

## 9. 复现方法

```sh
# ① 板子：去掉 WRTC_TURN，只留 WRTC_STUN，重启
adb shell "sed -i 's|^WRTC_TURN=.*|#off|' /userdata/webrtc/signal.conf"
adb shell "for p in \$(pidof cam_mgr) \$(pidof media_main); do kill -9 \$p; done"
adb shell "/etc/init.d/cam_app start"

# ② 服务器：跑探测 + 抓包（脚本在 /tmp/capture_p2p.sh）
sh /tmp/capture_p2p.sh --bind-ip 172.24.30.216

# ③ 对照组
python3 /opt/signaling/p2p_probe.py --no-ice
```

**判据只有一条**：抓包里的目的端口**是否被 `turnserver` 持有**。
不要看 candidate type，也不要看"收到 track"。
