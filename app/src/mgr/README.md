# cam_mgr —— 进程管理器

`cam_mgr` 是设备上的**唯一常驻管理进程**，职责只有三件：

1. 拉起并看护 `media_main`（媒体）与 `ota_main`（升级）
2. 通过**进程间心跳**判断它们「活着」还是「卡死」
3. 新固件启动后，在健康窗口结束时执行 `ota_main confirm`（关掉 U-Boot 自动回滚计时器）

它**不做**任何媒体、网络、升级写入的事 —— 这一条由依赖关系强制（见下）。

---

## 1. 三个进程的关系

```
            ┌──────────────┐
            │   cam_mgr    │  常驻，唯一管理者
            └──────┬───────┘
        fork/exec  │  fork/exec
       ┌───────────┴───────────┐
       ▼                       ▼
┌──────────────┐        ┌──────────────┐
│ media_main   │        │  ota_main    │
│ 采集/编码/    │        │ 常驻轮询升级  │
│ RTSP/WebRTC  │        │ 写槽位/重启   │
└──────────────┘        └──────────────┘
```

`ota_main` **不是**被 cam_mgr 按需启动的一次性工具，而是与 `media_main`
平级的常驻进程：它自己读 `ota.conf` 的 `poll_sec`，周期性检查服务端版本。
cam_mgr 只负责「它死了就拉起来」。

> 这一点是设计上的关键分歧点。早期版本让 cam_mgr 在开机时跑一次
> `ota_main` 做升级检查，结果引入了一堆问题：检查窗口、超时、与
> `confirm` 抢同一把锁、升级期间 media 没人管。改成常驻后，
> 升级节奏完全由 `ota_main` 自己的配置决定，cam_mgr 的状态机只剩
> 「健康 → confirm」这一条路径。

## 2. 为什么心跳必须走 IPC，而不是文件或 `waitpid`

| 方案 | 能回答的问题 | 结论 |
|---|---|---|
| `waitpid` | 子进程**退出**了吗 | 不够：进程卡在死锁里照样"活着" |
| pid 文件 + `kill(pid,0)` | 进程**存在**吗 | 不够：僵尸/卡死都算存在 |
| 文件 `mtime` 心跳 | 它还**调度**过吗 | 能，但需要反复 stat，且无法证明"业务线程在跑" |
| **Unix socket 心跳** | 它在跑，且**能收发** | ✅ 采用 |

选 `AF_UNIX` + `SOCK_DGRAM` + 抽象命名空间，配套 `SO_PASSCRED`：

- **身份可信**：心跳里的 pid 来自内核 `SCM_CREDENTIALS`，发送方无法伪造
- **无文件残留**：抽象命名空间没有文件节点，进程崩溃后端点名立即释放，
  不会留下一个让下次启动 `EADDRINUSE` 的 socket 文件
- **无连接管理**：DGRAM 不需要 `accept`/断线重连，管理端只是一个
  `recvmsg` 循环
- **代价可接受**：只能本机通信 —— 而"看护本机进程"本来就不需要跨机

心跳参数（`lib/ipc/hb.h`，可用 `-D` 覆盖）：

| 常量 | 默认 | 含义 |
|---|---|---|
| `HB_BEAT_PERIOD_MS` | 1000 | 发送周期 |
| `HB_PEER_TIMEOUT_MS` | 3500 | 超过即判 `STALE`（= 3.5 个周期） |
| `HB_MGR_NAME` | `cam_mgr.hb` | 管理端端点名（抽象命名空间） |
| `HB_ROLE_EP_PREFIX` | `hb_` | 每个角色一个端点，如 `hb_media_main` |

**周期必须远小于超时**：否则单次丢包就会被误判成卡死，进而触发一次
无意义的重启（重启媒体进程 = 断流几秒）。

## 3. 依赖边界（安全属性，不是优化）

| 二进制 | 链接的库 | 后果 |
|---|---|---|
| `media_main` | mpp/rkaiq/gst/opus/alsa/speexdsp… | 媒体功能 |
| `ota_main` | **仅** curl + openssl + bz2 | 能写槽位，所以保持最小 |
| `cam_mgr` | **仅** pthread（+ 只读 `ota_slot`） | **原理上不可能损坏 boot 状态** |

`cam_mgr` 如果要改槽位，只能 `fork/exec ota_main confirm` 交给对方做。
`Makefile` 里 `MGR_SRCS` 明确只列 `lib/ota/ota_slot.c` 一个文件，
且注释标明这一行是**安全边界**。

## 4. 配置

默认路径 `/userdata/mgr/mgr.conf`（`--conf <path>` 可覆盖）。
优先级：**内置默认值 < 配置文件 < 命令行**。

```
# 启动媒体进程的方式（脚本里必须用 exec，否则 cam_mgr 的"子进程"是 shell）
media_script=/userdata/mgr/start_media_main.sh

# 心跳里期望的角色名
media_role=media_main
ota_role=ota_main

# ota_main 二进制（confirm 时 exec 它）
ota_bin=/userdata/ota_main

# 进程退出后是否自动重启
restart_media=1
restart_ota=1

# 静默超过 n 秒视为卡死并重启；0 = 只告警不动作（默认，避免误杀）
stuck_restart_sec=0

# 新固件确认策略
confirm=1
health_sec=20            # 必须连续健康这么久才确认
confirm_timeout_sec=120  # 超时则放弃确认，交给 U-Boot 回滚
```

> `media_script` 必须是脚本而不是直接写二进制：板子上需要先 source
> `gst-env.sh` 并设置 `LD_LIBRARY_PATH`，否则动态库加载失败。
> 脚本里**必须用 `exec`**：用 `&` 的话 cam_mgr 的子进程是 shell，
> 心跳角色、`waitpid` 回收、重启逻辑全都会指向错误的 pid。

重启有 5 秒最小间隔（`MGR_RESTART_MIN_GAP_MS`），防止一个必然崩溃的
二进制把 cam_mgr 变成 fork 炸弹。被限速时只打**一条**
`restart ... throttled`，不会每 tick 刷屏。

## 5. 状态机（`mgr_upgrade.c`）

```
IDLE ──(本槽尚无 successful_boot)──► WAIT_HEALTH
                                        │ 连续健康 health_sec
                                        ▼
                                   CONFIRMING ──ok──► DONE
                                        │ 超过 confirm_timeout_sec
                                        ▼
                                     GIVEUP   （不改任何东西，让 U-Boot 回滚）
```

要点：

- **只有 `WAIT_HEALTH` 通过才确认**。刚升级完就 confirm，等于把
  「能启动」当成「功能正常」—— 一个起不来的媒体进程也会被标记为成功。
- **`GIVEUP` 不做任何补救动作**。回滚由 U-Boot 负责（`tries_remaining`
  耗尽后选另一个槽）。cam_mgr 若自己也去改槽位，两个系统会打架。
- `mgr_upgrade` 里**没有**开机 OTA 检查逻辑 —— 那是 `ota_main` 的职责。

## 6. 操作手册

```sh
# 启动（init 脚本 S92cam_app 已在开机时做同样的事）
# 日志由 cam_mgr 内部的 cam_log(LOG_LOCAL0) → rsyslogd 落盘，
# 不再重定向到 cam_mgr.out
cd /userdata && setsid './cam_mgr --conf /userdata/mgr/mgr.conf' \
  < /dev/null > /dev/null 2>&1 &

# 看三个进程是否都在
pidof cam_mgr media_main ota_main

# 看配置是否按预期生效（启动时会 dump 一次）
grep "mgr_cfg:" /userdata/log/cam_mgr.log

# 看心跳判定与重启
grep -E "proc: adopted|proc: started|mgr: restarting|throttled|stuck" \
     /userdata/log/cam_mgr.log
```

常见现象与含义（日志原文）：

| 日志 | 含义 |
|---|---|
| `proc: adopted media_main (pid=N)` | 启动时发现已有实例，直接接管而不重复拉起 |
| `proc: started media_main (pid=N, ...)` | 正常 fork/exec 拉起 |
| `proc: media_main exited (pid=N, code=X)` | 子进程退出 |
| `mgr: restarting media_main (exited, attempt N)` | 因退出而重启 |
| `mgr: restarting media_main (stuck, attempt N)` | 心跳超时（需 `stuck_restart_sec>0`） |
| `mgr: restart of media_main throttled (...)` | 撞上重启最小间隔（防 fork 炸弹） |
| `mgr_ota: slot already confirmed, nothing to do` | 本槽已确认，状态机停在 IDLE |
| `mgr_ota: * confirm failed (code=N); the slot stays ...` | `ota_main confirm` 失败；超时后转 GIVEUP |

## 7. 排查陷阱

- **不要用 `killall` 观察重启**：cam_mgr 会立刻把它拉起来，
  看起来像"杀不掉"。要停就停 cam_mgr 本身。
- **cam_mgr 重启后不会重复拉起已在跑的进程**：靠 `proc_find()` 扫描
  `/proc/<pid>/comm` 领养。`comm` 只有 15 字节，角色名必须 ≤15 字符。
- **子进程会继承父进程的 fd**：`proc_start()` 里做了 fd 盲扫
  （`close_inherited_fds`）。否则 cam_mgr 死后子进程仍占着
  `@cam_mgr.hb`，新 cam_mgr 会 `bind: Address already in use`。
  这个缺陷只在「父进程先死、子进程还活着」时复现，很容易漏测。
- **`media_role` 改了要同步改 `media_main` 里的 `hb_pub_open()` 参数**，
  否则心跳角色对不上，cam_mgr 永远认为媒体进程没起来。

## 8. 相关文件

```
src/mgr_main.c        进程生命周期：日志、单实例、主循环
src/mgr/mgr_config.c  argv + 配置文件 → mgr_config_t
src/mgr/mgr_monitor.c 心跳判定 + 启停/重启
src/mgr/mgr_upgrade.c 槽位确认状态机
lib/ipc/hb.c          心跳收发（pub/sub，SCM_CREDENTIALS）
lib/ipc/ipc_unix.c    AF_UNIX DGRAM 收发封装
lib/proc/proc_ctl.c   /proc 查找、启动、回收、fd 清理
tests/unit/mgr/       mgr_upgrade 的单测（含对照实验记录）
```
