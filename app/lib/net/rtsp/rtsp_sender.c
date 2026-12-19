/**
 * @file    rtsp_sender.c
 * @brief   RTSP 发送层：非阻塞输出队列 / RTP 打包 / 媒体泵
 * @author  oysh
 * @date    2026-09-18
 *
 * 职责边界：
 *   ✔ 每客户端的非阻塞输出队列（写不完就排队，等 EPOLLOUT）
 *   ✔ 文本响应与二进制交织包的统一发送
 *   ✔ 媒体泵：给每个客户端推下一帧（取代原来的发送线程）
 *   ✘ 不做协议解析（rtsp_protocol.c）
 *   ✘ 不做客户端生命周期（rtsp_session.c）
 *   ✘ 不做 epoll 事件循环（rtsp_server.c）
 *
 * ================================================================
 * 为什么从"每客户端一个发送线程"改成"输出队列 + 媒体泵"
 * ================================================================
 *
 * 旧模型：epoll 线程管信令，每客户端再开一个线程拉帧 + 阻塞 send。
 * 它能工作，但有两个硬伤：
 *
 *   ① 线程数 = 客户端数。8 个客户端就是 8 个线程 + 各自的栈，
 *      而这 8 个线程干的事情【完全一样】（取帧 → 打包 → 发），
 *      差别只在"帧从哪来"——那是数据差异，不该用线程表达。
 *   ② 两个执行流并发写同一条 TCP 连接（epoll 线程回响应、发送线程推
 *      RTP），于是必须有 send_lock，而且因为响应层要重入而必须是
 *      【递归锁】；再叠加保护回放会话的 pb_lock，锁序/临界区/
 *      use-after-free 全部成了必须时刻提防的东西。
 *
 * 新模型：只有一个线程。写不出去的数据进队列，用 EPOLLOUT 驱动冲刷；
 * 推流节奏用"每客户端一个 deadline"表达，由 epoll_wait 的超时精确等待。
 * 于是：没有锁、没有线程管理、没有 join、没有锁序问题。
 *
 * ★★ 本文件最关键的一条纪律：二进制数据【绝不能用】 strlen。
 *   TCP 交织头 '$' ch len_hi len_lo 里，ch 在 channel=0 时是 0x00，
 *   len_hi 在包长 <256 时也是 0x00 —— 用 strlen 会把 4 字节头截断成
 *   1~2 字节，整条流从第一个 RTP 包起就错位。
 *   实测症状：ffmpeg 报 "CSeq 4 expected, 0 received"，
 *   解析出的 channel 全是随机垃圾值。
 *   所以写接口一律显式传长度（tx_write）。
 */

#define _GNU_SOURCE

#include "lib/net/rtsp/rtsp_internal.h"
#include "lib/log/cam_log.h"
#include "lib/media/stats/pipeline_stats.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

/* ================================================================
 * 输出队列（本文件的核心）
 *
 * ★★ 输出的唯一出口是 tx_write()：
 *      ① 队列里还有积压 → 只能追加（否则字节顺序就乱了）
 *      ② 队列为空       → 先试一次非阻塞 send
 *                          全写出去了就结束（稳态下 99% 走这条）
 *                          没写完的尾巴追加进队列，注册 EPOLLOUT
 *
 *   这样"对端慢"只会让它自己那 64KB 积起来，既不会阻塞事件循环，
 *   也不会牵连其它客户端。
 * ================================================================ */

/**
 * @brief   注册 / 注销本客户端的 EPOLLOUT
 * @return  0: 成功; -1: epoll_ctl 失败（连接可能已失效）
 * @note    ★ 用"记住当前状态 + 幂等设置"避免重复的 epoll_ctl ——
 *            每帧都调一次 MOD 是无谓的系统调用。
 */
static int32_t tx_set_want_write(rtsp_client_t *pst_client, int32_t s32_want)
{
    struct epoll_event st_event;

    if (pst_client->s32_tx_want_write == s32_want)
    {
        return 0;
    }

    st_event.events  = EPOLLIN | EPOLLRDHUP;
    st_event.events |= (0 != s32_want) ? EPOLLOUT : 0u;         /*队列有剩余数据就开启可写事件监听，没有就关闭*/
    st_event.data.fd = pst_client->socket_fd;

    if (0 != epoll_ctl(pst_client->pst_server->epoll_fd, EPOLL_CTL_MOD,
                       pst_client->socket_fd, &st_event))
    {
        CAM_LOG("epoll_ctl MOD failed: fd=%d want_write=%d errno=%d(%s)",
                pst_client->socket_fd, s32_want, errno, strerror(errno));
        return -1;
    }

    pst_client->s32_tx_want_write = s32_want;

    return 0;
}

/**
 * @brief   把数据追加到输出队列尾部
 * @return  0: 成功; -1: 溢出或状态异常（调用方应断开该客户端）
 */
static int32_t tx_enqueue(rtsp_client_t *pst_client, const uint8_t *pu8_data,
                          uint32_t u32_size)
{
    /* ★ 先回收已写出的前缀：否则"每发一点就往后堆"会让队列
     *   单调增长，很快撞上容量上限而被误判为"慢客户端"。*/
    if (0u != pst_client->u32_tx_off)
    {
        uint32_t u32_pending = pst_client->u32_tx_len -
                               pst_client->u32_tx_off;

        if (0u != u32_pending)
        {
            (void)memmove(pst_client->pu8_tx_buf,
                          &pst_client->pu8_tx_buf[pst_client->u32_tx_off],
                          u32_pending);
        }

        pst_client->u32_tx_len = u32_pending;
        pst_client->u32_tx_off = 0u;
    }

    if (u32_size > (pst_client->u32_tx_cap - pst_client->u32_tx_len))
    {
        /* ★★ 溢出 ⇒ 断开该客户端。
         *
         * 为什么不"丢一部分":TCP 交织流是【字节序敏感】的 ——
         * 交织头里带着长度、RTP 头里带着分片标记。从中间砍掉一段，
         * 客户端会从错误的位置继续解析，表现为花屏 / 报
         * "unsupported method" / 永久卡住，比直接断开难查得多。
         *
         * 为什么会溢出：对端真的读不动了（网络拥塞，或客户端卡死）。
         * 此时断开并让上层重连，是唯一能自愈的处理。*/
        CAM_LOG("tx queue overflow: fd=%d pending=%u + %u > %u "
                "(dropping client)", pst_client->socket_fd,
                pst_client->u32_tx_len, u32_size, pst_client->u32_tx_cap);
        return -1;
    }

    (void)memcpy(&pst_client->pu8_tx_buf[pst_client->u32_tx_len],
                 pu8_data, u32_size);
    pst_client->u32_tx_len += u32_size;

    return tx_set_want_write(pst_client, 1);
}

/**
 * @brief   非阻塞写【一次】
 * @param   pu32_written  输出：实际写出的字节数（成功时也可能 < u32_size）
 * @return  0: 成功（可能部分）; -1: 连接已断 / 不可用
 * @note    ★ 单次 send，绝不循环 —— 循环就是阻塞，而本函数在事件循环里。
 *            写不完的由调用方入队。
 *          ★ 除了显式加 MSG_DONTWAIT，socket 本身也是 O_NONBLOCK
 *            （在 rtsp_server.c 的 accept 里设置）—— 双保险，
 *            避免将来某个路径忘了设置而全程阻塞。
 */
static int32_t tx_send_once(int32_t socket_fd, const uint8_t *pu8_data,
                            uint32_t u32_size, uint32_t *pu32_written)
{
    ssize_t ssize_written;

    for (;;)
    {
        ssize_written = send(socket_fd, pu8_data, (size_t)u32_size,
                             MSG_NOSIGNAL | MSG_DONTWAIT);

        if (ssize_written >= 0)
        {
            break;
        }

        if (EINTR == errno)
        {
            continue;       /* 被信号打断：重试 */
        }

        if ((EAGAIN == errno) || (EWOULDBLOCK == errno))
        {
            *pu32_written = 0u;
            return 0;       /* 发送缓冲满：不是错误，等 EPOLLOUT */
        }

        CAM_LOG("send failed: fd=%d errno=%d(%s)",
                socket_fd, errno, strerror(errno));
        return -1;
    }

    if (0 == ssize_written)
    {
        /* 对非阻塞 socket 不该出现；出现即连接已失效 */
        CAM_LOG("send returned 0: fd=%d", socket_fd);
        return -1;
    }

    *pu32_written = (uint32_t)ssize_written;

    return 0;
}

/**
 * @brief   写一段字节（★ 本文件的唯一输出出口）
 * @return  0: 成功（已写出或已入队）; -1: 连接不可用 / 队列溢出
 * @note    ★ 二进制安全：显式传长度。理由见文件头说明。
 */
static int32_t tx_write(rtsp_client_t *pst_client, const void *p_data,
                        uint32_t u32_size)
{
    const uint8_t *pu8_data    = (const uint8_t *)p_data;
    uint32_t       u32_written = 0u;

    if ((NULL == pst_client) || ((NULL == p_data) && (0u != u32_size)))
    {
        return -1;
    }

    if (0u == u32_size)
    {
        return 0;
    }

    /* ① 有积压：绝不能"插队"直接发 —— 那会让字节顺序错乱 */
    if (pst_client->u32_tx_len > pst_client->u32_tx_off)
    {
        return tx_enqueue(pst_client, pu8_data, u32_size);
    }

    /* ② 无积压：先试直接发（快路径）*/
    if (0 != tx_send_once(pst_client->socket_fd, pu8_data, u32_size,
                          &u32_written))
    {
        return -1;
    }

    if (u32_written >= u32_size)
    {
        return 0;
    }

    /* ③ 有剩余：入队，等 EPOLLOUT */
    return tx_enqueue(pst_client, &pu8_data[u32_written],
                      u32_size - u32_written);
}

int32_t rtsp_tx_flush(rtsp_client_t *pst_client)
{
    if (NULL == pst_client)
    {
        return -1;
    }

    while (pst_client->u32_tx_off < pst_client->u32_tx_len)
    {
        uint32_t u32_written = 0u;

        if (0 != tx_send_once(pst_client->socket_fd,
                              &pst_client->pu8_tx_buf[pst_client->u32_tx_off],
                              pst_client->u32_tx_len - pst_client->u32_tx_off,
                              &u32_written))
        {
            return -1;
        }

        if (0u == u32_written)
        {
            break;      /* 暂时写不动：等下次 EPOLLOUT */
        }

        pst_client->u32_tx_off += u32_written;
    }

    if (pst_client->u32_tx_off >= pst_client->u32_tx_len)
    {
        /* 冲空了：复位并把 EPOLLOUT 摘掉，免得每次可写都空唤醒 */
        pst_client->u32_tx_off = 0u;
        pst_client->u32_tx_len = 0u;

        return tx_set_want_write(pst_client, 0);
    }

    return 0;
}

/* ================================================================
 * 统一响应层（唯一允许发响应的出口）
 *
 * ★★ 为什么必须收敛成一个出口：
 *   原实现十几处各自 snprintf +「挑一个发送函数」，其中一条路径
 *   【不持 send_lock】—— 于是 epoll 线程发的 PAUSE/GET_PARAMETER 响应
 *   会和发送线程的 RTP 交织包并发写同一条 TCP 连接，在字节级别交错：
 *       期望 [200 OK][$ 交织头 + RTP]
 *       实际 [$ \x00\x00][200 OK ...]
 *   客户端从 "$ \x00\x00" 处开始解析 → 报 unsupported method。
 *
 *   ★ 单线程化之后"顺序"由输出队列的 FIFO 保证（见本节开头），
 *     但收敛成单一出口的价值依旧 —— 响应报文的格式规则
 *     （空行、Content-Length、Session 头）只能在一个地方实现，
 *     否则"某条响应少了个空行"这类问题会反复出现。
 * ================================================================ */

int32_t rtsp_reply_send(rtsp_client_t *pst_client, int32_t s32_cseq,
                        int32_t s32_code, const char *str_reason,
                        const char *str_session_id, const char *str_extra,
                        const char *str_body)
{
    char    str_response[RTSP_REPLY_BYTES_MAX];
    int32_t s32_len;

    if (NULL == pst_client)
    {
        return -1;
    }

    s32_len = rtsp_reply_build(str_response, sizeof(str_response),
                               str_session_id, s32_cseq, s32_code,
                               str_reason, str_extra, str_body);
    if (s32_len < 0)
    {
        CAM_LOG("reply build failed: code=%d (needs > %u bytes?)",
                (int)s32_code, (uint32_t)sizeof(str_response));
        return -1;
    }

    /* ★ 唯一的输出出口 —— 与 RTP 交织包共用同一条 FIFO 队列，
     *   所以字节顺序天然正确（改造前靠 send_lock 保证）。
     *
     * ★★ 直接传构造好的长度，【不用】 strlen()：
     *    响应是文本本可以用 strlen，但显式传长度顺带修掉了
     *    "附加头里若出现 0x00 会被静默截断"这个隐患（SDP 的
     *    base64 不会有 0x00，但依赖这个前提本身就是脆弱设计）。*/
    return tx_write(pst_client, str_response, (uint32_t)s32_len);
}

int32_t rtsp_reply_ok_extra(rtsp_client_t *pst_client, int32_t s32_cseq,
                            const char *str_extra_fmt, ...)
{
    char        str_extra[RTSP_EXTRA_BYTES_MAX];
    const char *pstr_extra = NULL;

    if (NULL == pst_client)
    {
        return -1;
    }

    if (NULL != str_extra_fmt)
    {
        va_list st_args;
        int32_t s32_n;

        va_start(st_args, str_extra_fmt);
        s32_n = vsnprintf(str_extra, sizeof(str_extra), str_extra_fmt, st_args);
        va_end(st_args);

        if ((s32_n < 0) || ((size_t)s32_n >= sizeof(str_extra)))
        {
            /* ★ 宁可失败也不发残响应：截断的附加头（比如缺了
             *   Content-Length）会让客户端解析错位，比明确失败难查。*/
            CAM_LOG("extra headers too long: %d bytes (max %u)",
                    s32_n, (uint32_t)sizeof(str_extra));
            return -1;
        }

        pstr_extra = str_extra;
    }

    return rtsp_reply_send(pst_client, s32_cseq, 200, "OK",
                           pst_client->session_id, pstr_extra, NULL);
}

int32_t rtsp_reply_ok_body(rtsp_client_t *pst_client, int32_t s32_cseq,
                           const char *str_content_type,
                           const char *str_body)
{
    char str_extra[256];

    if ((NULL == pst_client) || (NULL == str_body))
    {
        return -1;
    }

    /* ★ Content-Length 必须【精确等于】正文长度：写大了客户端会一直
     *   等剩下的字节（＝超时），写小了会把正文截断。
     *   所以这里算出来而不是让调用方写。*/
    (void)snprintf(str_extra, sizeof(str_extra),
                   "Content-Type: %s\r\nContent-Length: %u\r\n",
                   (NULL != str_content_type) ? str_content_type
                                              : "application/octet-stream",
                   (uint32_t)strlen(str_body));

    return rtsp_reply_send(pst_client, s32_cseq, 200, "OK",
                           pst_client->session_id, str_extra, str_body);
}

int32_t rtsp_reply_ok(rtsp_client_t *pst_client, int32_t s32_cseq)
{
    return rtsp_reply_ok_extra(pst_client, s32_cseq, NULL);
}

int32_t rtsp_reply_error(rtsp_client_t *pst_client, int32_t s32_cseq,
                         int32_t s32_code, const char *str_reason)
{
    if (NULL == pst_client)
    {
        return -1;
    }

    /* ★ 刻意传 NULL 作 session_id：这些错误（455/404/461/501）都发生在
     *   "会话尚未成立"或"与会话无关"的场景，带 Session 头无意义 ——
     *   与重构前的行为保持一致。*/
    return rtsp_reply_send(pst_client, s32_cseq, s32_code, str_reason,
                           NULL, NULL, NULL);
}

/* ================================================================
 * RTP 打包回调
 * ================================================================ */

/**
 * @brief   把一个 RTP 包按 TCP 交织格式发出（打包器的 send 回调）
 * @note    ★ 在【epoll 线程】上下文执行（媒体泵），本函数不阻塞：
 *            tx_write 先试一次非阻塞 send，写不完的进输出队列。
 */
static int32_t on_rtp_packet(void *p_ctx, const uint8_t *pu8_packet,
                             uint32_t u32_size, int32_t s32_marker)
{
    rtsp_client_t *pst_client = (rtsp_client_t *)p_ctx;
    uint8_t        au8_frame[RTSP_INTERLEAVED_HEADER_BYTES +
                             RTSP_MAX_RTP_PACKET_BYTES];

    (void)s32_marker;       /* marker 位已由打包器写进 RTP 头 */

    if (u32_size > RTSP_MAX_RTP_PACKET_BYTES)
    {
        /* 异常分支：必须打日志。RTP 包不可能超过 MTU 级别大小，
         * 出现即说明打包器参数被改坏或内存越界。 */
        CAM_LOG("RTP packet too large: %u > %u (fd=%d)",
                u32_size, (uint32_t)RTSP_MAX_RTP_PACKET_BYTES,
                pst_client->socket_fd);
        return -1;
    }

    /* TCP 交织格式（RFC 2326 §10.12）：
     *   '$' | channel | length_hi | length_lo | RTP 包
     *
     * ★★ 把 4 字节头与 RTP 包拼进同一个缓冲后再发送，原因有二：
     *   ① 头里可能含 0x00（channel=0 或包长 <256），绝不能当字符串
     *      发送 —— 那会被 strlen 截断，整条流从此错位；
     *   ② 拼成【一次】tx_write 可保证头与载荷不会被其它发送插入中间
     *      （改造前靠 send_lock，现在靠"一次入队原子"）。*/
    au8_frame[0] = RTSP_INTERLEAVED_MAGIC;
    au8_frame[1] = (uint8_t)pst_client->interleaved_rtp_channel;
    au8_frame[2] = (uint8_t)((u32_size >> 8) & 0xFFu);
    au8_frame[3] = (uint8_t)(u32_size & 0xFFu);
    (void)memcpy(&au8_frame[RTSP_INTERLEAVED_HEADER_BYTES], pu8_packet,
                 u32_size);

    if (0 != tx_write(pst_client, au8_frame,
                      u32_size + RTSP_INTERLEAVED_HEADER_BYTES))
    {
        return -1;
    }

    pst_client->bytes_sent += (uint64_t)u32_size +
                              RTSP_INTERLEAVED_HEADER_BYTES;

    return 0;
}

/* ================================================================
 * 帧源：给发送线程提供"下一帧从哪来"
 *
 * ★★ 为什么要这层抽象（原实现的病根）：
 *   原发送线程把"回放"与"实时"两种模式用
 *   `if (0 != is_playback) { ...100 行... continue; }` 内联在同一个循环
 *   里 —— 两者的【主体完全不同】，却共享退出条件与日志，结果是
 *   224 行 / 3 层嵌套，改一个模式要在一屏之外找另一处对称代码。
 *
 *   抽出后，两个模式的差异变成【数据】（指向哪个结构体）而不是
 *   【控制流】（进哪段 if），线程主体因此掉到 ~60 行。
 * ================================================================ */

typedef struct
{
    const char *str_name;

    /**
     * @brief   取下一帧（★ 【禁止】阻塞）
     * @return  0: 取到（输出参数已填）
     *          1: 本轮无数据可发（队列空 / 流已结束）
     *             —— 调用方会调 on_no_frame()，并把下一轮推迟一个 tick
     *         -1: 故障，调用方应断开该客户端
     *
     * ★★ 改造前这个钩子的契约是允许阻塞的（实时路会阻塞 200ms 等帧），
     *    因为调用方是一个独立的发送线程。现在调用方是 epoll 线程，
     *    任何阻塞都会停掉全站的信令与推流，所以必须非阻塞。
     */
    int32_t (*next)(rtsp_server_t *pst_server, rtsp_client_t *pst_client,
                    const uint8_t **ppu8_data, uint32_t *pu32_size,
                    uint64_t *pu64_pts_us, int32_t *ps32_is_key);

    /** 打包【前】：设定本帧时间戳。
     *  ★★ 参数单位是【微秒】，调用方会把它交给
     *     rtp_packetizer_set_timestamp()（该接口入参就是微秒，
     *     内部 ×9/100 换成 90kHz）。
     *  ★ 两个模式都用它，但时间轴来源不同：
     *      实时：采集 PTS 换算成"相对首帧"的累计值（吸收 PTS 倒退）
     *      回放：playback 给出的相对会话起点的时间
     *    两者都不再使用合成时钟 —— 见各自实现的说明。*/
    void (*before_packetize)(rtsp_client_t *pst_client, uint64_t u64_pts_us);

    /** 打包【后】：归还帧 / 收尾（不再推进时间戳）。*/
    void (*after_packetize)(rtsp_server_t *pst_server,
                            rtsp_client_t *pst_client);

    /**
     * 丢弃一帧（未正常消费时归还）—— 必须与 next() 配对。
     *
     * ★★ 为什么必须有它：next() 成功后就"拿走"了一帧，
     *    而归还动作在 after_packetize 里。若中途出现失败分支
     *    直接返回，那一帧就永远不归还 —— 实时路表现为
     *    stream_queue 里那个引用计数一直不回落。
     *    回放路不需要归还（它用的是会话内的复用缓冲），实现为空。
     */
    void (*discard)(rtsp_server_t *pst_server, rtsp_client_t *pst_client);

    /**
     * 本轮无数据可发时调用：只做"收尾"（日志 / 状态标记）。
     *
     * ★★ 改造前这个钩子还兼管"别空转"（内部 poll 200ms）——
     *    现已删除：单线程模型下"什么时候回来再看"由
     *    u64_next_tx_ns + epoll_wait 超时表达，钩子里【不允许】
     *    出现任何等待。
     */
    void (*on_no_frame)(rtsp_server_t *pst_server, rtsp_client_t *pst_client);
} rtsp_frame_src_t;

/* ---------------- 实时帧源：从码流队列拉 ---------------- */

static int32_t src_live_next(rtsp_server_t *pst_server,
                             rtsp_client_t *pst_client,
                             const uint8_t **ppu8_data, uint32_t *pu32_size,
                             uint64_t *pu64_pts_us, int32_t *ps32_is_key)
{
    stream_frame_t *pst_frame;

    /* ★★ 超时【0】—— 有就拿，没有立刻回来。
     *    改造前这里是 200ms 阻塞等待：在"每客户端一个线程"的模型下
     *    它很合适（短到能及时响应停止标志、长到不空转），
     *    但在单线程事件循环里就等于"每查一次队就停掉全站 200ms"。
     *    现在由 pump 负责节拍：本轮没帧就把下一轮推迟 10ms。*/
    pst_frame = stream_queue_get(pst_server->pst_stream_queue,
                                 pst_client->next_sequence, 0);
    if (NULL == pst_frame)
    {
        return 1;       /* 没有新帧 */
    }

    /* ★ 环节四：采集 → 取帧（含码流队列排队）*/
    pipeline_stats_record_since_pts(PSTAGE_CAP_TO_SENDER, rtsp_now_ns(),
                                    pst_frame->pts_us);

    /* ★ 关键帧同步：没拿到 IDR 之前丢弃非关键帧。
     *   从 P 帧起播解码器无法建立参考，表现为永久黑屏。*/
    if (0 != pst_client->waiting_keyframe)
    {
        if (0 == pst_frame->is_key)
        {
            pst_client->next_sequence = pst_frame->sequence + 1u;
            stream_queue_release(pst_server->pst_stream_queue, pst_frame);
            return 1;       /* 丢掉这帧，继续找 IDR */
        }

        pst_client->waiting_keyframe = 0;
        CAM_LOG("keyframe reached: fd=%d sequence=%llu (start streaming)",
                pst_client->socket_fd,
                (unsigned long long)pst_frame->sequence);
    }

    /* ★ 帧指针暂存于会话，由 after_packetize 归还 ——
     *   打包发生在两者之间，无法用局部变量传递。*/
    pst_client->p_src_pending = pst_frame;

    *ppu8_data   = pst_frame->data;
    *pu32_size   = pst_frame->size;
    /* ★ 采集 PTS 原样传出去（微秒）。时间戳由 before_packetize
     *   换算成"相对首帧"的值 —— 见那里的说明。*/
    *pu64_pts_us = pst_frame->pts_us;
    *ps32_is_key = pst_frame->is_key;

    return 0;
}

static void src_live_before_packetize(rtsp_client_t *pst_client,
                                      uint64_t u64_pts_us)
{
    /* ★★ 时间戳直接用采集 PTS（微秒 → 90kHz 由 set_timestamp 内部换算）。
     *
     *   ★ 不做"相对首帧归零"的减法 —— 那是没必要的约束：
     *     · RTP 时间戳的【基线值】没有任何规定（RFC 3550 甚至建议
     *       初值随机，以免被推算出流时长）；
     *     · 减去基准只会得到一个【常数偏移】，对播放速度、jitter
     *       估算、丢帧后的增量都没有影响。多一个状态就多一类失败模式。
     *
     *   ★ 需要保证的只有两件事，两者都由 set_timestamp 负责：
     *     ① 单调（倒退时保持原值，接收端最怕时间戳倒退）；
     *     ② 相邻帧的增量 = 真实采样间隔（丢一帧就是 2 倍增量）。
     *
     *   ⚠️ 唯一受影响的是 NPT 映射：PLAY 响应里 RTP-Info 声明的
     *      rtptime 与实际首包的差 = 开机时长（PTS 是开机至今的绝对值）。
     *      对直播流 NPT 本无意义，影响仅限客户端进度条的起始值。*/
    (void)rtp_packetizer_set_timestamp(&pst_client->packetizer, u64_pts_us);

    return;
}

static void src_live_after_packetize(rtsp_server_t *pst_server,
                                     rtsp_client_t *pst_client)
{
    stream_frame_t *pst_frame = (stream_frame_t *)pst_client->p_src_pending;

    /* ★ 时间戳已在 before_packetize 里由采集 PTS 设定，
     *   这里【不再推进】合成时钟（原实现调 advance_timestamp）。*/

    if (NULL == pst_frame)
    {
        return;         /* 防御：正常路径不会走到 */
    }

    /* ★ 环节五：采集 → socket 写完（端到端）
     *   注意：字节数已由 on_rtp_packet 累加，这里只记耗时。
     *   ★ 多客户端时每客户端各记一次，统计值反映"某客户端"的视角。*/
    pipeline_stats_record_since_pts(PSTAGE_CAP_TO_SENT, rtsp_now_ns(),
                                    pst_frame->pts_us);

    pst_client->next_sequence = pst_frame->sequence + 1u;
    stream_queue_release(pst_server->pst_stream_queue, pst_frame);
    pst_client->p_src_pending = NULL;

    return;
}

static void src_live_on_no_frame(rtsp_server_t *pst_server,
                                 rtsp_client_t *pst_client)
{
    /* ★ 什么都不做：节拍由媒体泵统一设置
     *   （pump 会把 u64_next_tx_ns 推迟一个 tick）。
     *   改造前这里是"再睡 200ms"的避空转手段 —— 那在单线程下
     *   就是白白停掉全站，已删除。*/
    (void)pst_server;
    (void)pst_client;

    return;
}

static void src_live_discard(rtsp_server_t *pst_server,
                             rtsp_client_t *pst_client)
{
    stream_frame_t *pst_frame = (stream_frame_t *)pst_client->p_src_pending;

    if (NULL == pst_frame)
    {
        return;
    }

    /* ★ 只归还，【不】推进时间戳、【不】记打点：
     *   这一帧根本没发出去，推进时间戳会让客户端看到跳变。*/
    stream_queue_release(pst_server->pst_stream_queue, pst_frame);
    pst_client->p_src_pending = NULL;

    return;
}

static const rtsp_frame_src_t g_st_src_live = {
    "live", src_live_next, src_live_before_packetize,
    src_live_after_packetize, src_live_discard, src_live_on_no_frame
};

/* ---------------- 回放帧源：从录像文件读 ---------------- */

static int32_t src_playback_next(rtsp_server_t *pst_server,
                                 rtsp_client_t *pst_client,
                                 const uint8_t **ppu8_data, uint32_t *pu32_size,
                                 uint64_t *pu64_pts_us, int32_t *ps32_is_key)
{
    (void)pst_server;

    for (;;)
    {
        int32_t s32_ret;

        /* ★★ 取到的帧直接指向回放会话的【内部】缓冲。
         *    改造前这里有一道"拷到客户端私有缓冲"的工序，
         *    原因是发送线程与 epoll 线程并发（后者可能正在
         *    重新 PLAY 而 free 掉那块缓冲）。单线程后没有并发，
         *    而调用方在本次调用链里就会把帧打包完，
         *    完全落在 playback.h 允许的"下一次 read/seek 之前"。
         *    （顺带省掉每帧一次 memcpy，1080p IDR 约 160KB。）*/
        s32_ret = rtsp_playback_next_frame(pst_client, ppu8_data, pu32_size,
                                           pu64_pts_us, ps32_is_key);
        if (0 == s32_ret)
        {
            return 1;       /* 播完了（EOF）*/
        }
        if (s32_ret < 0)
        {
            return -1;      /* 读文件出错 */
        }

        /* ★ 关键帧同步（回放同样需要）：
         *   虽然 playback 会从关键帧起读，但跨段续读时
         *   新段的起点若被 seek 到中间，首帧可能是 P 帧。*/
        if (0 != pst_client->waiting_keyframe)
        {
            if (0 == *ps32_is_key)
            {
                continue;   /* 跳过这帧，继续找 IDR */
            }
            pst_client->waiting_keyframe = 0;
        }

        return 0;
    }
}

static void src_playback_before_packetize(rtsp_client_t *pst_client,
                                          uint64_t u64_pts_us)
{
    /* ★★ 时间戳直接由 playback 给出（已按会话起点归零，单位【微秒】），
     *    用 set_timestamp 显式设定。
     *    回放的帧间隔可能不规则（跨段处有跳变），必须尊重真实时间轴。
     *    （实时路同样用 set_timestamp，只是相对值的来源是采集 PTS。）
     *
     * ⚠️ 不要在这里做 90kHz 换算：set_timestamp 的入参就是微秒，
     *    它内部会 ×9/100 换成 90kHz。曾经这里传的是已经算好的 90kHz
     *    值，于是被二次换算，整条回放时间轴缩水 11.11 倍 ——
     *    症状是客户端进度条走得极慢、并报 non-monotonic DTS。*/
    (void)rtp_packetizer_set_timestamp(&pst_client->packetizer, u64_pts_us);

    return;
}

static void src_playback_after_packetize(rtsp_server_t *pst_server,
                                         rtsp_client_t *pst_client)
{
    /* ★ 回放【不推进】合成时间戳：每帧的时间戳都由 playback 显式给出
     *   （见 before_packetize）。
     *   ★ 也【不】需要更新 pb_last_rtp_ts ——
     *     那是 PAUSE 上报 NPT 用的，由 rtsp_playback_next_frame()
     *     内部顺手记录（见 rtsp_playback.c），此处重复写是多余的。*/
    (void)pst_server;
    (void)pst_client;

    return;
}

static void src_playback_discard(rtsp_server_t *pst_server,
                                 rtsp_client_t *pst_client)
{
    /* ★ 回放无需归还：帧指向会话内复用的读缓冲，
     *   下一次 read 会把它覆盖掉，没有"归还"这个概念。
     *   （对照：实时路的帧来自共享的 stream_queue，必须 release。）*/
    (void)pst_server;
    (void)pst_client;

    return;
}

static void src_playback_on_no_frame(rtsp_server_t *pst_server,
                                     rtsp_client_t *pst_client)
{
    (void)pst_server;

    /* ★ 播完只报一次日志 —— 否则每轮 tick 就刷一行。
     *   ★ 不退出会话：客户端可能再发 PLAY 拖到别处，
     *     所以只标记"已播完"（下次 PLAY 会清掉）。*/
    if (0 == pst_client->pb_eof_reported)
    {
        CAM_LOG("playback finished: fd=%d, sent %llu frames",
                pst_client->socket_fd,
                (unsigned long long)pst_client->frames_sent);
        pst_client->pb_eof_reported = 1;
    }

    /* ★ 这里【不再】睡 200ms 避空转：节拍由媒体泵统一设置
     *   （pump 会把 u64_next_tx_ns 推迟一个 tick）。
     *   改造前那个 poll(200) 在单线程下会阻塞整个事件循环。*/
    return;
}

static const rtsp_frame_src_t g_st_src_playback = {
    "playback", src_playback_next, src_playback_before_packetize,
    src_playback_after_packetize, src_playback_discard,
    src_playback_on_no_frame
};

/* ================================================================
 * 媒体泵（取代原来的"每客户端发送线程"）
 * ================================================================ */

/**
 * @brief   给一个客户端推一帧（如果节拍到了、队列没满、也有帧可推）
 *
 * ★★ 为什么不再需要线程：
 *    旧模型每客户端一个线程，8 个客户端就是 8 个线程 —— 而它们
 *    干的事情完全一样，差别只是"帧从哪来"（那是数据差异，
 *    不该用线程表达）。改成"事件循环里对每个客户端调一次本函数"后：
 *      · 线程数从 1+N 变成 1；
 *      · "某客户端慢"不再是"它的线程阻塞"，而是"它的输出队列积压"，
 *        对别人零影响（各自的队列、各自的 deadline）；
 *      · 不再需要 stop 标志 / join / pthread_cancel 那一套。
 *
 * ★ 返回 -1 的三种情形（帧源故障 / 打包失败 / 输出队列溢出）
 *   都由调用方（epoll 循环）断开并回收该客户端。
 */
/**
 * @brief   本客户端两轮推帧之间的最小间隔（纳秒）
 *
 * ★★ 两个模式的节拍来源完全不同，但最终都表达成"下一轮最早什么时候"：
 *      直播：编码线程什么时候出下一帧我们不知道（stream_queue 没有
 *            通知机制），只能周期性去问 —— 用 RTSP_LIVE_TICK_MS。
 *      回放：文件读取是"要多少有多少"，必须主动限速到实时，
 *            否则一整段录像会在毫秒级内灌完 —— 用 1/fps。
 *
 * ★ 这个值同时决定了 epoll_wait 的等待时长（见 rtsp_server.c 的
 *   compute_wait_ms），从而把"节拍"精确地表达给事件循环。
 */
static uint64_t sender_tick_ns(const rtsp_server_t *pst_server,
                               const rtsp_client_t *pst_client)
{
    if (0 == pst_client->is_playback)
    {
        return (uint64_t)RTSP_LIVE_TICK_MS * 1000000ULL;
    }

    {
        uint32_t u32_fps = (0u != pst_server->u32_fps) ? pst_server->u32_fps
                                                       : RTP_DEFAULT_FPS;

        return 1000000000ULL / (uint64_t)u32_fps;
    }
}

int32_t rtsp_sender_pump(rtsp_server_t *pst_server, rtsp_client_t *pst_client)
{
    const rtsp_frame_src_t *pst_src;
    const uint8_t          *pu8_data   = NULL;
    uint32_t                u32_size   = 0u;
    uint64_t                u64_pts_us = 0ULL;
    int32_t                 s32_is_key = 0;
    uint64_t                u64_now;
    uint64_t                u64_tick;
    int32_t                 s32_ret;

    if ((NULL == pst_server) || (NULL == pst_client))
    {
        return -1;
    }

    /* ---- 未播放（含已 PAUSE）----
     *
     * ★★ 这就是 PAUSE 的全部实现。
     *    改造前这里是"poll(100ms) 之后再看一眼 is_playing"——
     *    一个"停发"的动作被写成了"每 100ms 醒来看标志"，
     *    既慢又占着整个事件循环。现在直接返回：不会再有人调 next()。
     *
     * ★ 两个模式对"暂停"的含义不同，但实现相同：
     *     实时：不再发，数据继续流过队列（恢复后跳到最新）
     *     回放：真暂停 —— 不读文件，位置自然保持（可续播）*/
    if (0 == pst_client->is_playing)
    {
        return 0;
    }

    u64_now  = rtsp_now_ns();
    u64_tick = sender_tick_ns(pst_server, pst_client);

    /* ---- 背压：输出队列积压过半就先不发新帧 ----
     * ★ 继续硬灌只会更快撞上容量上限，然后被 tx_enqueue 判为溢出
     *   而断开（那比"慢一点"糟得多）。等 EPOLLOUT 冲掉一些再继续。*/
    if ((pst_client->u32_tx_len - pst_client->u32_tx_off) >=
        RTSP_TX_HIGH_WATER_BYTES)
    {
        pst_client->u64_next_tx_ns = u64_now + u64_tick;
        return 0;
    }

    /* ---- 节拍未到（回放限速 / 直播轮询间隔）---- */
    if (pst_client->u64_next_tx_ns > u64_now)
    {
        return 0;
    }

    /* ★ 帧源按会话类型选定；其余（关键帧同步 / 打包 / 交织发送 /
     *   统计）两个模式完全共用。*/
    pst_src = (0 != pst_client->is_playback) ? &g_st_src_playback
                                             : &g_st_src_live;

    s32_ret = pst_src->next(pst_server, pst_client, &pu8_data, &u32_size,
                            &u64_pts_us, &s32_is_key);

    if (s32_ret > 0)
    {
        pst_src->on_no_frame(pst_server, pst_client);

        /* 本轮没帧：把下一轮推迟一个 tick。
         * ★ 不清零会怎样：deadline 一直停留在过去，compute_wait_ms()
         *   会一直返回最小值 —— 变成忙等烧满一个核。*/
        pst_client->u64_next_tx_ns = u64_now + u64_tick;
        return 0;
    }

    if (s32_ret < 0)
    {
        CAM_LOG("frame source '%s' failed: fd=%d",
                pst_src->str_name, pst_client->socket_fd);
        return -1;
    }

    pst_src->before_packetize(pst_client, u64_pts_us);

    if (0 > rtp_packetize_frame(&pst_client->packetizer, pu8_data,
                                u32_size, on_rtp_packet, pst_client))
    {
        /* ★★ 必须先归还这一帧再退出：next() 已经"拿走"了它，
         *    直接返回会让实时路在 stream_queue 里漏一个引用
         *    （表现为队列里某帧的 refs 永远不回落）。*/
        pst_src->discard(pst_server, pst_client);

        /* ★ 把参数一并打出来 —— 只说 "send failed" 无从下手：
         *   -1 是参数错（数据指针/长度为 NULL/0），
         *   -2 是回调失败（socket 写失败或输出队列溢出）。
         *   两者排查方向完全不同。*/
        CAM_LOG("packetize/send failed: fd=%d src=%s data=%p size=%u",
                pst_client->socket_fd, pst_src->str_name,
                (const void *)pu8_data, u32_size);

        rtsp_stats_inc(&pst_server->stats_lock,
                       &pst_server->stats.total_send_errors);
        return -1;
    }

    pst_src->after_packetize(pst_server, pst_client);

    pst_client->frames_sent++;

    /* ★ 每推一帧就把"最早可推时刻"推后一个 tick：
     *   直播 ⇒ 每 10ms 查一次新帧；回放 ⇒ 限速到实时。
     *   两者的算法统一，差别只在 tick 长度（见 sender_tick_ns）。*/
    pst_client->u64_next_tx_ns = u64_now + u64_tick;

    return 0;
}

/* ================================================================
 * 对外
 * ================================================================ */

int32_t rtsp_sender_begin(rtsp_client_t *pst_client)
{
    if (NULL == pst_client)
    {
        return -1;
    }

    /* ★ 提前分配输出队列：让"内存不足"在 PLAY 时就暴露成 PLAY 失败
     *   （客户端会重试/报错），而不是推流推到一半才断
     *   （那时客户端只看到画面卡住，无从下手）。*/
    if (NULL == pst_client->pu8_tx_buf)
    {
        pst_client->pu8_tx_buf = (uint8_t *)malloc(RTSP_TX_BUFFER_BYTES);
        if (NULL == pst_client->pu8_tx_buf)
        {
            CAM_LOG("malloc tx buffer (%u bytes) failed: fd=%d",
                    (uint32_t)RTSP_TX_BUFFER_BYTES, pst_client->socket_fd);
            return -1;
        }
        pst_client->u32_tx_cap = RTSP_TX_BUFFER_BYTES;
    }

    /* ★★ 只清"最早可推时刻"，【不清】队列内容 ——
     *    里面可能还压着上一条响应（例如 PAUSE 刚回的 200 OK 还没
     *    冲刷完）。清掉会把那条响应吞掉，客户端会一直等它。
     *    （这是"把队列当输出流而不是当帧缓冲"带来的直接好处：
     *      它天然跨 PLAY/PAUSE 保持正确顺序。）*/
    pst_client->u64_next_tx_ns = 0ULL;

    return 0;
}

void rtsp_sender_release(rtsp_client_t *pst_client)
{
    if (NULL == pst_client)
    {
        return;
    }

    free(pst_client->pu8_tx_buf);
    pst_client->pu8_tx_buf = NULL;
    pst_client->u32_tx_cap = 0u;
    pst_client->u32_tx_len = 0u;
    pst_client->u32_tx_off = 0u;

    return;
}
