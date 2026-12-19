#!/bin/sh
# 抓包证 P2P：跑一次 p2p_probe，同时看 UDP 流的端口落在哪里
#
# 判断依据（硬性）：
#   板子公网 IP = 117.147.107.9
#   TURN 中继端口段 = 49160-49200
#
#   · 若板子↔服务器之间的 UDP 目的端口**落在 49160-49200** → 走 TURN 中继
#   · 若不在这个范围（ICE 直连用的是 49152+ 随机端口，但 TURN 会显式
#     占用 min-port..max-port 段）→ 走 P2P 直连
#
# ⚠️ 注意：Linux 的临时端口范围通常是 32768-60999，和 49160-49200 有重叠，
#    所以不能只看"端口是不是大于 49152"。必须**查这个端口有没有被
#    turnserver 进程持有** —— 这是唯一可靠的判据。

set -e

OUT=/tmp/p2p_capture.txt
PORT_LOG=/tmp/p2p_ports.txt

echo "=== ① 记录当前 turnserver 持有的端口 ==="
ss -lunp 2>/dev/null | grep turnserver | awk '{print $4}' | sed 's/.*://' | sort -n | uniq > $PORT_LOG
echo "turnserver 监听端口数: $(wc -l < $PORT_LOG)"
head -5 $PORT_LOG

echo
rm -f /tmp/p2p.pcap
echo "=== ② 启动 tcpdump（后台，用 timeout 自保）==="
# ★ 必须用 pkill + timeout 双保险：第一版只靠 `kill $PID`，若 PID 实际是子
#   shell 就杀不到，**上一次的 pcap 会被当作本次结果** —— 于是拿到了
#   一模一样的数据（1631 包）却以为是新抓的。这是最危险的假证据。
pkill -9 tcpdump 2>/dev/null || true
# ★★ 必须写死 `-i any`，不能用 `-i any`：
#   实测 `-i any` 在本机会漏掉出口接口上的入向 UDP（只抓到 lo 上的回环副本），
#   于是新抓的 pcap 里一个外部包都没有，却又能看到 turnserver 在转发媒体
#   —— 差一点又得出“没有外部流量”的错误结论。
timeout 90 tcpdump -n -i any -U -w /tmp/p2p.pcap 'udp and not port 3478' >/dev/null 2>&1 &
TCPDUMP_PID=$!
sleep 2

# 确认抓包真的在跑：文件不存在或为空就是没起来
if [ ! -s /tmp/p2p.pcap ]; then
    echo "!! tcpdump 没启动，分析结果会不可信"
fi

echo "=== ③ 跑 p2p_probe（只给 STUN）==="
cd /opt/signaling
# ★ 传参透传：--no-ice 走对照组。注意 p2p_probe 结论为"失败"时退出码是 1，
#   但它在管道里，set -e 看的是 tail 的退出码，不影响后续分析。
python3 p2p_probe.py "$@" 2>&1 | tail -14

echo
sleep 1
echo "=== ④ 停止抓包 ==="
kill $TCPDUMP_PID 2>/dev/null || true
pkill -9 tcpdump 2>/dev/null || true
sleep 2

echo "pcap 大小: $(stat -c %s /tmp/p2p.pcap 2>/dev/null || echo 0) 字节"

echo "=== ⑤ 分析：所有 UDP 源->目的（前 12 名）==="
tcpdump -n -q -r /tmp/p2p.pcap 2>/dev/null \
    | grep -oE '[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+ > [0-9]+\.[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+' \
    | sort | uniq -c | sort -rn | sed -n '1,12p'

echo
echo "=== ⑥ 逐条判定：目的端口是否被 turnserver 持有 ==="
tcpdump -n -q -r /tmp/p2p.pcap 2>/dev/null \
    | grep -oE '> [0-9]+\.[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+' \
    | sed 's/.*\.\([0-9]*\)$/\1/' | sort -n | uniq | while read -r p; do
        if grep -qx "$p" $PORT_LOG; then
            echo "  目的端口 $p : ★ 被 turnserver 持有 → 走 TURN 中继"
        else
            echo "  目的端口 $p : 未被 turnserver 持有 → P2P 直连（或客户端侧）"
        fi
      done

echo
echo "=== ⑦ 外部（非本机）地址 ==="
tcpdump -n -q -r /tmp/p2p.pcap 2>/dev/null \
    | grep -oE '[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+' \
    | grep -vE '^(127\.|10\.|192\.168\.|172\.(1[6-9]|2[0-9]|3[01])\.)' \
    | sort | uniq -c | sort -rn | sed -n '1,8p'
echo "总包数: $(tcpdump -n -r /tmp/p2p.pcap 2>/dev/null | wc -l)"
