/**
 * @file    stream_queue.h
 * @brief   码流队列：编码输出到多消费者之间的分发队列
 * @author  oysh
 * @date    2026-09-16
 *
 * 与 frame_pool 的区别：frame_pool 存缓冲引用（零拷贝，用完必须归还驱动）；
 * 本模块存已编码的字节，需拷贝一份 —— MPP 的 MppPacket 在 encode 返回后即失效。
 *
 * 同一份队列可同时喂多个消费者：RTSP 推流、录像写文件、预录缓存。
 *
 * 三条设计约束：
 *   1. 槽位缓冲创建时一次性分配，运行期不 malloc —— 避免碎片与抖动
 *   2. 消费者用序列号定位，不用内部槽位下标。下标会被循环覆盖，序列号不会
 *   3. push 永不阻塞。队满时覆盖最旧的未引用帧；若最旧帧仍被读则丢弃新帧，
 *      绝不让编码线程等消费者
 */

#ifndef STREAM_QUEUE_H_
#define STREAM_QUEUE_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/** 槽位数上限。32 槽 @30fps 约 1 秒，足够吸收网络抖动 */
#define STREAM_QUEUE_MAX_SLOTS          (64u)

/** 单帧字节上限。1080p 关键帧实测约 130 KB，4K 约 500 KB */
#define STREAM_QUEUE_MAX_FRAME_BYTES    (2u * 1024u * 1024u)

typedef struct stream_queue_t stream_queue_t;

/**
 * @brief   码流帧视图
 * @note    首部字段供调用方读取，尾部为内部字段。release 后不得再访问。
 *          ★ 槽位数组即为此结构体数组，无额外映射层。
 */
typedef struct
{
    /* ---- 供调用方读取 ---- */
    uint8_t  *data;                 /**< 码流数据（只读） */
    uint32_t  size;                 /**< 有效字节数 */
    int32_t   is_key;               /**< 1 = 关键帧 */
    uint64_t  pts_us;               /**< 时间戳（微秒），原样透传 */
    uint64_t  sequence;             /**< 序列号，从 0 递增 */

    /* ---- 内部字段，勿改 ---- */
    uint32_t  capacity;             /**< 该槽位缓冲容量 */
    uint32_t  refs;                 /**< 正在读取该帧的消费者数 */
} stream_frame_t;

typedef struct
{
    uint64_t pushed_count;          /**< 成功入队帧数 */
    uint64_t dropped_count;         /**< 队满且最旧帧被引用，丢弃的新帧数 */
    uint64_t overwritten_count;     /**< 被覆盖的旧帧数 */
    uint64_t full_count;            /**< 队满次数（dropped + overwritten）*/
    uint32_t ready_count;           /**< 当前待消费帧数 */
    uint32_t slot_count;
    uint32_t max_frame_bytes;
    uint64_t oldest_sequence;       /**< 队列中最旧帧的序列号 */
    uint64_t next_sequence;         /**< 下一个入队帧将使用的序列号 */
} stream_queue_stats_t;

/**
 * @brief   创建码流队列
 * @param   u32_slot_count      槽位数，2 ~ STREAM_QUEUE_MAX_SLOTS
 * @param   u32_max_frame_bytes 单帧字节上限，须 > 0
 * @return  成功: 句柄（须由 stream_queue_destroy 释放）; 失败: NULL
 * @note    非阻塞。内部一次性分配 slot_count * max_frame_bytes 缓冲池，
 *          注意不要把这两个参数配得过大。
 */
stream_queue_t *stream_queue_create(uint32_t u32_slot_count,
                                    uint32_t u32_max_frame_bytes);

/**
 * @brief   销毁队列
 * @param   pst_queue 队列，可为 NULL
 * @note    前置条件：没有线程正在 push / get / release 中。
 */
void stream_queue_destroy(stream_queue_t *pst_queue);

/**
 * @brief   入队一帧
 * @param   pst_queue   队列
 * @param   pu8_data    码流数据
 * @param   u32_size    字节数，须 > 0 且 <= max_frame_bytes
 * @param   s32_is_key  1 = 关键帧
 * @param   u64_pts_us  时间戳（微秒）
 * @return  0: 成功; -1: 参数错误、尺寸超限，或队满被丢弃
 * @note    非阻塞，绝不等待消费者。返回 -1 时本帧被丢弃，调用方继续送下一帧。
 */
int32_t stream_queue_push(stream_queue_t *pst_queue, const uint8_t *pu8_data,
                          uint32_t u32_size, int32_t s32_is_key,
                          uint64_t u64_pts_us);

/**
 * @brief   取一帧
 * @param   pst_queue           队列
 * @param   u64_wanted_sequence 期望的序列号。首次传 0，之后传上一帧的
 *                              sequence + 1
 * @param   s32_timeout_ms      <0 无限等待; 0 立即返回; >0 最多等毫秒数
 * @return  成功: 帧指针（须由 stream_queue_release 归还）; 失败: NULL
 * @note    ★ 阻塞调用（timeout_ms 不为 0 时）。
 *          ★ 期望的帧已被覆盖时自动跳到最旧可用帧，调用方无需处理追赶，
 *            只要用返回帧的 sequence 更新自己的进度。
 *          ★ 如何判断是否丢帧：返回帧的 sequence 大于传入的期望值时，
 *            说明中间有帧被覆盖。
 *          ★ 新接入的客户端应丢弃非关键帧直到拿到 is_key，否则解码器
 *            无法建立参考。取到非关键帧就立即 release 再取下一个。
 *          ★ 同一帧可被多个消费者同时持有（refs 计数）。
 */
stream_frame_t *stream_queue_get(stream_queue_t *pst_queue,
                                 uint64_t u64_wanted_sequence,
                                 int32_t s32_timeout_ms);

/**
 * @brief   归还帧
 * @param   pst_queue 队列
 * @param   pst_frame 帧，可为 NULL
 * @note    非阻塞。归还后不得再访问。
 */
void stream_queue_release(stream_queue_t *pst_queue, stream_frame_t *pst_frame);

/**
 * @brief   读取统计
 * @param   pst_queue     队列
 * @param   pst_out_stats 输出统计
 * @return  0: 成功; -1: 参数错误
 */
int32_t stream_queue_get_stats(const stream_queue_t *pst_queue,
                               stream_queue_stats_t *pst_out_stats);

#ifdef __cplusplus
}
#endif

#endif /* STREAM_QUEUE_H_ */
