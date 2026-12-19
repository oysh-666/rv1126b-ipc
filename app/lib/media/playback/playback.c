/**
 * @file    playback.c
 * @brief   录像回放实现：fragmented MP4 → Annex-B
 * @author  oysh
 * @date    2026-09-23
 *
 * 四处改进的设计理由见 playback.h。
 *
 * 本文件的两个关键实现细节（都是踩过坑的）：
 *
 * ① 【EOF 后不能 continue 重读】mov demuxer 对已 EOF 的 context
 *    恒返 EOF，直接 continue 会死循环。必须在 EOF 分支里
 *    【当场打开下一段】，而且不能回到循环顶部重读旧 context。
 *
 * ② 【解析文件名必须容忍序号后缀】我们的录像文件名是
 *    REC_YYYYMMDD_HHMMSS_NNNN.mp4（为避免同秒重名）。
 *    用 `sscanf("REC_%4d%2d%2d_%2d%2d%2d.mp4")` 会匹配失败 ——
 *    因为格式串要求 ".mp4" 紧跟秒，而实际还有 "_NNNN"。
 *    （sscanf 的 %d 会贪婪吃掉数字，所以即使写成
 *      "REC_%4d%2d%2d_%2d%2d%2d_%4d.mp4" 也能工作，
 *      但这样就不兼容无序号的老文件。两种都要认。）
 */

#define _GNU_SOURCE

#include "lib/media/playback/playback.h"
#include "lib/log/cam_log.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>

/* ================================================================
 * 内部类型
 * ================================================================ */

/** 索引项（可变部分内嵌在实例里）*/
typedef struct
{
    char     str_file[PLAYBACK_PATH_MAX];
    uint64_t u64_start_us;
    uint64_t u64_dur_us;        /**< 0 = 尚未实测 */
    uint8_t  u8_kind;
} pb_seg_t;

struct playback_t
{
    char     str_dir[PLAYBACK_DIR_MAX];
    uint32_t u32_include_kind;

    pb_seg_t st_segs[PLAYBACK_SEG_MAX];
    uint32_t u32_seg_count;
};

/** 回放会话（由一个实例 open 出来）
 * ★ 与 playback_t（索引实例）是【不同类型】—— 理由见 playback.h
 *   里 playback_session_t 的说明。*/
struct playback_session_t
{
    playback_t *pst_pb;         /**< 所属实例（取索引）*/
    uint32_t    u32_seg_idx;    /**< 当前段下标 */

    AVFormatContext *pst_fmt;
    int32_t          s32_vidx;
    AVBSFContext    *pst_bsf;
    AVPacket        *pst_pkt;

    uint8_t         *pu8_buf;   /**< 帧输出缓冲（跨 read 复用）*/
    size_t           st_buf_cap;
    uint32_t         u32_buf_len;

    uint64_t         u64_seg_start_us;  /**< 当前段起始绝对时间 */
};

/* ================================================================
 * 时间工具
 * ================================================================ */

/** Unix 秒 + 微秒 → 微秒 */
static uint64_t pb_make_us(time_t t_sec, int32_t s32_usec)
{
    return (uint64_t)t_sec * 1000000ULL + (uint64_t)s32_usec;
}

/* ================================================================
 * 文件名解析
 * ================================================================ */

/**
 * @brief   从文件名解析起始时间与类别
 * @param   str_name  文件名（不含路径）
 * @param   pu64_us   输出：起始 Unix 微秒
 * @param   pu8_kind  输出：类别
 * @return  0: 成功; -1: 不匹配（不是我们的录像文件）
 * @note    ★★ 必须同时认两种格式：
 *              REC_20260923_133000.mp4          （老格式，无序号）
 *              REC_20260923_133000_0001.mp4     （新格式，带序号）
 *            实现上先试带序号的、再试不带序号的 ——
 *            而不是靠一把 sscanf 硬匹配（那样必然漏一种）。
 *
 *          ★ 时间按【本地时区】解释（mktime），因为文件名是
 *            localtime 生成的。若这里用 timegm 就会差 8 小时
 *            （CST），表现为"录像列表时间对不上"。
 */
static int32_t pb_parse_name(const char *str_name, uint64_t *pu64_us,
                             uint8_t *pu8_kind)
{
    int32_t          s32_y, s32_mo, s32_d, s32_h, s32_mi, s32_s, s32_seq;
    struct tm        st_tm;
    time_t           t_sec;
    const char      *str_prefix;
    size_t           st_prefix_len;
    int32_t          s32_matched;

    /* ---- 判前缀并定类别 ---- */
    if (0 == strncmp(str_name, "REC_", 4u))
    {
        str_prefix = "REC_";
        *pu8_kind  = PLAYBACK_KIND_NORMAL;
    }
    else if (0 == strncmp(str_name, "EVT_", 4u))
    {
        str_prefix = "EVT_";
        *pu8_kind  = PLAYBACK_KIND_EVENT;
    }
    else
    {
        return -1;
    }

    st_prefix_len = strlen(str_prefix);

    /* ---- 先试带序号的新格式 ---- */
    s32_matched = sscanf(str_name + st_prefix_len, "%4d%2d%2d_%2d%2d%2d_%4d.mp4",
                         &s32_y, &s32_mo, &s32_d, &s32_h, &s32_mi, &s32_s,
                         &s32_seq);
    if (7 != s32_matched)
    {
        /* ---- 退回无序号的老格式 ---- */
        s32_matched = sscanf(str_name + st_prefix_len, "%4d%2d%2d_%2d%2d%2d.mp4",
                             &s32_y, &s32_mo, &s32_d, &s32_h, &s32_mi, &s32_s);
        if (6 != s32_matched)
        {
            return -1;
        }
    }

    /* ---- 合理性校验：拒绝明显非法的字段 ----
     * ★ 为什么需要：`sscanf` 的 `%2d` 会把 "99" 也吃进去，
     *   于是 "REC_20269999_999999.mp4" 这种垃圾名也会"匹配成功"，
     *   然后 mktime 把它归一化成某个合法时间，污染时间轴。
     *   加范围校验后这类名字会被正确地忽略。*/
    if ((s32_y < 2000) || (s32_y > 2199) ||
        (s32_mo < 1) || (s32_mo > 12) ||
        (s32_d < 1) || (s32_d > 31) ||
        (s32_h < 0) || (s32_h > 23) ||
        (s32_mi < 0) || (s32_mi > 59) ||
        (s32_s < 0) || (s32_s > 60))
    {
        return -1;
    }

    (void)memset(&st_tm, 0, sizeof(st_tm));
    st_tm.tm_year = s32_y - 1900;
    st_tm.tm_mon  = s32_mo - 1;
    st_tm.tm_mday = s32_d;
    st_tm.tm_hour = s32_h;
    st_tm.tm_min  = s32_mi;
    st_tm.tm_sec  = s32_s;
    st_tm.tm_isdst = -1;    /* 让 mktime 自己判断夏令时 */

    t_sec = mktime(&st_tm);
    if ((time_t)-1 == t_sec)
    {
        return -1;
    }

    *pu64_us = pb_make_us(t_sec, 0);

    return 0;
}

/* ================================================================
 * 索引构建
 * ================================================================ */

/** qsort 比较：按起始时间升序 */
static int pb_seg_cmp(const void *pv_a, const void *pv_b)
{
    const pb_seg_t *pst_a = (const pb_seg_t *)pv_a;
    const pb_seg_t *pst_b = (const pb_seg_t *)pv_b;

    if (pst_a->u64_start_us < pst_b->u64_start_us)
    {
        return -1;
    }
    if (pst_a->u64_start_us > pst_b->u64_start_us)
    {
        return 1;
    }

    return 0;
}

/** 类别是否被纳入 */
static int32_t pb_kind_wanted(const playback_t *pst_pb, uint8_t u8_kind)
{
    uint32_t u32_bit = (PLAYBACK_KIND_EVENT == u8_kind)
                       ? PLAYBACK_INCLUDE_EVENT : PLAYBACK_INCLUDE_NORMAL;

    return (0u != (pst_pb->u32_include_kind & u32_bit)) ? 1 : 0;
}

/**
 * @brief   扫目录建索引
 * @note    ★ 保留已实测的时长：同一个文件重扫时把旧 dur 带过来。
 *            否则每次 rescan 都会丢失精度、时间轴又变不准。
 */
static void pb_build_index(playback_t *pst_pb)
{
    DIR           *pst_dir;
    struct dirent *pst_entry;
    pb_seg_t      *past_old;
    uint32_t       u32_old_count;

    /* ---- 先存一份旧索引（用于保留实测时长）---- */
    past_old = NULL;
    u32_old_count = pst_pb->u32_seg_count;

    if (0u != u32_old_count)
    {
        past_old = (pb_seg_t *)malloc(sizeof(pb_seg_t) * u32_old_count);
        if (NULL != past_old)
        {
            (void)memcpy(past_old, pst_pb->st_segs,
                         sizeof(pb_seg_t) * u32_old_count);
        }
    }

    pst_pb->u32_seg_count = 0u;

    pst_dir = opendir(pst_pb->str_dir);
    if (NULL == pst_dir)
    {
        /* ★ 目录不存在不是错误（刚上电/SD 未挂载）—— 留空索引即可。*/
        CAM_LOG("scan: opendir '%s' failed: %s (empty timeline)",
                pst_pb->str_dir, strerror(errno));
        free(past_old);
        return;
    }

    while (NULL != (pst_entry = readdir(pst_dir)))
    {
        pb_seg_t *pst_seg;
        uint64_t  u64_start_us;
        uint8_t   u8_kind;

        if (pst_pb->u32_seg_count >= PLAYBACK_SEG_MAX)
        {
            CAM_LOG("scan: index full (%u), remaining files ignored",
                    PLAYBACK_SEG_MAX);
            break;
        }

        if (0 != pb_parse_name(pst_entry->d_name, &u64_start_us, &u8_kind))
        {
            continue;
        }

        if (0 == pb_kind_wanted(pst_pb, u8_kind))
        {
            continue;
        }

        /* ★ 显式做长度校验而不是把缓冲无限放大：
         *   若"目录 + 文件名"超过 str_file 容量，snprintf 会【静默截断】，
         *   于是这个索引项指向一个不存在的路径 —— 播放时才失败，
         *   而那时很难看出是这里截断的。
         *   GCC 的 -Wformat-truncation 就是为此报的警，顺着它加上校验。*/
        if ((strlen(pst_pb->str_dir) + 1u + strlen(pst_entry->d_name)) >=
            sizeof(pst_pb->st_segs[0].str_file))
        {
            CAM_LOG("scan: path too long, skipped: %s/%s", pst_pb->str_dir,
                    pst_entry->d_name);
            continue;
        }

        pst_seg = &pst_pb->st_segs[pst_pb->u32_seg_count];
        (void)memset(pst_seg, 0, sizeof(*pst_seg));

        /* ★ 用 memcpy 手工拼接而不是 snprintf：
         *   目标 pst_seg 与源 pst_pb->str_dir 都位于同一个 pst_pb 对象内，
         *   GCC 的 -Wrestrict 只看"是否同一数组对象"——
         *   它无法证明 str_file 与 str_dir 是不同成员，于是判为可能重叠。
         *   （严格来说它报得有道理：若将来两个缓冲改成同一块，
         *     snprintf 在重叠时是 UB。）
         *   手工拼接还顺带避免了两次 strlen（snprintf 要自己算长度）。*/
        {
            const char *str_dir_name = pst_pb->str_dir;
            size_t      st_dir_len   = strlen(str_dir_name);
            size_t      st_name_len  = strlen(pst_entry->d_name);

            /* 长度已在上面的检查里保证过，这里再夹一次防御 */
            if ((st_dir_len + 1u + st_name_len) < sizeof(pst_seg->str_file))
            {
                (void)memcpy(pst_seg->str_file, str_dir_name, st_dir_len);
                pst_seg->str_file[st_dir_len] = '/';
                (void)memcpy(&pst_seg->str_file[st_dir_len + 1u],
                             pst_entry->d_name, st_name_len + 1u);
            }
            else
            {
                CAM_LOG("scan: path too long, skipped: %s/%s", str_dir_name,
                        pst_entry->d_name);
                continue;
            }
        }

        pst_seg->u64_start_us = u64_start_us;
        pst_seg->u8_kind      = u8_kind;

        /* ---- 从旧索引继承实测时长（按文件名匹配）---- */
        if (NULL != past_old)
        {
            uint32_t u32_i;

            for (u32_i = 0u; u32_i < u32_old_count; u32_i++)
            {
                if (0 == strcmp(past_old[u32_i].str_file, pst_seg->str_file))
                {
                    pst_seg->u64_dur_us = past_old[u32_i].u64_dur_us;
                    break;
                }
            }
        }

        pst_pb->u32_seg_count++;
    }

    (void)closedir(pst_dir);
    free(past_old);

    qsort(pst_pb->st_segs, pst_pb->u32_seg_count, sizeof(pb_seg_t),
          pb_seg_cmp);

    CAM_LOG("scan: '%s' -> %u segments", pst_pb->str_dir,
            pst_pb->u32_seg_count);

    return;
}

/* ================================================================
 * 3. 生命周期
 * ================================================================ */

playback_t *playback_create(const char *str_dir, uint32_t u32_include_kind)
{
    playback_t *pst_pb;

    if ((NULL == str_dir) || ('\0' == str_dir[0]))
    {
        CAM_LOG("invalid dir");
        return NULL;
    }

    /* ★ 显式校验长度：截断后扫的是另一个目录，问题极难定位 */
    if (strlen(str_dir) >= PLAYBACK_DIR_MAX)
    {
        CAM_LOG("dir path too long (%zu >= %u)", strlen(str_dir),
                (unsigned)PLAYBACK_DIR_MAX);
        return NULL;
    }

    pst_pb = (playback_t *)calloc(1u, sizeof(*pst_pb));
    if (NULL == pst_pb)
    {
        CAM_LOG("out of memory");
        return NULL;
    }

    (void)snprintf(pst_pb->str_dir, sizeof(pst_pb->str_dir), "%s", str_dir);
    pst_pb->u32_include_kind = (0u != u32_include_kind) ? u32_include_kind
                                                        : PLAYBACK_INCLUDE_ALL;

    pb_build_index(pst_pb);

    CAM_LOG("created: dir=%s kinds=%u%s%s segs=%u",
            pst_pb->str_dir, pst_pb->u32_include_kind,
            (0u != (pst_pb->u32_include_kind & PLAYBACK_INCLUDE_NORMAL))
                ? " [normal]" : "",
            (0u != (pst_pb->u32_include_kind & PLAYBACK_INCLUDE_EVENT))
                ? " [event]" : "",
            pst_pb->u32_seg_count);

    return pst_pb;
}

int32_t playback_rescan(playback_t *pst_pb)
{
    if (NULL == pst_pb)
    {
        return -1;
    }

    pb_build_index(pst_pb);

    return 0;
}

void playback_destroy(playback_t *pst_pb)
{
    if (NULL == pst_pb)
    {
        return;
    }

    free(pst_pb);

    return;
}

/* ================================================================
 * 4. 索引查询
 * ================================================================ */

int32_t playback_get_stats(const playback_t *pst_pb, playback_stats_t *pst_out)
{
    uint32_t u32_index;

    if ((NULL == pst_pb) || (NULL == pst_out))
    {
        return -1;
    }

    (void)memset(pst_out, 0, sizeof(*pst_out));

    pst_out->u32_total = pst_pb->u32_seg_count;

    for (u32_index = 0u; u32_index < pst_pb->u32_seg_count; u32_index++)
    {
        const pb_seg_t *pst_seg = &pst_pb->st_segs[u32_index];

        if (PLAYBACK_KIND_EVENT == pst_seg->u8_kind)
        {
            pst_out->u32_event++;
        }
        else
        {
            pst_out->u32_normal++;
        }

        if (0u == u32_index)
        {
            pst_out->u64_first_us = pst_seg->u64_start_us;
        }
        pst_out->u64_last_us = pst_seg->u64_start_us;

        if (0ULL != pst_seg->u64_dur_us)
        {
            pst_out->u64_total_dur_us += pst_seg->u64_dur_us;
            pst_out->u32_probed++;
        }
    }

    return 0;
}

int32_t playback_list_segments(const playback_t *pst_pb,
                               playback_seg_info_t *pst_out, uint32_t u32_cap)
{
    uint32_t u32_count;
    uint32_t u32_index;

    if ((NULL == pst_pb) || (NULL == pst_out))
    {
        return -1;
    }

    u32_count = (pst_pb->u32_seg_count < u32_cap) ? pst_pb->u32_seg_count
                                                  : u32_cap;

    for (u32_index = 0u; u32_index < u32_count; u32_index++)
    {
        const pb_seg_t *pst_seg = &pst_pb->st_segs[u32_index];

        (void)snprintf(pst_out[u32_index].str_file,
                       sizeof(pst_out[u32_index].str_file), "%s",
                       pst_seg->str_file);
        pst_out[u32_index].u64_start_us = pst_seg->u64_start_us;
        pst_out[u32_index].u64_dur_us   = pst_seg->u64_dur_us;
        pst_out[u32_index].u8_kind      = pst_seg->u8_kind;
    }

    return (int32_t)u32_count;
}

int32_t playback_probe(playback_t *pst_pb, uint32_t u32_index,
                       uint64_t *pu64_dur_us)
{
    pb_seg_t        *pst_seg;
    AVFormatContext *pst_fmt = NULL;
    int64_t          s64_dur;

    if ((NULL == pst_pb) || (NULL == pu64_dur_us) ||
        (u32_index >= pst_pb->u32_seg_count))
    {
        return -1;
    }

    pst_seg = &pst_pb->st_segs[u32_index];

    /* ★ 已实测过就直接返回（缓存），避免重复读文件 */
    if (0ULL != pst_seg->u64_dur_us)
    {
        *pu64_dur_us = pst_seg->u64_dur_us;
        return 0;
    }

    if (0 != avformat_open_input(&pst_fmt, pst_seg->str_file, NULL, NULL))
    {
        CAM_LOG("probe: open '%s' failed", pst_seg->str_file);
        return -2;
    }

    /* ★ find_stream_info 是必需的：fragmented MP4 的时长信息
     *   可能只在 fragment 索引里，不读就无法得到 duration。
     *   （代价是读一部分数据，但比读完整文件便宜得多。）*/
    (void)avformat_find_stream_info(pst_fmt, NULL);

    s64_dur = pst_fmt->duration;    /* 单位 AV_TIME_BASE（微秒）*/

    avformat_close_input(&pst_fmt);

    if (s64_dur <= 0)
    {
        /* ★ 时长读不到时用"到下一段起点"作为占位？
         *   不 —— 那样会把空档算成录像。这里明确返回 0，
         *   由调用方按"未知"处理（playback_has 有兜底策略）。*/
        CAM_LOG("probe: '%s' has no duration info", pst_seg->str_file);
        *pu64_dur_us = 0ULL;
        return 0;
    }

    pst_seg->u64_dur_us = (uint64_t)s64_dur;
    *pu64_dur_us = pst_seg->u64_dur_us;

    return 0;
}

int32_t playback_has(const playback_t *pst_pb, uint64_t u64_us)
{
    uint32_t u32_index;

    if (NULL == pst_pb)
    {
        return 0;
    }

    for (u32_index = 0u; u32_index < pst_pb->u32_seg_count; u32_index++)
    {
        const pb_seg_t *pst_seg = &pst_pb->st_segs[u32_index];

        if (u64_us < pst_seg->u64_start_us)
        {
            continue;
        }

        /* ---- 时长已知：严格判区间 ---- */
        if (0ULL != pst_seg->u64_dur_us)
        {
            if (u64_us < (pst_seg->u64_start_us + pst_seg->u64_dur_us))
            {
                return 1;
            }
            continue;
        }

        /* ---- 时长未知：保守地判到下一段起点 ----
         * ★ 宁可误判为"有"：用户点了却播不出来比"多标一段"
         *   体验差得多。所以这里用"下一段起点"当上界 ——
         *   对连续常录这就是精确的（段是紧邻的）；
         *   对稀疏的事件录像会把空档也算进去，但那是可接受的乐观。*/
        {
            uint64_t u64_upper;

            if ((u32_index + 1u) < pst_pb->u32_seg_count)
            {
                u64_upper = pst_pb->st_segs[u32_index + 1u].u64_start_us;
            }
            else
            {
                /* 最后一段且时长未知：无法判断上界，
                 * 用一个大但有限的窗口（1 小时）兜底 ——
                 * 不用 UINT64_MAX，那会让"查询任何未来时间"都返回有。*/
                u64_upper = pst_seg->u64_start_us + 3600ULL * 1000000ULL;
            }

            if (u64_us < u64_upper)
            {
                return 1;
            }
        }
    }

    return 0;
}

/* ================================================================
 * 5. 回放会话
 * ================================================================ */

/** 关掉会话里打开的文件资源（保留 pu8_buf 供续段复用）*/
static void pb_close_stream(playback_session_t *pst_sess)
{
    if (NULL != pst_sess->pst_bsf)
    {
        av_bsf_free(&pst_sess->pst_bsf);
    }
    if (NULL != pst_sess->pst_fmt)
    {
        avformat_close_input(&pst_sess->pst_fmt);
    }
    if (NULL != pst_sess->pst_pkt)
    {
        av_packet_free(&pst_sess->pst_pkt);
    }

    pst_sess->pst_bsf = NULL;
    pst_sess->pst_fmt = NULL;
    pst_sess->pst_pkt = NULL;
    pst_sess->s32_vidx = -1;
    pst_sess->u32_buf_len = 0u;

    return;
}

/**
 * @brief   打开第 idx 段并定位到 t_seek
 * @return  0: 成功; -1: 失败（已清理，会话可复用）
 */
static int32_t pb_open_seg(playback_session_t *pst_sess, uint32_t u32_idx,
                           uint64_t u64_seek_us)
{
    playback_t              *pst_pb  = pst_sess->pst_pb;
    const pb_seg_t          *pst_seg = &pst_pb->st_segs[u32_idx];
    const AVCodecParameters *pst_par;
    AVStream                *pst_stream;
    int64_t                  s64_seek_ts;

    pb_close_stream(pst_sess);

    if (0 != avformat_open_input(&pst_sess->pst_fmt, pst_seg->str_file, NULL,
                                 NULL))
    {
        CAM_LOG("open '%s' failed", pst_seg->str_file);
        return -1;
    }

    if (avformat_find_stream_info(pst_sess->pst_fmt, NULL) < 0)
    {
        CAM_LOG("find_stream_info '%s' failed", pst_seg->str_file);
        goto on_fail;
    }

    pst_sess->s32_vidx = av_find_best_stream(pst_sess->pst_fmt,
                                             AVMEDIA_TYPE_VIDEO, -1, -1,
                                             NULL, 0);
    if (pst_sess->s32_vidx < 0)
    {
        CAM_LOG("no video stream in '%s'", pst_seg->str_file);
        goto on_fail;
    }

    pst_stream = pst_sess->pst_fmt->streams[pst_sess->s32_vidx];
    pst_par    = pst_stream->codecpar;

    pst_sess->pst_pkt = av_packet_alloc();
    if (NULL == pst_sess->pst_pkt)
    {
        CAM_LOG("av_packet_alloc failed");
        goto on_fail;
    }

    /* ---- MP4 → Annex-B ----
     * ★ 判据：extradata[0] == 1 说明是 AVCDecoderConfigurationRecord
     *   （MP4/AVCC 格式），必须转换才能交给 RTP 打包。
     *   若 extradata 已经是 start code 开头的 Annex-B，则不需要 bsf。
     *
     * ★ H.265 用 hevc_mp4toannexb（名字不同，别照抄）*/
    {
        const char *str_filter = NULL;

        if ((AV_CODEC_ID_H264 == pst_par->codec_id) &&
            (pst_par->extradata_size > 0) && (1 == pst_par->extradata[0]))
        {
            str_filter = "h264_mp4toannexb";
        }
        else if ((AV_CODEC_ID_HEVC == pst_par->codec_id) &&
                 (pst_par->extradata_size > 0) && (1 == pst_par->extradata[0]))
        {
            str_filter = "hevc_mp4toannexb";
        }

        if (NULL != str_filter)
        {
            const AVBitStreamFilter *pst_bf = av_bsf_get_by_name(str_filter);

            if ((NULL == pst_bf) ||
                (0 != av_bsf_alloc(pst_bf, &pst_sess->pst_bsf)))
            {
                CAM_LOG("bsf alloc '%s' failed", str_filter);
                goto on_fail;
            }

            if (0 != avcodec_parameters_copy(pst_sess->pst_bsf->par_in,
                                             pst_par))
            {
                CAM_LOG("bsf par copy failed");
                goto on_fail;
            }
            pst_sess->pst_bsf->time_base_in = pst_stream->time_base;

            if (0 != av_bsf_init(pst_sess->pst_bsf))
            {
                CAM_LOG("bsf init '%s' failed", str_filter);
                goto on_fail;
            }
        }
    }

    pst_sess->u32_seg_idx      = u32_idx;
    pst_sess->u64_seg_start_us = pst_seg->u64_start_us;
    pst_sess->u32_buf_len      = 0u;

    /* ---- 定位到目标时刻 ----
     * ★ 用 AVSEEK_FLAG_BACKWARD 让它退到【前一个关键帧】：
     *   从任意帧开始解码会花屏（P 帧缺参考帧）。
     *   代价是位置略早（最多一个 GOP）。*/
    if (u64_seek_us > pst_seg->u64_start_us)
    {
        s64_seek_ts = av_rescale_q((int64_t)(u64_seek_us - pst_seg->u64_start_us),
                                   (AVRational){1, 1000000},
                                   pst_stream->time_base);
        if (avformat_seek_file(pst_sess->pst_fmt, pst_sess->s32_vidx,
                               INT64_MIN, s64_seek_ts, s64_seek_ts,
                               AVSEEK_FLAG_BACKWARD) < 0)
        {
            /* ★ 定位失败不致命：退回从头读（精度差但能出流）*/
            CAM_LOG("seek in '%s' to %lld failed, playing from start",
                    pst_seg->str_file, (long long)s64_seek_ts);
        }
    }

    /* ★ 打开成功的段顺手回填实测时长（省一次 probe 调用）*/
    if (0ULL == pst_pb->st_segs[u32_idx].u64_dur_us)
    {
        if (pst_sess->pst_fmt->duration > 0)
        {
            pst_pb->st_segs[u32_idx].u64_dur_us =
                (uint64_t)pst_sess->pst_fmt->duration;
        }
    }

    /* ================================================================
     * ★★ B 帧检测 —— 本模块对码流结构有【硬性前提】
     *
     * ★ 前提：码流必须是 I/P 结构（无 B 帧），这样 PTS 才单调递增。
     *   本模块的 frame.u64_abs_us = 段起点 + 段内 pts，隐含假设
     *   "pts 随帧序单调"。有 B 帧时 pts 是【显示顺序】而包是
     *   【解码顺序】，两者不一致 → 时间戳会来回跳。
     *
     * ★ 为什么会静默出问题：时间戳倒退不会让本模块报错 ——
     *   它只是把帧发出去。真正受影响的是下游播放器：
     *   PTS 倒退会让它花屏、回跳、或直接丢帧。
     *   所以【必须在这里主动检测并大声告警】，
     *   否则现场表现为"回放花屏"而没人知道根因在编码参数。
     *
     * ★ 生产环境为什么不会有 B 帧：
     *   MPP 实时编码默认 0 B 帧（B 帧会引入额外延迟，
     *   实时监控场景不可接受）。实测生产码流 has_b_frames=0。
     *   所以这条告警是"防呆"—— 有人改了编码器配置时能立刻发现。
     *
     * ★ 为什么不去"修复"（比如按 dts 排序重排包）：
     *   那等于在本模块里实现一个解码顺序→显示顺序的重排缓冲，
     *   复杂度与延迟都不划算。正确做法是让编码器别产出 B 帧。
     * ================================================================ */
    if ((pst_stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) &&
        (pst_stream->codecpar->video_delay > 0))
    {
        CAM_LOG_ERR("!! '%s' has B-frames (video_delay=%d) - playback "
                "timestamps may go BACKWARD, players may show garbage. "
                "Encoder must disable B-frames (MPP default); check "
                "video_encoder cfg.",
                pst_seg->str_file, pst_stream->codecpar->video_delay);
    }

    return 0;

on_fail:
    pb_close_stream(pst_sess);
    return -1;
}

/**
 * @brief   把当前 packet 拷进会话缓冲并填出参
 * @return  0: 成功; -1: 内存不足
 */
static int32_t pb_fill_frame(playback_session_t *pst_sess,
                             playback_frame_t *pst_frame)
{
    AVStream *pst_stream = pst_sess->pst_fmt->streams[pst_sess->s32_vidx];
    uint32_t  u32_len    = (uint32_t)pst_sess->pst_pkt->size;
    uint64_t  u64_pts_us;

    if (u32_len > pst_sess->st_buf_cap)
    {
        uint8_t *pu8_new = (uint8_t *)realloc(pst_sess->pu8_buf, u32_len);

        if (NULL == pu8_new)
        {
            return -1;
        }
        pst_sess->pu8_buf    = pu8_new;
        pst_sess->st_buf_cap = u32_len;
    }

    (void)memcpy(pst_sess->pu8_buf, pst_sess->pst_pkt->data, u32_len);
    pst_sess->u32_buf_len = u32_len;

    /* ---- 绝对时间戳 ----
     * ★ 段起点（绝对）+ 段内 pts（相对）→ 跨段天然连续：
     *   新段的 pts 从 0 起，叠加新段起点即得连续的绝对时间。
     *   这样客户端不需要知道"换了一个文件"。*/
    if ((AV_NOPTS_VALUE == pst_sess->pst_pkt->pts) ||
        (NULL == pst_stream))
    {
        u64_pts_us = 0ULL;
    }
    else
    {
        u64_pts_us = (uint64_t)(pst_sess->pst_pkt->pts *
                                av_q2d(pst_stream->time_base) * 1000000.0);
    }

    pst_frame->pu8_data   = pst_sess->pu8_buf;
    pst_frame->u32_len    = u32_len;
    pst_frame->s32_is_key = ((pst_sess->pst_pkt->flags & AV_PKT_FLAG_KEY) != 0)
                            ? 1 : 0;
    pst_frame->u64_abs_us = pst_sess->u64_seg_start_us + u64_pts_us;

    return 0;
}

playback_session_t *playback_open(playback_t *pst_pb, uint64_t u64_start_us)
{
    playback_session_t *pst_sess;
    uint32_t            u32_index;
    int32_t             s32_found = -1;

    if (NULL == pst_pb)
    {
        return NULL;
    }

    if (0u == pst_pb->u32_seg_count)
    {
        CAM_LOG("open: no recordings indexed");
        return NULL;
    }

    /* ---- 找目标段 ----
     * ★ 优先"包含该时刻"的段；找不到就取【之后最近】的段
     *   （用户拖到段间空档时，往后播比报错合理）。*/
    for (u32_index = 0u; u32_index < pst_pb->u32_seg_count; u32_index++)
    {
        const pb_seg_t *pst_seg = &pst_pb->st_segs[u32_index];

        if (u64_start_us < pst_seg->u64_start_us)
        {
            /* 还没到这一段 —— 说明目标在空档里，就用它 */
            s32_found = (int32_t)u32_index;
            break;
        }

        if (0ULL != pst_seg->u64_dur_us)
        {
            if (u64_start_us < (pst_seg->u64_start_us + pst_seg->u64_dur_us))
            {
                s32_found = (int32_t)u32_index;
                break;
            }
        }
        else
        {
            /* 时长未知：乐观地认为目标落在本段（与 playback_has 一致）*/
            s32_found = (int32_t)u32_index;
            break;
        }
    }

    if (s32_found < 0)
    {
        /* 比所有段都晚 —— 从最后一段播 */
        s32_found = (int32_t)(pst_pb->u32_seg_count - 1u);
        CAM_LOG("open: %llu us is after all segments, using last one",
                (unsigned long long)u64_start_us);
    }

    pst_sess = (playback_session_t *)calloc(1u, sizeof(*pst_sess));
    if (NULL == pst_sess)
    {
        CAM_LOG("out of memory for session");
        return NULL;
    }

    pst_sess->pst_pb = pst_pb;
    pst_sess->s32_vidx = -1;

    if (0 != pb_open_seg(pst_sess, (uint32_t)s32_found, u64_start_us))
    {
        free(pst_sess);
        return NULL;
    }

    CAM_LOG("open: seg %d/%u '%s' from %llu us",
            s32_found, pst_pb->u32_seg_count,
            pst_pb->st_segs[s32_found].str_file,
            (unsigned long long)u64_start_us);

    return pst_sess;
}

int32_t playback_read(playback_session_t *pst_sess, playback_frame_t *pst_frame)
{
    if ((NULL == pst_sess) || (NULL == pst_frame))
    {
        return -1;
    }

    for (;;)
    {
        int32_t s32_ret;

        if (NULL == pst_sess->pst_fmt)
        {
            return 1;       /* 无打开的文件 = 播完 */
        }

        s32_ret = av_read_frame(pst_sess->pst_fmt, pst_sess->pst_pkt);

        if (AVERROR_EOF == s32_ret)
        {
            /* ============================================================
             * ★★ 本段读完 → 【当场】打开下一段
             *
             * 绝不能在这里 continue 回循环顶部再 av_read_frame：
             * 对已 EOF 的 demuxer 重复读会【恒返 EOF】→ 死循环。
             * 必须在 EOF 分支内完成换段，然后 continue 去读【新】文件。
             * ============================================================ */
            uint32_t u32_next = pst_sess->u32_seg_idx + 1u;

            if (u32_next >= pst_sess->pst_pb->u32_seg_count)
            {
                return 1;   /* 真的播完了 */
            }

            if (0 != pb_open_seg(pst_sess, u32_next,
                                 pst_sess->pst_pb->st_segs[u32_next].u64_start_us))
            {
                /* ★ 下一段打不开 → 当作播完（返回 1）而不是错误。
                 *   理由见 playback.h 里 playback_read 的注释：
                 *   单个文件损坏不该让客户端认为服务器故障。*/
                CAM_LOG("next segment unreadable, treating as end of playback");
                return 1;
            }

            continue;       /* 去读新文件 */
        }

        if (s32_ret < 0)
        {
            return -1;
        }

        /* ---- 只要视频流 ---- */
        if (pst_sess->pst_pkt->stream_index != pst_sess->s32_vidx)
        {
            av_packet_unref(pst_sess->pst_pkt);
            continue;
        }

        /* ---- MP4 → Annex-B ---- */
        if (NULL != pst_sess->pst_bsf)
        {
            if (av_bsf_send_packet(pst_sess->pst_bsf, pst_sess->pst_pkt) < 0)
            {
                av_packet_unref(pst_sess->pst_pkt);
                return -1;
            }

            s32_ret = av_bsf_receive_packet(pst_sess->pst_bsf,
                                            pst_sess->pst_pkt);
            if (s32_ret < 0)
            {
                av_packet_unref(pst_sess->pst_pkt);
                if (AVERROR(EAGAIN) == s32_ret)
                {
                    continue;   /* bsf 需要更多输入 */
                }
                return -1;
            }
        }

        if (0 != pb_fill_frame(pst_sess, pst_frame))
        {
            av_packet_unref(pst_sess->pst_pkt);
            return -1;
        }

        av_packet_unref(pst_sess->pst_pkt);
        return 0;
    }
}

int32_t playback_seek(playback_session_t *pst_sess, uint64_t u64_seek_us)
{
    uint32_t            u32_index;
    int32_t             s32_found = -1;

    if (NULL == pst_sess)
    {
        return -1;
    }

    for (u32_index = 0u; u32_index < pst_sess->pst_pb->u32_seg_count; u32_index++)
    {
        const pb_seg_t *pst_seg = &pst_sess->pst_pb->st_segs[u32_index];

        if (u64_seek_us < pst_seg->u64_start_us)
        {
            s32_found = (int32_t)u32_index;
            break;
        }

        if (0ULL != pst_seg->u64_dur_us)
        {
            if (u64_seek_us < (pst_seg->u64_start_us + pst_seg->u64_dur_us))
            {
                s32_found = (int32_t)u32_index;
                break;
            }
        }
        else
        {
            s32_found = (int32_t)u32_index;
            break;
        }
    }

    if (s32_found < 0)
    {
        return -1;      /* 目标在所有段之后 —— 无录像可放 */
    }

    /* ★ 同一个段也要重新 open：seek 到段内另一处必须重新定位，
     *   而"重新 open"是最省心的实现（关闭+打开+seek 都封在 pb_open_seg 里）。*/
    return pb_open_seg(pst_sess, (uint32_t)s32_found, u64_seek_us);
}

void playback_close(playback_session_t *pst_sess)
{
    if (NULL == pst_sess)
    {
        return;
    }

    pb_close_stream(pst_sess);
    free(pst_sess->pu8_buf);
    free(pst_sess);

    return;
}
