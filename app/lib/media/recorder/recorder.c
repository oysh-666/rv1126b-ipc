/**
 * @file    recorder.c
 * @brief   常录模块：H.264/H.265 → fragmented MP4 循环录制
 * @author  oysh
 * @date    2026-09-23
 *
 * 关键设计见 recorder.h 的注释（四个决策都是踩坑换来的）。
 *
 * 本文件相比旧实现的改动：
 *   ① 分辨率/帧率/路径/配额全部来自配置，不再硬编码
 *      （旧版写死 1080x1920 竖屏 + /mnt/sdcard/record）
 *   ② 支持 H.265（旧版只有 H.264）
 *   ③ 单实例句柄化（旧版用文件级 static 全局，无法多路）
 *   ④ NAL 扫描抽成独立函数，便于单测
 */

#define _GNU_SOURCE

#include "lib/media/recorder/recorder.h"
#include "lib/log/cam_log.h"

#include <dirent.h>
#include <errno.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* ================================================================
 * 内部类型
 * ================================================================ */

/** 当前录制段 */
typedef struct
{
    AVFormatContext *pst_fmt;       /**< muxer 上下文 */
    AVStream        *pst_stream;    /**< 视频流 */

    /** ★ 为什么是 RECORDER_PATH_MAX * 2 而不是 RECORDER_PATH_MAX：
     *  路径 = 目录（配置里最长 255）+ '/' + 文件名（约 23）。
     *  用 256 时 GCC 的 -Wformat-truncation 会（正确地）报"可能被截断"。
     *  缓冲必须能装下【目录 + 文件名】，不能只按目录大小开。*/
    char             str_path[RECORDER_PATH_MAX * 2];

    uint32_t         u32_frame_cnt; /**< 本段已写帧数 */
} rec_seg_t;

struct recorder_t
{
    recorder_config_t st_cfg;

    rec_seg_t         st_seg;       /**< 当前段（按值持有，避免 malloc 配对）*/
    int32_t           s32_active;   /**< 1 = 正在录 */
    int32_t           s32_fps;      /**< 生效帧率（用于 PTS 步长）*/
    uint32_t          u32_seg_sec;  /**< 生效段时长 */
    uint64_t          u64_max_bytes;/**< 生效配额 */

    uint64_t          u64_total_frames;
    uint64_t          u64_total_bytes;
    uint64_t          u64_segments;
    uint64_t          u64_quota_deleted;
    uint32_t          u32_seg_seq;  /**< 段序号：保证同秒内切片不重名 */

    pthread_mutex_t   st_lock;      /**< 保护以上全部字段 */
};

/* ================================================================
 * 进程级「正在写入的文件」登记表
 * ================================================================
 * ★★ 为什么需要它（而不是只比较"是不是自己当前段"）：
 *    常录与事件录像是【两个独立实例】但共用同一个目录。
 *    常录的配额回收会扫到事件录像正在写的 EVT_ 文件 ——
 *    它当然"不是自己的当前段"，于是会被删掉。
 *    unlink 已打开的 fd 不会报错，数据写进无目录项的 inode，
 *    文件一关闭就消失 → 【事件录像静默丢失，零报错】。
 *
 *    所以保护必须是【进程级、跨实例】的：所有实例共用一个登记表，
 *    enforce_quota 跳过表里的任何路径，不管它属于哪个实例。
 */

#define REC_PATH_TRACK_MAX      (8u)

static pthread_mutex_t g_st_path_track_lock = PTHREAD_MUTEX_INITIALIZER;
static char            g_astr_active_paths[REC_PATH_TRACK_MAX][RECORDER_PATH_MAX * 2];
static uint32_t        g_u32_active_path_count;

/**
 * @brief   登记一个正在写入的路径
 * @return  0: 成功; -1: 表满（说明实例泄漏，见下）
 * @note    ★ 表满时不覆盖已有项 —— 那会让被覆盖的那个文件失去保护。
 *            宁可这次不登记（调用方会打日志），也不能破坏已有的保护。
 *          ★ 正常情况最多 2 项（常录 1 + 事件录像 1），8 足够宽松。
 */
static int32_t active_path_add(const char *str_path)
{
    uint32_t u32_index;
    int32_t  s32_result = -1;

    (void)pthread_mutex_lock(&g_st_path_track_lock);

    /* 去重：同一路径只登记一次（防止调用方重复 add 漏 remove）*/
    for (u32_index = 0u; u32_index < g_u32_active_path_count; u32_index++)
    {
        if (0 == strcmp(g_astr_active_paths[u32_index], str_path))
        {
            s32_result = 0;
            break;
        }
    }

    if ((0 != s32_result) && (g_u32_active_path_count < REC_PATH_TRACK_MAX))
    {
        (void)snprintf(g_astr_active_paths[g_u32_active_path_count],
                       sizeof(g_astr_active_paths[0]), "%s", str_path);
        g_u32_active_path_count++;
        s32_result = 0;
    }

    (void)pthread_mutex_unlock(&g_st_path_track_lock);

    return s32_result;
}

/**
 * @brief   注销一个路径
 * @note    ★ 必须会被调用：漏掉就会永久占用一个表位，
 *            且那个路径再也删不掉（长期运行会漏文件）。
 */
static void active_path_remove(const char *str_path)
{
    uint32_t u32_index;

    (void)pthread_mutex_lock(&g_st_path_track_lock);

    for (u32_index = 0u; u32_index < g_u32_active_path_count; u32_index++)
    {
        if (0 == strcmp(g_astr_active_paths[u32_index], str_path))
        {
            /* 把尾项搬过来覆盖（不保序，但顺序无意义）。
             * ★★ 必须用 memmove 而不是 snprintf：
             *    虽然两个数组元素在逻辑上不重叠，但 GCC 的
             *    -Wrestrict 只看指针所属的【同一数组对象】——
             *    它看到目标与源都来自 g_astr_active_paths，
             *    就报 "argument 4 overlaps destination object"。
             *    而且它是对的：如果 u32_index == count-1，
             *    源与目标就是同一块内存，snprintf 会踩到 UB。*/
            g_u32_active_path_count--;
            if (u32_index != g_u32_active_path_count)
            {
                (void)memmove(g_astr_active_paths[u32_index],
                              g_astr_active_paths[g_u32_active_path_count],
                              sizeof(g_astr_active_paths[0]));
            }
            g_astr_active_paths[g_u32_active_path_count][0] = '\0';
            break;
        }
    }

    (void)pthread_mutex_unlock(&g_st_path_track_lock);

    return;
}

/**
 * @brief   某个路径是否正被任何实例写入
 */
static int32_t active_path_contains(const char *str_path)
{
    uint32_t u32_index;
    int32_t  s32_found = 0;

    (void)pthread_mutex_lock(&g_st_path_track_lock);

    for (u32_index = 0u; u32_index < g_u32_active_path_count; u32_index++)
    {
        if (0 == strcmp(g_astr_active_paths[u32_index], str_path))
        {
            s32_found = 1;
            break;
        }
    }

    (void)pthread_mutex_unlock(&g_st_path_track_lock);

    return s32_found;
}

int32_t recorder_is_path_active(const char *str_path)
{
    if (NULL == str_path)
    {
        return 0;
    }

    return active_path_contains(str_path);
}

/* ================================================================
 * NAL 扫描：判断是否含 IDR
 * ================================================================ */

/**
 * @brief   扫 Annex-B 码流，判断是否含 IDR（H.264 type 5 / H.265 type 19/20）
 * @return  1 = 含 IDR; 0 = 不含
 *
 * ★★ 为什么必须自己扫，不能信编码器的 is_key：
 *    MPP 的 KEY_OUTPUT_INTRA meta 在本 SDK 上【恒为 0】。
 *    实测：303 帧码流报 keys=0，而 ffprobe 扫同一份数据得到 11 个关键帧。
 *
 * ★ 为什么必须遍历【所有】NAL 而不是只看第一个：
 *    IDR 帧的结构是 SPS(7) + PPS(8) + IDR(5)，IDR 在中间。
 *    只看第一个 NAL 会拿到 SPS，误判为非关键帧。
 *
 * ★ 起始码同时支持 3 字节（00 00 01）与 4 字节（00 00 00 01）。
 *    扫描时若只按 3 字节跳，4 字节的会被重复计数（i=0 匹配 4 字节、
 *    i=2 又匹配 3 字节），导致 NAL 边界错乱。
 */
static int32_t nal_contains_idr(const uint8_t *pu8_data, uint32_t u32_size,
                                int32_t s32_is_h265)
{
    uint32_t u32_pos = 0u;

    while (u32_pos + 3u < u32_size)
    {
        uint32_t u32_sc_len;
        uint32_t u32_nal_pos;
        uint8_t  u8_nal_type;

        /* ---- 找起始码 ---- */
        if (!((0u == pu8_data[u32_pos]) && (0u == pu8_data[u32_pos + 1u]) &&
              (1u == pu8_data[u32_pos + 2u])))
        {
            u32_pos++;
            continue;
        }

        u32_sc_len = ((u32_pos + 3u < u32_size) &&
                      (0u == pu8_data[u32_pos + 2u]) &&
                      (1u == pu8_data[u32_pos + 3u])) ? 4u : 3u;

        u32_nal_pos = u32_pos + u32_sc_len;
        if (u32_nal_pos >= u32_size)
        {
            break;
        }

        if (0 != s32_is_h265)
        {
            /* H.265：NAL 头 2 字节，type = (byte0 >> 1) & 0x3F
             * IDR_W_RADL = 19, IDR_N_LP = 20 */
            u8_nal_type = (uint8_t)((pu8_data[u32_nal_pos] >> 1) & 0x3Fu);
            if ((19u == u8_nal_type) || (20u == u8_nal_type))
            {
                return 1;
            }
        }
        else
        {
            /* H.264：NAL 头 1 字节，type = byte0 & 0x1F，IDR = 5 */
            u8_nal_type = (uint8_t)(pu8_data[u32_nal_pos] & 0x1Fu);
            if (5u == u8_nal_type)
            {
                return 1;
            }
        }

        /* ---- 跳到下一个起始码（不能 u32_pos++，理由见函数头注释）---- */
        u32_pos = u32_nal_pos;
        for (;;)
        {
            if (u32_pos + 2u >= u32_size)
            {
                u32_pos = u32_size;
                break;
            }
            if ((0u == pu8_data[u32_pos]) && (0u == pu8_data[u32_pos + 1u]) &&
                (1u == pu8_data[u32_pos + 2u]))
            {
                break;
            }
            u32_pos++;
        }
    }

    return 0;
}

int32_t recorder_probe_keyframe(const uint8_t *pu8_data, uint32_t u32_size,
                                int32_t s32_is_h265)
{
    if ((NULL == pu8_data) || (0u == u32_size))
    {
        return 0;
    }

    return nal_contains_idr(pu8_data, u32_size, s32_is_h265);
}

/**
 * @brief   生成段文件名 <dir>/REC_YYYYMMDD_HHMMSS_NNNN.mp4
 * @note    ★★ 为什么必须带 _NNNN 序号（而不是只用秒级时间戳）：
 *            时间戳只有【秒】精度。同秒内发生两次切片（手动 rotate、
 *            或段时长很短、或上次遗留文件）就会产生同名文件 →
 *            新段直接覆盖旧段 → 录像【静默丢失】。
 *            这是单元测试 test_rotation 抓出来的真实缺陷。
 *          ★ 序号还能保证 strcmp 排序 = 时间序（配额回收依赖这一点）：
 *            时间戳在前、序号在后，同一秒内序号大的排在后面（更新）。
 *          ★ 若名字仍被占用（跨进程/重启后序号归零），继续递增重试 ——
 *            宁可用一个不同的名字，也不能覆盖已有录像。
 */
static void make_seg_name(recorder_t *pst_recorder, char *str_out,
                          size_t st_size)
{
    time_t    st_now = time(NULL);
    struct tm st_tm;
    uint32_t  u32_try;
    const char *str_prefix = pst_recorder->st_cfg.str_prefix;

    (void)localtime_r(&st_now, &st_tm);

    for (u32_try = 0u; u32_try < 1000u; u32_try++)
    {
        (void)snprintf(str_out, st_size,
                       "%s/%s%04d%02d%02d_%02d%02d%02d_%04u.mp4",
                       pst_recorder->st_cfg.str_dir, str_prefix,
                       st_tm.tm_year + 1900, st_tm.tm_mon + 1, st_tm.tm_mday,
                       st_tm.tm_hour, st_tm.tm_min, st_tm.tm_sec,
                       pst_recorder->u32_seg_seq);

        /* 名字没被占用就能用 */
        if (0 != access(str_out, F_OK))
        {
            break;
        }

        pst_recorder->u32_seg_seq++;
    }

    pst_recorder->u32_seg_seq++;

    return;
}

/**
 * @brief   打开一个新段
 * @return  0: 成功; -1: 失败
 * @note    ★ fragmented MP4 的 movflags 组合是掉电安全的关键，
 *            理由见 recorder.h。
 */
static int32_t seg_open(recorder_t *pst_recorder)
{
    rec_seg_t       *pst_seg = &pst_recorder->st_seg;
    AVCodecParameters *pst_par;
    int32_t          s32_ret;

    (void)memset(pst_seg, 0, sizeof(*pst_seg));
    make_seg_name(pst_recorder, pst_seg->str_path, sizeof(pst_seg->str_path));

    s32_ret = avformat_alloc_output_context2(&pst_seg->pst_fmt, NULL, "mp4",
                                             pst_seg->str_path);
    if ((s32_ret < 0) || (NULL == pst_seg->pst_fmt))
    {
        CAM_LOG("alloc mp4 muxer failed: ret=%d", s32_ret);
        return -1;
    }

    /* ★★ 掉电安全的核心：每关键帧写一个 fragment，自带 moof 索引。
     *    ★ 绝不能加 empty_moov —— 那会让文件头 moov 是空壳（无 trak），
     *      中断后 ffprobe 报 "Invalid data" / "No start code"。*/
    (void)av_opt_set(pst_seg->pst_fmt->priv_data, "movflags",
                     "frag_keyframe+default_base_moof", 0);

    pst_seg->pst_stream = avformat_new_stream(pst_seg->pst_fmt, NULL);
    if (NULL == pst_seg->pst_stream)
    {
        CAM_LOG("avformat_new_stream failed");
        avformat_free_context(pst_seg->pst_fmt);
        pst_seg->pst_fmt = NULL;
        return -1;
    }

    pst_seg->pst_stream->id        = 0;
    pst_seg->pst_stream->time_base = (AVRational){ 1, 90000 };

    pst_par = pst_seg->pst_stream->codecpar;
    pst_par->codec_type = AVMEDIA_TYPE_VIDEO;
    pst_par->codec_id   = (0 != pst_recorder->st_cfg.s32_is_h265)
                          ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
    /* ★ 分辨率来自配置（旧版写死 1080x1920 竖屏） */
    pst_par->width      = (int)pst_recorder->st_cfg.u32_width;
    pst_par->height     = (int)pst_recorder->st_cfg.u32_height;
    pst_par->format     = AV_PIX_FMT_YUV420P;

    s32_ret = avio_open(&pst_seg->pst_fmt->pb, pst_seg->str_path,
                        AVIO_FLAG_WRITE);
    if (s32_ret < 0)
    {
        /* ★ 这里是最常见的失败点：目录不存在 / 只读 / SD 卡没插。
         *   必须报出来 —— 否则表现为"录像功能静默失效"。*/
        CAM_LOG("avio_open '%s' failed: ret=%d (%s)", pst_seg->str_path,
                s32_ret, strerror(-s32_ret));
        avformat_free_context(pst_seg->pst_fmt);
        pst_seg->pst_fmt = NULL;
        return -1;
    }

    s32_ret = avformat_write_header(pst_seg->pst_fmt, NULL);
    if (s32_ret < 0)
    {
        CAM_LOG("write_header failed: ret=%d", s32_ret);
        avio_closep(&pst_seg->pst_fmt->pb);
        avformat_free_context(pst_seg->pst_fmt);
        pst_seg->pst_fmt = NULL;
        return -1;
    }

    /* ★★ 登记本段为"正在写入"（进程级、跨实例）。
     *   必须在文件真的打开之后、任何配额回收之前登记 ——
     *   否则常录的配额回收会把事件录像刚开的文件删掉。*/
    if (0 != active_path_add(pst_seg->str_path))
    {
        CAM_LOG_ERR("!! active path table FULL - '%s' is NOT protected from "
                "quota deletion (a segment was not unregistered?)",
                pst_seg->str_path);
    }

    CAM_LOG("segment opened: %s", pst_seg->str_path);

    return 0;
}

/**
 * @brief   关闭当前段（写 trailer）
 */
static void seg_close(recorder_t *pst_recorder)
{
    rec_seg_t *pst_seg = &pst_recorder->st_seg;

    if (NULL == pst_seg->pst_fmt)
    {
        return;
    }

    (void)av_write_trailer(pst_seg->pst_fmt);
    if (NULL != pst_seg->pst_fmt->pb)
    {
        (void)avio_closep(&pst_seg->pst_fmt->pb);
    }
    avformat_free_context(pst_seg->pst_fmt);

    CAM_LOG("segment closed: %s (%u frames)", pst_seg->str_path,
            pst_seg->u32_frame_cnt);

    /* ★ 注销保护：本段已不再写入，可以参与配额回收了。
     *   必须先记下路径再置空 fmt —— 注销要用路径。*/
    active_path_remove(pst_seg->str_path);

    pst_seg->pst_fmt = NULL;

    return;
}

/* ================================================================
 * 配额回收
 * ================================================================ */

/** 文件名比较（文件名含时间戳，strcmp 即时间序）*/
static int name_cmp(const void *pv_a, const void *pv_b)
{
    return strcmp(*(const char *const *)pv_a, *(const char *const *)pv_b);
}

/** 单次配额回收最多处理这么多文件（防御：目录异常时的内存暴涨）*/
#define QUOTA_SCAN_MAX      (4096u)

/**
 * @brief   删除最旧录像直到低于配额
 * @return  删除的文件数
 * @note    ★ 两轮删除：先删 REC_（常录），不够再删 EVT_（事件）。
 *            事件录像代表"发生过的事"，更值得保留。
 *
 *          ★★ 必须跳过【任何实例正在写入的文件】：
 *            unlink 已打开的文件不会失败，fd 依然有效 ——
 *            但数据写进的是一个"已无目录项"的 inode，
 *            文件一关闭就彻底消失。表现出来就是【录像静默丢失】，
 *            而且没有任何报错。
 *
 *            跳过的判据来自【进程级登记表】而不是"是不是自己当前段"：
 *            常录与事件录像是两个实例，常录的回收会扫到事件的
 *            EVT_ 文件 —— 那不是"自己的当前段"，但同样不能删。
 *            （见 active_path_add 的说明）
 *
 *          ★ 调用方须持有 st_lock。
 */
static int32_t enforce_quota(recorder_t *pst_recorder)
{
    DIR           *pst_dir;
    struct dirent *pst_entry;
    char         **ppast_names = NULL;
    uint32_t       u32_count = 0u;
    uint32_t       u32_cap = 0u;
    uint64_t       u64_total = 0u;
    int32_t        s32_deleted = 0;
    uint32_t       u32_pass;
    uint32_t       u32_index;

    pst_dir = opendir(pst_recorder->st_cfg.str_dir);
    if (NULL == pst_dir)
    {
        CAM_LOG("opendir '%s' failed: %s", pst_recorder->st_cfg.str_dir,
                strerror(errno));
        return 0;
    }

    while (NULL != (pst_entry = readdir(pst_dir)))
    {
        struct stat st_stat;
        char        str_path[RECORDER_PATH_MAX * 2];
        int32_t     s32_has_prefix;

        /* ★ 认文件靠【前缀集合】，不是只有自己的前缀：
         *   一个实例要负责清整个目录（否则两个实例各清各的，
         *   互相不知道对方在想什么，配额就管不住）。
         *   常录实例也会去清 EVT_ —— 那是第二轮才做的事。*/
        s32_has_prefix = ((0 == strncmp(pst_entry->d_name,
                                        RECORDER_PREFIX_NORMAL,
                                        strlen(RECORDER_PREFIX_NORMAL))) ||
                          (0 == strncmp(pst_entry->d_name,
                                        RECORDER_PREFIX_EVENT,
                                        strlen(RECORDER_PREFIX_EVENT)))) ? 1 : 0;
        if (0 == s32_has_prefix)
        {
            continue;
        }

        if (u32_count >= QUOTA_SCAN_MAX)
        {
            CAM_LOG("quota scan truncated at %u files", QUOTA_SCAN_MAX);
            break;
        }

        (void)snprintf(str_path, sizeof(str_path), "%s/%s",
                       pst_recorder->st_cfg.str_dir, pst_entry->d_name);

        /* ★★ 正在写入的文件：不计入总量、也不删 */
        if (0 != active_path_contains(str_path))
        {
            continue;
        }

        if (0 != stat(str_path, &st_stat))
        {
            continue;
        }

        u64_total += (uint64_t)st_stat.st_size;

        if (u32_count >= u32_cap)
        {
            char **ppast_new;
            uint32_t u32_new_cap = (0u == u32_cap) ? 64u : (u32_cap * 2u);

            ppast_new = (char **)realloc(ppast_names,
                                         (size_t)u32_new_cap * sizeof(char *));
            if (NULL == ppast_new)
            {
                break;
            }
            ppast_names = ppast_new;
            u32_cap = u32_new_cap;
        }

        ppast_names[u32_count] = strdup(pst_entry->d_name);
        if (NULL == ppast_names[u32_count])
        {
            break;
        }
        u32_count++;
    }

    (void)closedir(pst_dir);

    qsort(ppast_names, u32_count, sizeof(char *), name_cmp);

    /* 第 1 轮：只删常录段（事件段受保护） */
    /* 第 2 轮：常录删完仍超限，才动事件段 */
    for (u32_pass = 0u; (u32_pass < 2u) && (u64_total > pst_recorder->u64_max_bytes);
         u32_pass++)
    {
        for (u32_index = 0u; u32_index < u32_count; u32_index++)
        {
            struct stat st_stat;
            char        str_path[RECORDER_PATH_MAX * 2];
            int32_t     s32_is_event;

            if (u64_total <= pst_recorder->u64_max_bytes)
            {
                break;
            }

            s32_is_event = (0 == strncmp(ppast_names[u32_index],
                                         RECORDER_PREFIX_EVENT,
                                         strlen(RECORDER_PREFIX_EVENT))) ? 1 : 0;

            /* 第 1 轮跳过事件段，第 2 轮只处理事件段 */
            if (((0u == u32_pass) && (0 != s32_is_event)) ||
                ((1u == u32_pass) && (0 == s32_is_event)))
            {
                continue;
            }

            (void)snprintf(str_path, sizeof(str_path), "%s/%s",
                           pst_recorder->st_cfg.str_dir, ppast_names[u32_index]);
            if (0 != stat(str_path, &st_stat))
            {
                continue;
            }

            if (0 == unlink(str_path))
            {
                u64_total -= (uint64_t)st_stat.st_size;
                s32_deleted++;
                pst_recorder->u64_quota_deleted++;

                CAM_LOG("quota: deleted (%s) %s",
                        (0 != s32_is_event) ? "event" : "normal",
                        ppast_names[u32_index]);
            }
        }
    }

    for (u32_index = 0u; u32_index < u32_count; u32_index++)
    {
        free(ppast_names[u32_index]);
    }
    free(ppast_names);

    return s32_deleted;
}

/* ================================================================
 * 生命周期
 * ================================================================ */

recorder_t *recorder_create(const recorder_config_t *pst_config)
{
    recorder_t *pst_recorder;

    if (NULL == pst_config)
    {
        CAM_LOG("config is NULL");
        return NULL;
    }

    if ((0u == pst_config->u32_width) || (0u == pst_config->u32_height) ||
        (0u == pst_config->u32_fps) || ('\0' == pst_config->str_dir[0]))
    {
        CAM_LOG("invalid config: %ux%u@%u fps, dir='%s'",
                pst_config->u32_width, pst_config->u32_height,
                pst_config->u32_fps, pst_config->str_dir);
        return NULL;
    }

    pst_recorder = (recorder_t *)calloc(1u, sizeof(*pst_recorder));
    if (NULL == pst_recorder)
    {
        CAM_LOG("calloc failed");
        return NULL;
    }

    pst_recorder->st_cfg = *pst_config;

    /* ★ 前缀：空字符串视为默认 REC_。
     *   事件录像传 "EVT_" 来复用本模块的写入逻辑
     *   （见 recorder.h 里 str_prefix 的说明）。*/
    if ('\0' == pst_recorder->st_cfg.str_prefix[0])
    {
        (void)snprintf(pst_recorder->st_cfg.str_prefix,
                       sizeof(pst_recorder->st_cfg.str_prefix),
                       "%s", RECORDER_PREFIX_NORMAL);
    }

    /* ★★ 前缀必须是配额回收能识别的那两个之一。
     *   理由：enforce_quota 只认 REC_ / EVT_ 前缀来分类删文件 ——
     *   传一个自定义前缀（如 "FOO_"）建出来的文件永远不会被回收，
     *   SD 卡最终会被写满，而日志里一切正常。
     *   这是"静默失效"，必须当场拦住。*/
    if ((0 != strcmp(pst_recorder->st_cfg.str_prefix, RECORDER_PREFIX_NORMAL)) &&
        (0 != strcmp(pst_recorder->st_cfg.str_prefix, RECORDER_PREFIX_EVENT)))
    {
        CAM_LOG("invalid prefix '%s' (must be '%s' or '%s', else quota "
                "reclaim will never collect these files)",
                pst_recorder->st_cfg.str_prefix, RECORDER_PREFIX_NORMAL,
                RECORDER_PREFIX_EVENT);
        free(pst_recorder);
        return NULL;
    }

    pst_recorder->s32_fps = (int32_t)pst_config->u32_fps;
    pst_recorder->u32_seg_sec = (0u != pst_config->u32_seg_sec)
                                ? pst_config->u32_seg_sec
                                : RECORDER_SEG_SEC_DEFAULT;
    pst_recorder->u64_max_bytes = (0ULL != pst_config->u64_max_bytes)
                                  ? pst_config->u64_max_bytes
                                  : RECORDER_MAX_BYTES_DEFAULT;

    (void)pthread_mutex_init(&pst_recorder->st_lock, NULL);

    CAM_LOG("created: %ux%u@%ufps %s, dir=%s, seg=%us, quota=%llu MB",
            pst_config->u32_width, pst_config->u32_height, pst_config->u32_fps,
            (0 != pst_config->s32_is_h265) ? "H.265" : "H.264",
            pst_config->str_dir, pst_recorder->u32_seg_sec,
            (unsigned long long)(pst_recorder->u64_max_bytes / 1024ULL / 1024ULL));

    return pst_recorder;
}

void recorder_destroy(recorder_t *pst_recorder)
{
    if (NULL == pst_recorder)
    {
        return;
    }

    (void)recorder_stop(pst_recorder);

    (void)pthread_mutex_destroy(&pst_recorder->st_lock);
    free(pst_recorder);

    return;
}

int32_t recorder_start(recorder_t *pst_recorder)
{
    struct stat st_stat;

    if (NULL == pst_recorder)
    {
        return -1;
    }

    (void)pthread_mutex_lock(&pst_recorder->st_lock);

    if (0 != pst_recorder->s32_active)
    {
        (void)pthread_mutex_unlock(&pst_recorder->st_lock);
        return 0;       /* 已在录，幂等 */
    }

    /* ★ 目录必须已存在且是目录。本模块【不尝试创建】——
     *   根文件系统只读时 mkdir 会失败，而真正的原因往往是
     *   "SD 卡没挂载"，自己去 mkdir 只会掩盖问题。
     *   目录的建立/挂载是启动脚本的职责。*/
    if (0 != stat(pst_recorder->st_cfg.str_dir, &st_stat))
    {
        CAM_LOG("record dir '%s' not accessible: %s (SD card mounted?)",
                pst_recorder->st_cfg.str_dir, strerror(errno));
        (void)pthread_mutex_unlock(&pst_recorder->st_lock);
        return -2;
    }

    if (0 == S_ISDIR(st_stat.st_mode))
    {
        CAM_LOG("'%s' is not a directory", pst_recorder->st_cfg.str_dir);
        (void)pthread_mutex_unlock(&pst_recorder->st_lock);
        return -2;
    }

    if (0 != access(pst_recorder->st_cfg.str_dir, W_OK))
    {
        CAM_LOG("record dir '%s' not writable: %s",
                pst_recorder->st_cfg.str_dir, strerror(errno));
        (void)pthread_mutex_unlock(&pst_recorder->st_lock);
        return -2;
    }

    /* 启动时先清一次配额（上次运行可能留下超量文件）。
     * ★ 保护是自动的：登记表里没有旧路径。*/
    (void)enforce_quota(pst_recorder);

    if (0 != seg_open(pst_recorder))
    {
        (void)pthread_mutex_unlock(&pst_recorder->st_lock);
        return -2;
    }

    pst_recorder->s32_active = 1;

    (void)pthread_mutex_unlock(&pst_recorder->st_lock);

    return 0;
}

int32_t recorder_stop(recorder_t *pst_recorder)
{
    if (NULL == pst_recorder)
    {
        return -1;
    }

    (void)pthread_mutex_lock(&pst_recorder->st_lock);

    if (0 == pst_recorder->s32_active)
    {
        (void)pthread_mutex_unlock(&pst_recorder->st_lock);
        return 0;
    }

    seg_close(pst_recorder);
    pst_recorder->s32_active = 0;

    (void)pthread_mutex_unlock(&pst_recorder->st_lock);

    return 0;
}

/* ================================================================
 * 喂数据
 * ================================================================ */

int32_t recorder_feed(recorder_t *pst_recorder, const uint8_t *pu8_data,
                      uint32_t u32_size, int32_t s32_is_key)
{
    rec_seg_t *pst_seg;
    int32_t    s32_real_key;
    int64_t    s64_pts;
    AVPacket   st_pkt;
    int32_t    s32_ret;

    if ((NULL == pst_recorder) || (NULL == pu8_data) || (0u == u32_size))
    {
        return -1;
    }

    (void)pthread_mutex_lock(&pst_recorder->st_lock);

    if ((0 == pst_recorder->s32_active) || (NULL == pst_recorder->st_seg.pst_fmt))
    {
        (void)pthread_mutex_unlock(&pst_recorder->st_lock);
        return -1;
    }

    pst_seg = &pst_recorder->st_seg;

    /* ---- 切片判断 ----
     * ★ 用【帧计数】而非墙上时间/采集时间戳：
     *   旧项目实测采集 timestamp 每秒只涨 0.3s（非真实流逝时间），
     *   用它判断会切出时长错乱的段。帧率固定时帧计数最可靠。*/
    if (pst_seg->u32_frame_cnt > 0u)
    {
        int32_t s32_need_rotate = 0;

        if (pst_seg->u32_frame_cnt >=
            (uint32_t)(pst_recorder->u32_seg_sec * (uint32_t)pst_recorder->s32_fps))
        {
            s32_need_rotate = 1;
        }

        /* 文件也会超 vfat 上限（配额大但码率极高时可能先到） */
        if ((NULL != pst_seg->pst_fmt->pb) &&
            (avio_tell(pst_seg->pst_fmt->pb) >= (int64_t)RECORDER_MAX_FILE_BYTES))
        {
            s32_need_rotate = 1;
        }

        if (0 != s32_need_rotate)
        {
            seg_close(pst_recorder);
            pst_recorder->u64_segments++;

            if (0 != seg_open(pst_recorder))
            {
                pst_recorder->s32_active = 0;
                (void)pthread_mutex_unlock(&pst_recorder->st_lock);
                CAM_LOG("rotate failed, recording stopped");
                return -2;
            }

            pst_seg = &pst_recorder->st_seg;

            /* 每次切片后清配额，这样配额是"稳态"生效而非只在启动时。
             * ★ 刚开的新段已在 seg_open 里登记为活跃，会被自动跳过。*/
            (void)enforce_quota(pst_recorder);
        }
    }

    /* ---- 关键帧判定 ---- */
    s32_real_key = nal_contains_idr(pu8_data, u32_size,
                                    pst_recorder->st_cfg.s32_is_h265);
    if (0 != s32_is_key)
    {
        s32_real_key = 1;       /* 外部明确说是关键帧也认 */
    }

    /* ---- PTS 平滑 ----
     * ★ 不用采集时间戳：实测帧间隔抖动（2999/3000/3001），
     *   会让 stts 表每帧一个 entry、时长累积偏差。
     *   固定帧率的摄像头就该给固定间隔。*/
    s64_pts = (int64_t)pst_seg->u32_frame_cnt *
              (int64_t)(90000 / pst_recorder->s32_fps);

    (void)memset(&st_pkt, 0, sizeof(st_pkt));
    st_pkt.data         = (uint8_t *)pu8_data;      /* muxer 内部会同步写完 */
    st_pkt.size         = (int)u32_size;
    st_pkt.pts          = s64_pts;
    st_pkt.dts          = s64_pts;
    st_pkt.duration     = 90000 / pst_recorder->s32_fps;
    st_pkt.stream_index = 0;
    if (0 != s32_real_key)
    {
        st_pkt.flags |= AV_PKT_FLAG_KEY;
    }

    s32_ret = av_interleaved_write_frame(pst_seg->pst_fmt, &st_pkt);
    if (s32_ret < 0)
    {
        CAM_LOG("write_frame failed: ret=%d pts=%lld len=%u key=%d",
                s32_ret, (long long)s64_pts, u32_size, s32_real_key);
        (void)pthread_mutex_unlock(&pst_recorder->st_lock);
        return -2;
    }

    pst_seg->u32_frame_cnt++;
    pst_recorder->u64_total_frames++;
    pst_recorder->u64_total_bytes += u32_size;

    (void)pthread_mutex_unlock(&pst_recorder->st_lock);

    return 0;
}

int32_t recorder_rotate(recorder_t *pst_recorder)
{
    if (NULL == pst_recorder)
    {
        return -1;
    }

    (void)pthread_mutex_lock(&pst_recorder->st_lock);

    if (0 == pst_recorder->s32_active)
    {
        (void)pthread_mutex_unlock(&pst_recorder->st_lock);
        return -1;
    }

    seg_close(pst_recorder);
    pst_recorder->u64_segments++;

    if (0 != seg_open(pst_recorder))
    {
        pst_recorder->s32_active = 0;
        (void)pthread_mutex_unlock(&pst_recorder->st_lock);
        return -2;
    }

    /* ★ 传新段路径：刚开的段已在 seg_open 里登记，会被自动跳过 */
    (void)enforce_quota(pst_recorder);

    (void)pthread_mutex_unlock(&pst_recorder->st_lock);

    return 0;
}

/* ================================================================
 * 查询
 * ================================================================ */

int32_t recorder_is_active(const recorder_t *pst_recorder)
{
    int32_t s32_active;

    if (NULL == pst_recorder)
    {
        return 0;
    }

    (void)pthread_mutex_lock((pthread_mutex_t *)&pst_recorder->st_lock);
    s32_active = pst_recorder->s32_active;
    (void)pthread_mutex_unlock((pthread_mutex_t *)&pst_recorder->st_lock);

    return s32_active;
}

int32_t recorder_get_stats(const recorder_t *pst_recorder,
                           recorder_stats_t *pst_out)
{
    if ((NULL == pst_recorder) || (NULL == pst_out))
    {
        return -1;
    }

    (void)pthread_mutex_lock((pthread_mutex_t *)&pst_recorder->st_lock);

    pst_out->u32_cur_frames    = pst_recorder->st_seg.u32_frame_cnt;
    pst_out->u64_total_frames  = pst_recorder->u64_total_frames;
    pst_out->u64_total_bytes   = pst_recorder->u64_total_bytes;
    pst_out->u64_segments      = pst_recorder->u64_segments;
    pst_out->u64_quota_deleted = pst_recorder->u64_quota_deleted;
    pst_out->u32_seg_sec       = pst_recorder->u32_seg_sec;
    pst_out->u64_max_bytes     = pst_recorder->u64_max_bytes;

    (void)pthread_mutex_unlock((pthread_mutex_t *)&pst_recorder->st_lock);

    return 0;
}
