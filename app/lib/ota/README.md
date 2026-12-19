# lib/ota —— 固件升级（A/B 双槽 · 签名校验 · 差分下载）

RV1126B IPC 的 OTA 升级库。设备侧实现，配合 `app/tools/build_ota_pkg.py`
（打包）与 `app/tools/build_ota_diff.py`（差分打包）。

---

## 1. 一句话

**只往"备用槽"写、写完全部校验通过才切槽**，因此任何中途失败（断电、
网络断、校验不过）设备都还能正常启动；再用**差分下载**把流量降到 1/5。

---

## 2. 分层

```mermaid
graph TD
    A["ota_main.c<br/>进程管理（日志/单实例锁）"] --> B["ota_app.c<br/>子命令执行"]
    B --> C["ota_config.c<br/>argv / 配置文件解析"]
    B --> D["ota_agent.c<br/>全量升级编排"]
    B --> E["ota_diff.c<br/>差分升级编排"]

    D --> F["ota_state.c<br/>阶段持久化（断电续升）"]
    D --> G["ota_pkg.c<br/>包解析 + 分区读写"]
    D --> H["ota_version.c<br/>版本读写/查询"]

    E --> G
    E --> I["bspatch<br/>（third_party）"]
    E --> H

    G --> J["ota_md5.c<br/>MD5"]
    D --> K["ota_verify.c<br/>RSA-2048 验签"]
    D --> L["ota_slot.c<br/>A/B 槽位（misc）"]
    E --> L

    D --> M["ota_download.c<br/>HTTP 下载 / GET"]
    E --> M
    D --> N["ota_file.c<br/>原子写 / 拷贝"]
    F --> N
    H --> N
    E --> N
```

**依赖方向单向**：编排层（agent / diff）→ 能力层（pkg / slot / verify /
download / state / version / file）。能力层之间不互相依赖，各自可独立单测。

---

## 3. 升级流程

```mermaid
sequenceDiagram
    participant U as 用户/init
    participant A as ota_agent
    participant D as ota_download
    participant P as ota_pkg
    participant S as ota_slot

    U->>A: ota_agent_upgrade(url)
    A->>S: probe（misc 可读写?）
    Note over A: 不可写就立刻失败<br/>（否则会白写整个固件）
    A->>D: 下载（断点续传）
    A->>A: 校验：各镜像 MD5 + 整包 RSA 签名
    A->>P: 写 uboot_b → boot_b → rootfs_b（含回读校验）
    A->>S: 切槽（priority=15, tries=3）
    A->>U: reboot()
    Note over U,S: 新固件启动后调 confirm_boot()<br/>连续 3 次失败未确认 → SPL 自动回滚
```

**每个阶段前后都持久化**（`ota_state`），所以断电后 `ota_agent_resume()`
能从准确的阶段继续，不会重做已完成（尤其是"写盘"）的步骤。

差分路径（`ota_diff.c`）是同样的骨架，只是把"下载整包"换成
"下载补丁 + 本地 bspatch 还原"。任何一步失败都返回 `OTA_DIFF_NEED_FULL`
**回落全量** —— 差分只是流量优化，它的"用不了"属于正常流程。

---

## 4. 关键设计决策

| 决策 | 为什么 |
|---|---|
| **差分 base = 当前运行槽内容** | 当前槽全程**只读**（squashfs 挂载 + boot/uboot 不挂载），字节永不变化。于是：首次部署就能差分（不需前置记录）、回滚后也能差分（备槽是坏固件也不影响）、写盘掉电后用同样的 base 重试总是正确。代价：要求“当前槽内容 == 服务端版本库某一份”，不符时会在还原后的 MD5 比对被拦住 → 安全回落全量。 |
| **还原后必须比对 MD5** | bsdiff 算法本身**不校验 base**，用错 base 会静默产出错误结果。MD5 是唯一的验收关口。 |
| **写 `uboot` 放在 `boot` 之前** | 越"不值钱"的越先写：uboot 失败时还没动 boot/rootfs，额外代价为零。 |
| **切槽是最后一步** | 只要没切槽，uboot 仍从旧槽启动 —— "不可用"的状态在磁盘上从未出现过。 |
| **旧槽 priority 只降不置 0** | 保留回滚通路：新槽连续失败时 SPL 能自动切回旧槽。 |
| **状态文件"临时文件 + fsync + rename"** | 直接 `fopen(...,"w")` 先截断再写，掉电会丢全部进度（甚至变成空文件）。 |
| **断点状态与文件实际大小交叉校验** | 状态说到 8MB 而文件只有 6MB（掉电丢数据）时，必须下调断点，否则续传会拼出"中间有空洞"的包。 |
| **验签覆盖"包头 + 全部数据"** | 只签数据的话，攻击者可改包头里的 MD5 去匹配篡改内容，MD5 校验形同虚设。 |
| **验签用流式接口（256KB 缓冲）** | 包可达 400MB，而设备只有 1GB RAM 且同时在跑采集/编码/录像。 |
| **差分不做断电续升** | 还原产物在 tmpfs（重启即丢），而"下载"本身已有断点续传。全量路径有完整续升，差分失败回落过去即可。 |
| **`OTA_DIFF_NEED_FULL` 是正常返回值** | 若把它当错误，上层就不去走全量 → 设备永远升不了级。 |
| **不再维护 standby_ver 文件** | base 版本就是 `/etc/fw_version`（在 squashfs 里），与 base 字节天生一致。另存一份副本就多一个“副本与分区脱节”的隐患（手动 switch / USB 重刷都会触发），而症状只是“差分总回落全量”。 |

### 最常见的坑（都已在代码/测试里固化）

1. **SPL 只认 AVB 格式**：用户态若写 Android BCB 格式，SPL 每次启动都判定
   "元数据非法"并重写默认值 → A/B 状态永远无法持久化
   （表现："OTA 报成功、重启后槽位没变"）。
2. **写块设备没有边界检查**：`uboot_a` 只有 4MB，镜像超了会静默越界写到
   紧邻分区（可能是 misc）。所以写前必须查容量。
3. **回读校验只算"写入长度"**：分区比镜像大，算整个分区必然不匹配。
4. **HTTP 416**：本地残留的下载断点恰好等于文件大小时，`Range: bytes=<size>-`
   会被服务端拒绝。开始全新升级前必须清断点。
5. **服务端不支持 Range 时返回 200**：续传会把"完整文件"追加在"旧前半段"后面，
   得到 1.5 倍大小的坏包 —— 必须检测并从头重下。
6. **`curl` 对 4xx 返回 `CURLE_OK`**：必须自己看 HTTP 状态码，
   否则会把 404 的 HTML 页面当成固件保存下来。

---

## 5. 文件清单

| 文件 | 职责 |
|---|---|
| `ota_layout.h` | **存储布局与镜像尺寸的唯一权威**（路径全部可编译期覆盖，供单测）。 |
| `ota_file.c/h` | 原子写（`.tmp` → fsync → rename）、读首行、流式拷贝、建目录。 |
| `ota_md5.c/h` | MD5（RFC 1321，支持区间计算 —— 分区回读校验要用）。 |
| `ota_verify.c/h` | RSA-2048 + SHA256 验签（内置公钥）、硬件型号校验。 |
| `ota_pkg.c/h` | 升级包格式解析、子镜像提取、分区写入 + 回读校验、容量查询。 |
| `ota_slot.c/h` | A/B 槽位（misc 的 AVB 元数据）：读当前槽、切槽、标记成功。 |
| `ota_state.c/h` | 升级阶段持久化：断电续升的依据 + 专用日志。 |
| `ota_version.c/h` | 本机版本读取、服务端最新版本查询、版本号比较。 |
| `ota_download.c/h` | HTTP 能力：断点续传下载、Range 探测、文本 GET。 |
| `ota_agent.c/h` | 全量升级编排（阶段机 + 断电续升）。 |
| `ota_diff.c/h` | 差分升级编排（还原 → 校验 → 写盘 → 切槽），失败回落全量。 |

### 运行期用到的路径

```
/userdata/ota/          唯一可写分区（/tmp 是 tmpfs，重启即丢）
├── ota.conf            产品模式配置：一行 url=http://...
├── pkg.bin             全量包
├── dl.state            全量包下载断点
├── ota_state           升级阶段（断电续升依据）
├── last_ota.log        本次升级完整日志
├── ota_diff_pkg.bin    差分包
├── ota_diff_dl.state   差分包下载断点

/tmp/ota_*.{patch,base,img}   差分还原中间产物（可重算）
/etc/fw_version              当前运行版本（随固件发布，只读）★ 差分的 base
/dev/disk/by-partlabel/*      分区设备（用名字引用，避免刷错分区）
```

> ★★ **差分 base = 当前运行槽**，不是备槽。
> base 版本直接用 `/etc/fw_version` —— 它就在 squashfs 里，与 base 字节天生一致，
> 所以不需要 `/userdata/ota/standby_ver` 那种额外副本（旧设计），
> 也避开了三个实际代价：首次部署差分不了、回滚后必然回落全量、写盘掉电后必然回落全量。

---

## 6. 命令行

```
ota_main                            产品模式：读配置文件的 url 并升级（会重启）
ota_main status                     查看当前槽位与 A/B 状态
ota_main verify <pkg>               只校验包（不写盘，安全）
ota_main upgrade <url>              完整升级但不重启（★ 开发最常用）
ota_main upgrade-r <url>            完整升级并重启
ota_main resume                     从上次阶段续升（模拟断电恢复）
ota_main confirm                    标记当前槽启动成功（关闭自动回滚）
ota_main switch <a|b> [--reboot]    切槽（★ 危险）
ota_main difftest <pkg> <base_boot> <base_rootfs> [base_uboot]
                                    差分自测：还原 + 校验，完全不碰分区
```

`difftest` 是现场排查的关键工具：它能区分"差分包本身有问题"
与"设备的当前槽内容与 `/etc/fw_version` 不一致"，且幂等、无副作用。

---

## 7. 单元测试

```sh
sh tools/run_unit_tests.sh ota      # 全部 OTA 套件
sh tools/run_unit_tests.sh          # 全项目
```

| 套件 | 覆盖重点 |
|---|---|
| `ota_md5_test` | RFC 1321 官方向量、分块一致性、≥512MB 的长度计数边界 |
| `ota_pkg_test` | 包头越界/溢出拒绝、分区回读只算写入长度 |
| `ota_slot_test` | 32 字节 AVB 布局、CRC 大端、切槽后的回滚语义 |
| `ota_verify_test` | 8 类负例（改包头、换私钥、型号前缀匹配…）|
| `ota_state_test` | 原子写、非法内容整体拒绝、DONE 不算待续升 |
| `ota_download_test` | 起真实 HTTP 服务器测续传/416/不支持 Range/404 |
| `ota_agent_test` | **任何一步失败，设备仍可启动**（不变量）|
| `ota_diff_test` | 版本数值比较、无法差分时必须回落全量、还原 MD5 不符必须被检出 |

单测通过 `-DOTA_DIR=/tmp/...` 等宏重定向路径（见 `ota_layout.h`），
因此宿主机上也能真正跑通"下载 → 校验 → 写盘"的完整逻辑。

打包私钥（`lib/ota/keys/ota_private.pem`）**绝不入库**（见 `.gitignore`）；
公钥头文件 `ota_public_key.h` 由 `sh tools/gen_ota_keys.sh` 生成。

---

## 8. 环境与依赖的坑

这些不是业务逻辑问题，但都会**伪装成业务 bug**，所以单独记在这里
（代码里只留一行要点，理由在此）。

### 8.1 libcurl：`WRITEDATA = NULL` 不等于"丢弃响应体"

`libcurl ≥ 7.75` 在 `WRITEDATA` 与 `WRITEFUNCTION` 都未设置时才什么都不写；
**更早的版本（本机 7.68）会退回默认回调 `fwrite(..., stdout)`** ——
把响应体写进标准输出。测试里 stdout 被 `dup2` 成 `/dev/null` 的 fd，
glibc 的 `FILE*` 与 fd 状态不一致，于是段错误（`SEGV in __GI__IO_fwrite`）。

⇒ 结论：**永远显式给 `WRITEFUNCTION`**，"NULL 表示丢弃"不是可依赖的语义。

### 8.2 curl 对 4xx 返回 `CURLE_OK`

没有 `CURLOPT_FAILONERROR` 时，curl 认为"传输成功"，只是内容是错误页。
必须自己查 `CURLINFO_RESPONSE_CODE`，否则会把 404 页面当固件存下来，
然后在"写分区"阶段才失败 —— 日志指向"包格式错误"，排查方向全错。

### 8.3 OpenSSL：`EVP_DigestVerify` vs `EVP_PKEY_verify`

两段式（`EVP_DigestFinal` 算摘要 + `EVP_PKEY_verify`）存在
"该传摘要还是原文"的歧义，传错时表现为"验签总是失败"，
且不易与"公钥不对"区分。`EVP_DigestVerify*` 接受**原文**，语义无歧义。

### 8.4 单测的 HTTP 服务器：残留进程会伪装成代码 bug

`test_ota_download.c` 自己起 Python HTTP 服务器（标准库的
`SimpleHTTPRequestHandler` **不支持 Range**，而断点续传必须与返回 206 的
服务器对话才能验证）。

坑在于**就绪判断**：只看"端口可连接"是不够的 —— 上次崩溃残留的服务器
仍占着端口时，新实例 bind 失败立即退出，而探测却连上了**那个旧实例**
（它的 `cwd` 已被删）→ 之后每个请求都 404，
症状是"下载失败 HTTP 4xx、输出只有几十字节的错误页"，看起来完全像下载 bug。

⇒ 现在的做法：
1. `find_free_port()`：**探测到空闲才用**（不靠 pid 派生降低概率）；
2. 就绪判据改为"发一个真实 GET 且返回 **200**"；
3. `waitpid(WNOHANG)` 检测子进程早退 → 立刻报 FATAL 并给出排查清单。

⚠️ 探测本身不能用 `system()` 起 python/bash：前者会继承 stdout 持有管道
（`测试 | tail` 永久卡住），后者在 `dash` 下没有 `/dev/tcp`。
用裸 socket 最稳。

### 8.5 `bsdiff`：算法本身不校验 base

用错 base 会**静默**产出错误结果 —— 所以"还原后比对期望 MD5"是唯一的
验收关口，不能省。

### 8.6 交叉编译与宿主机单测的库来源不同

单测需要 libcurl，但宿主没装 `libcurl4-openssl-dev`：头文件取自 Yocto 的
`curl-native` sysroot，库必须用宿主自带的 `libcurl.so.4`
（curl-native 那个是 OpenSSL 3.0 编的，与宿主 1.1.1 链接会大量
`undefined reference to EVP_...@OPENSSL_3.0.0`）。
这套"头/库不同源"的做法**只在单测里可接受**；交叉编译走 cortexa53 sysroot，两边一致。
