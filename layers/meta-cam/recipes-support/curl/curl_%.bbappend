# ==============================================================================
#  curl_%.bbappend —— 启用 WebSocket 协议（客户端）
# ==============================================================================
#
#  ★★ 为什么需要这个
#
#  板子的公网信令走 WebSocket（板子主动连出公网服务器）。
#  实测板载 libcurl **不能** 用 ws:// ：
#
#      $ curl_caps                       # 板上实测
#      libcurl version : 8.7.1
#      supported protocols:
#         file ftp ftps http https       ← 没有 ws / wss
#      ws://  : NO  <-- critical
#
#  ⚠️⚠️ 特别注意这个陷阱：
#      `curl_ws_send()` / `curl_ws_recv()` 这些**符号在库里是存在的**
#      （`nm -D libcurl.so.4 | grep curl_ws` 能看到 3 个），
#      但运行时 `curl_easy_perform("ws://...")` 返回
#      `CURLE_UNSUPPORTED_PROTOCOL`。
#
#      根因：`curl_ws_*` 是 **API 层**（始终编译进库），
#            而 `ws://` **协议处理器**需要 configure 时 `--enable-websockets`。
#
#      ⇒ **符号存在 ≠ 功能可用**。判断能力必须看运行时协议表
#        （`curl_version_info()->protocols`），不能只看 `nm`。
#        这个教训值得记住 —— 我先是被符号骗了一轮。
#
#  ★ 为什么用 bbappend 而不是改 sources/poky
#    sources/poky 是上游，改它会让后续 rebase/升级丢改动，
#    且不易被发现。bbappend 是 Yocto 的标准做法：
#      · 改动集中在自己层里，一眼能看出"我们改了什么"
#      · 上游更新不会覆盖
#
#  ★ PACKAGECONFIG 的写法
#    上游 recipe 里**没有** `PACKAGECONFIG[websocket]` 这一项，
#    所以必须在本文件里先定义它，然后 append 进 PACKAGECONFIG。
#    只 append 不定义的话 bitbake 会报
#    "PACKAGECONFIG[websocket] is not a recognized option"。
# ==============================================================================

SUMMARY = "curl with WebSocket protocol support (for reverse signaling)"

# 第一步：定义这个开关对应的 configure 参数
#   --enable-websockets  → 编译 ws:// 与 wss:// 协议处理器
PACKAGECONFIG[websocket] = "--enable-websockets,--disable-websockets"

# 第二步：把它加入默认 PACKAGECONFIG
#
# ★ 用 `:append` 而不是覆盖整个 PACKAGECONFIG ——
#   覆盖会把上游默认的 openssl/zlib/ipv6 等全部丢掉，
#   结果是"curl 能 ws 了但 https 不能了"，更难查。
PACKAGECONFIG:append = " websocket"

# ★ 体积影响：ws 协议处理器约增加几 KB，可忽略。
# ★ 依赖影响：无。WebSocket 不需要额外库
#   （TLS 用已有的 openssl）。
