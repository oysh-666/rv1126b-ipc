/**
 * @file    audio_ring.c
 * @brief   音频样本环形缓冲实现 —— 关卡 10
 * @author  oysh
 * @date    2026-09-21
 */

#include "lib/media/audio/ring.h"

#include <string.h>

/* ============================ 实现 ============================ */

int32_t audio_ring_init(audio_ring_t *pst_ring, int16_t *pi16_buf,
                        uint32_t u32_capacity)
{
    if ((NULL == pst_ring) || (NULL == pi16_buf) || (0u == u32_capacity))
    {
        return -1;
    }

    (void)memset(pst_ring, 0, sizeof(*pst_ring));
    pst_ring->pi16_buf    = pi16_buf;
    pst_ring->u32_capacity = u32_capacity;

    return 0;
}

void audio_ring_reset(audio_ring_t *pst_ring)
{
    if (NULL == pst_ring)
    {
        return;
    }

    /* ★ 只清指针，不清统计 ——
     *   统计是"自开机以来"的累计值，清掉会掩盖历史问题。
     *   若确实要清零，由调用方自己调 audio_ring_init。*/
    pst_ring->u32_head  = 0u;
    pst_ring->u32_tail  = 0u;
    pst_ring->u32_count = 0u;
}

void audio_ring_push(audio_ring_t *pst_ring, const int16_t *pi16_src,
                     uint32_t u32_n)
{
    uint32_t u32_i;

    if ((NULL == pst_ring) || (NULL == pi16_src) || (0u == u32_n))
    {
        return;
    }

    /* ================================================================
     * ★★ 满了：丢【最老的】样本
     *
     *   为什么不是丢最新的（详见头文件说明）：
     *     丢最新 → 当前时刻的音频缺失 → 听感是断续咔哒声
     *     丢最老 → 播放位置略前跳 → 听感是极短的"跳过"
     *   实时通话要后者。
     *
     * ⚠️ 极端情况：u32_n 比容量还大 —— 那只有最后 capacity 个有意义。
     *    这里不做特殊处理，让循环自然处理（老样本会被逐个挤掉），
     *    但记一次 overflow 让统计能反映出来。
     * ================================================================ */
    if (u32_n > pst_ring->u32_capacity)
    {
        pst_ring->u64_overflows++;

        /* 只保留最后 capacity 个（前面的必然被挤掉，直接跳过更省事）*/
        pi16_src += (u32_n - pst_ring->u32_capacity);
        pst_ring->u64_dropped += (uint64_t)(u32_n - pst_ring->u32_capacity);
        u32_n = pst_ring->u32_capacity;
    }

    for (u32_i = 0u; u32_i < u32_n; u32_i++)
    {
        if (pst_ring->u32_count >= pst_ring->u32_capacity)
        {
            /* 满：挤掉最老的（tail 前进一格）*/
            pst_ring->u32_tail =
                (pst_ring->u32_tail + 1u) % pst_ring->u32_capacity;
            pst_ring->u32_count--;
            pst_ring->u64_dropped++;
            pst_ring->u64_overflows++;
        }

        pst_ring->pi16_buf[pst_ring->u32_head] = pi16_src[u32_i];
        pst_ring->u32_head =
            (pst_ring->u32_head + 1u) % pst_ring->u32_capacity;
        pst_ring->u32_count++;
        pst_ring->u64_pushed++;
    }
}

int32_t audio_ring_pop(audio_ring_t *pst_ring, int16_t *pi16_dst,
                       uint32_t u32_n)
{
    uint32_t u32_i;

    if ((NULL == pst_ring) || (NULL == pi16_dst))
    {
        return 0;
    }

    /* ★★ 不够就一个都不取（详见头文件说明）——
     *    部分取出会让 Opus 收到 <320 样本 → 编码失败。*/
    if (pst_ring->u32_count < u32_n)
    {
        return 0;
    }

    for (u32_i = 0u; u32_i < u32_n; u32_i++)
    {
        pi16_dst[u32_i] = pst_ring->pi16_buf[pst_ring->u32_tail];
        pst_ring->u32_tail =
            (pst_ring->u32_tail + 1u) % pst_ring->u32_capacity;
    }

    pst_ring->u32_count -= u32_n;
    pst_ring->u64_popped += (uint64_t)u32_n;

    return 1;
}

uint32_t audio_ring_count(const audio_ring_t *pst_ring)
{
    return (NULL != pst_ring) ? pst_ring->u32_count : 0u;
}

int32_t audio_ring_is_empty(const audio_ring_t *pst_ring)
{
    if (NULL == pst_ring)
    {
        return 1;
    }

    return (0u == pst_ring->u32_count) ? 1 : 0;
}

void audio_ring_get_stats(const audio_ring_t *pst_ring, uint64_t *pu64_pushed,
                          uint64_t *pu64_popped, uint64_t *pu64_dropped,
                          uint64_t *pu64_overflows)
{
    if (NULL == pst_ring)
    {
        return;
    }

    if (NULL != pu64_pushed)    { *pu64_pushed    = pst_ring->u64_pushed;    }
    if (NULL != pu64_popped)    { *pu64_popped    = pst_ring->u64_popped;    }
    if (NULL != pu64_dropped)   { *pu64_dropped   = pst_ring->u64_dropped;   }
    if (NULL != pu64_overflows) { *pu64_overflows = pst_ring->u64_overflows; }
}
