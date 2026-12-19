/**
 * @file    motion.c
 * @brief   移动侦测实现：背景模型差分 + 5 层误报抑制
 * @author  oysh
 * @date    2026-09-15
 *
 * 状态机：
 *
 *   WARMUP ──(前 N 帧建背景)──> IDLE ──(连续 need 帧有移动)──> ACTIVE
 *                                ^                              │
 *                                └──(连续 idle 帧静止)──────────┘
 *
 * 每帧的处理顺序（顺序不能改）：
 *
 *   ① 差分计数  —— 与【背景模型】比，不是与上一帧比
 *   ② 更新背景  —— 用当前帧缓慢修正背景（running average）
 *   ③ 比例判定  —— 移动格占比是否超阈值
 *   ④ 时间滤波  —— 连续帧计数决定状态是否翻转
 *
 * ★ 为什么 ① 必须在 ② 之前：
 *   如果先更新背景再差分，那么"刚出现的移动"已经被混进背景，
 *   差值被稀释 → 小目标容易漏报。先差分能拿到"纯"的前后差异。
 *
 * ★ 为什么用"背景模型"而不是"上一帧差分"：
 *   上一帧差分对持续缓慢变化（树叶晃动、光影移动、云影）会持续
 *   报移动。背景模型是长期平均，这些慢变化会被平均进去，
 *   差分趋于 0 —— 这是抑制树叶误报的核心机制（旧项目实测有效）。
 *
 * ★ 本文件零外部依赖（除 libc 与 cam_log），可宿主机单测。
 */

#include "lib/vision/motion/motion.h"
#include "lib/log/cam_log.h"

#include <stdlib.h>
#include <string.h>

/* ================================================================
 * 内部类型
 * ================================================================ */

struct motion_t
{
    /* ---- 尺寸 ---- */
    uint32_t        u32_width;
    uint32_t        u32_height;
    uint32_t        u32_total;      /**< width * height，缓存避免每次乘 */

    /* ---- 模型与当前帧 ---- */
    uint8_t        *pu8_bg;         /**< 背景模型（灰度网格）*/
    uint8_t        *pu8_cur;        /**< 当前帧灰度网格 */

    /* ---- 可调参数 ---- */
    int32_t         s32_diff_thresh;
    int32_t         s32_ratio_thresh;   /**< 万分比 */
    int32_t         s32_need_frames;
    int32_t         s32_idle_frames;
    int32_t         s32_bg_alpha;

    /* ---- 运行态 ---- */
    int32_t         s32_consec_motion;  /**< 当前连续有移动的帧数 */
    int32_t         s32_idle_cnt;       /**< 触发后连续静止帧计数 */
    int32_t         s32_state;          /**< 当前状态 0/1 */
    uint32_t        u32_warmup_left;    /**< 剩余预热帧数（>0 表示还在建背景）*/

    /* ---- 回调 ---- */
    motion_event_fn fn_event;
    void           *p_event_ctx;

    /* ---- 统计 ---- */
    motion_stats_t  st_stats;
};

/* ================================================================
 * 生命周期
 * ================================================================ */

motion_t *motion_create(uint32_t u32_width, uint32_t u32_height)
{
    motion_t *pst_motion;
    size_t    st_size;

    if ((0u == u32_width) || (0u == u32_height))
    {
        CAM_LOG("invalid size: %ux%u", u32_width, u32_height);
        return NULL;
    }

    /* 防御性上限：本模块假定输入是已降采样的小图。
     * 若传入原始分辨率（如 1920x1080 = 2073600 字节/帧），不仅浪费
     * CPU，而且说明调用方漏了 scaler —— 当场报错比静默跑慢更好。 */
    if ((u32_width > 640u) || (u32_height > 480u))
    {
        CAM_LOG("input too large: %ux%u - downsample first (see vision/scaler)",
                u32_width, u32_height);
        return NULL;
    }

    pst_motion = (motion_t *)calloc(1u, sizeof(*pst_motion));
    if (NULL == pst_motion)
    {
        CAM_LOG("calloc failed");
        return NULL;
    }

    pst_motion->u32_width  = u32_width;
    pst_motion->u32_height = u32_height;
    pst_motion->u32_total  = u32_width * u32_height;

    st_size = (size_t)pst_motion->u32_total;
    pst_motion->pu8_bg  = (uint8_t *)malloc(st_size);
    pst_motion->pu8_cur = (uint8_t *)malloc(st_size);
    if ((NULL == pst_motion->pu8_bg) || (NULL == pst_motion->pu8_cur))
    {
        CAM_LOG("malloc %zu bytes failed", st_size);
        free(pst_motion->pu8_bg);
        free(pst_motion->pu8_cur);
        free(pst_motion);
        return NULL;
    }

    (void)memset(pst_motion->pu8_bg, 0, st_size);
    (void)memset(pst_motion->pu8_cur, 0, st_size);

    /* 默认参数 */
    pst_motion->s32_diff_thresh  = MOTION_DIFF_THRESH_DEFAULT;
    pst_motion->s32_ratio_thresh = MOTION_RATIO_THRESH_DEFAULT;
    pst_motion->s32_need_frames  = MOTION_NEED_FRAMES_DEFAULT;
    pst_motion->s32_idle_frames  = MOTION_IDLE_FRAMES_DEFAULT;
    pst_motion->s32_bg_alpha     = MOTION_BG_ALPHA_DEFAULT;
    pst_motion->u32_warmup_left  = MOTION_WARMUP_FRAMES;

    pst_motion->st_stats.u64_last_total = pst_motion->u32_total;

    CAM_LOG("created: %ux%u (grid=%u), diff=%d ratio=%d/10000 "
            "need=%d idle=%d alpha=%d warmup=%u",
            u32_width, u32_height, pst_motion->u32_total,
            pst_motion->s32_diff_thresh, pst_motion->s32_ratio_thresh,
            pst_motion->s32_need_frames, pst_motion->s32_idle_frames,
            pst_motion->s32_bg_alpha, pst_motion->u32_warmup_left);

    return pst_motion;
}

void motion_destroy(motion_t *pst_motion)
{
    if (NULL == pst_motion)
    {
        return;
    }

    CAM_LOG("destroyed: frames=%llu, triggers=%llu, releases=%llu, state=%d",
            (unsigned long long)pst_motion->st_stats.u64_frames,
            (unsigned long long)pst_motion->st_stats.u64_triggers,
            (unsigned long long)pst_motion->st_stats.u64_releases,
            pst_motion->s32_state);

    free(pst_motion->pu8_bg);
    free(pst_motion->pu8_cur);
    free(pst_motion);

    return;
}

/* ================================================================
 * 数据入口
 * ================================================================ */

int32_t motion_feed(motion_t *pst_motion, const uint8_t *pu8_gray,
                    uint32_t u32_width, uint32_t u32_height,
                    uint64_t u64_pts_us)
{
    uint32_t u32_i;
    uint32_t u32_moved = 0u;
    uint32_t u32_ratio_bp;
    int32_t  s32_motion_now;
    int32_t  s32_new_state;

    if ((NULL == pst_motion) || (NULL == pu8_gray))
    {
        CAM_LOG("invalid params: motion=%p, gray=%p",
                (void *)pst_motion, (const void *)pu8_gray);
        return -1;
    }

    /* 尺寸必须与创建时一致：本模块不持有 stride 概念，
     * 传入的必须是"紧凑排布的纯网格"（无行 padding）。 */
    if ((u32_width != pst_motion->u32_width) ||
        (u32_height != pst_motion->u32_height))
    {
        CAM_LOG("size mismatch: got %ux%u, expect %ux%u",
                u32_width, u32_height,
                pst_motion->u32_width, pst_motion->u32_height);
        return -1;
    }

    /* 拷入当前帧（调用方的缓冲可能随时被 RGA 覆盖，不能持有其指针）*/
    (void)memcpy(pst_motion->pu8_cur, pu8_gray,
                 (size_t)pst_motion->u32_total);

    pst_motion->st_stats.u64_frames++;

    /* ---------- 预热期：只建背景，不判定 ---------- */
    if (0u != pst_motion->u32_warmup_left)
    {
        (void)memcpy(pst_motion->pu8_bg, pst_motion->pu8_cur,
                     (size_t)pst_motion->u32_total);
        pst_motion->u32_warmup_left--;

        /* 预热结束的那一帧打一条日志，便于现场确认起效时刻 */
        if (0u == pst_motion->u32_warmup_left)
        {
            CAM_LOG("warmup done, motion detection active");
        }

        /* 预热期恒返回 0：上电瞬间 sensor 增益/白平衡还在收敛，
         * 此时判定必然全屏误报。 */
        return 0;
    }

    /* ---------- ① 差分计数（先于背景更新）---------- */
    for (u32_i = 0u; u32_i < pst_motion->u32_total; u32_i++)
    {
        int32_t s32_diff = (int32_t)pst_motion->pu8_cur[u32_i] -
                           (int32_t)pst_motion->pu8_bg[u32_i];

        if (s32_diff < 0)
        {
            s32_diff = -s32_diff;
        }

        if (s32_diff > pst_motion->s32_diff_thresh)
        {
            u32_moved++;
        }
    }

    /* ---------- ② 背景模型更新（running average）---------- */
    for (u32_i = 0u; u32_i < pst_motion->u32_total; u32_i++)
    {
        int32_t s32_delta = (int32_t)pst_motion->pu8_cur[u32_i] -
                            (int32_t)pst_motion->pu8_bg[u32_i];

        /* 整数除法天然向下取整：|delta| < alpha 时贡献为 0，
         * 即静止的微小噪声完全不进入背景 —— 这正是想要的。 */
        pst_motion->pu8_bg[u32_i] = (uint8_t)(
            (int32_t)pst_motion->pu8_bg[u32_i] + s32_delta / pst_motion->s32_bg_alpha);
    }

    /* ---------- ③ 比例判定 ---------- */
    u32_ratio_bp = (0u != pst_motion->u32_total)
                 ? (u32_moved * 10000u / pst_motion->u32_total)
                 : 0u;
    s32_motion_now = (u32_ratio_bp >= (uint32_t)pst_motion->s32_ratio_thresh)
                   ? 1 : 0;

    /* ---------- ④ 时间滤波 + 状态翻转 ---------- */
    s32_new_state = pst_motion->s32_state;

    if (0 != s32_motion_now)
    {
        pst_motion->s32_consec_motion++;
        pst_motion->s32_idle_cnt = 0;

        if ((pst_motion->s32_consec_motion >= pst_motion->s32_need_frames) &&
            (0 == pst_motion->s32_state))
        {
            s32_new_state = 1;
            pst_motion->st_stats.u64_triggers++;
        }
    }
    else
    {
        pst_motion->s32_consec_motion = 0;

        if (0 != pst_motion->s32_state)
        {
            pst_motion->s32_idle_cnt++;
            if (pst_motion->s32_idle_cnt >= pst_motion->s32_idle_frames)
            {
                s32_new_state = 0;
                pst_motion->st_stats.u64_releases++;
            }
        }
    }

    /* ---------- 统计 ---------- */
    pst_motion->st_stats.u64_last_moved   = u32_moved;
    pst_motion->st_stats.u32_last_ratio_bp = u32_ratio_bp;

    /* ---------- 状态翻转时回调（仅在翻转那一刻）---------- */
    if (s32_new_state != pst_motion->s32_state)
    {
        pst_motion->s32_state = s32_new_state;
        pst_motion->st_stats.s32_state = s32_new_state;

        CAM_LOG("state -> %d (moved=%u/%u, ratio=%u/10000, consec=%d, idle=%d)",
                s32_new_state, u32_moved, pst_motion->u32_total, u32_ratio_bp,
                pst_motion->s32_consec_motion, pst_motion->s32_idle_cnt);

        if (NULL != pst_motion->fn_event)
        {
            pst_motion->fn_event(s32_new_state, u64_pts_us,
                                 pst_motion->p_event_ctx);
        }
    }

    return pst_motion->s32_state;
}

/* ================================================================
 * 配置与观测
 * ================================================================ */

int32_t motion_set_event_cb(motion_t *pst_motion, motion_event_fn fn_cb,
                            void *p_ctx)
{
    if (NULL == pst_motion)
    {
        CAM_LOG("invalid params: pst_motion is NULL");
        return -1;
    }

    pst_motion->fn_event     = fn_cb;
    pst_motion->p_event_ctx  = p_ctx;

    return 0;
}

int32_t motion_set_threshold(motion_t *pst_motion, int32_t s32_diff,
                             int32_t s32_ratio_x10000)
{
    if (NULL == pst_motion)
    {
        CAM_LOG("invalid params: pst_motion is NULL");
        return -1;
    }

    if (s32_diff > 0)
    {
        pst_motion->s32_diff_thresh = s32_diff;
    }

    if (s32_ratio_x10000 > 0)
    {
        pst_motion->s32_ratio_thresh = s32_ratio_x10000;
    }

    return 0;
}

int32_t motion_set_timing(motion_t *pst_motion, int32_t s32_need_frames,
                          int32_t s32_idle_frames)
{
    if (NULL == pst_motion)
    {
        CAM_LOG("invalid params: pst_motion is NULL");
        return -1;
    }

    if (s32_need_frames > 0)
    {
        pst_motion->s32_need_frames = s32_need_frames;
    }

    if (s32_idle_frames > 0)
    {
        pst_motion->s32_idle_frames = s32_idle_frames;
    }

    return 0;
}

int32_t motion_get_stats(const motion_t *pst_motion, motion_stats_t *pst_out)
{
    if ((NULL == pst_motion) || (NULL == pst_out))
    {
        CAM_LOG("invalid params: motion=%p, out=%p",
                (const void *)pst_motion, (void *)pst_out);
        return -1;
    }

    /* 整体拷贝。无需加锁：本模块声明为单线程使用（见头文件）。 */
    *pst_out = pst_motion->st_stats;

    return 0;
}

void motion_reset_state(motion_t *pst_motion)
{
    if (NULL == pst_motion)
    {
        return;
    }

    pst_motion->s32_state         = 0;
    pst_motion->s32_consec_motion = 0;
    pst_motion->s32_idle_cnt      = 0;
    pst_motion->st_stats.s32_state = 0;

    /* ★ 不触发回调、不清背景模型：
     *   背景模型是"场景的知识"，与外部事件无关，清掉会导致
     *   复位后重新经历一次预热期的误报。 */

    CAM_LOG("state force-reset to 0");

    return;
}
