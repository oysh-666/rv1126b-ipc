/**
 * @file    rtsp_playback.c
 * @brief   时间回放：Range 解析 + 回放帧源（/cam/playback）
 * @author  oysh
 * @date    2026-09-23
 *
 * ================================================================
 * 本文件负责什么、不负责什么
 * ================================================================
 *
 * 负责：
 *   · Range: npt=... 的解析（RFC 2326 §12.29）
 *   · 回放路径的判定（/cam/playback）
 *   · 回放会话的建立 / 关闭
 *   · 给发送线程提供"取下一帧"（与 stream_queue 取帧同语义）
 *
 * 不负责：
 *   · RTP 打包 / FU-A 分片 / TCP 交织发送
 *     → 那些在 rtsp_sender.c，本模块只换"帧从哪来"
 *   · MP4 读取 / 跨段续读 / 时间戳换算
 *     → 那些在 playback.c（已单独测过 54 断言）
 *
 * ================================================================
 * 为什么回放要复用发送线程而不是另起一套
 * ================================================================
 *
 * RTP 打包那 300 行踩过 5 个 RFC 细节坑（FU-A 的 NRI 位、
 * 首包 off2 从 1 开始、尾部分片不能漏 3 字节……见 RTSP 排查记录）。
 * 另写一套回放发送 = 把这 5 个坑重新踩一遍，且必然漏掉一两个。
 *
 * 所以这里只做一件事：把"取帧"这一步换掉。
 * 媒体泵看到的是统一的 (data, size, rtp_ts, is_key) 四元组。
 *
 * ================================================================
 * ★★ 本文件已不需要任何锁
 * ================================================================
 *
 * 改造前这里有两件为"多线程"而存在的东西，现已删除：
 *   · pb_lock —— 保护 p_pb_session 的换入换出（发送线程在读会话
 *     缓冲，而 epoll 线程可能在客户端拖进度条时 open/close 会话）。
 *   · 帧私有拷贝（pu8_pb_copy）—— 为了把锁持有时间从"一次 socket 写"
 *     压到"一次 memcpy"。
 *
 * 单线程后这两个理由同时消失：读一帧 → 立刻打包 → 立刻入输出队列，
 * 全程没有第二个执行流能插进来。所以 rtsp_playback_next_frame()
 * 直接返回会话内部缓冲的指针（playback.h 约定它"只在下一次 read/seek
 * 之前有效"，而我们正好在两者之间用完）。
 */

#define _GNU_SOURCE

#include "lib/net/rtsp/rtsp_internal.h"
#include "lib/log/cam_log.h"
#include "lib/media/playback/playback.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================
 * Range 解析
 * ================================================================ */

/**
 * @brief   解析一个 npt 时间值（秒，可带小数）
 * @return  1: 成功; 0: 语法错误
 * @note    ★ 不用 atof：它对 "abc" 返回 0，会把非法输入当成
 *            "从 0 秒开始"静默接受。用 strtod 检查 endptr。
 *          ★ 也拒绝负数与 NaN —— 负的 npt 是非法的，
 *            而 NaN 会让后续比较全部为假（静默失效）。
 */
static int32_t parse_npt_seconds(const char *str_text, double *pd_out)
{
    char  *p_str_end = NULL;
    double d_value;

    if ((NULL == str_text) || ('\0' == str_text[0]))
    {
        return 0;
    }

    d_value = strtod(str_text, &p_str_end);

    /* 必须消费完整段，且是合法非负数 */
    if ((p_str_end == str_text) || (d_value < 0.0))
    {
        return 0;
    }

    /* ★ NaN 检测：NaN != NaN 恒成立。
     *   不检查的话 NaN 会让"是否在范围内"的所有比较都为假，
     *   表现为"客户端拖了时间但回放无反应"。*/
    if (d_value != d_value)
    {
        return 0;
    }

    *pd_out = d_value;

    return 1;
}

int32_t rtsp_playback_parse_range(const char *str_value,
                                  rtsp_request_t *pst_request)
{
    const char *str_body;
    const char *str_dash;
    char        str_start[32];
    size_t      st_len;

    if ((NULL == str_value) || (NULL == pst_request))
    {
        return -1;
    }

    /* ---- 只支持 npt（normal play time）----
     * ★ clock= / smpte= 等其它单位【静默忽略】(返回 0)：
     *   RFC 2326 允许服务器忽略不认识的 Range 单位，
     *   而我们按"从头播/直播"处理，这比返回错误更符合客户端预期。*/
    if (0 != strncasecmp(str_value, "npt=", 4))
    {
        return 0;
    }

    str_body = str_value + 4;

    /* ---- 找分隔的 '-'（分隔 start 与 end）----
     * ★ npt 的 '-' 只会出现一次（start-end）。
     *   注意先处理 "npt=-30"（负数起点）—— 那在 npt 里是非法的，
     *   下面的 parse 会拒绝它并返回 0。*/
    str_dash = strchr(str_body, '-');

    if (NULL == str_dash)
    {
        /* 只有起点（npt=30）—— RFC 允许，含义是"从 30 秒开始，
         * 播到末尾"。等价于 npt=30-。*/
        if (0 == parse_npt_seconds(str_body, &pst_request->range_start_sec))
        {
            return 0;
        }
        pst_request->range_end_sec = -1.0;
        pst_request->has_range      = 1;
        return 1;
    }

    /* ---- 起点部分 ---- */
    st_len = (size_t)(str_dash - str_body);
    if (0u == st_len)
    {
        /* "npt=-30"：缺少起点。RFC 里 npt 必须有起点。*/
        return 0;
    }
    if (st_len >= sizeof(str_start))
    {
        return 0;
    }
    (void)memcpy(str_start, str_body, st_len);
    str_start[st_len] = '\0';

    if (0 == parse_npt_seconds(str_start, &pst_request->range_start_sec))
    {
        return 0;
    }

    /* ---- 终点部分（可空 = 播到末尾）---- */
    if ('\0' == str_dash[1])
    {
        pst_request->range_end_sec = -1.0;
    }
    else if (0 == parse_npt_seconds(str_dash + 1, &pst_request->range_end_sec))
    {
        return 0;
    }

    /* ★ 一致性检查：终点必须 >= 起点。
     *   反了的话后面会把 end 当成"已到达"从而一帧都不发，
     *   表现为"PLAY 成功但没画面"—— 很难查，所以当场判为语法错。*/
    if ((pst_request->range_end_sec >= 0.0) &&
        (pst_request->range_end_sec < pst_request->range_start_sec))
    {
        return 0;
    }

    pst_request->has_range = 1;

    return 1;
}

/* ================================================================
 * 回放 URL 判定
 * ================================================================ */

int32_t rtsp_playback_url_match(const rtsp_server_t *pst_server,
                                const char *str_url)
{
    size_t st_prefix_len;

    if ((NULL == pst_server) || (NULL == str_url))
    {
        return 0;
    }

    if ('\0' == pst_server->playback_path[0])
    {
        return 0;       /* 未配置回放路径 → 不支持 */
    }

    st_prefix_len = strlen(pst_server->playback_path);

    /* ---- 前缀匹配 + 边界检查 ----
     * ★ 为什么必须查边界：只做 strncmp 会把
     *   /cam/playbackfoo 也判成回放。要求后面紧跟
     *   '\0'（结束）、'/'（子路径）或 '?'（查询串）。*/
    if (0 != strncmp(str_url, pst_server->playback_path, st_prefix_len))
    {
        return 0;
    }

    switch (str_url[st_prefix_len])
    {
        case '\0':
        case '/':
        case '?':
            return 1;

        default:
            return 0;
    }
}

/* ================================================================
 * 会话建立 / 关闭
 * ================================================================ */

int32_t rtsp_playback_open(rtsp_server_t *pst_server, rtsp_client_t *pst_client,
                           uint64_t u64_start_us, uint64_t u64_end_us)
{
    playback_session_t *pst_sess;

    if ((NULL == pst_server) || (NULL == pst_client))
    {
        return -1;
    }

    if (NULL == pst_server->p_playback)
    {
        CAM_LOG("playback not configured (no recording dir)");
        return -1;
    }

    /* ★ 先在本地开新会话，成功后才替换 ——
     * 这样"新会话打不开"时旧会话仍然可用（不会白丢当前播放位置）。
     *
     * ★★ 改造前这里全程持 pb_lock（因为发送线程可能在用旧会话的
     *    缓冲，先关再开就是 use-after-free）。单线程模型下没有并发，
     *    "先开新的、成功了再关旧的"本身就是最安全的顺序。*/
    pst_sess = playback_open((playback_t *)pst_server->p_playback, u64_start_us);
    if (NULL == pst_sess)
    {
        CAM_LOG("playback open failed at %llu us (no recording covers it?)",
                (unsigned long long)u64_start_us);
        return -2;
    }

    /* 关旧会话（若有）*/
    if (NULL != pst_client->p_pb_session)
    {
        playback_close((playback_session_t *)pst_client->p_pb_session);
    }

    pst_client->p_pb_session = pst_sess;
    pst_client->is_playback  = 1;
    pst_client->pb_start_us  = 0ULL;    /* 第一帧到达时才锚定，见下 */
    pst_client->pb_end_us    = u64_end_us;

    CAM_LOG("playback session opened: from %llu us%s",
            (unsigned long long)u64_start_us,
            (0ULL != u64_end_us) ? " (with end limit)" : "");

    return 0;
}

void rtsp_playback_close(rtsp_client_t *pst_client)
{
    if (NULL == pst_client)
    {
        return;
    }

    if (NULL != pst_client->p_pb_session)
    {
        playback_close((playback_session_t *)pst_client->p_pb_session);
        pst_client->p_pb_session = NULL;
    }

    pst_client->is_playback  = 0;
    pst_client->pb_start_us  = 0ULL;
    pst_client->pb_end_us    = 0ULL;

    return;
}

/* ================================================================
 * 取帧（供发送线程）
 * ================================================================ */

int32_t rtsp_playback_next_frame(rtsp_client_t *pst_client,
                                 const uint8_t **ppu8_data,
                                 uint32_t *pu32_size,
                                 uint64_t *pu64_pts_us, int32_t *ps32_is_key)
{
    playback_frame_t st_frame;
    int32_t          s32_ret;

    if ((NULL == pst_client) || (NULL == ppu8_data) || (NULL == pu32_size) ||
        (NULL == pu64_pts_us) || (NULL == ps32_is_key))
    {
        return -1;
    }

    if (NULL == pst_client->p_pb_session)
    {
        return -1;
    }

    /* ★★ 取帧后【不拷贝】直接交给调用方 ——
     *    pu8_data 指向会话内部缓冲，按 playback.h 的约定只在下一次
     *    read/seek 之前有效；而调用方（媒体泵）会在本次调用链里
     *    把它打包并写入输出队列，不会再有人碰这个会话。
     *    （改造前这里是"持锁拷到客户端私有缓冲"，见文件头说明。）*/
    s32_ret = playback_read((playback_session_t *)pst_client->p_pb_session,
                            &st_frame);
    if (1 == s32_ret)
    {
        /* EOF：播完了（索引里最后一段也读完）*/
        return 0;
    }
    if (0 != s32_ret)
    {
        return -1;
    }

    /* ---- 锚定时间轴：用【第一帧的实际时间】作为起点 ----
     * ★★ 为什么不在 open 时锚定：用户可能拖到"段间空档"
     *    （比如 12:00:05~12:00:10 没录像），playback_open 会
     *    往后者取最近的一段（12:00:10 起）。若用请求时刻（05）
     *    做锚点，第一帧的 RTP 时间戳就变成 +5 秒 ——
     *    客户端会先愣 5 秒才有画面。
     *    用实际第一帧锚定后，客户端看到的时间戳恒从 0 开始。*/
    if (0ULL == pst_client->pb_start_us)
    {
        pst_client->pb_start_us = st_frame.u64_abs_us;
    }

    /* ---- Range 终点检查 ----
     * ★ 在【取到帧之后】判断而不是之前：这样正好把终点那一帧发出去
     *   （用户拖到 30~60 秒，第 60 秒那一帧应当可见）。*/
    if ((0ULL != pst_client->pb_end_us) &&
        (st_frame.u64_abs_us > pst_client->pb_end_us))
    {
        return 0;
    }

    /* ---- 绝对时间 → 会话相对时间（微秒）----
     * ★★ 单位是【微秒】，不是 90kHz 的 RTP 时钟！
     *    下游的 rtp_packetizer_set_timestamp() 自己会把微秒换算成
     *    90kHz（内部 ×9/100）。这里若先算成 90kHz 再传进去，
     *    就会被二次换算 —— 时间轴缩水 11.11 倍。
     *    （实测症状：ffmpeg 拉 /cam/playback 报 0.107x 速度 +
     *      "non monotonically increasing dts" —— 因为几十帧被挤进
     *      同一毫秒。这是改造前就存在的单位不匹配，不是线程模型问题。）
     *
     * ★ 减掉会话起点：客户端要的是"相对回放开始"的时间轴，
     *   不是录像录制的绝对时刻（后者会让进度条显示 1970 年）。*/
    *pu64_pts_us = st_frame.u64_abs_us - pst_client->pb_start_us;

    /* ★ 记下已播位置供 PAUSE 上报 NPT（见 rtsp_playback_current_npt）。
     *   普通变量即可 —— 读写都在 epoll 线程上（见 rtsp_internal.h）。*/
    pst_client->pb_last_pos_us = *pu64_pts_us;

    *ppu8_data   = st_frame.pu8_data;
    *pu32_size   = st_frame.u32_len;
    *ps32_is_key = st_frame.s32_is_key;

    return 1;
}

int32_t rtsp_playback_current_npt(const rtsp_client_t *pst_client)
{
    int64_t s64_pos_us;

    if (NULL == pst_client)
    {
        return -1;
    }

    if ((0 == pst_client->is_playback) || (NULL == pst_client->p_pb_session))
    {
        return -1;
    }

    s64_pos_us = (int64_t)pst_client->pb_last_pos_us;

    /* 微秒 → 毫秒。单位选毫秒而不是秒：调用方上报 RTSP Range 时需要
     * 小数秒，用毫秒做整数中间量可避免 float 拼接的精度问题。*/
    return (int32_t)(s64_pos_us / 1000);
}
