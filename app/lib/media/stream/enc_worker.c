/**
 * @file    enc_worker.c
 * @brief   编码工作单元实现（自 media_pipeline.c 抽出）
 * @author  oysh
 * @date    2026-10-06
 *
 * 本文件的内容原属 media_pipeline.c。搬迁时保持了语义不变，
 * 只把 pipeline 相关的耦合（直读 media_pipeline_t 字段）改成
 * 通过本模块自己的结构体访问。
 *
 * ★ 搬迁时特别保留的两处"历史结论"（它们是本模块最值钱的部分）：
 *   ① 为什么码率变更必须在【两帧之间】由编码线程应用
 *   ② 为什么 controllable == 0 是硬约束而不是建议
 *   两条都写在对应代码处，不是写在文件头。
 */

#define _GNU_SOURCE

#include "lib/media/stream/enc_worker.h"
#include "lib/log/cam_log.h"
#include "lib/media/stats/pipeline_stats.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ================================================================
 * 内部类型
 * ================================================================ */

struct enc_worker_t
{
    /* ---- 外部依赖（不持有所有权）---- */
    frame_pool_t    *pst_pool;
    video_encoder_t *pst_encoder;
    stream_queue_t  *pst_queue;

    /* ---- 线程 ---- */
    pthread_t   st_thread;
    atomic_int  s32_thread_live;
    atomic_int  s32_stop;               /**< 置 1 请求线程退出 */

    /* ---- 配置 ---- */
    char     str_name[ENC_WORKER_NAME_MAX];
    int32_t  s32_controllable;          /**< 是否允许运行期改码率 */
    uint32_t u32_bps_min;               /**< 码率下限；0 = 不限 */
    int32_t  s32_record_pipeline_stats; /**< 是否打 pipeline_stats 点 */

    /* ---- 码率状态 ---- */
    uint32_t    u32_bps;                /**< 当前【已生效】的码率 */
    atomic_int  s32_bps_dirty;          /**< 有新的码率请求待应用 */
    atomic_uint u32_pending_bps;        /**< 待应用的码率值 */

    /** 有未处理的 IDR 请求（对端 PLI/FIR 或首帧对齐）*/
    atomic_int  s32_idr_dirty;

    /* ---- 统计 ---- */
    atomic_ullong u64_encode_frames;
    atomic_ullong u64_encode_failures;
    atomic_ullong u64_wait_timeout;
    atomic_ullong u64_idr_applied;       /**< 实际插入的 IDR 次数 */
    atomic_ullong u64_last_pts_us;

    /* ---- 单帧编码耗时直方图 ----
     * ★ 只由编码线程写、由 log/get_stats 读。用普通变量而非原子：
     *   读侧有一定误差可接受（统计用途），换来的是零同步开销。
     *   ★ 若将来要多线程读，须改为原子或加锁。*/
    uint64_t au64_hist[ENC_WORKER_HIST_BUCKETS];
    uint64_t u64_hist_total_ns;
    uint64_t u64_hist_max_ns;
    uint64_t u64_hist_count;
};

/* ================================================================
 * 内部工具
 * ================================================================ */

/** 桶上界（毫秒）：0-5,5-10,10-15,15-20,20-25,25-30,30-40,40-50,50-70,70-100,100-200,>=200 */
static const uint32_t g_au32_bucket_ms[ENC_WORKER_HIST_BUCKETS] =
{
    5u, 10u, 15u, 20u, 25u, 30u, 40u, 50u, 70u, 100u, 200u, 0xFFFFFFFFu
};

const uint32_t *enc_worker_get_hist_buckets(void)
{
    return g_au32_bucket_ms;
}

static uint64_t enc_now_ns(void)
{
    struct timespec st_ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);

    return (uint64_t)st_ts.tv_sec * 1000000000ULL + (uint64_t)st_ts.tv_nsec;
}

/**
 * @brief   记一次单帧编码耗时
 * @note    ★ 为什么记直方图而非只记平均：
 *            平均会掩盖长尾。若 p99 达 60ms，即使平均只有 15ms，
 *            每秒仍会有若干帧明显超时，从而在帧池里造成周期性积压。
 *            按区间计数才能一眼看出长尾有多长。
 */
static void enc_hist_record(enc_worker_t *pst_worker, uint64_t u64_elapsed_ns)
{
    uint32_t u32_ms = (uint32_t)(u64_elapsed_ns / 1000000ULL);
    uint32_t u32_index;

    pst_worker->u64_hist_count++;
    pst_worker->u64_hist_total_ns += u64_elapsed_ns;
    if (u64_elapsed_ns > pst_worker->u64_hist_max_ns)
    {
        pst_worker->u64_hist_max_ns = u64_elapsed_ns;
    }

    for (u32_index = 0u; u32_index < ENC_WORKER_HIST_BUCKETS; u32_index++)
    {
        if (u32_ms < g_au32_bucket_ms[u32_index])
        {
            pst_worker->au64_hist[u32_index]++;
            return;
        }
    }
}

/* ================================================================
 * 编码器 → 队列的接线
 * ================================================================ */

/**
 * @brief   编码器输出回调：把码流推入本通道的队列
 * @param   p_context  stream_queue_t*（在 enc_worker_create 里绑定）
 * @note    ★ 本回调从 media_pipeline.c 搬来。放在这里而不是留在
 *            pipeline，是因为它【只做一件事】：把编码器输出转交队列。
 *            这件事与编排顺序无关，属于"编码通道自己的接线"。
 *
 *          ★ 为什么两个通道可以共用同一个函数：
 *            队列是从 p_context 传进来的，而 pipeline 给每个通道
 *            绑的是【各自的】队列 —— 这正是隔离的关键。
 *            若两路都写同一个队列，"独立编码"就只解决了一半问题：
 *            队列侧的互相覆盖依然存在。
 *
 *          ★ 返回值语义：0 = 已交给队列（队列自己处理背压）。
 *            队列 push 永不阻塞（队满时覆盖最旧未引用帧），
 *            所以这里不需要考虑重试。
 */
static int32_t on_encoder_stream(void *p_context,
                                 const video_stream_t *pst_stream)
{
    stream_queue_t *pst_queue = (stream_queue_t *)p_context;

    if ((NULL == pst_stream->pu8_data) || (0u == pst_stream->u32_size))
    {
        return 0;
    }

    (void)stream_queue_push(pst_queue, pst_stream->pu8_data,
                            pst_stream->u32_size, pst_stream->s32_is_key,
                            pst_stream->u64_pts_us);

    return 0;
}

/* ================================================================
 * 码率：请求侧（在调用方线程执行）
 * ================================================================ */

int32_t enc_worker_request_bps(enc_worker_t *pst_worker, uint32_t u32_bps)
{
    if ((NULL == pst_worker) || (0u == u32_bps))
    {
        return -1;
    }

    /* ★★ 硬约束：不可控通道（主通道）永远拒绝。
     *
     *   主通道的消费者是 RTSP + 常录 + 事件录像 ——
     *   它的码率是【产品契约的一部分】（录像画质），
     *   不该成为可被外部调用的量。
     *
     *   这里返回 -2 而不是静默忽略：调用方需要知道"我这个请求
     *   永远不会生效"，否则会一直等码率变化（GCC 就会这么等）。*/
    if (0 == pst_worker->s32_controllable)
    {
        return -2;
    }

    /* ★ 低于下限拒绝。
     *   理由：极低码率下画面会糊到无法辨认，那还不如让 WebRTC
     *   自己丢帧/降价 —— 至少用户还能看出"画面在动"。
     *   ★ 返回 -3 让调用方知道"值没被采纳"，而不是假装成功
     *     （那会让 GCC 以为已经降到目标了，于是一直等）。*/
    if ((0u != pst_worker->u32_bps_min) && (u32_bps < pst_worker->u32_bps_min))
    {
        return -3;
    }

    /* ★ 顺序很重要：先存值再置标志 —— 反过来会让线程读到旧值。*/
    atomic_store(&pst_worker->u32_pending_bps, u32_bps);
    atomic_store(&pst_worker->s32_bps_dirty, 1);

    return 0;
}

/* ================================================================
 * 关键帧：请求侧（在调用方线程执行）
 * ================================================================ */

int32_t enc_worker_request_idr(enc_worker_t *pst_worker)
{
    if (NULL == pst_worker)
    {
        return -1;
    }

    /* ★★ 与 request_bps 不同：**不检查 controllable**。
     *
     *   主通道（录像）也可以被要求插 IDR —— 那是无害的（只是多一个
     *   关键帧），而"不允许改码率"是为了保护录像画质不被网络状况
     *   牵着走，跟关键帧完全是两件事。
     *
     *   ⚠️ 但本项目的 WebRTC 走子通道，所以正常调用方传的是子通道。
     *     这里保留主通道能力，是为了将来 RTSP 客户端请求关键帧时能复用。
     *
     * ★ 只置标志：真正的 video_encoder_request_idr() 由编码线程在
     *   两帧之间调用 —— 那里才是安全的插入点（不会打断正在打包的帧，
     *   时间戳/序号不会错乱）。
     */
    atomic_store(&pst_worker->s32_idr_dirty, 1);

    return 0;
}

/**
 * @brief   应用待处理的 IDR 请求（只由编码线程调用）
 *
 * ★ 位置：紧跟在 enc_apply_pending_bps 之后、取帧之前 ——
 *   那是两帧之间的空隙，插 IDR 不会打断任何正在进行的打包。
 *   ⚠️ 反过来（取帧之后）会让 IDR 落到**下一帧**，
 *      白白多等一个帧间隔（33ms @30fps）。
 */
static void enc_apply_pending_idr(enc_worker_t *pst_worker)
{
    if (0 == atomic_exchange(&pst_worker->s32_idr_dirty, 0))
    {
        return;
    }

    if (0 == video_encoder_request_idr(pst_worker->pst_encoder))
    {
        /* ★ 不刷屏：弱网下可能每秒好几次，只记第一次和每 100 次。
         *   （正常只有对端丢包时才触发，本身不频繁，但节流失效时
         *     需要一条线索能看出“一直有人在要 IDR”。）*/
        uint64_t u64_n = atomic_fetch_add(&pst_worker->u64_idr_applied, 1u) + 1u;

        if ((1u == u64_n) || (0u == (u64_n % 100u)))
        {
            CAM_LOG("%s: IDR inserted on request (total %llu)",
                    pst_worker->str_name, (unsigned long long)u64_n);
        }
    }
    else
    {
        CAM_LOG_ERR("%s: !! video_encoder_request_idr failed", pst_worker->str_name);
    }
}

/**
 * @brief   应用待处理的码率请求（只由编码线程调用）
 * @note    ★ 必须由编码线程在两帧之间调用，理由见
 *            encode_thread_entry 里的说明。
 */
static void enc_apply_pending_bps(enc_worker_t *pst_worker)
{
    uint32_t u32_new_bps;

    if (0 != pst_worker->s32_controllable)
    {
        /* 常规路径 */
    }
    else
    {
        /* ★ 不可控通道：即使标志被误置也不应用。
         *   多一层防护是因为 request_bps 已经拦过一次 ——
         *   但标志位是公开可写的 atomic，任何代码都能置它。*/
        if (0 != atomic_exchange(&pst_worker->s32_bps_dirty, 0))
        {
            CAM_LOG("%s: bps request ignored (channel is not controllable)",
                    pst_worker->str_name);
        }
        return;
    }

    if (0 == atomic_exchange(&pst_worker->s32_bps_dirty, 0))
    {
        return;
    }

    u32_new_bps = atomic_load(&pst_worker->u32_pending_bps);

    if ((0u != pst_worker->u32_bps_min) &&
        (u32_new_bps < pst_worker->u32_bps_min))
    {
        /* 二次检查（request_bps 已查过一次）：
         * 下限可能在运行期被调整，所以应用侧也要拦。*/
        CAM_LOG("%s: reject bps %u (< min %u), keeping %u",
                pst_worker->str_name, u32_new_bps, pst_worker->u32_bps_min,
                pst_worker->u32_bps);
        return;
    }

    if (u32_new_bps == pst_worker->u32_bps)
    {
        return;
    }

    if (0 == video_encoder_set_bps(pst_worker->pst_encoder, u32_new_bps))
    {
        CAM_LOG("%s: bps %u -> %u kbps", pst_worker->str_name,
                pst_worker->u32_bps / 1024u, u32_new_bps / 1024u);
        pst_worker->u32_bps = u32_new_bps;
    }
    else
    {
        CAM_LOG("%s: set_bps(%u) failed", pst_worker->str_name, u32_new_bps);
    }
}

/* ================================================================
 * 编码线程
 * ================================================================ */

/**
 * @brief   编码线程主体：从帧池取帧 → 编码 → 推入队列
 * @param   p_argument  enc_worker_t 指针（**不**由线程 free）
 * @note    ★ 单线程消费：编码器内部有状态，只允许单线程编码。
 *          ★ 超时用 200ms 而非无限等待 —— 停止时无需额外唤醒机制，
 *            最坏 200ms 内线程自然醒来并看到 stop 标志退出。
 *          ★ 取帧的池是本通道专用池，不是全局池：
 *            这样另一路再慢也不会影响本路的取帧节奏。
 */
static void *encode_thread_entry(void *p_argument)
{
    enc_worker_t *pst_worker = (enc_worker_t *)p_argument;
    frame_t      *pst_frame;
    frame_buf_t   st_buffer;

    (void)pthread_setname_np(pthread_self(), pst_worker->str_name);

    CAM_LOG("%s: worker thread started (%ukbps%s)", pst_worker->str_name,
            pst_worker->u32_bps / 1024u,
            (0 != pst_worker->s32_controllable) ? ", bps-controllable" : "");

    while (0 == atomic_load(&pst_worker->s32_stop))
    {
        uint64_t u64_pts_us;

        /* ================================================================
         * ★★ 两帧之间应用码率变更
         *
         * 为什么在这里做（而不是在算码率的线程里直接调）：
         *   video_encoder_set_bps() 会重建码率控制状态、可能触发 IDR，
         *   是重操作。在收包线程里做会阻塞收包 → TWCC 反馈变慢 →
         *   BWE 反应变慢 → 反过来加剧拥塞（恶性循环）。
         *
         * 为什么在「取帧之前」：
         *   这是两帧之间的空隙，改码率不会打断正在进行的打包
         *   （时间戳/序号不会错乱）。
         * ================================================================ */
        enc_apply_pending_bps(pst_worker);
        enc_apply_pending_idr(pst_worker);

        pst_frame = frame_pool_wait(pst_worker->pst_pool, 200);
        if (NULL == pst_frame)
        {
            /* ★ 记下超时次数：若这里频繁超时，说明"取帧不及时"的
             *   根因是编码线程空转等帧，而不是编码本身慢。*/
            (void)atomic_fetch_add(&pst_worker->u64_wait_timeout, 1u);
            continue;
        }

        u64_pts_us = frame_get_pts_us(pst_frame);
        atomic_store(&pst_worker->u64_last_pts_us, u64_pts_us);

        /* ★ 延迟打点只由主通道记录（见 cfg 的说明）：
         *   两路都写同一组 stage 会把数据搅在一起，反而两路都不准。*/
        if (0 != pst_worker->s32_record_pipeline_stats)
        {
            pipeline_stats_record_since_pts(PSTAGE_CAP_TO_ENCODE,
                                            enc_now_ns(), u64_pts_us);
        }

        if (0 == frame_get_buf(pst_frame, &st_buffer))
        {
            uint64_t u64_t0 = enc_now_ns();
            uint64_t u64_t1;
            int32_t  s32_enc_ret;

            s32_enc_ret = video_encoder_encode(pst_worker->pst_encoder,
                                               &st_buffer, u64_pts_us);

            u64_t1 = enc_now_ns();
            enc_hist_record(pst_worker, u64_t1 - u64_t0);

            if (0 != pst_worker->s32_record_pipeline_stats)
            {
                /* ★ 环节二：编码本身（put_frame + get_packet）*/
                pipeline_stats_record(PSTAGE_ENCODE, u64_t1 - u64_t0);

                /* ★ 环节三：采集 → 编码完成入队 */
                pipeline_stats_record_since_pts(PSTAGE_CAP_TO_PUSH,
                                                u64_t1, u64_pts_us);
            }

            if (0 != s32_enc_ret)
            {
                (void)atomic_fetch_add(&pst_worker->u64_encode_failures, 1u);
            }
            else
            {
                (void)atomic_fetch_add(&pst_worker->u64_encode_frames, 1u);
            }
        }

        /* MPP 默认 block 模式：encode 返回即表示输入已被消费完，
         * 此处归还输入缓冲是安全的（否则采集层会等不到缓冲）。*/
        frame_pool_release(pst_worker->pst_pool, pst_frame);
    }

    CAM_LOG("%s: worker thread exiting (%llu frames, %llu failures)",
            pst_worker->str_name,
            (unsigned long long)atomic_load(&pst_worker->u64_encode_frames),
            (unsigned long long)atomic_load(&pst_worker->u64_encode_failures));

    return NULL;
}

/* ================================================================
 * 生命周期
 * ================================================================ */

enc_worker_t *enc_worker_create(const enc_worker_cfg_t *pst_cfg)
{
    enc_worker_t *pst_worker;

    if (NULL == pst_cfg)
    {
        CAM_LOG("invalid params: pst_cfg is NULL");
        return NULL;
    }

    if ((NULL == pst_cfg->pst_pool) || (NULL == pst_cfg->pst_encoder) ||
        (NULL == pst_cfg->pst_queue) || (NULL == pst_cfg->str_name) ||
        (0u == pst_cfg->u32_bps))
    {
        CAM_LOG("invalid cfg: pool=%p enc=%p queue=%p name=%p bps=%u",
                (void *)pst_cfg->pst_pool, (void *)pst_cfg->pst_encoder,
                (void *)pst_cfg->pst_queue, (const void *)pst_cfg->str_name,
                pst_cfg->u32_bps);
        return NULL;
    }

    pst_worker = (enc_worker_t *)calloc(1u, sizeof(*pst_worker));
    if (NULL == pst_worker)
    {
        CAM_LOG("calloc enc_worker failed");
        return NULL;
    }

    pst_worker->pst_pool    = pst_cfg->pst_pool;
    pst_worker->pst_encoder = pst_cfg->pst_encoder;
    pst_worker->pst_queue   = pst_cfg->pst_queue;

    /* ★ 名字必须拷贝：调用方可能传栈上缓冲或字面量以外的临时串，
     *   而它要活到线程退出（用于 pthread_setname_np 与日志）。*/
    (void)snprintf(pst_worker->str_name, sizeof(pst_worker->str_name), "%s",
                   pst_cfg->str_name);

    pst_worker->u32_bps                  = pst_cfg->u32_bps;
    pst_worker->s32_controllable         = pst_cfg->s32_controllable;
    pst_worker->u32_bps_min              = pst_cfg->u32_bps_min;
    pst_worker->s32_record_pipeline_stats = pst_cfg->s32_record_pipeline_stats;

    atomic_init(&pst_worker->s32_thread_live, 0);
    atomic_init(&pst_worker->s32_stop, 0);
    atomic_init(&pst_worker->s32_bps_dirty, 0);
    atomic_init(&pst_worker->u32_pending_bps, 0u);
    atomic_init(&pst_worker->s32_idr_dirty, 0);
    atomic_init(&pst_worker->u64_encode_frames, 0u);
    atomic_init(&pst_worker->u64_encode_failures, 0u);
    atomic_init(&pst_worker->u64_wait_timeout, 0u);
    atomic_init(&pst_worker->u64_idr_applied, 0u);
    atomic_init(&pst_worker->u64_last_pts_us, 0u);

    /* ★ 在这里完成"编码器 → 本通道队列"的接线。
     *
     *   放在 create 而不是让调用方自己调 set_sink，理由：
     *   本模块的核心契约就是"把编码结果送到我的队列"，
     *   若由调用方接线，就多了一种"忘了接"或"接错队列"的失败模式 ——
     *   而错误队列会导致两路互相覆盖，且现象隐蔽（画面正常但码率互串）。
     *   让本模块自己接，这个错误在类型层面就不存在。*/
    if (0 != video_encoder_set_sink(pst_worker->pst_encoder,
                                    on_encoder_stream,
                                    pst_worker->pst_queue))
    {
        CAM_LOG("%s: video_encoder_set_sink failed", pst_worker->str_name);
        free(pst_worker);
        return NULL;
    }

    CAM_LOG("%s: worker created (%ukbps, controllable=%d, bps_min=%u)",
            pst_worker->str_name, pst_worker->u32_bps / 1024u,
            pst_worker->s32_controllable, pst_worker->u32_bps_min);

    return pst_worker;
}

int32_t enc_worker_start(enc_worker_t *pst_worker)
{
    if (NULL == pst_worker)
    {
        return -1;
    }

    if (0 != atomic_load(&pst_worker->s32_thread_live))
    {
        return 0;       /* 幂等 */
    }

    atomic_store(&pst_worker->s32_stop, 0);

    /* ★ 参数直接传 pst_worker（不用堆分配临时结构体）：
     *   本函数不返回，直到 pthread_create 完成 —— 而 pst_worker
     *   的生命周期比线程长（由 destroy 保证），所以没有栈失效风险。
     *   ★ 对比：原实现传的是栈上 enc_thread_arg_t，所以必须堆分配。
     *     这里传的是调用方持有的长期对象，不适用那条约束。*/
    if (0 != pthread_create(&pst_worker->st_thread, NULL,
                            encode_thread_entry, pst_worker))
    {
        CAM_LOG("%s: pthread_create failed", pst_worker->str_name);
        return -2;
    }

    atomic_store(&pst_worker->s32_thread_live, 1);

    return 0;
}

int32_t enc_worker_stop(enc_worker_t *pst_worker)
{
    if (NULL == pst_worker)
    {
        return 0;
    }

    if (0 == atomic_load(&pst_worker->s32_thread_live))
    {
        return 0;       /* 幂等 */
    }

    atomic_store(&pst_worker->s32_stop, 1);

    /* ★ 最坏等一个取帧超时周期（200ms）—— 线程会在下一轮循环看到
     *   stop 标志并退出，无需额外的条件变量唤醒。*/
    (void)pthread_join(pst_worker->st_thread, NULL);

    atomic_store(&pst_worker->s32_thread_live, 0);

    return 0;
}

void enc_worker_destroy(enc_worker_t *pst_worker)
{
    if (NULL == pst_worker)
    {
        return;
    }

    /* ★ 未 stop 就先 stop：否则线程还在跑，free 之后它会踩空。
     *   这是"销毁即安全"的兜底，不依赖调用方守规矩。*/
    (void)enc_worker_stop(pst_worker);

    CAM_LOG("%s: worker destroyed (in=%llu out_fail=%llu wait_timeout=%llu)",
            pst_worker->str_name,
            (unsigned long long)atomic_load(&pst_worker->u64_encode_frames),
            (unsigned long long)atomic_load(&pst_worker->u64_encode_failures),
            (unsigned long long)atomic_load(&pst_worker->u64_wait_timeout));

    /* ★ 不销毁 pst_encoder / pst_pool / pst_queue —— 不属于本模块。*/
    free(pst_worker);
}

/* ================================================================
 * 观测
 * ================================================================ */

uint32_t enc_worker_get_bps(const enc_worker_t *pst_worker)
{
    if (NULL == pst_worker)
    {
        return 0u;
    }

    return pst_worker->u32_bps;
}

int32_t enc_worker_get_stats(const enc_worker_t *pst_worker,
                             enc_worker_stats_t *pst_out)
{
    uint32_t u32_i;

    if ((NULL == pst_worker) || (NULL == pst_out))
    {
        return -1;
    }

    (void)memset(pst_out, 0, sizeof(*pst_out));

    pst_out->u64_encode_frames =
        atomic_load(&pst_worker->u64_encode_frames);
    pst_out->u64_encode_failures =
        atomic_load(&pst_worker->u64_encode_failures);
    pst_out->u64_wait_timeout   = atomic_load(&pst_worker->u64_wait_timeout);
    pst_out->u32_bps            = pst_worker->u32_bps;
    pst_out->u64_last_pts_us    = atomic_load(&pst_worker->u64_last_pts_us);

    pst_out->u64_hist_count   = pst_worker->u64_hist_count;
    pst_out->u64_hist_total_ns = pst_worker->u64_hist_total_ns;
    pst_out->u64_hist_max_ns  = pst_worker->u64_hist_max_ns;

    for (u32_i = 0u; u32_i < ENC_WORKER_HIST_BUCKETS; u32_i++)
    {
        pst_out->au64_hist[u32_i] = pst_worker->au64_hist[u32_i];
    }

    return 0;
}

void enc_worker_log_stats(const enc_worker_t *pst_worker)
{
    char     str_hist[256];
    int32_t  s32_used = 0;
    uint32_t u32_index;
    uint32_t u32_low_ms = 0u;
    int32_t  b_truncated = 0;

    if (NULL == pst_worker)
    {
        return;
    }

    if (0u == pst_worker->u64_hist_count)
    {
        return;
    }

    str_hist[0] = '\0';

    for (u32_index = 0u; u32_index < ENC_WORKER_HIST_BUCKETS; u32_index++)
    {
        if (0u == pst_worker->au64_hist[u32_index])
        {
            continue;
        }

        s32_used += snprintf(&str_hist[s32_used],
                             sizeof(str_hist) - (size_t)s32_used,
                             "%u-%ums:%llu ", u32_low_ms,
                             g_au32_bucket_ms[u32_index],
                             (unsigned long long)pst_worker->au64_hist[u32_index]);
        if ((size_t)s32_used >= sizeof(str_hist))
        {
            b_truncated = 1;
            break;
        }

        u32_low_ms = g_au32_bucket_ms[u32_index];
    }

    /* ★ 截断要显式标出：否则看日志的人会以为"没有更长的耗时"，
     *   而实际只是没打印出来。*/
    if (0 != b_truncated)
    {
        (void)snprintf(&str_hist[sizeof(str_hist) - 8u], 8u, "...");
    }

    CAM_LOG("enc_cost[%s]: n=%llu avg=%.2fms max=%.2fms wait_timeout=%llu "
            "bps=%uk | %s",
            pst_worker->str_name,
            (unsigned long long)pst_worker->u64_hist_count,
            (double)pst_worker->u64_hist_total_ns /
                (double)pst_worker->u64_hist_count / 1e6,
            (double)pst_worker->u64_hist_max_ns / 1e6,
            (unsigned long long)atomic_load(&pst_worker->u64_wait_timeout),
            pst_worker->u32_bps / 1024u,
            str_hist);
}
