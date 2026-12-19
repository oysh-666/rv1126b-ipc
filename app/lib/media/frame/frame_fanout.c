/**
 * @file    frame_fanout.c
 * @brief   帧分发器：把一路 NV12 帧分发给多路独立消费者
 * @author  oysh
 * @date    2026-09-18
 *
 * 设计说明见 frame_fanout.h。本文件里额外强调两处最容易写错的地方：
 *
 * ① 锁顺序（会死锁）
 *    ═══════════════════════════════════════════════════════════════
 *    消费者的释放路径是：
 *        frame_pool_release → 池锁 → 回收回调 → 本模块的锁
 *    所以生产者【绝不能】持本模块的锁去调 frame_pool_push
 *    （那是 本模块锁 → 池锁，与上面的方向相反 → 死锁）。
 *    正确做法：持锁只做"计数决策"，解锁后再逐路 push。
 *
 * ② 引用计数的配对（会漏缓冲）
 *    ═══════════════════════════════════════════════════════════════
 *    一个上游 token 被投递到 N 路后，需要收到 N 次"归还"才交还上游：
 *      - push 成功的那路 → 等它的消费者 release
 *      - push 失败的那路 → 当场补一次归还（本模块职责）
 *    漏掉任一方，该 token 就永远归不了零，驱动侧缓冲会被永久占住，
 *    表现为「跑一阵之后彻底不再出帧」。
 */

#define _GNU_SOURCE

#include "lib/media/frame/frame_fanout.h"
#include "lib/log/cam_log.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================
 * 1. 内部结构
 * ================================================================ */

/* 前置声明：fanout_sink_t 里要回指它 */
struct frame_fanout_t;

/**
 * @brief 单路消费者
 * @note  ★ 必须放在帧池的回收回调上下文里传出去（p_ctx = 本结构地址），
 *          所以它必须在分发器的生命周期内【地址稳定】——
 *          因此是分发器里的数组成员，而非按需 malloc 的链表节点。
 */
typedef struct
{
    frame_pool_t *pst_pool;         /**< 该路独立的帧池 */
    char          str_name[FRAME_FANOUT_NAME_MAX];

    /* 只由生产者线程写，故不加锁 */
    uint64_t      u64_delivered;
    uint64_t      u64_dropped;

    struct frame_fanout_t *pst_owner;   /**< 回指分发器，供回收回调使用 */
} fanout_sink_t;

struct frame_fanout_t
{
    fanout_sink_t   ast_sink[FRAME_FANOUT_SINK_MAX];
    uint32_t        u32_sink_count;

    /**
     * 每个上游令牌当前还有几路持有（归零即交还上游）。
     * ★ 长度由 create 时传入的令牌数决定 —— 它是上游的属性，
     *   不是写死的常量（那样会把"令牌是小整数索引"这个
     *   V4L2 专属假设泄漏到本模块）。
     */
    uint32_t       *pu32_outstanding;
    uint32_t        u32_token_slots;

    frame_recycle_cb fn_recycle;
    void            *p_recycle_ctx;

    pthread_mutex_t  st_lock;

    frame_fanout_stats_t st_stats;
};

/* ================================================================
 * 2. 归还路径
 * ================================================================ */

/**
 * @brief   一路消费者归还了一个引用；归零则交还上游
 * @param   pst_fanout  分发器
 * @param   u32_token   上游令牌
 * @note    ★ 可能在【任意消费者线程】上下文执行。
 *          ★ 上游回调在锁外调用 —— 与 frame_pool 同理：
 *            持锁调回调时只要回调碰了本模块（哪怕读统计）就死锁。
 */
static void fanout_reference_done(frame_fanout_t *pst_fanout, uint32_t u32_token)
{
    frame_recycle_cb fn_cb = NULL;
    void            *p_ctx = NULL;
    int32_t          s32_all_done = 0;

    (void)pthread_mutex_lock(&pst_fanout->st_lock);

    if (0u == pst_fanout->pu32_outstanding[u32_token])
    {
        /* ★ 说明归还次数多于投递次数（双重归还）。
         *   不能让它下溢成 0xFFFFFFFF —— 那之后每帧都会"看似归零"，
         *   回调被反复触发，驱动侧缓冲被重复归还而乱套。*/
        (void)pthread_mutex_unlock(&pst_fanout->st_lock);

        CAM_LOG("WARNING: double release on token=%u", u32_token);

        return;
    }

    pst_fanout->pu32_outstanding[u32_token]--;

    if (0u == pst_fanout->pu32_outstanding[u32_token])
    {
        fn_cb  = pst_fanout->fn_recycle;
        p_ctx  = pst_fanout->p_recycle_ctx;
        s32_all_done = 1;

        pst_fanout->st_stats.u64_recycled++;
    }

    (void)pthread_mutex_unlock(&pst_fanout->st_lock);

    /* 锁外回调：把上游缓冲交还（V4L2 场景下即可再次排队）*/
    if ((0 != s32_all_done) && (NULL != fn_cb))
    {
        fn_cb(u32_token, p_ctx);
    }

    return;
}

/**
 * @brief   帧池的回收回调（每路池各绑一次，p_ctx 指向该路的 fanout_sink_t）
 * @note    ★ 在【最后释放该帧的消费者线程】上下文执行。
 *          ★ 实现必须极短：本函数会取分发器锁，而生产者也会取它，
 *            故这里绝对不做任何耗时操作，也不调用其它 frame_pool_*。
 */
static void on_sink_frame_recycled(uint32_t u32_token, void *p_context)
{
    fanout_sink_t *pst_sink = (fanout_sink_t *)p_context;

    fanout_reference_done(pst_sink->pst_owner, u32_token);

    return;
}

/* ================================================================
 * 3. 生命周期
 * ================================================================ */

/**
 * @brief   创建分发器
 * @param   u32_token_slots  上游令牌的取值范围（即上游缓冲数），须 > 0 且
 *                           不超过 FRAME_FANOUT_TOKEN_SLOTS_MAX
 * @return  成功: 句柄（须由 frame_fanout_destroy 释放）; 失败: NULL
 * @note    非阻塞。创建时还没有任何一路，用 frame_fanout_add_sink 添加。
 *          ★ 为什么需要这个参数：本模块要按令牌记"还有几路持有"，
 *            那就必须知道令牌的取值范围。它是【上游的属性】（V4L2
 *            场景下即设备申请了多少个缓冲），不该由本模块猜一个常量 ——
 *            猜小了会拦掉未来更大的缓冲数，猜大了是死内存，且写死的
 *            常量会把"令牌是小整数"这个 V4L2 专属假设泄漏到通用层。
 *          ★ 变更上游缓冲数需要重建分发器（运行期不变）。
 */
frame_fanout_t *frame_fanout_create(uint32_t u32_token_slots)
{
    frame_fanout_t *pst_fanout;

    if ((0u == u32_token_slots) ||
        (u32_token_slots > FRAME_FANOUT_TOKEN_SLOTS_MAX))
    {
        CAM_LOG("invalid token_slots=%u (allowed 1~%u)", u32_token_slots,
                FRAME_FANOUT_TOKEN_SLOTS_MAX);
        return NULL;
    }

    pst_fanout = (frame_fanout_t *)calloc(1u, sizeof(*pst_fanout));
    if (NULL == pst_fanout)
    {
        CAM_LOG("calloc failed for frame fanout");
        return NULL;
    }

    /* ★ 按上游声明的令牌数分配引用计数表。
     *   它是本模块唯一与"上游有多少缓冲"相关的状态，
     *   所以由调用方显式告知，而不是猜一个常量。*/
    pst_fanout->pu32_outstanding = (uint32_t *)calloc(
        (size_t)u32_token_slots, sizeof(uint32_t));
    if (NULL == pst_fanout->pu32_outstanding)
    {
        CAM_LOG("calloc failed for %u token slots", u32_token_slots);
        free(pst_fanout);
        return NULL;
    }

    pst_fanout->u32_token_slots = u32_token_slots;

    (void)pthread_mutex_init(&pst_fanout->st_lock, NULL);

    return pst_fanout;
}

/**
 * @brief   添加一路消费者（内部会建一个独立帧池）
 * @param   pst_fanout  分发器，不可为 NULL
 * @param   pst_config  该路配置，不可为 NULL
 * @return  >=0: 该路的索引（后续用 frame_fanout_get_pool 取池）
 *          -1:  参数错误
 *          -2:  路数已达 FRAME_FANOUT_SINK_MAX
 *          -3:  帧池创建失败
 * @note    ★ 必须在【第一次 push 之前】全部添加完毕。中途加路会让
 *            已经投递的帧没有对应的池，token 引用计数错乱。
 *          ★ 本函数会把该路的帧池回收回调绑到分发器，调用方不要再
 *            自行 set_recycle_cb（会被这里覆盖）。
 *          ★ u32_pool_slots 同时决定"该路能看多少历史帧"与"该路最多
 *            能占住几个上游缓冲"，取值权衡见 frame_fanout.h。
 */
int32_t frame_fanout_add_sink(frame_fanout_t *pst_fanout,
                              const frame_fanout_sink_config_t *pst_config)
{
    fanout_sink_t *pst_sink;
    uint32_t       u32_index;

    if ((NULL == pst_fanout) || (NULL == pst_config))
    {
        CAM_LOG("invalid params: fanout=%p, config=%p",
                (void *)pst_fanout, (const void *)pst_config);
        return -1;
    }

    (void)pthread_mutex_lock(&pst_fanout->st_lock);

    if (pst_fanout->u32_sink_count >= FRAME_FANOUT_SINK_MAX)
    {
        (void)pthread_mutex_unlock(&pst_fanout->st_lock);
        CAM_LOG("too many sinks (max=%u)", FRAME_FANOUT_SINK_MAX);
        return -2;
    }

    if (0u == pst_config->u32_pool_slots)
    {
        (void)pthread_mutex_unlock(&pst_fanout->st_lock);
        CAM_LOG("sink '%s': pool_slots must be > 0", pst_config->str_name);
        return -1;
    }

    u32_index = pst_fanout->u32_sink_count;
    pst_sink  = &pst_fanout->ast_sink[u32_index];

    (void)snprintf(pst_sink->str_name, sizeof(pst_sink->str_name), "%s",
                   ('\0' != pst_config->str_name[0])
                   ? pst_config->str_name : "sink");

    pst_sink->u64_delivered    = 0u;
    pst_sink->u64_dropped      = 0u;
    pst_sink->pst_owner        = pst_fanout;

    pst_sink->pst_pool = frame_pool_create(pst_config->u32_pool_slots);
    if (NULL == pst_sink->pst_pool)
    {
        (void)pthread_mutex_unlock(&pst_fanout->st_lock);
        CAM_LOG("sink '%s': frame_pool_create(%u) failed",
                pst_sink->str_name, pst_config->u32_pool_slots);
        return -3;
    }

    /* ★ 该路的回收回调绑到本模块：消费者归还时才知道"还有几路没还"。
     *   调用方不要再自行 set_recycle_cb（会被这里覆盖）。 */
    if (0 != frame_pool_set_recycle_cb(pst_sink->pst_pool,
                                       on_sink_frame_recycled, pst_sink))
    {
        (void)pthread_mutex_unlock(&pst_fanout->st_lock);
        CAM_LOG("sink '%s': set_recycle_cb failed", pst_sink->str_name);
        frame_pool_destroy(pst_sink->pst_pool);
        pst_sink->pst_pool = NULL;
        return -3;
    }

    pst_fanout->u32_sink_count++;
    pst_fanout->st_stats.u32_sink_count = pst_fanout->u32_sink_count;

    (void)pthread_mutex_unlock(&pst_fanout->st_lock);

    CAM_LOG("sink[%u] '%s' added: pool=%u slots",
            u32_index, pst_sink->str_name, pst_config->u32_pool_slots);

    return (int32_t)u32_index;
}

/**
 * @brief   取某一路的帧池（消费者拿它去 frame_pool_wait）
 * @param   pst_fanout     分发器，不可为 NULL
 * @param   u32_sink_index 路索引，来自 add_sink 的返回值
 * @return  帧池指针；索引非法返回 NULL
 * @note    非阻塞。★ 返回的池归分发器所有，调用方【不要】销毁它。
 *          ★ 路数与索引在 add_sink 之后不再变化，故这里无需持锁。
 */
frame_pool_t *frame_fanout_get_pool(const frame_fanout_t *pst_fanout,
                                    uint32_t u32_sink_index)
{
    if (NULL == pst_fanout)
    {
        return NULL;
    }

    if (u32_sink_index >= pst_fanout->u32_sink_count)
    {
        CAM_LOG("bad sink index %u (count=%u)", u32_sink_index,
                pst_fanout->u32_sink_count);
        return NULL;
    }

    /* 索引在运行期不变，故无需持锁 */
    return pst_fanout->ast_sink[u32_sink_index].pst_pool;
}

/**
 * @brief   取路数
 * @param   pst_fanout  分发器，可为 NULL（此时返回 0）
 * @return  已添加的路数
 * @note    非阻塞。路数在 add_sink 之后不再变化，故无需持锁。
 */
uint32_t frame_fanout_get_sink_count(const frame_fanout_t *pst_fanout)
{
    if (NULL == pst_fanout)
    {
        return 0u;
    }

    return pst_fanout->u32_sink_count;
}

/**
 * @brief   绑定上游回收回调（V4L2 场景下即 v4l2_capture_release 的包装）
 * @param   pst_fanout  分发器，不可为 NULL
 * @param   fn_cb       回收回调，不可为 NULL
 * @param   p_context   回传给 fn_cb 的上下文，可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    ★ 必须在【第一次 push 之前】调用，理由同 frame_pool：
 *            中途更换会让"旧回调已发出的帧"归还到错误的地方。
 *          ★ 本模块不接管 fn_cb / p_context 的生命周期，二者须比分发器
 *            活得久。
 */
int32_t frame_fanout_set_recycle_cb(frame_fanout_t *pst_fanout,
                                    frame_recycle_cb fn_cb, void *p_context)
{
    if ((NULL == pst_fanout) || (NULL == fn_cb))
    {
        CAM_LOG("invalid params: fanout=%p, cb=%p",
                (void *)pst_fanout, (const void *)fn_cb);
        return -1;
    }

    (void)pthread_mutex_lock(&pst_fanout->st_lock);
    pst_fanout->fn_recycle    = fn_cb;
    pst_fanout->p_recycle_ctx = p_context;
    (void)pthread_mutex_unlock(&pst_fanout->st_lock);

    return 0;
}

/**
 * @brief   销毁分发器（含其拥有的全部帧池）
 * @param   pst_fanout  分发器，可为 NULL（此时直接返回）
 * @note    ★ 前置条件：所有消费者线程已停止，且上游已停止 push。
 *          ★ 若销毁时仍有未归还的帧，会打日志 —— 那说明有消费者
 *            拿了帧没归还（上游缓冲泄漏）。不打日志的话，这类错误
 *            只表现为"重启后少了几帧的采集能力"，极难定位。
 */
void frame_fanout_destroy(frame_fanout_t *pst_fanout)
{
    uint32_t u32_index;
    uint32_t u32_leaked = 0u;

    if (NULL == pst_fanout)
    {
        return;
    }

    /* ★ 未归还的帧说明有消费者拿了帧没 release ——
     *   上游缓冲会因此泄漏。销毁前报出来，否则表现为
     *   "重启后少了几帧的采集能力"这种极难定位的现象。*/
    for (u32_index = 0u; u32_index < pst_fanout->u32_token_slots; u32_index++)
    {
        if (0u != pst_fanout->pu32_outstanding[u32_index])
        {
            u32_leaked++;
        }
    }

    if (0u != u32_leaked)
    {
        CAM_LOG("WARNING: destroying with %u token(s) still outstanding "
                "(frames not released by consumers)", u32_leaked);
    }

    for (u32_index = 0u; u32_index < pst_fanout->u32_sink_count; u32_index++)
    {
        if (NULL != pst_fanout->ast_sink[u32_index].pst_pool)
        {
            frame_pool_destroy(pst_fanout->ast_sink[u32_index].pst_pool);
            pst_fanout->ast_sink[u32_index].pst_pool = NULL;
        }
    }

    (void)pthread_mutex_destroy(&pst_fanout->st_lock);
    free(pst_fanout->pu32_outstanding);
    free(pst_fanout);

    return;
}

/* ================================================================
 * 4. 生产者
 * ================================================================ */

/**
 * @brief   把一帧分发给所有路（供采集 sink 调用）
 * @param   pst_fanout  分发器，不可为 NULL
 * @param   u32_token   上游回收令牌（V4L2 场景下是缓冲索引）
 * @param   pst_buf     帧描述，不可为 NULL（内容会被各池拷贝）
 * @param   u64_pts_us  时间戳（微秒）
 * @return  0:  已接管该帧（投给了各路，或当场归还了）
 *          -1:  参数错误，或令牌超出 create 时声明的范围
 * @note    ★ 非阻塞：某一路池满时该路丢帧，不影响其它路。
 *          ★ 契约只有一条：返回 0 时上游【什么都不用做】，等回收回调
 *            即可（回调保证恰好触发一次）。返回 -1 仅限令牌越界这种
 *            配置错，那时无法登记引用，上游需自行归还。
 *          ★ 在【采集线程】上下文执行，内部只有两次短临界区，不等待
 *            任何消费者。
 *          ★★ 为什么切成两阶段（持锁登记 → 解锁后逐路投递）：
 *            消费者的释放路径是 池锁 → 回收回调 → 本模块锁，
 *            若生产者在持本模块锁时去调 frame_pool_push，方向相反
 *            就会【死锁】。详见文件头的"锁顺序"说明。
 */
int32_t frame_fanout_push(frame_fanout_t *pst_fanout, uint32_t u32_token,
                          const frame_buf_t *pst_buf, uint64_t u64_pts_us)
{
    frame_recycle_cb fn_notify = NULL;
    void            *p_notify_ctx = NULL;
    uint32_t         u32_index;
    uint32_t         u32_accepted;
    int32_t          s32_notify_now = 0;

    if ((NULL == pst_fanout) || (NULL == pst_buf))
    {
        CAM_LOG("invalid params: fanout=%p, buf=%p",
                (void *)pst_fanout, (const void *)pst_buf);
        return -1;
    }

    if (u32_token >= pst_fanout->u32_token_slots)
    {
        /* 越界说明上游用了本分发器未声明的令牌 —— 这是配置错，
         * 无法登记引用，只能让上游自己归还（本函数不做任何改动）。*/
        CAM_LOG("token %u out of range (declared slots=%u)", u32_token,
                pst_fanout->u32_token_slots);
        return -1;
    }

    /* ---- 阶段一：持锁登记引用数 ----
     * ★ 只做计数，绝不在这里 push（见文件头的锁顺序说明）。*/
    (void)pthread_mutex_lock(&pst_fanout->st_lock);

    u32_accepted = pst_fanout->u32_sink_count;

    if (0u != pst_fanout->pu32_outstanding[u32_token])
    {
        /* 同一个令牌上一轮还没还完又来了。V4L2 不会这样
         * （未归还的缓冲不会被再次出队），所以这是上游的 bug。*/
        CAM_LOG("WARNING: token %u still outstanding (%u refs), "
                "upstream reused a buffer before it was returned",
                u32_token, pst_fanout->pu32_outstanding[u32_token]);
    }

    pst_fanout->st_stats.u64_pushed++;

    if (0u == u32_accepted)
    {
        /* ★ 没有消费者：【不登记引用】（登记了会让"归零"语义与
         *   "零引用"撞车，见下方 fanout_reference_done 的判断），
         *   而是当场通知上游归还。*/
        s32_notify_now = 1;
        fn_notify      = pst_fanout->fn_recycle;
        p_notify_ctx   = pst_fanout->p_recycle_ctx;

        pst_fanout->st_stats.u64_no_sink++;
        pst_fanout->st_stats.u64_recycled++;
    }
    else
    {
        pst_fanout->pu32_outstanding[u32_token] = u32_accepted;
    }

    (void)pthread_mutex_unlock(&pst_fanout->st_lock);

    if (0 != s32_notify_now)
    {
        /* 锁外回调 */
        if (NULL != fn_notify)
        {
            fn_notify(u32_token, p_notify_ctx);
        }

        return 0;
    }

    /* ---- 阶段二：锁外逐路投递 ----
     * ★ 失败的那一路必须【当场补一次归还】，否则该项引用永远归不了零。*/
    for (u32_index = 0u; u32_index < pst_fanout->u32_sink_count; u32_index++)
    {
        fanout_sink_t *pst_sink = &pst_fanout->ast_sink[u32_index];

        if (0 != frame_pool_push(pst_sink->pst_pool, u32_token,
                                 pst_buf, u64_pts_us))
        {
            /* 该路池满：它这一份没了，但其它路照常。
             * 计数上补回，否则上游缓冲会被这一路永久占住。*/
            pst_sink->u64_dropped++;
            fanout_reference_done(pst_fanout, u32_token);
            continue;
        }

        pst_sink->u64_delivered++;
    }

    return 0;
}

/* ================================================================
 * 5. 统计
 * ================================================================ */

/**
 * @brief   读取分发器统计
 * @param   pst_fanout  分发器，不可为 NULL
 * @param   pst_out     输出统计，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。只读，不重置。
 *          ★ 逐路 delivered / dropped 是排查"哪一路在丢帧"的直接依据；
 *            recycled 与 pushed 应当收敛（差值为仍在飞行中的帧数）。
 */
int32_t frame_fanout_get_stats(const frame_fanout_t *pst_fanout,
                               frame_fanout_stats_t *pst_out)
{
    frame_fanout_t *pst_self = (frame_fanout_t *)pst_fanout;
    uint32_t        u32_index;

    if ((NULL == pst_fanout) || (NULL == pst_out))
    {
        return -1;
    }

    (void)memset(pst_out, 0, sizeof(*pst_out));

    /* ★ 这里的 const 转换是刻意的：统计是只读语义，但保护它的
     *   仍是普通 mutex（不需要为只读场景引入 rwlock）。
     *   接口用 const 是为了向调用方表达"不会改你的分发器"。*/
    (void)pthread_mutex_lock(&pst_self->st_lock);

    pst_out->u64_pushed     = pst_self->st_stats.u64_pushed;
    pst_out->u64_no_sink    = pst_self->st_stats.u64_no_sink;
    pst_out->u64_recycled   = pst_self->st_stats.u64_recycled;
    pst_out->u32_sink_count = pst_self->u32_sink_count;

    for (u32_index = 0u; u32_index < pst_self->u32_sink_count; u32_index++)
    {
        pst_out->au64_sink_delivered[u32_index] =
            pst_self->ast_sink[u32_index].u64_delivered;
        pst_out->au64_sink_dropped[u32_index] =
            pst_self->ast_sink[u32_index].u64_dropped;
    }

    (void)pthread_mutex_unlock(&pst_self->st_lock);

    return 0;
}
