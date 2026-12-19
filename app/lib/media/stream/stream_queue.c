/**
 * @file    stream_queue.c
 * @brief   码流队列实现：环形槽位 + 序列号定位 + 引用计数
 * @author  oysh
 * @date    2026-09-16
 *
 * 数据结构（滑动窗口）：
 *
 *   slots[]          定长环形数组，创建时分配，运行期不 malloc
 *   oldest_sequence  窗口中最旧帧的序列号（= 可读范围下界）
 *   next_sequence    下一个将写入的序列号（= 可读范围上界）
 *
 *   ★ 可读范围 = [oldest_sequence, next_sequence)
 *     下标换算   = sequence % slot_count
 *
 *   ★ get 不移除帧、不改变窗口。多消费者各有进度，帧不能“取走就消失”。
 *     帧只在新帧入队且窗口满时被挤掉 —— 这才是流媒体该有的语义：
 *     推流是“广播”，不是“队列消费”。
 *     （这也是上一版让消费者持裸下标 read_index 的原因，但它把
 *       内部下标暴露给了消费者，导致追赶逻辑写错。改用序列号后，
 *       消费者只需比较 sequence 就能发现丢帧。）
 *
 * 与 frame_pool 的关键差异：
 *   - 数据要拷贝进来（MppPacket 生命周期只到 encode 返回）
 *   - 不需要空闲链：槽位复用由 push 端按窗口满/未满决定
 */

#include "lib/media/stream/stream_queue.h"
#include "lib/log/cam_log.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct stream_queue_t
{
    stream_frame_t *slots;              /**< 环形槽位数组 */
    uint32_t        slot_count;         /**< 槽位数 */

    uint64_t        oldest_sequence;    /**< 窗口中最旧帧的序列号 */
    uint64_t        next_sequence;      /**< 下一个入队帧的序列号 */

    pthread_mutex_t lock;               /**< 保护上述全部字段 */
    pthread_cond_t  cond;               /**< get 等待新帧 */

    stream_queue_stats_t stats;
};

/* ================================================================
 * 生命周期
 * ================================================================ */

stream_queue_t *stream_queue_create(uint32_t u32_slot_count,
                                    uint32_t u32_max_frame_bytes)
{
    stream_queue_t    *pst_queue;
    pthread_condattr_t st_cond_attr;
    uint32_t           u32_i;
    int32_t            s32_ret;

    if ((u32_slot_count < 2u) || (u32_slot_count > STREAM_QUEUE_MAX_SLOTS))
    {
        CAM_LOG("invalid slot_count: %u (allowed 2~%u)",
                u32_slot_count, STREAM_QUEUE_MAX_SLOTS);
        return NULL;
    }

    if ((0u == u32_max_frame_bytes) ||
        (u32_max_frame_bytes > STREAM_QUEUE_MAX_FRAME_BYTES))
    {
        CAM_LOG("invalid max_frame_bytes: %u (allowed 1~%u)",
                u32_max_frame_bytes, STREAM_QUEUE_MAX_FRAME_BYTES);
        return NULL;
    }

    pst_queue = (stream_queue_t *)calloc(1u, sizeof(*pst_queue));
    if (NULL == pst_queue)
    {
        CAM_LOG("calloc failed: errno=%d(%s)", errno, strerror(errno));
        return NULL;
    }

    pst_queue->slot_count      = u32_slot_count;
    pst_queue->stats.slot_count      = u32_slot_count;
    pst_queue->stats.max_frame_bytes = u32_max_frame_bytes;

    pst_queue->slots = (stream_frame_t *)calloc(u32_slot_count,
                                                sizeof(stream_frame_t));
    if (NULL == pst_queue->slots)
    {
        CAM_LOG("calloc slots failed: errno=%d(%s)", errno, strerror(errno));
        free(pst_queue);
        return NULL;
    }

    /* ★ 数据缓冲一次性分配，运行期零 malloc。
     *   嵌入式上避免堆碎片比省内存更重要 —— 长跑几天后
     *   malloc 失败是最难查的一类故障。 */
    for (u32_i = 0u; u32_i < u32_slot_count; u32_i++)
    {
        pst_queue->slots[u32_i].data = (uint8_t *)malloc(u32_max_frame_bytes);
        if (NULL == pst_queue->slots[u32_i].data)
        {
            CAM_LOG("malloc slot[%u] %u bytes failed", u32_i, u32_max_frame_bytes);

            while (u32_i > 0u)
            {
                u32_i--;
                free(pst_queue->slots[u32_i].data);
            }
            free(pst_queue->slots);
            free(pst_queue);

            return NULL;
        }

        pst_queue->slots[u32_i].capacity = u32_max_frame_bytes;
    }

    s32_ret = pthread_mutex_init(&pst_queue->lock, NULL);
    if (0 != s32_ret)
    {
        CAM_LOG("pthread_mutex_init failed: %d(%s)", s32_ret, strerror(s32_ret));
        for (u32_i = 0u; u32_i < u32_slot_count; u32_i++)
        {
            free(pst_queue->slots[u32_i].data);
        }
        free(pst_queue->slots);
        free(pst_queue);
        return NULL;
    }

    /* ★★ 显式把条件变量的时钟设成 CLOCK_MONOTONIC（默认是 REALTIME）。
     *    与 frame_pool.c 完全同一处理由：板子无 RTC 电池，NTP 对表会让
     *    REALTIME 前跳，以它为基准的 deadline 会提前过期。
     *
     *    ★ 与 stream_queue_get 里的 clock_gettime 是【强配对】：不一致时
     *      timedwait 返回 EINVAL 而非 ETIMEDOUT。改一处必须改两处。*/
    (void)pthread_condattr_init(&st_cond_attr);
    s32_ret = pthread_condattr_setclock(&st_cond_attr, CLOCK_MONOTONIC);
    if (0 == s32_ret)
    {
        s32_ret = pthread_cond_init(&pst_queue->cond, &st_cond_attr);
    }
    (void)pthread_condattr_destroy(&st_cond_attr);

    if (0 != s32_ret)
    {
        CAM_LOG("pthread_cond_init failed: %d(%s)", s32_ret, strerror(s32_ret));
        (void)pthread_mutex_destroy(&pst_queue->lock);
        for (u32_i = 0u; u32_i < u32_slot_count; u32_i++)
        {
            free(pst_queue->slots[u32_i].data);
        }
        free(pst_queue->slots);
        free(pst_queue);
        return NULL;
    }

    CAM_LOG("created: slots=%u, max_frame_bytes=%u (pool=%u bytes)",
            u32_slot_count, u32_max_frame_bytes,
            u32_slot_count * u32_max_frame_bytes);

    return pst_queue;
}

void stream_queue_destroy(stream_queue_t *pst_queue)
{
    uint32_t u32_i;

    if (NULL == pst_queue)
    {
        return;
    }

    CAM_LOG("destroyed: pushed=%llu overwritten=%llu full=%llu "
            "window=[%llu, %llu)",
            (unsigned long long)pst_queue->stats.pushed_count,
            (unsigned long long)pst_queue->stats.overwritten_count,
            (unsigned long long)pst_queue->stats.full_count,
            (unsigned long long)pst_queue->oldest_sequence,
            (unsigned long long)pst_queue->next_sequence);

    for (u32_i = 0u; u32_i < pst_queue->slot_count; u32_i++)
    {
        free(pst_queue->slots[u32_i].data);
    }

    free(pst_queue->slots);
    (void)pthread_cond_destroy(&pst_queue->cond);
    (void)pthread_mutex_destroy(&pst_queue->lock);
    free(pst_queue);

    return;
}

/* ================================================================
 * 生产
 * ================================================================ */

int32_t stream_queue_push(stream_queue_t *pst_queue, const uint8_t *pu8_data,
                          uint32_t u32_size, int32_t s32_is_key,
                          uint64_t u64_pts_us)
{
    stream_frame_t *pst_slot;
    uint32_t        u32_index;
    uint64_t        u64_window_count;

    if ((NULL == pst_queue) || (NULL == pu8_data) || (0u == u32_size))
    {
        CAM_LOG("invalid params: queue=%p, data=%p, size=%u",
                (void *)pst_queue, (const void *)pu8_data, u32_size);
        return -1;
    }

    if (u32_size > pst_queue->stats.max_frame_bytes)
    {
        CAM_LOG("frame too large: %u > %u", u32_size,
                pst_queue->stats.max_frame_bytes);
        return -1;
    }

    (void)pthread_mutex_lock(&pst_queue->lock);

    /* ---- 窗口满：挤掉最旧帧 ----
     * ★ 挤掉最旧帧而非“丢弃新帧”或“等消费者”：
     *   - 丢新帧 → 直播延迟越来越大（客户端永远追不上）
     *   - 等消费者 → 编码线程被拖慢，采集跟着停（最坏）
     *   - 挤掉最旧未引用帧 → 延迟恒定，只牺牲历史
     *
     *   若最旧帧仍被引用（有客户端正在读），就覆盖它也不会出错 ——
     *   refs 只用于诊断，不阻止覆盖（否则就等于“等消费者”）。
     *   正在读的客户端会立即发现内容变了，但那比整条链路停住好。 */
    u64_window_count = pst_queue->next_sequence - pst_queue->oldest_sequence;

    if (u64_window_count >= (uint64_t)pst_queue->slot_count)
    {
        pst_queue->stats.full_count++;
        pst_queue->stats.overwritten_count++;
        pst_queue->oldest_sequence++;
    }

    /* ---- 写入位置：next_sequence % slot_count ---- */
    u32_index = (uint32_t)(pst_queue->next_sequence % pst_queue->slot_count);
    pst_slot  = &pst_queue->slots[u32_index];

    (void)memcpy(pst_slot->data, pu8_data, (size_t)u32_size);

    pst_slot->size     = u32_size;
    pst_slot->is_key   = s32_is_key;
    pst_slot->pts_us   = u64_pts_us;
    pst_slot->sequence = pst_queue->next_sequence;
    pst_slot->refs     = 0u;

    pst_queue->next_sequence++;
    pst_queue->stats.pushed_count++;

    (void)pthread_mutex_unlock(&pst_queue->lock);

    /* ★ 在锁外 signal：锁内唤醒会让等待者拿不到锁而立刻重新阻塞 */
    (void)pthread_cond_broadcast(&pst_queue->cond);

    return 0;
}

/* ================================================================
 * 消费
 * ================================================================ */

stream_frame_t *stream_queue_get(stream_queue_t *pst_queue,
                                 uint64_t u64_wanted_sequence,
                                 int32_t s32_timeout_ms)
{
    stream_frame_t  *pst_frame = NULL;
    struct timespec  timeout_time;
    int32_t          s32_ret;

    if (NULL == pst_queue)
    {
        CAM_LOG("invalid params: pst_queue is NULL");
        return NULL;
    }

    (void)pthread_mutex_lock(&pst_queue->lock);

    /* ★ 等待条件与"队列里还有几帧"无关，而是"期望的帧生产出来了没有"。
     *
     *   本模块是【滑动窗口】模型：帧一旦入队就保留在窗口里，直到被
     *   新帧挤掉。get 不移除帧（多消费者各有进度，帧不能取走就消失）。
     *   所以判断能不能取，只能比较序列号：
     *
     *     期望序号 < next_seq  → 这个帧已经被生产过，可取
     *                             （若已被覆盖，下面会跳到最旧可用）
     *     期望序号 >= next_seq → 还没生产出来，等待
     *
     *   ★ 不用"count == 0"作等待条件：既然 get 不移除帧，count 就
     *     不会因为取帧而降为 0，用它判空会永远等不到。 */
    while (u64_wanted_sequence >= pst_queue->next_sequence)
    {
        if (0 == s32_timeout_ms)
        {
            (void)pthread_mutex_unlock(&pst_queue->lock);
            return NULL;
        }

        if (s32_timeout_ms < 0)
        {
            (void)pthread_cond_wait(&pst_queue->cond, &pst_queue->lock);
            continue;
        }

        /* ★ 用 CLOCK_MONOTONIC，与 create 里的 pthread_condattr_setclock
         *   【强配对】（abstime 必须用条件变量自己的时钟表达；
         *   不配对时返回 EINVAL 而非 ETIMEDOUT）。
         * ★★ abstime 是【绝对时刻】不是"再等多久" —— 必须先取当前时间
         *    再加时长，直接填相对值会被当成"1970 年的时刻"而立即超时。*/
        (void)clock_gettime(CLOCK_MONOTONIC, &timeout_time);
        timeout_time.tv_sec  += (time_t)(s32_timeout_ms / 1000);
        timeout_time.tv_nsec += (long)(s32_timeout_ms % 1000) * 1000000L;

        /* ★ 进位不能省：tv_nsec 必须 < 1e9，越界时 glibc 返回 EINVAL */
        if (timeout_time.tv_nsec >= 1000000000L)
        {
            timeout_time.tv_sec++;
            timeout_time.tv_nsec -= 1000000000L;
        }

        s32_ret = pthread_cond_timedwait(&pst_queue->cond, &pst_queue->lock,
                                        &timeout_time);
        if (ETIMEDOUT == s32_ret)
        {
            /* 超时瞬间可能刚好生产出了期望的帧 —— 有帧就不是超时 */
            if (u64_wanted_sequence >= pst_queue->next_sequence)
            {
                (void)pthread_mutex_unlock(&pst_queue->lock);
                return NULL;
            }
            continue;
        }

        /* ★ 0 = 正常唤醒（含虚假唤醒 / 被其它消费者抢走）→ 重试；
         *   非 0 = EINVAL/EPERM，是编程或环境错误，重试只会烧 CPU
         *   且不打日志，必须直接失败。
         *   ⚠️ 无需处理 EINTR：POSIX 规定本函数不返回它。*/
        if (0 != s32_ret)
        {
            CAM_LOG("pthread_cond_timedwait failed: %d(%s) "
                    "(cond clock vs clock_gettime clock mismatch?)",
                    s32_ret, strerror(s32_ret));
            (void)pthread_mutex_unlock(&pst_queue->lock);
            return NULL;
        }
    }

    /* ---- 追赶：期望的帧已被覆盖时，对齐到最旧可用帧 ----
     * ★ 调用方通过比较返回帧的 sequence 与自己期望的值，
     *   就能发现"中间丢了几帧"，无需知道队列内部状态。 */
    if (u64_wanted_sequence < pst_queue->oldest_sequence)
    {
        u64_wanted_sequence = pst_queue->oldest_sequence;
    }

    pst_frame = &pst_queue->slots[u64_wanted_sequence % pst_queue->slot_count];
    pst_frame->refs++;

    (void)pthread_mutex_unlock(&pst_queue->lock);

    return pst_frame;
}

/**
 * @brief   校验帧指针是否属于本队列
 * @param   pst_queue 队列
 * @param   pst_frame 待校验的帧
 * @return  1: 属于; 0: 不属于
 * @note    用地址区间判断而非"帧里记录的 owner"：区间是常量
 *          （建队列后不变），不存在读写竞争。
 *          有了它，误传野指针（如 (frame_t *)0x1）会被拦下而不是 SIGSEGV ——
 *          这类错误在上层代码里很容易出现（传错变量、用了已释放的指针）。
 */
static int32_t stream_frame_belongs_to(const stream_queue_t *pst_queue,
                                       const stream_frame_t *pst_frame)
{
    const stream_frame_t *pst_begin = pst_queue->slots;
    const stream_frame_t *pst_end   = &pst_queue->slots[pst_queue->slot_count];

    return ((pst_frame >= pst_begin) && (pst_frame < pst_end)) ? 1 : 0;
}

void stream_queue_release(stream_queue_t *pst_queue, stream_frame_t *pst_frame)
{
    if ((NULL == pst_queue) || (NULL == pst_frame))
    {
        return;
    }

    if (0 == stream_frame_belongs_to(pst_queue, pst_frame))
    {
        /* ★ 不打印日志：release 在消费者线程高频调用，
         *   误传指针虽是 bug，但打日志可能刷屏。静默拒绝即可 ——
         *   上层会发现"帧一直不被回收"，从而去查调用点。 */
        return;
    }

    (void)pthread_mutex_lock(&pst_queue->lock);

    if (pst_frame->refs > 0u)
    {
        pst_frame->refs--;
    }

    (void)pthread_mutex_unlock(&pst_queue->lock);

    return;
}

/* ================================================================
 * 观测
 * ================================================================ */

int32_t stream_queue_get_stats(const stream_queue_t *pst_queue,
                               stream_queue_stats_t *pst_out_stats)
{
    if ((NULL == pst_queue) || (NULL == pst_out_stats))
    {
        CAM_LOG("invalid params: queue=%p, out=%p",
                (const void *)pst_queue, (void *)pst_out_stats);
        return -1;
    }

    /* ★ 持锁整体拷贝：无锁会读到"已入队数已加、count 还没加"的
     *   半新半旧状态（结构体拷贝不是原子的） */
    (void)pthread_mutex_lock((pthread_mutex_t *)&pst_queue->lock);

    *pst_out_stats = pst_queue->stats;
    pst_out_stats->ready_count     = (uint32_t)(pst_queue->next_sequence -
                                                pst_queue->oldest_sequence);
    pst_out_stats->next_sequence   = pst_queue->next_sequence;
    pst_out_stats->oldest_sequence = pst_queue->oldest_sequence;

    (void)pthread_mutex_unlock((pthread_mutex_t *)&pst_queue->lock);

    return 0;
}
