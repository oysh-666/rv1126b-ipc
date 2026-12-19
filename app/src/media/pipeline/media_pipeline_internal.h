/**
 * @file    media_pipeline_internal.h
 * @brief   media_pipeline 内部结构（仅限本模块的实现文件包含）
 * @author  oysh
 * @date    2026-10-06
 *
 * ================================================================
 * 为什么需要这个头文件
 * ================================================================
 *
 * media_pipeline.c 原先有 2400+ 行，同时承担 7 种职责。
 * 拆分时遇到一个约束：被拆出去的实现（诊断、扫描）需要访问
 * media_pipeline_t 的全部字段，而它原先定义在 .c 里（对 .c 是私有的）。
 *
 * 两种做法：
 *
 *   ① 给每个字段写 getter —— 那会膨胀出几十个函数，
 *      且诊断代码会变成 get_x() 的堆砌，比直接读字段更难读
 *   ② 把结构体提到内部头文件 —— 只对【同一模块的实现文件】可见，
 *      对外仍是完全不透明指针
 *
 * ★ 选 ②。理由：被拆出去的文件与 media_pipeline.c 是**同一个模块**
 *   的不同编译单元，它们之间需要的是"共享内部状态"，
 *   不是"对外提供接口"。用 getter 表达内部共享是过度设计。
 *
 * ================================================================
 * ⚠️ 使用纪律（重要）
 * ================================================================
 *
 *   本头文件【绝不可以】被以下位置包含：
 *     · lib/ 下的任何模块（它们不该知道 pipeline 的内部）
 *     · tools/ 下的测试程序
 *     · 通过 media_pipeline.h 间接暴露给外部
 *
 *   media_pipeline.h 对外仍然只有：
 *     - 不透明句柄 typedef struct media_pipeline_t media_pipeline_t;
 *     - 各接口函数声明
 *   外部无法看到字段，封装性没有降低。
 *
 *   ★ 判断方法：如果在 media_pipeline.c 之外的文件里看到
 *     `#include "src/media/pipeline/media_pipeline_internal.h"`，且那个文件不在
 *     src/media/ 目录下 —— 那就是违规的。
 *
 * ================================================================
 * 与拆分前的关系
 * ================================================================
 *
 * 本文件内容【逐字搬自】media_pipeline.c 的结构体定义，
 * 只补了注释里对"谁在用这个字段"的说明（拆分后这些字段
 * 有了跨文件的读者，说明读者是谁变得重要）。
 */

#ifndef MEDIA_PIPELINE_INTERNAL_H_
#define MEDIA_PIPELINE_INTERNAL_H_

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#include "lib/hal/isp/aiq.h"
#include "lib/media/stream/enc_worker.h"
#include "lib/media/recorder/event_rec.h"
#include "lib/media/frame/frame_fanout.h"
#include "lib/vision/motion/motion.h"
#include "lib/vision/npu/npu_detector.h"
#include "src/media/pipeline/media_pipeline.h"
#include "lib/media/playback/playback.h"
#include "lib/media/recorder/recorder.h"
#include "lib/net/rtsp/rtsp_server.h"
#include "lib/vision/scaler/scaler.h"
#include "lib/media/stream/stream_queue.h"
#include "lib/hal/v4l2/v4l2.h"
#include "lib/codec/video/video_encoder.h"
#include "lib/net/wrtc/wrtc_bridge.h"
#include "lib/net/wrtc/wrtc_ws.h"

/* ★★ 音频播放（常驻式）—— 必须在**打开采集之前**创建。
 * 理由见 speaker.h 的文件头（SAI 全双工限制）。*/
#include "lib/media/audio/speaker.h"
/* ★ 音频对讲上行（Phase D）。
 *   它自己也会 include "wrtc/wrtc_bridge.h"（幂等），这里显式列出
 *   是为了让"本文件用到了 media_audio_talk_t"这件事在依赖上一目了然。*/
#include "src/media/media_audio_talk.h"
/* ★ 回声消除（Phase F）—— 由 pipeline 拥有，桥接与采集共享同一实例 */
#include "lib/media/audio/aec.h"
#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 * 1. 编码通道
 * ================================================================ */

/**
 * @brief   编码通道：一路独立编码器 + 码流队列 + 工作单元
 *
 * ★★ 为什么需要"双通道"这个抽象（本模块最重要的一处架构决定）：
 *
 *   原来的设计是【一个编码器】输出到一个码流队列，RTSP 与 WebRTC
 *   都从那个队列取帧。这在"只有一个消费者"时没问题，但接上 WebRTC
 *   之后立刻变成缺陷：
 *
 *     GCC 拥塞 → set_bps(低) → 编码器降质 ─┬─ WebRTC   ✓ 该降
 *                                          └─ RTSP/录像 ✗ 白降
 *
 *   录像（尤其事件录像）是安防产品的核心证据，它的画质绝不该被
 *   【网络状况】绑架 —— 局域网的 RTSP 客户端明明不拥塞。
 *
 *   解法不是调参数，而是【给 WebRTC 一路独立编码】：两路各有
 *   自己的码率控制，GCC 怎么调都只影响自己那一路。
 *   这也是海康/大华"主码流 + 子码流"的实际做法。
 *
 * ★ 共享什么、隔离什么：
 *     共享：采集（NV12 只有一份，fanout 分发）、AIQ/3A、SD 卡配额
 *     隔离：编码器实例、码流队列、编码线程、码率控制、统计
 *
 * ★★ 本结构体在 2026-10 做过一次瘦身（15 字段 → 4 字段）：
 *    线程生命周期、码率中转、耗时直方图都搬去了 lib/media/stream/enc_worker.c。
 *    搬走的判据是【职责】：那些属于"一个编码通道自己的事"，
 *    与"哪个模块先创建"无关。留在编排层会导致码率中转逻辑
 *    埋在 2600 行文件里、无法单测。
 *
 *    本结构体只保留【编排层需要知道】的两件事：
 *      · 这个通道用哪个编码器 / 哪个队列（要传给 RTSP、WebRTC、统计）
 *      · 它在 fanout 里占哪一路（要传给 fanout 取帧）
 *    "怎么跑"全部由 enc_worker 负责。
 */
typedef struct
{
    video_encoder_t *pst_encoder;
    stream_queue_t  *pst_queue;

    /** 运行时工作单元（线程 + 码率控制 + 直方图）。
     *  ★ NULL 表示未建立（子通道可关闭）。*/
    enc_worker_t    *pst_worker;

    /** 本通道在 fanout 里的路索引（建池时确定，取帧用）*/
    uint32_t         u32_sink_index;
} enc_channel_t;

/* ================================================================
 * 2. 链路主体
 * ================================================================ */

/**
 * @brief   媒体链路
 *
 * ★ 字段按"谁在用"分组注释 —— 拆分后有些字段被
 *   media_pipeline_diag.c 读取，注明读者能避免误删。
 */
struct media_pipeline_t
{
    media_config_t st_config;

    /* ---- 采集 ---- */
    v4l2_capture_t  *pst_capture;           /**< diag 读（get_stats）*/

    /* ---- 主通道码流队列（RTSP 用；也供 diag 读统计）----
     * ★ 它 === st_chan_main.pst_queue，这里另存一份是为了
     *   rtsp_server / diag 少一层解引用。改动时两处要一致。*/
    stream_queue_t  *pst_stream_queue;
    rtsp_server_t   *pst_rtsp_server;       /**< diag 读（get_stats）*/

    /* ---- 编码通道 ----
     * ★ chan_main：固定码率 → RTSP + 常录 + 事件录像（质量的"底"）
     * ★ chan_sub ：受 GCC 控制 → WebRTC（可降质，不影响别人）
     *   用数组是为了让"每路逻辑完全相同"这件事在类型上就成立 ——
     *   若写成 pst_video_encoder / pst_sub_encoder 两组字段，
     *   将来加第三路（如抓拍、AI 分析）就要再复制一遍全部逻辑。*/
    enc_channel_t    st_chan_main;
    enc_channel_t    st_chan_sub;
    int32_t          s32_sub_enable;        /**< 子通道是否已建立 */

    /* ---- NV12 分发 ----
     * ★★ 为什么需要 fanout 而不是直接 frame_pool：
     *   采集出来的 NV12 有两个消费者 —— 编码线程（全速，要原图）
     *   与侦测线程（低频，只要缩略灰度图）。两者节奏差 6 倍。
     *   若共用一个帧池，慢的那一路会让快的那一路取不到帧，
     *   或反过来把慢的一路的帧挤掉却无法区分统计。
     *   fanout 给每一路独立帧池 + 上游令牌引用计数，
     *   慢路池满只丢自己的帧，不拖累快路（见 frame_fanout.h）。
     *
     * ★ 路数固定：sink 0 = 编码（必在），sink 1 = 侦测（可关）。*/
    frame_fanout_t  *pst_fanout;
    uint32_t         u32_sink_encode;
    uint32_t         u32_sink_motion;
    int32_t          s32_motion_sink_present;

    /* ---- 录像（常录）---- */
    recorder_t      *pst_recorder;
    pthread_t        st_record_thread;
    atomic_int       s32_record_thread_live;
    atomic_ullong    u64_record_frames;
    atomic_ullong    u64_record_errors;

    /* ---- 事件录像 ----
     * ★★ 为什么需要【独立线程】而不是复用录像线程：
     *    两者都从码流队列取帧，而队列是【滑动窗口】模型 ——
     *    每个消费者各自维护自己的 sequence 进度（get 不移除帧）。
     *    如果串在同一个线程里先给常录取再给事件取，慢的那个
     *    （事件录像在倒预录时会短暂阻塞）会把快的那个也拖住，
     *    导致常录出现不必要的窗口追赶（记 dropped）。
     *    分成两个线程后，两者节奏互不影响。*/
    event_rec_t     *pst_event_rec;
    pthread_t        st_event_thread;
    atomic_int       s32_event_thread_live;
    atomic_ullong    u64_event_frames;
    atomic_ullong    u64_event_pre_roll;

    /** 移动状态中转：侦测线程写、事件录像线程读（见 on_motion_event）*/
    atomic_int       s32_motion_pending;
    atomic_int       s32_motion_applied;

    /* ---- 子通道码率扫描（诊断，见 media_pipeline_start_bps_sweep）----
     * ★ 不另起线程：借用每秒一次的 log_stats 顺带推进 ——
     *   诊断功能不值得多一个线程的生命周期管理成本。
     *   代价是扫描只在"有日志输出"时才推进，即调用方需在
     *   主循环里调 log_stats（main.c 本来就每秒调一次）。
     *
     * ★ 2026-10 起这三个字段与推进逻辑（pipeline_sweep_tick）
     *   都在 media_pipeline_diag.c 里使用。*/
    uint32_t         u32_sweep_period_s;    /**< 0 = 未开启 */
    uint32_t         u32_sweep_step;        /**< 当前台阶序号 */
    uint64_t         u64_sweep_last_ms;     /**< 上次推进时刻 */

    /* ---- WebRTC（GStreamer webrtcbin 桥接）----
     * ★★ 它取的是【子通道】的队列，不是主通道的。
     *    这正是双编码方案的目的：拥塞控制只能改【子通道】码率，
     *    主通道（RTSP+录像）的码率在整个生命周期内恒定。
     *  ★ 与归档前的设计一致 —— 那条隔离原则与 WebRTC 实现无关。*/
    wrtc_bridge_t *pst_wrtc;

    /* ---- ★★ WebSocket 反向信令客户端（公网访问）----
     *
     * @par 为什么需要
     *   局域网：浏览器直接连板子的 `:8000`（板子是 server）。
     *   公网  ：板子在 NAT 后，浏览器**连不上** `:8000`。
     *          ⇒ 让板子主动连公网信令服务器，由它转发 SDP。
     *
     * @par 生命周期（★ 顺序有约束）
     *   · 创建/启动：**必须在 `pst_wrtc` 之后** ——
     *     它收到 offer 会立刻调 `wrtc_negotiate(pst_wrtc, ...)`，
     *     bridge 还没建好就启动 ⇒ 第一条 offer 必然失败。
     *   · 停止/销毁：**必须在 `pst_wrtc` 之前** ——
     *     否则正在协商的线程会用到已释放的 bridge（野指针）。
     *     这个约束与 `pst_talk` 是同一个道理。
     *
     * @par 可为 NULL
     *   未配置 `--webrtc-ws` 时为 NULL ⇒ 纯局域网模式，
     *   与改造前行为完全一致。*/
    wrtc_ws_t *pst_wrtc_ws;

    /* ---- 音频对讲上行（麦克风 → 浏览器，Phase D）----
     * ★ 它的「下游」是 pst_wrtc：编码好的 Opus 包直接
     *   `wrtc_bridge_push_audio()` 扇出到所有会话。
     * ★ 生命周期约束（改顺序会崩或白推包）：
     *     创建：pst_wrtc 之后
     *     启动：pst_wrtc 启动之后
     *     停止：pst_wrtc 停止【之前】  ← 否则往已拆的会话推包
     *     销毁：pst_wrtc 销毁【之前】
     * ★ 可为 NULL（--no-webrtc-audio 或采集/编码器初始化失败）。*/
    media_audio_talk_t *pst_talk;

    /* ---- 回声消除（Phase F）----
     * ★★ 它是**一个被两方共享的对象**，这正是它必须放在 pipeline 层的原因：
     *      下行（wrtc_bridge）：写参考信号（即将播放的 PCM）
     *      上行（audio_capture）：读参考信号并消回声
     *    各自内部无法拿到对方，所以只能由上层创建后分别交给两边。
     *
     * ⚠️ 生命周期：必须活得比 pst_wrtc 与 pst_talk **都**长。
     *      销毁顺序见 media_pipeline_destroy：先 talk、再 bridge、最后它。
     *
     * ★ 可为 NULL（--no-webrtc-aec 或创建失败）。
     *   为 NULL 时退化成“半双工听感”：对讲能跑，但有回声。*/
    audio_aec_t *pst_aec;

    /* ================================================================
     * ⚠️ 【已归档】旧 WebRTC 字段（2026-10-09）
     *
     *   原字段（已删除）：
     *       webrtc_server_t *pst_webrtc_server;
     *       webrtc_http_t   *pst_webrtc_http;
     *       int32_t          s32_webrtc_started;
     *
     *   ⇒ 手写 WebRTC 自研栈已归档到 app/archive/handwritten-webrtc/，
     *     改用 GStreamer webrtcbin（板子 rootfs 已预装）。
     *     取回方式见 archive/handwritten-webrtc/README.md。
     *
     *   ★ 注意：子编码通道（st_chan_sub）【保留】——
     *     它是通用基础设施（"一采多编"，让 BWE 不污染录像码率），
     *     GStreamer 方案同样需要它，与 WebRTC 实现无关。
     * ================================================================ */

    /* ---- 回放（时间回放 /cam/playback）----
     * ★ 它持有录像目录的索引，被 RTSP 服务端共享（多客户端同时
     *   回放只扫一次目录）。
     * ★ 与 recorder 共用同一目录 —— 但【不】共享配额职责：
     *   playback 是纯读，配额回收仍由 recorder / event_rec 负责。
     *
     * ⚠️⚠️ 注意命名：这个 `pst_playback` 是**录像回放**（读录像文件），
     *    与下面那个 `pst_speaker`（音频播放 / 扬声器出声）
     *    **完全是两回事**。改代码时别搞混 ——
     *    看到 "playback" 先确认是哪个。*/
    playback_t      *pst_playback;
    int32_t          s32_playback_scanned;

    /* ---- 音频播放（扬声器，Phase E 改造 2026-10-09）----
     * ★★ 它是**常驻的**：创建后全程保持 ALSA 播放设备打开、
     *    没数据时写静音。这不是浪费 ——
     *    这是**麦克风采集能正常工作的前提**（见 speaker.h）。
     *
     * ★★ 生命周期约束（★ 改顺序会直接导致"双向都没声音"）：
     *     创建：**media_audio_talk_create() 之前**
     *           ← 让 SAI 先拿到 TX，采集（RX）才能后加入
     *     销毁：pst_wrtc 销毁【之后】
     *           ← bridge 的下行链会往它推 PCM
     *
     * ★ 可为 NULL：
     *     · 没开 `--webrtc-speaker`（那就根本不需要播放）
     *     · 播放设备打不开（降级为"只发不收"）
     *   ⇒ 用它的地方**必须判空**。*/
    audio_speaker_t *pst_speaker;

    /* ---- 移动侦测 ---- */
    motion_t        *pst_motion;
    scaler_t        *pst_motion_scaler;
    pthread_t        st_motion_thread;
    atomic_int       s32_motion_thread_live;
    atomic_ullong    u64_motion_frames;
    atomic_ullong    u64_motion_triggers;

    /* ---- NPU 目标检测（被移动侦测触发，非常开）----
     *
     * ★ 为什么跑在【motion 线程里】而不是独立线程：
     *   ① 时序天然对齐 —— motion 判出"有变化"的那一帧就地送 NPU，
     *      不需要跨线程传帧、也不需要额外一路 fanout sink
     *   ② fanout 的 sink 上限是 4，当前 main+sub+motion 已占 3，
     *      再加一路就到顶，以后没余地
     *   ③ 每路 sink 要独立帧池（1080p 一帧 3MB，2 槽 = 6MB），
     *      为了一个 5fps 的消费者不值得
     *
     * ★ 代价：armed 期间 motion 线程每帧多花 ~21ms（NPU 推理）。
     *   但 motion 是 5fps（200ms 一帧），占比 ~10%，
     *   且 motion 的 need/idle 是按【帧数】计不是按时间，
     *   所以周期抖动不影响判定语义。
     *
     * ★ pst_npu_scaler 与 pst_motion_scaler 是两个独立的 scaler：
     *   前者输出 RGB（给 NPU），后者输出灰度（给 motion）。
     *   同一帧跑两次 RGA，各 <1ms，加起来仍远低于 21ms 的推理。*/
    npu_detector_t  *pst_npu;
    scaler_t        *pst_npu_scaler;
    uint8_t         *pu8_npu_canvas;    /**< letterbox 画布（in_w*in_h*3）*/
    uint32_t         u32_npu_in_w;
    uint32_t         u32_npu_in_h;
    atomic_int       s32_npu_present;   /**< 1 = 当前画面里有目标
                                         *   ★ 不区分类别，任何一个类别
                                         *     的检出都置 1 */
    atomic_ullong    u64_npu_frames;    /**< 实际跑过推理的帧数 */
    atomic_ullong    u64_npu_triggers;

    /* ---- 3A（按值持有：aiq 的设计就是栈上对象）---- */
    aiq_t            st_aiq;

    /**
     * 采集层协商后的【真实】格式。
     * ★ 为什么必须存下来：编码器、录像、侦测三者都需要真实宽高 ——
     *   配置里的 u32_width/height 只是"请求值"，驱动可能协商成
     *   别的尺寸（如 ISP 对齐到 1920x1088）。
     *   存一份在链路里，避免各处重新 get_format（那要多一次 ioctl，
     *   且三个调用点容易漏掉某一个）。
     */
    v4l2_actual_format_t st_encoder_format;

    /* ---- 工作线程 ---- */
    atomic_int       s32_running;

    /* ---- 启动进度（决定 stop 时该回收哪些资源）---- */
    int32_t          s32_aiq_started;
    int32_t          s32_rtsp_started;
};

/* ================================================================
 * 3. 供同模块其它编译单元调用的内部接口
 * ================================================================ */

/**
 * @brief   推进子通道码率扫描（由 media_pipeline_log_stats 每秒调用）
 * @param   pst_pipeline  链路
 * @note    ★ 实现在 media_pipeline_diag.c。之所以允许它改链路状态
 *            （调 set_sub_bps），是因为"扫描"这个诊断动作本身
 *            就要求改变码率 —— 它不是纯读操作。
 *            但它的影响面被严格限制在【子通道】，且只在显式
 *            调用 start_bps_sweep(period>0) 后才生效。
 */
void media_pipeline_sweep_tick(media_pipeline_t *pst_pipeline);

/* ================================================================
 * 3.2 线程入口（实现在 media_pipeline_runners.c）
 * ================================================================ */

/**
 * @brief   录像线程入口（从 queue_main 取帧写 MP4）
 * @param   p_argument  media_pipeline_t*
 * @note    实现在 media_pipeline_runners.c。
 *          ★ 形参类型是 void* 而非 media_pipeline_t*：
 *            这是 pthread_create 的约定，写死具体类型反而要加转换。
 */
void *media_pipeline_record_thread(void *p_argument);

/**
 * @brief   移动侦测线程入口（从 pool[motion] 取帧做差分）
 * @param   p_argument  media_pipeline_t*
 */
void *media_pipeline_motion_thread(void *p_argument);

/**
 * @brief   事件录像线程入口（从 queue_main 取帧，按事件切片）
 * @param   p_argument  media_pipeline_t*
 */
void *media_pipeline_event_thread(void *p_argument);

/* ================================================================
 * 3.3 创建函数（实现在 media_pipeline_setup.c）
 *
 * ★★ 这些函数【只负责"怎么建"】，不决定"何时建"。
 *    依赖顺序完整写在 media_pipeline_create 里（连同理由）——
 *    那才是"唯一权威"该在的位置。详见 setup.c 文件头说明。
 * ================================================================ */

/** 建采集 + 主编码通道（顺序耦合：编码器需要采集协商出的真实格式）*/
int32_t pipeline_setup_capture_and_encoder(media_pipeline_t *pst_pipeline);

/** 建一个编码通道（编码器 + 码流队列；不含线程）*/
int32_t pipeline_chan_setup(media_pipeline_t *pst_pipeline,
                            enc_channel_t *pst_chan,
                            uint32_t u32_sink_index,
                            const char *str_name, uint32_t u32_bps,
                            int32_t s32_controllable, int32_t s32_record_stats);

/** 建通道的运行时工作单元（须在 fanout 建池之后调）*/
int32_t pipeline_chan_start_worker(media_pipeline_t *pst_pipeline,
                                   enc_channel_t *pst_chan,
                                   const char *str_name, uint32_t u32_bps,
                                   int32_t s32_controllable,
                                   int32_t s32_record_stats);

/** 销毁一个编码通道（worker → 编码器 → 队列 的顺序释放）*/
void pipeline_chan_destroy(enc_channel_t *pst_chan);

/** 建 NV12 分发器并添加各路消费者（编码 / 子编码 / 侦测）*/
int32_t pipeline_setup_fanout(media_pipeline_t *pst_pipeline);

/** 建常录实例（不启动，线程由 start 起）*/
int32_t pipeline_setup_recorder(media_pipeline_t *pst_pipeline);

/** 建事件录像实例（依赖侦测作为触发源）*/
int32_t pipeline_setup_event_rec(media_pipeline_t *pst_pipeline);

/** 建移动侦测（scaler + motion）*/
int32_t pipeline_setup_motion(media_pipeline_t *pst_pipeline);

/**
 * @brief   建 NPU 目标检测（不启动；在 motion 线程里按需调用）
 * @param   pst_pipeline  链路
 * @return  0: 成功（含"未启用"或"创建失败但已降级"）
 * @note    ★ 本函数【不会】因为 NPU 创建失败而返回非 0：
 *            NPU 是增强功能，模型没部署不该让推流/录像不可用。
 *            所有失败都记日志后降级为"无目标检测"。
 */
int32_t pipeline_setup_npu(media_pipeline_t *pst_pipeline);

/** 建 WebRTC（GStreamer webrtcbin + HTTP 信令；取子通道队列）*/
int32_t pipeline_setup_wrtc(media_pipeline_t *pst_pipeline);

/** 接线：采集 → fanout（编码器→队列的接线在 enc_worker_create 内）*/
int32_t pipeline_wire(media_pipeline_t *pst_pipeline);

#ifdef __cplusplus
}
#endif

#endif /* MEDIA_PIPELINE_INTERNAL_H_ */
