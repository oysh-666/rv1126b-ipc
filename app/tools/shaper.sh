#!/bin/sh
# ============================================================================
# shaper.sh —— 在 Ubuntu 上对「板子 → 本机」的媒体流做**带排队**的带宽限制
#
# ★★ 与普通限速软件的区别（这正是要测的东西）
#   · drop-tail 限速（大多数 Windows 限速软件的默认做法）
#       超出速率的包**直接丢弃**，队列长度不变
#       ⇒ 存活包的到达间隔 ≈ 发出间隔 ⇒ 延迟梯度 d(i) ≈ 0
#       ⇒ GCC 的**延迟检测器看不到任何东西**，只能靠丢包控制器
#   · tbf + ingress（本脚本）
#       超出速率的包**排进队列**（最多等 latency 毫秒再发或丢弃）
#       ⇒ 队列变长 ⇒ 到达间隔被拉长 ⇒ d(i) > 0
#       ⇒ 延迟检测器**能提前发现**拥塞，在丢包发生前就降码率
#
#   这两种瓶颈对 GCC 是完全不同的输入，必须分开验证。
#
# ★ 为什么必须用 ifb
#   Linux 的 egress qdisc 只管**发出去**的包。从板子下来的包是**入口**流量，
#   要整形必须先重定向到一块虚拟网卡（ifb = Intermediate Functional Block），
#   再在 ifb 的**出口**上装 tbf —— 因为对 ifb 来说，重定向进来的包就是它的出口。
#
# 用法：
#   sudo sh tools/shaper.sh start 3      # 限到 3 Mbit/s
#   sudo sh tools/shaper.sh start 1.5    # 1.5 Mbit/s
#   sudo sh tools/shaper.sh stop         # 解除
#   sh   tools/shaper.sh status          # 看当前状态（不需要 root）
#
# ★ 注意：只整形 UDP。TCP 5555(adb) / TCP 8000(信令/网页) 不受影响，
#   所以限速期间仍能 adb push、仍能刷日志 —— 这点很重要。
# ============================================================================

DEV=ens33                       # VM 的网卡
IFB=ifb0
SRC=192.168.0.158/32            # 只整形来自板子的流量
RATE="$2"

case "$1" in

start)
    if [ -z "$RATE" ]; then
        echo "用法: $0 start <Mbit>" >&2
        exit 2
    fi

    # 先清掉可能残留的规则（重复执行不会叠加）
    tc qdisc del dev "$DEV" ingress 2>/dev/null
    tc qdisc del dev "$IFB" root 2>/dev/null
    ip link set "$IFB" down 2>/dev/null

    # ---- ① 建 ifb 虚拟网卡 ----
    modprobe ifb numifbs=1 2>/dev/null
    ip link set dev "$IFB" up || { echo "!! ifb0 创建失败" >&2; exit 1; }

    # ---- ② 在物理网卡上装 ingress qdisc，把板子的包重定向到 ifb ----
    tc qdisc add dev "$DEV" handle ffff: ingress || {
        echo "!! 装 ingress qdisc 失败" >&2; exit 1; }

    # ★ `protocol 17` = UDP —— 精确命中媒体流
    #   同时天然排除了 TCP 5555(adb) 和 TCP 8000(信令)，两者都不受影响
    # ★ `burst` 太小会导致 tbf 把包当"突发"直接丢，必须给足
    #   （约 1 帧的字节数：15KB 包 × 4 ≈ 60KB，这里给 32KB 起步）
    tc filter add dev "$DEV" parent ffff: protocol ip u32 \
        match ip src "$SRC" \
        match ip protocol 17 0xff \
        action mirred egress redirect dev "$IFB" || {
        echo "!! 装 filter 失败" >&2; exit 1; }

    # ---- ③ 在 ifb 出口装 tbf（真正的限速 + 排队点）----
    #
    # ★★ latency=1000ms 是本脚本的**核心参数**，不要调小
    #    tbf 的语义是"允许包在队列里最多等 latency 这么久"：
    #      · latency 太小（例如 50ms）⇒ 队列一满就丢 ⇒ 退化成 drop-tail
    #      · latency 够大（1000ms）⇒ 形成一个**站立的排队**
    #        ⇒ 板子发出的包在 VM 这里越积越多 ⇒ 到达间隔越来越长
    #        ⇒ 这正是 delay-based GCC 要检测的信号
    #
    #   时延上限 = 队列深度 / 速率：
    #      3 Mbit/s × 1000ms ≈ 375 KB 队列（够放几十帧）
    #      1 Mbit/s × 1000ms ≈ 125 KB
    tc qdisc add dev "$IFB" root handle 1: tbf \
        rate "${RATE}mbit" \
        burst 64kb \
        latency 1000ms || {
        echo "!! 装 tbf 失败" >&2; exit 1; }

    echo "已限速：板子($SRC) → 本机 UDP = ${RATE} Mbit/s（带排队，latency=1000ms）"
    ;;

stop)
    tc qdisc del dev "$DEV" ingress 2>/dev/null
    tc qdisc del dev "$IFB" root 2>/dev/null
    ip link set "$IFB" down 2>/dev/null
    echo "已解除限速"
    ;;

status)
    echo "=== $DEV ingress ==="
    tc qdisc show dev "$DEV" 2>/dev/null || true
    echo "=== $DEV filter ==="
    tc filter show dev "$DEV" parent ffff: 2>/dev/null || true
    echo "=== $IFB ==="
    tc qdisc show dev "$IFB" 2>/dev/null || true
    # ★ drops / backlog 是两个关键量：
    #   drops 大    ⇒ tbf 在丢包（队列不够，退化成 drop-tail）
    #   backlog 大  ⇒ 有真实排队（这才是我们要的）
    tc -s qdisc show dev "$IFB" 2>/dev/null | tail -4
    ;;

*)
    echo "用法: $0 {start <Mbit>|stop|status}" >&2
    exit 2
    ;;
esac
