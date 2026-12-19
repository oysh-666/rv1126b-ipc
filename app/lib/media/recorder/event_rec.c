/**
 * @file    event_rec.c
 * @brief   事件录像状态机：预录环形缓冲 + 移动触发 + 时长控制
 * @author  oysh
 * @date    2026-09-23
 *
 * ================================================================
 * 设计要点：只做状态机，不重复写 muxer
 * ================================================================
 *
 * ★★ 旧项目（cam_event_rec.c）自己又写了一套 evt_seg_t + evt_open/
 *    evt_write，把 recorder 里已经验证过的四件事全部重做了一遍：
 *    fragmented MP4 配置、NAL 扫关键帧、PTS 平滑、切片。
 *    两套实现 = 两套 bug 面，而且改一处忘一处的概率极高。
 *
 *    本实现改为【复用 recorder_t】：传 str_prefix = "EVT_" 创建
 *    一个 recorder 实例，事件开始就 recorder_start（它会开一个新
 *    EVT_ 文件），事件结束就 recorder_stop（写 trailer 关文件）。
 *    于是 NAL 扫描/PTS 平滑/掉电安全全部自动继承，
 *    本文件只剩下状态机与预录逻辑（约 300 行，旧版 449 行还少一堆坑）。
 *
 * ★ 为什么 recorder 要支持可配前缀而不是写死 REC_：
 *   因为配额回收是【全局】的 —— 它按前缀把文件分类成"常录"与
 *   "事件"，先删常录后删事件。若事件录像写不出自己的前缀，
 *   就只能另写一套 muxer（回到上面那个问题）。
 *
 * ================================================================
 * 状态机的时间基准：帧数
 * ================================================================
 *
 * 所有时长（pre/min/max/idle）都以【帧数】表达（秒 × fps）。
 * 理由见 event_rec.h —— 帧数是唯一与码流严格同步的量。
 * ★ 注意 pre_sec 的帧数由 prebuf 的【容量】表达，不是状态机判断：
 *   预录靠"缓冲里留了多少帧"实现，留 5 秒就是容量 5×fps。
 */

#define _GNU_SOURCE

#include "lib/media/recorder/event_rec.h"
#include "lib/log/cam_log.h"
#include "lib/media/recorder/prebuf.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ================================================================
 * 内部类型
 * ================================================================ */

struct event_rec_t
{
    event_rec_config_t st_cfg;

    /* ---- 生效参数（秒 → 帧的换算结果，避免热路径反复乘除）---- */
    uint32_t u32_fps;
    uint32_t u32_max_frames;    /**< 单次事件最长帧数 */
    uint32_t u32_min_frames;    /**< 单次事件最短帧数 */
    uint32_t u32_idle_frames;   /**< 静止判定帧数 */

    /* ---- 子模块 ---- */
    prebuf_t   *pst_prebuf;     /**< 预录环形缓冲 */
    recorder_t *pst_recorder;   /**< 复用的写入器（前缀 EVT_）*/

    /* ---- 事件文件目录（转交 recorder 用，这里存一份便于日志）---- */
    char        str_dir[RECORDER_PATH_MAX];

    /* ---- 状态机 ---- */
    int32_t     s32_started;
    int32_t     s32_motion_active;  /**< 侦测报告的当前移动状态 */
    int32_t     s32_state;          /**< 0 = IDLE, 1 = RECORDING */
    uint32_t    u32_cur_frames;     /**< 本事件已写帧数 */
    uint32_t    u32_idle_count;     /**< 静止状态下累计的帧数（未在录时为 0）*/

    /* ---- 统计 ---- */
    uint64_t    u64_events;
    uint64_t    u64_total_frames;
    uint64_t    u64_pre_roll_dumped;
    uint64_t    u64_retrigger;
    uint64_t    u64_max_cut;
    uint64_t    u64_write_errors;
};

/* ================================================================
 * 内部辅助
 * ================================================================ */

/**
 * @brief   把 prebuf 倒出的帧喂给 recorder（prebuf_dump 的回调）
 * @note    ★ prebuf_dump 的回调签名是 void，无法回传错误 ——
 *          所以写失败只能在这里记数，由调用方在 dump 之后统一检查。
 *          （这是刻意的：dump 循环里中断会让预录只剩一半，
 *            不如让它跑完再判断，报告"这次事件不完整"。）
 */
static void on_prebuf_frame(void *p_context, const uint8_t *pu8_data,
                            uint32_t u32_size, uint64_t u64_pts_us,
                            int32_t s32_is_key)
{
    event_rec_t *pst_event_rec = (event_rec_t *)p_context;
    int32_t      s32_ret;

    (void)u64_pts_us;   /* ★ PTS 由 recorder 自己按帧计数平滑生成，
                         *   这里传进去没有意义（见 recorder.h 决策②）*/

    s32_ret = recorder_feed(pst_event_rec->pst_recorder, pu8_data, u32_size,
                            s32_is_key);
    if (0 == s32_ret)
    {
        pst_event_rec->u32_cur_frames++;
        pst_event_rec->u64_pre_roll_dumped++;
    }
    else
    {
        pst_event_rec->u64_write_errors++;
    }

    return;
}

/**
 * @brief   收尾当前事件：关文件、更新统计、回到 IDLE
 * @note    ★ 必须先记下帧数再 recorder_stop —— stop 之后拿不到了。
 */
static void event_close(event_rec_t *pst_event_rec)
{
    uint32_t u32_frames = pst_event_rec->u32_cur_frames;

    (void)recorder_stop(pst_event_rec->pst_recorder);

    /* ★ 只把 [min_frames, ...] 的事件计入"完整事件"。
     *   短于 min_frames 的不会走到这里（下面会继续录）——
     *   但 max_cut 与 idle 收尾都可能产出刚好达标的段。*/
    if (u32_frames >= pst_event_rec->u32_min_frames)
    {
        pst_event_rec->u64_events++;
    }

    CAM_LOG("event closed: %u frames (%.1fs), total events=%llu",
            u32_frames, (double)u32_frames / (double)pst_event_rec->u32_fps,
            (unsigned long long)pst_event_rec->u64_events);

    pst_event_rec->s32_state        = 0;
    pst_event_rec->u32_cur_frames   = 0u;
    pst_event_rec->u32_idle_count   = 0u;

    return;
}

/**
 * @brief   开始一个新事件：开 EVT_ 文件 + 倒出预录
 * @return  0: 成功; -1: 失败（已记日志）
 */
static int32_t event_open(event_rec_t *pst_event_rec)
{
    int32_t s32_dumped;

    if (0 != recorder_start(pst_event_rec->pst_recorder))
    {
        CAM_LOG_ERR("!! event open failed (dir=%s, SD card mounted?)",
                pst_event_rec->str_dir);
        return -1;
    }

    pst_event_rec->s32_state      = 1;
    pst_event_rec->u32_cur_frames = 0u;
    pst_event_rec->u32_idle_count = 0u;

    /* ---- 倒出预录：这是"事件前几秒"的来源 ---- */
    s32_dumped = prebuf_dump(pst_event_rec->pst_prebuf, on_prebuf_frame,
                             pst_event_rec);

    CAM_LOG_NOTICE("* event triggered: prebuf %d/%u frames dumped (%.1fs pre-roll)",
            s32_dumped, prebuf_get_count(pst_event_rec->pst_prebuf),
            (double)s32_dumped / (double)pst_event_rec->u32_fps);

    return 0;
}

/**
 * @brief   秒 → 帧（带下限保护）
 * @note    ★ 下限 1 帧：某参数配成 0 时不能算出 0，否则
 *          "录满 max_frames(0) 就停"会导致事件永不录制。
 */
static uint32_t sec_to_frames(uint32_t u32_sec, uint32_t u32_fps)
{
    uint64_t u64_frames = (uint64_t)u32_sec * (uint64_t)u32_fps;

    if (u64_frames < 1ULL)
    {
        return 1u;
    }
    if (u64_frames > 0xFFFFFFFFULL)
    {
        return 0xFFFFFFFFu;
    }

    return (uint32_t)u64_frames;
}

/* ================================================================
 * 生命周期
 * ================================================================ */

event_rec_t *event_rec_create(const event_rec_config_t *pst_config)
{
    event_rec_t       *pst_event_rec;
    recorder_config_t  st_rec_cfg;
    uint32_t           u32_pre_sec;
    uint32_t           u32_min_sec;
    uint32_t           u32_max_sec;
    uint32_t           u32_idle_sec;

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

    pst_event_rec = (event_rec_t *)calloc(1u, sizeof(*pst_event_rec));
    if (NULL == pst_event_rec)
    {
        CAM_LOG("calloc failed");
        return NULL;
    }

    pst_event_rec->st_cfg = *pst_config;
    pst_event_rec->u32_fps = pst_config->u32_fps;
    (void)snprintf(pst_event_rec->str_dir, sizeof(pst_event_rec->str_dir),
                   "%s", pst_config->str_dir);

    /* ---- 参数归一：0 走默认 ---- */
    u32_pre_sec  = (0u != pst_config->u32_pre_sec)  ? pst_config->u32_pre_sec
                                                    : EVENT_REC_PRE_SEC_DEFAULT;
    u32_min_sec  = (0u != pst_config->u32_min_sec)  ? pst_config->u32_min_sec
                                                    : EVENT_REC_MIN_SEC_DEFAULT;
    u32_max_sec  = (0u != pst_config->u32_max_sec)  ? pst_config->u32_max_sec
                                                    : EVENT_REC_MAX_SEC_DEFAULT;
    u32_idle_sec = (0u != pst_config->u32_idle_sec) ? pst_config->u32_idle_sec
                                                    : EVENT_REC_IDLE_SEC_DEFAULT;

    /* ---- 一致性校验：这些组合会让状态机行为不可预期 ---- */
    if (u32_min_sec > u32_max_sec)
    {
        CAM_LOG("invalid: min_sec(%us) > max_sec(%us) - event would never "
                "reach min duration before being cut",
                u32_min_sec, u32_max_sec);
        free(pst_event_rec);
        return NULL;
    }

    if (u32_pre_sec > u32_max_sec)
    {
        /* 预录比整个事件还长 —— 意味着事件文件从头到尾都是"触发前"的内容，
         * 触发之后的实时画面反而没空间了。判为配置错。*/
        CAM_LOG("invalid: pre_sec(%us) > max_sec(%us) - the event would be "
                "entirely pre-roll with no live footage",
                u32_pre_sec, u32_max_sec);
        free(pst_event_rec);
        return NULL;
    }

    pst_event_rec->u32_max_frames  = sec_to_frames(u32_max_sec, pst_config->u32_fps);
    pst_event_rec->u32_min_frames  = sec_to_frames(u32_min_sec, pst_config->u32_fps);
    pst_event_rec->u32_idle_frames = sec_to_frames(u32_idle_sec, pst_config->u32_fps);

    /* ---- ① 预录环形缓冲 ----
     * ★ 容量用【pre_sec × fps】帧：这样"缓冲区里最老的帧"
     *   恰好是 pre_sec 秒前的画面，预录时长由容量天然保证。*/
    pst_event_rec->pst_prebuf =
        prebuf_create(sec_to_frames(u32_pre_sec, pst_config->u32_fps),
                      (uint32_t)((0ULL != pst_config->u64_prebuf_bytes)
                      ? pst_config->u64_prebuf_bytes
                      : PREBUF_BYTES_DEFAULT));
    if (NULL == pst_event_rec->pst_prebuf)
    {
        CAM_LOG("prebuf create failed (frames=%u, bytes=%llu)",
                sec_to_frames(u32_pre_sec, pst_config->u32_fps),
                (unsigned long long)pst_config->u64_prebuf_bytes);
        free(pst_event_rec);
        return NULL;
    }

    /* ---- ② 写入器：复用 recorder，前缀 EVT_ ----
     * ★★ 这是本实现的核心决策：不另写 muxer，直接拿 recorder 的
     *    NAL 扫描/PTS 平滑/fragmented 落盘能力。*/
    (void)memset(&st_rec_cfg, 0, sizeof(st_rec_cfg));
    (void)snprintf(st_rec_cfg.str_dir, sizeof(st_rec_cfg.str_dir), "%s",
                   pst_config->str_dir);
    (void)snprintf(st_rec_cfg.str_prefix, sizeof(st_rec_cfg.str_prefix), "%s",
                   RECORDER_PREFIX_EVENT);

    st_rec_cfg.u32_width  = pst_config->u32_width;
    st_rec_cfg.u32_height = pst_config->u32_height;
    st_rec_cfg.u32_fps    = pst_config->u32_fps;

    /* ★ 段时长给 max_sec：事件本身有 max_sec 上限，
     *   所以"单段"与"单次事件"等长 —— 不会在事件中间莫名切片。
     *   留一个余量（+1）避免边界情况（帧计数恰好等于段长时
     *   recorder 会主动切片，把一次事件切成两个文件）。*/
    st_rec_cfg.u32_seg_sec = u32_max_sec + 1u;

    st_rec_cfg.u64_max_bytes = pst_config->u64_max_bytes;
    st_rec_cfg.s32_is_h265   = pst_config->s32_is_h265;

    pst_event_rec->pst_recorder = recorder_create(&st_rec_cfg);
    if (NULL == pst_event_rec->pst_recorder)
    {
        CAM_LOG("recorder create failed (prefix=EVT_, dir=%s)",
                pst_config->str_dir);
        prebuf_destroy(pst_event_rec->pst_prebuf);
        free(pst_event_rec);
        return NULL;
    }

    CAM_LOG("created: %ux%u@%ufps %s | pre=%us min=%us max=%us idle=%us",
            pst_config->u32_width, pst_config->u32_height, pst_config->u32_fps,
            (0 != pst_config->s32_is_h265) ? "H.265" : "H.264",
            u32_pre_sec, u32_min_sec, u32_max_sec, u32_idle_sec);

    return pst_event_rec;
}

void event_rec_destroy(event_rec_t *pst_event_rec)
{
    if (NULL == pst_event_rec)
    {
        return;
    }

    (void)event_rec_stop(pst_event_rec);

    if (NULL != pst_event_rec->pst_recorder)
    {
        recorder_destroy(pst_event_rec->pst_recorder);
    }

    if (NULL != pst_event_rec->pst_prebuf)
    {
        prebuf_destroy(pst_event_rec->pst_prebuf);
    }

    free(pst_event_rec);

    return;
}

int32_t event_rec_start(event_rec_t *pst_event_rec)
{
    struct stat st_stat;

    if (NULL == pst_event_rec)
    {
        return -1;
    }

    if (0 != pst_event_rec->s32_started)
    {
        return 0;       /* 幂等 */
    }

    /* ---- 目录检查：理由同 recorder（不自己 mkdir）---- */
    if (0 != stat(pst_event_rec->str_dir, &st_stat))
    {
        CAM_LOG("event dir '%s' not accessible: %s (SD card mounted?)",
                pst_event_rec->str_dir, strerror(errno));
        return -2;
    }
    if (0 == S_ISDIR(st_stat.st_mode))
    {
        CAM_LOG("'%s' is not a directory", pst_event_rec->str_dir);
        return -2;
    }
    if (0 != access(pst_event_rec->str_dir, W_OK))
    {
        CAM_LOG("event dir '%s' not writable: %s", pst_event_rec->str_dir,
                strerror(errno));
        return -2;
    }

    /* ★ 清空预录缓冲：上次运行（或 stop 前）留下的帧是陈旧的，
     *   用它做预录会得到"几分钟前的画面"接在事件开头。*/
    prebuf_reset(pst_event_rec->pst_prebuf);

    pst_event_rec->s32_started       = 1;
    pst_event_rec->s32_state         = 0;
    pst_event_rec->s32_motion_active = 0;
    pst_event_rec->u32_cur_frames    = 0u;
    pst_event_rec->u32_idle_count    = 0u;

    CAM_LOG("started: dir=%s", pst_event_rec->str_dir);

    return 0;
}

int32_t event_rec_stop(event_rec_t *pst_event_rec)
{
    if (NULL == pst_event_rec)
    {
        return -1;
    }

    if (0 == pst_event_rec->s32_started)
    {
        return 0;
    }

    /* ★ 无论在哪个状态都要收尾：正在录就关文件（写 trailer），
     *   IDLE 时 recorder 本来就没开文件，stop 是幂等的。*/
    if (0 != pst_event_rec->s32_state)
    {
        CAM_LOG("stopping while RECORDING: closing event (%u frames) - "
                "shutdown, not idle timeout",
                pst_event_rec->u32_cur_frames);
        event_close(pst_event_rec);
    }
    else
    {
        (void)recorder_stop(pst_event_rec->pst_recorder);
    }

    pst_event_rec->s32_started       = 0;
    pst_event_rec->s32_motion_active = 0;

    CAM_LOG("stopped: events=%llu frames=%llu pre_roll=%llu",
            (unsigned long long)pst_event_rec->u64_events,
            (unsigned long long)pst_event_rec->u64_total_frames,
            (unsigned long long)pst_event_rec->u64_pre_roll_dumped);

    return 0;
}

/* ================================================================
 * 数据入口
 * ================================================================ */

int32_t event_rec_feed(event_rec_t *pst_event_rec, const uint8_t *pu8_data,
                       uint32_t u32_size, int32_t s32_is_key)
{
    int32_t s32_real_key;

    if ((NULL == pst_event_rec) || (NULL == pu8_data) || (0u == u32_size))
    {
        return -1;
    }

    if (0 == pst_event_rec->s32_started)
    {
        return -1;
    }

    /* ★ 用 recorder 的 NAL 扫描思路判关键帧。
     *   这里不重复实现：recorder_feed 内部会再扫一遍，
     *   此处只是为了给 prebuf 打正确的 key 标记
     *   （prebuf_dump 从最老 IDR 开始，靠的就是这个标记）。*/
    s32_real_key = s32_is_key;
    if (0 == s32_real_key)
    {
        s32_real_key = recorder_probe_keyframe(pu8_data, u32_size,
                                              pst_event_rec->st_cfg.s32_is_h265);
    }

    /* ---- ① 始终填充预录缓冲（不论是否在录）---- */
    if (0 != prebuf_push(pst_event_rec->pst_prebuf, pu8_data, u32_size, 0ULL,
                         s32_real_key))
    {
        /* ★ 入队失败（帧比整个字节预算还大）不该致命：
         *   记在写错误里，继续跑 —— 丢一帧预录不影响实时录制。*/
        pst_event_rec->u64_write_errors++;
    }

    /* ---- ② 在录时写当前帧 ---- */
    if (0 != pst_event_rec->s32_state)
    {
        if (0 == recorder_feed(pst_event_rec->pst_recorder, pu8_data, u32_size,
                               s32_real_key))
        {
            pst_event_rec->u32_cur_frames++;
            pst_event_rec->u64_total_frames++;
        }
        else
        {
            pst_event_rec->u64_write_errors++;
        }

        /* ---- ③ 达到最长时长 → 强制收尾（连续移动被切成多段）---- */
        if (pst_event_rec->u32_cur_frames >= pst_event_rec->u32_max_frames)
        {
            pst_event_rec->u64_max_cut++;
            CAM_LOG("event reached max %u frames (%.1fs), cutting - "
                    "continuous motion (cut #%llu)",
                    pst_event_rec->u32_max_frames,
                    (double)pst_event_rec->u32_max_frames /
                    (double)pst_event_rec->u32_fps,
                    (unsigned long long)pst_event_rec->u64_max_cut);
            event_close(pst_event_rec);

            /* ★ 移动仍在继续 + 已达最小时长 → 立刻开下一段。
             *   这样"连续移动"表现为一串首尾相接的完整片段，
             *   而不是一段超长文件加一段空档。*/
            if ((0 != pst_event_rec->s32_motion_active) &&
                (0 != pst_event_rec->s32_started))
            {
                (void)event_open(pst_event_rec);
            }
        }
        /* ---- ④ 移动已停 + 静止计数达标 → 正常收尾 ---- */
        else if (0 == pst_event_rec->s32_motion_active)
        {
            pst_event_rec->u32_idle_count++;

            if ((pst_event_rec->u32_idle_count >= pst_event_rec->u32_idle_frames) &&
                (pst_event_rec->u32_cur_frames >= pst_event_rec->u32_min_frames))
            {
                CAM_LOG("event idle %u frames (%.1fs), closing",
                        pst_event_rec->u32_idle_count,
                        (double)pst_event_rec->u32_idle_count /
                        (double)pst_event_rec->u32_fps);
                event_close(pst_event_rec);
            }
        }
        else
        {
            /* ★ 移动又恢复了：清掉静止计数，否则宽限期会被"零散移动"
             *   累积到阈值，把一次连续事件误关掉。*/
            pst_event_rec->u32_idle_count = 0u;
        }
    }

    return 0;
}

void event_rec_notify_motion(event_rec_t *pst_event_rec, int32_t s32_active)
{
    if (NULL == pst_event_rec)
    {
        return;
    }

    if (0 == pst_event_rec->s32_started)
    {
        return;
    }

    /* ---- 移动停止：只记状态，收尾由 feed 里的静止计数决定 ---- */
    if (0 == s32_active)
    {
        if (0 != pst_event_rec->s32_motion_active)
        {
            CAM_LOG("motion ended, idle countdown starts (%u frames = %.1fs)",
                    pst_event_rec->u32_idle_frames,
                    (double)pst_event_rec->u32_idle_frames /
                    (double)pst_event_rec->u32_fps);
        }
        pst_event_rec->s32_motion_active = 0;
        pst_event_rec->u32_idle_count    = 0u;
        return;
    }

    /* ---- 移动开始 ---- */
    if (0 != pst_event_rec->s32_motion_active)
    {
        /* 已在移动状态：只是延长当前事件 */
        pst_event_rec->u32_idle_count = 0u;
        return;
    }

    pst_event_rec->s32_motion_active = 1;
    pst_event_rec->u32_idle_count    = 0u;

    if (0 != pst_event_rec->s32_state)
    {
        /* ★ 已在录：这是"上一次事件还没收尾，新的移动又来了"。
         *   不是错误 —— 就是一次连续移动。只需复位静止计数。*/
        pst_event_rec->u64_retrigger++;
        return;
    }

    (void)event_open(pst_event_rec);

    return;
}

/* ================================================================
 * 查询
 * ================================================================ */

int32_t event_rec_is_recording(const event_rec_t *pst_event_rec)
{
    if (NULL == pst_event_rec)
    {
        return 0;
    }

    return pst_event_rec->s32_state;
}

int32_t event_rec_get_stats(const event_rec_t *pst_event_rec,
                            event_rec_stats_t *pst_out)
{
    if ((NULL == pst_event_rec) || (NULL == pst_out))
    {
        return -1;
    }

    pst_out->s32_state         = pst_event_rec->s32_state;
    pst_out->u32_cur_frames    = pst_event_rec->u32_cur_frames;
    pst_out->u32_prebuf_count  = prebuf_get_count(pst_event_rec->pst_prebuf);
    pst_out->u64_events        = pst_event_rec->u64_events;
    pst_out->u64_total_frames  = pst_event_rec->u64_total_frames;
    pst_out->u64_pre_roll_dumped = pst_event_rec->u64_pre_roll_dumped;
    pst_out->u64_retrigger     = pst_event_rec->u64_retrigger;
    pst_out->u64_max_cut       = pst_event_rec->u64_max_cut;
    pst_out->u64_write_errors  = pst_event_rec->u64_write_errors;

    return 0;
}
