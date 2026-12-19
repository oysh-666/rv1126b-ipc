/**
 * @file    media_config.c
 * @brief   媒体进程运行参数装载
 * @author  oysh
 * @date    2026-09-18
 */

#define _GNU_SOURCE

#include "src/media/media_config.h"

/* ★ 自动探测本机 IP 需要（作为自签证书的 SAN）*/
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "lib/log/cam_log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================
 * 内部：单个整型参数的解析
 * ================================================================ */

/**
 * @brief   解析一个十进制正整数
 * @return  0: 成功; -1: 非法（非数字、为 0、或超出上限）
 * @note    ★ 不接受 0：本项目所有数值参数（宽/高/帧率/码率/端口/容量）
 *            取 0 都无意义，一律判为非法，避免"静默用默认值"的迷惑行为。
 *          ★ 用 strtoul 而非 atoi：atoi 无法区分 "abc" 和 "0"。
 */
static int32_t parse_u32(const char *str_text, uint32_t u32_max,
                         uint32_t *pu32_out)
{
    char     *p_str_end = NULL;
    unsigned long u64_value;

    if ((NULL == str_text) || ('\0' == str_text[0]))
    {
        return -1;
    }

    u64_value = strtoul(str_text, &p_str_end, 10);

    if ((NULL == p_str_end) || ('\0' != *p_str_end))
    {
        return -1;
    }

    if ((0ul == u64_value) || (u64_value > (unsigned long)u32_max))
    {
        return -1;
    }

    *pu32_out = (uint32_t)u64_value;

    return 0;
}

/* ================================================================
 * 内部：NPU 模型路径的两级解析
 * ================================================================ */

/**
 * @brief   选出实际要用的模型路径
 * @param   psz_out   输出缓冲
 * @param   st_size   缓冲大小
 * @return  0 = 找到了可用模型；-1 = 两处都没有
 *
 * ★ 顺序：/userdata 覆盖 → 固件内置。
 *   "明确推上来的那个"优先，这样重训模型后不用重新烧固件。
 *
 * ★ 为什么用 access(R_OK) 而不是 fopen：
 *   只需要"可读"，不需要真的打开解析。而且 access 不会因为
 *   设备忙/权限之外的奇怪原因失败 —— 我们不希望把文件系统
 *   的瞬时问题误判成"没有模型"从而静默降级。
 *   ⚠️ 真正的内容校验（RKNN 头、输入尺寸、输出个数）在
 *      npu_detector_create 里做 —— 这里只负责"选路径"。
 */
static int32_t resolve_npu_model(char *psz_out, size_t st_size)
{
    if ((NULL == psz_out) || (st_size < 2u))
    {
        return -1;
    }

    if (0 == access(MEDIA_NPU_MODEL_OVERRIDE, R_OK))
    {
        (void)snprintf(psz_out, st_size, "%s", MEDIA_NPU_MODEL_OVERRIDE);
        return 0;
    }

    if (0 == access(MEDIA_NPU_MODEL_BUILTIN, R_OK))
    {
        (void)snprintf(psz_out, st_size, "%s", MEDIA_NPU_MODEL_BUILTIN);
        return 0;
    }

    /* 两处都没有：仍填内置路径（日志里能看到"它本该在哪"），
     * 由 pipeline 决定降级。不在这里报错 ——
     * 没有模型不该让整个媒体进程起不来。*/
    (void)snprintf(psz_out, st_size, "%s", MEDIA_NPU_MODEL_BUILTIN);
    return -1;
}

/* ================================================================
 * 默认值
 * ================================================================ */

static void config_set_defaults(media_config_t *pst_config)
{
    (void)memset(pst_config, 0, sizeof(*pst_config));

    (void)snprintf(pst_config->str_device, sizeof(pst_config->str_device),
                   "%s", MEDIA_DEVICE_DEFAULT);
    pst_config->u32_width             = MEDIA_WIDTH_DEFAULT;
    pst_config->u32_height            = MEDIA_HEIGHT_DEFAULT;
    pst_config->u32_fps               = MEDIA_FPS_DEFAULT;
    pst_config->u32_buffer_count      = MEDIA_BUFFER_COUNT_DEFAULT;
    pst_config->u32_pool_slots        = MEDIA_POOL_SLOTS_DEFAULT;

    pst_config->u32_bitrate_kbps      = MEDIA_BITRATE_KBPS_DEFAULT;
    pst_config->s32_is_h265           = 0;

    (void)snprintf(pst_config->str_iq_path, sizeof(pst_config->str_iq_path),
                   "%s", MEDIA_IQ_PATH_DEFAULT);

    pst_config->u32_queue_slots       = MEDIA_QUEUE_SLOTS_DEFAULT;
    pst_config->u32_queue_frame_bytes = MEDIA_QUEUE_FRAME_BYTES_DEFAULT;

    pst_config->u16_rtsp_port         = MEDIA_RTSP_PORT_DEFAULT;
    (void)snprintf(pst_config->str_stream_path,
                   sizeof(pst_config->str_stream_path),
                   "%s", MEDIA_STREAM_PATH_DEFAULT);

    /* ---- WebRTC（GStreamer 桥接）----
     * ★ 默认【关】：需要通过 --webrtc 显式开启，且要求子编码通道也开
     *   （否则 BWE 会污染录像码率 —— 见 pipeline_setup_wrtc 的说明）。*/
    pst_config->b_webrtc_enable      = 0;
    pst_config->u16_webrtc_http_port = MEDIA_WRTC_HTTP_PORT_DEFAULT;
    (void)snprintf(pst_config->str_webrtc_static_dir,
                   sizeof(pst_config->str_webrtc_static_dir),
                   "%s", MEDIA_WRTC_STATIC_DIR_DEFAULT);

    /* ★ 音频上行默认【开】—— 但仅在 --webrtc 也开时才有意义
     *   （bridge 没建就不会有音频分支）。
     * ⚠️ 二进制里默认开、产品上通常要默认为关：
     *   监控设备"默认开麦"是隐私红线。当前阶段以能跑通对讲为优先，
     *   用 --no-webrtc-audio 关闭。*/
    pst_config->b_webrtc_audio_enable = 1;

    /* ★ AEC 默认【开】：扬声器一开、AEC 一关，必然啸叫。
     * ★ 滤波器默认 240ms —— 见 media_config.h 里的调参说明：
     *   先保证“消得掉”（正确性），再用日志里的实测延迟往下压（性能）。*/
    pst_config->b_webrtc_aec_enable    = 1;
    pst_config->u32_webrtc_aec_filter_ms = 240u;

    /* ★ HTTPS 默认【关】—— 见 media_config.h 的说明：
     *   开了要用 https:// 访问，自签证书会让桌面浏览器跳警告；
     *   桌面调试用 http 更顺手，手机测试时才加 --webrtc-tls。*/
    pst_config->b_webrtc_tls_enable = 0;
    (void)snprintf(pst_config->str_webrtc_tls_dir,
                   sizeof(pst_config->str_webrtc_tls_dir),
                   "%s", MEDIA_WRTC_TLS_DIR_DEFAULT);
    pst_config->str_webrtc_tls_san[0] = '\0';   /* 空 = 自动探测 */

    /* ★★ 扬声器下行默认【关】—— 这个开关一开板子扬声器会物理出声，
     *    对一个 24 小时在线的监控设备是很奇怪的行为。必须显式启用。*/
    pst_config->b_webrtc_speaker_enable     = 0;
    pst_config->u32_webrtc_speaker_volume   = 0u;   /* 0 = 用默认 100% */
    pst_config->str_webrtc_speaker_device[0] = '\0'; /* 空 = ALSA "default" */

    /* ⚠️ 【已移除】2026-10-09 —— 旧 WebRTC 默认值
     *   （b_webrtc_enable / u16_webrtc_udp_port / 证书路径 /
     *    本机 IP / sprop / static 目录）
     *   手写栈已归档，GStreamer webrtcbin 的默认值将在接入时设计。
     *
     *   ★ 保留一条经验（它换实现也成立）：
     *     本机 IP 必须由调用方【显式给】，不要自动探测 ——
     *     板子有 eth0 + usb0(adb 网段)，自动探测很可能拿到
     *     浏览器访问不到的那个地址，且报错在浏览器侧，极难查。*/

    /* ---- 录像 ----
     * ★ 默认【关】。理由：录像依赖 SD 卡已挂载且目录已建好，
     *   而默认开会让"板子没插卡"表现为启动即报错，容易被误认为
     *   是程序问题。需要时用 --record 显式开启。
     *   这也是安防产品的常见默认（有的型号默认关本地录像）。*/
    pst_config->b_record_enable = 0;
    (void)snprintf(pst_config->str_record_dir,
                   sizeof(pst_config->str_record_dir),
                   "%s", MEDIA_RECORD_DIR_DEFAULT);
    pst_config->u32_record_seg_sec = MEDIA_RECORD_SEG_SEC_DEFAULT;
    pst_config->u32_record_max_mb  = MEDIA_RECORD_MAX_MB_DEFAULT;

    /* ---- 移动侦测 ----
     * ★★ 常开（2026-11-15 起），没有 --motion 开关。
     *
     *    它以前是个启动参数，默认关。而 NPU 目标检测的推理循环
     *    就跑在 motion 线程里（复用同一帧，省一份帧池）——
     *    于是 "NPU 默认开启" 实际上是句空话：固件正常开机时
     *    motion 关着，NPU 一次都不会推理，只有在手工传了
     *    --motion 的情况下才看得见效果。
     *
     *    移动侦测本身很便宜（0.13ms/帧），而且它是整个智能分析
     *    的入口。核心能力不该是可选件。*/
    pst_config->b_motion_enable = 1;
    pst_config->u32_motion_width = MEDIA_MOTION_WIDTH_DEFAULT;
    pst_config->u32_motion_fps   = MEDIA_MOTION_FPS_DEFAULT;

    /* ---- NPU 目标检测 ----
     * ★ 常开（没有开关）。下面填的是【模型自身的属性】。
     *
     *   ⚠️ 它的触发源是移动侦测（推理循环就跑在 motion 线程里）。
     *      motion 关着时 pipeline 会跳过创建 NPU 并明确告警 ——
     *      "建了个永远不跑的检测器"比"没建"更难查。*/
    if (0 != resolve_npu_model(pst_config->str_npu_model,
                               sizeof(pst_config->str_npu_model)))
    {
        /* ★ 这里只记一个标志，不打日志、不返回失败：
         *   本函数在很早的阶段执行（cam_log 可能还没初始化），
         *   而且缺模型不该阻止媒体进程启动。
         *   真正的告警在 media_config_print() 里 —— 那时日志已就绪。*/
        pst_config->b_npu_model_missing = 1;
    }
    pst_config->u32_npu_in_w  = MEDIA_NPU_IN_W_DEFAULT;
    pst_config->u32_npu_in_h  = MEDIA_NPU_IN_H_DEFAULT;
    pst_config->s32_npu_ncls  = MEDIA_NPU_NCLS_DEFAULT;
    pst_config->f32_npu_conf  = MEDIA_NPU_CONF_DEFAULT;

    /* ---- 事件录像 ----
     * ★ 默认【关】。理由同侦测：它依赖侦测触发 + 额外的预录内存
     *   （5s × 30fps × 典型码流 ≈ 几 MB），不需要的场景不必付这个成本。*/
    pst_config->b_event_rec_enable = 0;
    pst_config->u32_event_pre_sec  = MEDIA_EVENT_PRE_SEC_DEFAULT;
    pst_config->u32_event_min_sec  = MEDIA_EVENT_MIN_SEC_DEFAULT;
    pst_config->u32_event_max_sec  = MEDIA_EVENT_MAX_SEC_DEFAULT;
    pst_config->u32_event_idle_sec = MEDIA_EVENT_IDLE_SEC_DEFAULT;

    /* ---- 子编码通道 ----
     * ★ 默认【关】：它只在开了 WebRTC 时才有意义（就那一个消费者）。
     *   纯 RTSP 场景开它只会白占一份编码算力和内存。
     *   所以由 --sub-encode 显式开启（由启动脚本在开 WebRTC 时一并给）。
     *   ⚠️ 接 GStreamer webrtcbin 后此项【仍需 ON】—— 理由不变。*/
    pst_config->b_sub_encode_enable = 0;
    pst_config->u32_sub_bitrate_kbps = MEDIA_SUB_BITRATE_KBPS_DEFAULT;
    pst_config->u32_sub_bps_min      = MEDIA_SUB_BPS_MIN;
    pst_config->u32_bps_sweep_sec    = 0u;      /* 默认不扫描 */

    return;
}

/* ================================================================
 * 命令行覆盖
 * ================================================================ */

static void config_print_usage(const char *str_program)
{
    printf("Usage: %s [device] [width] [height] [fps] [kbps] [port]\n",
           str_program);
    printf("\n");
    printf("  device   V4L2 capture node        (default %s)\n",
           MEDIA_DEVICE_DEFAULT);
    printf("  width    capture width            (default %u)\n",
           MEDIA_WIDTH_DEFAULT);
    printf("  height   capture height           (default %u)\n",
           MEDIA_HEIGHT_DEFAULT);
    printf("  fps      capture frame rate       (default %u)\n",
           MEDIA_FPS_DEFAULT);
    printf("  kbps     H.264 target bitrate     (default %u)\n",
           MEDIA_BITRATE_KBPS_DEFAULT);
    printf("  port     RTSP listen port         (default %u)\n",
           MEDIA_RTSP_PORT_DEFAULT);
    printf("\n");
    printf("  --h265        encode H.265 instead of H.264\n");
    printf("  --iq <dir>    IQ tuning files dir (default %s)\n",
           MEDIA_IQ_PATH_DEFAULT);
    printf("  --path <p>    RTSP stream path   (default %s)\n",
           MEDIA_STREAM_PATH_DEFAULT);
    printf("\n");
    printf("  WebRTC (GStreamer webrtcbin)：\n");
    printf("  --webrtc               开启 WebRTC（默认关；需配合 --sub-encode）\n");
    printf("  --webrtc-http-port <p> 信令 HTTP 端口 (default %u)\n",
           MEDIA_WRTC_HTTP_PORT_DEFAULT);
    printf("  --webrtc-static <dir>  网页目录 (default %s)\n",
           MEDIA_WRTC_STATIC_DIR_DEFAULT);
    printf("  --no-webrtc-audio      关闭音频上行（默认开：麦克风→浏览器）\n");
    printf("                         ⚠️ 开麦有隐私含义，产品化时应默认关\n");
    printf("  --webrtc-speaker       开启扬声器下行（默认关：浏览器麦克风→扬声器）\n");
    printf("                         ⚠️ ⚠️ 会让板子扬声器【物理出声】！\n");
    printf("  --webrtc-speaker-volume <0-100>  扬声器软件增益 (default 100)\n");
    printf("  --webrtc-speaker-device <dev>    ALSA 播放设备 (default \"default\")\n");
    printf("  --no-webrtc-aec        关闭回声消除（默认开：扬声器一开就必须有）\n");
    printf("  --webrtc-tls           启用 HTTPS（默认关：需要手机开麦时才用）\n");
    printf("                         ⚠️ 开了之后必须用 https:// 访问！\n");
    printf("  --webrtc-tls-dir <dir> 证书目录 (default %s)\n",
           MEDIA_WRTC_TLS_DIR_DEFAULT);
    printf("  --webrtc-tls-san <ip>  证书标识 (default: 自动探测本机 IP)\n");
    printf("                         ★ 必须与浏览器里输入的地址一致\n");
    printf("\n");
    printf("  公网访问（STUN/TURN）：\n");
    printf("  --webrtc-stun <url>    STUN 服务器，如 stun://1.2.3.4:3478\n");
    printf("                         也可只写 1.2.3.4:3478（自动补 stun://）\n");
    printf("                         ★★ 本板没有 DNS（/etc/resolv.conf 不存在），\n");
    printf("                            填域名会静默失败 ⇒ 当前请用 IP\n");
    printf("  --webrtc-turn <url>    TURN 服务器，如 turn://user:pass@1.2.3.4:3478\n");
    printf("                         ★ 密码里的特殊字符需 URL 转义（日志会脱敏）\n");
    printf("  --webrtc-ice-relay     强制只走 TURN 中继（用于验证 TURN 真能用）\n");
    printf("                         ⚠️ 必须同时配 --webrtc-turn，否则连不上\n");
    printf("\n");
    printf("  公网访问（WebSocket 反向信令）：\n");
    printf("  --webrtc-ws <url>      信令服务器，如 ws://1.2.3.4:8443/ws\n");
    printf("                         ★★ 板子主动连出去（不需要公网 IP）\n");
    printf("                            解决了“公网浏览器连不上板子 :8000”的问题\n");
    printf("                         ★ 本板无 DNS ⇒ 填 IP；wss:// 需正式证书\n");
    printf("  --webrtc-ws-token <t>  设备预共享密钥（日志会打码）\n");
    printf("  --webrtc-ws-id <id>    设备 ID，如 cam-01（多台设备必须不同）\n");
    printf("  --webrtc-ws-ca <path>  CA 证书；wss:// 时必需，如 /userdata/webrtc/srv.crt\n");
    printf("                         ★ 三项都配才启用；不配则纯局域网模式\n");
    printf("\n");
    printf("  --aec-filter-ms <n>    AEC 自适应滤波器跨度 (default 240 ms)\n");
    printf("                         ★★ 关键参数：必须 ≥ 真实回声延迟，\n");
    printf("                            否则 AEC 完全失效。\n");
    printf("                         调法：看日志里每秒一行的\n");
    printf("                         「AEC: ... 实测回声延迟=X ms」，\n");
    printf("                         把它设成 X 的 1.5~2 倍。\n");
    printf("\n");
    printf("  录像（P1）：\n");
    printf("  --record                开启常录（默认关）\n");
    printf("  --record-dir <dir>      录像目录，须已存在 (default %s)\n",
           MEDIA_RECORD_DIR_DEFAULT);
    printf("                          ★ 根是只读 squashfs，SD 卡挂在 /mnt，\n");
    printf("                            目录要由 init 脚本先建好\n");
    printf("  --record-seg <sec>      单段时长 (default %u)\n",
           MEDIA_RECORD_SEG_SEC_DEFAULT);
    printf("  --record-max-mb <mb>    空间配额，0 = 默认 20480MB（20GB）\n");
    printf("\n");
    printf("  移动侦测（常开，无开关）：\n");
    printf("  --motion-width <w>      侦测灰度图宽 (default %u，RGA 缩放)\n",
           MEDIA_MOTION_WIDTH_DEFAULT);
    printf("  --motion-fps <f>        侦测处理帧率 (default %u)\n",
           MEDIA_MOTION_FPS_DEFAULT);
    printf("\n");
    printf("  NPU 目标检测（常开，无开关）：\n");
    printf("    模型查找顺序：\n");
    printf("      ① %s  (现场覆盖，可写)\n", MEDIA_NPU_MODEL_OVERRIDE);
    printf("      ② %s  (固件内置)\n", MEDIA_NPU_MODEL_BUILTIN);
    printf("    输入 %ux%u, %d 类, conf %.2f\n",
           MEDIA_NPU_IN_W_DEFAULT, MEDIA_NPU_IN_H_DEFAULT,
           MEDIA_NPU_NCLS_DEFAULT, (double)MEDIA_NPU_CONF_DEFAULT);
    printf("    触发源是移动侦测；不区分类别，任何目标都算\n");
    printf("\n");
    printf("  事件录像（P1）：\n");
    printf("  --event-rec             开启事件录像（默认关）\n");
    printf("  --event-pre <sec>       预录秒数（事件前这么多秒）(default %u)\n",
           MEDIA_EVENT_PRE_SEC_DEFAULT);
    printf("  --event-min <sec>       最短事件时长 (default %u)\n",
           MEDIA_EVENT_MIN_SEC_DEFAULT);
    printf("  --event-max <sec>       最长事件时长，连续移动会被切段 (default %u)\n",
           MEDIA_EVENT_MAX_SEC_DEFAULT);
    printf("  --event-idle <sec>      移动停止后延录 (default %u)\n",
           MEDIA_EVENT_IDLE_SEC_DEFAULT);
    printf("\n");
    printf("  子编码通道（WebRTC 专用，隔离拥塞与录像质量）：\n");
    printf("  --sub-encode            开启子编码（默认关）\n");
    printf("                          ★ 开启后：主通道固定码率 → RTSP+录像\n");
    printf("                            子通道受 GCC 控制 → 只给 WebRTC\n");
    printf("  --sub-bitrate <kbps>    子通道初始码率 (default %u)\n",
           MEDIA_SUB_BITRATE_KBPS_DEFAULT);
    printf("  --sub-bps-min <bps>     子通道码率下限 (default %u)\n",
           MEDIA_SUB_BPS_MIN);
    printf("  --bps-sweep <sec>       子码率自动扫描周期（诊断用，默认关）\n");
    printf("                          ★ 现场自证：扫描时主路输出速率应恒定\n");
    printf("\n");
    printf("Play: ffplay -rtsp_transport tcp rtsp://<board-ip>:<port>%s\n",
           MEDIA_STREAM_PATH_DEFAULT);

    return;
}

/**
 * @brief   解析 --iq / --path 这类"带值选项"
 * @return  0:  成功
 *          -1:  选项后面没跟值
 *          -2:  值超长
 */
static int32_t parse_string_option(char *past_argv[], int32_t s32_argc,
                                   int32_t s32_index, char *str_out,
                                   size_t u64_out_size)
{
    const char *str_value;

    if ((s32_index + 1) >= s32_argc)
    {
        return -1;
    }

    str_value = past_argv[s32_index + 1];

    if (strlen(str_value) >= u64_out_size)
    {
        return -2;
    }

    (void)snprintf(str_out, u64_out_size, "%s", str_value);

    return 0;
}


/* ================================================================
 * 本机 IP 探测（自签证书的 SAN 用）
 *
 * ★★ 为什么用"连一个 UDP 地址再问自己"而不是 getifaddrs：
 *    · getifaddrs 能列出所有网卡，但**选不出"对的那个"** ——
 *      板子上可能有 lo / eth0 / wlan0 / docker0 / usb0 等等，
 *      到底浏览器从哪个地址访问是不确定的。
 *    · "connect 一个外部地址再 getsockname" 让**内核的路由表**
 *      来回答"我出去时用哪个源地址"—— 这正是浏览器进来的那个地址
 *      （局域网内对称）。
 *
 * ⚠️ UDP connect **不发任何包**（只是设置对端并绑定路由），
 *    所以这个函数不需要网络可达、不产生流量。
 *    地址选 RFC5737 的文档保留段（192.0.2.1）——
 *    它保证不会被真的路由出去，也不依赖 DNS。
 * ================================================================ */
static int32_t detect_local_ip(char *psz_out, uint32_t u32_out_size)
{
    int32_t                s32_fd;
    struct sockaddr_in     st_dst;
    struct sockaddr_in     st_me;
    socklen_t              st_len = sizeof(st_me);
    int32_t                s32_ret = -1;

    if ((NULL == psz_out) || (u32_out_size < 16u))
    {
        return -1;
    }
    psz_out[0] = '\0';

    s32_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (s32_fd < 0)
    {
        return -1;
    }

    (void)memset(&st_dst, 0, sizeof(st_dst));
    st_dst.sin_family      = AF_INET;
    st_dst.sin_port        = htons(9);      /* discard 端口，不会真的连 */
    (void)inet_pton(AF_INET, "192.0.2.1", &st_dst.sin_addr);

    if (0 == connect(s32_fd, (struct sockaddr *)&st_dst, sizeof(st_dst)))
    {
        (void)memset(&st_me, 0, sizeof(st_me));
        if (0 == getsockname(s32_fd, (struct sockaddr *)&st_me, &st_len))
        {
            if (NULL != inet_ntop(AF_INET, &st_me.sin_addr, psz_out,
                                  (socklen_t)u32_out_size))
            {
                s32_ret = 0;
            }
        }
    }

    (void)close(s32_fd);

    return s32_ret;
}

int32_t media_config_resolve_tls_san(media_config_t *pst_config)
{
    if (NULL == pst_config)
    {
        return -1;
    }

    /* 用户显式给了就用用户的 —— 不覆盖 */
    if ('\0' != pst_config->str_webrtc_tls_san[0])
    {
        return 0;
    }

    if (0 != detect_local_ip(pst_config->str_webrtc_tls_san,
                             (uint32_t)sizeof(pst_config->str_webrtc_tls_san)))
    {
        CAM_LOG_ERR("!! cannot auto-detect local IP - pass --webrtc-tls-san <ip> explicitly."
                " With a wrong cert SAN, browsers reject the connection"
                " outright (not even a warning)");
        return -2;
    }

    CAM_LOG("TLS cert SAN auto-detected as %s (use --webrtc-tls-san for another addr)",
            pst_config->str_webrtc_tls_san);

    return 0;
}

int32_t media_config_load(media_config_t *pst_config,
                          int32_t s32_argc,
                          char *past_argv[])
{
    int32_t  s32_position = 0;
    int32_t  s32_index;
    uint32_t u32_value;

    if (NULL == pst_config)
    {
        return -1;
    }

    config_set_defaults(pst_config);

    for (s32_index = 1; s32_index < s32_argc; s32_index++)
    {
        const char *str_argument = past_argv[s32_index];

        /* ---- 选项 ---- */
        if (0 == strcmp(str_argument, "--help") || 0 == strcmp(str_argument, "-h"))
        {
            config_print_usage(past_argv[0]);
            return -2;
        }

        if (0 == strcmp(str_argument, "--h265"))
        {
            pst_config->s32_is_h265 = 1;
            continue;
        }

        if (0 == strcmp(str_argument, "--iq"))
        {
            if (0 != parse_string_option(past_argv, s32_argc, s32_index,
                                         pst_config->str_iq_path,
                                         sizeof(pst_config->str_iq_path)))
            {
                CAM_LOG("--iq needs a path argument shorter than %zu bytes",
                        sizeof(pst_config->str_iq_path));
                return -3;
            }
            s32_index++;
            continue;
        }

        if (0 == strcmp(str_argument, "--path"))
        {
            if (0 != parse_string_option(past_argv, s32_argc, s32_index,
                                         pst_config->str_stream_path,
                                         sizeof(pst_config->str_stream_path)))
            {
                CAM_LOG("--path needs a path argument shorter than %zu bytes",
                        sizeof(pst_config->str_stream_path));
                return -3;
            }
            s32_index++;
            continue;
        }

        /* ---- WebRTC（GStreamer 桥接）---- */
        if (0 == strcmp(str_argument, "--webrtc"))
        {
            pst_config->b_webrtc_enable = 1;
            continue;
        }

        if (0 == strcmp(str_argument, "--webrtc-http-port"))
        {
            if (0 != parse_u32(past_argv[s32_index + 1], 65535u, &u32_value))
            {
                CAM_LOG("bad --webrtc-http-port value");
                return -3;
            }
            pst_config->u16_webrtc_http_port = (uint16_t)u32_value;
            s32_index++;
            continue;
        }

        if (0 == strcmp(str_argument, "--webrtc-static"))
        {
            if (0 != parse_string_option(past_argv, s32_argc, s32_index,
                                         pst_config->str_webrtc_static_dir,
                                         sizeof(pst_config->str_webrtc_static_dir)))
            {
                CAM_LOG("--webrtc-static path too long");
                return -3;
            }
            s32_index++;
            continue;
        }

        /* ---- 音频上行开关（Phase D）----
         * ★ 只提供"关"的选项：默认就是开，再给个 --webrtc-audio
         *   会让人误以为"默认关、需要显式开"。*/
        if (0 == strcmp(str_argument, "--no-webrtc-audio"))
        {
            pst_config->b_webrtc_audio_enable = 0;
            continue;
        }

        /* ---- 回声消除（Phase F）---- */
        if (0 == strcmp(str_argument, "--no-webrtc-aec"))
        {
            pst_config->b_webrtc_aec_enable = 0;
            continue;
        }
        if (0 == strcmp(str_argument, "--aec-filter-ms"))
        {
            if (0 != parse_u32(past_argv[s32_index + 1], 1000u, &u32_value))
            {
                CAM_LOG("bad --aec-filter-ms value (1..1000)");
                return -3;
            }
            pst_config->u32_webrtc_aec_filter_ms = u32_value;
            s32_index++;
            continue;
        }

        /* ---- HTTPS（信令服务）---- */
        if (0 == strcmp(str_argument, "--webrtc-tls"))
        {
            pst_config->b_webrtc_tls_enable = 1;
            continue;
        }
        if (0 == strcmp(str_argument, "--webrtc-tls-dir"))
        {
            if (0 != parse_string_option(past_argv, s32_argc, s32_index,
                                         pst_config->str_webrtc_tls_dir,
                                         sizeof(pst_config->str_webrtc_tls_dir)))
            {
                CAM_LOG("--webrtc-tls-dir path too long");
                return -3;
            }
            s32_index++;
            continue;
        }
        if (0 == strcmp(str_argument, "--webrtc-tls-san"))
        {
            /* ★ SAN 必须与浏览器里输入的【地址】对得上 ——
             *   写 IP 就用 https://IP:port 访问，
             *   写域名就用 https://域名:port（域名还要能解析到板子）。*/
            if (0 != parse_string_option(past_argv, s32_argc, s32_index,
                                         pst_config->str_webrtc_tls_san,
                                         sizeof(pst_config->str_webrtc_tls_san)))
            {
                CAM_LOG("--webrtc-tls-san too long");
                return -3;
            }
            s32_index++;
            continue;
        }

        /* ---- 扬声器下行（Phase E）----
         * ★ 默认关，所以要提供"开"的选项（与上面相反）。*/
        if (0 == strcmp(str_argument, "--webrtc-speaker"))
        {
            pst_config->b_webrtc_speaker_enable = 1;
            continue;
        }
        if (0 == strcmp(str_argument, "--webrtc-speaker-volume"))
        {
            /* ★ 复用外层已声明的 u32_value（本函数里所有数字选项共用它）
             *   —— 再声明一次会撞 -Wshadow。*/
            if (0 != parse_u32(past_argv[s32_index + 1], 100u, &u32_value))
            {
                CAM_LOG("bad --webrtc-speaker-volume value (0..100)");
                return -3;
            }
            pst_config->u32_webrtc_speaker_volume = u32_value;
            s32_index++;
            continue;
        }
        if (0 == strcmp(str_argument, "--webrtc-speaker-device"))
        {
            if (0 != parse_string_option(past_argv, s32_argc, s32_index,
                                         pst_config->str_webrtc_speaker_device,
                                         sizeof(pst_config->str_webrtc_speaker_device)))
            {
                CAM_LOG("--webrtc-speaker-device path too long");
                return -3;
            }
            s32_index++;
            continue;
        }

        /* ---- ★★ STUN / TURN（公网访问）----
         *
         * ★ 默认都为空 = 局域网直连模式（与改造前行为完全一致）。
         *   只有显式配置才会向公网探测。*/
        if (0 == strcmp(str_argument, "--webrtc-stun"))
        {
            if (0 != parse_string_option(past_argv, s32_argc, s32_index,
                                         pst_config->str_webrtc_stun,
                                         sizeof(pst_config->str_webrtc_stun)))
            {
                CAM_LOG("--webrtc-stun value too long");
                return -3;
            }
            s32_index++;
            continue;
        }
        if (0 == strcmp(str_argument, "--webrtc-turn"))
        {
            if (0 != parse_string_option(past_argv, s32_argc, s32_index,
                                         pst_config->str_webrtc_turn,
                                         sizeof(pst_config->str_webrtc_turn)))
            {
                CAM_LOG("--webrtc-turn value too long");
                return -3;
            }
            s32_index++;
            continue;
        }
        if (0 == strcmp(str_argument, "--webrtc-ice-relay"))
        {
            /* ★ 强制 relay：用于**验证 TURN 真的能用**。
             *   设为 1 时局域网 host candidate 也被排除，
             *   能出画面就证明媒体确实经过了 TURN 服务器。*/
            pst_config->b_webrtc_ice_relay = 1;
            continue;
        }

        /* ---- ★★ WebSocket 反向信令（公网访问）----
         *
         * ★ 三项都填才启用；缺 id 或 url 就不启用（由 setup 处判断）。
         *   不启用时完全是局域网模式，与改造前一致。*/
        if (0 == strcmp(str_argument, "--webrtc-ws"))
        {
            if (0 != parse_string_option(past_argv, s32_argc, s32_index,
                                         pst_config->str_webrtc_ws,
                                         sizeof(pst_config->str_webrtc_ws)))
            {
                CAM_LOG("--webrtc-ws value too long");
                return -3;
            }
            s32_index++;
            continue;
        }
        if (0 == strcmp(str_argument, "--webrtc-ws-token"))
        {
            if (0 != parse_string_option(past_argv, s32_argc, s32_index,
                                         pst_config->str_webrtc_ws_token,
                                         sizeof(pst_config->str_webrtc_ws_token)))
            {
                CAM_LOG("--webrtc-ws-token value too long");
                return -3;
            }
            s32_index++;
            continue;
        }
        if (0 == strcmp(str_argument, "--webrtc-ws-id"))
        {
            if (0 != parse_string_option(past_argv, s32_argc, s32_index,
                                         pst_config->str_webrtc_ws_id,
                                         sizeof(pst_config->str_webrtc_ws_id)))
            {
                CAM_LOG("--webrtc-ws-id value too long");
                return -3;
            }
            s32_index++;
            continue;
        }
        if (0 == strcmp(str_argument, "--webrtc-ws-ca"))
        {
            /* ★ 只在 wss:// 下需要；ws:// 给了也忽略（wrtc_ws_create 会提示）*/
            if (0 != parse_string_option(past_argv, s32_argc, s32_index,
                                         pst_config->str_webrtc_ws_ca,
                                         sizeof(pst_config->str_webrtc_ws_ca)))
            {
                CAM_LOG("--webrtc-ws-ca value too long");
                return -3;
            }
            s32_index++;
            continue;
        }

        /* ---- 录像 ---- */
        if (0 == strcmp(str_argument, "--record"))
        {
            pst_config->b_record_enable = 1;
            continue;
        }


        if (0 == strcmp(str_argument, "--record-dir"))
        {
            if (0 != parse_string_option(past_argv, s32_argc, s32_index,
                                         pst_config->str_record_dir,
                                         sizeof(pst_config->str_record_dir)))
            {
                CAM_LOG("--record-dir needs a valid path");
                return -3;
            }
            s32_index++;
            continue;
        }

        if (0 == strcmp(str_argument, "--record-seg"))
        {
            if (0 != parse_u32(past_argv[s32_index + 1], 86400u, &u32_value))
            {
                CAM_LOG("bad --record-seg (seconds): %s",
                        past_argv[s32_index + 1]);
                return -3;
            }
            pst_config->u32_record_seg_sec = u32_value;
            s32_index++;
            continue;
        }

        if (0 == strcmp(str_argument, "--record-max-mb"))
        {
            /* ★ 这里允许 0（= 用 recorder 内部默认 20GB），
             *   所以不能用 parse_u32（它拒绝 0）。*/
            {
                char *p_str_end = NULL;
                unsigned long u64_value;

                u64_value = strtoul(past_argv[s32_index + 1], &p_str_end, 10);
                if ((NULL == p_str_end) || ('\0' != *p_str_end) ||
                    (u64_value > 1000000ul))
                {
                    CAM_LOG("bad --record-max-mb: %s", past_argv[s32_index + 1]);
                    return -3;
                }
                pst_config->u32_record_max_mb = (uint32_t)u64_value;
            }
            s32_index++;
            continue;
        }

        /* ---- 移动侦测 ----
         * ★ 没有 --motion 开关：常开（见默认值处的说明）。
         *   下面的尺寸/帧率参数保留（它们调的是"怎么侦测"，
         *   不是"要不要侦测"）。*/

        if (0 == strcmp(str_argument, "--motion-width"))
        {
            if (0 != parse_u32(past_argv[s32_index + 1], 1920u, &u32_value))
            {
                CAM_LOG("bad --motion-width: %s", past_argv[s32_index + 1]);
                return -3;
            }
            pst_config->u32_motion_width = u32_value;
            s32_index++;
            continue;
        }

        if (0 == strcmp(str_argument, "--motion-fps"))
        {
            if (0 != parse_u32(past_argv[s32_index + 1], 60u, &u32_value))
            {
                CAM_LOG("bad --motion-fps: %s", past_argv[s32_index + 1]);
                return -3;
            }
            pst_config->u32_motion_fps = u32_value;
            s32_index++;
            continue;
        }

        /* ---- 事件录像 ---- */
        if (0 == strcmp(str_argument, "--event-rec"))
        {
            pst_config->b_event_rec_enable = 1;
            continue;
        }

        if (0 == strcmp(str_argument, "--event-pre"))
        {
            if (0 != parse_u32(past_argv[s32_index + 1], 600u, &u32_value))
            {
                CAM_LOG("bad --event-pre (seconds): %s",
                        past_argv[s32_index + 1]);
                return -3;
            }
            pst_config->u32_event_pre_sec = u32_value;
            s32_index++;
            continue;
        }

        if (0 == strcmp(str_argument, "--event-min"))
        {
            if (0 != parse_u32(past_argv[s32_index + 1], 600u, &u32_value))
            {
                CAM_LOG("bad --event-min (seconds): %s",
                        past_argv[s32_index + 1]);
                return -3;
            }
            pst_config->u32_event_min_sec = u32_value;
            s32_index++;
            continue;
        }

        if (0 == strcmp(str_argument, "--event-max"))
        {
            if (0 != parse_u32(past_argv[s32_index + 1], 3600u, &u32_value))
            {
                CAM_LOG("bad --event-max (seconds): %s",
                        past_argv[s32_index + 1]);
                return -3;
            }
            pst_config->u32_event_max_sec = u32_value;
            s32_index++;
            continue;
        }

        if (0 == strcmp(str_argument, "--event-idle"))
        {
            if (0 != parse_u32(past_argv[s32_index + 1], 600u, &u32_value))
            {
                CAM_LOG("bad --event-idle (seconds): %s",
                        past_argv[s32_index + 1]);
                return -3;
            }
            pst_config->u32_event_idle_sec = u32_value;
            s32_index++;
            continue;
        }

        /* ---- 子编码通道 ---- */
        if (0 == strcmp(str_argument, "--sub-encode"))
        {
            pst_config->b_sub_encode_enable = 1;
            continue;
        }

        if (0 == strcmp(str_argument, "--sub-bitrate"))
        {
            if (0 != parse_u32(past_argv[s32_index + 1], 200000u, &u32_value))
            {
                CAM_LOG("bad --sub-bitrate (kbps): %s",
                        past_argv[s32_index + 1]);
                return -3;
            }
            pst_config->u32_sub_bitrate_kbps = u32_value;
            s32_index++;
            continue;
        }

        if (0 == strcmp(str_argument, "--sub-bps-min"))
        {
            if (0 != parse_u32(past_argv[s32_index + 1], 100000000u, &u32_value))
            {
                CAM_LOG("bad --sub-bps-min: %s", past_argv[s32_index + 1]);
                return -3;
            }
            pst_config->u32_sub_bps_min = u32_value;
            s32_index++;
            continue;
        }

        if (0 == strcmp(str_argument, "--bps-sweep"))
        {
            if (0 != parse_u32(past_argv[s32_index + 1], 3600u, &u32_value))
            {
                CAM_LOG("bad --bps-sweep (seconds): %s",
                        past_argv[s32_index + 1]);
                return -3;
            }
            pst_config->u32_bps_sweep_sec = u32_value;
            s32_index++;
            continue;
        }

        /* ---- 位置参数 ---- */
        switch (s32_position)
        {
            case 0:
                if (strlen(str_argument) >= sizeof(pst_config->str_device))
                {
                    CAM_LOG("device path too long: %s", str_argument);
                    return -3;
                }
                (void)snprintf(pst_config->str_device,
                               sizeof(pst_config->str_device), "%s",
                               str_argument);
                break;

            case 1:
                if (0 != parse_u32(str_argument, 8192u, &u32_value))
                {
                    CAM_LOG("bad width: %s", str_argument);
                    return -3;
                }
                pst_config->u32_width = u32_value;
                break;

            case 2:
                if (0 != parse_u32(str_argument, 8192u, &u32_value))
                {
                    CAM_LOG("bad height: %s", str_argument);
                    return -3;
                }
                pst_config->u32_height = u32_value;
                break;

            case 3:
                if (0 != parse_u32(str_argument, 240u, &u32_value))
                {
                    CAM_LOG("bad fps: %s", str_argument);
                    return -3;
                }
                pst_config->u32_fps = u32_value;
                break;

            case 4:
                if (0 != parse_u32(str_argument, 200000u, &u32_value))
                {
                    CAM_LOG("bad bitrate(kbps): %s", str_argument);
                    return -3;
                }
                pst_config->u32_bitrate_kbps = u32_value;
                break;

            case 5:
                if (0 != parse_u32(str_argument, 65535u, &u32_value))
                {
                    CAM_LOG("bad rtsp port: %s", str_argument);
                    return -3;
                }
                pst_config->u16_rtsp_port = (uint16_t)u32_value;
                break;

            default:
                /* 多余参数忽略，不算错 —— 脚本可一次写全 */
                break;
        }

        s32_position++;
    }

    /* V4L2 缓冲要多于帧池槽位：驱动侧才有富余的缓冲可填，
     * 不会因为"帧池还没回收"就直接丢帧。多余的 2 个由 media_pipeline
     * 按 V4L2 上限裁剪。*/
    pst_config->u32_buffer_count = pst_config->u32_pool_slots + 2u;

    return 0;
}

/* ================================================================
 * 打印
 * ================================================================ */

void media_config_print(const media_config_t *pst_config)
{
    if (NULL == pst_config)
    {
        return;
    }

    CAM_LOG("config: device=%s capture=%ux%u@%ufps buffers=%u pool=%u",
            pst_config->str_device,
            pst_config->u32_width, pst_config->u32_height,
            pst_config->u32_fps,
            pst_config->u32_buffer_count, pst_config->u32_pool_slots);

    CAM_LOG("config: codec=%s %ukbps | queue=%u slots x %u bytes",
            (0 != pst_config->s32_is_h265) ? "H.265" : "H.264",
            pst_config->u32_bitrate_kbps,
            pst_config->u32_queue_slots, pst_config->u32_queue_frame_bytes);

    CAM_LOG("config: rtsp port=%u path=%s | iq=%s",
            pst_config->u16_rtsp_port, pst_config->str_stream_path,
            pst_config->str_iq_path);

    /* ★ 录像/侦测的生效状态一定要打出来：
     *   这两项都涉及"外部资源"（SD 卡、RGA），失败原因往往在外部。
     *   看到 "record=off" 就能立刻排除"是录像代码的问题"。*/
    if (0 != pst_config->b_record_enable)
    {
        CAM_LOG("config: record=ON dir=%s seg=%us quota=%uMB",
                pst_config->str_record_dir, pst_config->u32_record_seg_sec,
                pst_config->u32_record_max_mb);
    }
    else
    {
        CAM_LOG("config: record=OFF");
    }

    CAM_LOG("config: motion=ALWAYS %uw @%ufps",
            pst_config->u32_motion_width, pst_config->u32_motion_fps);

    /* ★ NPU 也是常开，且触发源就是上面那个常开的 motion。
     *   把两者连着打出来，一眼能确认两级链路齐了。*/
    CAM_LOG("config: npu=ALWAYS model=%s %ux%u ncls=%d conf=%.2f "
            "(no class filter)",
            pst_config->str_npu_model, pst_config->u32_npu_in_w,
            pst_config->u32_npu_in_h, pst_config->s32_npu_ncls,
            (double)pst_config->f32_npu_conf);

    if (0 != pst_config->b_npu_model_missing)
    {
        CAM_LOG_ERR("config: !! npu model NOT FOUND in either location:");
        CAM_LOG("config:      %s (field override, writable)",
                MEDIA_NPU_MODEL_OVERRIDE);
        CAM_LOG("config:      %s (built into firmware)",
                MEDIA_NPU_MODEL_BUILTIN);
        CAM_LOG("config:    -> object detection will be DISABLED; "
                "streaming/recording unaffected");
    }

    /* ★ 事件录像必须打出与侦测的依赖关系 ——
     *   motion 现在常开，所以这个分支只剩下"两者都正常"；
     *   保留 if 是为了将来若改成可关时不用再动结构。*/
    if (0 != pst_config->b_event_rec_enable)
    {
        if (0 != pst_config->b_motion_enable)
        {
            CAM_LOG("config: event-rec=ON pre=%us min=%us max=%us idle=%us",
                    pst_config->u32_event_pre_sec, pst_config->u32_event_min_sec,
                    pst_config->u32_event_max_sec,
                    pst_config->u32_event_idle_sec);
        }
        else
        {
            CAM_LOG("config: event-rec=REQUESTED but motion=OFF -> "
                    "DISABLED (no trigger source)");
        }
    }
    else
    {
        CAM_LOG("config: event-rec=OFF");
    }

    /* ★ 子编码的打印必须说清"为什么开"：它的价值是隔离，
     *   光看 "sub-encode=ON" 无法知道它防的是什么问题。*/
    if (0 != pst_config->b_sub_encode_enable)
    {
        CAM_LOG("config: sub-encode=ON %ukbps (min=%ubps, GCC-controlled) "
                "-> main chan stays FIXED for RTSP+recording",
                pst_config->u32_sub_bitrate_kbps, pst_config->u32_sub_bps_min);

        if (0u != pst_config->u32_bps_sweep_sec)
        {
            CAM_LOG("config: bps-sweep=ON every %us (DIAGNOSTIC - sub only)",
                    pst_config->u32_bps_sweep_sec);
        }
    }
    else
    {
        CAM_LOG("config: sub-encode=OFF (WebRTC would share main encoder)");  /* ⚠️ 若接 GStreamer，此项仍需 ON */
    }

    return;
}
