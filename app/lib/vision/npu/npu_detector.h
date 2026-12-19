/**
 * @file    npu_detector.h
 * @brief   NPU 目标检测（YOLOv8/RKNN）+ 移动触发的二次确认
 * @author  oysh
 * @date    2026-11-15
 *
 * ================================================================
 * 这个模块解决什么问题
 * ================================================================
 * 移动侦测（vision/motion）只能回答"画面有没有变化"。两个它做不到的：
 *
 *   ① 物体【停在画面里不动】→ 没有帧间变化 → 检不出
 *      （实测：intermittentObjectMotion 静止段检出率仅 19.8%）
 *   ② 分不清"人"和"树叶被风吹"→ 只能靠面积阈值硬扛
 *
 * NPU 目标检测两者都能解决，但代价是 24ms/帧（640x640 int8 实测），
 * 常开会让 NPU 占用 81%。
 *
 * ⇒ 所以采用【两级触发】：
 *
 *      移动侦测（0.13ms/帧，常开）
 *          ↓ 检测到变化，进入 armed 状态
 *      NPU 检测（24ms/次，只在 armed 期间跑）
 *          ↓ 连续 N 帧确认有目标
 *      上报 object 事件
 *
 *   平时 NPU 完全不工作；触发后跟一段。按 armed 30 帧 @5fps 算，
 *   NPU 占用约 10%（实测：两级 9%，常开 81%）。
 *
 * ================================================================
 * ★★ 不区分类别
 * ================================================================
 * 本模块只回答"有没有目标"，不关心是第几类。
 *
 * ★ 为什么：
 *   模型是 5 类的，但业务上只需要"画面里出现了值得注意的东西"。
 *   按类别过滤会引入一个额外的可靠性前提 —— "类别索引 i 必须是
 *   我以为的那个东西"。而这个前提一旦错了，表现是【静默的】：
 *   模型检到了却永远被过滤掉，日志上看不出任何异常。
 *   ⇒ 不做类别过滤，任何类别的检出都算数。
 *
 * ★ 代价：
 *   模型里的其他类别也会触发。但两级架构里第一级（motion）已经把
 *   "完全没变化"的画面挡掉了，第二级再报一次并不比"一律不报"更糟
 *   —— 对"检测到运动就行"的需求来说，宁可多报不可漏报。
 *
 * ★ 类别索引仍然会随结果一起返回（`npu_box_t::s32_class`），
 *   将来真要做类别白名单时不用改这个模块的接口。
 *
 * ================================================================
 * ★★ armed 的续期语义（被真实板端行为改写过一次）
 * ================================================================
 * `notify_motion(1)` 每调一次就把配额重置为 `NPU_ARMED_FRAMES_DEFAULT`。
 *
 * ★ 早先是"只在配额耗尽后才重新 arm"，理由是怕画面一直在动导致
 *   NPU 常开、失去两级架构的意义。但实测发现：motion 的回调
 *   【只在状态翻转那一刻】触发一次，于是一次运动事件 arm 30 帧
 *   （6 秒）之后就停了 —— **人还在镜头前持续走动也不续**。
 *   那不是省电，是漏检。
 *
 * ★ 现在的取舍：
 *     · 画面在动 → 持续续期 → NPU 跟到底（该干活时不省）
 *     · 画面静止 → 不续期 → 配额跑完就休眠（绝大多数时间属于这种）
 *     · 由动转静 → 保留 30 帧尾巴，覆盖"走进画面后停下"的过渡窗口
 *   ⇒ 所以调用方可以每帧无条件调用 notify_motion(motion_state)，
 *     传 0 是安全的（不续期）。
 *
 * ★ 已知边界：静止的目标最终还是会休眠（静止时 motion 不触发，
 *   没有东西能续期）。真要解决必须让 NPU 低频轮询（比如每 30 秒
 *   一次），那是运行时策略，由调用方决定，不在本模块内置。
 *
 * ================================================================
 * 典型用法
 * ================================================================
 *     pst_npu = npu_detector_create("/userdata/npu/best.rknn", 640, 640, 5);
 *     npu_detector_set_event_cb(pst_npu, on_object_event, pst_pipeline);
 *
 *     // motion 线程里，每帧（传 motion 的当前状态，0 也安全）：
 *     npu_detector_notify_motion(pst_pipeline->pst_npu, s32_motion);
 *
 *     // 紧接着，同一帧：
 *     if (npu_detector_is_armed(pst_npu))
 *     {
 *         scaler_run(pst_npu_scaler, &st_buffer);      // RGA -> RGB
 *         npu_detector_feed(pst_npu, scaler_get_dst(...), w, h, pts);
 *     }
 *
 * 返回值约定（全模块统一）：
 *     0 = 成功；-1 = 参数错误；-2 = 后端错误（RKNN 失败）
 */

#ifndef NPU_DETECTOR_H_
#define NPU_DETECTOR_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 * 1. 常量
 * ================================================================ */

/** 单帧最多上报多少个目标（超出丢弃，按置信度排序保留高的）*/
#define NPU_MAX_BOXES               (32)

/** 检测置信度阈值（0.0~1.0）*/
#define NPU_CONF_THRESH_DEFAULT     (0.35f)

/** NMS IoU 阈值 */
#define NPU_NMS_IOU_DEFAULT         (0.45f)

/** 移动触发后持续检测多少帧。5fps 下 30 帧 = 6 秒
 *  ★ 运动持续期间每帧续期，所以这实际上是"运动停止后再跟多久" */
#define NPU_ARMED_FRAMES_DEFAULT    (30)

/** 连续多少帧检出目标才上报"有目标"（滤单帧误检）*/
#define NPU_NEED_FRAMES_DEFAULT     (2)

/** 连续多少帧检不出才上报"无目标"*/
#define NPU_IDLE_FRAMES_DEFAULT     (3)

/* ================================================================
 * 2. 类型定义
 * ================================================================ */

/** 检测器句柄（不透明）*/
typedef struct npu_detector_t npu_detector_t;

/**
 * @brief   单个检测框
 * @note    坐标在【模型输入坐标系】里（如 640x640），
 *          不是原始画面坐标。调用方要映射回原图需自己做等比换算
 *          （注意 letterbox 的 padding 偏移）。
 */
typedef struct
{
    float   f32_x1;         /**< 左上角 x */
    float   f32_y1;         /**< 左上角 y */
    float   f32_x2;         /**< 右下角 x */
    float   f32_y2;         /**< 右下角 y */
    float   f32_conf;       /**< 置信度 0~1 */
    int32_t s32_class;      /**< 类别索引 */
} npu_box_t;

/**
 * @brief   一帧的检测结果（由 npu_detector_get_result 回填）
 */
typedef struct
{
    uint64_t  u64_pts_us;                   /**< 该帧时间戳 */
    uint32_t  u32_count;                    /**< 有效框数 */
    npu_box_t ast_boxes[NPU_MAX_BOXES];     /**< 按置信度降序 */
} npu_result_t;

/**
 * @brief   统计信息
 */
typedef struct
{
    uint64_t u64_frames;        /**< 实际跑过推理的帧数 */
    uint64_t u64_triggers;      /**< 0->1（无目标->有目标）次数 */
    uint64_t u64_releases;      /**< 1->0 次数 */
    uint64_t u64_infer_us;      /**< 累计推理耗时（微秒）*/
    uint64_t u64_max_infer_us;  /**< 单帧最大推理耗时 */
    uint32_t u32_last_count;    /**< 最近一帧检出框数 */
    uint32_t u32_last_max_conf_bp;  /**< 最近一帧最高置信度（万分比）*/
    int32_t  s32_state;         /**< 当前目标状态 0 = 无 / 1 = 有 */
    int32_t  s32_armed_left;    /**< 剩余 armed 帧数 */
} npu_stats_t;

/**
 * @brief   目标存在状态翻转回调 —— 仅在 0->1 或 1->0 那一刻调用
 * @param   s32_present  1 = 检出目标；0 = 没有目标
 * @param   u64_pts_us   触发该次翻转的帧时间戳
 * @param   p_ctx        注册时传入的上下文
 * @note    ★ 在【调用 npu_detector_feed 的线程】上下文执行，
 *            即 NPU 线程。不得阻塞、不得调用任何 npu_detector_* 接口。
 *          ★ 与 motion 的回调同样只应写标志，由别的线程去做重活
 *            （比如启动事件录像）。
 *          ★ 不区分类别：任何类别的检出都算 1。
 */
typedef void (*npu_event_fn)(int32_t s32_present, uint64_t u64_pts_us,
                             void *p_ctx);

/* ================================================================
 * 3. 生命周期
 * ================================================================ */

/**
 * @brief   创建检测器（加载 RKNN 模型）
 * @param   str_model_path  .rknn 文件路径
 * @param   u32_in_w        模型输入宽（须与模型一致）
 * @param   u32_in_h        模型输入高
 * @param   s32_ncls        类别数
 * @return  成功: 句柄; 失败: NULL
 * @note    ★ 阻塞：要读文件 + rknn_init。不要在实时线程里调。
 *          ★ 失败原因分两类，日志会写清：
 *              ① 文件读不到 / 不是有效 RKNN
 *              ② rknn_init 失败（驱动不匹配、内存不足）
 *          ★ 模型必须是【双输出】（output_bbox / output_cls），
 *            见 third_party/rockchip_rknn/README.md 的说明。
 *            单输出模型的 cls 通道在 int8 量化下会全零。
 */
npu_detector_t *npu_detector_create(const char *str_model_path,
                                    uint32_t u32_in_w, uint32_t u32_in_h,
                                    int32_t s32_ncls);

/**
 * @brief   销毁检测器
 * @param   pst_npu  句柄，可为 NULL（此时直接返回）
 * @note    ★ 前置条件：没有线程正在 npu_detector_feed 中。
 */
void npu_detector_destroy(npu_detector_t *pst_npu);

/* ================================================================
 * 4. 触发与数据入口
 * ================================================================ */

/**
 * @brief   由移动侦测通知状态变化（线程安全，可跨线程调用）
 * @param   pst_npu     句柄
 * @param   s32_motion  1 = 检测到移动（→ armed）；0 = 静止（不处理）
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。★ 设计为可从 motion 的回调里直接调用：
 *            它只做一次原子写，不取锁、不分配内存。
 *          ★ 只有 0->1 才重置 armed 计数。持续为 1 时不重复重置，
 *            否则"画面一直在动"会让 armed 永不到期，退化成常开。
 */
int32_t npu_detector_notify_motion(npu_detector_t *pst_npu,
                                   int32_t s32_motion);

/**
 * @brief   当前是否处于触发窗口内
 * @param   pst_npu  句柄
 * @return  1 = 需要跑推理; 0 = 休眠（含 NULL 句柄）
 * @note    非阻塞。调用方据此决定要不要做 RGA 缩放 + 推理 ——
 *          这个判断放在这里而不是 feed 内部，是为了省掉
 *          不必要的那次 RGA（1080p -> 640x640 也要 <1ms）。
 */
int32_t npu_detector_is_armed(const npu_detector_t *pst_npu);

/**
 * @brief   开关"常开"模式（忽略 motion 触发，每帧都推理）
 * @param   pst_npu  句柄
 * @param   s32_on   非 0 = 常开
 * @return  0 成功，-1 句柄为 NULL
 *
 * @note    ★ 这是【调试/评估开关】，不是生产配置。
 *
 *          存在的理由：接入一个新模型时，第一步必然是"裸测" ——
 *          不掺入 motion 的漏检/误检，单独确认模型在这台机器、
 *          这个光照下能不能检出人。而两级架构里 NPU 平时是睡着的，
 *          没有这个开关就必须先"手动在镜头前动一下"才能触发一次，
 *          无法连续观察。
 *
 *          ★ 常态下请保持关闭：常开会让 NPU 占用从 ~10%（5fps 下
 *          每 6 帧跑 1 帧）升到满负荷，也失去了两级架构的意义。
 *          实测 640x640 单帧 22.8ms，常开时 NPU load 约 81%。
 */
int32_t npu_detector_set_always(npu_detector_t *pst_npu, int32_t s32_on);

/**
 * @brief   送入一帧 RGB 图像并检测
 * @param   pst_npu   句柄
 * @param   pu8_rgb   RGB888 紧凑数据（无 padding），R,G,B 顺序
 * @param   u32_w     图像宽，须等于创建时的 u32_in_w
 * @param   u32_h     图像高，须等于创建时的 u32_in_h
 * @param   u64_pts_us 时间戳（微秒）
 * @return  0: 成功（含"未 armed 已跳过"）; -1: 参数错误; -2: 推理失败
 * @note    ★ 非阻塞，但耗时约 20~25ms（NPU 同步推理）。
 *          ★ 只在 armed 期间真正推理；未 armed 时直接返回 0，
 *            且不计入 u64_frames。
 *          ★ 【非线程安全】：内部有 RKNN 上下文与状态机，
 *            只允许单线程调用（典型是 NPU 线程）。
 */
int32_t npu_detector_feed(npu_detector_t *pst_npu, const uint8_t *pu8_rgb,
                          uint32_t u32_w, uint32_t u32_h,
                          uint64_t u64_pts_us);

/* ================================================================
 * 5. 配置与观测
 * ================================================================ */

/**
 * @brief   绑定人类存在状态翻转回调
 * @param   fn_cb  回调，NULL 表示解绑
 * @param   p_ctx  回传给 fn_cb 的上下文
 * @return  0: 成功; -1: 参数错误
 */
int32_t npu_detector_set_event_cb(npu_detector_t *pst_npu,
                                  npu_event_fn fn_cb, void *p_ctx);

/**
 * @brief   设置判定阈值
 * @param   f32_conf   置信度阈值（0~1）；<=0 表示不改
 * @param   f32_iou    NMS IoU 阈值（0~1）；<=0 表示不改
 * @return  0: 成功; -1: 参数错误
 */
int32_t npu_detector_set_threshold(npu_detector_t *pst_npu,
                                   float f32_conf, float f32_iou);

/**
 * @brief   设置时序参数
 * @param   s32_armed_frames  触发后持续检测多少帧；<=0 表示不改
 * @param   s32_need_frames   连续多少帧检出才算"有目标"；<=0 表示不改
 * @param   s32_idle_frames   连续多少帧检不出才算"无目标"；<=0 表示不改
 * @return  0: 成功; -1: 参数错误
 */
int32_t npu_detector_set_timing(npu_detector_t *pst_npu,
                                int32_t s32_armed_frames,
                                int32_t s32_need_frames,
                                int32_t s32_idle_frames);

/**
 * @brief   取最近一帧的检测结果
 * @param   pst_npu     句柄
 * @param   pst_result  输出，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。结果会一直被 last-frame 覆盖，
 *          所以要在 feed 之后立刻取。
 */
int32_t npu_detector_get_result(const npu_detector_t *pst_npu,
                                npu_result_t *pst_result);

/**
 * @brief   读统计
 * @param   pst_npu  句柄
 * @param   pst_out  输出，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞，不重置计数器。u64_infer_us / u64_frames 可算出
 *          平均推理耗时，用于现场判断 NPU 是否降频。
 */
int32_t npu_detector_get_stats(const npu_detector_t *pst_npu,
                               npu_stats_t *pst_out);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NPU_DETECTOR_H_ */
