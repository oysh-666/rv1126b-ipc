/**
 * @file    wrtc_internal.h
 * @brief   wrtc_bridge 的**内部**类型与常量（不对外暴露）
 * @author  oysh
 * @date    2026-11-01
 *
 * @par 为什么需要这个文件（不是为了"好看"）
 *
 * `wrtc_bridge.c` 一度是 3880 行的单文件。问题是：
 *
 *     · 前 420 行是"这个模块有哪些状态"（类型 + 常量）
 *     · 后 3460 行是"这个模块怎么做事"（实现）
 *
 * 两者混在一处时，任何拆分都做不了 ——
 * 因为**每个要拆出去的子模块都需要看到 `wrtc_session_t` 的字段**：
 *
 *     wrtc_session.c  要看 u32_id / st_lock / pst_pipeline
 *     wrtc_video.c    要看 pst_appsrc / pst_webrtc / 喂帧统计
 *     wrtc_audio.c    要看 pst_appsrc_a / pst_pay_a / u64_audio_pushed
 *     wrtc_stats.c    要看 wrtc_peer_slot_t
 *     wrtc_routes.c   要看 pst_http / pst_tls / 证书路径
 *
 * 所以**先把类型外移，才谈得上按职责拆分**。这是顺序问题，不是风格问题。
 *
 * @par 与 `wrtc_bridge.h` 的分工
 *
 * | 文件 | 可见性 | 内容 |
 * |---|---|---|
 * | `wrtc_bridge.h` | **对外** | `wrtc_bridge_create/start/stop/...`、配置结构、公开常量 |
 * | `wrtc_internal.h`（本文件） | **仅 lib/net/wrtc/ 内部** | `wrtc_session_t`、`wrtc_peer_slot_t`、`struct wrtc_bridge_t`、内部常量 |
 *
 * ⚠️ **不要**把本文件 include 到 `lib/net/wrtc/` 之外的地方。
 *    它暴露的是实现细节（GStreamer 元素指针、锁、内部计数器），
 *    外部代码一旦依赖它们，重构就再也做不动了。
 *
 * @par 为什么这里自己 include GStreamer（而不是假定调用方已包含）
 *
 * 拆出来的子模块（`wrtc_video.c` 等）会**各自** include 本文件。
 * 若本文件假定"GStreamer 头已经被别人包含过"，那每个使用者的
 * include 顺序都变成隐含契约 —— 顺序错了就报 `GstElement` 未定义，
 * 而错误信息会指向本文件，看起来像本文件的 bug。
 *
 * ⇒ 本文件**自包含**：自己定义 `GST_USE_UNSTABLE_API` 并包含所需头。
 *   `#ifndef` 保证与调用方已有的定义不冲突。
 */

#ifndef WRTC_INTERNAL_H_
#define WRTC_INTERNAL_H_

#include <stdint.h>

/* ★★ 必须在 include <gst/webrtc/webrtc.h> **之前**定义 ——
 *   webrtcbin / GstWebRTCSessionDescription 都在 unstable API 里，
 *   不定义的话它们根本不存在（报 `unknown type name 'GstWebRTCSessionDescription'`，
 *   而这个错误信息完全不会提示"你忘了定义宏"）。
 * ⚠️ 用 #ifndef 是因为调用方（wrtc_bridge.c）也自己定义了一次；
 *   重复定义相同的宏是合法的，但显式判断更清楚。*/
#ifndef GST_USE_UNSTABLE_API
#define GST_USE_UNSTABLE_API
#endif

#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include <gst/app/gstappsink.h>
#include <gst/sdp/sdp.h>
#include <gst/webrtc/webrtc.h>

#include <pthread.h>

/* 对外配置结构（wrtc_bridge_cfg_t）与公开常量在这里 */
#include "lib/net/wrtc/wrtc_bridge.h"
#include "lib/net/wrtc/wrtc_pace.h"
#include "lib/net/wrtc/wrtc_gcc.h"
#include "lib/net/wrtc/wrtc_pacer.h"
/* ★ 分层底座：wrtc_wait_t 与单调时钟在 util 里（只依赖 pthread/time）。
 *   本文件**不**再重复定义 wrtc_wait_t —— 那样两份定义迟早会漂移，
 *   而且 util 的实现拿到的会是“看得见的那个”类型，一不对劲就是
 *   极难看的编译错误。*/
#include "lib/net/wrtc/wrtc_util.h"
/* http_server_t / http_tls_t 的完整定义（struct wrtc_bridge_t 持有它们）*/
#include "lib/net/http/http_server.h"
#include "lib/net/http/http_tls.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================ 常量 ============================ */

#define WRTC_PAYLOAD_TYPE_DEFAULT   (96)
#define WRTC_CLOCK_RATE_VIDEO       (90000)
#define WRTC_APPSRC_MAX_BYTES       (2u * 1024u * 1024u)

/** 单个 `RTPTWCCPackets` 事件最多解析多少包
 *
 * ★ 典型值：Chrome 每 ~100ms 回一个反馈，含 20~40 个包。
 *   512 是 10 倍余量。超出部分会被**截断并计数**（`u64_gcc_dropped`），
 *   而不是崩溃 —— 截断只会让那一轮估计少几个样本，不影响正确性。*/
#define WRTC_GCC_MAX_PKT_PER_EVENT  (512u)

/** 到达空档超过该值计一次「停顿」——100ms 是常见 jitter buffer 深度量级 */
#define WRTC_OWD_STALL_NS           (100000000LL)

/**
 * @brief GCC 估计值的**默认上限**（bps）—— 语义 = 链路物理容量
 *
 * @par 它不是什么
 * ❌ 不是「编码器码率上限」—— 那个由 `u32_nominal_bps` 单独约束
 * ❌ 不是「标称码率的倍数」—— 那个语义（`nominal × 2`）是错的，见下
 *
 * @par 它决定什么
 * 它是 `u32_pace_bps` 的天花板。而 pacer 速率决定「一个 I 帧发多久」：
 * @code
 *   T_I = S_I / R_pace
 * @endcode
 * `R_pace` 越接近编码器码率，`T_I` 越长，越容易超过接收端 jitter buffer。
 *
 * @par 为什么此前用 `nominal × 2` 是错的（实测代价）
 * `nominal = 2048000` ⇒ `u32_max = 4096000`，
 * 而编码器被喂 `GCC × 80% = 3276800` ⇒ `R_pace / E = 1.25`
 * @code
 *   T_I = 0.8 × rho × dt = 0.8 × 8 × 33.3ms ≈ 213ms
 *   实测丢帧 2115/126 = 5.96%，packetsLost=0（迟到而非丢失）
 * @endcode
 *
 * @par 32 Mbps 的依据
 * @code
 *   pacer 侧突发上限 = min(40ms, 63KB/R) × R       （libwebrtc 公式）
 *   R = 12.6 Mbps 时 40ms×R = 63KB ⇒ 达到 kMaxBurstSize 拐点
 *   R ≥ 12.6 Mbps 后，一次突发上限固定为 63KB
 *
 *   取 32 Mbps（千兆环境的保守值）：
 *     突发上限 63KB，T_I(100KB 帧) ≈ 63KB@线速 + 37KB/32Mbps ≈ 10ms ✓
 * @endcode
 *
 * ⚠️ 弱网/公网调试用环境变量 `WRTC_GCC_CEIL=<bps>` 覆盖。
 */
#define WRTC_GCC_CEIL_BPS_DEFAULT   (32000000u)

/**
 * @brief 编码器目标码率 = GCC 估计值 × 该百分比
 *
 * @par 为什么需要这个系数（而不是直接用 GCC 值）
 * GCC 估计的是**传输层可用的总带宽**，而编码器产出的是**视频裸流**。
 * 两者之间有这些差：
 * @code
 *   音频 Opus          (77+50)B × 50pkt/s        ≈  51 kbps
 *   RTP/SRTP/UDP/IP    72B × 219pkt/s            ≈ 126 kbps
 *   RTCP SR/RR                                    ≈   1 kbps
 *   TURN ChannelData   4B × 269pkt/s              ≈   9 kbps
 *   FEC / RTX / NACK 重传                          现在 0，将来要留
 * @endcode
 * libwebrtc 的做法是逐项精确扣减（`RtpVideoSender::OnBitrateUpdated()`
 * 三段式：每包开销 → FEC → 编码后开销）。
 *
 * @par 为什么本项目先用一个固定百分比
 * 我们的音频走**独立 sink**、不经过 pacer，也没接入 BitrateAllocator，
 * 逐项扣减缺输入。固定 20% 头寸在 2Mbps 档位约 420 kbps，
 * 覆盖上面全部实际开销（约 190 kbps）后仍有 230 kbps 余量，
 * 同时保证 `R_pace > R_encode` —— 视频不会撞到 pacing 瓶颈。
 *
 * ⚠️ 这是**过渡方案**：等音频码率实测、FEC/RTX 启用后再改成逐项扣除。
 */
#define WRTC_ENC_BPS_PCT            (80u)

/** ICE gathering 状态（对齐 GstWebRTCICEGatheringState）*/
#define WRTC_ICE_GATHERING_COMPLETE (2)

/* ============================ 类型 ============================ */

/*
 * ★ `wrtc_wait_t` 已迁到 wrtc_util.h（见那里的说明）。
 *   本文件通过上面的 include 拿到它。
 */

/** create-answer 的上下文（reply 里要取出 description）*/
typedef struct
{
    wrtc_wait_t                    st_wait;
    GstWebRTCSessionDescription   *pst_answer;
} wrtc_answer_ctx_t;

typedef struct
{
    int32_t   s32_used;
    uint32_t  u32_id;

    void     *p_bridge;         /**< 反向指针（取队列与 fps）*/

    GstElement *pst_pipeline;
    GstElement *pst_appsrc;     /**< 视频 appsrc */

    /* ---- 视频侧元素句柄（★ 创建时就存，不再按名字前缀查找）----
     *
     * ★★ 为什么必须存指针（历史教训）：
     *    旧实现用 `gst_bin_iterate_elements()` + `g_str_has_prefix(名字)`
     *    去找 "webrtcbin" / "rtph26" —— 因为创建时传的 name 是 NULL，
     *    GStreamer 自动命名成 `webrtcbin0` / `rtph264pay0`。
     *
     *    问题：**这个名字是 GStreamer 的内部约定**。一旦上游改命名
     *    （或我们改成同时支持 h264/h265 后出现 `rtph265pay0` 之类），
     *    查找会**静默返回 NULL** → offer 报 500，
     *    而日志只说 "element not found"，完全看不出是命名变了。
     *
     *    现在创建时就把指针存下来 —— 不依赖任何命名约定。
     *
     * ⚠️ 这两个字段是**借用引用**（pipeline 持有），不要 unref。*/
    GstElement *pst_pay_v;      /**< 视频 payloader（rtph264pay / rtph265pay）*/

    /* ================= 音频分支（Phase D）=================
     * ★ 音频【不做 parse】：Opus 包自描述，没有 H.264 那种
     *   Annex-B / AU 边界问题，所以少一个元素。
     *   链路：appsrc_a → rtpopuspay → webrtcbin(sink_<ml_audio>)
     *
     * ★ 为什么每个会话【各自】一个 rtpopuspay 而不是共享：
     *   payload type 由各自的 offer 决定（可能不同），
     *   且 RTP 序号/SSRC 必须每会话独立。
     *   编码后的 Opus 包是共享的（见 wrtc_bridge_push_audio）。*/
    GstElement *pst_appsrc_a;   /**< 音频 appsrc（offer 无 audio 时为 NULL）*/
    GstElement *pst_pay_a;      /**< rtpopuspay（同上）*/
    int32_t     b_has_audio;    /**< 本会话 offer 里有 audio m-line */
    uint32_t    u32_ml_audio;   /**< audio 的 m-line 下标 */
    uint32_t    u32_pt_audio;   /**< audio 的 payload type */

    /* ---- 音频 PTS 基准 ----
     * ⚠️ 必须是【会话级】而不是全局：webrtcbin 按 running-time 调度发送，
     *    若第一包 PTS 已经是 10000ms（会话晚加入），而管道刚 PLAYING，
     *    webrtcbin 会等到那个时刻才发 ⇒ 表现为"接上后十几秒才有声音"。
     *    减掉本会话首包的 PTS 就能立刻出声。
     * ★ 已知限制：音视频各自独立基准 ⇒ 两者起点可能差几十 ms，
     *   唇音同步精度不保证。要精确对齐应改用统一系统时钟（Phase G）。*/
    uint64_t    u64_audio_base_us;
    int32_t     b_audio_base_set;
    uint64_t    u64_audio_pushed;

    /* ================= 扬声器下行（Phase E）=================
     * 链路：webrtcbin(src_%u) → rtpopusdepay → opusdec
     *                        → audioconvert → capsfilter[16k/mono]
     *                        → appsink
     *                             │ on_speaker_sample
     *                             ▼
     *                     audio_playback（常驻播放模块，见其文件头）
     *
     * ★★ 为什么末端是 appsink 而不是 alsasink（★ 换过一次，血泪）：
     *    实测 —— alsasink 一开播，板子的**麦克风采集就彻底停摆**
     *    （`cam_audio` 卡在 `snd_pcm_readi`，硬件指针不动；
     *      内核报 `rockchip-sai ... soc_component_trigger ... -12`）。
     *    机制是 SAI 的启动顺序：纯采集时被配成 RX-only，
     *    播放后加入要重配成 TX+RX 会失败。
     *    ⇒ 播放设备必须在**启动阶段**就打开并保持 RUNNING，
     *      而 alsasink 会自己开设备（每会话一个）—— 做不到。
     *    完整实验数据见 speaker.h 的文件头。
     *
     * ★★ 为什么 `audioconvert` 仍然不能少：
     *    opusdec 的输出格式**由协商决定**，不保证正是我们要的 S16LE/mono。
     *    audioconvert 把它规范化，capsfilter 再把「16k/mono/S16LE」
     *    **钉死** —— 因为：
     *      ① audio_playback 只接受**单声道**（它内部做 mono→stereo）
     *      ② 参考信号（AEC）必须与麦克风信号**严格同格式**
     *    格式漂了只会让 AEC "效果变差"，**不报任何错**。
     *
     * ★ 与 alsasink 版相比去掉了 `audioresample` 和 `volume`：
     *    · audioresample —— 现在**两个方向都是 16kHz**，不需要重采样。
     *      （这顺带少了一段 GStreamer 协商，少一类 not-negotiated 故障）
     *    · volume —— 增益移到 audio_playback 里用整数乘法做，
     *      更好观测（能被 stats 统计到）。
     *
     * ★★ 仍然只给【扬声器持有者】建（见 bridge 的 u32_speaker_owner）：
     *    原因从"两个 alsasink 抢设备"变成了
     *    **"两个会话同时往同一个环里推 PCM 会互相打断"**（数据会交错、听不清）。
     *    "对讲"语义上也确实只有一个人在说话。
     * ⇒ 非持有者的会话**不建下行**（省资源，也不会误出声）。*/
    GstElement *pst_depay_a;    /**< rtpopusdepay（下行解包）*/
    GstElement *pst_dec_a;      /**< opusdec */
    GstElement *pst_sink_a;     /**< appsink（仅持有者；末端交给播放模块）*/
    int32_t     b_speaker_owned;/**< 本会话是否持有扬声器 */
    uint64_t    u64_audio_rx;   /**< 累计收到并解出的下行包数（诊断）*/
    uint64_t    u64_rx_bytes;   /**< 累计交给播放模块的 PCM 字节数 */
    uint64_t    u64_ref_bytes;  /**< 累计交给参考信号回调的字节数（诊断）*/
    uint64_t    u64_ref_frames; /**< 参考回调触发次数 */

    /** ★★ 常驻播放模块句柄（来自 bridge 配置，全局共享，**本会话不拥有它**）。
     *  ⚠️ 生命周期归 pipeline 管 —— 会话销毁时**绝不能**去 free 它。
     *     session_free 也不碰它（多个会话指向同一个）。*/
    audio_speaker_t *pst_speaker;

    /* ---- 信令同步 ---- */
    pthread_mutex_t st_lock;
    pthread_cond_t  st_cond;
    int32_t         s32_gather_done;
    int32_t         s32_ice_state;

    /* ---- 喂帧 ---- */
    pthread_t        st_feed_thr;
    volatile int32_t s32_feed_run;
    int32_t          s32_feed_started;
    uint64_t         u64_seq;
    uint64_t         u64_pts_base_us;
    int32_t          b_pts_base_set;
    uint64_t         u64_frames_pushed;

    /** 因对端 PLI/FIR 而请求的 IDR 次数（诊断用，见 wrtc_stats.c）*/
    uint64_t         u64_diag_idr_cnt;

    /** ★★ TWCC 头扩展（Transport-Wide Congestion Control）
     *
     * 由 `rtphdrexttwcc` 工厂创建，挂到 `rtph264pay` 上
     * （`add-extension` action）。挂上之后：
     *   · 每个发出的 RTP 包带 **transport-wide 序号**
     *   · 浏览器据此算出到达时间差，回 transport-cc 反馈
     *   · rtpsession 解析反馈 → webrtcbin stats 里出现 `gst-twcc-stats`
     *     （含 `avg-delta-of-delta` 延迟梯度 + `packet-loss-pct`）
     *
     * ⚠️ 必须同时把 `extmap-N` 写进 pay 的 caps，否则 answer 里没有
     *    `a=extmap`，浏览器不会发反馈 ⇒ 整条链路静默失效
     *    （stats 里永远没有 `gst-twcc-stats`，且没有任何报错）。
     *
     * ★ 生命周期：本会话拥有，`wrtc_session_free` 里 unref。
     *   挂到 pay 上时 pay 会自己 ref 一份，所以两处都要管。*/
    GstElement      *pst_hdrext_twcc;

    /** TWCC 在 SDP 里占用的扩展 id（3 = Chrome 的惯例值）
     *  ★ 0 = 未启用 */
    uint32_t         u32_twcc_ext_id;

    /** ★★ TWCC 的 caps 注入点（`capsfilter`，位于 pay 与 webrtcbin 之间）
     *
     * @par 为什么必须要有这个元素
     * `rtpsession` 判断"要不要记录 TWCC 发送历史"的唯一依据，是它 sink pad
     * 收到的 caps 里有没有 `extmap-N <TWCC URI>`：
     *
     * @code{.c}
     *   // rtptwcc.c
     *   rtp_twcc_manager_send_packet (twcc, pinfo)
     *   {
     *     if (twcc->send_ext_id == 0)
     *       return;                    // ← 不记录发送历史
     *     ...
     *   }
     * @endcode
     *
     * 而 `send_ext_id` 只能由
     * `rtp_twcc_manager_parse_send_ext_id(sess->twcc, caps_structure)` 设置。
     *
     * `send_ext_id == 0` 的连锁后果：
     *   ① 不记录每个包的发送时刻 ⇒ 收到 transport-cc 反馈时无从比对
     *   ② `rtp_twcc_manager_parse_fci()` 返回 NULL
     *   ③ `rtp_session_process_twcc()` 直接 return ⇒ `rtpsession:twcc-stats`
     *      **永远是 NULL** ⇒ `gst-webrtc-stats` 里没有 `gst-twcc-stats`
     *   ④ 全程**零报错**，只能靠 dump stats 发现
     *
     * @par 为什么光靠 SDP 的 extmap 不够
     * 我们把 `extmap-3` 写进 transceiver 的 `codec-preferences`，
     * 那**只影响 answer 的 SDP 文本**（浏览器因此会发 transport-cc，
     * 实测 answer 里 `a=rtcp-fb:111 transport-cc` 确实存在）。
     * 但 webrtcbin 生成 SDP 时会把 extmap **从 caps 里剥离**
     * （`_gather_extmap()`：注释写着 "will strip out all extmap- fields"），
     * 再经 pay 传到 rtpsession 的 caps 里就没有了。
     *
     * @par 为什么是 capsfilter
     * 实测（gst-launch 最小管线）：
     *   · pay 的 **sink** caps 带 `extmap-3` → pay 的 **src** caps **不带**
     *     （`gst_rtp_base_payload_negotiate()` 只做 caps→extension 方向，
     *       不回写 src caps）
     *   · 在 pay 之后插 `capsfilter caps="application/x-rtp,extmap-3=..."`，
     *     它 src 的 caps **带上** `extmap-3`，其余字段从上游继承
     * ⇒ 这就是把 extmap 送进 rtpsession 的最小代价手段。
     *
     * ★ NULL = 未启用 TWCC。生命周期归 pipeline（已 gst_bin_add），
     *   本结构只存裸指针，**不要** unref。*/
    GstElement      *pst_cf_twcc;
    /* ---- ★★ 发送整形（pacing）----
     *
     * @par 为什么需要
     * GStreamer **完全没有**发送 pacing 能力（四种方式核实，见
     * wrtc_pace.h）。而 `rtph264pay` 会把一帧切成的 4 个 RTP 包在
     * **几微秒内连喷**出去，然后死等 33ms：
     * @code
     *   实测 rtp_lag = -805ms 恒定负值，appsrc_backlog 峰值仅 8KB
     *   ⇒ 下游照单全收，一个环节都没有等待
     * @endcode
     * 后果：TWCC 测出的 `avg-delta-of-delta`（延迟梯度）反映的是
     * **我们自己的突发发包节奏**，不是网络 ⇒
     * 在这样的数据上做拥塞控制等于给错误模型打补丁。
     *
     * @par ★★ 为什么做在**出口探针**里，而不是插一个元素
     * 三种自定义 GstElement 都试过（独立 src task + 队列 / 链式
     * pass-through / GstBaseTransform），**全部**在 webrtcbin 的 sink 侧
     * 阻塞，画面直接出不来（`gst_pad_push` 永不返回）。
     * 而 `pay → webrtcbin` 直连是**已验证可用**的唯一通路
     * ⇒ 整形就做在这条通路的出口 pad probe 里（同一线程，不可能死锁）。
     *
     * @par 代价
     * 睡眠发生在上游 streaming 线程 ⇒ 背压传回 appsrc。
     * 但只要目标码率 ≥ 实际编码码率，每帧睡眠总量 ≈ 33ms（帧间隔）
     * ⇒ 不累积。积压只在"目标 < 实际"时出现，那正是拥塞控制该介入的信号。
     *
     * @par 开关
     * 环境变量 `WRTC_PACE_BPS=<bps>`（≥ 50000 才生效）。
     * **默认 0 = 不整形**，行为与改造前完全一致。*/
    wrtc_pace_t      st_pace;

    /** ★★ pacing 元素句柄（`wrtcpacer`）
     *
     * @par 为什么换成元素（第三版）
     * 前两版都在 pad probe 里睡，**结构上不可能正确**：
     * `GstBufferList` 要么整批放行、要么整批扣下，没有地方能
     * "先扣住一部分、只放一部分"。而 pacing 的全部意义就在于此。
     *
     * 第三版改成独立元素（照抄上游 `rtpgccbwe` 的漏桶），
     * 队列在元素里，task 每 5ms 按 budget 放行 ⇒ 真正摊平。
     *
     * ⚠️ 为 NULL 时退回 pad probe 模式（行为等同第二版，已如不可靠）。
     *    这条兼容路径保留，是因为元素注册失敗时不能把整个 WebRTC 拖挂。
     */
    GstElement      *pst_pacer;

    /** 1 = 整形交给 `pst_pacer` 元素；0 = 退回 pad probe 里睡 */
    int32_t          b_use_pacer;

    /** pacing 目标码率（bps）；0 = 未启用
     *  ★ 拥塞控制将来只需改这个值，不必触碰数据路径。*/
    uint32_t         u32_pace_bps;

    /** ★★ 探针被调用的**原始**次数（在任何 return 之前自增）
     *
     * @par 为什么必须与 `u64_diag_rtp_count` 分开
     * `u64_diag_rtp_count` 在 PTS 检查**之后**自增。若两者相等，
     * 说明"探针调用的次数就是处理过的次数"，排除了 PTS 绕过；
     * 若前者远大于后者，说明大量包因 PTS 无效被跳过。
     *
     * 实测（2026-11-02）：两者都是 81，而同期有 1202 帧
     * ⇒ 探针**根本没被调用那么多次**，问题在挂载方式/数据类型，
     *   与 PTS 无关。*/
    uint64_t         u64_diag_probe_raw;

    /* ================================================================
     * ★★ 帧大小统计 —— 决定「I 帧要发多久」的直接输入
     *
     * @par 为什么必须量出来，而不是用 burst_peak 反推
     * `PACER: burst_peak=63360B` 只说明 pacer 单次**放行**了多少，
     * 而一个 I 帧可能被拆成**多批**放行（每批最多 `kMaxBurstSize`）。
     * 所以：
     * @code
     *   burst_peak = 63KB  可能是「I 帧正好 63KB」，
     *                      也可能是「I 帧 120KB，被切成 2 批」
     * @endcode
     * 两者对 `T_I` 的影响差一倍以上，必须区分。
     *
     * @par 怎么算 T_I
     * @code
     *   T_I = ceil(S_I / kMaxBurstSize) - 1 次排水
     *         每批放行后要等 debt 排空：S_burst / R_pace
     *   例：S_I=120KB, burst=63KB, R=32Mbps
     *       ⇒ 2 批，第一次放行 63KB 后等 63KB×8/32M = 15.75ms
     *       ⇒ T_I ≈ 16ms
     * @endcode
     *
     * @par 判读
     * @code
     *   frame_max < 60000B      ⇒ I 帧一批发完，T_I ≈ 0.5ms（线速）✓
     *   60000 ≤ frame_max       ⇒ 要 2 批，T_I ≈ 16ms ✓（仍 < 帧间隔）
     *   frame_max > 126000B     ⇒ 要 3 批，T_I ≈ 32ms ⚠️ 逼近帧间隔
     * @endcode
     */
    uint32_t         u32_diag_frame_max;      /**< 本窗口单帧最大字节数 */
    uint32_t         u32_diag_frame_all_max;  /**< 运行期绝对最大值（不清零）*/

    /** pacing 累计放行的字节数（用于反推平均包大小，验证整形量级）
     *
     * ★ 为什么必须单独记：`avg_wait` 单独看无法判断对错 ——
     *   它等于 `size*8/bps`，包小了 `avg_wait` 自然小。
     *   实测踩过：`avg_wait=75us` 而期望 8000us，
     *   单看数字会误判成"算法失效"，实际是探针只看到了极少数小包。
     *   ⇒ 必须同时看 `bytes/pkts` 才知道 `avg_wait` 是否合理。*/
    uint64_t         u64_pace_bytes;

    /* ================================================================
     * ★★ GCC 拥塞控制（Google Congestion Control）
     *
     * @par 数据来源：**逐包** TWCC 反馈，不是 `get-stats`
     * `rtpsession` 解析完 transport-cc 反馈后会向上游推一个
     * `GST_EVENT_CUSTOM_UPSTREAM`，结构名 `RTPTWCCPackets`，
     * 内含**每个包**的 `seqnum / local-ts / remote-ts / size / lost`
     * （见 `rtpstats.c` 的 `rtp_twcc_stats_get_packets_structure()`）。
     *
     * ⚠️ 与 `gst-twcc-stats` 的区别是**本质**的：
     *   · `gst-twcc-stats` 只有**平均过**的 `avg-delta-of-delta`
     *     ⇒ 算不出 `effective_bitrate()`（需要逐包的到达时刻与大小）
     *   · 逐包事件才能复现上游 `rtpgccbwe` 的全部算式
     *
     * @par 为什么不是插一个 `rtpgccbwe` 元素
     * 板上没有该插件（它在 `gst-plugins-rs` 这个 Rust 仓库里，
     * Buildroot 2024.02 也没有 `gst1-plugins-rs` 配方）。
     * 而它要求"放在 rtpsession 之前" —— 从外部唯一能插的位置
     * 正是之前三种自研元素**全部死锁**的 webrtcbin sink 侧。
     * ⇒ 算法用 C 重写（`wrtc_gcc.c`，逐行移植 + 49 项对拍测试），
     *   执行器沿用已验证的 pad probe pacing。
     * ================================================================ */
    wrtc_gcc_t       st_gcc;

    /** 1 = 本次会话语 Gcc 已启用（决定了要不要挂事件探针）*/
    int32_t          b_cc_enabled;

    /** GCC 输出的估计码率（bps）；0 = 未启用
     *
     * ★ 这个值是**唯一**的连接点：
     *   · 写给 `u32_pace_bps` ⇒ 整形跟着网络变化
     *   · 上报给编码器         ⇒ 真正减少产出（唯一的实质杠杆）
     *
     * ⚠️ 只改 pacing 而编码器码率不变，等于"把超速换成延迟"：
     *    编码器还在产 2Mbps，CC 说 1Mbps，队列只会越来越长。
     *    必须两边一起改。*/
    uint32_t         u32_gcc_bps;

    /** GCC 最近一次**下发**给编码器的码率（bps）
     *
     * ★ 与 `u32_gcc_bps` 分开记：估计值每 100ms 可能变一次，
     *   而编码器重配是有代价的（VENC 重新计算 RC 参数），
     *   所以只在变化超过阈值时才下发。两者的差 = "还没落地"。*/
    uint32_t         u32_gcc_applied_bps;

    uint64_t         u64_gcc_events;   /**< 收到的 RTPTWCCPackets 事件数 */
    uint64_t         u64_gcc_pkts;     /**< 解析出的包总数 */
    uint64_t         u64_gcc_dropped;  /**< 因缓冲区不足被截断的包数 */

    /** 解析缓冲（复用，避免每 100ms 在 streaming 线程里 malloc）*/
    wrtc_gcc_packet_t ast_gcc_pkt[WRTC_GCC_MAX_PKT_PER_EVENT];

    /* ---- ★★ 端到端延迟诊断（“为什么延迟高”只能靠量出来）----
     *
     * ★★ 为什么必须量这个：
     *    浏览器看到的延迟 = 【板子手里压了多久】+ 【网络】+ 【浏览器 jitter buffer】。
     *    后两者很小，而且我们控制不了；
     *    **第一个量才是我们能改的，也是最容易被忽略的**。
     *    （实测曾出现：帧交出去时已经陈旧 1000ms —— 延迟全在板子自己手里，
     *      与 GStreamer / 网络完全无关。）
     *
     * ★ 三个量各自回答一个不同的问题：
     *    u64_diag_age_max_ms  —— 帧从【采集】到【交给 GStreamer】压了多久
     *                            （= 流队列积压 + 调度延迟）
     *    u64_diag_push_max_us —— gst_app_src_push_buffer 单次耗时
     *                            （appsrc 队列满时 block=TRUE 会卡这里，
     *                              这是 GStreamer 侧背压的直接证据）
     *    u64_diag_level_max_kb—— appsrc 内部积压的峰值
     *                            （除以下行码率 = 它贡献的延迟）*/
    uint64_t         u64_diag_age_last_ms;
    uint64_t         u64_diag_age_max_ms;
    uint64_t         u64_diag_push_max_us;
    uint64_t         u64_diag_level_max_kb;
    uint64_t         u64_diag_last_log_ms;

    /* ---- ★★ RTP 出口探针：区分“有没有按时钟 pace”----
     *
     * ★★ 为什么需要它（这是“延迟高”最关键的未知项）：
     *    feed_thread 侧量到的是“帧交给 GStreamer 时多陈旧”。
     *    但**最终延迟还取决于 GStreamer 什么时候真的把它发出去**：
     *      · 若严格按 buffer 的 PTS 时间轴发（pace）⇒ 一旦
     *        首帧的 PTS 基准取得不好，整条时间轴就平移成延迟；
     *      · 若拿到就发 ⇒ 只有真实的处理/网络延迟。
     *
     * ★ 判据（在 pay 的 src pad 上算）：
     *      expect_ms = buffer 的 PTS / 1e6      ← 时间轴说该什么时候发
     *      actual_ms = 现在 − 首个 buffer 通过的时刻
     *      lag = actual_ms − expect_ms
     *
     *    · lag ≈ 0        ⇒ 实时，正常
     *    · lag 恒定 ~正数 ⇒ 按时钟 pace，且积压了多少就延迟多少
     *    · lag 为**负数** ⇒ GStreamer 在“提前”处理时间戳在未来的帧，
     *                       说明它不 pace（立刻发），延迟在更下游
     *
     * ⚠️ 负数看似奇怪，但它恰恰是“无 pace”的证据 —— 不要把它当成错误。*/
    uint64_t         u64_diag_rtp_t0_us;    /**< 首个 RTP buffer 通过的实测时刻 */
    int64_t          s64_diag_rtp_lag_ms;   /**< 最近一次算出的 lag */
    int64_t          s64_diag_rtp_lag_min;  /**< lag 下界（诊断“提不提前”）*/
    uint64_t         u64_diag_rtp_count;

    /* ================================================================
     * ★★★ 到达侧实测（OWD / 到达间隔）—— 「包晚到」的唯一地面真值
     *
     * @par 为什么不用抓包
     * 1. 抓包在 VM 上做，看到的是「到 VM 的时刻」，不是「到浏览器的时刻」，
     *    中间还隔着 VM 内核 → 应用层的一段缓冲，反而**多一层不确定**。
     * 2. 抓包要 root（`CAP_NET_RAW`），板子侧则没有 tcpdump（aarch64）。
     * 3. TWCC 反馈里对端**已经上报了每个包的到达时间**，我们一直在解析
     *    （`wrtc_gcc_packet_t.u64_arrival_ns`），只是从来没统计过。
     *
     * @par 三个量的含义
     * @code
     *   owd   = arrival - departure
     *           ⚠️ 含两端时钟偏差（constant offset），所以**绝对值无意义**，
     *              只有「变化量」(owd_max - owd_min) 才反映真实排队。
     *
     *   grad  = Δarrival - Δdeparture
     *           这就是 TrendlineEstimator 的输入 d(i)，一阶延迟梯度。
     *
     *   arr_gap = 相邻两个包的到达时间差
     *            > jitter buffer 深度时，接收端就会丢帧/卡顿。
     * @endcode
     *
     * @par 判读
     *   owd 漂移 < 10ms 且 grad 最大 < 20ms  ⇒ 链路干净，「晚到」假设不成立
     *   owd 漂移 > 50ms 或 arr_gap > 100ms  ⇒ 确有排队/长尾，会丢帧
     */
    uint64_t         u64_owd_n;             /**< 有效样本数（有 arrival 的包）*/
    int64_t          s64_owd_first_ns;      /**< 窗口内首个样本的 owd（基准）*/
    int64_t          s64_owd_min_ns;        /**< owd 最小值 */
    int64_t          s64_owd_max_ns;        /**< owd 最大值 */
    int64_t          s64_owd_cur_ns;        /**< 最近一次的 owd */
    int64_t          s64_arr_gap_max_ns;    /**< 相邻到达间隔最大值 */
    int64_t          s64_dep_gap_max_ns;    /**< 相邻发送间隔最大值（对照）*/
    int64_t          s64_grad_max_ns;       /**< 延迟梯度最大值 */
    int64_t          s64_grad_min_ns;       /**< 延迟梯度最小值 */
    uint64_t         u64_arr_stall_cnt;     /**< 到达空档 > WRTC_OWD_STALL_NS 次数 */
    uint64_t         u64_owd_win_n;         /**< 上个窗口的样本数（算平均间隔用）*/

    /** ★★ TWCC 出口包诊断：已检查过的 RTP 包数 / 带扩展的包数
     *
     * @par 为什么要在**出口**包上验，而不是只信 SDP 与 caps
     * TWCC 全链路有三段，任一段断掉现象都一样（`gst-twcc-stats` 恒为 NULL）：
     *   ① SDP 协商        —— answer 里有 `a=extmap:3`（已验，正常）
     *   ② 本地记录发送历史 —— `rtpsession` 的 `send_ext_id` 必须 ≠ 0
     *   ③ 对端回反馈       —— 浏览器只有在包里**真的看到**该扩展时才会回
     *
     * ②③ 都以「包里有没有 ext id 3」为前提。之前的排查全靠读源码推断，
     * 而 `rtph264pay` / `rtpulpfecenc` / `rtpredenc` / `rtpfunnel` 四层
     * 都可能把扩展吃掉或重写（`rtpfunnel` 就**自己**维护一份 TWCC 序号，
     * 见 `gst_rtp_funnel_set_twcc_seqnum()`）。
     * ⇒ 直接从包里解出来看，是唯一能一锤定音的判据。
     *
     * ★ 只在 `WRTC_DUMP_RTP_EXT=1` 时打印，且只打前几个包（不刷日志）。*/
    uint64_t         u64_diag_rtp_ext_probed;   /**< 已探测的包数 */
    uint64_t         u64_diag_rtp_ext_found;    /**< 其中带 TWCC 扩展的包数 */

    /* ---- 统计 ---- */
    uint64_t         u64_ice_candidates;

    /* ---- 生命周期 / 连接状态（看门狗回收用，见 wrtc_bridge.h）----
     * ★ 这三个字段由**多个线程**读写：
     *     u64_create_ms  : session_new（HTTP 线程）写，看门狗读
     *     s32_conn_state : notify::connection-state（GMainLoop 线程）写，
     *                      看门狗 / build_speaker 读
     *     u64_conn_ok_ms : 同上
     *   ⇒ 全部用 **volatile** + 单字读写（不打锁）。
     *     理由：GMainLoop 线程里回调栈很深，再去抢 bridge->st_lock
     *     有死锁风险（锁序：bridge→sess，而这里只有 sess→无）。
     *     而这些字段都是 4/8 字节标量，aarch64 上天然原子。*/
    volatile uint64_t u64_create_ms;    /**< 创建时刻（CLOCK_MONOTONIC）*/
    volatile uint64_t u64_conn_ok_ms;   /**< 首次进入 CONNECTED 的时刻；0=从未 */
    volatile int32_t  s32_conn_state;   /**< GstWebRTCConnectionState 快照 */

    /** ★ 是否正被 handle_offer 使用（1 = 别回收我）。
     *  ★★ 这个标志是**防 use-after-free 的关键**：
     *     handle_offer 在锁外拿着 pst_sess 指针做好几秒的工作
     *     （set_state / 等 pad-added / 等 ICE 收集），
     *     期间看门狗若把会话回收掉 ⇒ 野指针。
     *     有了它，看门狗从会话出现在数组那一刻起就知道"正在用"。*/
    volatile int32_t  b_active;

    /* ================= ★★ 对端活性检测（问题 #25）=================
     * ★ 为什么只在这里存一个**下标**、把真正的数据放在桥上
     *   （见 wrtc_peer_slot_t 的说明）：
     *   `get-stats` 的回调跑在 **webrtcbin 自己的内部线程**上（实测确认），
     *   若把会话指针当 user_data 传给它，会话被回收后就是野指针。
     *   放桥上则回调永远只碰桥的数组（生命周期远长于任何会话）。*/
    GstElement      *pst_webrtc;    /**< webrtcbin 句柄（发 get-stats 用）*/
    uint32_t         u32_peer_slot; /**< 在 bridge->ast_peer[] 里的下标 */

    /* ★★ `u32_peer_slot` 的初始值**必须**是 `WRTC_MAX_SESSIONS`（非法下标），
     *   由 `wrtc_session_new()` 显式写入，不能依赖 calloc 的 0。
     *
     *    理由（这是旧实现的一个真隐患）：
     *    喂帧线程在 `wrtc_session_new()` 末尾就启动了，它每 2 秒调
     *    `wrtc_stats_poll()`。而 calloc 出来的 0 是**合法下标** ——
     *    若此时 `u32_peer_slot` 还是 0，本会话就会去写
     *    `ast_peer[0]`，也就是**别的会话**的活性槽位。
     *
     *    旧实现靠"在 routes 里先赋槽位、最后才赋 pst_webrtc"来绕开，
     *    但那是个**隐式约定**：任何人重排两行赋值就会引入跨会话串扰，
     *    且症状是"另一个会话莫名被判死"，极难归因。
     *
     *    ⇒ 现在 `wrtc_stats_poll()` 有两道独立的门：
     *        pst_webrtc == NULL   或   u32_peer_slot >= WRTC_MAX_SESSIONS
     *      两道门都基于**本字段自身的类型约束**，不依赖赋值顺序。*/
} wrtc_session_t;

/* ================================================================
 * ★★ 对端活性检测（问题 #25）—— 常量与数据结构
 * ================================================================
 *
 * ⚠️ 为什么需要这一整套：
 *    UDP 是无连接的。浏览器关掉页面后，板子的 `sendto()` 照样返回成功，
 *    ICMP Port Unreachable 也被内核忽略（socket 未 connect 过），
 *    DTLS 的 close_notify 是一次性包（无重传、关页时未必发出），
 *    而 libnice 的 consent freshness（RFC 7675）GStreamer 从未启用
 *    ⇒ **四个能发现"对端走了"的机制全部失效**，
 *      会话永远停在 CONNECTED，一直白推流（实测：公网 IPv6 下白烧流量）。
 *
 * ★ libwebrtc 的做法（已核对本地源码 m150 `p2p/base/connection.cc`）：
 *      receiving = LastReceived() > 0 &&
 *                  now <= LastReceived() + ReceivingTimeout();   ← 就这一行
 *    它记的是【最后收到数据的时刻】，超时 2.5s 判"弱"、30s 判"死"。
 *    我们这边看不到原始包（UDP socket 归 libnice），只能读 GStreamer
 *    统计出来的等价量 —— 见下面 u64_seq / u64_pushed 的说明。
 */

/** get-stats 轮询周期。
 *
 * ★★ 从 2000ms 降到 250ms（2026-11-02）—— 原因：
 *   本机制现在**同时**承担两个职责：
 *     ① 对端活性检测（RR 约 1~5 秒一个，2 秒就够）
 *     ② **发现对端的 PLI/FIR 关键帧请求**（新增）
 *   职责②是时间敏感的：浏览器要 IDR 时，我们最好在一个帧间隔内
 *   就不让它等。如果还按 2 秒，最坏延迟 2 秒 > GOP(1 秒) ——
 *   那这个功能就毫无意义。
 *
 * ★ 为什么是 250ms 而不是更小：
 *   每次 get-stats 要跨线程投递到 webrtcbin 内部循环，并把整棵
 *   统计树序列化（实测约 100 个字段）。 250ms = 4 次/秒，开销可忽略；
 *   再密（如 50ms）纯粹是在给那条线程增负担，而 PLI 本身也受
 *   浏览器侧节流（不会每帧都发）。
 * ⚠️ 实际频率还受 pending 机制限制：上一次没回来就不会再发。*/
#define WRTC_PEER_POLL_MS           (250u)

/** 两次 IDR 请求之间的最小间隔（毫秒）
 *
 * ★★ 为什么必须节流（弱网下的恶性循环）：
 *   IDR 帧比 P 帧大得多 ⇒ 更容易丢 ⇒ 对端又要 IDR ⇒ ...
 *   浏览器在丢包时会反复发 PLI，若每次都插 IDR，码率会暴涨、
 *   反而把链路压得更死。
 *
 * ★ 取值理由：自然 GOP 约 1000ms 一个 IDR，这里允许最快 500ms，
 *   即最坏情况下 IDR 频率翻倍。既能让丢包后的恢复从「等 1 秒」
 *   降到「几帧」，又不至于失控。*/
#define WRTC_IDR_MIN_GAP_MS         (500u)

/** TWCC 头扩展的**默认** id —— ⚠️ 现在只作兜底/文档用途，实际以 offer 为准
 *
 * ★★ 这个值**不再**直接写进 RTP 头。
 *
 * @par 为什么改掉了（2026-11-02，Firefox 实测故障）
 * RFC 8285 要求：answer 里同一个 URI 的 extmap id 必须与 offer 一致，
 * answerer 无权挑号。
 * @code
 *   Chrome offer:   a=extmap:3 <TWCC URI>
 *   Firefox offer:  a=extmap:7 <TWCC URI>   ← 完全不同
 * @endcode
 * 写死 3 时 Chrome 能跑（它宽容，按 answer 的来），
 * 但 Firefox 直接中止整个会话：
 * @code
 *   Answer changed id for extmap attribute at level 1
 *   (...transport-wide-cc-extensions-01) from 7 to 3.
 * @endcode
 *
 * ⇒ 现在的真实来源是 `wrtc_sdp_find_extmap_id(offer, mline, URI, &id)`，
 *   由 `wrtc_negotiate()` 读出后传给 `wrtc_session_new()`。
 *   这个宏只在"对端没声明 TWCC 但我们要记录一个参考值"时用于日志。
 *
 * @par 教训
 * **不能因为"Chrome 能跑"就认为 SDP 是对的。**
 * 宽容的对端会掩盖不符合规范的地方，直到换一个严格的对端才暴露。*/
#define WRTC_TWCC_EXT_ID            (3u)

/** TWCC 头扩展的 URI（必须与 Chrome 的 offer 完全一致）
 *  ★ 注意是 `draft-holmer-rmcat-...-01`，不是 `ietf`。*/
#define WRTC_TWCC_EXT_URI \
    "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"

/** 排障用的 stats dump 周期与次数（`WRTC_DUMP_STATS=1` 时生效）
 *
 * ★ 为什么要周期性（而不是只抓一次）：
 *   有些字段**随会话进程才出现** —— `rb-*` 要等第一个 RR，
 *   `gst-twcc-stats` 要等第一条 transport-cc 反馈（更晚）。
 *   只抓一次很可能抓到"什么都没有"的早期快照，
 *   本项目已经因此两次误判成"这版拿不到该量"。
 *
 * 周期 5 秒 × 5 次 ≈ 25 秒，足够覆盖建连 + 首反馈 + 稳定期。*/
#define WRTC_DUMP_PERIOD_MS         (5000u)
#define WRTC_DUMP_MAX               (5)

/** 发起请求后多久没回调就认为"这次丢了"（允许下一次重发）。
 *  ⚠️ 不能设太长 —— 丢了不重发就等于停止检测。*/
#define WRTC_PEER_PENDING_MAX_MS    (6000u)

/** 对端多久没有任何活动就判死。
 *  ★ 15 秒是保守值：浏览器 RR 正常 1~5 秒一个，
 *    15 秒意味着至少漏了 3 个 RR，基本不可能是网络抖动。*/
#define WRTC_PEER_IDLE_TIMEOUT_MS   (15000u)

/** CONNECTED 之后的宽限期（等第一个 RR 到达再开始计时）*/
#define WRTC_PEER_FIRST_RR_GRACE_MS (12000u)

/** 会话绝对上限（兜底：即使 stats 完全不可用也要能回收）*/
#define WRTC_SESS_ABS_MAX_MS        (7200000u)      /* 2 小时 */

/**
 * 一个会话的"对端活性"快照槽。
 *
 * ★★ 为什么这些字段【不放在会话结构里】，而在桥上一个固定数组：
 *
 *   `get-stats` 是**异步**的 —— promise 的回调在 **webrtcbin 自己的
 *   内部线程**上执行（实测确认：webrtcbin 自建 main context + 线程，
 *   见 gstwebrtcbin.c 的 `_gst_pc_thread` / `_start_thread`）。
 *
 *   若把 user_data 传成会话指针，而会话在回调到达前被回收
 *   ⇒ **野指针**（回调线程与看门狗线程是两个线程，加锁也难解耦）。
 *
 *   放在桥上就完全没有这个问题：
 *     · 桥的生命周期 = 管道的生命周期，远长于任何会话；
 *     · 会话销毁时 `set_state(NULL)` 会**同步停掉** webrtcbin 的内部
 *       线程（gstwebrtcbin.c: `READY_TO_NULL → _stop_thread()`，
 *       内部 `g_main_loop_quit` + 自旋等线程真正退出）
 *       ⇒ **此后不可能再有回调**，写这个数组绝对安全。
 *     · 槽位下标 = 会话在 `apst_sessions[]` 里的下标，天然一一对应。
 *
 * ⚠️ 结构体本身**不加 volatile**，只把成员各自标 volatile ——
 *    这样槽位可以整体 `memset` 清零（避免为清一个槽写十几行赋值）。
 */
typedef struct
{
    volatile int32_t  s32_used;      /**< 1 = 有会话占用此槽 */
    volatile int32_t  s32_pending;   /**< 1 = 请求在飞，等回调 */
    volatile int32_t  s32_valid;     /**< 1 = 至少读到过一次有效字段 */
    volatile int32_t  s32_have_rb;   /**< 对端回过 RR（rtpsource 的 have-rb）*/

    /** ★★ 主判据：`rb-exthighestseq` ——
     *  浏览器 RTCP RR 里带回的"对端已收到的最高 RTP 序号"。
     *  ★ 为什么它最合适（四条硬要求全满足）：
     *     ① 单调递增 —— 它是**序号**不是"数值"；
     *     ② 只由对端驱动 —— 我们不回 RR，它只能来自对端；
     *     ③ 与画面/丢包无关 —— 只要还在收我们的视频就一直在涨；
     *     ④ 与麦克风无关 —— 静音也有效（这点 num-pushed 做不到）。
     *  ⚠️ 对比其他候选：
     *     rb-packetslost / rb-jitter 是**值**：丢包为 0 时纹丝不动 ⇒ 不可用；
     *     have-rb 是 bool：只变一次 ⇒ 不可用；
     *     recv-pli-count / recv-nack-count 只在丢包时才涨 ⇒ 不可用。*/
    volatile uint64_t u64_seq;

    /** ★ 辅助判据：音频入向 jitterbuffer 的 `num-pushed`。
     *  ★ 为什么留着它：静音时它不涨，但视频 RR 异常时可以兜底。
     *  ⚠️ 只作辅助 —— 单独用它会在对端关麦时误判。*/
    volatile uint64_t u64_pushed;

    /** ★★ 诊断用：对端报的累计丢包（`rb-packetslost`）
     *
     *  ★ 为什么它不能当活性判据、却能当诊断量：
     *    它是一个**值**而不是单调序号 —— 不丢包时纹丝不动，
     *    所以"它不涨"无法区分"对端还在收"和"对端走了"。
     *    但"它涨了多少"恰好就是我们要查的东西：
     *    直连路径上每秒卡一下 ⇒ 丢包数应该持续上升；
     *    路径健康时它应该几乎不动。
     *
     *  ⚠️ RTCP 里该字段是 24 位有符号数，**允许为负**（重复包过多时），
     *     所以用 int64_t 存而不是 uint64_t。*/
    volatile int64_t  s64_lost;
    volatile int32_t  s32_lost_valid;   /**< 1 = 至少读到过一次 */

    /* ---- ★★ 对端发来的关键帧请求（PLI / FIR）----
     *
     * 机制：浏览器解码缺参考帧时会发 RTCP PLI（或 FIR）要一个 IDR。
     *   我们**收到后必须立刻让编码器插一个 IDR**，否则只能等自然 GOP
     *   边界（本项目 GOP ≈ 1 秒）⇒ 画面冻结最多 1 秒。
     *
     * ★ 为什么只能靠 stats 拿：webrtcbin **没有**任何 RTCP 相关信号
     *   （`gst-inspect-1.0 webrtcbin` 实测：只有 pad-added /
     *     on-negotiation-needed / on-ice-candidate / on-new-transceiver /
     *     on-data-channel / request-aux-sender），
     *   而且板子的 libgstwebrtc 里**没有** `force-key-unit` 字符串
     *   ⇒ 它不会向上游发 GstForceKeyUnit 事件。
     *
     * ★ 字段来源（`WRTC_DUMP_STATS=1` 实测 dump）：
     *     rtp-outbound-stream-stats_<ssrc>:.pli-count / .fir-count
     *     ...gst-rtpsource-stats:.recv-pli-count / .recv-fir-count
     *   取 W3C 那对（外层），它们是 webrtcbin 自己维护的累计计数。*/
    volatile uint32_t u32_pli_total;    /**< 累计收到的 PLI + FIR */
    volatile int32_t  s32_pli_valid;    /**< 1 = 至少读到过一次 */

    /** 1 = 有待处理的关键帧请求（stats 回调置位，喂帧线程消费）*/
    volatile int32_t  s32_need_idr;

    /** 上次真正请求 IDR 的时刻（毫秒），用于节流 */
    volatile uint64_t u64_idr_last_ms;

    volatile uint64_t u64_seen_ms;      /**< 最后一次读到【变化】的时刻 */
    volatile uint64_t u64_rsp_ms;       /**< 最后一次收到回调的时刻 */

    /* ---- 诊断计数 ---- */
    volatile uint64_t u64_req_cnt;      /**< 发起次数 */
    volatile uint64_t u64_rsp_cnt;      /**< 回调到达次数 */
    volatile uint64_t u64_bad_cnt;      /**< 回调到了但字段缺失的次数 */
    volatile uint64_t u64_req_last_ms;  /**< 上次发起时刻（节流用）*/
} wrtc_peer_slot_t;

/**
 * `get-stats` 请求的上下文。
 * ★ 堆分配，由 promise 的 notify（`g_free`）释放 —— **绝不要在回调里 free**，
 *   否则和 notify 构成双重释放。*/
typedef struct
{
    struct wrtc_bridge_t *pst_bridge;
    uint32_t              u32_slot;
} wrtc_stats_ctx_t;

struct wrtc_bridge_t
{
    wrtc_bridge_cfg_t st_cfg;

    /* ★ HTTP 与 TLS 现在是**两个独立对象**，不再是“一个 wrtc_http_t
     *   里面藏着 TLS”。
     *   好处：TLS 上下文归 bridge 持有，`handle_cert` 能直接拿到证书路径，
     *   不用反过来问 HTTP 对象“你的证书在哪”（旧接口
     *   `wrtc_http_get_cert_path()` 就是这种奇怪的问法）。*/
    http_server_t    *pst_http;
    http_tls_t       *pst_tls;

    wrtc_session_t   *apst_sessions[WRTC_MAX_SESSIONS];
    uint32_t          u32_session_count;

    GMainLoop        *pst_loop;
    pthread_t         st_loop_thr;
    int32_t           s32_loop_started;

    pthread_mutex_t   st_lock;
    uint64_t          u64_offers;
    uint32_t          u32_next_id;

    /* ---- 音频统计（跨会话累加）---- */
    uint64_t          u64_audio_tries;      /**< push_audio 被调用次数 */
    uint64_t          u64_audio_packets;    /**< 成功推入的音频包总数 */
    uint64_t          u64_audio_dropped;    /**< 因下游堵塞被丢弃的包数 */
    uint64_t          u64_audio_push_fail;  /**< push_buffer 返回非 OK 的次数 */

    /* ---- 下行参考信号接收方 ----
     * ★ 用原子读写访问（见 wrtc_bridge_set_ref_sink）：
     *   读者是 GStreamer streaming 线程，不能在实时路径上抢锁。*/
    wrtc_ref_cb_t     fn_ref_cb;
    void             *p_ref_user;

    /* ---- 扬声器归属（Phase E）----
     * ★ 0 = 无人持有（下一个会话可以拿）。
     *  非 0 = 持有该扬声器的【会话 id】。
     * ⚠️ 会话结束必须释放，否则后续会话永远拿不到扬声器。*/
    uint32_t          u32_speaker_owner;

    /* ---- 会话看门狗（回收僵尸会话）----
     * ★ 见 wrtc_bridge.h 的 WRTC_SESS_*_GRACE_MS 说明。
     *   没有它，用户刷新一次页面就永久失去扬声器。*/
    pthread_t         st_watchdog_thr;
    volatile int32_t  s32_watchdog_run;
    int32_t           s32_watchdog_started;
    uint64_t          u64_sessions_reaped;  /**< 累计回收会话数（诊断）*/

    /* ---- ★ 对端活性快照（与会话槽位一一对应，问题 #25）----
     * ★ 为什么放在桥上而不是会话里：见 wrtc_peer_slot_t 的说明。
     * ★ 永不释放（随桥一起走完生命周期）—— 这正是回调线程能安全写它的原因。*/
    wrtc_peer_slot_t  ast_peer[WRTC_MAX_SESSIONS];
};

/* ================================================================
 * 模块间内部接口（**不是**对外 API，只在 lib/net/wrtc/ 内使用）
 * ================================================================
 *
 * ★★ 为什么集中在这里而不是各自一个头文件：
 *
 *   拆分后各模块互相调用（session 要用 stats 判活，video 要用 stats 轮询，
 *   routes 要用 session 建会话…）。若每个模块一个头，会出现
 *   `wrtc_session.h → wrtc_stats.h → wrtc_session.h` 的环。
 *
 *   集中在 internal.h 就**结构上不可能有环** —— 所有模块都只依赖
 *   internal.h（和 util），彼此之间没有直接 include。
 *
 * ★ 代价是"一眼看不出某个函数属于哪个模块"，所以下面按模块分组标注。
 *   真要找实现，按函数名前缀 grep 即可（`wrtc_stats_*` → wrtc_stats.c）。
 */

/* ---- wrtc_stats.c：对端活性检测（问题 #25）---- */

/** 发一次 get-stats（非阻塞；由喂帧线程周期调用，内部自带节流）*/
void wrtc_stats_poll(wrtc_session_t *pst_sess);

/**
 * @brief   对端还在不在
 * @return  1 = 还有活动; 0 = 疑似走了
 * @note    ★★ 三条保护保证「宁可漏回收，不误杀」——
 *            详见 `wrtc_stats.c` 里 `wrtc_stats_peer_is_alive()` 的注释。
 */
int32_t wrtc_stats_peer_is_alive(const wrtc_session_t *pst_sess,
                                 uint64_t u64_now);

/**
 * @brief   最后一次观察到对端活动的时刻（**只给日志用**）
 * @return  0 = 无记录（调用方不能拿它做减法）
 */
uint64_t wrtc_stats_peer_seen_ms(const wrtc_session_t *pst_sess);

/**
 * @brief   取出并清除"对端请求关键帧"标志（**喂帧线程调用**）
 *
 * @return  1 = 应该立刻请求一个 IDR；0 = 无请求（或还在节流期内）
 *
 * @par 为什么需要这个机制
 *
 * 浏览器解码时缺参考帧会发 RTCP PLI（或 FIR）要一个 IDR。
 * 板子收到后**必须立刻让编码器插 IDR**，否则只能等自然 GOP 边界
 * （本项目 GOP ≈ 1 秒）⇒ 画面冻结最多 1 秒。
 *
 * @par 为什么绕这么一大圈（stats → 标志 → 喂帧线程）
 *
 * webrtcbin **没有** RTCP 相关信号（`gst-inspect-1.0 webrtcbin` 实测），
 * 板子的 libgstwebrtc 里也**没有** `force-key-unit` 字符串
 * ⇒ 它不会向上游发 GstForceKeyUnit 事件，pad probe 也截不到 RTCP。
 * 唯一可观测的地方就是 `get-stats` 里的 `pli-count` / `fir-count`。
 *
 * 而 stats 回调跑在 **webrtcbin 内部线程**，在那里调编码器会拖慢
 * SRTP 收包；所以只置标志，由喂帧线程在下一轮（33ms @30fps）消费。
 */
int32_t wrtc_stats_take_keyframe_request(wrtc_session_t *pst_sess);

/* ---- wrtc_video.c：视频喂帧线程 ---- */

/**
 * @brief   喂帧线程入口（pthread 签名）
 * @param   p_arg   `wrtc_session_t *`
 *
 * ★ 由 `session_new()` 用 `pthread_create()` 拉起（见 wrtc_bridge.c）。
 * ★ 线程体内**顺带**周期调用 `wrtc_stats_poll()` —— 它本来就跑循环，
 *   加一个节流检查几乎零成本，不必为此另起线程。
 * ★ 退出条件：会话被置 `s32_stop` 后，`stream_queue_get()` 的超时分支
 *   检查标志并 `break`。
 */
void *wrtc_video_feed_thread(void *p_arg);

/**
 * @brief   RTP 出口 pad probe —— 判断有没有"按时钟 pace"（问题 #25 的诊断）
 *
 * @param   pst_pad   rtph26xpay 的 src pad
 * @param   p_info    GstPadProbeInfo
 * @param   p_user    `wrtc_session_t *`
 * @return  GST_PAD_PROBE_OK（永不丢弃 buffer）
 *
 * ★ 只做**观测**：记录每帧实际出网时刻与理论时刻的偏差
 *   （`s64_diag_rtp_lag_ms`），用于判断"卡顿是编码慢还是发送慢"。
 * ★ 不走这里删包 —— WebRTC 的 pacing 交给 webrtcbin/rtpbin，
 *   我们自己删包会破坏 RTCP 统计的一致性。
 */
GstPadProbeReturn wrtc_video_on_rtp_out_buffer(GstPad *pst_pad,
                                               GstPadProbeInfo *p_info,
                                               gpointer p_user);

/* ---- wrtc_bridge.c：GCC 拥塞控制的数据入口 ---- */

/**
 * @brief   ★★ 解析 `RTPTWCCPackets` 上游事件，喂给 GCC
 *
 * @param   pst_pad  探针所在 pad（`pay` 的 src pad）
 * @param   p_info   探针信息（必须是 EVENT_UPSTREAM）
 * @param   p_user   `wrtc_session_t *`
 * @return  `GST_PAD_PROBE_OK`（**永不**吞掉事件）
 *
 * @par 事件从哪来、怎么到达这里
 * @code
 *   rtpsession 解析 transport-cc 反馈（在 webrtcbin 内部）
 *        │ gst_rtp_session_notify_twcc()
 *        ▼
 *   gst_event_new_custom(GST_EVENT_CUSTOM_UPSTREAM, RTPTWCCPackets)
 *   gst_pad_push_event(rtpsession.send_rtp_sink, ev)     ← 向上游推
 *        │ 穿过 rtpfunnel → rtpredenc → clocksync
 *        ▼
 *   webrtcbin.sink_N ── gst_pad_event_default() ──► 转发给 peer
 *        ▼
 *   capsfilter.src（若有）→ pay.src      ★ 探针挂在这里
 *        ▼
 *   pay.sink → appsrc（没人处理，最终被丢弃）
 * @endcode
 *
 * ⚠️ 挂 `EVENT_UPSTREAM` 类型，**不是** `EVENT_DOWNSTREAM`。
 *    挂错方向的话探针永远不触发，而且不会有任何报错。
 *
 * @par 为什么必须在 `pay` 的 src pad 上
 * 事件由 webrtcbin 的 sink pad 转发给它自己的 peer，也就是
 * `capsfilter.src`（没有 capsfilter 时就是 `pay.src`）。
 * 挂在更上游（`pay.sink` / `appsrc`）虽然也能收到，但那时
 * `pay` 的 sink event 处理可能会吞掉自定义事件。
 * `pay.src` 是**两种拓扑都用同一条路径**的位置。
 *
 * @par 只在 `WRTC_CC=1` 时挂
 * 与 pacing 不同：pacing 出问题只是速率不对（画面仍然正常），
 * 而拥塞控制会**改编码码率** ⇒ 画质会变。默认关闭，
 * 待真机弱网验证后再改默认。
 */
GstPadProbeReturn wrtc_video_on_twcc_event(GstPad *pst_pad,
                                           GstPadProbeInfo *p_info,
                                           gpointer p_user);

/**
 * @brief   GCC 估计值变更后，把新码率落地（pacing + 编码器）
 *
 * @param pst_sess  会话
 * @param u32_bps   `wrtc_gcc_get_bitrate()` 的新值
 *
 * @par 为什么必须两边都改
 * 只改 pacing 不改编码器 ⇒ 编码器仍按原码率产出，
 * 多出来的字节只能在队列里堆积 ⇒ **把超速换成了延迟**，
 * 而且延迟会一直涨（appsrc 积压 → 帧变陈旧 → 更卡）。
 * 只有编码器真正少产，带宽才降得下来。
 */
void wrtc_gcc_apply_bitrate(wrtc_session_t *pst_sess, uint32_t u32_bps);


/* ---- wrtc_bridge.c：webrtcbin 内部链路 TWCC 扩展探针（仅诊断）---- */

/**
 * @brief   在 webrtcbin **内部**指定 factory 的 src pad 上挂 TWCC 扩展探针
 *
 * @param   pst_sess     会话（需要 `pst_webrtc` 与 `u32_twcc_ext_id`）
 * @param   factory_name 元素类型名，如 `"rtpredenc"` / `"rtpfunnel"`
 * @param   psz_stage    日志里的层名（如 `"rtpredenc.src"`）
 * @return  实际挂上的探针数；0 = 没找到
 *
 * @par 它回答什么问题
 * 我们在 `rtph264pay` 的 src pad 上已经证明**扩展写进去了**
 * （`[rtp_ext] pkt 1: TWCC ext id 3 PRESENT, seq=20095`）。
 * 但那之后包还要穿过：
 * @code
 *   clocksync → rtpulpfecenc → rtpredenc → rtpfunnel → rtpbin
 * @endcode
 * 其中 `rtpredenc` 会**重建 RTP 头**（源码里有
 * `GST_FIXME_OBJECT ("Ignoring RTP extension")`），
 * `rtpfunnel` 会**自己覆盖写入**一份 TWCC 序号。
 * ⇒ 只要有一环把扩展弄丢，对端就永远不回 transport-cc，
 *   而 `gst-twcc-stats` 恒为 NULL、本地零报错。
 *
 * @par 只看 stats 分不出来
 * `rtp_twcc_manager_parse_fci()` 即使解析失败也只返回**空 GArray**（不返回
 * NULL），所以 `gst-twcc-stats` 缺失等价于「transport-cc RTCP 根本没到」。
 * 要区分"没发出去"和"对端没回"，只能直接看内部包里有没有扩展。
 *
 * ⚠️ **仅诊断**：调用方必须自己判断 `WRTC_DUMP_RTP_EXT` 是否开启。
 *    探针跑在 streaming 线程，每个 stage 最多检查 8 个包。
 */
uint32_t wrtc_diag_probe_internal_ext(wrtc_session_t *pst_sess,
                                      const char *factory_name,
                                      const char *psz_stage);

/* ---- wrtc_bridge.c 里剩下的通用件 ---- */

/**
 * @brief   `create-answer` 的 promise 回调 —— 仅 signal 等待方
 * @param   p_user  `wrtc_wait_t *`
 * @note    ⚠️ 运行在 **webrtcbin 内部线程**，只 signal，不碰会话字段。
 */
void wrtc_gst_promise_done_cb(GstPromise *pst_promise, gpointer p_user);

/**
 * @brief   `set-local-description` 后的 answer 回传回调
 * @param   p_user  `wrtc_answer_ctx_t *`（栈上变量，靠 `wrtc_wait_t` 同步保活）
 */
void wrtc_gst_answer_created_cb(GstPromise *pst_promise, gpointer p_user);

/**
 * @brief   webrtcbin `on-ice-candidate` —— 收集本地 ICE candidate
 * @param   u32_mline   m-line 下标（0 = 第一路）
 *
 * ★ 把 candidate 攒进 `pst_sess->psz_ice_cand[]`，最后拼进 answer 的 SDP。
 * ⚠️ 运行在 **webrtcbin 内部线程** —— 只用会话自己的锁，不要拿 `st_lock`。
 */
void wrtc_gst_ice_candidate_cb(GstElement *pst_webrtc, guint u32_mline,
                               gchar *psz_cand, gpointer p_user);

/**
 * @brief   `ice-gathering-state` 变化通知 —— 等 GATHERING_COMPLETE 再回 answer
 * @note    ⚠️ 运行在 **webrtcbin 内部线程**，只 signal 等待方。
 */
void wrtc_gst_ice_gathering_cb(GObject *pst_obj, GParamSpec *pst_spec,
                               gpointer p_user);

/**
 * @brief   `notify::connection-state` —— 记 CONNECTED 时刻（活性判据的保护①）
 *
 * ★★ 记 `u64_conn_ok_ms` 是**必须**的：
 *   刚 CONNECTED 时对端还没发第一个 RR，stats 里 `u64_seen_ms` 仍是 0。
 *   不记这个时刻，`wrtc_stats_peer_is_alive()` 会把"刚连上"误判成"僵尸"。
 *
 * ⚠️⚠️ 运行在 **webrtcbin 内部线程**。
 *   本回调**只写会话字段、不调 GStreamer**，所以不违反"锁内不做 GStreamer"；
 *   但若将来要在这里做别的事，先想清楚锁顺序（这里已持 `st_lock`）。
 */
void wrtc_gst_conn_state_cb(GObject *pst_obj, GParamSpec *pst_spec,
                            gpointer p_user);

/**
 * @brief   `GstWebRTCConnectionState` → 可读名字（日志用）
 * @return  静态字符串，**不要 free**
 */
const char *wrtc_gst_conn_state_name(int32_t s32_state);

/**
 * @brief   `on-negotiation-needed` —— 我们有 sendonly 视频，
 *          理论上不该触发（offer 由浏览器发起）；触发说明配置异常
 */
void wrtc_gst_negotiation_needed_cb(GstElement *pst_webrtc, gpointer p_user);

/* ---- wrtc_audio.c（仍在 wrtc_bridge.c 里，逐步迁出）---- */

/**
 * @brief   建下行音频解码链：webrtcbin(src pad) → depay → decode → appsink
 * @return  0 = 建好并持有 speaker; 非 0 = 未建（**降级为"只发不收"**）
 *
 * ★★ 降级是**设计内的正常路径**，不报错、不打 E 级日志 ——
 *   正因为如此，它才容易被忽略：
 *   speaker 被僵尸会话占着时，新会话会**静默失去麦克风**
 *   （表现为"能看不能听"，日志里一片正常）。
 *   ⇒ 这就是 `handle_offer` 必须先 `wrtc_session_reap_zombies()` 的原因。
 */
int32_t wrtc_audio_build_speaker(wrtc_bridge_t *pst_bridge,
                                 wrtc_session_t *pst_sess);

/**
 * @brief   webrtcbin 的 `pad-added` —— 远端轨道到达（下行音频的入口）
 *
 * ⚠️ 在 **GMainLoop 线程**里触发，不是 HTTP 线程。
 * ⚠️ caps 可能为 NULL（某些版本 pad-added 时还没协商好），
 *   必须退回 `gst_pad_query_caps()` 看模板 caps 判断类型，
 *   只看 `gst_pad_get_current_caps()` 会漏判。
 */
void wrtc_audio_on_pad_added(GstElement *pst_webrtc, GstPad *pst_pad,
                             gpointer p_user);

/* ---- wrtc_session.c：会话创建 / 释放 / 僵尸回收（见该文件头部详解）---- */

/**
 * @brief   建一个会话：pipeline + webrtcbin + appsrc，并起喂帧线程
 * @param   u32_id  会话号（由 `u32_next_id++` 提供，仅用于日志/调试）
 * @return  会话指针；NULL = 失败（调用方须回 500）
 */
/**
 * @brief   建一个会话（管道 + 喂帧线程）
 *
 * @param   pst_bridge        桥
 * @param   u32_id            会话 id
 * @param   u32_twcc_ext_id   ★ TWO 头扩展 id，**必须从 offer 的 extmap 读出来**
 *
 * @par 为什么 ext id 不再写死 3
 * RFC 8285 规定 answer 必须沿用 offer 里**同一个 URI 的 id**。
 * 写死 3 时 Chrome 能跑（它宽容，按 answer 的 id 来），
 * 但 Firefox 会直接中止：
 * @code
 *   Answer changed id for extmap attribute at level 1
 *   (...transport-wide-cc-extensions-01) from 7 to 3.
 * @endcode
 * ⇒ 由 `wrtc_negotiate()` 用 `wrtc_sdp_find_extmap_id()` 从 offer 里读，
 *   再传进来。
 *
 * ⚠️ 传 **0** 表示「offer 里没有 TWCC 扩展」⇒ 本会话不建 hdrext、
 *    不向 transceiver 注入 extmap。这是 RFC 下的正确行为：
 *    对方不支持就不要在 answer 里凭空声明。
 */
wrtc_session_t *wrtc_session_new(wrtc_bridge_t *pst_bridge, uint32_t u32_id,
                                 uint32_t u32_twcc_ext_id);

/**
 * @brief   释放单个会话（停 pipeline、join 线程、归还 speaker）
 *
 * ⚠️⚠️ **绝不可持 `st_lock` 调用**：
 *   `gst_element_set_state(NULL)` 会同步等待 pipeline 内所有线程退出，
 *   而其中 `wrtc_gst_conn_state_cb` 要拿 `st_lock` ⇒ 死锁。
 *   正确姿势见 `wrtc_session_drop()`。
 */
void wrtc_session_free(wrtc_session_t *pst_sess);

/**
 * @brief   从槽位摘除并释放一个会话（锁内摘除 → 放锁 → 释放）
 * @param   u32_slot  槽位下标（< `WRTC_MAX_SESSIONS`）
 *
 * ★ 这是**唯一**的会话销毁入口 —— 所有释放路径都收敛到这里，
 *   保证"先摘除后释放"的顺序不会被某条路径漏掉。
 */
void wrtc_session_drop(wrtc_bridge_t *pst_bridge, uint32_t u32_slot);

/**
 * @brief   回收僵尸会话（对端走了 / 超绝对上限）
 * @param   b_force  1 = 不看活性直接回收（用于 offer 前的"先回收再看门"）
 * @return  实际回收的个数
 *
 * ★★ `wrtc_routes_offer()` 里**必须在 `wrtc_session_new()` 之前**调用：
 *    僵尸会话仍占着 speaker，先建新会话会让 `wrtc_audio_build_speaker()`
 *    静默降级为「只发不收」。
 */
uint32_t wrtc_session_reap_zombies(wrtc_bridge_t *pst_bridge, int32_t b_force);

/* ---- wrtc_routes.c：HTTP 路由处理 ---- */

/**
 * @brief   ★★ 纯协商：吃一个 offer SDP，吐一个 answer SDP
 *
 * @param pst_bridge       桥（读 stream_queue 与编码格式）
 * @param psz_offer        对端 offer 的 **SDP 原文**（不是 JSON）
 * @param u32_offer_len    offer 长度（仅日志用）
 * @param psz_answer_out   出参：answer 的 **SDP 原文**（**不做 JSON 转义**）
 * @param u32_answer_cap   出参容量（必须 >= `WRTC_SDP_MAX`）
 * @param ps32_status      出参：失败时建议的状态码（400/500/503）
 * @param ppsz_err         出参：失败原因（静态字符串）
 *
 * @return 0 = 成功；-1 = 失败（看 `*ps32_status`）
 *
 * @par ★★ 为什么它必须独立于传输层
 *
 * 信令有**两条路**：
 *   · 局域网：浏览器 HTTP `POST /api/offer`（板子是 **server**）
 *   · 公网  ：WebSocket 转发（板子是 **client**，见 `wrtc_ws.c`）
 *
 * 两条路的**协商过程完全一样**，只有"消息怎么来、怎么回"不同。
 * 共用这一个函数 ⇒ 只会有**一份**协商代码，
 * 修 bug 一定同时修好两条路（否则"局域网好的、公网坏的"这种
 * 只在特定入口复现的问题会非常难查）。
 *
 * ⚠️ 本函数**不碰 HTTP 也不碰 JSON** —— 解析/封装是调用方的事。
 *
 * ⚠️ 成功时会**新建一个会话**并启动喂帧线程；
 *    失败时保证会话与槽位都被回收（见函数的 on_fail）。
 */
int32_t wrtc_negotiate(wrtc_bridge_t *pst_bridge,
                       const char *psz_offer, uint32_t u32_offer_len,
                       char *psz_answer_out, uint32_t u32_answer_cap,
                       int32_t *ps32_status, const char **ppsz_err);

/**
 * @brief   `POST /api/offer` —— 局域网信令入口
 * @return  0 = 已处理（含错误响应）; -1 会让 http_server 落到 404
 *
 * ★★ 所有错误分支必须 `return 0` 并自己设好状态码
 *   （400/500/503），否则会变成误导性的 404。
 */
int32_t wrtc_routes_offer(void *p_user, const http_req_t *pst_req,
                          http_resp_t *pst_resp);

/**
 * @brief   `GET /srv.crt` —— 回自签证书原文（供手机下载安装）
 * @return  0 = 已处理
 */
int32_t wrtc_routes_cert(void *p_user, const http_req_t *pst_req,
                         http_resp_t *pst_resp);

#ifdef __cplusplus
}
#endif

#endif /* WRTC_INTERNAL_H_ */
