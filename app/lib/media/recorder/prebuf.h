/**
 * @file    prebuf.h
 * @brief   H.264 预录环形缓冲（事件录像用）
 * @author  oysh
 * @date    2026-09-23
 *
 * ================================================================
 * 解决什么问题
 * ================================================================
 *
 * 事件录像的痛点是【事件发生时才开始录，已经晚了】—— 人走过的那 2 秒
 * 永远录不到。所以必须常备一个"最近 N 秒"的滚动缓冲，
 * 事件触发时把它倒出来，拼在正式录像之前。
 *
 * 本模块就是那个缓冲：平时持续吸收 H.264 帧，只保留最近 N 秒，
 * 触发时从【最老的 IDR】开始倒出。
 *
 * ================================================================
 * 两个容易踩的坑
 * ================================================================
 *
 * ① dump 必须从 IDR 开始
 *    MP4（以及任何播放器）都要求文件首帧是关键帧，否则开头解不出画面。
 *    缓冲里最老的帧未必是 IDR，所以要【向后找到第一个 IDR】再倒。
 *    找不到 IDR 时退化为从最老帧开始（聊胜于无，总比不录好）。
 *
 * ② 容量必须双限（帧数 + 字节）
 *    只限帧数的话，一个 4K IDR 可能有几百 KB，150 帧足以吃掉几十 MB；
 *    只限字节的话，低码率下会存下过长时间，倒出时延迟过大。
 *    所以两个上限同时生效，谁先到就按谁覆盖。
 *
 * ================================================================
 * 为什么是"深拷贝"而不是引用
 * ================================================================
 *
 * 上游给的是 H.264 码流缓冲，生命周期由上游管理（MPP 的 packet 甚至
 * 在回调返回后即失效）。缓冲要长期持有这些数据，只能拷贝。
 *
 * ★ 这里拷的是 H.264（单帧几十 KB），不是 NV12（单帧几 MB）。
 *   所以 memcpy 开销可接受 —— 每秒约 8Mbps = 1MB，占比微不足道。
 *   这也是为什么预录放在【编码之后】而不是编码之前。
 */

#ifndef PREBUF_H_
#define PREBUF_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 * 1. 默认值
 * ================================================================ */

/** 默认帧数上限（5 秒 @30fps）*/
#define PREBUF_FRAMES_DEFAULT       (150)

/** 默认字节上限（8 MB）—— 4K 下 IDR 较大，这个值留足余量 */
#define PREBUF_BYTES_DEFAULT        (8u * 1024u * 1024u)

/* ================================================================
 * 2. 类型
 * ================================================================ */

/** 预录缓冲句柄（不透明）*/
typedef struct prebuf_t prebuf_t;

/** 缓冲统计 */
typedef struct
{
    uint32_t u32_count;         /**< 当前帧数 */
    uint32_t u32_capacity;      /**< 帧数上限 */
    uint32_t u32_used_bytes;    /**< 当前占用字节 */
    uint32_t u32_max_bytes;     /**< 字节上限 */
    uint64_t u64_pushed;        /**< 累计投入帧数 */
    uint64_t u64_dropped;       /**< 因容量覆盖而丢弃的帧数 */
} prebuf_stats_t;

/**
 * @brief   倒出回调：逐帧返回缓冲内容
 * @param   p_context    调用方透传的上下文
 * @param   pu8_data     H.264 帧数据（Annex-B）
 * @param   u32_size     帧字节数
 * @param   u64_pts_us   帧时间戳（微秒）
 * @param   s32_is_key   1 = 关键帧
 * @note    ★ 数据只在本次回调期间有效，需要长期持有请自行拷贝。
 */
typedef void (*prebuf_dump_fn)(void *p_context, const uint8_t *pu8_data,
                               uint32_t u32_size, uint64_t u64_pts_us,
                               int32_t s32_is_key);

/* ================================================================
 * 3. 生命周期
 * ================================================================ */

/**
 * @brief   创建预录缓冲
 * @param   u32_max_frames  帧数上限；0 用 PREBUF_FRAMES_DEFAULT
 * @param   u32_max_bytes   字节上限；0 用 PREBUF_BYTES_DEFAULT
 * @return  成功: 句柄（须由 prebuf_destroy 释放）; 失败: NULL
 * @note    非阻塞。内部一次性分配帧节点数组（不含数据），
 *          数据在 push 时按需 malloc。
 */
prebuf_t *prebuf_create(uint32_t u32_max_frames, uint32_t u32_max_bytes);

/**
 * @brief   销毁缓冲并释放所有帧
 * @param   pst_prebuf  句柄，可为 NULL（此时直接返回）
 */
void prebuf_destroy(prebuf_t *pst_prebuf);

/* ================================================================
 * 4. 生产 / 消费
 * ================================================================ */

/**
 * @brief   推入一帧（内部深拷贝，调用后即可释放源数据）
 * @param   pst_prebuf  句柄，不可为 NULL
 * @param   pu8_data    H.264 帧数据（Annex-B），不可为 NULL
 * @param   u32_size    字节数，须 > 0。超过字节上限的帧会被拒收
 * @param   u64_pts_us  时间戳（微秒），原样保存
 * @param   s32_is_key  1 = 关键帧（决定 dump 的起点）
 * @return  0: 成功; -1: 参数错误或单帧超字节上限
 * @note    ★ 非阻塞、不加锁。调用方须自行保证同一缓冲不被多线程并发 push。
 *          （事件录像里只有一个 feed 调用点，天然满足。）
 *          ★ 容量满时自动覆盖最旧帧。
 */
int32_t prebuf_push(prebuf_t *pst_prebuf, const uint8_t *pu8_data,
                    uint32_t u32_size, uint64_t u64_pts_us, int32_t s32_is_key);

/**
 * @brief   清空缓冲（释放所有帧，但保留句柄）
 * @param   pst_prebuf  句柄，可为 NULL
 * @note    事件录像结束后调用，避免下一事件的预录里混入旧帧。
 */
void prebuf_reset(prebuf_t *pst_prebuf);

/**
 * @brief   倒出预录内容：从最老的关键帧开始逐帧回调
 * @param   pst_prebuf  句柄，不可为 NULL
 * @param   fn_cb       逐帧回调，不可为 NULL
 * @param   p_context   透传给回调
 * @return  回调的帧数；缓冲空返回 0
 * @note    ★ 倒出后缓冲【保留】，由调用方决定是否 reset。
 *          ★ 找不到关键帧时从最老帧开始（退化为非关键帧开头），
 *            此时返回的帧数仍 > 0，调用方可通过首个回调的
 *            s32_is_key 判断是否真的拿到了 IDR 起点。
 */
int32_t prebuf_dump(prebuf_t *pst_prebuf, prebuf_dump_fn fn_cb,
                    void *p_context);

/**
 * @brief   读取统计
 * @return  0: 成功; -1: 参数错误
 */
int32_t prebuf_get_stats(const prebuf_t *pst_prebuf, prebuf_stats_t *pst_out);

/**
 * @brief   查询当前帧数
 * @return  帧数；句柄为 NULL 返回 0
 */
uint32_t prebuf_get_count(const prebuf_t *pst_prebuf);

#ifdef __cplusplus
}
#endif

#endif /* PREBUF_H_ */
