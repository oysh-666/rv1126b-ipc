/**
 * @file    media_pipeline.h
 * @brief   媒体链路：采集 → 帧池 → 编码 → 码流队列 → RTSP 推流
 * @author  oysh
 * @date    2026-09-18
 *
 * 数据流：
 *
 *   采集线程 ─push─> 帧池 ─wait─> 编码线程 ─sink─> 码流队列
 *                                                     │
 *                                          RTSP 服务端（每客户端拉取）
 *
 * 本模块的职责边界：
 *   ✔ 拥有上述五个模块实例，并负责它们之间的接线与生命周期顺序
 *   ✔ 拥有编码线程（帧池的消费者）
 *   ✘ 不做参数解析（media_config 的事）
 *   ✘ 不做进程控制（main.c 的事）
 *
 * ★ 为什么要有这一层，而不是让 main.c 直接操作五个模块：
 *   "创建顺序"本身就是关键知识 —— 编码器必须等采集协商完格式才知道
 *   输入缓冲的真实行距（ver_stride），顺序错了画面就重影加绿条。
 *   把顺序锁在本模块内部，main.c 就不可能写错。
 */

#ifndef MEDIA_PIPELINE_H_
#define MEDIA_PIPELINE_H_

#include "src/media/media_config.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 * 1. 类型定义
 * ================================================================ */

/** 链路句柄（不透明，完整定义在 media_pipeline.c）*/
typedef struct media_pipeline_t media_pipeline_t;

/**
 * @brief   链路运行统计（由 media_pipeline_get_stats 回填）
 * @note    各字段是运行至今的累计值，不是瞬时值 ——
 *          想看速率请自行做两次采样的差分。
 */
typedef struct
{
    /* ---- 采集 ---- */
    uint64_t u64_capture_frames;        /**< 成功出帧数 */
    uint64_t u64_capture_errors;        /**< 出帧错误次数 */
    uint64_t u64_capture_pool_full;     /**< 帧池满导致的丢帧数（背压指示）*/
    uint64_t u64_capture_bytes;         /**< 累计采集字节数 */
    int32_t  s32_capture_available;     /**< ★ 驱动可用空缓冲数（瞬时）*/
    uint32_t u32_capture_buffers;       /**< 驱动缓冲总数 */

    /* ---- 帧池 ---- */
    uint64_t u64_pool_pushed;           /**< 投入帧池的帧数 */
    uint64_t u64_pool_recycled;         /**< 完整归还的帧数（应等于 pushed）*/
    uint32_t u32_pool_in_flight;        /**< 当前在飞行中的帧数 */
    uint32_t u32_pool_free;             /**< ★ 池内空闲槽位数（瞬时）*/
    uint32_t u32_pool_ready;            /**< ★ 就绪队列深度（瞬时）*/
    uint64_t u64_pool_push_full;        /**< ★ 池满丢弃次数（背压累积）*/

    /* ---- 编码（主通道）---- */
    uint64_t u64_encode_in_frames;      /**< 送入编码器的帧数 */
    uint64_t u64_encode_out_frames;     /**< 编码输出的码流帧数 */
    uint64_t u64_encode_out_bytes;      /**< 累计码流字节数 */
    uint64_t u64_encode_key_frames;     /**< 关键帧数 */
    uint64_t u64_encode_failures;       /**< 编码失败次数 */
    uint64_t u64_encode_import_fail;    /**< dma-buf import 失败次数 */

    /* ---- 编码（子通道，WebRTC 专用）----
     * ★★ 为什么分开统计：这是"网络拥塞与录像质量隔离"的【观测依据】。
     *   若两路混在一起，就无法证明"GCC 改码率没有影响主路"。
     *   排查时应看：子路 bps 在变，而主路 out_bytes 速率不变。*/
    int32_t  s32_sub_active;            /**< 1 = 子通道已启用 */
    uint32_t u32_sub_bps;               /**< 子通道当前码率（bps）*/
    uint64_t u64_sub_out_frames;        /**< 子通道输出帧数 */
    uint64_t u64_sub_out_bytes;         /**< 子通道输出字节数 */
    uint64_t u64_sub_encode_failures;   /**< 子通道编码失败次数 */

    /* ---- 码流队列 ---- */
    uint32_t u32_queue_ready;           /**< 当前待消费帧数 */
    uint64_t u64_queue_pushed;          /**< 累计入队帧数 */
    uint64_t u64_queue_dropped;         /**< 入队时被丢弃的帧数 */
    uint64_t u64_queue_overwritten;     /**< 被覆盖的旧帧数 */

    /* ---- RTSP ---- */
    uint32_t u32_rtsp_clients;          /**< 当前连接数 */
    uint32_t u32_rtsp_playing;          /**< 正在推流的客户端数 */
    uint64_t u64_rtsp_frames_sent;      /**< 累计推流帧数（多客户端求和）*/
    uint64_t u64_rtsp_bytes_sent;       /**< 累计推流字节数 */
    uint64_t u64_rtsp_send_errors;      /**< 发送失败次数 */

    /* ---- 录像 ---- */
    uint64_t u64_record_frames;         /**< 已写入 MP4 的帧数 */
    uint64_t u64_record_errors;         /**< 写文件失败次数（SD 卡问题）*/
    int32_t  s32_record_active;         /**< 1 = 正在录; 0 = 关或失败 */

    /* ---- 移动侦测 ---- */
    uint64_t u64_motion_frames;         /**< 已处理的侦测帧数 */
    uint64_t u64_motion_triggers;       /**< 0->1 触发次数 */
    int32_t  s32_motion_state;          /**< 当前状态 0 = 静止 / 1 = 有移动 */
    uint32_t u32_motion_ratio_bp;       /**< 最近一帧移动占比（万分比）*/

    /* ---- 事件录像 ---- */
    uint64_t u64_event_frames;          /**< 事件录像线程消费的码流帧数 */
    uint64_t u64_event_pre_roll;        /**< 累计倒出的预录帧数 */
    uint64_t u64_event_events;          /**< 累计完成的事件数 */
    int32_t  s32_event_recording;       /**< 1 = 正在录事件 */
} media_pipeline_stats_t;

/* ================================================================
 * 2. 生命周期
 * ================================================================ */

/**
 * @brief   创建链路：申请全部资源并接线（★ 不含 AIQ、不含启动）
 * @param   pst_config  配置，不可为 NULL
 * @return  成功: 句柄（须由 media_pipeline_destroy 释放）; 失败: NULL
 * @note    阻塞数百毫秒。失败时内部已回滚，调用方无需清理。
 *          ★ 内部会碰采集设备（预协商一次格式），但不开始出帧 ——
 *            这是为了拿到真实的 ver_stride 好创建编码器。
 *          ★ 完成后链路处于"已接线但静止"状态，等 start 驱动。
 */
media_pipeline_t *media_pipeline_create(const media_config_t *pst_config);

/**
 * @brief   启动链路：起 3A → 起编码线程 → 开采集 → 起 RTSP 监听
 * @param   pst_pipeline  链路，不可为 NULL
 * @return  0:  成功（已在推流，等客户端连入）
 *          -1:  参数错误
 *          -2:  3A 启动失败（画面会偏暗，但链路仍可用）
 *          -3:  编码线程创建失败
 *          -4:  采集开流失败
 *          -5:  RTSP 启动失败
 * @note    阻塞约 1 秒（3A 要加载 IQ 文件并收敛）。
 *          ★ 顺序不可换：3A 必须在采集 STREAMON 之前就绪，
 *            否则前若干帧是 sensor 的最小曝光，编码出来是黑的。
 */
int32_t media_pipeline_start(media_pipeline_t *pst_pipeline);

/**
 * @brief   停止链路：停采集 → 停编码线程 → 停 3A → 停 RTSP
 * @param   pst_pipeline  链路，可为 NULL（此时直接返回）
 * @return  0: 成功; -1: 参数错误
 * @note    阻塞（要 join 线程）。幂等：未启动或已停止时调用无副作用。
 */
int32_t media_pipeline_stop(media_pipeline_t *pst_pipeline);

/**
 * @brief   销毁链路并释放全部资源
 * @param   pst_pipeline  链路，可为 NULL（此时直接返回）
 * @note    ★ 前置条件：已 stop（未 stop 时内部会先 stop）。
 *          ★ 释放所有权：本函数返回后 pst_pipeline 即失效。
 */
void media_pipeline_destroy(media_pipeline_t *pst_pipeline);

/* ================================================================
 * 3. 运行观测
 * ================================================================ */

    /* ---- 运行期改码率（仅供 WebRTC 的 GCC 调用）---- */

/**
 * @brief   请求修改【子编码通道】的码率（线程安全）
 * @param   pst_pipeline  链路，不可为 NULL
 * @param   u32_bps       目标码率（bps）
 * @return  0:  已接受（下一帧之间生效）
 *          -1:  参数错误
 *          -2:  子通道未启用（本函数无副作用）
 *          -3:  低于配置的下限，已拒绝
 * @note    ★★ 本函数【只影响子通道】，绝不动主通道 ——
 *            这正是"网络拥塞不影响录像质量"的实现点。
 *            主通道的码率是产品契约的一部分（录像画质），
 *            不应成为可被外部调用的量，所以这里没有提供入口。
 *
 *          ★ 非阻塞：只置标志位，真正的 set_bps 由子通道编码线程
 *            在两帧之间执行（因为它会重建码率控制状态，是重操作 ——
 *            在收包线程里做会阻塞 TWCC 反馈，反过来加剧拥塞）。
 *          ★ 实际生效值可用 media_pipeline_get_stats 的
 *            u32_sub_bps 观测（用于验证隔离效果）。
 */
int32_t media_pipeline_set_sub_bps(media_pipeline_t *pst_pipeline,
                                   uint32_t u32_bps);

/**
 * @brief   子通道码率自动扫描（诊断用，验证隔离是否生效）
 * @param   pst_pipeline  链路，不可为 NULL
 * @param   u32_period_s  每个台阶持续秒数，0 = 停止扫描
 * @return  0: 已启动; -1: 参数错误; -2: 子通道未启用
 * @note    ★★ 用途：现场快速自证「网络拥塞不会影响录像画质」。
 *            启动后子通道码率会在标称值的 100% → 15% → 100% 之间
 *            循环，而主通道保持不变。看日志里
 *            `aux-sub:` 行的 main out 增速是否恒定即可判定。
 *
 *          ★ 为什么把它做进产品而不是只在测试程序里：
 *            这个能力在【现场排障】时同样需要 —— 客户报"网络卡时
 *            录像也变糊"，现场无法复现拥塞，用本函数强制抖动码率
 *            就能立刻区分「隔离失效」与「客户误判」。
 *            代价只是一个秒级定时检查，运行时开销可忽略。
 *
 *          ★ 只影响子通道；主通道码率在任何情况下都不被本函数触碰。
 */
int32_t media_pipeline_start_bps_sweep(media_pipeline_t *pst_pipeline,
                                       uint32_t u32_period_s);

/**
 * @brief   读取链路统计
 * @param   pst_pipeline  链路，不可为 NULL
 * @param   pst_out_stats 输出，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞、无锁竞争（各模块内部用原子量）。
 */
int32_t media_pipeline_get_stats(const media_pipeline_t *pst_pipeline,
                                 media_pipeline_stats_t *pst_out_stats);

/**
 * @brief   把统计按固定格式打到日志
 * @param   pst_pipeline  链路，不可为 NULL
 * @note    只打关键几项：真出问题时才有用的量。
 *          ★ 交付生产前把调用点删掉或降频 —— 每 5 秒写一次日志
 *            在只有 2MB 日志轮转的板子上会缩短历史留存时间。
 */
void media_pipeline_log_stats(const media_pipeline_t *pst_pipeline);

#ifdef __cplusplus
}
#endif

#endif /* MEDIA_PIPELINE_H_ */
