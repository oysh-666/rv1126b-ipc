/**
 * @file    gcc_send_history.c
 * @brief   发送侧记录表实现（关卡 9 步骤④前置）
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== 实现要点：为什么用"直接索引"而不是哈希 ====================
 *
 *   常规思路（哈希 + 链表 / 红黑树）在这里是**过度设计**：
 *
 *     twcc 序号是**单调递增**的（每次发包 +1），
 *     而且表容量是 2 的幂。
 *
 *     索引 = seq % 512
 *
 *   ★ 由于序号单调递增，**同一个索引上的上一个条目必然是 seq-512**。
 *     所以只要槽位里的序号和查询序号"是同一代"，就是有效记录。
 *     这是 O(1)、无内存分配、无链表指针 —— 对嵌入式最友好。
 *
 *   ⚠️ 但**序号会回绕**（16 位）。这是唯一需要小心的地方，
 *      见 `gcc_send_history_lookup()` 里的模差值判断。
 *
 * ==================== ⚠️ 本文件最容易写错的地方 ====================
 *
 *   **"同一代"的判断**。直觉写法：
 *
 *     if (槽位序号 == 查询序号) 命中;        // ✗ 错
 *
 *   为什么错：序号回绕后，**同一个序号会再次出现 512 个包之后**。
 *   如果直接比相等，会把"512 个包之前的旧记录"当成新记录。
 *
 *   ★ 正确做法：判断**差值的模**是否落在表的容量范围内。
 */

#include "gcc_send_history.h"

#include <stdio.h>
#include <string.h>

/* ============================ 生命周期 ============================ */

void gcc_send_history_init(gcc_send_history_t *pst_h)
{
    if (NULL == pst_h)
    {
        return;
    }

    memset(pst_h, 0, sizeof(*pst_h));

    return;
}

/* ============================ 写入 ============================ */

void gcc_send_history_add(gcc_send_history_t *pst_h, uint16_t u16_twcc_seq,
                          int64_t s64_departure_us, uint32_t u32_size_bytes)
{
    gcc_send_record_t *pst_slot;
    uint32_t           u32_idx;

    if (NULL == pst_h)
    {
        return;
    }

    /* ★ 索引 = 序号 % 容量。容量是 2 的幂，编译器会优化成位与。
     *   ⚠️ 但这里**不写 `& (容量-1)`** —— 万一将来把容量改成非 2 的幂，
     *      隐式位与会静默算错。显式取模更安全（编译器同样能优化）。*/
    u32_idx = (uint32_t)u16_twcc_seq % GCC_SEND_HISTORY_CAPACITY;
    pst_slot = &pst_h->ast_slots[u32_idx];

    pst_slot->u16_twcc_seq     = u16_twcc_seq;
    pst_slot->u32_size_bytes   = u32_size_bytes;
    pst_slot->s64_departure_us = s64_departure_us;
    pst_slot->b_used           = 1;

    pst_h->u32_count++;

    return;
}

/* ============================ 查询 ============================ */

int32_t gcc_send_history_lookup(gcc_send_history_t *pst_h,
                                uint16_t u16_twcc_seq,
                                int64_t *ps64_departure_us,
                                uint32_t *pu32_size_bytes)
{
    const gcc_send_record_t *pst_slot;
    uint32_t                 u32_idx;
    uint16_t                 u16_diff;

    if (NULL == pst_h)
    {
        return 0;
    }

    u32_idx  = (uint32_t)u16_twcc_seq % GCC_SEND_HISTORY_CAPACITY;
    pst_slot = &pst_h->ast_slots[u32_idx];

    /* ---- ① 槽位为空 ---- */
    if (0 == pst_slot->b_used)
    {
        pst_h->u32_miss++;
        return 0;
    }

    /* ---- ② "同一代"校验（★ 序号回绕在这里处理）----
     *
     * 计算 `u16_diff = 查询序号 - 槽位序号`（模 65536）。
     *
     * 为什么这样能判断"同一代"：
     *
     *   设表容量 C = 512。槽位上的记录是**最多 C 个包之前**写的。
     *
     *   · 如果槽位序号 == 查询序号
     *       → diff = 0 → 是刚写进去的那条 ✓
     *
     *   · 如果槽位是"更早 512 个包之前"的**同一位置**记录
     *       → 槽位序号 = 查询序号 - 512（模 65536）
     *       → diff = 512 → **正好等于容量** → 必须判为过期 ✗
     *
     *   · 如果槽位是"更晚的包"（不可能，但防御性处理）
     *       → diff 会落在 (65536-512, 65536) 附近的大值 → 过期 ✗
     *
     *   ★ 结论：`0 <= diff < 容量` 才是有效命中。
     *     取 diff < 容量（严格小于）——
     *     因为 diff == 容量 时，那个序号的数据已经被**本次写入覆盖了**。
     *
     *   ⚠️ 这是整个文件最微妙的一行。写错（比如写成 `<= 容量`）
     *      会让"512 个包前的旧记录"被当成有效数据，
     *      产出一个**错误的出发时刻** → RTT 计算全错 →
     *      加性增的 α 全错 → 码率调整幅度错乱。
     *      而系统不会崩、不会报错，只是"涨得不自然"。*/
    u16_diff = (uint16_t)(u16_twcc_seq - pst_slot->u16_twcc_seq);
    if (u16_diff >= GCC_SEND_HISTORY_CAPACITY)
    {
        pst_h->u32_stale++;
        return 0;
    }

    /* ---- ③ 填充出参 ---- */
    if (NULL != ps64_departure_us)
    {
        *ps64_departure_us = pst_slot->s64_departure_us;
    }

    if (NULL != pu32_size_bytes)
    {
        *pu32_size_bytes = pst_slot->u32_size_bytes;
    }

    pst_h->u32_hit++;

    return 1;
}

/* ============================ 时刻合理性 ============================ */

int32_t gcc_send_history_time_sane(int64_t s64_departure_us,
                                   int64_t s64_arrive_us)
{
    /* ★ 上限 10 秒。取值理由：
     *   网络上"发出到收到反馈"正常在 10~500ms。
     *   10 秒的余量很大（覆盖弱网严重丢包+重传），
     *   但又足够小 —— 万一真的错配（比如拿到了几秒前的包的时刻），
     *   超过 10 秒基本可以确定不是同一个包。*/
    const int64_t s64_MAX_SANE_GAP_US = 10 * 1000 * 1000LL;

    /* ---- 到达不可能早于出发 ---- */
    if (s64_arrive_us < s64_departure_us)
    {
        return 0;
    }

    /* ---- 间隔过大 = 错配 ---- */
    if ((s64_arrive_us - s64_departure_us) > s64_MAX_SANE_GAP_US)
    {
        return 0;
    }

    return 1;
}

/* ============================ 统计输出 ============================ */

void gcc_send_history_dump(const gcc_send_history_t *pst_h)
{
    if (NULL == pst_h)
    {
        return;
    }

    /* ★ miss 多说明表太小或序号跳跃；
     *   stale 多说明反馈回来得太晚（网络 RTT 大 / 浏览器反馈攒太久）。*/
    (void)printf("[send_history] added=%u hit=%u miss=%u stale=%u\n",
                 pst_h->u32_count, pst_h->u32_hit, pst_h->u32_miss,
                 pst_h->u32_stale);

    return;
}
