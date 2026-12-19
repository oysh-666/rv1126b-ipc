/**
 * @file    rtsp_server.c
 * @brief   RTSP 服务端【编排层】：epoll 事件循环 / 方法分发 / 生命周期
 * @author  oysh
 * @date    2026-09-16
 *
 * ================================================================
 * 本文件在拆分后的定位
 * ================================================================
 * 原实现是一个 1919 行 / 27 函数的单文件，混了 6 种职责。现按职责拆为：
 *
 *   rtsp_protocol.c   纯协议：解析 / SDP / base64（无 I/O、无锁）
 *   rtsp_session.c    会话：客户端表 / session id / SPS-PPS 缓存
 *   rtsp_sender.c     发送：非阻塞输出队列 / RTP 打包 / 媒体泵
 *   rtsp_server.c     ← 本文件：epoll / 分发 / 生命周期 / 统计
 *
 * 类型与服务端结构体定义在 rtsp_internal.h（多文件共用）。
 *
 * ================================================================
 * 线程模型：只有【一个】线程
 * ================================================================
 *
 *   [epoll 线程]  —— 本模块的全部工作都在这里
 *     ┌─ epoll_wait(按在播客户端的节拍决定超时)
 *     ├─ accept 新连接
 *     ├─ recv 请求 → 解析 → OPTIONS/DESCRIBE/SETUP/PLAY/PAUSE/TEARDOWN
 *     ├─ EPOLLOUT → 冲刷输出队列
 *     └─ 媒体泵：对每个在播客户端推一帧（取帧 → 打包 → 入输出队列）
 *
 * ★★ 这个模型取代了原来的"epoll 线程 + 每客户端一个发送线程"。
 *    旧模型能工作，但代价是：
 *      · 线程数 = 1 + N（N 最多 RTSP_MAX_CLIENTS），而这 N 个线程
 *        干的事情完全一样，差别只是"帧从哪来"——那是数据差异；
 *      · 两个执行流并发写同一条 TCP 连接（epoll 线程回响应、发送线程
 *        推 RTP），于是必须有 send_lock，而且因为响应层要重入而必须
 *        是【递归锁】；再叠上保护回放会话的 pb_lock。
 *        实测踩到的症状：ffmpeg 报 "CSeq 4 expected, 0 received"
 *        （响应与 RTP 字节交错），以及拖进度条时的 use-after-free。
 *
 *   改单线程后那两类问题【整类消失】：没有并发写、没有锁、
 *   没有 join、没有 pthread_cancel。
 *
 * ★ 有两个前提必须严格成立，否则单线程会退化成"一个客户端卡全站":
 *     ① socket 必须非阻塞（见 set_socket_nonblocking）；
 *     ② 任何路径都不允许 sleep / 阻塞等待
 *        （原实现里的 poll(33ms)/poll(200ms)/阻塞取帧全部已删除，
 *          改用每客户端的 u64_next_tx_ns + epoll_wait 超时表达）。
 *
 * ★★ "响应先于 RTP 包"这条顺序约束不再靠锁，而是靠两个事实：
 *      · 输出队列是 FIFO（响应先入队、RTP 后入队）；
 *      · 媒体泵在本轮所有 epoll 事件处理【之后】才跑。
 */

#define _GNU_SOURCE

#include "lib/net/rtsp/rtsp_internal.h"
#include "lib/log/cam_log.h"
#include "lib/media/playback/playback.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

/* ================================================================
 * 工具：把 socket 设为非阻塞
 * ================================================================ */

/**
 * @brief   把 socket 设为非阻塞
 * @return  0: 成功; -1: fcntl 失败
 *
 * @note    ★★ 这是单线程事件循环的硬性前提：recv/send 一旦阻塞，
 *            一个卡住的客户端就能停掉全站的信令与推流。
 *          ★ TCP 连接由 accept() 产生时会【继承】监听 socket 的阻塞
 *            模式，所以每个新连接都必须显式设置 —— 只改监听 socket
 *            不起作用。
 *          ★ 保留已有的其它标志位（O_NONBLOCK 是叠加而不是替换）：
 *            直接 F_SETFL 一个裸的 O_NONBLOCK 会清掉 O_ASYNC 等
 *            别人可能设过的位。
 *          ★ 改造前这里设的是 SO_RCVTIMEO(2s)：有超时上限，但那 2 秒
 *            里整个事件循环就是停摆的；而且它只管 recv、不管 send。
 */
static int32_t set_socket_nonblocking(int32_t socket_fd)
{
    int32_t s32_flags = fcntl(socket_fd, F_GETFL, 0);

    if (s32_flags < 0)
    {
        CAM_LOG("fcntl F_GETFL failed: fd=%d errno=%d(%s)",
                socket_fd, errno, strerror(errno));
        return -1;
    }

    if (0 != fcntl(socket_fd, F_SETFL, s32_flags | O_NONBLOCK))
    {
        CAM_LOG("fcntl F_SETFL O_NONBLOCK failed: fd=%d errno=%d(%s)",
                socket_fd, errno, strerror(errno));
        return -1;
    }

    return 0;
}

/* ================================================================
 * RTSP 方法处理
 * ================================================================ */

static int32_t handle_options(rtsp_client_t *pst_client,
                              const rtsp_request_t *pst_request)
{
    /* ★ Public 头告诉客户端本服务端支持哪些方法。
     *   漏掉某个方法会让部分客户端（VLC）不去尝试它 ——
     *   比如漏了 SET_PARAMETER，它就不会用 SET_PARAMETER 做保活。*/
    return rtsp_reply_ok_extra(pst_client, pst_request->cseq,
                               "Public: OPTIONS, DESCRIBE, SETUP, PLAY, "
                               "PAUSE, TEARDOWN, GET_PARAMETER, "
                               "SET_PARAMETER\r\n");
}

static int32_t handle_describe(rtsp_server_t *pst_server,
                               rtsp_client_t *pst_client,
                               const rtsp_request_t *pst_request)
{
    char str_sdp[1024];

    /* ★★ 回放路径单独判定 ── 未配置回放时明确回 404：
     *   "回放不存在" 与 "回放暂时不可用" 对客户端是不同的事，
     *   回 404 比让它在 SDP 上失败清楚得多。*/
    if (0 != rtsp_playback_url_match(pst_server, pst_request->url))
    {
        if (NULL == pst_server->p_playback)
        {
            CAM_LOG("playback requested but not configured: fd=%d",
                    pst_client->socket_fd);

            return rtsp_reply_error(pst_client, pst_request->cseq, 404,
                                    "Not Found");
        }

        /* 标记本会话是回放 ── 后续 SETUP/PLAY 走回放分支，
         * 而不是等 PLAY 才知道（SETUP 时就要跳过"等关键帧"的队列逻辑）。*/
        pst_client->is_playback = 1;
    }
    else if (0 != pst_client->is_playback)
    {
        /* ★ 同一连接上从回放切回直播：必须清回放状态，
         *   否则客户端对 /cam/main 的 DESCRIBE 会被当成回放。*/
        rtsp_playback_close(pst_client);
    }

    if (0 != rtsp_protocol_build_sdp(pst_server, pst_client,
                                     str_sdp, sizeof(str_sdp)))
    {
        CAM_LOG("build SDP failed: fd=%d", pst_client->socket_fd);
        return -1;
    }

    /* ★ DESCRIBE 是唯一带【正文】的响应（SDP），走 rtsp_reply_ok_body：
     *   它把正文与附加头分开并自动算 Content-Length。
     *   ⚠️ 不能像其它响应那样把 SDP 拼进附加头 —— 那样头区与正文之间
     *      就没有空行，客户端按 Content-Length 等正文会一直等（实测超时）。
     *
     * ★ SDP 实测约 230~600 字节（含 base64 的 sprop-parameter-sets），
     *   在 RTSP_REPLY_BYTES_MAX（8KB）之内；若将来 SDP 变大溢出，
     *   响应层会明确失败而不会发出残缺响应。*/
    return rtsp_reply_ok_body(pst_client, pst_request->cseq,
                              "application/sdp", str_sdp);
}

static int32_t handle_setup(rtsp_server_t *pst_server,
                            rtsp_client_t *pst_client,
                            const rtsp_request_t *pst_request)
{
    (void)pst_server;

    /* ★ 只接受 TCP 交织。客户端若请求 UDP，回 461 让它改协议。
     *   VLC / ffmpeg 都支持自动降级到 TCP。 */
    if (0 == pst_request->interleaved_has_channel)
    {
        CAM_LOG("SETUP without interleaved (UDP not supported): fd=%d",
                pst_client->socket_fd);

        return rtsp_reply_error(pst_client, pst_request->cseq, 461,
                                "Unsupported Transport");
    }

    pst_client->interleaved_rtp_channel = pst_request->interleaved_rtp_channel;
    /* RTCP 通道固定为 RTP 通道 + 1（客户端通常这么协商）*/
    pst_client->interleaved_rtcp_channel = pst_request->interleaved_rtp_channel + 1;

    if (0 == pst_client->is_setup)
    {
        rtsp_session_generate_id(pst_client->session_id,
                            sizeof(pst_client->session_id),
                            pst_client->socket_fd);

        /* ★ 新会话 ⇒ 时间轴重新开始：清掉"已首次 PLAY"标记，
         *   使接下来的第一次 PLAY 会复位 seq/rtptime（与 RTP-Info
         *   声明的 seq=0/rtptime=0 保持一致）。
         *   ★ 必须与上面生成 session_id 同级 —— 两者都是"新会话"
         *     的语义，分开写迟早会漏一处。*/
        pst_client->play_started = 0;
    }

    pst_client->is_setup = 1;

    CAM_LOG("SETUP ok: fd=%d session=%s interleaved=%d-%d",
            pst_client->socket_fd, pst_client->session_id,
            pst_client->interleaved_rtp_channel,
            pst_client->interleaved_rtcp_channel);

    /* ★ Session 头由响应层自动带上（上面刚生成/已有）；
     *   Transport 回显协商结果 —— 客户端靠它确认交织通道号。*/
    return rtsp_reply_ok_extra(pst_client, pst_request->cseq,
                               "Transport: RTP/AVP/TCP;unicast;"
                               "interleaved=%d-%d\r\n",
                               pst_client->interleaved_rtp_channel,
                               pst_client->interleaved_rtcp_channel);
}

/* ================================================================
 * PLAY 的子过程
 *
 * ★ 为什么拆：原 handle_play 是 260 行 / 4 层嵌套，把"回放"与"实时"
 *   两种模式用 `if (is_playback) { ...100 行...; continue; }` 塞进同一个
 *   函数，且两分支各抄了一遍 packetizer 初始化与 sender 启动。
 *   拆开后职责边界变清晰：
 *     · 两分支共用的        → play_ensure_packetizer()
 *     · "恰好相反"的两处语义 → play_restart_always / play_restart_once
 *     · 两个模式各自         → handle_play_recorded / handle_play_live
 *     · handle_play 只剩     "455 校验 + 选分支" 共 10 行
 * ================================================================ */

/**
 * @brief   确保 RTP 打包器就绪（实时 / 回放两个分支共用）
 *
 * @note    ★★ 两个分支都必须调 —— 回放在 handle_play 里走另一条路，
 *            容易漏掉这段初始化。踩过一次：
 *            没初始化时 max_payload=0，packetize 报
 *            "payload too large: 28 > 0" 并失败，
 *            表现为"PLAY 成功、RTP-Info 正常、但一帧都发不出去"。
 *            （这个坑很隐蔽：实时分支的同类症状要到第一次打包才暴露，
 *              而回放分支紧跟着就打包，所以立刻失败。）
 */
static void play_ensure_packetizer(rtsp_server_t *pst_server,
                                   rtsp_client_t *pst_client)
{
    if (0 == pst_client->packetizer_ready)
    {
        (void)rtp_packetizer_init(&pst_client->packetizer, 0u,
                                  pst_server->is_h265);
        (void)rtp_packetizer_set_fps(&pst_client->packetizer,
                                     pst_server->u32_fps);
        pst_client->packetizer_ready = 1;
    }
}

/**
 * @brief   复位时间轴 —— 【回放】用：每次 PLAY 都复位
 *
 * @note    ★ 客户端拖动进度条后会重新 PLAY，它期待的是"新的一路流"，
 *            seq 从零开始 —— 与我们回显的 RTP-Info seq=0 保持一致。
 *
 * ★★ 为什么把"复位时机"做成两个有名字的函数：
 *    回放与实时在这里【恰好相反】——
 *      回放：每次 PLAY 都复位（拖动 = 新流）
 *      实时：只在本会话首次 PLAY 时复位
 *    原实现只用 `if (0 == is_playing)` 加注释表达这个差异，
 *    改错一侧在 review 时看不出来。命名后差异是显式的。
 */
static void play_restart_always(rtsp_client_t *pst_client)
{
    rtp_packetizer_restart(&pst_client->packetizer);
    pst_client->play_started = 1;
}

/**
 * @brief   复位时间轴 —— 【实时】用：只在本会话首次 PLAY 时复位
 *
 * @note    ★★ 判断依据是 play_started 而【不是】 is_playing：
 *            PAUSE 会清 is_playing，若用它判断，
 *            "PAUSE 后恢复"就会被误判成"首次 PLAY"而把 seq 拨回 0 ——
 *            客户端看到 seq 从 N 跳到 0，判定为严重丢包。
 *            （这是实测复现过的缺陷，详见 rtsp_internal.h 里
 *              play_started 的说明。）
 *          ★ 与 play_restart_always 的对照见其说明。
 */
static void play_restart_once(rtsp_client_t *pst_client)
{
    if (0 == pst_client->play_started)
    {
        rtp_packetizer_restart(&pst_client->packetizer);
        pst_client->play_started = 1;
    }
}

/**
 * @brief   处理【回放】PLAY：按 Range 打开历史录像会话
 *
 * @note    ★★ Range 里的 npt 是【相对秒】，必须换算成【录像的绝对时间】：
 *            npt=0 的含义是"最早的那段录像开头"，不是"Unix 时间 0"。
 *            换算：最早录像时刻 + npt 秒 → 这就是 NPT 0 点的定义。
 *          ★ npt 未给时（客户端直接 PLAY）从最早录像开始播 ——
 *            对回放这是最合理默认（用户想看"都录了什么"）。
 */
static int32_t handle_play_recorded(rtsp_server_t *pst_server,
                                    rtsp_client_t *pst_client,
                                    const rtsp_request_t *pst_request)
{
    playback_stats_t st_pb_stats;
    uint64_t         u64_start_us;
    uint64_t         u64_end_us = 0ULL;
    double           d_npt_start;

    (void)memset(&st_pb_stats, 0, sizeof(st_pb_stats));

    if ((NULL == pst_server->p_playback) ||
        (0 != playback_get_stats((playback_t *)pst_server->p_playback,
                                 &st_pb_stats)) ||
        (0ULL == st_pb_stats.u64_first_us))
    {
        CAM_LOG("playback PLAY but no recordings indexed: fd=%d",
                pst_client->socket_fd);

        return rtsp_reply_error(pst_client, pst_request->cseq, 404,
                                "Not Found");
    }

    /* ---- npt → 绝对时间 ---- */
    d_npt_start = (0 != pst_request->has_range)
                  ? pst_request->range_start_sec : 0.0;

    /* 起点 = 最早录像时刻 + npt 秒。
     * ★ 用 double 算再转 uint64：npt 带小数（12.345）时
     *   直接乘 1e6 再用整型会有截断误差累积。*/
    u64_start_us = st_pb_stats.u64_first_us +
                   (uint64_t)(d_npt_start * 1000000.0);

    /* 终点同理；range_end_sec < 0 表示"播到末尾"→ 用 0 表示不限。*/
    if ((0 != pst_request->has_range) && (pst_request->range_end_sec >= 0.0))
    {
        u64_end_us = st_pb_stats.u64_first_us +
                     (uint64_t)(pst_request->range_end_sec * 1000000.0);
    }

    if (0 != rtsp_playback_open(pst_server, pst_client, u64_start_us,
                                u64_end_us))
    {
        CAM_LOG("playback open failed: fd=%d start=%llu",
                pst_client->socket_fd,
                (unsigned long long)u64_start_us);

        return rtsp_reply_error(pst_client, pst_request->cseq, 404,
                                "Not Found");
    }

    /* ★ 重复 PLAY 时清掉"已播完"标记 ——
     *   否则客户端拖动后新会话不会再报播完状态。*/
    pst_client->pb_eof_reported   = 0;
    pst_client->waiting_keyframe  = 1;
    pst_client->frames_sent       = 0ULL;
    /* ★ 同时清掉"已播位置"：否则新 PLAY 后、第一帧还没发出去时
     *   若客户端立刻 PAUSE，会上报上一个会话的旧位置。*/
    pst_client->pb_last_pos_us    = 0ULL;

    play_ensure_packetizer(pst_server, pst_client);
    play_restart_always(pst_client);

    /* ★ 先把输出队列准备好（分配失败则明确回 500）*/
    if (0 != rtsp_sender_begin(pst_client))
    {
        CAM_LOG("sender begin failed: fd=%d", pst_client->socket_fd);
        return rtsp_reply_error(pst_client, pst_request->cseq, 500,
                                "Internal Server Error");
    }

    /* ★ Range 回显：客户端靠它确认服务器接受了哪个区间。
     *   实际起播时刻可能略晚于请求（段间空档），所以回显用请求值
     *   （这是协议约定的语义）。
     *
     * ★ 有结束时刻时回 "start-end"，否则回 "start-"（播到末尾）。
     *   原实现这里是个 `(0 != end) ? "" : ""` 的死表达式 —— 两侧都是
     *   空串，于是【带了 Range 结束时刻的请求也只会拿到 "npt=X-"】，
     *   被客户端当成"播到末尾"。（影响有限，但属明确的未完成代码。）*/
    if (0ULL != u64_end_us)
    {
        if (0 != rtsp_reply_ok_extra(pst_client, pst_request->cseq,
                                     "Range: npt=%.3f-%.3f\r\n"
                                     "RTP-Info: url=%s/track%u;seq=0;"
                                     "rtptime=0\r\n",
                                     d_npt_start, pst_request->range_end_sec,
                                     pst_request->url, RTSP_TRACK_VIDEO))
        {
            return -1;
        }
    }
    else
    {
        if (0 != rtsp_reply_ok_extra(pst_client, pst_request->cseq,
                                     "Range: npt=%.3f-\r\n"
                                     "RTP-Info: url=%s/track%u;seq=0;"
                                     "rtptime=0\r\n",
                                     d_npt_start,
                                     pst_request->url, RTSP_TRACK_VIDEO))
        {
            return -1;
        }
    }

    /* ★★ 置 is_playing 就是"开播" ——
     *    单线程模型下媒体泵会在本轮事件处理结束后自动开始推帧
     *    （见 rtsp_epoll_thread 末尾的 pump_clients）。
     *    改造前这里还要 rtsp_sender_start() 去创建/唤醒一个发送线程。
     *
     * ★ 放在回完响应【之后】：响应先入输出队列，所以客户端一定
     *   先看到 200 OK 再看到交织数据（FIFO 保证）。*/
    pst_client->is_playing = 1;

    CAM_LOG("playback PLAY: fd=%d npt=%.3f -> abs=%llu us%s",
            pst_client->socket_fd, d_npt_start,
            (unsigned long long)u64_start_us,
            (0ULL != u64_end_us) ? " (bounded)" : "");

    /* ★ 不在这里累加 total_plays —— dispatch_request 已统一计过。
     *   原实现两处都加，于是【回放的 PLAY 每次被计 2 次】（小 bug）。*/

    return 0;
}

/**
 * @brief   处理【实时】PLAY：从码流队列推流
 *
 * @note    ★★ 为什么不再需要"整段持发送锁"：
 *            改造前"复位时间轴"必须与"发出响应"原子 —— 因为另一个
 *            执行流（该客户端的发送线程）正在推进 packetizer，
 *            不持锁就会读到中间态。
 *            单线程后不存在并发的推进者，自然原子。
 *
 *          ★ "响应先于首包"这条约束仍然必须成立，但实现手段变了：
 *            不再靠锁，而是靠【输出队列的 FIFO 顺序】+
 *            【媒体泵在事件处理结束之后才跑】。
 */
static int32_t handle_play_live(rtsp_server_t *pst_server,
                                rtsp_client_t *pst_client,
                                const rtsp_request_t *pst_request)
{
    play_ensure_packetizer(pst_server, pst_client);
    play_restart_once(pst_client);

    /* ★ 先把输出队列准备好：分配失败就能在下面明确回 500，
     *   而不是"响应说 OK、然后一帧都发不出去"。*/
    if (0 != rtsp_sender_begin(pst_client))
    {
        CAM_LOG("sender begin failed: fd=%d", pst_client->socket_fd);
        return rtsp_reply_error(pst_client, pst_request->cseq, 500,
                                "Internal Server Error");
    }

    if (0 == pst_client->is_playing)
    {
        /* ★ 从当前队列最新位置开始，并等待关键帧。
         *   不从头开始：队列里是历史帧，从头发会让客户端延迟越积越大。*/
        pst_client->next_sequence = 0u;
        {
            stream_queue_stats_t st_stats;

            if (0 == stream_queue_get_stats(pst_server->pst_stream_queue,
                                            &st_stats))
            {
                pst_client->next_sequence = st_stats.next_sequence;
            }
        }
        pst_client->waiting_keyframe = 1;
    }

    /* ★★ RTP-Info 是 PLAY 响应里【必需】的头（RFC 2326 §12.33）：
     *    客户端靠它把 RTP 时间戳锚定到 NPT 时间轴的零点 ——
     *    即"首包的时间戳是多少"。
     *    缺了它，客户端只能自己猜基准，实测后果是 ffmpeg 把 30fps
     *    猜成 60fps 时基（codec_time_base=1/60），并逐帧报
     *    "Non-monotonous DTS"。
     *
     *    ★ 时间戳直接用采集 PTS（见 src_live_before_packetize），
     *      所以声明值（restart 后的 0）与实际首包会差一个"开机时长"。
     *      直播流的 NPT 本无意义，这个偏移只影响客户端进度条的起始值。
     *      ⚠️ 不为此加"减基准"逻辑：那只会多一个状态和一个失败模式，
     *        换来的仅是一个常数偏移为 0，对播放没有实质影响。*/
    if (0 != rtsp_reply_ok_extra(pst_client, pst_request->cseq,
                                 "Range: npt=0.000-\r\n"
                                 "RTP-Info: url=%s/track%u;seq=%u;"
                                 "rtptime=%u\r\n",
                                 pst_request->url, RTSP_TRACK_VIDEO,
                                 (uint32_t)pst_client->packetizer.sequence,
                                 pst_client->packetizer.timestamp))
    {
        return -1;
    }

    pst_client->is_playing = 1;

    CAM_LOG("PLAY ok: fd=%d (waiting keyframe, RTP-Info seq=%u rtptime=%u)",
            pst_client->socket_fd,
            (uint32_t)pst_client->packetizer.sequence,
            pst_client->packetizer.timestamp);

    return 0;
}

/**
 * @brief   PLAY：校验状态后按"实时 / 回放"分派
 */
static int32_t handle_play(rtsp_server_t *pst_server,
                           rtsp_client_t *pst_client,
                           const rtsp_request_t *pst_request)
{
    if (0 == pst_client->is_setup)
    {
        CAM_LOG("PLAY before SETUP: fd=%d", pst_client->socket_fd);

        return rtsp_reply_error(pst_client, pst_request->cseq, 455,
                                "Method Not Valid In This State");
    }

    return (0 != pst_client->is_playback)
           ? handle_play_recorded(pst_server, pst_client, pst_request)
           : handle_play_live(pst_server, pst_client, pst_request);
}

static int32_t handle_teardown(rtsp_server_t *pst_server,
                               rtsp_client_t *pst_client,
                               const rtsp_request_t *pst_request)
{
    (void)pst_server;

    /* ★ 回放会话必须在这里关掉：
     *   TEARDOWN 是客户端结束回放的正常信号，
     *   不关就会泄漏一个 MP4 文件句柄（下次 PLAY 才开、
     *   而有些客户端 TEARDOWN 后就不再连了）。*/
    rtsp_playback_close(pst_client);

    (void)rtsp_reply_ok(pst_client, pst_request->cseq);

    /* ★★ 清 is_playing 就是"停发" —— 媒体泵在下一轮会跳过本客户端。
     *    改造前这里要置停止标志 + pthread_join 发送线程，而 join
     *    是会阻塞的：epoll 线程被钉住直到那个线程退出
     *    （它可能正阻塞在 send 上）。现在这一步是零成本的。
     *
     * ★ 保留连接（客户端可能重新 SETUP/PLAY）；输出队列里的积压
     *   也会照旧由 EPOLLOUT 发完 —— 这是刻意的：
     *   队列里可能还压着 TEARDOWN 的响应本身。*/
    pst_client->is_playing = 0;
    pst_client->is_setup = 0;

    CAM_LOG("TEARDOWN: fd=%d", pst_client->socket_fd);

    return 0;
}

/**
 * @brief   PAUSE：停发但保留会话（客户端可重新 PLAY）
 *
 * @note    ★★ 必须真的把 is_playing 清掉 —— 这是踩出来的：
 *            原来 PAUSE 与心跳方法共用一条"回 200"的分支，
 *            is_playing 一直是 1，于是推流照旧继续。
 *            实时的表现是"画面在后台继续走，恢复时跳到最新"，
 *            回放则是"暂停无效，一直在播"。
 *
 *          ★ 单线程模型下"停发"只需清一个标志：媒体泵（
 *            rtsp_sender_pump）在入口就检查它，直接返回。
 *            改造前还要等发送线程自己 poll(100ms) 醒来才发现。
 *
 *          ★ 回放要额外上报当前 NPT 位置：
 *            RFC 2326 §12.6 规定 PAUSE 响应【应】带当前 NPT 位置，
 *            客户端（尤其 VLC）靠它显示进度条。
 *            不报的话暂停后进度条会停在 0。
 */
static int32_t handle_pause(rtsp_client_t *pst_client,
                            const rtsp_request_t *pst_request)
{
    pst_client->is_playing = 0;

    /* ---- 实时：没有 NPT 时间轴概念，回一条最简 200 ---- */
    if (0 == pst_client->is_playback)
    {
        return rtsp_reply_ok(pst_client, pst_request->cseq);
    }

    /* ---- 回放：算出当前 NPT 位置并回显（毫秒精度足够进度条用）---- */
    {
        int32_t s32_pos_ms = rtsp_playback_current_npt(pst_client);
        double  d_npt      = (s32_pos_ms >= 0)
                             ? ((double)s32_pos_ms / 1000.0) : 0.0;

        CAM_LOG("playback PAUSE: fd=%d at npt=%.3f",
                pst_client->socket_fd, d_npt);

        return rtsp_reply_ok_extra(pst_client, pst_request->cseq,
                                   "Range: npt=%.3f-\r\n", d_npt);
    }
}

/**
 * @brief   GET_PARAMETER / SET_PARAMETER：会话保活
 *
 * @note    ★ SET_PARAMETER 必须支持：VLC 用它做会话保活，
 *            若回 501 部分版本会认为会话已失效而主动断开。
 *          ★ 这两个方法【不影响播放状态】—— 不能顺手把 is_playing
 *            清掉（那是 PAUSE 的职责）。
 *          ★ 原实现用 rtsp_send_text() 发这两条响应，而它【不持
 *            send_lock】—— 会与发送线程的 RTP 交织包交错。
 *            走 rtsp_reply_ok() 后这个缺陷消失（它必然持锁）。
 */
static int32_t handle_keepalive(rtsp_client_t *pst_client,
                                const rtsp_request_t *pst_request)
{
    return rtsp_reply_ok(pst_client, pst_request->cseq);
}

/* ================================================================
 * 请求分发
 * ================================================================ */

/**
 * @brief   处理一条完整的 RTSP 请求
 * @return  0: 继续; -1: 应断开该客户端
 */
static int32_t dispatch_request(rtsp_server_t *pst_server,
                                rtsp_client_t *pst_client,
                                const char *str_request)
{
    rtsp_request_t request;
    int32_t        s32_ret = 0;

    if (0 != rtsp_protocol_parse_request(str_request, &request))
    {
        return -1;
    }

    switch (request.method)
    {
        case RTSP_METHOD_OPTIONS:
            s32_ret = handle_options(pst_client, &request);
            break;

        case RTSP_METHOD_DESCRIBE:
            rtsp_stats_inc(&pst_server->stats_lock,
                           &pst_server->stats.total_describes);
            s32_ret = handle_describe(pst_server, pst_client, &request);
            break;

        case RTSP_METHOD_SETUP:
            rtsp_stats_inc(&pst_server->stats_lock,
                           &pst_server->stats.total_setups);
            s32_ret = handle_setup(pst_server, pst_client, &request);
            break;

        case RTSP_METHOD_PLAY:
            rtsp_stats_inc(&pst_server->stats_lock,
                           &pst_server->stats.total_plays);
            s32_ret = handle_play(pst_server, pst_client, &request);
            break;

        case RTSP_METHOD_PAUSE:
            s32_ret = handle_pause(pst_client, &request);
            break;

        case RTSP_METHOD_GET_PARAMETER:
        case RTSP_METHOD_SET_PARAMETER:
            s32_ret = handle_keepalive(pst_client, &request);
            break;

        case RTSP_METHOD_TEARDOWN:
            s32_ret = handle_teardown(pst_server, pst_client, &request);
            break;

        default:
            /* 异常分支：必须打日志，且带上方法名便于定位 */
            CAM_LOG("unsupported method '%s' from fd=%d (cseq=%d)",
                    request.method_name, pst_client->socket_fd, request.cseq);
            s32_ret = rtsp_reply_error(pst_client, request.cseq, 501,
                                       "Not Implemented");
            break;
    }

    return (0 == s32_ret) ? 0 : -1;
}

/* ================================================================
 * 客户端可读：收数据 → 拆请求 → 分发
 * ================================================================ */

/**
 * @brief   处理客户端可读事件
 * @return  0: 继续; -1: 应回收该客户端
 */
static int32_t handle_client_readable(rtsp_server_t *pst_server,
                                      rtsp_client_t *pst_client)
{
    ssize_t  ssize_received;
    uint32_t u32_consumed = 0u;

    ssize_received = recv(pst_client->socket_fd,
                          &pst_client->receive_buffer[pst_client->receive_used],
                          sizeof(pst_client->receive_buffer) -
                          pst_client->receive_used - 1u,
                          0);

    if (0 == ssize_received)
    {
        CAM_LOG("client closed connection: fd=%d", pst_client->socket_fd);
        return -1;
    }

    if (ssize_received < 0)
    {
        if ((EINTR == errno) || (EAGAIN == errno) || (EWOULDBLOCK == errno))
        {
            return 0;
        }

        CAM_LOG("recv failed: fd=%d errno=%d(%s)",
                pst_client->socket_fd, errno, strerror(errno));
        return -1;
    }

    pst_client->receive_used += (uint32_t)ssize_received;
    pst_client->receive_buffer[pst_client->receive_used] = '\0';

    /* ---- 逐条拆出完整帧 ----
     * ★ 必须处理粘包：一次 recv 可能读到多条请求（客户端 pipelining），
     *   也可能只读到半条。
     * ★ 帧边界判定已抽到 rtsp_frame_extract()（纯函数、可在宿主机单测）——
     *   这里只负责"按它给出的长度推进消费游标"。*/
    while (u32_consumed < pst_client->receive_used)
    {
        uint32_t          u32_frame_bytes = 0u;
        uint32_t          u32_channel     = 0u;
        rtsp_frame_kind_e en_kind;

        /* ★ receive_buffer 是 char[]（便于当字符串用），解帧器按字节处理
         *   —— 显式转换避免 -Wpointer-sign（二进制数据本就该按 uint8_t 看待）。*/
        en_kind = rtsp_frame_extract(
            (const uint8_t *)&pst_client->receive_buffer[u32_consumed],
            pst_client->receive_used - u32_consumed,
            &u32_frame_bytes, &u32_channel);

        if (RTSP_FRAME_NONE == en_kind)
        {
            break;          /* 半包，等下次 recv */
        }

        if (RTSP_FRAME_INTERLEAVED == en_kind)
        {
            /* ---- 客户端反向发来的 RTCP（Receiver Report）---- */
            if (RTSP_INTERLEAVED_HEADER_BYTES == u32_frame_bytes)
            {
                /* ★ 空载荷帧是异常数据（正常 RTCP 不会为空）。
                 *   解帧器保证了它也会推进游标（否则死循环），
                 *   这里补一条日志便于现场定位异常客户端。
                 *   异常分支必须打日志。*/
                CAM_LOG("empty interleaved frame from fd=%d (channel=%u)",
                        pst_client->socket_fd, u32_channel);
            }
            else
            {
                /* 正常路径：只计数，不打日志
                 * （客户端每几秒一个 RR，打日志会刷屏）。*/
                pst_client->rtcp_packets_received++;
            }

            u32_consumed += u32_frame_bytes;
            continue;
        }

        /* ---- 普通文本请求 ----
         * ★ 传进去的指针必须是 NUL 结尾的（解析器内部用字符串函数），
         *   这一点由上面 recv 后补的 receive_buffer[receive_used] = '\0' 保证。*/
        if (0 != dispatch_request(pst_server, pst_client,
                                  &pst_client->receive_buffer[u32_consumed]))
        {
            return -1;
        }

        u32_consumed += u32_frame_bytes;
    }

    /* 把未处理的部分挪到缓冲开头 */
    if (u32_consumed > 0u)
    {
        if (u32_consumed >= pst_client->receive_used)
        {
            pst_client->receive_used = 0u;
        }
        else
        {
            (void)memmove(pst_client->receive_buffer,
                          &pst_client->receive_buffer[u32_consumed],
                          pst_client->receive_used - u32_consumed);
            pst_client->receive_used -= u32_consumed;
        }
    }

    /* 缓冲满且仍未拼出完整请求：说明请求头异常大，断开避免内存问题 */
    if (pst_client->receive_used >= (sizeof(pst_client->receive_buffer) - 1u))
    {
        CAM_LOG("request too large from fd=%d (%u bytes pending)",
                pst_client->socket_fd, pst_client->receive_used);
        return -1;
    }

    return 0;
}

/* ================================================================
 * epoll 主线程
 * ================================================================ */

/**
 * @brief   按 fd 在客户端链表里查找
 * @return  找到: 客户端指针; 未找到: NULL
 * @note    ★ 遍历必须持 client_lock：rtsp_server_get_stats() 会在别的
 *            线程上走同一条链表。
 */
static rtsp_client_t *find_client(rtsp_server_t *pst_server, int32_t socket_fd)
{
    rtsp_client_t *pst_cursor;
    rtsp_client_t *pst_found = NULL;

    (void)pthread_mutex_lock(&pst_server->client_lock);

    pst_cursor = pst_server->pst_client_list;
    while (NULL != pst_cursor)
    {
        if (pst_cursor->socket_fd == socket_fd)
        {
            pst_found = pst_cursor;
            break;
        }
        pst_cursor = pst_cursor->pst_next;
    }

    (void)pthread_mutex_unlock(&pst_server->client_lock);

    return pst_found;
}

/**
 * @brief   把客户端从 epoll 摘掉并回收
 *
 * @note    ★ 先把 fd 从 epoll 集里删掉再关 fd：否则在"close 释放了
 *            fd 号"到"下一个连接复用了同一个号"之间，epoll 里可能
 *            残留一个指向新连接的旧事件（经典的 fd 复用竞态）。
 *            close() 本身也会自动摘除，但显式摘除让意图更清楚，
 *            也不依赖那一条行为。
 */
static void destroy_client(rtsp_server_t *pst_server,
                           rtsp_client_t *pst_client)
{
    (void)epoll_ctl(pst_server->epoll_fd, EPOLL_CTL_DEL,
                    pst_client->socket_fd, NULL);
    rtsp_session_destroy(pst_server, pst_client);

    return;
}

/**
 * @brief   本轮 epoll_wait 应该等多久（毫秒）
 *
 * ★★ 这是单线程模型里"节拍"的落点：
 *    每个在播的客户端都有一个 u64_next_tx_ns（最早可推时刻）。
 *    取所有客户端里最近的那个时刻，换算成毫秒就是本次等待时长 ——
 *    于是"回放限速到 30fps"这件事不需要任何 sleep 就实现了。
 *
 * ★ 没有任何会话在播时返回 RTSP_EPOLL_IDLE_MS（200ms），
 *   唯一目的是能周期性检查 should_stop。
 */
static int32_t compute_wait_ms(const rtsp_server_t *pst_server)
{
    rtsp_client_t *pst_cursor;
    uint64_t       u64_now  = rtsp_now_ns();
    int32_t        s32_wait = RTSP_EPOLL_IDLE_MS;

    (void)pthread_mutex_lock((pthread_mutex_t *)&pst_server->client_lock);

    pst_cursor = pst_server->pst_client_list;
    while (NULL != pst_cursor)
    {
        if (0 != pst_cursor->is_playing)
        {
            int32_t s32_client_wait;

            if (pst_cursor->u64_next_tx_ns > u64_now)
            {
                /* 还差多少毫秒。+1 是向上取整：宁可晚 1ms 也不要早 ——
                 * 早回来就是白跑一趟（节拍未到，pump 直接返回）。*/
                s32_client_wait = (int32_t)((pst_cursor->u64_next_tx_ns -
                                             u64_now) / 1000000ULL) + 1;
            }
            else
            {
                /* 已经到点：用最小等待"尽快回来推"。
                 * ★ 不能填 0 —— 那是忙等（本轮可能因为队列暂时为空而
                 *   推不出东西，下一轮又立刻返回……）。*/
                s32_client_wait = RTSP_EPOLL_MIN_MS;
            }

            if (s32_client_wait < s32_wait)
            {
                s32_wait = s32_client_wait;
            }
        }

        pst_cursor = pst_cursor->pst_next;
    }

    (void)pthread_mutex_unlock((pthread_mutex_t *)&pst_server->client_lock);

    return s32_wait;
}

/**
 * @brief   对每个客户端跑一次媒体泵
 *
 * ★★ 必须在"本轮所有 epoll 事件处理完之后"调用，不能塞进事件分支里：
 *    推流与"这个客户端本轮有没有事件"无关 —— 没事件的客户端同样
 *    需要按节拍推帧。
 *
 * ★ 泵返回 -1（帧源故障 / 打包失败 / 输出队列溢出）就断开该客户端。
 */
static void pump_clients(rtsp_server_t *pst_server)
{
    rtsp_client_t *pst_client;

    (void)pthread_mutex_lock(&pst_server->client_lock);
    pst_client = pst_server->pst_client_list;
    (void)pthread_mutex_unlock(&pst_server->client_lock);

    while (NULL != pst_client)
    {
        rtsp_client_t *pst_next;

        /* ★ 先取 next：pump 失败会销毁本客户端（free 掉它）。
         *   destroy 只摘掉自己那一个节点，所以 next 仍然有效。*/
        (void)pthread_mutex_lock(&pst_server->client_lock);
        pst_next = pst_client->pst_next;
        (void)pthread_mutex_unlock(&pst_server->client_lock);

        if (0 != rtsp_sender_pump(pst_server, pst_client))
        {
            destroy_client(pst_server, pst_client);
        }

        pst_client = pst_next;
    }

    return;
}

/**
 * @brief   接受一个新连接并挂入 epoll
 *
 * @note    ★ 失败一律"关掉 fd 并丢弃连接"，不返回错误 ——
 *            单个连接建不起来不该让整个服务端退出。
 */
static void accept_client(rtsp_server_t *pst_server)
{
    rtsp_client_t     *pst_client;
    struct sockaddr_in st_peer;
    socklen_t          st_peer_len = sizeof(st_peer);
    int32_t            s32_client_fd;
    struct epoll_event st_event;
    int32_t            s32_flag = 1;

    s32_client_fd = accept(pst_server->listen_fd,
                           (struct sockaddr *)&st_peer, &st_peer_len);
    if (s32_client_fd < 0)
    {
        CAM_LOG("accept failed: errno=%d(%s)", errno, strerror(errno));
        return;
    }

    (void)pthread_mutex_lock(&pst_server->client_lock);
    if (pst_server->client_count >= RTSP_MAX_CLIENTS)
    {
        (void)pthread_mutex_unlock(&pst_server->client_lock);
        CAM_LOG("too many clients (%u), rejecting connection",
                pst_server->client_count);
        (void)close(s32_client_fd);
        return;
    }
    (void)pthread_mutex_unlock(&pst_server->client_lock);

    /* ★★ 非阻塞：单线程模型的硬性前提。
     *    accept 出来的 fd 会【继承】监听 socket 的阻塞模式，
     *    所以每个新连接都必须显式设置。*/
    if (0 != set_socket_nonblocking(s32_client_fd))
    {
        CAM_LOG("set nonblocking failed: fd=%d", s32_client_fd);
        (void)close(s32_client_fd);
        return;
    }

    pst_client = (rtsp_client_t *)calloc(1u, sizeof(*pst_client));
    if (NULL == pst_client)
    {
        CAM_LOG("calloc client failed");
        (void)close(s32_client_fd);
        return;
    }

    pst_client->socket_fd     = s32_client_fd;
    pst_client->peer_address  = st_peer;
    /* ★ 回指服务端：输出队列注册/注销 EPOLLOUT 要用到 epoll_fd */
    pst_client->pst_server    = pst_server;
    pst_client->interleaved_rtp_channel  = -1;
    pst_client->interleaved_rtcp_channel = -1;

    /* TCP_NODELAY：RTP 包必须立即发出，不能被 Nagle 合并 */
    (void)setsockopt(s32_client_fd, IPPROTO_TCP, TCP_NODELAY,
                     &s32_flag, sizeof(s32_flag));

    /* ★ 初始只关心可读；有积压时才由 tx_set_want_write() 加上 EPOLLOUT */
    st_event.events  = EPOLLIN | EPOLLRDHUP;
    st_event.data.fd = s32_client_fd;

    if (0 != epoll_ctl(pst_server->epoll_fd, EPOLL_CTL_ADD,
                       s32_client_fd, &st_event))
    {
        CAM_LOG("epoll_ctl add failed: fd=%d errno=%d(%s)",
                s32_client_fd, errno, strerror(errno));
        (void)close(s32_client_fd);
        free(pst_client);
        return;
    }

    rtsp_session_add(pst_server, pst_client);

    rtsp_stats_inc(&pst_server->stats_lock,
                   &pst_server->stats.total_connections);

    CAM_LOG("client connected: fd=%d from %s:%u",
            s32_client_fd, inet_ntoa(st_peer.sin_addr),
            (unsigned int)ntohs(st_peer.sin_port));

    return;
}

static void *rtsp_epoll_thread(void *p_argument)
{
    rtsp_server_t     *pst_server = (rtsp_server_t *)p_argument;
    struct epoll_event ast_events[RTSP_MAX_EVENTS];

    (void)pthread_setname_np(pthread_self(), "rtsp_epoll");

    CAM_LOG("epoll thread started: port=%u path=%s",
            pst_server->u16_port, pst_server->stream_path);

    while (0 == atomic_load(&pst_server->should_stop))
    {
        int32_t s32_ready;
        int32_t s32_index;

        /* ★ 超时时长由"在播客户端的节拍"决定（见 compute_wait_ms）——
         *   这是取代每客户端发送线程的关键：不需要任何人 sleep，
         *   epoll_wait 本身就是那次等待。*/
        s32_ready = epoll_wait(pst_server->epoll_fd, ast_events,
                               RTSP_MAX_EVENTS, compute_wait_ms(pst_server));
        if (s32_ready < 0)
        {
            if (EINTR == errno)
            {
                continue;
            }

            CAM_LOG("epoll_wait failed: errno=%d(%s)", errno, strerror(errno));
            break;
        }

        for (s32_index = 0; s32_index < s32_ready; s32_index++)
        {
            int32_t        s32_fd     = ast_events[s32_index].data.fd;
            uint32_t       u32_events = ast_events[s32_index].events;
            rtsp_client_t *pst_client;

            /* ---- 新连接 ---- */
            if (pst_server->listen_fd == s32_fd)
            {
                accept_client(pst_server);
                continue;
            }

            pst_client = find_client(pst_server, s32_fd);
            if (NULL == pst_client)
            {
                CAM_LOG("event for unknown fd=%d, ignoring", s32_fd);
                continue;
            }

            if (0 != (u32_events & (EPOLLHUP | EPOLLERR))) 
            {
                CAM_LOG("client hangup/error: fd=%d", s32_fd);
                destroy_client(pst_server, pst_client);
                continue;
            }

            /* ---- 可写：把积压冲出去 ----
             * ★ 先冲积压再收请求：两者互不影响，但先冲能让刚发出的
             *   响应立刻上路，也避免接收路径又往队列里堆。*/
            if (0 != (u32_events & EPOLLOUT))           /*内核发送缓冲还有空间 */
            {
                if (0 != rtsp_tx_flush(pst_client))
                {
                    destroy_client(pst_server, pst_client);
                    continue;
                }
            }

            /* ---- 可读（含对端半关）---- */
            if (0 != (u32_events & (EPOLLIN | EPOLLRDHUP)))
            {
                if (0 != handle_client_readable(pst_server, pst_client))
                {
                    destroy_client(pst_server, pst_client);
                    continue;
                }
            }
        }

        /* ---- 媒体泵 ----
         * ★ 必须统一放在事件循环【之后】：本轮没有任何事件的客户端
         *   同样要按节拍推帧。*/
        pump_clients(pst_server);
    }

    CAM_LOG("epoll thread exiting");

    return NULL;
}

/* ================================================================
 * 生命周期
 * ================================================================ */

rtsp_server_t *rtsp_server_create(const rtsp_server_config_t *pst_config)
{
    rtsp_server_t          *pst_server;
    struct sockaddr_in      listen_address;
    int32_t                 s32_flag = 1;
    struct epoll_event      st_event;

    if (NULL == pst_config)
    {
        CAM_LOG("invalid params: pst_config is NULL");
        return NULL;
    }

    if (NULL == pst_config->pst_stream_queue)
    {
        CAM_LOG("invalid params: pst_stream_queue is NULL");
        return NULL;
    }

    /* ★ 忽略 SIGPIPE：客户端异常断开时 send 会收到 SIGPIPE 并【杀死进程】。
     *   虽然我们用 MSG_NOSIGNAL，但某些路径（如第三方库）可能没带该标志，
     *   全局忽略掉更保险。 */
    (void)signal(SIGPIPE, SIG_IGN);

    pst_server = (rtsp_server_t *)calloc(1u, sizeof(*pst_server));
    if (NULL == pst_server)
    {
        CAM_LOG("calloc failed: errno=%d(%s)", errno, strerror(errno));
        return NULL;
    }

    pst_server->u16_port        = (0u != pst_config->u16_port)
                                ? pst_config->u16_port : RTSP_DEFAULT_PORT;
    pst_server->listen_fd       = -1;
    pst_server->epoll_fd        = -1;
    pst_server->pst_stream_queue = pst_config->pst_stream_queue;
    pst_server->is_h265         = pst_config->s32_is_h265;

    /* ★ fps=0 视为未指定，用默认 30。RTP 时间戳靠它合成，
     *   不能为 0（否则打包器 advance 会直接报错）。*/
    pst_server->u32_fps         = (0u != pst_config->u32_fps)
                                ? pst_config->u32_fps : RTP_DEFAULT_FPS;

    (void)snprintf(pst_server->stream_path, sizeof(pst_server->stream_path), "%s",
                   (NULL != pst_config->str_stream_path)
                   ? pst_config->str_stream_path : "/cam/main");

    /* ---- 回放（可选）----
     * ★ 实例由调用方传入并持有（见 rtsp_server_config_t 的说明）：
     *   这里只存指针，不接管生命周期 —— 因为 playback 实例要活得
     *   比任何一个 RTSP 连接都久（它持有整个目录的索引）。
     * ★ 未配置时 playback_path 留空 → url_match 永远返回 0 →
     *   /cam/playback 的请求不会被当作回放。*/
    pst_server->p_playback = pst_config->p_playback;
    if (NULL != pst_config->p_playback)
    {
        (void)snprintf(pst_server->playback_path,
                       sizeof(pst_server->playback_path), "%s",
                       (NULL != pst_config->str_playback_path)
                       ? pst_config->str_playback_path : "/cam/playback");
    }

    (void)pthread_mutex_init(&pst_server->client_lock, NULL);
    (void)pthread_mutex_init(&pst_server->stats_lock, NULL);
    atomic_init(&pst_server->should_stop, 0);

    /* ---- 监听 socket ---- */
    pst_server->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (pst_server->listen_fd < 0)
    {
        CAM_LOG("socket failed: errno=%d(%s)", errno, strerror(errno));
        goto fail;
    }

    (void)setsockopt(pst_server->listen_fd, SOL_SOCKET, SO_REUSEADDR,
                     &s32_flag, sizeof(s32_flag));

    (void)memset(&listen_address, 0, sizeof(listen_address));
    listen_address.sin_family      = AF_INET;
    listen_address.sin_addr.s_addr = htonl(INADDR_ANY);
    listen_address.sin_port        = htons(pst_server->u16_port);

    if (0 != bind(pst_server->listen_fd,
                  (struct sockaddr *)&listen_address, sizeof(listen_address)))
    {
        CAM_LOG("bind port %u failed: errno=%d(%s)",
                pst_server->u16_port, errno, strerror(errno));
        /* 移植自旧实现的中文提示，按 docs/日志规范.md 改成英文
         * （日志字符串必须纯 ASCII：BusyBox 的 grep 不支持多字节匹配）。*/
        CAM_LOG("(port < 1024 needs root; try a high port such as 8554)");
        goto fail;
    }

    if (0 != listen(pst_server->listen_fd, 8))
    {
        CAM_LOG("listen failed: errno=%d(%s)", errno, strerror(errno));
        goto fail;
    }

    /* ---- epoll ---- */
    pst_server->epoll_fd = epoll_create1(0);
    if (pst_server->epoll_fd < 0)
    {
        CAM_LOG("epoll_create1 failed: errno=%d(%s)", errno, strerror(errno));
        goto fail;
    }

    st_event.events = EPOLLIN;
    st_event.data.fd = pst_server->listen_fd;

    if (0 != epoll_ctl(pst_server->epoll_fd, EPOLL_CTL_ADD,
                       pst_server->listen_fd, &st_event))
    {
        CAM_LOG("epoll_ctl add listen fd failed: errno=%d(%s)",
                errno, strerror(errno));
        goto fail;
    }

    CAM_LOG("created: port=%u path=%s codec=%s",
            pst_server->u16_port, pst_server->stream_path,
            (0 != pst_server->is_h265) ? "H.265" : "H.264");

    return pst_server;

fail:
    if (pst_server->epoll_fd >= 0)
    {
        (void)close(pst_server->epoll_fd);
    }
    if (pst_server->listen_fd >= 0)
    {
        (void)close(pst_server->listen_fd);
    }
    (void)pthread_mutex_destroy(&pst_server->client_lock);
    (void)pthread_mutex_destroy(&pst_server->stats_lock);
    free(pst_server);

    return NULL;
}

int32_t rtsp_server_start(rtsp_server_t *pst_server)
{
    if (NULL == pst_server)
    {
        CAM_LOG("invalid params: pst_server is NULL");
        return -1;
    }

    if (0 != pst_server->is_running)
    {
        return 0;       /* 幂等 */
    }

    atomic_store(&pst_server->should_stop, 0);

    if (0 != pthread_create(&pst_server->epoll_thread, NULL,
                            rtsp_epoll_thread, pst_server))
    {
        CAM_LOG("pthread_create epoll thread failed");
        return -2;
    }

    pst_server->epoll_thread_created = 1;
    pst_server->is_running = 1;

    CAM_LOG("started: listening on port %u", pst_server->u16_port);

    return 0;
}

int32_t rtsp_server_stop(rtsp_server_t *pst_server)
{
    rtsp_client_t *pst_client;

    if (NULL == pst_server)
    {
        return 0;       /* 幂等 */
    }

    if (0 == pst_server->is_running)
    {
        return 0;       /* 幂等 */
    }

    atomic_store(&pst_server->should_stop, 1);

    if (0 != pst_server->epoll_thread_created)
    {
        (void)pthread_join(pst_server->epoll_thread, NULL);
        pst_server->epoll_thread_created = 0;
    }

    /* 逐个回收客户端（epoll 线程已退出，不再有人操作链表）*/
    while (NULL != (pst_client = pst_server->pst_client_list))
    {
        rtsp_session_destroy(pst_server, pst_client);
    }

    pst_server->is_running = 0;

    CAM_LOG("stopped");

    return 0;
}

void rtsp_server_destroy(rtsp_server_t *pst_server)
{
    if (NULL == pst_server)
    {
        return;
    }

    (void)rtsp_server_stop(pst_server);

    if (pst_server->epoll_fd >= 0)
    {
        (void)close(pst_server->epoll_fd);
    }
    if (pst_server->listen_fd >= 0)
    {
        (void)close(pst_server->listen_fd);
    }

    (void)pthread_mutex_destroy(&pst_server->client_lock);
    (void)pthread_mutex_destroy(&pst_server->stats_lock);

    free(pst_server);

    return;
}

int32_t rtsp_server_get_stats(const rtsp_server_t *pst_server,
                              rtsp_server_stats_t *pst_out_stats)
{
    rtsp_client_t *pst_cursor;
    uint64_t       u64_frames = 0u;
    uint64_t       u64_bytes = 0u;
    uint64_t       u64_rtcp = 0u;
    uint32_t       u32_playing = 0u;

    if ((NULL == pst_server) || (NULL == pst_out_stats))
    {
        CAM_LOG("invalid params: server=%p, out=%p",
                (const void *)pst_server, (void *)pst_out_stats);
        return -1;
    }

    (void)pthread_mutex_lock((pthread_mutex_t *)&pst_server->stats_lock);
    *pst_out_stats = pst_server->stats;
    (void)pthread_mutex_unlock((pthread_mutex_t *)&pst_server->stats_lock);

    (void)pthread_mutex_lock((pthread_mutex_t *)&pst_server->client_lock);

    pst_out_stats->connected_clients = pst_server->client_count;

    pst_cursor = pst_server->pst_client_list;
    while (NULL != pst_cursor)
    {
        if (0 != pst_cursor->is_playing)
        {
            u32_playing++;
        }
        u64_frames += pst_cursor->frames_sent;
        u64_bytes += pst_cursor->bytes_sent;
        u64_rtcp += pst_cursor->rtcp_packets_received;
        pst_cursor = pst_cursor->pst_next;
    }

    (void)pthread_mutex_unlock((pthread_mutex_t *)&pst_server->client_lock);

    pst_out_stats->playing_clients   = u32_playing;
    pst_out_stats->total_frames_sent = u64_frames;
    pst_out_stats->total_bytes_sent  = u64_bytes;
    pst_out_stats->total_rtcp_received = u64_rtcp;

    return 0;
}
