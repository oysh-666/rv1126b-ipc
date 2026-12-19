/**
 * @file    frame_pool.c
 * @brief   帧池实现：固定槽位 + 空闲链 + 就绪队列 + 引用计数
 * @author  oysh
 * @date    2026-09-14
 *
 * 内部结构：
 *
 *   ast_slot[]  定长槽位数组，容量在 create 时固定，运行期不分配内存
 *       │
 *       ├─ 空闲链（LIFO，u32_free_head）     —— push 从这里取槽位
 *       ├─ 就绪队列（FIFO，head/tail）        —— 已投递待消费
 *       └─ 在飞行中                          —— 已被消费者取走，等 release
 *
 *   一个槽位在同一时刻只会处于上述三种状态之一，故三者共用
 *   帧内的 u32_next 字段（空闲链与就绪队列不会同时用到同一个槽位）。
 *
 * 并发模型（一把锁 + 一个条件变量）：
 *   - st_lock  保护槽位状态、链表、统计
 *   - st_cond  仅用于 wait 等待就绪队列非空
 *   - 引用计数用 C11 原子变量（独立于锁）
 *
 * ★ 两条铁律（违反即死锁）：
 *   1. 回收回调【必须在锁外】调用。持锁调回调时，若回调会去碰池
 *      （哪怕只是 get_stats），立刻死锁。
 *   2. 回调里【不得】调用任何 frame_pool_* 接口 —— 见 frame_pool.h。
 */

#include "lib/media/frame/frame_pool.h"
#include "lib/log/cam_log.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ================================================================
 * 内部常量
 * ================================================================ */

/** 无效槽位号（空闲链尾、就绪队列尾均用它表示"无"）*/
#define FRAME_SLOT_NONE     (UINT32_MAX)

/** 日志用模块名 */
#define FRAME_POOL_TAG      "frame_pool"

/* ================================================================
 * 内部类型
 * ================================================================ */

/**
 * @brief   单个槽位（对外以不透明 frame_t 暴露）
 * @note    u32_next 是复用字段：空闲时作空闲链指针，就绪时作队列指针。
 *          两者不会同时生效，所以一个字段够用。
 */
struct frame_t
{
    frame_buf_t    st_buf;      /**< 帧描述（push 时整体拷贝进来）*/
    uint64_t       u64_pts_us;  /**< 时间戳（微秒），时钟域由提供者决定 */
    uint32_t       u32_token;   /**< 回收令牌，release 时原样回传 */
    uint32_t       u32_slot;    /**< 自身在池数组中的下标 */
    uint32_t       u32_next;    /**< 空闲链 / 就绪队列的链接字段 */
    atomic_uint    u32_refs;    /**< 引用计数：1=池持有或消费者持有，0=空闲 */
};

struct frame_pool_t
{
    frame_t            ast_slot[FRAME_POOL_CAPACITY_MAX];   /**< 槽位池 */
    uint32_t           u32_capacity;                        /**< 实际启用槽位数 */

    uint32_t           u32_free_head;                       /**< 空闲链头 */
    uint32_t           u32_free_cnt;                        /**< 空闲槽位数 */

    uint32_t           u32_ready_head;                      /**< 就绪队列头 */
    uint32_t           u32_ready_tail;                      /**< 就绪队列尾 */
    uint32_t           u32_ready_cnt;                       /**< 就绪帧数 */

    uint32_t           u32_in_flight;                       /**< 已投递未归还数 */

    pthread_mutex_t    st_lock;                             /**< 保护以上全部字段 */
    pthread_cond_t     st_cond;                             /**< wait 等待就绪队列 */

    frame_recycle_cb   fn_recycle;                          /**< 回收回调，NULL=未绑定 */
    void              *p_recycle_ctx;                       /**< 回调上下文 */

    frame_pool_stats_t st_stats;                            /**< 统计 */
};

/* ================================================================
 * 内部函数（调用者须持锁）
 * ================================================================ */

/**
 * @brief   把槽位放回空闲链
 * @param   pst_pool  帧池，不可为 NULL，且调用者须持 st_lock
 * @param   u32_slot  槽位号，须 < u32_capacity
 * @return  无
 * @note    阻塞（须持锁）。用 LIFO 而非 FIFO：空闲链的顺序无所谓，
 *          LIFO 少维护一个尾指针。
 */
static void pool_slot_free_push(frame_pool_t *pst_pool, uint32_t u32_slot)
{
    pst_pool->ast_slot[u32_slot].u32_next = pst_pool->u32_free_head;
    pst_pool->u32_free_head               = u32_slot;
    pst_pool->u32_free_cnt++;

    return;
}

/**
 * @brief   从空闲链取一个槽位
 * @param   pst_pool  帧池，不可为 NULL，且调用者须持 st_lock
 * @return  槽位号；空闲链为空时返回 FRAME_SLOT_NONE
 * @note    阻塞（须持锁）。
 */
static uint32_t pool_slot_free_pop(frame_pool_t *pst_pool)
{
    uint32_t u32_slot;

    u32_slot = pst_pool->u32_free_head;
    if (FRAME_SLOT_NONE == u32_slot)
    {
        return FRAME_SLOT_NONE;
    }

    pst_pool->u32_free_head               = pst_pool->ast_slot[u32_slot].u32_next;
    pst_pool->ast_slot[u32_slot].u32_next = FRAME_SLOT_NONE;
    pst_pool->u32_free_cnt--;

    return u32_slot;
}

/**
 * @brief   把槽位追加到就绪队列尾部
 * @param   pst_pool  帧池，不可为 NULL，且调用者须持 st_lock
 * @param   u32_slot  槽位号，须 < u32_capacity
 * @return  无
 * @note    阻塞（须持锁）。FIFO：消费者按投递顺序取帧。
 */
static void pool_ready_push(frame_pool_t *pst_pool, uint32_t u32_slot)
{
    pst_pool->ast_slot[u32_slot].u32_next = FRAME_SLOT_NONE;

    if (FRAME_SLOT_NONE == pst_pool->u32_ready_tail)
    {
        pst_pool->u32_ready_head = u32_slot;
    }
    else
    {
        pst_pool->ast_slot[pst_pool->u32_ready_tail].u32_next = u32_slot;
    }

    pst_pool->u32_ready_tail = u32_slot;
    pst_pool->u32_ready_cnt++;

    return;
}

/**
 * @brief   从就绪队列头部取一个槽位
 * @param   pst_pool  帧池，不可为 NULL，且调用者须持 st_lock
 * @return  槽位号；就绪队列为空时返回 FRAME_SLOT_NONE
 * @note    阻塞（须持锁）。
 */
static uint32_t pool_ready_pop(frame_pool_t *pst_pool)
{
    uint32_t u32_slot;

    u32_slot = pst_pool->u32_ready_head;
    if (FRAME_SLOT_NONE == u32_slot)
    {
        return FRAME_SLOT_NONE;
    }

    pst_pool->u32_ready_head = pst_pool->ast_slot[u32_slot].u32_next;
    if (FRAME_SLOT_NONE == pst_pool->u32_ready_head)
    {
        pst_pool->u32_ready_tail = FRAME_SLOT_NONE;
    }

    pst_pool->ast_slot[u32_slot].u32_next = FRAME_SLOT_NONE;
    pst_pool->u32_ready_cnt--;

    return u32_slot;
}

/**
 * @brief   校验帧指针是否属于本池
 * @param   pst_pool   帧池，不可为 NULL
 * @param   pst_frame  待校验的帧
 * @return  1: 属于；0: 不属于
 * @note    非阻塞。用地址区间判断而非"帧里记录的 owner 字段"：
 *          区间是常量（建池后不变），不存在读写竞争；owner 字段则会在
 *          归还时被改写，无锁读它是数据竞争。
 */
static int32_t pool_frame_belongs_to(const frame_pool_t *pst_pool,
                                     const frame_t *pst_frame)
{
    const frame_t *pst_begin = pst_pool->ast_slot;
    const frame_t *pst_end   = &pst_pool->ast_slot[pst_pool->u32_capacity];

    return ((pst_frame >= pst_begin) && (pst_frame < pst_end)) ? 1 : 0;
}

/* ================================================================
 * 生命周期
 * ================================================================ */

/**
 * @brief   创建帧池
 * @param   u32_capacity  槽位数量，须在 1~FRAME_POOL_CAPACITY_MAX 之间
 * @return  成功: 池指针（须由 frame_pool_destroy 释放）;
 *          失败: NULL（参数错误或内存不足）
 * @note    非阻塞。
 *          ★ 转移内存所有权：返回的指针由调用方持有并负责释放。
 *          ★ 不在此时要求提供回收回调：回调常需以本池为上下文（甚至
 *            需要采集实例），在 create 时提供会让构造顺序成环。
 *            用 frame_pool_set_recycle_cb() 后绑定。
 */
frame_pool_t *frame_pool_create(uint32_t u32_capacity)
{
    frame_pool_t      *pst_pool;
    pthread_condattr_t st_cond_attr;
    uint32_t           u32_i;
    int32_t            s32_ret;

    if ((0u == u32_capacity) || (u32_capacity > FRAME_POOL_CAPACITY_MAX))
    {
        CAM_LOG("invalid capacity: %u (allowed 1~%u)",
                u32_capacity, FRAME_POOL_CAPACITY_MAX);
        return NULL;
    }

    pst_pool = calloc(1u, sizeof(*pst_pool));
    if (NULL == pst_pool)
    {
        CAM_LOG("calloc failed: errno=%d(%s)", errno, strerror(errno));
        return NULL;
    }

    pst_pool->u32_capacity   = u32_capacity;
    pst_pool->u32_ready_head = FRAME_SLOT_NONE;
    pst_pool->u32_ready_tail = FRAME_SLOT_NONE;

    /* 建空闲链：全部槽位按序号串起来。用倒序压栈，
     * 这样 free_pop 会优先拿到 0、1、2…，首次运行时槽位使用顺序
     * 与缓冲索引一致，抓 log 时更直观。*/
    pst_pool->u32_free_head = FRAME_SLOT_NONE;
    for (u32_i = u32_capacity; u32_i > 0u; u32_i--)
    {
        pst_pool->ast_slot[u32_i - 1u].u32_slot = u32_i - 1u;
        pst_pool->ast_slot[u32_i - 1u].u32_next = FRAME_SLOT_NONE;
        atomic_init(&pst_pool->ast_slot[u32_i - 1u].u32_refs, 0u);
        pool_slot_free_push(pst_pool, u32_i - 1u);
    }

    s32_ret = pthread_mutex_init(&pst_pool->st_lock, NULL);
    if (0 != s32_ret)
    {
        CAM_LOG("pthread_mutex_init failed: %d(%s)", s32_ret, strerror(s32_ret));
        free(pst_pool);
        return NULL;
    }

    /* ★★ 必须显式把条件变量的时钟设成 CLOCK_MONOTONIC（默认是 REALTIME）。
     *    三层理由，缺一层都会留下隐患：
     *
     *    ① 板子无 RTC 电池，启动时间是占位值（日志里的 2021-01-01），
     *       联网后 NTP 会把它【前跳】到当前年份。若用 REALTIME 作超时
     *       基准，这个跳变会让 deadline 立即过期（超时提前返回）；
     *       哪天时间被往回校，又变成超时迟迟不返回。MONOTONIC 不受对表
     *       影响，两种抖动都不存在。
     *
     *    ② 与本仓库其它模块保持一致：gcc_pacer / gcc_delay / rtsp_sender /
     *       webrtc_session 里所有"取现在"都用 MONOTONIC，理由相同。
     *       本文件与 stream_queue.c 原先是仅存的两个例外。
     *
     *    ③ ★ 与 frame_pool_wait 里的 clock_gettime 是【强配对】：
     *       timedwait 的 abstime 必须用【条件变量自己的时钟】表达，
     *       两者不一致时返回 EINVAL（不是 ETIMEDOUT）。所以这里改了，
     *       wait 里也必须一起改 —— 改一处必须改两处。*/
    (void)pthread_condattr_init(&st_cond_attr);
    s32_ret = pthread_condattr_setclock(&st_cond_attr, CLOCK_MONOTONIC);
    if (0 == s32_ret)
    {
        s32_ret = pthread_cond_init(&pst_pool->st_cond, &st_cond_attr);
    }
    (void)pthread_condattr_destroy(&st_cond_attr);

    if (0 != s32_ret)
    {
        CAM_LOG("pthread_cond_init failed: %d(%s)", s32_ret, strerror(s32_ret));
        (void)pthread_mutex_destroy(&pst_pool->st_lock);
        free(pst_pool);
        return NULL;
    }

    pst_pool->st_stats.u32_capacity = u32_capacity;

    CAM_LOG("created: capacity=%u, slots=%u", u32_capacity, pst_pool->u32_free_cnt);

    return pst_pool;
}

/**
 * @brief   绑定帧回收回调
 * @param   pst_pool  帧池，不可为 NULL
 * @param   fn_cb     回收回调，不可为 NULL
 * @param   p_ctx     回传给 fn_cb 的上下文，可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。
 *          ★ 必须在首次 frame_pool_push() 之前调用。池内不记历史帧，
 *            中途更换回调会让"旧回调已发出的帧"在新回调里归还到
 *            错误的地方。
 *          ★ 本池不接管 fn_cb / p_ctx 的生命周期，二者须比池活得久。
 */
int32_t frame_pool_set_recycle_cb(frame_pool_t *pst_pool,
                                  frame_recycle_cb fn_cb, void *p_ctx)
{
    if ((NULL == pst_pool) || (NULL == fn_cb))
    {
        CAM_LOG("invalid params: pool=%p, cb=%p", (void *)pst_pool, (void *)fn_cb);
        return -1;
    }

    (void)pthread_mutex_lock(&pst_pool->st_lock);

    /* ★ 只有"从未投递过"才允许绑定。若已有帧在飞行中，
     *   那些帧的回收会走到新回调里 —— 而它们的来源可能完全不同，
     *   等于把 A 设备的缓冲还给 B 设备。*/
    if (0u != pst_pool->st_stats.u64_pushed)
    {
        (void)pthread_mutex_unlock(&pst_pool->st_lock);
        CAM_LOG("too late to bind: already pushed %llu frames",
                (unsigned long long)pst_pool->st_stats.u64_pushed);
        return -1;
    }

    pst_pool->fn_recycle    = fn_cb;
    pst_pool->p_recycle_ctx = p_ctx;

    (void)pthread_mutex_unlock(&pst_pool->st_lock);

    return 0;
}

/**
 * @brief   销毁帧池
 * @param   pst_pool  帧池，可为 NULL（此时直接返回）
 * @return  无
 * @note    ★ 阻塞调用。
 *          ★ 前置条件：所有帧已归还（无在飞行中的帧），且没有线程
 *            阻塞在 frame_pool_wait 上。调用方须先停止生产者与消费者。
 *          ★ 释放内存所有权：本函数返回后 pst_pool 即失效。
 *          ★ 不触碰帧内存与 dma-buf：那些属于帧的提供者。
 */
void frame_pool_destroy(frame_pool_t *pst_pool)
{
    if (NULL == pst_pool)
    {
        return;
    }

    (void)pthread_mutex_lock(&pst_pool->st_lock);

    /* ★ 违反前置条件时只能告警、不能中止：销毁语义上不可失败，
     *   而调用方此时也没别的手段可补救。但必须留下痕迹 ——
     *   这两种情况都意味着提供者的缓冲永久泄漏了。*/
    if (0u != pst_pool->u32_in_flight)
    {
        CAM_LOG("WARNING: destroying with %u frame(s) in flight, "
                "those provider buffers will never be recycled",
                pst_pool->u32_in_flight);
    }

    if (0u != pst_pool->u32_ready_cnt)
    {
        CAM_LOG("WARNING: destroying with %u unconsumed frame(s), "
                "those provider buffers will never be recycled",
                pst_pool->u32_ready_cnt);
    }

    CAM_LOG("destroyed: pushed=%llu, popped=%llu, push_full=%llu, recycled=%llu",
            (unsigned long long)pst_pool->st_stats.u64_pushed,
            (unsigned long long)pst_pool->st_stats.u64_popped,
            (unsigned long long)pst_pool->st_stats.u64_push_full,
            (unsigned long long)pst_pool->st_stats.u64_recycled);

    (void)pthread_mutex_unlock(&pst_pool->st_lock);

    (void)pthread_cond_destroy(&pst_pool->st_cond);
    (void)pthread_mutex_destroy(&pst_pool->st_lock);

    free(pst_pool);

    return;
}

/* ================================================================
 * 生产者接口
 * ================================================================ */

/**
 * @brief   投递一帧（一步完成，无两阶段）
 * @param   pst_pool     帧池，不可为 NULL
 * @param   u32_token    回收令牌，回收时原样带回（V4L2 场景填缓冲索引）
 * @param   pst_buf      帧描述，不可为 NULL。结构体内容会被【拷贝】，
 *                       调用方无需保持其生命周期
 * @param   u64_pts_us   时间戳（微秒），时钟域由提供者决定
 * @return  0:  成功。帧已被池接管，将来由消费者 release 触发回收
 *          -1: 参数错误，或池满，或未绑定回收回调
 *              （后两种情况调用方都须【当场把缓冲归还提供者】）
 * @note    ★ 非阻塞：池满时立即返回 -1，绝不等待。
 *          生产者收到 -1 后应当【当场把缓冲归还提供者】（V4L2 场景下
 *          即 v4l2_capture_release），否则该缓冲永久泄漏。
 *          绕绝不能在这里等 —— 等待会让提供者缺空缓冲而停摘，
 *          把"偶尔丢一帧"放大成"整条链路卡住"。
 *          ★ 投递成功后引用计数为 1（池持有）；消费者取走后转由
 *            消费者持有。
 *          ★ 为何没有 acquire/commit 两步：两阶段会引入"commit 失败
 *            必须记得 release"这条易错路径，忘了就永久泄漏槽位。
 *            合并成一步后该路径不存在。
 */
int32_t frame_pool_push(frame_pool_t *pst_pool, uint32_t u32_token,
                        const frame_buf_t *pst_buf, uint64_t u64_pts_us)
{
    frame_t *pst_frame;
    uint32_t u32_slot;

    if ((NULL == pst_pool) || (NULL == pst_buf))
    {
        CAM_LOG("invalid params: pool=%p, buf=%p",
                (void *)pst_pool, (const void *)pst_buf);
        return -1;
    }

    (void)pthread_mutex_lock(&pst_pool->st_lock);

    /* ★ 未绑定回调就投递：帧会一路走到消费者并被归还，但提供者
     *   永远收不到"可复用"通知 —— 表现为跑若干帧后彻底停摘，
     *   而错误现场离病因（忘了 set_recycle_cb）极远。
     *   这里直接拒绝，把静默挂死变成当场报错。*/
    if (NULL == pst_pool->fn_recycle)
    {
        (void)pthread_mutex_unlock(&pst_pool->st_lock);
        CAM_LOG("recycle cb not bound, call frame_pool_set_recycle_cb() first");
        return -1;
    }

    u32_slot = pool_slot_free_pop(pst_pool);
    if (FRAME_SLOT_NONE == u32_slot)
    {
        /* ★ 池满：这是【正常】的背压信号，不是错误。不计入任何
         *   错误路径，只用 push_full 计数让上层能看到丢帧率。*/
        pst_pool->st_stats.u64_push_full++;
        (void)pthread_mutex_unlock(&pst_pool->st_lock);
        return -1;
    }

    pst_frame = &pst_pool->ast_slot[u32_slot];

    /* 此处到 ready_push 之间，槽位只被本线程持有（已脱离空闲链、
     * 尚未进就绪队列），其他线程看不到它，故无需额外同步。*/
    pst_frame->st_buf    = *pst_buf;
    pst_frame->u64_pts_us = u64_pts_us;
    pst_frame->u32_token  = u32_token;
    atomic_store_explicit(&pst_frame->u32_refs, 1u, memory_order_release);

    pool_ready_push(pst_pool, u32_slot);

    pst_pool->st_stats.u64_pushed++;
    pst_pool->u32_in_flight++;

    (void)pthread_mutex_unlock(&pst_pool->st_lock);

    /* ★ 在锁外 signal：若在锁内唤醒，等待者被唤醒后仍拿不到锁，
     *   会立刻重新阻塞（内核里多一次上下文切换）。*/
    (void)pthread_cond_signal(&pst_pool->st_cond);

    return 0;
}

/* ================================================================
 * 消费者接口
 * ================================================================ */

/**
 * @brief   等待并取出一帧
 * @param   pst_pool        帧池，不可为 NULL
 * @param   s32_timeout_ms  <0: 无限等待; 0: 立即返回; >0: 最多等待毫秒数
 * @return  成功: 帧指针（须由 frame_pool_release 归还）;
 *          失败: NULL（参数错误，或超时）
 * @note    ★ 阻塞调用（s32_timeout_ms 不为 0 时）。
 *          ★ 支持多消费者：同一帧不会同时分发给两个消费者，
 *            但不同帧可被不同线程并行取走。
 */
frame_t *frame_pool_wait(frame_pool_t *pst_pool, int32_t s32_timeout_ms)
{
    frame_t        *pst_frame = NULL;
    struct timespec st_ts;
    uint32_t        u32_slot;
    int32_t         s32_ret;

    if (NULL == pst_pool)
    {
        CAM_LOG("invalid params: pst_pool is NULL");
        return NULL;
    }

    (void)pthread_mutex_lock(&pst_pool->st_lock);

    /* ★ 用 while 而非 if：条件变量存在虚假唤醒，且通知可能被
     *   其他消费者抢走。每次唤醒都必须重新确认条件。*/
    while (0u == pst_pool->u32_ready_cnt)
    {
        if (0 == s32_timeout_ms)
        {
            (void)pthread_mutex_unlock(&pst_pool->st_lock);
            return NULL;        /* 非阻塞轮询：没帧就走 */
        }

        if (s32_timeout_ms < 0)
        {
            (void)pthread_cond_wait(&pst_pool->st_cond, &pst_pool->st_lock);
            continue;
        }

        /* ★ 用 CLOCK_MONOTONIC，与 create 里的 pthread_condattr_setclock
         *   【强配对】—— abstime 必须用条件变量自己的时钟表达。不配对时
         *   timedwait 返回 EINVAL（而非 ETIMEDOUT），会被下面的错误处理
         *   拦下，不再静默空转。
         *
         * ★★ abstime 是【绝对时刻】，不是"还要等多久"：必须先取当前
         *    时间再加上时长。直接把相对值填进 tv_sec 会被内核理解成
         *    "1970 年的某个时刻"，早已过期 → 立即返回超时，
         *    整个超时机制退化成非阻塞轮询。*/
        (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);
        st_ts.tv_sec  += (time_t)(s32_timeout_ms / 1000);
        st_ts.tv_nsec += (long)(s32_timeout_ms % 1000) * 1000000L;

        /* ★ 进位不能省：glibc 会校验 tv_nsec < 1e9，越界直接返回 EINVAL。
         *   而这里 tv_nsec 最大可到 1.99e9（当前纳秒 + 999ms），必然越界。*/
        if (st_ts.tv_nsec >= 1000000000L)
        {
            st_ts.tv_sec++;
            st_ts.tv_nsec -= 1000000000L;
        }

        s32_ret = pthread_cond_timedwait(&pst_pool->st_cond,
                                        &pst_pool->st_lock, &st_ts);
        if (ETIMEDOUT == s32_ret)
        {
            /* ★ 必须再看一眼 ready_cnt：超时的那一瞬间可能刚好来了帧，
             *   有帧就不是超时 —— 回到循环顶部正常取走。*/
            if (0u == pst_pool->u32_ready_cnt)
            {
                (void)pthread_mutex_unlock(&pst_pool->st_lock);
                return NULL;
            }
            continue;
        }

        /* ★ 走到这里只剩两种情况：
         *     0    正常唤醒（含虚假唤醒、或被其它消费者抢走）→ 重试
         *     非 0 EINVAL/EPERM = 编程或环境错误 → 必须失败退出
         *
         *   原先写成"其它返回码（包括被信号打断）都回到循环顶部"，
         *   有两处不妥：
         *     ① POSIX 规定 pthread_cond_timedwait 【不返回 EINTR】
         *        （man 的 ERRORS 段只有 EINVAL / EPERM / ETIMEDOUT），
         *        "被信号打断"这个说法是错的；
         *     ② 更要紧的是把 EINVAL 也当成了可重试 —— EINVAL 的典型
         *        成因正是上面说的"时钟不配对"，那是持续性错误，
         *        重试只会烧满一个核且不打任何日志，
         *        表现为"媒体进程莫名满载但不崩、不报错"，最难查。
         *
         *   ⚠️ 刻意选择直接失败而非重试：这种错误不可能自愈，
         *      返回 NULL 让上层看到"取帧失败"远好于静默烧 CPU。*/
        if (0 != s32_ret)
        {
            CAM_LOG("pthread_cond_timedwait failed: %d(%s) "
                    "(cond clock vs clock_gettime clock mismatch?)",
                    s32_ret, strerror(s32_ret));
            (void)pthread_mutex_unlock(&pst_pool->st_lock);
            return NULL;
        }
    }

    u32_slot = pool_ready_pop(pst_pool);
    pst_pool->st_stats.u64_popped++;
    pst_frame = &pst_pool->ast_slot[u32_slot];

    /* ★ 不在这里动引用计数：池持有那 1 个引用，现在原样转交给消费者 */
    (void)pthread_mutex_unlock(&pst_pool->st_lock);

    return pst_frame;
}

/**
 * @brief   增加帧引用计数
 * @param   pst_pool   帧池，不可为 NULL
 * @param   pst_frame  帧，不可为 NULL
 * @return  无
 * @note    非阻塞。用于多消费者共用一帧（如主码流 + 抓拍同时取当前帧）。
 *          每 addref 一次必须对应一次 release。
 */
void frame_pool_addref(frame_pool_t *pst_pool, frame_t *pst_frame)
{
    if ((NULL == pst_pool) || (NULL == pst_frame))
    {
        return;
    }

    if (0 == pool_frame_belongs_to(pst_pool, pst_frame))
    {
        CAM_LOG("frame %p does not belong to pool %p",
                (void *)pst_frame, (void *)pst_pool);
        return;
    }

    (void)atomic_fetch_add_explicit(&pst_frame->u32_refs, 1u,
                                    memory_order_relaxed);

    return;
}

/**
 * @brief   归还帧
 * @param   pst_pool   帧池，不可为 NULL
 * @param   pst_frame  帧，可为 NULL（此时直接返回）
 * @return  无
 * @note    非阻塞。引用计数归零时触发回收回调（在【本调用线程】执行），
 *          提供者据此把缓冲标记为可复用。
 *          ★ 归还后不得再访问该帧指针。
 *          ★ 未绑定回收回调时本函数仍正常递减计数，但帧内存不会被
 *            交还给提供者 —— 生产环境必须先调 set_recycle_cb。
 */
void frame_pool_release(frame_pool_t *pst_pool, frame_t *pst_frame)
{
    frame_recycle_cb fn_cb;
    void            *p_ctx;
    uint32_t         u32_token;
    uint32_t         u32_slot;
    uint32_t         u32_prev;

    if ((NULL == pst_pool) || (NULL == pst_frame))
    {
        return;
    }

    if (0 == pool_frame_belongs_to(pst_pool, pst_frame))
    {
        CAM_LOG("frame %p does not belong to pool %p",
                (void *)pst_frame, (void *)pst_pool);
        return;
    }

    u32_prev = atomic_fetch_sub_explicit(&pst_frame->u32_refs, 1u,
                                         memory_order_acq_rel);

    if (0u == u32_prev)
    {
        /* ★ 重复归还：计数已经是 0。必须拦下 —— 放任的话它会
         *   回绕成 UINT32_MAX，之后无论 release 多少次都归不了零，
         *   该槽位永久失效（表现为池容量逐次减少到 0）。
         *   这里把被减掉的那次补回去，让计数停在 0。*/
        (void)atomic_fetch_add_explicit(&pst_frame->u32_refs, 1u,
                                        memory_order_relaxed);
        CAM_LOG("WARNING: double release: slot=%u, token=%u",
                pst_frame->u32_slot, pst_frame->u32_token);
        return;
    }

    if (u32_prev > 1u)
    {
        return;     /* 还有其他持有者，帧内存不能回收 */
    }

    /* ---- 以下是最后一个引用，负责把槽位交还空闲链 ---- */
    /* ★ 先把回调与令牌拷到栈上：归还槽位后，帧内存随时可能被新的
     *   push 覆盖，那时再读 token 就晚了。*/
    u32_token = pst_frame->u32_token;
    u32_slot  = pst_frame->u32_slot;

    (void)pthread_mutex_lock(&pst_pool->st_lock);

    fn_cb = pst_pool->fn_recycle;
    p_ctx = pst_pool->p_recycle_ctx;

    pool_slot_free_push(pst_pool, u32_slot);

    if (0u != pst_pool->u32_in_flight)
    {
        pst_pool->u32_in_flight--;
    }

    pst_pool->st_stats.u64_recycled++;

    (void)pthread_mutex_unlock(&pst_pool->st_lock);

    /* ★★ 铁律：回调必须在锁外调用。
     *    持锁调回调时，只要回调碰了池（哪怕是 get_stats），立刻死锁。*/
    if (NULL != fn_cb)
    {
        fn_cb(u32_token, p_ctx);
    }

    return;
}

/* ================================================================
 * 帧访问接口
 * ================================================================ */

/**
 * @brief   读取帧描述
 * @param   pst_frame  帧，不可为 NULL
 * @param   pst_out    输出描述，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。只读操作，整体拷贝。
 *          ★ 拷贝出的是【描述】而非内存所有权：s32_dma_fd 仍是
 *            提供者的 fd，不可 close。
 */
int32_t frame_get_buf(const frame_t *pst_frame, frame_buf_t *pst_out)
{
    if ((NULL == pst_frame) || (NULL == pst_out))
    {
        CAM_LOG("invalid params: frame=%p, out=%p",
                (const void *)pst_frame, (void *)pst_out);
        return -1;
    }

    /* ★ 不加锁：帧一旦被投递，这些字段在归还之前不再变化。
     *   加锁反而会让"消费者持帧期间"与生产者 push 抢同一把锁。*/
    *pst_out = pst_frame->st_buf;

    return 0;
}

/**
 * @brief   读取帧的回收令牌
 * @param   pst_frame   帧，不可为 NULL
 * @param   pu32_token  输出令牌，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。一般不需要单独取：归还由 frame_pool_release 负责。
 *          仅在需要把帧转交给别处跟踪时使用。
 */
int32_t frame_get_token(const frame_t *pst_frame, uint32_t *pu32_token)
{
    if ((NULL == pst_frame) || (NULL == pu32_token))
    {
        CAM_LOG("invalid params: frame=%p, token=%p",
                (const void *)pst_frame, (void *)pu32_token);
        return -1;
    }

    *pu32_token = pst_frame->u32_token;

    return 0;
}

/**
 * @brief   读取帧时间戳
 * @param   pst_frame  帧，不可为 NULL
 * @return  时间戳（微秒）；参数错误返回 0
 * @note    非阻塞。★ 时钟域由提供者决定（V4L2 的 rkisp 为 MONOTONIC，
 *          即开机以来），不是 Unix 时间戳。需要 wall clock 时由上层
 *          在启动时记录一次偏移量自行换算。
 */
uint64_t frame_get_pts_us(const frame_t *pst_frame)
{
    if (NULL == pst_frame)
    {
        return 0u;
    }

    return pst_frame->u64_pts_us;
}

/* ================================================================
 * 统计
 * ================================================================ */

/**
 * @brief   读取帧池统计
 * @param   pst_pool  帧池，不可为 NULL
 * @param   pst_out   输出统计，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。只读操作，不会重置计数器。
 */
int32_t frame_pool_get_stats(const frame_pool_t *pst_pool,
                             frame_pool_stats_t *pst_out)
{
    if ((NULL == pst_pool) || (NULL == pst_out))
    {
        CAM_LOG("invalid params: pool=%p, out=%p",
                (const void *)pst_pool, (void *)pst_out);
        return -1;
    }

    /* ★ 必须持锁整体拷贝：无锁会读到"已投递数已加、回收数还没加"的
     *   半新半旧状态（结构体拷贝不是原子的）。
     *   强制去 const 是因为互斥锁本身要被修改 —— 这是只读接口用锁的
     *   常规做法，对外语义仍是"只读"。*/
    (void)pthread_mutex_lock((pthread_mutex_t *)&pst_pool->st_lock);

    pst_out->u64_pushed    = pst_pool->st_stats.u64_pushed;
    pst_out->u64_popped    = pst_pool->st_stats.u64_popped;
    pst_out->u64_push_full = pst_pool->st_stats.u64_push_full;
    pst_out->u64_recycled  = pst_pool->st_stats.u64_recycled;
    pst_out->u32_in_flight = pst_pool->u32_in_flight;
    pst_out->u32_capacity  = pst_pool->u32_capacity;
    pst_out->u32_free_count  = pst_pool->u32_free_cnt;
    pst_out->u32_ready_count = pst_pool->u32_ready_cnt;

    (void)pthread_mutex_unlock((pthread_mutex_t *)&pst_pool->st_lock);

    return 0;
}
