/**
 * @file    motion.h
 * @brief   移动侦测：背景模型差分 + 5 层误报抑制
 * @author  oysh
 * @date    2026-09-15
 *
 * 原理：
 *   输入一张【已经降采样好的小灰度图】（典型 160x90），与背景模型
 *   逐格差分，移动格占比超阈值即判定有移动。
 *
 * ★ 为什么输入是"小灰度图"而不是"NV12 大帧"：
 *   降采样由 RGA 硬件完成（见 vision/scaler）。本模块因此变成纯算法：
 *   不依赖任何硬件、不需要交叉编译、可以在宿主机上用合成图做单元测试。
 *   旧实现把 downsample_y() 放在算法里，导致算法与像素格式/stride
 *   强耦合 —— 也正是那里藏了一个"用 width 当行距"的隐性 bug
 *   （1920 时 stride==width 侥幸正确，1080 竖屏时 stride=1088 会斜切）。
 *
 * 5 层误报抑制（从旧项目继承，参数经实测调优）：
 *   ① 差值阈值 diff_thresh：真实移动是整块变化，滤椒盐噪声
 *   ② 比例阈值 ratio_thresh：移动格占比超阈值才算；树叶=少量格闪，
 *      人=大片格动
 *   ③ 时间滤波 need_frames：连续 N 帧有移动才触发，滤飞虫/闪光
 *   ④ 背景模型 running average：参考不是"上一帧"而是"背景估计"，
 *      树叶抖动每帧都在动但背景均值几乎不变 → 被平均掉
 *   ⑤ 触发后静止复位 idle_frames：连续静止 N 帧才复位，防事件段
 *      反复开关
 *
 * ★ 本模块【零外部依赖】（只用 libc + cam_log），不认识 RGA /
 *   V4L2 / 帧池。这使它可以被独立单元测试。
 *
 * 典型用法：
 *
 *     pst_motion = motion_create(160, 90);
 *     motion_set_event_cb(pst_motion, on_motion_event, p_ctx);
 *
 *     // 消费者线程里，每帧：
 *     s32_state = motion_feed(pst_motion, pu8_gray, 160, 90, u64_pts_us);
 *
 * 返回值约定（全模块统一）：
 *     0  = 成功（motion_feed 返回 0 表示"当前无移动"）
 *    -1  = 参数错误
 */

#ifndef MOTION_H_
#define MOTION_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 * 1. 常量（默认参数，可用 set 接口覆盖）
 * ================================================================ */

/** 单格灰度差阈值（0~255）。低于此值不算"该格有变化" */
#define MOTION_DIFF_THRESH_DEFAULT      (32)

/** 移动格占比阈值（万分比）。200 = 2.0% */
#define MOTION_RATIO_THRESH_DEFAULT     (200)

/** 连续多少帧有移动才触发（滤飞虫/闪光）*/
#define MOTION_NEED_FRAMES_DEFAULT      (3)

/** 触发后连续多少帧静止才复位 */
#define MOTION_IDLE_FRAMES_DEFAULT      (5)

/** 背景学习速率分母（越大背景更新越慢）。16 = 每次吸收 1/16 的差 */
#define MOTION_BG_ALPHA_DEFAULT         (16)

/** 前 N 帧用于初始化背景模型（此期间不判定） */
#define MOTION_WARMUP_FRAMES            (5)

/* ================================================================
 * 2. 类型定义
 * ================================================================ */

/** 移动侦测句柄（不透明，完整定义在 motion.c）*/
typedef struct motion_t motion_t;

/**
 * @brief   状态翻转回调 —— 仅在 0→1 或 1→0 的那一刻调用一次
 * @param   s32_motion  1 = 检测到移动；0 = 复位
 * @param   u64_pts_us  触发该次翻转的帧时间戳（微秒）
 * @param   p_ctx       motion_set_event_cb 时传入的上下文
 * @return  无
 * @note    ★ 在【调用 motion_feed 的那个线程】上下文执行。
 *          因此本回调不得阻塞 —— 典型实现是"发个信号/记个标记"，
 *          而不是在回调里写文件（那会拖慢消费线程）。
 *          ★ 本回调【不得】调用任何 motion_* 接口。
 */
typedef void (*motion_event_fn)(int32_t s32_motion, uint64_t u64_pts_us,
                                void *p_ctx);

/**
 * @brief   统计信息（由 motion_get_stats 回填）
 */
typedef struct
{
    uint64_t u64_frames;        /**< 已处理的帧数 */
    uint64_t u64_triggers;      /**< 0->1 翻转次数 */
    uint64_t u64_releases;      /**< 1->0 翻转次数 */
    uint64_t u64_last_moved;    /**< 最近一帧的移动格数 */
    uint64_t u64_last_total;    /**< 网格总格数（用于算占比）*/
    uint32_t u32_last_ratio_bp; /**< 最近一帧的移动占比（万分比）*/
    int32_t  s32_state;         /**< 当前状态 0/1 */
} motion_stats_t;

/* ================================================================
 * 3. 生命周期
 * ================================================================ */

/**
 * @brief   创建移动侦测实例
 * @param   u32_width   输入灰度图宽度（像素），须 > 0
 * @param   u32_height  输入灰度图高度（像素），须 > 0
 * @return  成功: 句柄（须由 motion_destroy 释放）; 失败: NULL
 * @note    非阻塞。
 *          ★ 输入尺寸应当【小于】原图 —— 本模块假定调用方已经做过
 *            降采样。若传入原始分辨率，CPU 开销会大幅上升（每帧
 *            要做 width*height 次差分），且没有意义：移动侦测不需要
 *            全分辨率。
 *          ★ 转移内存所有权：返回的指针由调用方负责释放。
 *          ★ 参数取默认值，可用 motion_set_threshold /
 *            motion_set_timing 覆盖。
 */
motion_t *motion_create(uint32_t u32_width, uint32_t u32_height);

/**
 * @brief   销毁移动侦测实例
 * @param   pst_motion  实例，可为 NULL（此时直接返回）
 * @return  无
 * @note    ★ 释放所有权：本函数返回后 pst_motion 即失效。
 *          ★ 不接管回调上下文 p_ctx 的生命周期。
 */
void motion_destroy(motion_t *pst_motion);

/* ================================================================
 * 4. 数据入口
 * ================================================================ */

/**
 * @brief   送入一帧灰度图并判定
 * @param   pst_motion  实例，不可为 NULL
 * @param   pu8_gray    灰度数据首地址（逐字节，无 padding），不可为 NULL
 * @param   u32_width   本帧宽度，须与创建时一致
 * @param   u32_height  本帧高度，须与创建时一致
 * @param   u64_pts_us  时间戳（微秒），仅用于回调透传
 * @return  0: 当前无移动; 1: 当前有移动; -1: 参数错误
 * @note    ★ 非阻塞。纯 CPU 计算，无系统调用。
 *          ★ 【非线程安全】：内部有背景模型与计数器状态。只允许
 *            单个线程调用（典型是移动侦测消费者线程）。
 *          ★ 前 MOTION_WARMUP_FRAMES 帧只用于建立背景模型，
 *            期间恒返回 0（不判定），避免上电瞬间全屏误报。
 *          ★ 每次【状态翻转】时触发一次事件回调；同状态重复
 *            不会重复回调。
 */
int32_t motion_feed(motion_t *pst_motion, const uint8_t *pu8_gray,
                    uint32_t u32_width, uint32_t u32_height,
                    uint64_t u64_pts_us);

/* ================================================================
 * 5. 配置与观测
 * ================================================================ */

/**
 * @brief   绑定状态翻转回调
 * @param   pst_motion  实例，不可为 NULL
 * @param   fn_cb       回调，可为 NULL 表示解绑
 * @param   p_ctx       回传给 fn_cb 的上下文，可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。可在运行中随时更换。
 *          ★ 本模块不接管 fn_cb / p_ctx 的生命周期，二者须比实例活得久。
 */
int32_t motion_set_event_cb(motion_t *pst_motion, motion_event_fn fn_cb,
                            void *p_ctx);

/**
 * @brief   设置判定阈值
 * @param   pst_motion        实例，不可为 NULL
 * @param   s32_diff          单格差阈值；<=0 表示不改
 * @param   s32_ratio_x10000  移动格占比阈值（万分比）；<=0 表示不改
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。调参建议：
 *          - 误报多（树叶/光影）→ 提高 s32_ratio 或 s32_diff
 *          - 漏报（远距离小目标）→ 降低 s32_ratio 或 s32_diff
 */
int32_t motion_set_threshold(motion_t *pst_motion, int32_t s32_diff,
                             int32_t s32_ratio_x10000);

/**
 * @brief   设置时间滤波参数
 * @param   pst_motion       实例，不可为 NULL
 * @param   s32_need_frames  连续有移动多少帧才触发；<=0 表示不改
 * @param   s32_idle_frames  连续静止多少帧才复位；<=0 表示不改
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。调参建议：
 *          - 触发太灵敏（一闪就报）→ 提高 s32_need_frames
 *          - 事件录像是碎段 → 提高 s32_idle_frames
 */
int32_t motion_set_timing(motion_t *pst_motion, int32_t s32_need_frames,
                          int32_t s32_idle_frames);

/**
 * @brief   读取统计
 * @param   pst_motion  实例，不可为 NULL
 * @param   pst_out     输出统计，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。只读，不重置计数器。
 */
int32_t motion_get_stats(const motion_t *pst_motion, motion_stats_t *pst_out);

/**
 * @brief   强制复位到"无移动"状态
 * @param   pst_motion  实例，可为 NULL
 * @return  无
 * @note    非阻塞。清空连续计数与状态、保留背景模型。
 *          用于"事件录像已被上层主动结束"等场景，避免状态与实际不符。
 *          ★ 本函数【不触发】回调 —— 复位是外部强加的决定，
 *            不是侦测结果，不应让上层以为"是算法判定静止了"。
 */
void motion_reset_state(motion_t *pst_motion);

#ifdef __cplusplus
}
#endif

#endif /* MOTION_H_ */
