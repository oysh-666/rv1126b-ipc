/**
 * @file    wrtc_sdp.h
 * @brief   SDP 文本查询（纯函数，宿主机可单测）
 * @author  oysh
 * @date    2026-11-01
 *
 * @par 为什么单独成文件
 * 这个函数决定"视频/音频分别挂在哪个 m-line、用哪个 payload type"。
 * 判断错的两个后果都极其难查：
 *   · m-line 错 → 协商成功但黑屏（视频被链到 audio 的传输上）
 *   · PT 错     → 协商成功、track 也收到，但一个包都不出
 *
 * 它只依赖 string.h，本来是**最适合做确定性单测**的那种代码，
 * 却一直埋在 3900 行的 wrtc_bridge.c 里当 `static` ——
 * 想测只能把 GStreamer 管道整条拉起来。于是从来没人测过它，
 * 包括"offer 里有 10 个 H264 rtpmap 时该取哪一个"这种真实场景。
 */

#ifndef WRTC_SDP_H_
#define WRTC_SDP_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief   在 SDP 里找指定媒体的 m-line 下标与指定编码的 payload type
 *
 * @param   psz_sdp      SDP 文本（以 '\0' 结尾；允许 CRLF 或 LF）
 * @param   psz_media    媒体名，如 "video" / "audio"
 * @param   psz_encoding 编码名（大小写不敏感），如 "H264" / "H265" / "opus"
 * @param   pu32_index   【出】m-line 下标（`m=` 行的序号，从 0 开始）
 * @param   pu32_pt      【出】匹配到的 payload type
 *
 * @return  0   找到（两个出参都已写入）
 * @return  -1  没找到（出参内容未定义，调用方不应读取）
 * @return  -2  参数非法（NULL 或空串）
 *
 * @par 为什么必须解析而不能硬编码
 * SDP 里 m-line 的**顺序由发起方决定**。实测中前端「先加 audio 再加
 * video」，于是 audio 是 0、video 是 1；但那只是**当时那个页面**的行为。
 * 页面一改顺序（或换浏览器），硬编码就会把视频链到 audio 的传输上
 * —— 表现为"协商成功但黑屏"，且日志里一切正常。
 *
 * payload type 同理：Chrome 的 H264 PT 取决于 offer 里的协商结果，
 * 可能是 96/102/103/121...，硬编码任何一个都会时对时错。
 *
 * @par 多条同名编码时的选择规则
 * 一个真实 Chrome offer 的视频段里有 **10 个** `H264/90000`
 * （不同 profile-level-id 与 packetization-mode 的组合）。
 * 本函数取**第一条**匹配 —— 理由：
 *   · SDP 里 payload type 的排列顺序就是**发起方的偏好顺序**（RFC 3264），
 *     第一条 = 对方最想用、最可能被双方接受的；
 *   · 取最后一条会选中对方**最不优先**的编码，等于主动降级。
 *
 * @note    ⚠️ 本函数只看 `a=rtpmap:` 行，**不解析** `a=fmtp:`。
 *          也就是说它不区分 `packetization-mode=0` 与 `=1`。
 *          对 rtph264pay 而言只有 mode=1（FU-A 分片）能工作，所以
 *          理想实现应优先选 mode=1 的那条。当前实现做不到，
 *          调用方需自行容忍这一点（见 wrtc_bridge.c 的说明）。
 */
int32_t wrtc_sdp_find_media(const char *psz_sdp, const char *psz_media,
                            const char *psz_encoding, uint32_t *pu32_index,
                            uint32_t *pu32_pt);

/**
 * @brief   从 offer 里读出**某个 URI 对应的 extmap id**
 *
 * @param   psz_sdp    对端 offer 的 SDP 原文
 * @param   u32_mline  只看这个 m-line 段内的 extmap（用
 *                     `wrtc_sdp_find_media()` 拿到的下标）
 * @param   psz_uri    要查的扩展 URI（例如 TWCC 的
 *                     `http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01`）
 * @param   pu32_id    出参：读到的 id（1~255）
 *
 * @return  0 = 找到（*pu32_id 已填）；-1 = 没找到 / 参数非法
 *
 * @par ★★ 为什么必须从 offer 里读，不能写死
 *
 * RFC 8285（RTP Header Extensions）与 WebRTC 的 SDP 规则都要求：
 * **answer 里的 extmap id 必须与 offer 里同一个 URI 的 id 完全一致**。
 * answerer 不能挑一个"自己觉得方便"的号。
 *
 * 实测踩过（2026-11-02，Firefox）：
 * @code
 *   Firefox offer:  a=extmap:7 http://www.ietf.org/id/draft-holmer-rmcat-...
 *   我们的 answer:  a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-...
 *   → Firefox 直接中止: "Answer changed id for extmap attribute at level 1
 *                        (...) from 7 to 3."
 * @endcode
 *
 * Chrome 对此**不报错**（它比较宽容，会按 answer 的 id 来），
 * 所以我们写死 3 的时候在 Chrome 上一切正常 —— 直到换 Firefox 才暴露。
 * ⇒ **不能因为"Chrome 能跑"就认为 SDP 生成是对的。**
 *
 * @par 解析细节
 *   · 只扫描 `u32_mline` 指定的那一段（`m=` 分段，到下一个 `m=` 或文件尾）
 *   · 支持 `a=extmap:<id> <uri>` 与 `a=extmap:<id>/<direction> <uri>`
 *     （后者出现在带方向的情况，如 `3/sendonly`）
 *   · id 是十进制，1~255（1~14 属 one-byte 头，其余走 two-byte；
 *     本函数不区分，交给 `rtphdrexttwcc` 自己处理）
 */
int32_t wrtc_sdp_find_extmap_id(const char *psz_sdp, uint32_t u32_mline,
                                const char *psz_uri, uint32_t *pu32_id);

/**
 * @brief   把 SDP 里的 **IPv6 ICE 候选行**删掉（其余内容逐字节保留）
 *
 * @param   psz_in   输入 SDP（'\0' 结尾）
 * @param   psz_out  输出缓冲
 * @param   u32_cap  输出容量（必须 ≥ 输入长度，删行只会变短）
 *
 * @return  ≥0 = 输出长度（字节，不含 '\0'）；-1 = 参数非法或放不下
 *
 * @par 为什么需要它（实测出来的）
 *
 * 板子（RV1126B + 移动宽带）有一个**全局 IPv6** 地址
 * （实测 `2409:8a28:ec5:5972:c4b2:c1ff:febb:9113`），手机在移动 4G 上
 * 通常也有。于是 ICE 会优先选 IPv6 直连，而这条路径在本环境里是
 * **单向**的：
 *
 * @code
 *   视频下行  ✅ 通（画面正常出来）
 *   RTCP 回程 ❌ 全丢  => 板子 15s 后判"对端已走"，主动回收会话
 *   对讲上行  ❌ 全丢  => 声音到不了板子
 * @endcode
 *
 * 实测对照（同一块板子、同一信令、同一份代码）：
 *
 * | 观看端            | have_rb | seq   | 结果              |
 * |-------------------|---------|-------|-------------------|
 * | 服务器探针(IPv4)  | 1       | 递增  | 会话一直活着      |
 * | 手机 4G(走 IPv6)  | 0       | 恒 0  | 15s 后被回收      |
 *
 * 我们是 **answerer**，IPv6 候选是**我们自己写进 answer 的**。
 * 删掉它们，浏览器就不知道板子的 v6 地址，ICE 自然会退回 IPv4 ——
 * 既恢复了 P2P（省 TURN 流量），又绕开了那条单向路径。
 *
 * @par 为什么不干脆用 `--webrtc-ice-relay` 强制中继
 * 那样确实能连上（已验证有效），但代价是**所有媒体都算服务器流量**
 * 且首帧从 ~1s 变成 ~2.5s（多一跳）。同理也不能靠修看门狗
 * "让它别判死" —— 那只是把会话留住，上行包照样是丢的。
 *
 * @par ⚠️ 若对端是**纯 IPv6 网络**（没有 v4 出口）
 * 删完后只剩 TURN relay 候选可用 ⇒ 必须配 TURN 作为兜底。
 * 所以本函数**不动** relay 候选（它们本来就是 IPv4）。
 */
int32_t wrtc_sdp_strip_ipv6_candidates(const char *psz_in, char *psz_out,
                                       uint32_t u32_cap);

#ifdef __cplusplus
}
#endif

#endif /* WRTC_SDP_H_ */
