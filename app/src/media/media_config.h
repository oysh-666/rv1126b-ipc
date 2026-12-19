/**
 * @file    media_config.h
 * @brief   媒体进程运行参数（默认值 + 命令行覆盖）
 * @author  oysh
 * @date    2026-09-18
 *
 * 本模块只负责"参数长什么样、从哪来"，不碰任何硬件 ——
 * 这样 media_pipeline 就能拿到一份已校验的配置直接用，
 * 而 main.c 不必写一行解析代码。
 */

#ifndef MEDIA_CONFIG_H_
#define MEDIA_CONFIG_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 * 1. 常量
 * ================================================================ */

/** 采集设备节点路径最大长度（含 '\0'）*/
#define MEDIA_DEVICE_PATH_MAX       (64)

/** RTSP 流路径最大长度（含 '\0'）*/
#define MEDIA_STREAM_PATH_MAX       (128)

/** IQ 调参文件目录最大长度（含 '\0'）*/
#define MEDIA_IQ_PATH_MAX           (128)

/** 证书/私钥路径最大长度（含 '\0'）*/
#define MEDIA_CERT_PATH_MAX         (256)

/** 本机 IP 字符串最大长度（含 '\0'）*/
#define MEDIA_IP_STR_MAX            (64)

/** SPS/PPS 的 Base64 串最大长度（含 '\0'，实测约 60 字节）*/
#define MEDIA_SPROP_MAX             (256)

/* ---- 录像（关卡 P1）默认值 ---- */

/**
 * ★★ 默认目录是 `/mnt/sdcard/record`（SD 卡挂在 /mnt/sdcard）。
 *
 *   设计沿革：
 *     旧项目写死 `/mnt/sdcard/record`，但当时 SD 卡是挂在 `/mnt` 本身，
 *     `/mnt/sdcard` 这个子目录根本不存在 → 录像必然失败。
 *     我一度改成 `/mnt/record` 以迁就"卡挂 /mnt"。
 *
 *     现在由 `meta-cam-init` 的 `sdcard` 脚本把卡挂到 `/mnt/sdcard`，
 *     并在卡上预建 `record/` 子目录 —— 于是路径回到
 *     `/mnt/sdcard/record`，语义清晰（一眼看出是 SD 卡里的目录）。
 *
 *   ⚠️ 三个路径必须一致，改一处就要改全部（已用 grep 核对过）：
 *        1. 本宏（media_main 的默认录像目录）
 *        2. init 脚本 `sdcard` 里的 REC_SUBDIR（挂载后建哪个子目录）
 *        3. recipe `meta-cam-init.bb` 预建的挂载点 /mnt/sdcard
 *
 *   ⚠️ 若目录不存在或 SD 卡没插，recorder_start 会【明确返回失败】并打日志，
 *      不会静默不录 —— 这是刻意的（静默失败最难排查）。
 */
#define MEDIA_RECORD_DIR_DEFAULT        "/mnt/sdcard/record"

/** 单段时长（秒）。与 recorder 的 RECORDER_SEG_SEC_DEFAULT 一致 */
#define MEDIA_RECORD_SEG_SEC_DEFAULT    (300u)

/** 录像空间配额（MB）。0 = 用 recorder 内部默认（20GB，见 recorder.h）
 *
 *  ★ 为什么默认 0（而不是写 20480）：
 *    "用什么配额"是 recorder 的领域知识（它知道卡容量、vfat 限制、
 *    循环覆盖的策略），默认值应该只有【一处】定义。
 *    这里写 0 表示"交给 recorder 决定"，避免两处数字漂移。
 *
 *  ⚠️ 配额与卡容量是解耦的：换 8GB 卡时 20GB 配额会失效
 *    （永远不超限 → 循环覆盖不生效）。此时必须显式传
 *    --record-max-mb。按容量百分比算需 statvfs（storage 模块职责）。
 */
#define MEDIA_RECORD_MAX_MB_DEFAULT     (0u)

/* ---- 移动侦测（关卡 P1）默认值 ---- */

/**
 * 侦测用灰度图宽度（高度按源宽高比推算）。
 * ★ 为什么是 320 而不是原分辨率：
 *   motion 模块是纯 CPU 逐像素差分，开销 = w×h。1920x1080 每帧
 *   要算 200 万次差分，30fps 下 CPU 扛不住也没必要 ——
 *   移动侦测只需要"哪个区域变了"，320x180 完全够用，
 *   开销降到 1/36（5.7 万次/帧）。
 *   ★ 缩放由 RGA 硬件完成（scaler 模块），不占 CPU。
 */
#define MEDIA_MOTION_WIDTH_DEFAULT      (320u)

/** 侦测处理帧率（每秒取几帧送侦测）。不必跟采集帧率一致：
 *  移动是"秒级"事件，5fps 足够，且能省 5/6 的 CPU。*/
#define MEDIA_MOTION_FPS_DEFAULT        (5u)

/* ---- NPU 目标检测（移动触发，非常开）默认值 ----
 *
 * ★★ 为什么要【两级】：
 *   移动侦测（0.13ms/帧）只能答"画面有没有变化"，两个它做不到的：
 *     ① 物体停在画面里不动 → 无帧间变化 → 检不出
 *        （CDnet 实测：静止段检出率仅 19.8%）
 *     ② 分不清"人"和"树叶被风吹" → 只能靠面积阈值硬扛
 *   NPU 两类都能解决，但 640x640 int8 实测 22.8ms/帧，
 *   常开会让 NPU 占用 81%。
 *
 *   ⇒ 平时 NPU 完全休眠；motion 检测到变化才 arm，
 *     跑一小段就退回休眠。按 armed=30 帧 @5fps 算，占用约 10%。
 *
 * ⚠️ 两级架构的固有边界：人站着不动时 motion 不触发，
 *    NPU 也就不会去看。真要监测"长期静止的人"必须让 NPU
 *    低频轮询（如每 30 秒一次），那是另一个策略，本配置不覆盖。*/

/** ★★ 模型路径采用【两级解析】，不写死单一位置：
 *
 *      ① /userdata/npu/best.rknn        ← 现场覆盖（可写，不刷机就能换模型）
 *      ② /usr/share/cam/npu/best.rknn   ← 固件内置（rootfs 只读）
 *
 * 为什么两级：
 *   · 固件内置：烧完就能用，不依赖开发机在线；
 *     rootfs 是只读 squashfs，模型不会被误改。
 *   · /userdata 覆盖：模型重训后不用重新烧固件 ——
 *     /userdata 是 ext4 可写分区，adb push 一个新模型就换了。
 *     优先级放在前面，因为"明确推上来的那个"就是当前想要的那个。
 *
 * ★ 两者都不存在时：只告警并降级为"无目标检测"，
 *   媒体链路（推流/录像）照常工作 —— 那些是核心功能。*/
#define MEDIA_NPU_MODEL_OVERRIDE        "/userdata/npu/best.rknn"

/** 固件内置模型（rootfs 只读，由 cam-app recipe 安装）*/
#define MEDIA_NPU_MODEL_BUILTIN         "/usr/share/cam/npu/best.rknn"

/** 模型输入尺寸（须与 .rknn 内记录的一致，否则创建时会被拒绝）*/
#define MEDIA_NPU_IN_W_DEFAULT          (640u)
#define MEDIA_NPU_IN_H_DEFAULT          (640u)

/** 类别数（YOLOv8 的 4+ncls 里的 ncls）*/
#define MEDIA_NPU_NCLS_DEFAULT          (5)

/** 置信度阈值 */
#define MEDIA_NPU_CONF_DEFAULT          (0.35f)

/* ---- 子编码通道（WebRTC 专用）默认值 ----
 *
 * ★★ 为什么要单独一路编码：
 *   WebRTC 的 GCC 拥塞控制会运行期改编码码率。若与 RTSP/录像
 *   共用同一个编码器，网络一拥塞就把录像画质一起拖下水 ——
 *   而录像是安防产品的核心证据，不该被网络状况绑架。
 *
 * ★ 硬件算力预算（官方：编码器最大 4K@45fps）：
 *     P_max = 3840 x 2160 x 45 = 373.2 Mpixel/s
 *   当前 1080p@30 主路线：1920x1080x30 = 62.2 → 仅 16.7%
 *   再加一路 1080p@30： 124.4 → 33.3%（余量充裕）
 *   → 算力不是约束，没有理由为省编码去牺牲录像质量。
 *
 * ★ 子编码码率取 2Mbps 作为初始值：
 *   1080p@30 在 2Mbps 下已是"可接受的监控画面"，
 *   且给 GCC 留了向下的调节空间（拥塞时降到 500kbps 仍可用）。
 *   实际值会被 GCC 动态调整，这里只是初值和上限基准。*/
#define MEDIA_SUB_BITRATE_KBPS_DEFAULT  (2048u)

/** 子通道码率下限（bps）：防止 GCC 在极端拥塞下把画面压到不可辨认。
 *  ★ WebRTC 会自己维护 min_bps，这里是第二道防护：
 *    拒绍低于此值的改码率请求，避免"画面彻底糊掉"。*/
#define MEDIA_SUB_BPS_MIN               (300000u)

/* ---- 事件录像（预录 + 移动触发）默认值 ----
 *
 * ★ 与常录的关系：常录是 24/7 的"底库"，事件录像是"高亮片段"。
 *   两者共用同一目录与同一配额，配额回收先删常录后删事件。
 *
 * ★ 默认值取安防产品的常见档位（海康/大华默认约 5-10s 预录、
 *   移动停止后延录 5-10s）。*/
#define MEDIA_EVENT_PRE_SEC_DEFAULT     (5u)   /**< 预录：事件前 5 秒 */
#define MEDIA_EVENT_MIN_SEC_DEFAULT     (3u)   /**< 最短事件时长 */
#define MEDIA_EVENT_MAX_SEC_DEFAULT     (60u)  /**< 最长事件时长（连续移动切段）*/
#define MEDIA_EVENT_IDLE_SEC_DEFAULT    (5u)   /**< 移动停止后延录 */

/* ---- 默认值 ---- */

/** ★★ kbps → bps 的【唯一】换算系数 —— 不要再到处写 *1000 或 *1024。
 *
 *  ⚠️⚠️ 为什么必须集中成一个宏：
 *     我原本在 `media_pipeline.c` 里写了**两种不同的换算**：
 *       · 编码器配置：  `u32_bitrate_kbps * 1024u`  → 4194304
 *       · BWE 初始值： `u32_bitrate_kbps * 1000u`  → 4096000
 *     两者差 **2.4%**。
 *
 *     后果（不会崩，但是真隐患）：
 *       GCC 一启动就拿到 4096000 的初始目标 → 立刻把编码器从
 *       4194304 调到 4096000 → **开局先白降 2.4%**。
 *       而且将来两处再各自改动，差异会越漂越大。
 *
 *  ★ 为什么选 1024 而不是 1000（后者才是 SI 严格值）：
 *     · 编码器那处**已经在用 1024**，且它在**非 WebRTC 路径（RTSP）**
 *       上也生效 → 换成 1000 会改变 RTSP 的输出码率，
 *       属于与本次无关的行为变更（会污染回归对比）
 *     · 视频编码领域历史上就把 kbps 当 1024 bps 用
 *     · ★ 关键在**一致**，而不是绝对值取哪个
 *
 *  ⚠️ 注意参数名与实际含义：`MEDIA_BITRATE_KBPS_DEFAULT = 4096`
 *     按 1024 换算得 4194304 bps（≈4.19 Mbps），
 *     这正是历史上实测的 "4.35 Mbps" 的来源（含协议开销）。*/
#define MEDIA_KBPS_TO_BPS(u32_kbps)     ((uint32_t)(u32_kbps) * 1024u)

#define MEDIA_DEVICE_DEFAULT        "/dev/video23"
#define MEDIA_WIDTH_DEFAULT         (1920u)
#define MEDIA_HEIGHT_DEFAULT        (1080u)
#define MEDIA_FPS_DEFAULT           (30u)
#define MEDIA_BITRATE_KBPS_DEFAULT  (4096u)
#define MEDIA_RTSP_PORT_DEFAULT     (554u)
#define MEDIA_STREAM_PATH_DEFAULT   "/cam/main"
#define MEDIA_IQ_PATH_DEFAULT       "/etc/iqfiles"

/* ---- WebRTC（关卡 6）默认值 ----
 *
 * ★ 端口选择依据：WebRTC 的 UDP 端口要与 STUN/DTLS/SRTP 共用，
 *   避开 554(RTSP) / 3478(STUN 标准) / 8080(HTTP 常用)。
 *   42000 是 IANA 动态端口范围里的高位值，冲突概率低。 */
/** WebRTC 信令 HTTP 端口（GStreamer 方案）。
 *  ★ 沿用归档前的 8000 —— 与浏览器书签/习惯一致。 */
#define MEDIA_WRTC_HTTP_PORT_DEFAULT    (8000u)

/** WebRTC 网页目录（放 index.html）。
 *  ★ 放在 /userdata 下：根文件系统是只读 squashfs，
 *    而网页可能随时改（不想每次改页面都重刷固件）。 */
#define MEDIA_WRTC_STATIC_DIR_DEFAULT   "/userdata/wrtc/static"

/** 自签证书目录默认值。
 *  ⚠️ 必须与 static 目录同在 /userdata 下（可写、且重启后保留）。
 *    不能放 /tmp（重启就没，证书会一直重新生成，
 *    而 iPhone 上装过的旧证书就对不上了）。*/
#define MEDIA_WRTC_TLS_DIR_DEFAULT      "/userdata/wrtc"

/* ⚠️ 【已移除】2026-10-09 —— 旧 WebRTC（手写栈）专用宏
 *
 *   原宏（已删除）：
 *       MEDIA_WEBRTC_UDP_PORT_DEFAULT   (42000u)
 *       MEDIA_WEBRTC_HTTP_PORT_DEFAULT  (8000u)
 *       MEDIA_WEBRTC_CERT_DEFAULT       "/userdata/webrtc/dtls.crt"
 *       MEDIA_WEBRTC_KEY_DEFAULT        "/userdata/webrtc/dtls.key"
 *       MEDIA_WEBRTC_PROFILE_LEVEL_ID   "640028"
 *
 *   ⇒ 手写 WebRTC 自研栈已归档到 app/archive/handwritten-webrtc/，
 *     改用 GStreamer webrtcbin（板子出厂 rootfs 已预装）。
 *     取回方式见 archive/handwritten-webrtc/README.md。
 *
 *   ★ 保留的一句话结论（换实现也成立）：
 *     H.264 的 profile-level-id 应【如实声明实测码流】（640028，
 *     High 100 / Level 4.0），而不要抄 Chrome offer 里的 42e01f ——
 *     那是浏览器侧的假声明。详见 docs/WebRTC自研进度.md §2.4 发现 3。
 */

/* ---- 各模块容量 ----
 * 取值的依据：
 *   帧池槽位   ≥ 同时飞行帧数（采集 1 + 帧池 1 + 编码中 1）留冗余，6 足够；
 *               过大只会增加内存占用（每帧是一整块 1080p dma-buf 的引用）。
 *   V4L2 缓冲  = 帧池槽位 + 2，保证驱动侧总有可填的缓冲，不出现丢帧。
 *   队列槽位   32 帧 ≈ 1 秒 1080p，够客户端抖动，又不会让人眼感到延迟。
 *   单帧上限   2MB，与 VIDEO_ENCODER_MAX_FRAME_BYTES 对齐。*/
#define MEDIA_POOL_SLOTS_DEFAULT    (6u)
#define MEDIA_BUFFER_COUNT_DEFAULT  (8u)
#define MEDIA_QUEUE_SLOTS_DEFAULT   (32u)
#define MEDIA_QUEUE_FRAME_BYTES_DEFAULT (2u * 1024u * 1024u)

/* ================================================================
 * 2. 类型定义
 * ================================================================ */

typedef struct
{
    /* ---- 采集 ---- */
    char     str_device[MEDIA_DEVICE_PATH_MAX];   /**< V4L2 节点 */
    uint32_t u32_width;                           /**< 采集宽 */
    uint32_t u32_height;                          /**< 采集高 */
    uint32_t u32_fps;                             /**< 采集帧率 */
    uint32_t u32_buffer_count;                    /**< V4L2 缓冲数 */
    uint32_t u32_pool_slots;                      /**< 帧池槽位数 */

    /* ---- 编码 ---- */
    uint32_t u32_bitrate_kbps;                    /**< 目标码率（kbps）*/
    int32_t  s32_is_h265;                         /**< 0 = H.264, 1 = H.265 */

    /* ---- 3A ---- */
    char     str_iq_path[MEDIA_IQ_PATH_MAX];      /**< IQ 调参文件目录 */

    /* ---- 码流队列 ---- */
    uint32_t u32_queue_slots;                     /**< 队列槽位数 */
    uint32_t u32_queue_frame_bytes;               /**< 单帧字节上限 */

    /* ---- RTSP ---- */
    uint16_t u16_rtsp_port;                       /**< 监听端口 */
    char     str_stream_path[MEDIA_STREAM_PATH_MAX]; /**< 流路径，如 /cam/main */

    /* ---- WebRTC（GStreamer webrtcbin 桥接）----
     * ★ 取的是【子编码通道】的队列（见 pipeline_setup_wrtc 的说明）。*/
    int32_t  b_webrtc_enable;                     /**< 是否开启 WebRTC */
    uint16_t u16_webrtc_http_port;                /**< 信令 HTTP 端口 */
    char     str_webrtc_static_dir[MEDIA_IQ_PATH_MAX];
                                                  /**< 网页目录（须含 index.html）*/

    /** 是否启用音频上行（麦克风 → 浏览器）—— Phase D
     *
     *  ★ 默认【开】：对讲是本次要实现的目标形态。
     *
     *  ⚠️ 为什么仍提供关闭开关：
     *     开启后设备麦克风会**持续采集并编码**（不管有没有人在看），
     *     这既是隐私问题（监控设备默认开麦），也白耗几个点 CPU。
     *     产品化时应改成"有会话时才编码"，或用 ONVIF 的
     *     AudioSource 配置控制。当前实现是"一直编、有会话才发"。
     *
     *  ★ 音频链路任何一步失败都只【降级】不致命：视频/录像不受影响。*/
    int32_t  b_webrtc_audio_enable;

    /** 是否启用回声消除（AEC）—— Phase F
     *
     *  ★ 默认【开】：只要扬声器下行开着，不开 AEC 就必然啸叫
     *    （板子扬声器 → 板子麦克风 → 传回浏览器 → 浏览器又放出来）。
     *
     *  ⚠️ 只有在“扬声器根本没接 / 用耳机”这类不构成声学环路的场合，
     *     关掉它才有意义（可省几个点 CPU）。*/
    int32_t  b_webrtc_aec_enable;

    /** AEC 自适应滤波器覆盖的时间跨度（毫秒）
     *
     *  ★★ 这是 AEC 成败的**唯一关键参数**，比算法本身重要：
     *     它必须 ≥ 真实回声延迟（扬声器→房间→麦克风的总延迟），
     *     否则 AEC **完全失效**（不是变差，是一点用都没有）。
     *
     *  ★ 调参方法（别猜）：
     *     日志里会每个秒打印一行 `AEC: ERLE=.. 实测回声延迟=.. ms`，
     *     那个“实测回声延迟”就是把滤波器冲激响应的峰值位置换算出来的。
     *     看到实际值后，把本项设成它的 **1.5~2 倍**即可。
     *
     *  ⚠️ 代价是随它线性增长的（SpeexDSP 用分块 FFT，块数 = 滤波器/帧长），
     *     A7 上不要盲给一个很大的值 —— 会白吃 CPU 而且还可能来不及。*/
    uint32_t u32_webrtc_aec_filter_ms;

    /* ---- HTTPS（信令服务）----
     *
     * ★★ 为什么需要它（与“媒体是否加密”无关）：
     *     浏览器把 `getUserMedia()`（麦克风）**只在安全上下文里提供**。
     *     用 IP 访问 http:// 时 `navigator.mediaDevices` 直接是
     *     `undefined` —— 不是报错，是**根本没这个 API**。
     *     ⇒ 不给 HTTPS，手机（尤其 iPhone）就永远开不了麦。
     *
     *  ⚠️ 默认【关】：开了之后要用 https:// 访问，
     *     而自签证书会让桌面浏览器跳一次警告。
     *     桌面调试用 http 更顺手 ⇒ 需要手机测试时才加 `--webrtc-tls`。*/
    int32_t  b_webrtc_tls_enable;

    /** 证书存放目录（自签证书会自动生成在这里）*/
    char     str_webrtc_tls_dir[MEDIA_IQ_PATH_MAX];

    /** 证书的 SAN 标识（IP 或域名）。
     *
     *  ★ 留空 = 启动时**自动探测本机 IP**（推荐）——
     *    板子 IP 可能变（DHCP），写死容易忘改。
     *  ★★ SAN 必须对得上你浏览器里输入的地址，否则连警告都不给。
     *     （现代浏览器完全不看 CN，只认 SAN。）*/
    char     str_webrtc_tls_san[64];

    /** 是否启用扬声器下行（浏览器麦克风 → 板子扬声器）—— Phase E
     *
     *  ★ 默认【关】。
     *
     *  ⚠️⚠️ 为什么不默认开：这个开关一开，**板子扬声器会在物理世界出声**，
     *     而且外放一个 24 小时在线的监控设备是很奇怪的行为 ——
     *     半夜有人对着网页说话，摄像头就自己响了。
     *     所以必须显式 `--webrtc-speaker` 才启用。
     *
     *  ⚠️ 开启后如果【没做 AEC】，板子扬声器放出的声音会被板子自己的
     *     麦克风采到 → 传回浏览器 → 再从扬声器出来（正反馈啸叫）。
     *     Phase F 会把 AEC 补上（SpeexDSP 已静态链接，无新依赖）。*/
    int32_t  b_webrtc_speaker_enable;

    /** 扬声器软件增益（百分比 0~100）。0 = 用默认（100，即不衰减）*/
    uint32_t u32_webrtc_speaker_volume;

    /** ALSA 播放设备名。空串 = 用 ALSA 的 "default" */
    char     str_webrtc_speaker_device[MEDIA_IQ_PATH_MAX];

    /* ---- ★★ STUN / TURN（公网访问，2026-11-01）----
     *
     * @par 为何局域网不需要而公网必须
     *   同网段时双方各自通告 `host` candidate（内网 IP）就能直连。
     *   浏览器一旦在别的网段/移动数据，板子的 `192.168.x.x`
     *   **它路由不到** ⇒ 必须现代 NAT 穿透：
     *     · STUN ⇒ 额外得到 `srflx` candidate（公网映射地址）
     *     · TURN ⇒ 额外得到 `relay` candidate（打不通时由服务器中继）
     *
     * @par 格式（GStreamer 要求）
     *   --webrtc-stun stun://host:port      （也可省略 scheme，自动补 stun://）
     *   --webrtc-turn turn://user:pass@host:port
     *
     * ⚠️⚠️ **本板没有 `/etc/resolv.conf`（实测）⇒ 填域名必然解析失败**，
     *   而失败方式是“静默地没有 srflx candidate”，看起来像配了没生效。
     *   ⇒ 短期请填 **IP**；启动时会检测并明确告警。*/
    char     str_webrtc_stun[256];

    /** TURN 服务器（可选）。密码会在日志里**脱敏**后才打印 */
    char     str_webrtc_turn[256];

    /** 强制只走 TURN 中继（`ice-transport-policy=relay`）
     *
     * ★ 最大价值是**可验证性**：置 1 时 host/srflx 都被排除，
     *   媒体**只能**经 TURN 转发。能出画面 ⇒ TURN 真的通了。
     *   否则“能连”可能只是走了局域网 host candidate，
     *   上公网才发现 TURN 是坏的。
     *
     * ⚠️ 置 1 却没配 TURN ⇒ 一个 candidate 都产不出来 ⇒ 永远连不上。
     *    `wrtc_ice_configure()` 会拒绝这种组合并回退到 all。*/
    int32_t  b_webrtc_ice_relay;

    /* ---- ★★ WebSocket 反向信令（公网访问，2026-11-01）----
     *
     * @par 为何需要
     *   板子的信令是 HTTP **server**（`:8000`），在 NAT 后。
     *   公网浏览器**连不上它** ⇒ SDP 换不了 ⇒ TURN 再好也用不上。
     *   让板子**主动连出去**（所有 NAT 都允许出向），信令就通了。
     *
     * @par 配置方式
     *   --webrtc-ws ws://<服务器IP>:8443/ws
     *   --webrtc-ws-token <预共享密钥>
     *   --webrtc-ws-id cam-01
     *   --webrtc-ws-ca /userdata/webrtc/srv.crt   （wss:// 时必需）
     *
     * ★ 三项都配置**才会启用**；不配则完全保持局域网模式
     *   （与改造前行为一致，零风险）。
     *
     * ⚠️⚠️ 本板**没有 `/etc/resolv.conf`（实测）⇒ 填域名必然失败**。
     *   当前请用 **IP**。*/
    char     str_webrtc_ws[256];

    /** 设备预共享密钥（★ 日志会打码）*/
    char     str_webrtc_ws_token[128];

    /** 设备 ID（服务器用它路由 offer）*/
    char     str_webrtc_ws_id[64];

    /** CA 证书路径（PEM）。仅 `wss://` 需要，空串 = 不指定
     *
     * ★ 本板 rootfs **没有 ca-certificates 包**（`/etc/ssl/certs/`
     *   目录都不存在）⇒ curl 零信任根 ⇒ wss 必然握手失败。
     *   把服务端自签证书推到板子，这里指向它即可。
     *
     * ⚠️ 服务端重签证书后，这份**必须**同步更新。*/
    char     str_webrtc_ws_ca[256];

    /* ⚠️ 【已移除】2026-10-09 —— 旧 WebRTC 配置项
     *
     *   原字段（已删除）：b_webrtc_enable / u16_webrtc_udp_port /
     *   u16_webrtc_http_port / str_webrtc_cert / str_webrtc_key /
     *   str_webrtc_ip / str_webrtc_sprop / str_webrtc_static_dir
     *
     *   ⇒ GStreamer webrtcbin 的配置项将在接入时重新设计，
     *     不直接复用（端口/证书的含义与用法不同：
     *     webrtcbin 自己管 ICE 端口，不需要我们指定 udp_port）。
     *
     *   ★ 注意【保留】的项：b_sub_encode_enable / u32_sub_bitrate_kbps /
     *     u32_sub_bps_min —— 它们是通用基础设施（一采多编），
     *     GStreamer 方案同样需要（BWE 不能污染录像码率）。
     * ================================================================ */

    /* ---- 录像 ---- */
    int32_t  b_record_enable;                     /**< 是否开启常录 */

    /** 录像目录（须已存在且可写，见 MEDIA_RECORD_DIR_DEFAULT 的说明）*/
    char     str_record_dir[MEDIA_CERT_PATH_MAX];

    uint32_t u32_record_seg_sec;                  /**< 单段时长（秒）*/
    uint32_t u32_record_max_mb;                   /**< 空间配额（MB），0 = 默认 */

    /* ---- 移动侦测 ----
     * ★ 常开（无启动参数，2026-11-15 起）。字段保留但恒为 1。
     *
     *   它现在是 NPU 目标检测的触发源 —— NPU 的推理循环就跑在
     *   motion 线程里（复用同一帧，省一份帧池）。所以"关掉 motion"
     *   等于连 NPU 一起关，而这件事没有任何理由要做：
     *   motion 本身只要 0.13ms/帧。 */
    int32_t  b_motion_enable;                     /**< 恒为 1（常开）*/
    uint32_t u32_motion_width;                    /**< 侦测灰度图宽度 */
    uint32_t u32_motion_fps;                      /**< 侦测处理帧率 */

    /* ---- NPU 目标检测 ---
     * ★★ 没有"是否启用"的字段：本功能随固件常开（2026-11-15 起）。
     *
     *    它以前是个 --npu 开关。实践下来那个开关只有一个效果：
     *    功能装着、参数没传、于是永远不跑，而除了日志里一行
     *    "npu=OFF" 之外没有任何提示。核心能力不该是可选件。
     *
     *    下面的取值是【模型自身的属性】，不是用户选项 ——
     *    换模型时改 media_config.h 里的 MEDIA_NPU_*_DEFAULT 常量，
     *    而不是加一个运行时参数。*/
    char     str_npu_model[256];                  /**< .rknn 模型路径 */
    uint32_t u32_npu_in_w;                        /**< 模型输入宽 */
    uint32_t u32_npu_in_h;                        /**< 模型输入高 */
    int32_t  s32_npu_ncls;                        /**< 类别数 */
    float    f32_npu_conf;                        /**< 置信度阈值 */

    /** 启动时两处都没找到模型文件（只在日志里报警，不阻止启动）
     *  ★ 由媒体配置层填写，pipeline 据此告知用户"为什么没有目标检测"。*/
    int32_t  b_npu_model_missing;

    /* ---- 事件录像 ----
     * ★ 依赖移动侦测作为触发源：b_motion_enable 为 0 时本项无效
     *   （media_pipeline 会拒绝并打日志说明原因）。*/
    int32_t  b_event_rec_enable;                  /**< 是否开启事件录像 */
    uint32_t u32_event_pre_sec;                   /**< 预录秒数 */
    uint32_t u32_event_min_sec;                   /**< 最短事件秒数 */
    uint32_t u32_event_max_sec;                   /**< 最长事件秒数 */
    uint32_t u32_event_idle_sec;                  /**< 移动停止后延录秒数 */
    /* ---- 子编码通道（风控通道：给"会被网络反馈调码率"的那一路用）----
     * ★★ 开启后：主通道（固定码率）服务 RTSP+录像，
     *    子通道（受拥塞控制调码率）服务 WebRTC。
     *    两者完全隔离，网络拥塞不再影响录像画质。*/
    int32_t  b_sub_encode_enable;                 /**< 是否开启子编码 */
    uint32_t u32_sub_bitrate_kbps;                /**< 子通道初始码率 */
    uint32_t u32_sub_bps_min;                     /**< 子通道码率下限（bps）*/

    /** 子通道码率自动扫描周期（秒）；0 = 不开。
     *  ★ 诊断用：现场自证「网络拥塞不影响录像画质」。
     *    开启后子路码率循环 100% → 50% → 15% → 100%，
     *    看日志 aux-sub 行的 main out 增速是否恒定即可判定。
     *  ★ 需配合 --sub-encode 使用（无子通道则无从扫描）。*/
    uint32_t u32_bps_sweep_sec;
} media_config_t;

/* ================================================================
 * 3. 接口
 * ================================================================ */

/**
 * @brief   装载配置：先填默认值，再用命令行参数覆盖
 * @param   pst_config  输出，不可为 NULL
 * @param   u32_argc    命令行参数个数
 * @param   past_argv   命令行参数数组
 * @return  0:  成功
 *          -1:  参数错误（pst_config 为 NULL）
 *          -2:  请求了 --help（调用方应直接退出）
 *          -3:  某个参数取值非法（已用 CAM_LOG 说明原因）
 * @note    位置参数顺序（与 rtsp_test 一致，便于对照）：
 *              media_main [device] [width] [height] [fps] [kbps] [port]
 *          尾部多出的参数被忽略 —— 让脚本能一次写全而不必按版本调整。
 */
/**
 * @brief   解析 TLS 证书的 SAN（留空则自动探测本机 IP）
 *
 * @return  0: 已确定; 非 0: 探测失败（调用方应放弃启用 HTTPS）
 *
 * @note    ★ 为什么用"自动探测"作为默认：
 *            板子 IP 可能变（DHCP），写死一个 IP 很容易忘改 ——
 *            而 SAN 不匹配时浏览器**连警告都不给，直接拒绝**，
 *            现象是"HTTPS 完全连不上"，很难联想到是 SAN 的问题。
 *
 *          ⚠️ 必须在**启用 TLS 之前**调用，否则证书已经按空 SAN 生成了。
 *          ★ 探测会把结果写回 str_webrtc_tls_san，并打印出来。
 */
int32_t media_config_resolve_tls_san(media_config_t *pst_config);

int32_t media_config_load(media_config_t *pst_config,
                          int32_t s32_argc,
                          char *past_argv[]);

/**
 * @brief   把生效配置打印一遍
 * @param   pst_config  配置，不可为 NULL
 * @note    启动时打印一次：配置错了的第一现场证据就是这行日志。
 */
void media_config_print(const media_config_t *pst_config);

#ifdef __cplusplus
}
#endif

#endif /* MEDIA_CONFIG_H_ */
