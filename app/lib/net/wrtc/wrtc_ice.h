/**
 * @file    wrtc_ice.h
 * @brief   STUN / TURN 配置 —— 让 WebRTC 能在公网工作
 * @author  oysh
 * @date    2026-11-01
 *
 * @par 为什么需要这个模块
 *
 * 局域网里，板子和浏览器在同一网段 ⇒ 只用 **host candidate** 就能直连，
 * 不需要 STUN/TURN。这也是之前的实现（`webrtcbin` 只设了 `bundle-policy`）。
 *
 * 一旦出了局域网，情况彻底改变：
 *
 * | 场景 | 只有 host candidate 会怎样 |
 * |---|---|
 * | 浏览器在另一个局域网 | 板子通告的是 `192.168.x.x`，浏览器**路由不到** ⇒ 连不上 |
 * | 浏览器用 4G/5G | 同上，且运营商 CGNAT 让 P2P 打洞极难 |
 *
 * 所以必须：
 *   1. **STUN** —— 问服务器"我在公网看起来是什么地址"，得到 `srflx` candidate
 *   2. **TURN** —— 实在打不通时，由服务器**中继**媒体流，得到 `relay` candidate
 *
 * @par ★★ 好消息：不需要自己写 STUN/TURN 客户端
 *
 * `docs/公网可达性与双向音频-设计方案.md` 是按**自研栈**写的，那里要自己
 * 实现 TURN 的 Allocate/CreatePermission/ChannelBind。但当前实现走的是
 * **GStreamer webrtcbin**，ICE 由内部 **libnice** 负责 —— 我们只需要
 * 把服务器地址"告诉它"。
 *
 * 这样做的取舍（面试要能讲清）：
 *   · 协议栈里 **RTP/RTCP/H.264 打包/SDP 生成** 仍是我们的代码
 *   · ICE 的连通性检查交给 libnice（成熟的 RFC 8445 实现）
 *   · **不手写 TURN** —— TURN 是"脏活"且与业务无关，没有任何理由自研
 *
 * @par ★★ 三个必须知道的坑
 *
 * **① `ice-transport-policy` 默认是 `all`，但它是"要不要向外探测"的开关。**
 *    GStreamer 1.22+ 把它从 `stun-server` 的一环里独立出来了。
 *    本板实测 `gst-inspect-1.0 webrtcbin` 输出：
 *        `Enum "GstWebRTCICETransportPolicy" Default: 0, "all"`
 *    默认值对我们有利（设了 stun-server 就会用），**但若有人把它设成
 *    `relay` 却没有配 TURN，会连本地局域网都连不上** —— 详见
 *    `wrtc_ice_configure()` 里的防护。
 *
 * **② 板子没有 `/etc/resolv.conf`（实测）⇒ 没有 DNS 解析能力。**
 *    `stun://stun.l.google.com:19302` 这种写法会**解析失败**，
 *    而失败方式是"静默地没有 srflx candidate"—— 看起来像"配了但没生效"。
 *    ⇒ 本模块会检测并**大声告警**，见 `wrtc_ice_warn_if_no_dns()`。
 *
 * **③ TURN 的凭证会写进 SDP 之外的日志里，必须脱敏。**
 *    `turn://user:password@host:port` 里密码是明文，
 *    直接 `CAM_LOG("%s", url)` 就把密码泄到日志了。
 */

#ifndef WRTC_ICE_H_
#define WRTC_ICE_H_

#include <stdint.h>

#include <gst/gst.h>

/* 只需要配置结构体；本模块不碰会话内部状态 ⇒ 不引 wrtc_internal.h，
 * 保持依赖单向（避免将来被 internal.h 反向 include 形成环）。*/
#include "lib/net/wrtc/wrtc_bridge.h"

/**
 * @brief 把 STUN/TURN 配置应用到**一个** webrtcbin 实例上
 *
 * @param pst_webrtc  webrtcbin（每会话一个实例）
 * @param pst_cfg     bridge 的配置（读 `psz_stun_server` / `psz_turn_server`
 *                    / `b_ice_relay_only`）
 *
 * @note ★★ **每个会话都要调**：webrtcbin 是每会话独立创建的，
 *       ICE server 配置不是全局状态。
 *
 * @note ★ 必须在 webrtcbin 进入 PLAYING **之前**调用
 *       （`wrtc_session_new()` 里就调，那时管道还是 NULL 状态）。
 *       进 PLAYING 后才设，libnice 已经按旧配置收集完 candidate 了，
 *       新配置要等下一次收集才生效 —— 表现为"第一个连接没有 srflx"。
 *
 * @return 0 = 已应用（含"未配置，跳过"）；-1 = 配置有误（已打日志）
 */
int32_t wrtc_ice_configure(GstElement *pst_webrtc,
                           const wrtc_bridge_cfg_t *pst_cfg);

/**
 * @brief 启动时检查 STUN/TURN 配置的可达性前提，并把结论打进日志
 *
 * @param pst_cfg bridge 配置
 *
 * ★ 检查三件事（都是"配了却静默不生效"的典型原因）：
 *   1. URL 格式是否符合 GStreamer 要求（`stun://host:port`）
 *   2. host 是域名还是 IP —— 是域名则要求板子有 DNS（否则必然失败）
 *   3. `relay-only` 是否与"有没有配 TURN"自相矛盾
 *
 * @return 0 = 配置可用或未配置；-1 = 存在会导致公网不可用的问题
 */
int32_t wrtc_ice_check_cfg(const wrtc_bridge_cfg_t *pst_cfg);

#endif /* WRTC_ICE_H_ */
