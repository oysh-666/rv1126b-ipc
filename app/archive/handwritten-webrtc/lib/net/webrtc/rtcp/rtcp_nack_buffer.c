/**
 * @file    rtcp_nack_buffer.c
 * @brief   NACK 重传缓冲实现（关卡 7）
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== 数据结构：直接映射环形缓冲 ====================
 *
 *   槽位下标 = seq % slots
 *
 *   这是最朴素也最合适的结构（相当于 CPU 的 direct-mapped cache）：
 *
 *   | 操作 | 复杂度 | 说明 |
 *   |---|---|---|
 *   | 存入 | O(1) | 直接算下标 |
 *   | 取回 | O(1) | 直接算下标，比对序号 |
 *   | 淘汰 | O(1) | 无需淘汰逻辑 —— 新包直接覆盖旧槽位 |
 *
 *   ★ 为什么不用链表/红黑树：
 *     序号是【连续】的，直接映射天然把连续的包放连续的槽位。
 *     用树/链表反而引入指针开销与内存碎片，且查找更慢。
 *
 *   ⚠️ 冲突（两个相隔 slots 个的包映射到同一下标）会被覆盖 ——
 *      这正是我们想要的"只保留最近 N 个包"的语义。
 *
 * ==================== 命中判定的关键 ====================
 *
 *   存的时候要把【序号】也存进槽位，取的时候比对：
 *
 *     if (slot.valid && slot.seq == 目标 seq)  → 命中
 *     else                                     → 未命中
 *
 *   ★ 为什么只比"下标相同"不够：
 *     下标相同只说明"相差 slots 的整数倍"。比如请求 seq=15
 *     而下标 15 里躺的是 seq=271（256 个之后）——
 *     下标相同但序号不同，必须判为未命中（否则会把错误的包发出去，
 *     对端收到牛头不对马嘴的数据，只会再次 NACK，来回空转）。
 */

#include "rtcp_nack_buffer.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* ============================ 内部结构 ============================ */

/** 一个槽位的元数据 + 数据 */
typedef struct
{
    uint16_t u16_seq;       /**< 该槽位存的序号 */
    uint32_t u32_len;       /**< 包长 */
    int32_t  b_valid;       /**< 是否有效（创建后/重置后为 0）*/

    /** ★ 数据区：存【加密前】的明文 RTP 包
     *  （理由见头文件 —— 密文不能重复发送）*/
    uint8_t  au8_data[NACK_BUFFER_MAX_PACKET];

} nack_slot_t;

struct nack_buffer_t
{
    nack_slot_t          *past_slots;
    uint32_t              u32_slots;
    uint32_t              u32_used;     /**< 当前有效槽位数 */

    /** ★ 锁：发送线程写（nack_buffer_put），收包线程读（nack_buffer_get）。
     *
     *  为什么需要：
     *    put 会 memcpy 最多 1.4KB 进槽位，期间 get 若读同一槽位
     *    就会拿到"写了一半"的数据 → 发出损坏的包 →
     *    对端认证失败（SRTP 会挡下来，但这属于无谓的混乱）。
     *
     *  ★ 持锁时间：一次 memcpy（微秒级）。不涉及网络 I/O，
     *    所以不会拖慢发送线程。*/
    pthread_mutex_t       st_lock;

    nack_buffer_stats_t   st_stats;
};

/* ============================ 生命周期 ============================ */

nack_buffer_t *nack_buffer_create(uint32_t u32_slots)
{
    nack_buffer_t *pst_buf;

    if (0u == u32_slots)
    {
        return NULL;
    }

    pst_buf = (nack_buffer_t *)calloc(1, sizeof(*pst_buf));
    if (NULL == pst_buf)
    {
        return NULL;
    }

    /* ★ 一次性分配所有槽位（运行期不再 malloc）——
     *   与本项目 stream_queue / frame_pool 一致的纪律：
     *   避免运行期内存分配带来的抖动与碎片。*/
    pst_buf->past_slots = (nack_slot_t *)calloc(u32_slots,
                                                sizeof(nack_slot_t));
    if (NULL == pst_buf->past_slots)
    {
        free(pst_buf);
        return NULL;
    }

    pst_buf->u32_slots = u32_slots;

    (void)pthread_mutex_init(&pst_buf->st_lock, NULL);

    return pst_buf;
}

void nack_buffer_destroy(nack_buffer_t *pst_buf)
{
    if (NULL == pst_buf)
    {
        return;
    }

    (void)pthread_mutex_destroy(&pst_buf->st_lock);

    free(pst_buf->past_slots);
    free(pst_buf);

    return;
}

/* ============================ 存取 ============================ */

int32_t nack_buffer_put(nack_buffer_t *pst_buf, uint16_t u16_seq,
                        const uint8_t *pu8_pkt, uint32_t u32_len)
{
    nack_slot_t *pst_slot;

    if ((NULL == pst_buf) || (NULL == pu8_pkt) || (0u == u32_len))
    {
        return -1;
    }

    /* ★ 超长包直接拒收（而不是截断）——
     *   截断的包发出去对端解不开，还不如让它走"未命中"路径。*/
    if (u32_len > NACK_BUFFER_MAX_PACKET)
    {
        return -1;
    }

    /* ---- 下标 = 序号 % 槽位数 ---- */
    pst_slot = &pst_buf->past_slots[(uint32_t)u16_seq % pst_buf->u32_slots];

    (void)pthread_mutex_lock(&pst_buf->st_lock);

    /* ★ 统计"被覆盖"：本来有效且序号不同 → 这个旧包没了 */
    if ((0 != pst_slot->b_valid) && (pst_slot->u16_seq != u16_seq))
    {
        pst_buf->st_stats.u64_evicted++;
    }
    else if (0 == pst_slot->b_valid)
    {
        pst_buf->u32_used++;
    }

    (void)memcpy(pst_slot->au8_data, pu8_pkt, (size_t)u32_len);

    /* ★ 顺序很重要：先写数据，最后才写 len/seq/valid。
     *   若反过来（先置 valid），get 可能读到"valid 但数据还没写完"
     *   的槽位。这里因为持锁所以其实安全，但保持这个顺序是好习惯
     *   （万一将来改成无锁结构）。*/
    pst_slot->u32_len = u32_len;
    pst_slot->u16_seq = u16_seq;
    pst_slot->b_valid = 1;

    pst_buf->st_stats.u64_stored++;

    (void)pthread_mutex_unlock(&pst_buf->st_lock);

    return 0;
}

int32_t nack_buffer_get(nack_buffer_t *pst_buf, uint16_t u16_seq,
                        uint8_t *pu8_out, uint32_t u32_cap,
                        uint32_t *pu32_len)
{
    nack_slot_t *pst_slot;
    int32_t      s32_ret = -1;

    if ((NULL == pst_buf) || (NULL == pu8_out) || (NULL == pu32_len))
    {
        return -1;
    }

    pst_slot = &pst_buf->past_slots[(uint32_t)u16_seq % pst_buf->u32_slots];

    (void)pthread_mutex_lock(&pst_buf->st_lock);

    /* ================================================================
     * ★★ 命中判定：必须【同时】满足
     *      ① 槽位有效
     *      ② 槽位序号 == 请求序号   ← ★ 关键，不能只比下标！
     *      ③ 输出缓冲够大
     *
     * 为什么 ② 不能省：下标相同只说明"序号相差 slots 的整数倍"。
     * 请求 seq=15 时下标 15 里可能躺着 seq=271（256 包之后）——
     * 只比下标就会把【完全不同的包】发出去，对端收到后
     * 再次 NACK → 来回空转，而日志上看不出任何异常。
     * ================================================================ */
    if ((0 != pst_slot->b_valid) && (pst_slot->u16_seq == u16_seq) &&
        (pst_slot->u32_len <= u32_cap))
    {
        (void)memcpy(pu8_out, pst_slot->au8_data, (size_t)pst_slot->u32_len);
        *pu32_len = pst_slot->u32_len;
        pst_buf->st_stats.u64_hit++;
        s32_ret = 0;
    }
    else
    {
        /* ================================================================
         * ★★★ 未命中是常态（太旧/从未发过），不要当错误 ——
         *     但必须【分类】，否则"100% 未命中"无法指导修复。
         *     分类依据见头文件 nack_buffer_stats_t 的说明。
         * ================================================================ */
        pst_buf->st_stats.u64_miss++;
        pst_buf->st_stats.u16_last_miss_slot_seq   = pst_slot->u16_seq;
        pst_buf->st_stats.u32_last_miss_slot_valid =
            (uint32_t)(0 != pst_slot->b_valid);

        if (0 == pst_slot->b_valid)
        {
            pst_buf->st_stats.u64_miss_never++;
        }
        else if (pst_slot->u32_len > u32_cap)
        {
            pst_buf->st_stats.u64_miss_len++;
        }
        else
        {
            /* ★ 用模差值判断"谁更新"（序号会回绕，不能用 <）：
             *     dist = 请求 - 槽位（16 位模运算）
             *     dist 小  → 请求的序号【在槽位之后】= 请求【更新】
             *                → 说明槽位里的是更早的包 → 我们【没发过】这个请求
             *     dist 大  → 请求的序号【在槽位之前】= 请求【更旧】
             *                → 已被更新的包覆盖 → 扩容量能解决*/
            uint16_t u16_dist = (uint16_t)(u16_seq - pst_slot->u16_seq);

            if (u16_dist < 32768u)
            {
                pst_buf->st_stats.u64_miss_new++;
            }
            else
            {
                pst_buf->st_stats.u64_miss_old++;
            }
        }

        s32_ret = -2;
    }

    (void)pthread_mutex_unlock(&pst_buf->st_lock);

    return s32_ret;
}

/* ============================ 维护 ============================ */

void nack_buffer_reset(nack_buffer_t *pst_buf)
{
    uint32_t u32_i;

    if (NULL == pst_buf)
    {
        return;
    }

    (void)pthread_mutex_lock(&pst_buf->st_lock);

    /* ★ 只清 valid 标志，不 memset 整个数据区 ——
     *   数据区有 400KB，清零是浪费（valid=0 时数据不会被读）。*/
    for (u32_i = 0u; u32_i < pst_buf->u32_slots; u32_i++)
    {
        pst_buf->past_slots[u32_i].b_valid = 0;
        pst_buf->past_slots[u32_i].u32_len = 0u;
    }

    pst_buf->u32_used = 0u;

    (void)pthread_mutex_unlock(&pst_buf->st_lock);

    return;
}

void nack_buffer_evict_before(nack_buffer_t *pst_buf, uint16_t u16_before)
{
    uint32_t u32_i;

    if (NULL == pst_buf)
    {
        return;
    }

    (void)pthread_mutex_lock(&pst_buf->st_lock);

    for (u32_i = 0u; u32_i < pst_buf->u32_slots; u32_i++)
    {
        nack_slot_t *pst_slot = &pst_buf->past_slots[u32_i];

        if (0 == pst_slot->b_valid)
        {
            continue;
        }

        /* ★ 16 位回绕安全的"小于"判断：
         *   (int16_t)(slot_seq - u16_before) < 0 表示 slot_seq 在 before 之前。
         *   直接写 slot_seq < u16_before 在回绕时会判错
         *   （65535 < 0 == false，但语义上 65535 确实在 0 之前）。*/
        if ((int16_t)(pst_slot->u16_seq - u16_before) < 0)
        {
            pst_slot->b_valid = 0;
            if (pst_buf->u32_used > 0u)
            {
                pst_buf->u32_used--;
            }
        }
    }

    (void)pthread_mutex_unlock(&pst_buf->st_lock);

    return;
}

/* ============================ 观测 ============================ */

int32_t nack_buffer_get_stats(nack_buffer_t *pst_buf,
                              nack_buffer_stats_t *pst_out)
{
    if ((NULL == pst_buf) || (NULL == pst_out))
    {
        return -1;
    }

    (void)pthread_mutex_lock(&pst_buf->st_lock);
    *pst_out = pst_buf->st_stats;
    (void)pthread_mutex_unlock(&pst_buf->st_lock);

    return 0;
}

uint32_t nack_buffer_count(nack_buffer_t *pst_buf)
{
    uint32_t u32_n;

    if (NULL == pst_buf)
    {
        return 0u;
    }

    (void)pthread_mutex_lock(&pst_buf->st_lock);
    u32_n = pst_buf->u32_used;
    (void)pthread_mutex_unlock(&pst_buf->st_lock);

    return u32_n;
}
