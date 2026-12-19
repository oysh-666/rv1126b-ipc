/**
 * @file    wrtc_bridge.h
 * @brief   GStreamer webrtcbin 桥接（WebRTC 会话 + 信令）
 * @author  oysh
 * @date    2026-10-09
 *
 * ================================================================
 * 职责
 * ================================================================
 *
 *  把"现有的 MPP 编码器产出的 H.264 帧"通过 GStreamer webrtcbin
 *  推给浏览器，并处理信令（offer → answer）。
 *
 * ================================================================
 * ★★ 关键设计：不接管采集/编码
 * ================================================================
 *
 *      ✅ 我们的 MPP 编码器 → appsrc → GStreamer
 *      ❌ v4l2src → GStreamer 编码
 *
 *  ⚠️ 理由（归档前已确认）：`v4l2src` **不会初始化 RKAIQ** ⇒
 *     ISP 3A 不跑 ⇒ 画面劣化甚至全黑。
 *
 *  ★ 同理，appsrc 的 caps 必须是 `stream-format=byte-stream,
 *    alignment=au` —— 我们的 `video_encoder.c` 已按 **AU 边界**切帧，
 *    正好对上；写成 `nal` 会解不出画面。
 *
 * ================================================================
 * ★★ 关键设计：非 trickle ICE（避免额外的 candidate 通道）
 * ================================================================
 *
 *  trickle ICE 需要把设备侧的 candidate **边收集边**发给浏览器，
 *  那就要多一条通道（WebSocket 或轮询端点）—— 复杂度显著上升。
 *
 *  ⇒ 本实现用**非 trickle**：
 *      ① set-remote-description(offer)   ← 浏览器已把它的 candidate 放进 offer
 *      ② create-answer
 *      ③ set-local-description(answer)
 *      ④ 等 `ice-gathering-state` == COMPLETE
 *      ⑤ 读 `local-description` 属性 → 此时已含我们全部 candidate
 *      ⑥ 把这份完整 SDP 返回给浏览器
 *
 *  ★ 代价：answer 返回前要等 ICE 收集完成（局域网只有 host candidate，
 *        通常几十毫秒）。用超时保护（见 WRTC_GATHER_TIMEOUT_MS）。
 *
 *  ⚠️ 前提：浏览器侧也要非 trickle（等 ICE complete 再 POST offer）。
 *     归档的 index.html 正是这么做的 —— 日志有
 *     "ICE 收集结束（state=complete）→ 发送 offer（7560 字节，含 candidate）"。
 *
 * ================================================================
 * ★★ 用 GObject 信号而不是 C API（因为 C API 不存在）
 * ================================================================
 *
 *  ⚠️ 实测（2026-10-09）：`gst_webrtc_bin_*` 函数
 *     **既不在 libgstwebrtc-1.0.so，也不在插件 libgstwebrtc.so**，
 *     且头文件里没有 `webrtcbin.h`。
 *
 *  ⇒ 全部改用 GObject 动态接口（`g_signal_emit_by_name` /
 *    `g_object_get`），只需 `gst/webrtc/webrtc.h`（伞头文件，含
 *    各种类型的声明）+ GstWebRTCSessionDescription（已导出符号）。
 *
 *      create-answer            → g_signal_emit_by_name(webrtc, "create-answer", ...)
 *      set-local-description    → 同上
 *      set-remote-description   → 同上
 *      读 SDP                   → g_object_get(webrtc, "local-description", ...)
 *
 * ================================================================
 * 线程模型
 * ================================================================
 *
 *   HTTP 连接线程 ──→ 信令（create-answer 等）；等 promise 用条件变量+超时
 *   GMainLoop 线程 ──→ 处理 promise 与信号（用**全局默认 context**，
 *                      这样任意线程创建的 promise 都会在这里被 resolve）
 *   帧喂入线程(每会话一个) ──→ stream_queue_get → appsrc push
 *
 *  ⚠️ 帧喂入线程用**自己独立的序列号**，与 RTSP 消费者互不干扰
 *     （stream_queue 是"广播语义 + 各自进度"，见其文件的说明）。
 */

#ifndef WRTC_BRIDGE_H_
#define WRTC_BRIDGE_H_

#include <stdint.h>

#include "lib/media/stream/stream_queue.h"

/* ★★ 扬声器下行改成"推给常驻播放模块"之后，bridge 需要用它的类型。
 * ⚠️ 依赖方向：wrtc_bridge → audio_playback（单向）。
 *    speaker.h **不**反过来包含本头文件，无循环包含。*/
#include "lib/media/audio/speaker.h"
#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 常量 ============================ */

/** 同时支持的浏览器会话数。
 *  ★ 每个会话 = 一条独立 GStreamer 管道（appsrc+pay+webrtcbin）+ 一个喂帧线程。
 *  ⚠️ 取小值：4×Cortex-A7 上每会话的 GStreamer 开销不可忽略。*/
#define WRTC_MAX_SESSIONS       (4u)

/** ICE 收集等待上限（毫秒）。
 *  ★ 超时后**仍然返回**（把当前 SDP 给浏览器）—— 有 host candidate
 *    通常就够局域网连通；比"卡住不返回"好得多。*/
#define WRTC_GATHER_TIMEOUT_MS  (3000)

/* --------------------- 会话回收（看门狗）---------------------
 *
 * ★★ 为什么必须有这一块（血的教训）：
 *    会话是**只增不减**的 —— 每来一个 offer 就占一个槽位，
 *    还顺带占着**扬声器**（u32_speaker_owner）。
 *    而现实中会话"消失"的方式十有八九是**静默的**：
 *      · 浏览器刷新 / 切后台 → 旧 PeerConnection 被 GC，不发任何通知
 *      · 手机锁屏、WiFi 掉线 → ICE 断开，但我们的 HTTP 早返回了
 *      · 客户端崩了
 *    ⇒ 没有回收，"会话 1" 会永远占着扬声器，
 *      用户刷新一次页面后**再也听不到声音** ——
 *      而且日志里只有一句"扬声器已被会话 1 占用"，看起来像正常保护。
 *
 * ★ 判据用 webrtcbin 的 `connection-state`（DTLS/ICE 综合状态）：
 *    CONNECTED(2) 之前一直在 NEW/CONNECTING —— 说明对方根本没连上。
 *    所以"迟迟没到 CONNECTED"和"连上后又掉了"是两个独立条件。
 */

/** 从未连上 CONNECTED 的容忍时长（毫秒）。
 *  ★★ 必须**明显大于** handle_offer 的处理耗时（含 ICE 收集 3s 超时），
 *     否则可能在看门狗里把一个正在协商中的会话回收掉（use-after-free）。
 *  ⚠️ 也要留够"用户在读页面/授权麦克风"的时间 ——
 *     iOS 的 getUserMedia 授权弹窗可能挂很久。*/
#define WRTC_SESS_START_GRACE_MS    (45000u)

/** 连上过之后再掉线的容忍时长（毫秒）。
 *  ★ 比启动容忍短得多：已经连上过说明对方是活的，
 *    断开就是真的走了。但别设 0 —— 移动网络抖动会瞬断瞬连。*/
#define WRTC_SESS_LOST_GRACE_MS     (10000u)

/** "抢占式"判死的容忍时长（毫秒）—— 新会话到来、要腾扬声器时用。
 *
 * ★★ 为什么不能像看门狗那样等 45s：
 *    旧会话不释放的话，**扬声器归属**就一直在它手里，
 *    新会话 `session_build_speaker` 会直接返回 -2（"只发不收"）。
 *    用户"刷新页面后立刻重新点开始"是最常见的操作，不能让他等 45s。
 *
 * ★ 为什么现在比 alsasink 时代略宽松也没关系：
 *    那时旧会话的 alsasink 会**独占 ALSA 设备**，新会话连
 *    管道 `set_state(PLAYING)` 都会失败（offer 直接 404）。
 *    现在设备归 audio_playback 全局独占，旧会话最多只是占着归属，
 *    后果轻得多 —— 但该腾还得腾，所以容忍值保持不变。
 *
 * ★★ 为什么也不能是 0（"从未连上就直接判死"）：
 *    "从未连上"包含了 **DTLS 正在握手** 这个完全正常的状态。
 *    局域网里握手是毫秒级，所以 8s 足够区分"在握手"和"连不上"。
 *    ⚠️ 如果两个浏览器**同时**打开，第 2 个不会误杀第 1 个 ——
 *       因为 b_active 保护会先挡住（对方还在 handle_offer 里）。*/
#define WRTC_SESS_HANDOFF_GRACE_MS  (8000u)

/** 看门狗扫描周期（毫秒）*/
#define WRTC_WATCHDOG_PERIOD_MS     (2000u)

/** 一次 promise 等待的超时（毫秒）—— 防止 GStreamer 异常时不返回 */
#define WRTC_PROMISE_TIMEOUT_MS (3000)

/** 单个 answer SDP 缓冲上限 */
#define WRTC_SDP_MAX            (16384u)

/* ---------------------------- 音频 ---------------------------- */

/** 音频采样率默认值（Hz）。
 *  ★ 必须与 `AUDIO_OPUS_SAMPLE_RATE` 一致，否则 Opus 包会被
 *    rtpopuspay/浏览器解成变调的噪声。
 *  ⚠️ 这里是 bridge 层的"默认值"，真正生效的是
 *    `wrtc_bridge_cfg_t.u32_audio_rate`（由调用方从编码器模块填入），
 *    bridge 只做一致性校验并告警。*/
#define WRTC_AUDIO_RATE_DEFAULT     (16000u)

/** 音频声道数默认值（固定单声道：IPC 只有一个麦克风）*/
#define WRTC_AUDIO_CHANNELS_DEFAULT (1u)

/** Opus 的 RTP 时钟固定为 48 kHz（RFC 7587）。
 *  ★ 与采样率【无关】：16kHz 采样率的 Opus，RTP 时间戳仍按 48kHz 计。
 *    20ms 一帧 ⇒ 时间戳增量 = 48000 × 0.02 = **960**。*/
#define WRTC_AUDIO_RTP_CLOCK        (48000u)

/** 音频 appsrc 的 max-bytes。
 *  ★ 比视频小得多是合理的：一个 20ms 的 Opus 包只有几十字节，
 *    128KB ≈ 1600 帧 ≈ 32 秒，正常绝不会触及。
 *  ★★ 真正的用途是配合 `block=FALSE`：一旦下游（网络）停住，
 *     appsrc 直接丢旧数据，**绝不反压到音频采集线程**
 *     （反压会让 ALSA 缓冲溢出 → 录音爆音）。*/
#define WRTC_APPSRC_AUDIO_MAX_BYTES (128u * 1024u)

/** 音频包最大字节数（单个 Opus 包上限，超出的直接丢弃）*/
#define WRTC_AUDIO_PACKET_MAX       (1500u)

/* ---------------------- 扬声器下行（Phase E）---------------------- */

/* ---------------------- 扬声器下行（Phase E）---------------------- */

/** 扬声器播放的缓冲/周期参考值（微秒）。
 *
 * ⚠️ 这两个值**已经不在这里生效**了：下行改走 `audio_playback` 模块后，
 *    ALSA 的 period/buffer 由 `AUDIO_SPEAKER_PERIOD_SAMPLES` /
 *    `AUDIO_SPEAKER_BUFFER_SAMPLES` 决定（20ms / 80ms，与采集对称）。
 *
 * ★ 保留它们是为了留下**"为什么必须用小块"**这条结论，它是踩出来的：
 *    alsasink（旧方案）的**默认 buffer-time 是 200ms**，
 *    这对两个目标都是灾难：
 *      ① 对讲延迟：对方说完到板子出声要等 200ms+，像打电话走卫星；
 *      ② AEC：延迟越长，自适应滤波器要覆盖的跨度越大，
 *        DSP 代价随之后数增长（超过滤波器长度就**直接完全失效**）。
 *    ⇒ 新方案里同样是小块（20ms 周期），这条经验依然适用。*/
#define WRTC_SPEAKER_BUFFER_US      (60000)

/** 扬声器播放的目标块长（微秒）—— 现已由 audio_playback 决定（20ms）*/
#define WRTC_SPEAKER_LATENCY_US     (20000)

/** 下行参考信号回调 —— PCM 即将被播放前的钩子
 *
 * @param p_user     注册时的用户指针
 * @param pi16_pcm   16kHz 单声道 S16 PCM（★ 固定格式，见下）
 * @param u32_samples 样本数（受 GStreamer 块大小影响，不恒定）
 *
 * @note  ★★ 回调在 **GStreamer streaming 线程**里执行：
 *            必须**尽快返回、绝不阻塞、绝不分配大内存**。
 *            阻塞它会直接造成下行音频断续。
 *
 *        ★ 格式固定为 16kHz 单声道 S16：bridge 内部用 capsfilter
 *          强制了它（而不是依赖协商结果），
 *          因为参考信号的格式必须与麦克风完全一致，不能碰运气。
 *
 *        ★ 为什么做成“通用回调”而不是直接跟 AEC 对接：
 *          bridge 层不应该知道“回声消除”这件事。
 *          它只负责“这里有即将播放的 PCM”，谁用、怎么用由上层决定
 *          （AEC 参考、电平表、录音、调试探针……都能接）。
 *          这样 net 层对 media 层零依赖，也更好测。*/
typedef void (*wrtc_ref_cb_t)(void *p_user, const int16_t *pi16_pcm,
                              uint32_t u32_samples);

/** 扬声器音量默认值（百分比 0~100）。
 *  ★ 这是 GStreamer `volume` 元素的**软件增益**，与 ALSA codec 的
 *    DAC/SPK 硬件增益是两回事（后者出厂已调好）。
 *  ★ 默认 100 = 不衰减。软件衰减会损失动态范围，
 *    若要调小音量，优先调 ALSA mixer 而不是这里。
 *  ⚠️ 24 小时开着的监控设备如果默认就把扬声器开到最大，
 *    半夜有人对讲会非常刺耳 —— 产品化时应该做成"按需推送、
 *    收到请求才出声"，而不是一直开着 sink。*/
/** 扬声器软件增益默认值（百分比）。
 * ⚠️ 也已移到 audio_playback（`AUDIO_SPEAKER_VOLUME_DEFAULT`）。
 *    这里保留常量是为了兼容旧引用，新代码请用 playback 那份。*/
#define WRTC_SPEAKER_VOLUME_DEFAULT (100u)

/* ============================ 类型 ============================ */

typedef struct wrtc_bridge_t wrtc_bridge_t;

typedef struct
{
    uint16_t         u16_http_port;     /**< 信令 HTTP 端口 */
    const char      *psz_static_dir;    /**< 网页目录（可空） */
    stream_queue_t  *pst_stream_queue;  /**< 取帧来源（子编码通道的队列）*/
    uint32_t         u32_width;         /**< 编码宽（仅日志用）*/
    uint32_t         u32_height;        /**< 编码高 */
    uint32_t         u32_fps;           /**< 帧率 */
    int32_t          s32_is_h265;       /**< 0=H.264, 1=H.265 */

    /** ★★ 编码通道的**标称码率**（bps）—— pacing 的目标
     *
     * @par 为什么必须由调用方填
     * 发送整形（pacing）需要一个"每秒允许发多少字节"的目标。
     * 这个值**必须等于编码器实际产出的码率**，否则：
     *   · 目标 < 实际 ⇒ 每帧欠账 ⇒ 延迟持续累积（实测 413 帧累积 7 秒）
     *   · 目标 > 实际 ⇒ 整形形同虚设（永远不会进入限速区）
     *
     * @par 为什么不让调用方/运维手配环境变量
     * 踩过：手配 `WRTC_PACE_BPS=1200000`，而子编码通道实际跑
     * `--sub-encode` 的 2048k ⇒ 目标只有实际的 59%
     * ⇒ `rtp_lag` 从 -805ms 一路涨到 -2295ms。
     * 手配一个"必须与其他配置严格一致"的值，迟早会配错。
     * ⇒ 由调用方从**同一个配置项**（`u32_sub_bitrate_kbps`）填，
     *   单一真相源，不可能不一致。
     *
     * ★ 0 = 不知道码率 ⇒ 不启用 pacing（退化为直通，行为与改造前一致）。
     *
     * ★ 排障时仍可用环境变量 `WRTC_PACE_BPS` **覆盖**本值
     *   （见 `wrtc_session_new`），但那只是实验手段。*/
    uint32_t         u32_nominal_bps;

    /* ---- 音频（Phase D）----
     * ★ 传 0 表示"用 WRTC_*_DEFAULT"。
     *   建议调用方从音频编码器模块填真实值（单一真相源），
     *   bridge 会校验并在不一致时告警 —— 采样率写错的表现是
     *   "能连上但声音变调/全是噪声"，很难定位。*/
    uint32_t         u32_audio_rate;    /**< 音频采样率（0=16000）*/
    uint32_t         u32_audio_channels;/**< 声道数（0=1）*/

    /** 是否启用音频分支。
     *  ★ 0 = 完全不建音频元素（纯视频监控）；
     *    1 = 建音频分支，但**只有 offer 里含 audio m-line 时才会用**。*/
    int32_t          b_audio_enable;

    /* ---- HTTPS（信令服务）----
     * ★★ 浏览器把 `getUserMedia()`（麦克风）**只在安全上下文里提供**：
     *      https://<IP>:8000   ✅  navigator.mediaDevices 存在
     *      http://<IP>:8000    ❌  navigator.mediaDevices 是 undefined
     *      http://localhost    ✅  特例（流量不出本机）
     *    ⇒ 手机（尤其 iPhone，走不了 adb reverse）要开麦就必须走 https。
     *    详见 wrtc_tls.h 的文件头。
     *
     * ⚠️ 默认关：开了之后必须用 https:// 访问，自签证书会让桌面浏览器
     *    跳一次警告 —— 桌面调试用 http 更顺手。*/
    int32_t          b_tls_enable;

    /** 证书目录（自签证书自动生成在这里）。
     *  ★ 必须放在**可写且重启保留**的目录（/userdata），
     *    不能放 /tmp —— 否则每次重启都重新生成，
     *    手机里装过的旧证书就对不上了。*/
    const char      *psz_tls_dir;

    /** 证书的 SAN 标识（IP 或域名）。
     *  ★★ 必须与浏览器里输入的地址**完全一致**，
     *     否则 iOS Safari 直接拒绝（连警告都不给）。
     *  ★ 现代浏览器完全不看 CN，只认 SAN。*/
    const char      *psz_tls_san;

    /* ---- 扬声器下行（浏览器麦克风 → 板子扬声器，Phase E）----
     * ★ 与 b_audio_enable 独立：可以"只听不说"（监控常看）
     *   或"只说只听"（对讲）。
     *
     * ⚠️ 开启后板子扬声器会出声 —— 这是**物理世界的影响**，
     *    调试时不要把音量开大、不要在安静环境突然启动。*/
    int32_t          b_speaker_enable;

    /** ★★ 常驻播放模块句柄（由 pipeline 在**打开采集之前**创建好）。
     *
     * ★★ 为什么必须由外部传进来，而不是 bridge 自己建：
     *    播放设备必须在**启动阶段**就打开并保持 RUNNING，
     *    否则 SAI 会被先配成 RX-only，之后的播放就永远打不开
     *    （现象：一开扬声器，麦克风采集立刻停摆）。
     *    详见 speaker.h 的文件头。
     *
     * ★ bridge 只负责"把解出来的 PCM 推给它"，**不碰 ALSA**。
     *   会话之间也不再抢设备 —— 设备归播放模块全局独占。
     *
     * ⚠️ 为 NULL 时下行链**不建**（降级为"只发不收"），
     *    并在日志里说明原因。*/
    audio_speaker_t *pst_speaker;

    /* ---- ★★ ICE server（公网访问必需，2026-11-01）----
     *
     * @par 为什么局域网时不需要、出了局域网就必须要
     *
     * 同网段时双方各自通告 `host` candidate（自己的内网 IP）就能直连。
     * 一旦浏览器在另一个网段/移动数据，板子通告的 `192.168.x.x`
     * **浏览器路由不到** ⇒ 必须借助 NAT 穿透：
     *
     *   · **STUN** ⇒ 拿到 `srflx` candidate（"我在公网看起来是什么地址"）
     *   · **TURN** ⇒ 拿到 `relay` candidate（真打不通时由服务器中继）
     *
     * @par 格式（GStreamer 要求）
     *   `stun://host:port`            例如 `stun://stun.miwifi.com:3478`
     *   `turn://user:pass@host:port`  密码里含 `:`/`@` 需 URL 转义
     *   `turns://...`                 TURN over TLS
     *
     * ★ 为了方便，本模块允许省略 scheme：传 `host:port` 会自动补 `stun://`
     *   （TURN 必须显式写 scheme —— 它需要用户名密码，不可猜）。
     *
     * @par ★★ 板子没有 DNS（实测 `/etc/resolv.conf` 不存在）
     *   ⇒ 这里填**域名会解析失败**，且失败方式是"静默地没有 srflx
     *     candidate"，看起来像"配了没生效"。
     *     启动时 `wrtc_ice_check_cfg()` 会检测并告警。
     *     ⇒ 短期请填 **IP**，或先修好板子的 DNS。*/
    const char      *psz_stun_server;

    /** TURN 服务器（可选）。
     *  ⚠️ 密码会出现在 SDP 之外的 URL 里，日志一律**脱敏**后才打印。*/
    const char      *psz_turn_server;

    /** 是否**强制**只走 TURN 中继（`ice-transport-policy = relay`）。
     *
     * ★ 这个开关的最大价值是**可验证性**：
     *   设为 1 时，所有 `host`/`srflx` candidate 都被排除，媒体**只能**
     *   经 TURN 转发。若能正常出画面 ⇒ **TURN 链路确实通了**。
     *   否则"能连上"可能只是走了局域网 host candidate，
     *   上公网才发现 TURN 是坏的。
     *
     * ⚠️⚠️ 设为 1 但没配 `psz_turn_server` ⇒ 必然连不上（一个 candidate
     *    都产生不出来）。`wrtc_ice_configure()` 会拒绝这种组合并回退，
     *    而不是让你对着"永远连不上"排查。*/
    int32_t          b_ice_relay_only;

    /** ★★ 请求关键帧（IDR）的回调 —— 可选
     *
     * @par 何时被调用
     * 浏览器通过 RTCP **PLI / FIR** 请求关键帧时（本模块从 `get-stats`
     * 的 `pli-count` / `fir-count` 变化中检测）。
     *
     * @par 为什么必须由调用方提供
     * 本模块只负责 WebRTC，**不拥有编码器**（编码器属于 media pipeline，
     * 主/子通道共用）。所以这里只发"请求"，实际怎么插 IDR 由上层决定。
     *
     * @par 建议的实现
     * 指向**子通道**编码器（`enc_worker_request_idr()`）而不是主通道 ——
     * WebRTC 走的是子编码，改子通道不会影响录像画质。
     *
     * @par ⚠️ 线程
     * 回调在**喂帧线程**里执行（不在 webrtcbin 内部线程），
     * 但**仍不应阻塞**：喂帧线程一停，视频就断了。
     * `video_encoder_request_idr()` 是"设标志"式实现，符合要求。
     *
     * @par ⚠️ 节流
     * 弱网下浏览器会反复发 PLI。本模块已内置节流
     * （最快每 `WRTC_IDR_MIN_GAP_MS` = 500ms 一次），
     * 期间多次请求会合并成一次 —— 因为频繁插 IDR 会形成
     * "IDR 更大 → 更易丢 → 又要 IDR"的恶性循环。*/
    void           (*pfn_keyframe_request)(void *p_user);

    /** 传给 `pfn_keyframe_request` 的上下文（不转移所有权）*/
    void            *p_keyframe_user;

    /* ---- ★★ 拥塞控制 → 编码器码率（`WRTC_CC=1` 时才用）---- */

    /** 设置编码器目标码率的回调 —— 可选
     *
     * @param p_user   下面那个上下文
     * @param u32_bps  新的目标码率（bit/s，已做 10% 变化节流）
     *
     * @par 为什么这个回调是"整条拥塞控制链的价值所在"
     * GCC 算出"网络只能承受 1 Mbps"，但编码器还在产 2 Mbps。
     * 此时**唯一**能真正降低发送量的手段就是让编码器少产 ——
     * 只调 pacing 只会把超出的字节攒在队列里，
     * 表现是「延迟持续上升」而不是「码率下降」。
     *
     * @par 什么时候会被调用
     * `rtpsession` 解析出 TWCC 反馈 → 逐包喂给 `wrtc_gcc_on_packets()`
     * → 目标码率变化 > 10% 时调用一次。
     * 正常网络下约每 100~200ms 一次；稳定后基本不触发。
     *
     * @par ⚠️ 线程
     * 在 **streaming 线程**（`rtph264pay` 的 src pad 探针）里执行。
     * ⇒ 实现必须**不阻塞**。若 VENC 的 `SetChnAttr` 会等待编码器
     *   线程（Rockchip MPI 通常会），应改成"设标志 + 编码线程轮询"，
     *   否则会卡住整个 RTP 发送链，画面立刻停。
     *
     * @par ⚠️ 不提供时的行为
     * 只改 pacing 目标，不动编码器 —— 会在日志里打
     * `CC -> N bps (no encoder callback)`，明确说明闭环未合上。*/
    void           (*pfn_set_encode_bps)(void *p_user, uint32_t u32_bps);

    /** 传给 `pfn_set_encode_bps` 的上下文（不转移所有权）*/
    void            *p_encode_bps_user;
} wrtc_bridge_cfg_t;

/* ============================ 接口 ============================ */

/**
 * @brief   创建桥接（不启动）
 * @return  NULL: 失败
 * @note    ★ 内部会 `gst_init()`（幂等）。
 */
wrtc_bridge_t *wrtc_bridge_create(const wrtc_bridge_cfg_t *pst_cfg);

/**
 * @brief   启动（起 GMainLoop 线程 + HTTP 监听）
 * @return  0: 成功; 非 0: 失败
 * @note    ★ 容错策略同归档前：**失败只告警，不致命** ——
 *            WebRTC 是额外能力，推流与录像是核心职责（调用方决定）。
 */
int32_t wrtc_bridge_start(wrtc_bridge_t *pst_bridge);

/** 停止（先停 HTTP，再停所有会话，最后停主循环）*/
int32_t wrtc_bridge_stop(wrtc_bridge_t *pst_bridge);

/** 销毁（会先 stop）*/
void wrtc_bridge_destroy(wrtc_bridge_t *pst_bridge);

/** 诊断：当前活跃会话数 */
uint32_t wrtc_bridge_get_session_count(const wrtc_bridge_t *pst_bridge);

/** 诊断：累计收到的 offer 数 */
uint64_t wrtc_bridge_get_offer_count(const wrtc_bridge_t *pst_bridge);

/* ============================ 音频（Phase D）============================ */

/**
 * @brief   把一个【已编码的 Opus 包】推给所有活跃会话
 *
 * @param   pst_bridge  桥接
 * @param   pu8_packet  Opus 包（不含任何 RTP/传输头）—— 直接来自
 *                      `audio_opus_encode()` 的输出
 * @param   u32_len     包长（字节）
 * @param   u64_pts_us  采集时刻（微秒，与视频同源的单调时钟最好）
 *
 * @return  >=0: 成功推入的会话数; 负数: 参数错误
 *
 * @note    ★★ **线程安全**：本函数由音频采集线程直接调用。
 *            内部加锁遍历会话，并给每个音频 appsrc 设了
 *            `block=FALSE` —— 即使某会话下游堵住，也只是丢它的包，
 *            **不会反压采集线程**（反压 = ALSA 溢出 = 录音爆音）。
 *
 *          ★ 设计上音频【编码一次、扇出 N 份】：
 *            Opus 编码是全局的（只有一个麦克风），
 *            每个会话只负责自己那份 RTP 打包（PT/SSRC 各不相同）。
 *
 *          ⚠️ 静音时 Opus 仍会产包（DTX 关闭）—— 不要因为
 *            "包很小"就跳过，否则接收端抖动缓冲会饿死。
 *
 *          ⚠️ 无会话 / 会话 offer 不含 audio 时返回 0，**不是错误**。
 */
int32_t wrtc_bridge_push_audio(wrtc_bridge_t *pst_bridge,
                               const uint8_t *pu8_packet,
                               uint32_t       u32_len,
                               uint64_t       u64_pts_us);

/** 诊断：累计推入音频包数（跨会话累加）*/
uint64_t wrtc_bridge_get_audio_packets(const wrtc_bridge_t *pst_bridge);

/**
 * @brief   注册“即将播放的 PCM”接收方（供 AEC 参考信号等使用）
 *
 * @param   pst_bridge  桥接
 * @param   fn_cb       回调；传 NULL 取消注册
 * @param   p_user      传给回调的用户指针
 *
 * @note    ★ 只在新建会话时生效：已经建立的会话不会再补上调探头。
 *            所以**应该在 start 之前注册**（会话是浏览器连接时才建的，
 *            在 start 之后注册实际上也来得及，但不建议依赖这个时序）。
 *
 *          ⚠️ 回调在 GStreamer streaming 线程执行，见 wrtc_ref_cb_t 的说明。
 *
 *          ★ 只有【扬声器持有者】会话会产生参考信号 ——
 *            非持有者不建下行链（见 session_build_speaker）。
 */
void wrtc_bridge_set_ref_sink(wrtc_bridge_t *pst_bridge,
                              wrtc_ref_cb_t fn_cb, void *p_user);

#ifdef __cplusplus
}
#endif

#endif /* WRTC_BRIDGE_H_ */
