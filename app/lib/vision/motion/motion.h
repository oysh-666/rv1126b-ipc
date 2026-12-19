/**
 * @file    motion.h
 * @brief   移动侦测：Rockchip libmd_share.so + 本项目时间滤波层
 * @author  oysh
 * @date    2026-09-15（2026-11-14 换后端）
 *
 * 原理：
 *   输入一张【已经降采样好的小灰度图】（典型 320x176），交给 Rockchip
 *   官方算法判“空间上哪里动了”，得到一组区域包围盒；本模块再把面积
 *   折算成占比，套上比例阈值与时间滤波，输出“算不算一次事件”。
 *
 * ★★ 2026-11-14 更换后端
 *   原实现是自己写的背景减除，已归档到
 *   archive/vision-motion-bgsub/。换掉的原因是 CDnet 实测：
 *   背景减除会在约 16 帧内把【静止的目标】吸收进背景，目标一停就检
 *   不到；SDK 的空域检测更细（分块 + 多参考帧 + 矩形合并），误报更少。
 *   9 个序列里 SDK 赢 6 输 1 平 2。
 *   （完整对比见 archive/vision-motion-bgsub/README.md）
 *
 * ★★ 重要局限：SDK 也【检不出停在画面里的物体】。
 *   intermittentObjectMotion 静止段实测：本模块 19.8%，裸 SDK 17.3%。
 *   帧差/背景减除类方法都只认“帧间变化”，没有目标记忆能力。
 *   要报“有人进来了但一直没动”，必须接 NPU 目标检测，不是调参能解决的。
 *
 * ★ 分层职责（这是本模块最容易搞错的地方）：
 *     SDK 层   ：空域检测 —— 哪些像素块和参考帧不一样
 *     本模块层 ：时序判定 —— 连续多久才算事件、何时复位
 *   SDK 本身【没有】比例阈值，也【没有】时间滤波，全靠这里补。
 *
 * ★ 为什么输入是“小灰度图”而不是“NV12 大帧”：
 *   降采样由 RGA 硬件完成（见 vision/scaler）。本模块因此只关心算法，
 *   不认识 V4L2 / 帧池 / 像素格式。
 *
 * ★ 与硬件的关系（务必知晓）：
 *   后端的 .so 有【硬件绑定校验】，只有跑在 Rockchip 平台上才能拿到
 *   上下文。在 x86 开发机上运动的 motion_create() 会返 NULL ——
 *   单元测试因此用 tests/unit/vision/fake_md.c 这个测试替身，
 *   它只验证本模块自己的阈值/时序/回调逻辑。
 *
 * ★ 尺寸约束（SDK 硬性要求）：
 *   width 和 height 都必须是 **16 的倍数**。不满足时 motion_create()
 *   直接失败，不会静默丢掉边缘区域。
 *
 * 典型用法：
 *
 *     pst_motion = motion_create(320, 176);
 *     motion_set_event_cb(pst_motion, on_motion_event, p_ctx);
 *
 *     // 消费者线程里，每帧：
 *     s32_state = motion_feed(pst_motion, pu8_gray, 320, 176, u64_pts_us);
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

/**
 * 单格灰度差阈值（0~255）。
 * ⚠️ SDK 后端【不使用】此参数 —— 它内部按块判决，没有逐像素差值旋钮。
 *    保留定义只为兼容旧调用方；传入时会在日志里提示改用
 *    motion_set_sensitivity()。
 */
#define MOTION_DIFF_THRESH_DEFAULT      (32)

/**
 * 移动面积占比阈值（万分比）。80 = 0.8%。
 * ★ 2026-11-14 从 200 降到 80：CDnet baseline/pedestrians 上实测
 *   ratio=200 时 F1=0.702（漏报过半），120 时 0.928，80 时 0.969，
 *   60 时 0.975 —— 拐点在 60~80，取 80 给板端噪声留余量。
 */
#define MOTION_RATIO_THRESH_DEFAULT     (80)

/** 连续多少帧有移动才触发（滤飞虫/闪光）*/
#define MOTION_NEED_FRAMES_DEFAULT      (3)

/** 触发后连续多少帧静止才复位 */
#define MOTION_IDLE_FRAMES_DEFAULT      (5)

/**
 * 背景学习速率分母（淡出）。
 * ⚠️ 仅归档实现（archive/vision-motion-bgsub/）使用。
 *    SDK 后端不暴露此参数，保留定义只为不让旧代码编译失败。
 */
#define MOTION_BG_ALPHA_DEFAULT         (16)

/**
 * 前 N 帧只建参考、不判定。
 * ★ SDK 本身首帧就会建参考帧；这层预热的意义在于避开上电瞬间
 *   sensor 增益/白平衡收敛导致的全屏误报，因此仍然保留。
 */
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
 *                           ⚠️ SDK 后端【不使用】，仅记录并在日志里提示
 * @param   s32_ratio_x10000  移动面积占比阈值（万分比）；<=0 表示不改
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。调参建议：
 *          - 误报多（树叶/光影/水波）→ 提高 s32_ratio
 *          - 漏报（远距离小目标）→ 降低 s32_ratio
 *          - 要调后端的检测灵敏度 → 用 motion_set_sensitivity()
 */
int32_t motion_set_threshold(motion_t *pst_motion, int32_t s32_diff,
                             int32_t s32_ratio_x10000);

/**
 * @brief   设置后端算法灵敏度
 * @param   pst_motion  实例，不可为 NULL
 * @param   s32_value   0~99，越大越敏感
 * @return  0: 成功; -1: 参数错误（含超范围、后端拒绝）
 * @note    非阻塞。这是 SDK 的原生旋钮，与 ratio 阈值独立：
 *            sensitivity 调节“后端多容易判出区域”
 *            ratio_thresh 调节“区域多大才算事件”
 *
 *          ★★ 不要把它调高来“提升检出率”—— CDnet 实测（shadow 序列）：
 *             sensitivity=0   → R=0.633
 *             sensitivity=80  → R=0.878（库内默认大约在这个档位）
 *             sensitivity=99  → R=1.000，但 F1=0.956
 *             而“每帧都报有移动”的平凡基线 F1 恰好也是 0.956。
 *             也就是说 ≥90 之后它已经退化成全报，召回率的提升
 *             完全来自“多说话”，不是检得更准。
 *          ⇒ 保持库内默认（即不调用本函数）通常是最优的。
 */
int32_t motion_set_sensitivity(motion_t *pst_motion, int32_t s32_value);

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
