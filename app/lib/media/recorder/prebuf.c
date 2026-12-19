/**
 * @file    prebuf.c
 * @brief   H.264 预录环形缓冲
 * @author  oysh
 * @date    2026-09-23
 *
 * 实现：环形数组 + head/count 游标，容量双限（帧数 + 字节）。
 *       满时覆盖最旧（先 free 再复用槽位）。
 *
 * 设计说明见 prebuf.h。
 */

#define _GNU_SOURCE

#include "lib/media/recorder/prebuf.h"
#include "lib/log/cam_log.h"

#include <stdlib.h>
#include <string.h>

/* ================================================================
 * 内部类型
 * ================================================================ */

/** 帧节点 */
typedef struct
{
    uint8_t *pu8_data;      /**< 帧数据（独立 malloc）*/
    uint32_t u32_size;      /**< 帧字节数 */
    uint64_t u64_pts_us;    /**< 时间戳（微秒）*/
    int32_t  s32_is_key;    /**< 1 = 关键帧 */
} prebuf_frame_t;

struct prebuf_t
{
    prebuf_frame_t *past_frames;    /**< 环形数组（只存描述，数据各自 malloc）*/
    uint32_t        u32_capacity;   /**< 帧数上限 */
    uint32_t        u32_max_bytes;  /**< 字节上限 */
    uint32_t        u32_used_bytes; /**< 当前占用字节 */
    uint32_t        u32_head;       /**< 最老帧下标 */
    uint32_t        u32_count;      /**< 当前帧数 */

    uint64_t        u64_pushed;     /**< 累计投入帧数 */
    uint64_t        u64_dropped;    /**< 被覆盖丢弃的帧数 */
};

/* ================================================================
 * 内部
 * ================================================================ */

/**
 * @brief   释放某个环形位置上的帧
 */
static void prebuf_free_slot(prebuf_t *pst_prebuf, uint32_t u32_index)
{
    free(pst_prebuf->past_frames[u32_index].pu8_data);
    pst_prebuf->past_frames[u32_index].pu8_data = NULL;
    pst_prebuf->past_frames[u32_index].u32_size = 0u;

    return;
}

/**
 * @brief   丢弃最旧帧（腾出空间）
 */
static void prebuf_drop_oldest(prebuf_t *pst_prebuf)
{
    prebuf_frame_t *pst_old = &pst_prebuf->past_frames[pst_prebuf->u32_head];

    pst_prebuf->u32_used_bytes -= pst_old->u32_size;
    prebuf_free_slot(pst_prebuf, pst_prebuf->u32_head);

    pst_prebuf->u32_head = (pst_prebuf->u32_head + 1u) % pst_prebuf->u32_capacity;
    pst_prebuf->u32_count--;
    pst_prebuf->u64_dropped++;

    return;
}

/* ================================================================
 * 生命周期
 * ================================================================ */

prebuf_t *prebuf_create(uint32_t u32_max_frames, uint32_t u32_max_bytes)
{
    prebuf_t *pst_prebuf;

    if (0u == u32_max_frames)
    {
        u32_max_frames = PREBUF_FRAMES_DEFAULT;
    }
    if (0u == u32_max_bytes)
    {
        u32_max_bytes = PREBUF_BYTES_DEFAULT;
    }

    pst_prebuf = (prebuf_t *)calloc(1u, sizeof(*pst_prebuf));
    if (NULL == pst_prebuf)
    {
        CAM_LOG("calloc failed");
        return NULL;
    }

    pst_prebuf->past_frames = (prebuf_frame_t *)calloc(
        (size_t)u32_max_frames, sizeof(prebuf_frame_t));
    if (NULL == pst_prebuf->past_frames)
    {
        CAM_LOG("calloc %u frames failed", u32_max_frames);
        free(pst_prebuf);
        return NULL;
    }

    pst_prebuf->u32_capacity  = u32_max_frames;
    pst_prebuf->u32_max_bytes = u32_max_bytes;

    CAM_LOG("created: max %u frames / %u KB", u32_max_frames,
            u32_max_bytes / 1024u);

    return pst_prebuf;
}

void prebuf_destroy(prebuf_t *pst_prebuf)
{
    uint32_t u32_index;

    if (NULL == pst_prebuf)
    {
        return;
    }

    /* 遍历整个数组而非只遍历 count：容量覆盖时旧槽位可能残留指针 */
    for (u32_index = 0u; u32_index < pst_prebuf->u32_capacity; u32_index++)
    {
        prebuf_free_slot(pst_prebuf, u32_index);
    }

    free(pst_prebuf->past_frames);
    free(pst_prebuf);

    return;
}

/* ================================================================
 * 生产
 * ================================================================ */

int32_t prebuf_push(prebuf_t *pst_prebuf, const uint8_t *pu8_data,
                    uint32_t u32_size, uint64_t u64_pts_us, int32_t s32_is_key)
{
    prebuf_frame_t *pst_slot;
    uint32_t        u32_tail;

    if ((NULL == pst_prebuf) || (NULL == pu8_data) || (0u == u32_size))
    {
        return -1;
    }

    /* ★ 单帧就超过整个字节上限：收了它会把缓冲里的历史帧全部挤掉，
     *   等于预录功能失效。直接拒收并告警 —— 这通常意味着上限配小了
     *   或码流异常（比如某帧尺寸爆炸）。*/
    if (u32_size > pst_prebuf->u32_max_bytes)
    {
        CAM_LOG("frame too large: %u > max %u, rejected", u32_size,
                pst_prebuf->u32_max_bytes);
        return -1;
    }

    /* 腾空间：帧数满 或 加这帧会超字节上限 —— 都是覆盖最旧 */
    while ((pst_prebuf->u32_count > 0u) &&
           ((pst_prebuf->u32_count >= pst_prebuf->u32_capacity) ||
            (pst_prebuf->u32_used_bytes + u32_size >
             pst_prebuf->u32_max_bytes)))
    {
        prebuf_drop_oldest(pst_prebuf);
    }

    u32_tail = (pst_prebuf->u32_head + pst_prebuf->u32_count) %
               pst_prebuf->u32_capacity;
    pst_slot = &pst_prebuf->past_frames[u32_tail];

    /* ★ 深拷贝：上游的码流缓冲生命周期不归我们管，
     *   而预录要跨事件长期持有，只能拷。*/
    pst_slot->pu8_data = (uint8_t *)malloc((size_t)u32_size);
    if (NULL == pst_slot->pu8_data)
    {
        CAM_LOG("malloc %u bytes failed", u32_size);
        return -1;
    }

    (void)memcpy(pst_slot->pu8_data, pu8_data, (size_t)u32_size);
    pst_slot->u32_size   = u32_size;
    pst_slot->u64_pts_us = u64_pts_us;
    pst_slot->s32_is_key = s32_is_key;

    pst_prebuf->u32_used_bytes += u32_size;
    pst_prebuf->u32_count++;
    pst_prebuf->u64_pushed++;

    return 0;
}

void prebuf_reset(prebuf_t *pst_prebuf)
{
    uint32_t u32_index;

    if (NULL == pst_prebuf)
    {
        return;
    }

    for (u32_index = 0u; u32_index < pst_prebuf->u32_capacity; u32_index++)
    {
        prebuf_free_slot(pst_prebuf, u32_index);
    }

    pst_prebuf->u32_head       = 0u;
    pst_prebuf->u32_count      = 0u;
    pst_prebuf->u32_used_bytes = 0u;

    return;
}

/* ================================================================
 * 消费
 * ================================================================ */

int32_t prebuf_dump(prebuf_t *pst_prebuf, prebuf_dump_fn fn_cb, void *p_context)
{
    uint32_t u32_start = 0u;
    uint32_t u32_index;
    uint32_t u32_dumped = 0u;
    uint32_t u32_found_key = 0u;

    if ((NULL == pst_prebuf) || (NULL == fn_cb) || (0u == pst_prebuf->u32_count))
    {
        return 0;
    }

    /* ---- 找最老的关键帧作为起点 ----
     * ★ 为什么必须：MP4/播放器要求首帧是 IDR，否则开头解不出画面
     *   （表现为"事件录像前十秒是花屏或黑屏"）。*/
    for (u32_index = 0u; u32_index < pst_prebuf->u32_count; u32_index++)
    {
        uint32_t u32_pos = (pst_prebuf->u32_head + u32_index) %
                           pst_prebuf->u32_capacity;

        if (0 != pst_prebuf->past_frames[u32_pos].s32_is_key)
        {
            u32_start = u32_index;
            u32_found_key = 1u;
            break;
        }
    }

    if (0u == u32_found_key)
    {
        /* ★ 缓冲里没有 IDR（GOP 比预录时长还长，或刚好跨过 IDR）。
         *   退化为从最老帧开始 —— 画面开头可能不完整，
         *   但总比"整个事件录像都没有预录内容"好。*/
        CAM_LOG("no keyframe in prebuffer (%u frames), "
                "dumping from oldest (picture may start garbled)",
                pst_prebuf->u32_count);
    }

    /* 从起点逐帧回调 */
    for (u32_index = u32_start; u32_index < pst_prebuf->u32_count; u32_index++)
    {
        uint32_t u32_pos = (pst_prebuf->u32_head + u32_index) %
                           pst_prebuf->u32_capacity;
        prebuf_frame_t *pst_frame = &pst_prebuf->past_frames[u32_pos];

        fn_cb(p_context, pst_frame->pu8_data, pst_frame->u32_size,
              pst_frame->u64_pts_us, pst_frame->s32_is_key);
        u32_dumped++;
    }

    return (int32_t)u32_dumped;
}

/* ================================================================
 * 统计
 * ================================================================ */

int32_t prebuf_get_stats(const prebuf_t *pst_prebuf, prebuf_stats_t *pst_out)
{
    if ((NULL == pst_prebuf) || (NULL == pst_out))
    {
        return -1;
    }

    pst_out->u32_count      = pst_prebuf->u32_count;
    pst_out->u32_capacity   = pst_prebuf->u32_capacity;
    pst_out->u32_used_bytes = pst_prebuf->u32_used_bytes;
    pst_out->u32_max_bytes  = pst_prebuf->u32_max_bytes;
    pst_out->u64_pushed     = pst_prebuf->u64_pushed;
    pst_out->u64_dropped    = pst_prebuf->u64_dropped;

    return 0;
}

uint32_t prebuf_get_count(const prebuf_t *pst_prebuf)
{
    if (NULL == pst_prebuf)
    {
        return 0u;
    }

    return pst_prebuf->u32_count;
}
