/**
 * @file    rtsp_session.c
 * @brief   RTSP 会话层：客户端生命周期 / 会话 ID / SPS-PPS 缓存
 * @author  oysh
 * @date    2026-09-18
 *
 * 职责边界：
 *   ✔ 客户端链表的增删（含并发保护）
 *   ✔ 会话 ID 生成
 *   ✔ SPS/PPS 缓存的写入与"现场扫队列补齐"
 *   ✘ 不做协议解析（rtsp_protocol.c）
 *   ✘ 不做 socket 读写与 RTP 发送（rtsp_sender.c）
 *   ✘ 不做 epoll 事件循环（rtsp_server.c）
 *
 * ★ 为什么不叫 rtsp_client.c：客户端的【内存】生命周期确实在这里，
 *   但它的【行为】（收请求、推流）分散在 protocol 与 sender 两层。
 *   按"会话"命名更准确 —— 本文件管的是"一个会话从建立到销毁"的状态，
 *   而不是"一个 socket 的全部行为"。
 */

#define _GNU_SOURCE

#include "lib/net/rtsp/rtsp_internal.h"
#include "lib/log/cam_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

/* ================================================================
 * 参数集缓存
 * ================================================================ */

int32_t rtsp_session_cache_parameter_set(rtsp_server_t *pst_server,
                                         const uint8_t *pu8_data,
                                         uint32_t u32_size)
{
    uint8_t  au8_sps[RTSP_PARAMETER_SET_BYTES];
    uint8_t  au8_pps[RTSP_PARAMETER_SET_BYTES];
    uint32_t u32_sps_size = sizeof(au8_sps);
    uint32_t u32_pps_size = sizeof(au8_pps);

    if ((NULL == pst_server) || (NULL == pu8_data))
    {
        return -1;
    }

    /* 先解析（纯计算，不持锁），再持锁写入 —— 缩短临界区
     *
     * ★★ 注意这里的成功判据是【1】而不是 0 —— 这是本模块踩过的坑：
     *
     *   · rtp_extract_sps_pps()            约定 0 = 成功（见其单测）
     *   · rtsp_protocol_extract_parameter_set()
     *                                     把 0 转成 1 = 成功（见其 @return）
     *   · 本函数原先写 `if (0 != ret) return 0;` —— 用的是【前者的约定】，
     *     于是把成功(1)当成"本帧不含参数集"直接返回。
     *
     *   后果：SPS/PPS 永远缓存不上 → SDP 恒缺 sprop-parameter-sets →
     *   客户端拿不到帧率，ffmpeg 猜成 60fps 时基并逐帧报
     *   "Non-monotonous DTS"。
     *
     *   ⚠️ 更隐蔽的是日志：扫描完会报 "no keyframe in queue"，
     *     把排查方向引向"队列里没有关键帧"——而事实恰恰相反，
     *     关键帧在队列里、参数集也提取成功了，只是判断反了。
     *     实测证据：探针打印 `ret=0 sps=27 pps=5`（提取成功），
     *     而同一时刻上层报 "no keyframe"。*/
    if (1 != rtsp_protocol_extract_parameter_set(pu8_data, u32_size,
                                                 au8_sps, &u32_sps_size,
                                                 au8_pps, &u32_pps_size))
    {
        return 0;       /* 本帧不含参数集（正常：仅关键帧才带）*/
    }

    /* ★ 不持锁，理由见 rtsp_internal.h 文件头：本函数只从
     *   rtsp_session_scan_queue_for_parameter_set() 被调用，
     *   而后者只从 rtsp_protocol_build_sdp() 进来、build_sdp 只从
     *   handle_describe 进来 —— 读写两侧都在 epoll 线程上。
     *   （原先这里是个「加锁 → 判断 → 解锁 → 重新加锁」的写法，
     *     那把锁实际不保护任何并发访问。）
     *
     * ★ 只写一次：SPS/PPS 在同一路流里不会变（改分辨率要重建编码器，
     *   那也是重新连接的事）。保持首次值可避免分辨率切换瞬间
     *   旧客户端拿到新参数集而解错。*/
    if (0u == pst_server->sps_size)
    {
        (void)memcpy(pst_server->sps_data, au8_sps, u32_sps_size);
        pst_server->sps_size = u32_sps_size;

        CAM_LOG("cached SPS: %u bytes", u32_sps_size);
    }

    if (0u == pst_server->pps_size)
    {
        (void)memcpy(pst_server->pps_data, au8_pps, u32_pps_size);
        pst_server->pps_size = u32_pps_size;

        CAM_LOG("cached PPS: %u bytes", u32_pps_size);
    }

    return 1;
}

int32_t rtsp_session_scan_queue_for_parameter_set(rtsp_server_t *pst_server)
{
    stream_queue_stats_t st_stats;
    uint64_t             u64_sequence;
    uint32_t             u32_scanned = 0u;

    if ((NULL == pst_server) || (NULL == pst_server->pst_stream_queue))
    {
        return 0;
    }

    if (0 != stream_queue_get_stats(pst_server->pst_stream_queue, &st_stats))
    {
        return 0;
    }

    /* 从最旧可用帧开始扫（最旧的可能已被覆盖，get 会自动对齐）*/
    u64_sequence = st_stats.oldest_sequence;

    while (u32_scanned < st_stats.ready_count)
    {
        stream_frame_t *pst_frame;
        int32_t         s32_found;

        /* ★ 非阻塞取帧（timeout=0）：绝不能因为找参数集而卡住
         *   DESCRIBE —— 那样客户端会超时重试，形成恶性循环。*/
        pst_frame = stream_queue_get(pst_server->pst_stream_queue,
                                     u64_sequence, 0);
        if (NULL == pst_frame)
        {
            break;      /* 没帧了（队列被覆盖或为空）*/
        }

        u64_sequence = pst_frame->sequence + 1u;
        u32_scanned++;

        /* 只关心关键帧：SPS/PPS 只随 IDR 出现，扫 P 帧是纯浪费 */
        if (0 == pst_frame->is_key)
        {
            stream_queue_release(pst_server->pst_stream_queue, pst_frame);
            continue;
        }

        s32_found = rtsp_session_cache_parameter_set(pst_server,
                                                     pst_frame->data,
                                                     pst_frame->size);

        /* ★ 每帧必须 release，否则 refs 累积导致槽位无法复用 */
        stream_queue_release(pst_server->pst_stream_queue, pst_frame);

        if (0 != s32_found)
        {
            CAM_LOG("parameter set found by scanning queue "
                    "(%u frames scanned)", u32_scanned);
            return 1;
        }
    }

    /* ★ 措辞要分两种情况，否则会把排查方向带偏：
     *   ① 队列里确实没有关键帧（刚启动、GOP 还没走完）—— 正常，等下一帧
     *   ② 有关键帧但参数集提取失败 —— 那是 bug，要看上面的日志
     *   原先统一报 "no keyframe"，实测把 ② 说成 ① ，
     *   导致我们花了很多时间去查"队列里为什么没有 IDR"。*/
    CAM_LOG("parameter set not cached (%u frames scanned): either no IDR in "
            "queue yet, or extraction failed - see log above; DESCRIBE will "
            "proceed without SPS/PPS", u32_scanned);

    return 0;
}

/* ================================================================
 * 会话 ID
 * ================================================================ */

void rtsp_session_generate_id(char *str_output, size_t st_capacity,
                              int32_t socket_fd)
{
    struct timeval st_now;

    if ((NULL == str_output) || (0u == st_capacity))
    {
        return;
    }

    /* ★ 用 fd + 时间混合，保证同一客户端重连后拿到不同 ID ——
     *   否则客户端可能把新会话误认为旧会话的延续。 */
    (void)gettimeofday(&st_now, NULL);
    (void)snprintf(str_output, st_capacity, "%08X%04X",
                   (uint32_t)((uint32_t)st_now.tv_sec ^ (uint32_t)socket_fd),
                   (uint32_t)(st_now.tv_usec & 0xFFFFu));

    return;
}

/* ================================================================
 * 客户端链表
 * ================================================================ */

int32_t rtsp_session_add(rtsp_server_t *pst_server, rtsp_client_t *pst_client)
{
    int32_t s32_result = 0;

    if ((NULL == pst_server) || (NULL == pst_client))
    {
        return -1;
    }

    (void)pthread_mutex_lock(&pst_server->client_lock);

    /* ★ 上限检查必须在锁内：否则两个连接同时通过检查、
     *   同时挂链，实际客户端数会超上限。 */
    if (pst_server->client_count >= RTSP_MAX_CLIENTS)
    {
        CAM_LOG("too many clients (%u >= %u), rejecting fd=%d",
                pst_server->client_count, RTSP_MAX_CLIENTS,
                pst_client->socket_fd);
        s32_result = -1;
    }
    else
    {
        pst_client->pst_next        = pst_server->pst_client_list;
        pst_server->pst_client_list = pst_client;
        pst_server->client_count++;
    }

    (void)pthread_mutex_unlock(&pst_server->client_lock);

    return s32_result;
}

void rtsp_session_destroy(rtsp_server_t *pst_server, rtsp_client_t *pst_client)
{
    rtsp_client_t **ppst_cursor;
    int32_t         s32_closed_fd;

    if ((NULL == pst_server) || (NULL == pst_client))
    {
        return;
    }

    /* ★★ 改造前这里要先 rtsp_sender_stop()（置标志 + join 该客户端的
     *    发送线程）。单线程模型下没有线程可停 —— epoll 线程自己就是
     *    唯一在执行推流的那个，而本函数也由它调用。
     *
     * ★ 但清理顺序仍然重要，按"先断开源头，再释放内存"来：
     *     ① 关回放会话（释放 MP4 句柄，并让下一次取帧失败）
     *     ② 释放输出队列
     *     ③ 关 socket
     *     ④ 从链表摘除
     *     ⑤ free
     *   任何一步提前都会留下悬空指针或泄漏的 fd。*/
    rtsp_playback_close(pst_client);
    rtsp_sender_release(pst_client);

    s32_closed_fd = pst_client->socket_fd;

    if (s32_closed_fd >= 0)
    {
        (void)close(s32_closed_fd);
        pst_client->socket_fd = -1;
    }

    /* 从链表摘除 */
    (void)pthread_mutex_lock(&pst_server->client_lock);

    ppst_cursor = &pst_server->pst_client_list;
    while (NULL != *ppst_cursor)
    {
        if (*ppst_cursor == pst_client)
        {
            *ppst_cursor = pst_client->pst_next;
            if (pst_server->client_count > 0u)
            {
                pst_server->client_count--;
            }
            break;
        }
        ppst_cursor = &(*ppst_cursor)->pst_next;
    }

    (void)pthread_mutex_unlock(&pst_server->client_lock);

    CAM_LOG("client destroyed: fd=%d", s32_closed_fd);
    free(pst_client);

    return;
}
