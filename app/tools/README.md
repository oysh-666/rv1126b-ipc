# app/tools —— 测试与调试工具

> **目录结构与 `app/lib/` 镜像** —— `lib/net/srtp/` 对应 `tools/net/srtp/`，
> 这样从任一模块出发都能立刻找到它的测试。

## 目录布局

```
tools/
├── README.md                  ← 本文件
├── build.sh                   ← 一键编译所有宿主机测试
├── hal/
│   ├── v4l2/
│   │   ├── capture_test.c          V4L2 采集测试（板上跑）
│   │   └── selfpath_probe.c        V4L2 selfpath 路径探测（板上跑）
│   └── isp/
│       └── mpp_probe.c             MPP 编解码能力探测（板上跑）
├── codec/
│   └── encode_test.c               H.264 硬编测试（板上跑）
├── vision/
│   ├── motion_test.c               移动侦测测试（板上跑）
│   └── rga_probe.c                 RGA 硬件缩放探测（板上跑）
├── media/                          （预留：frame_pool / stream_queue）
└── net/
    ├── rtp/                        （预留：rtp_h264 打包测试）
    ├── rtsp/
    │   ├── rtsp_test.c             RTSP 服务器测试（板上跑）
    │   ├── rtsp_check.py           ★ RTSP 服务端逐条验证（宿主机跑，连板子）
    │   ├── test_rtsp_protocol.c    ★ 纯协议层单测（宿主机跑，不需板子）
    │   ├── rtsp_tap.py             RTSP 抓包
    │   ├── rtsp_raw_trace.py       原始字节追踪
    │   ├── rtsp_frame_trace.py     帧级追踪
    │   ├── rtsp_marker_probe.py    RTP marker 位探测
    │   ├── rtsp_rtcp_probe.py      RTCP 探测
    │   ├── rtsp_rtpinfo_proxy.py   RTP-Info 注入代理
    │   ├── rtsp_ts_rewrite_proxy.py 时间戳改写代理
    │   ├── ts_experiment.sh        时间戳对照实验
    │   └── ts_experiment2.sh       同上（另一组参数）
    ├── srtp/
    │   └── srtp_session_test.c     ★ 关卡1：SRTP 单测（宿主机跑）
    └── webrtc/
        └── stun/
            ├── stun_test.c         ★ 关卡2：RFC5769 向量单测（宿主机跑）
            ├── stun_server_probe.c ★ 关卡2：环回端到端自测（宿主机跑）
            ├── stun_server_daemon.c  纯 STUN 服务器（给 Python/Chrome 打）
            └── stun_probe.py       ★ 关卡2：Python 独立实现交叉验证
```

## 两类测试的区别

| 类型 | 跑在哪 | 例子 | 特点 |
|---|---|---|---|
| **宿主机测试** | 开发机（x86_64） | `net/srtp/`、`net/webrtc/stun/`、`net/rtsp/test_rtsp_protocol.c` | 纯逻辑，**不需要板子**，`-Werror` 严格编译 |
| **板端工具** | 板子（aarch64） | `hal/`、`codec/`、`vision/`、`net/rtsp/rtsp_test.c` | 需交叉编译 + `adb push` |

**为什么这么分**：协议逻辑（SRTP/STUN/后续的 ICE/DTLS）都做成"字节进、字节出"，
能在开发机上快速迭代；只有碰硬件（V4L2/MPP/RGA/ALSA）才需要上板。

## 一键编译宿主机测试

```bash
cd app/tools
./build.sh              # 编译全部宿主机测试到 /tmp/
./build.sh srtp         # 只编 SRTP
./build.sh stun         # 只编 STUN 全套
./build.sh rtsp         # 只编 RTSP 协议层
```

## RTSP 服务端逐条验证（连板子跑）

`./build.sh rtsp` 只验证**纯协议函数**（不碰网络）。要验证**真实服务端行为**
用 `net/rtsp/rtsp_check.py` —— 它连板子，按 RFC 2326 手工走一遍协议并逐步断言：

```bash
cd app/tools/net/rtsp
./rtsp_check.py                 # 实时推流：31 项检查
./rtsp_check.py --playback      # 时间回放：14 项检查
./rtsp_check.py --host 1.2.3.4  # 指定板子
```

覆盖的几条**只有真机才能验证**的关键行为：

| 检查 | 为什么必须真机验证 |
|---|---|
| **响应与 RTP 不交错** | 写并发 bug（响应被 RTP 包插入）只有在两线程真并发时才出现 |
| **PAUSE 真的停发** | 要看"第二个时间窗收 0 包"，而不是只看响应码 |
| **恢复 PLAY 后 seq 连续** | 要对比"暂停前/响应声明/恢复后"三个 seq 值 |
| **Content-Length 与正文长度一致** | 不一致时客户端会静默等到超时（ffprobe 只报一句笼统的话）|

> ★ 本脚本刻意实现「按首字节分流」：`$` 是交织帧、`RTSP/` 是响应。
> 真实客户端也必须这么做 —— 推流期间服务端会把 RTP 帧夹在两条响应之间，
> 天真地把 socket 上所有数据都当响应会立即解析出错。

## 手动编译（`build.sh` 挂了时的兜底）

### SRTP 单测

```bash
cd app/tools
gcc -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter \
    -o /tmp/srtp_session_test net/srtp/srtp_session_test.c \
    ../lib/net/srtp/srtp_session.c \
    -I../lib/net/srtp -I/tmp/libsrtp-native/include \
    -L/tmp/libsrtp-native -lsrtp2 -lcrypto

LD_LIBRARY_PATH=/tmp/libsrtp-native /tmp/srtp_session_test
```

> ⚠️ `-I/tmp/libsrtp-native/include` 是 meson 的构建产物目录。
> 若丢了，先重建：
> ```bash
> cd ../..  # 回到项目根
> cd sources/libsrtp
> meson setup /tmp/libsrtp-native -Dtests=enabled -Dcrypto-library=openssl \
>     -Dpcap-tests=disabled -Dcrypto-library-kdf=disabled
> ninja -C /tmp/libsrtp-native
> ```

### STUN 单测 + 端到端

```bash
cd app/tools/net/webrtc/stun          # ★ 注意：从这里编译，路径是相对的

# ① 向量单测
gcc -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter \
    -o /tmp/stun_test stun_test.c \
    ../../../lib/net/webrtc/stun/stun_message.c \
    -I../../../lib/net/webrtc/stun
/tmp/stun_test

# ② 环回端到端
gcc -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter \
    -o /tmp/stun_server_probe stun_server_probe.c \
    ../../../lib/net/webrtc/stun/stun_server.c \
    ../../../lib/net/webrtc/stun/stun_message.c \
    -I../../../lib/net/webrtc/stun -lpthread
/tmp/stun_server_probe

# ③ 纯服务器
gcc -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Werror -Wno-unused-parameter \
    -o /tmp/stun_server_daemon stun_server_daemon.c \
    ../../../lib/net/webrtc/stun/stun_server.c \
    ../../../lib/net/webrtc/stun/stun_message.c \
    -I../../../lib/net/webrtc/stun -lpthread
```

### Python 交叉验证

```bash
cd app/tools/net/webrtc/stun

# 终端 A：起服务器
/tmp/stun_server_daemon 3478 test-ice-pwd-abcdefghij

# 终端 B：Python 独立算 HMAC/CRC32 验证
python3 stun_probe.py --port 3478 --pwd test-ice-pwd-abcdefghij -v

# 负路径：错密码必须超时无响应（静默丢弃）
python3 stun_probe.py --port 3478 --pwd wrong-password --timeout 1
```

## 板端工具的交叉编译

照 `app/Makefile` 的路径配置：

```bash
CROSS=/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/buildroot/output/alientek_rv1126b/host/bin/aarch64-buildroot-linux-gnu-gcc
MPP=$PWD/../../../sources/mpp/oe-workdir/packages-split/rockchip-mpp-dev

$CROSS -std=gnu11 -O2 -o /tmp/capture_test hal/v4l2/capture_test.c \
    -I$MPP/usr/include -L.../lib -lrockchip_mpp
adb push /tmp/capture_test /tmp/ && adb shell /tmp/capture_test
```

## 写作约定

新增测试时遵循这几条（与 `lib/` 下的代码一致）：

1. **文件放对应模块目录** —— 不要堆在 `tools/` 根
2. **测试文件命名** `*_test.c`，探测/诊断工具命名 `*_probe.c`，一次性脚本用 `*.sh` / `*.py`
3. **用 `-Werror` 编译** —— 项目纪律：警告即错误
4. **纯逻辑测试不依赖板子** —— 能用"字节进、字节出"就拆成可宿主机单测的形式
5. **头文件逐个符号核对** —— 高频四类：
   - 内存/转换（`malloc`/`free`/`atoi`）→ `<stdlib.h>`
   - 字符串（`strlen`/`memcpy`）→ `<string.h>`
   - I/O（`printf`/`snprintf`）→ `<stdio.h>`
   - 变参（`va_list`/`va_start`）→ `<stdarg.h>`

## 已验证的测试（截至 2026-10-14）

| 测试 | 结果 | 验证方式 |
|---|---|---|
| `net/srtp/srtp_session_test.c` | ✅ 56 项全过 | 8 组：往返/索引敏感/篡改/重放/ROC 回绕/乱序/容量/重传 |
| `net/webrtc/stun/stun_test.c` | ✅ 全过 | RFC 5769 §2 官方测试向量 |
| `net/webrtc/stun/stun_server_probe.c` | ✅ 全过 | 环回 socket 端到端 |
| `net/webrtc/stun/stun_probe.py` | ✅ 全过 | ★ Python 独立实现交叉验证 |
| `net/rtsp/test_rtsp_protocol.c` | ✅ 51 项全过 | ★ 响应信封（CSeq/Session/空行/正文分隔）+ 粘包/半包/交织帧混排 |
| `net/rtsp/rtsp_check.py` | ✅ 实时 31 项 + 回放 14 项 | ★ 真机逐条：握手 / 响应与 RTP 不交错 / PAUSE 真停 / 恢复后 seq 连续 |
