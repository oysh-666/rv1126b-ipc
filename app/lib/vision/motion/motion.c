/**
 * @file    motion.c
 * @brief   移动侦测：Rockchip 官方 libmd_share.so + 本项目时间滤波层
 * @author  oysh
 * @date    2026-11-14
 *
 * ================================================================
 * 为什么换成 SDK 的算法
 * ================================================================
 * 原来是自己写的背景减除（已归档到 archive/vision-motion-bgsub/）。
 * 在 CDnet 数据集上用同一批帧、同一个 0.8% 面积门限做同进程对比：
 *
 *     序列                     负样本   背景减除 F1   SDK F1
 *     shadow/busStation          80      0.740       0.940
 *     thermal/corridor          664      0.571       0.721
 *     PTZ/twoPositionPTZCam       0      0.722       0.869
 *     intermittent/sofa           5      0.752       0.798
 *     nightVideos/fluidHighway    0      0.902       0.799   ← 唯一输的
 *
 * SDK 赢 6 输 1 平 2。根因不是参数：背景减除的 running-average 会在
 * 约 16 帧内把【静止的目标】吸收进背景，目标一停就检不到；SDK 的空域
 * 检测更细（分块判决 + 多参考帧 + 矩形合并），误报更少。
 *
 * ★★ 但【不要】指望 SDK 能检出“停在画面里的物体”—— 实测证明它也不行：
 *   intermittentObjectMotion/sofa 按帧间变化分桶（GT=1 的帧）：
 *     帧间差 < 0.8 （画面基本静止）: 本适配层 19.8%  SDK 17.3%
 *     帧间差 0.8~1.5             : 本适配层 98.9%  SDK 100.0%
 *     帧间差 > 1.5               : 两边都 100%
 *   ⇒ 画面一停，两者一起崩。帧差类方法没有任何“记住这里有个东西”的能力。
 *
 *   ⚠️ 曾误以为 `still_judgment_one_ref/two_ref` 是在【检测】静止目标。
 *      反汇编看它在输出区域之前调用（0x2bf4 → average_filter →
 *      info_position_out），配合 still_threshold0/1 参数；而实测低运动段
 *      检出率并没有上升，SDK 反而更保守（P 更高）
 *      ⇒ 它的语义是【抑制】静止区域的误报，不是检测静止目标。
 *
 * ================================================================
 * 本文件的职责 = 适配层，不是算法
 * ================================================================
 * SDK 与我们的需求有三处不匹配，都在这里补齐：
 *
 *   ① SDK 输出的是【区域包围盒数组】，不是布尔值
 *      → 这里把各区域面积求和，折算成"移动像素占比（万分比）"
 *
 *   ② SDK 没有面积/比例阈值
 *      → 这里用 MOTION_RATIO_THRESH_DEFAULT（80 = 0.8%）做判定
 *
 *   ③ SDK 没有时间滤波
 *      → 这里保留原来的 need_frames / idle_frames 状态机，
 *        滤掉飞虫、闪光、树叶抖动
 *
 * ★ 换句话说：SDK 负责"空间上哪里动了"，本文件负责
 *   "时间上算不算一次事件"。两层职责分开，各自可测。
 *
 * ★ 为什么 src 尺寸与 ds 尺寸传同一个值
 *   SDK 的 INFO_LIST 坐标是【原始图】坐标系。我们拿到的已经是
 *   RGA 降采样后的小图，没有更大的原始图。传 src==ds 让坐标系重合，
 *   坐标直接可用 —— 若传别的，还要自己做一次比例换算，
 *   而那个换算的舍入误差会让面积统计漂移。
 *
 * ★ 为什么用多参考帧（is_single_ref=0）
 *   内存 1125KB vs 450KB，板子 1GB 完全无所谓；而多参考帧对
 *   "静止一段时间后重新运动"更敏感 —— 这正是要解决的痛点。
 *   官方文档另有一条：可以中途从多参考帧切到单参考帧，但切不回来。
 *
 * 返回值约定（与原实现一致，调用方无需改）：
 *     0 = 当前无移动；1 = 当前有移动；-1 = 参数错误
 */

#include "lib/vision/motion/motion.h"
#include "lib/log/cam_log.h"

#include <stdlib.h>
#include <string.h>

/* SDK 的移动侦测接口（vendored: third_party/rockchip_md/）*/
#include "move_detection.h"

/**
 * INFO_LIST 数组容量。
 *
 * ★ 4096 沿用官方 demo（test.c）的值。实际一帧的区域数远小于此：
 *   176x96 的图最多 11x6=66 个 16x16 块（实测日志 "move size:66"），
 *   640x480 也就 40x30=1200。
 * ★ 40KB 的数据不放栈上 —— 媒体线程栈不宽裕，而且这函数每帧都调，
 *   放堆上一次分配更可控。
 */
#define MOTION_INFO_MAX     (4096)

/* ================================================================
 * 内部结构
 * ================================================================ */

struct motion_t
{
    /* ---- 尺寸 ---- */
    uint32_t        u32_width;
    uint32_t        u32_height;
    uint32_t        u32_total;      /**< width * height，缓存避免每次乘 */

    /* ---- SDK 上下文 ---- */
    struct md_ctx  *pst_md;
    INFO_LIST      *past_info;      /**< 输出区域数组（堆上，MOTION_INFO_MAX 项）*/
    ROI_INFO        st_roi;

    /* ---- 可调参数 ---- */
    int32_t         s32_diff_thresh;    /**< 仅记录，SDK 后端不直接使用 */
    int32_t         s32_ratio_thresh;   /**< 万分比，我们的面积闸门 */
    int32_t         s32_need_frames;
    int32_t         s32_idle_frames;
    int32_t         s32_sensitivity;    /**< SDK 灵敏度 0~99，<0 = 不设置 */

    /* ---- 运行态 ---- */
    int32_t         s32_consec_motion;  /**< 当前连续有移动的帧数 */
    int32_t         s32_idle_cnt;       /**< 触发后连续静止帧计数 */
    int32_t         s32_state;          /**< 当前状态 0/1 */
    uint32_t        u32_warmup_left;    /**< 剩余预热帧数（>0 表示还不判定）*/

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

    if ((0u == u32_width) || (0u == u32_height))
    {
        CAM_LOG("invalid size: %ux%u", u32_width, u32_height);
        return NULL;
    }

    /* 防御性上限：本模块假定输入是已降采样的小图。
     * 若传入原始分辨率（1920x1080），不仅浪费 CPU，而且说明调用方
     * 漏了 scaler —— 当场报错比静默跑慢更好。 */
    if ((u32_width > 640u) || (u32_height > 480u))
    {
        CAM_LOG("input too large: %ux%u - downsample first (see vision/scaler)",
                u32_width, u32_height);
        return NULL;
    }

    /* ★ SDK 硬性要求：下采样宽高都必须是 16 的倍数。
     *   非 16 倍数的部分官方明确说明"不检测"，即最右列/最下行白丢。
     *   在创建时就拒绝，好过运行中静默丢边缘 —— 后者表现为
     *   "画面底部永远不报警"，极难查。 */
    if ((0u != (u32_width % 16u)) || (0u != (u32_height % 16u)))
    {
        CAM_LOG("size %ux%u rejected: SDK requires multiples of 16 "
                "(e.g. 320x176 instead of 320x180)",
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

    /* ---- 建 SDK 上下文 ----
     * src 尺寸与 ds 尺寸传同一个值：输入已经是降采样后的小图，
     * 让两套坐标系重合，输出坐标即可直接当像素用。 */
    pst_motion->pst_md = move_detection_init((int)u32_width, (int)u32_height,
                                             (int)u32_width, (int)u32_height,
                                             0 /* 多参考帧 */);
    if (NULL == pst_motion->pst_md)
    {
        /* 失败只有两种可能，且都不是代码里能"修"的：
         *   ① 硬件绑定校验没过（非 Rockchip 平台，如 x86 开发机）
         *   ② libmd_share.so 没部署到板子上
         * 把日志写清楚，省得看的人去猜。 */
        CAM_LOG("move_detection_init(%ux%u) failed: either not running on "
                "Rockchip hardware, or libmd_share.so is missing "
                "(check LD_LIBRARY_PATH / /userdata/lib)",
                u32_width, u32_height);
        free(pst_motion);
        return NULL;
    }

    pst_motion->past_info = (INFO_LIST *)calloc(MOTION_INFO_MAX,
                                                sizeof(INFO_LIST));
    if (NULL == pst_motion->past_info)
    {
        CAM_LOG("calloc %u INFO_LIST failed", (unsigned)MOTION_INFO_MAX);
        move_detection_deinit(pst_motion->pst_md);
        free(pst_motion);
        return NULL;
    }

    /* ROI 固定为全图。SDK 目前只支持 1 个 ROI，且坐标是原始图坐标系
     * （此处 src==ds，所以就是本图坐标）。*/
    pst_motion->st_roi.flag          = 1u;
    pst_motion->st_roi.is_move       = 0u;
    pst_motion->st_roi.up_left[0]    = 0u;
    pst_motion->st_roi.up_left[1]    = 0u;
    pst_motion->st_roi.down_right[0] = (unsigned short)(u32_height - 1u);
    pst_motion->st_roi.down_right[1] = (unsigned short)(u32_width - 1u);

    /* 默认参数 */
    pst_motion->s32_diff_thresh  = MOTION_DIFF_THRESH_DEFAULT;
    pst_motion->s32_ratio_thresh = MOTION_RATIO_THRESH_DEFAULT;
    pst_motion->s32_need_frames  = MOTION_NEED_FRAMES_DEFAULT;
    pst_motion->s32_idle_frames  = MOTION_IDLE_FRAMES_DEFAULT;
    pst_motion->s32_sensitivity  = -1;      /* -1 = 用库内默认 */
    pst_motion->u32_warmup_left  = MOTION_WARMUP_FRAMES;

    pst_motion->st_stats.u64_last_total = pst_motion->u32_total;

    CAM_LOG("created: %ux%u, backend=libmd_share(multi-ref), "
            "ratio=%d/10000 need=%d idle=%d warmup=%u",
            u32_width, u32_height,
            pst_motion->s32_ratio_thresh, pst_motion->s32_need_frames,
            pst_motion->s32_idle_frames, pst_motion->u32_warmup_left);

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

    if (NULL != pst_motion->pst_md)
    {
        move_detection_deinit(pst_motion->pst_md);
    }
    free(pst_motion->past_info);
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
    uint32_t u32_moved = 0u;
    uint32_t u32_ratio_bp;
    int32_t  s32_motion_now;
    int32_t  s32_new_state;
    int32_t  i;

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

    pst_motion->st_stats.u64_frames++;

    /* ---------- ① 送 SDK 检测 ----------
     * ★ 无论是否在预热期都要送：SDK 靠这些帧建立参考帧，
     *   跳过的话它的参考帧建立时刻会往后拖。
     * ★ 每次调用前必须清 info 数组和 roi.is_move，
     *   否则读到上一帧残留（官方文档明确要求）。 */
    (void)memset(pst_motion->past_info, 0,
                 (size_t)MOTION_INFO_MAX * sizeof(INFO_LIST));
    pst_motion->st_roi.is_move = 0u;

    /* SDK 入参是 void*，实际只读；这里去掉 const 才不用改 SDK 签名 */
    move_detection(pst_motion->pst_md, (void *)pu8_gray,
                   &pst_motion->st_roi, pst_motion->past_info);

    /* ---------- ② 区域面积求和 → 移动像素数 ----------
     * ★ 有效项连续排列在前，遇 flag==0 即结束（官方 demo 的遍历方式）。*/
    for (i = 0; i < MOTION_INFO_MAX; i++)
    {
        int32_t s32_w;
        int32_t s32_h;

        if (0u == pst_motion->past_info[i].flag)
        {
            break;
        }

        s32_w = (int32_t)pst_motion->past_info[i].down_right[1] -
                (int32_t)pst_motion->past_info[i].up_left[1] + 1;
        s32_h = (int32_t)pst_motion->past_info[i].down_right[0] -
                (int32_t)pst_motion->past_info[i].up_left[0] + 1;

        if ((s32_w > 0) && (s32_h > 0))
        {
            u32_moved += (uint32_t)(s32_w * s32_h);
        }
    }

    /* 区域之间可能重叠，求和后夹到总像素数，防占比 >10000 */
    if (u32_moved > pst_motion->u32_total)
    {
        u32_moved = pst_motion->u32_total;
    }

    /* ---------- ③ 预热期：不判定 ---------- */
    if (0u != pst_motion->u32_warmup_left)
    {
        pst_motion->u32_warmup_left--;

        /* 预热结束那帧打一条日志，便于现场确认起效时刻 */
        if (0u == pst_motion->u32_warmup_left)
        {
            CAM_LOG("warmup done, motion detection active");
        }

        /* 预热期恒返回 0：上电瞬间 sensor 增益/白平衡还在收敛，
         * 此时判定必然全屏误报。 */
        pst_motion->st_stats.u64_last_moved = u32_moved;
        return 0;
    }

    /* ---------- ④ 比例判定 ---------- */
    u32_ratio_bp = (0u != pst_motion->u32_total)
                 ? (u32_moved * 10000u / pst_motion->u32_total)
                 : 0u;
    s32_motion_now = (u32_ratio_bp >= (uint32_t)pst_motion->s32_ratio_thresh)
                   ? 1 : 0;

    /* ---------- ⑤ 时间滤波 + 状态翻转 ---------- */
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
    pst_motion->st_stats.u64_last_moved    = u32_moved;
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

    if (s32_ratio_x10000 > 0)
    {
        pst_motion->s32_ratio_thresh = s32_ratio_x10000;
    }

    if (s32_diff > 0)
    {
        /* ★ SDK 后端没有"单格灰度差阈值"这个旋钮，它内部按块判决。
         *   这里只记录，不假装生效 —— 静默忽略一个参数的危害是：
         *   现场调参时改了没反应，会误判成"算法不敏感"。
         *   要调灵敏度请用 motion_set_sensitivity()。 */
        pst_motion->s32_diff_thresh = s32_diff;
        CAM_LOG("note: diff_thresh=%d is not used by the SDK backend "
                "(use motion_set_sensitivity instead); ratio=%d kept",
                s32_diff, pst_motion->s32_ratio_thresh);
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

int32_t motion_set_sensitivity(motion_t *pst_motion, int32_t s32_value)
{
    int32_t s32_rc;

    if (NULL == pst_motion)
    {
        CAM_LOG("invalid params: pst_motion is NULL");
        return -1;
    }

    /* 官方取值范围 0~99。超出直接拒绝：传 100 进去会越界读
     * stMDSensitivityTable（表长 100 项，见 .so 里 1200 字节的符号）。 */
    if ((s32_value < 0) || (s32_value > 99))
    {
        CAM_LOG("sensitivity %d out of range [0,99]", s32_value);
        return -1;
    }

    s32_rc = move_detection_set_sensitivity(pst_motion->pst_md, (int)s32_value);
    if (0 != s32_rc)
    {
        CAM_LOG("move_detection_set_sensitivity(%d) returned %d",
                s32_value, s32_rc);
        return -1;
    }

    pst_motion->s32_sensitivity = s32_value;
    CAM_LOG("sensitivity set to %d", s32_value);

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

    *pst_out = pst_motion->st_stats;

    return 0;
}
