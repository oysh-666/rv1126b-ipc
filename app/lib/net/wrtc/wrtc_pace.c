/**
 * @file    wrtc_pace.c
 * @brief   发送速率整形的纯算法实现（漏桶）
 * @author  oysh
 * @date    2026-11-02
 *
 * 设计理由与算法推导见 wrtc_pace.h 的文件头说明。
 * 本文件**刻意不 include 任何 GStreamer 头** —— 单测要在开发机上跑。
 */

#include "lib/net/wrtc/wrtc_pace.h"

#include <string.h>

/* ============================ 内部工具 ============================ */

/**
 * @brief   一个包要占用多少发送时间（微秒）
 *
 * @param   u32_size  包字节数
 * @param   u32_bps   目标码率（bps，已保证 > 0）
 * @return  该包的发送时长（us）
 *
 * ★★ 必须**先乘后除**，不能先算"每字节多少 us"再乘：
 *      bps = 1,170,000 时，每字节 = 8000000/1170000 = 6.83us，
 *      整数除法截成 **6us** ⇒ 每包偏快 12%，
 *      而误差会随包数累积 ⇒ 实际发送速率比目标高 12%，
 *      拥塞控制算出来的码率全部偏保守，形同虚设。
 *
 * ★ 用 uint64_t 计算：
 *      1500 字节 × 8 × 1000000 = 12,000,000,000 —— 超出 uint32_t（4.29e9）
 *      ⇒ 用 uint32_t 会静默截断，pacing 按一个荒谬的速率发包，
 *        而且**没有任何报错**（这才是最可怕的：看起来在跑，其实是错的）。
 *
 * ⚠️ 结果至少 1us：极低码率 + 极小包时整数除法可能得 0，
 *    那样 `u64_next_us` 永远不推进 ⇒ pacing 静默失效。
 *    `WRTC_PACE_BPS_MIN` 守着这个边界，但多一层防御不亏。
 */
static uint64_t pace_send_time_us(uint32_t u32_size, uint32_t u32_bps)
{
    uint64_t u64_us;

    u64_us = ((uint64_t)u32_size * 8u * 1000000u) / (uint64_t)u32_bps;

    return (0u != u64_us) ? u64_us : 1u;
}

/* ============================ 对外接口 ============================ */

void wrtc_pace_init(wrtc_pace_t *pst_p, uint32_t u32_bps)
{
    if (NULL == pst_p)
    {
        return;
    }

    (void)memset(pst_p, 0, sizeof(*pst_p));

    pst_p->u32_max_debt_us    = WRTC_PACE_DEBT_US_DEFAULT;
    pst_p->u32_max_backlog_us = WRTC_PACE_BACKLOG_US_DEFAULT;
    pst_p->u32_max_sleep_us   = WRTC_PACE_MAX_SLEEP_US;

    /* ★ next_us 留 0 = "从未发过包"（见头文件说明）*/
    pst_p->u32_target_bps = (u32_bps >= WRTC_PACE_BPS_MIN) ? u32_bps : 0u;

    return;
}

void wrtc_pace_set_bps(wrtc_pace_t *pst_p, uint32_t u32_bps)
{
    uint32_t u32_new;

    if (NULL == pst_p)
    {
        return;
    }

    u32_new = (u32_bps >= WRTC_PACE_BPS_MIN) ? u32_bps : 0u;

    if (u32_new == pst_p->u32_target_bps)
    {
        return;
    }

    /* ★ 只改速率，**不动** u64_next_us（理由见头文件：
     *   重置会丢掉已积累的账 ⇒ 每次调码率都突发一次）。*/
    pst_p->u32_target_bps = u32_new;

    return;
}

void wrtc_pace_reset(wrtc_pace_t *pst_p, uint64_t u64_now_us)
{
    if (NULL == pst_p)
    {
        return;
    }

    /* ★ next 设成 now 而不是 0：
     *   0 是"从未发过包"的哨兵，但 reset 之后时间轴已经变了，
     *   用 now 才能让第一个包立刻发出（不白等）。*/
    pst_p->u64_next_us       = u64_now_us;
    pst_p->u64_pkts          = 0u;
    pst_p->u64_sleep_total_us = 0u;
    pst_p->u64_sleep_max_us  = 0u;
    pst_p->u64_overshoot_cnt = 0u;

    return;
}

int32_t wrtc_pace_is_active(const wrtc_pace_t *pst_p)
{
    if (NULL == pst_p)
    {
        return 0;
    }

    return (pst_p->u32_target_bps >= WRTC_PACE_BPS_MIN) ? 1 : 0;
}

void wrtc_pace_plan(wrtc_pace_t *pst_p, uint64_t u64_now_us,
                    uint32_t u32_size, wrtc_pace_plan_t *pst_out)
{
    uint64_t u64_send_time_us;
    uint64_t u64_departure_us;
    uint64_t u64_sleep_us;

    if ((NULL == pst_p) || (NULL == pst_out))
    {
        return;
    }

    pst_out->u32_sleep_us = 0u;
    pst_out->b_paced      = 0;

    /* ---- 未启用：直通 ---- */
    if (pst_p->u32_target_bps < WRTC_PACE_BPS_MIN)
    {
        return;
    }

    pst_out->b_paced = 1;
    pst_p->u64_pkts++;

    /* ---- 0 字节包不占额度 ---- */
    if (0u == u32_size)
    {
        return;
    }

    /* ================================================================
     * ★ 第一步：欠账封顶（next 不能比 now 更早太多）
     *
     * @par 不加这一步会怎样（真实会踩的坑）
     * 稳态下上游按帧喂：一帧的 4 个包在几微秒内**同时**到达。
     * 第 1 个包：next = now + 4*T，departure = now ⇒ sleep 0
     * 第 2 个包：next 已在未来 ⇒ departure = next，sleep = T
     * 第 3 个包：sleep = 2T ...
     * 这本身是对的。但**下一帧 33ms 后才来**，此时 now 前进了，
     * 而 next 若落后于 now 就是"欠账"（允许我们立刻突发补上）。
     *
     * 欠账累积到超过 max_debt 就意味着：算法认为"我还可以立刻发很多包"，
     * 于是 sleep 恒为 0，pacing 静默失效。
     * ⇒ 把 next 抬到 `now - max_debt`，等于**主动丢弃超额欠账**，
     *   让速率重新对齐目标码率。
     *
     * ⚠️ 注意 u64_now_us 可能小于 max_debt（开机头 50ms 内），
     *    无符号减法会下溢成天文数字 ⇒ 必须先比较再相减。
     * ================================================================ */
    if (u64_now_us > (uint64_t)pst_p->u32_max_debt_us)
    {
        uint64_t u64_floor_us = u64_now_us - (uint64_t)pst_p->u32_max_debt_us;

        if (pst_p->u64_next_us < u64_floor_us)
        {
            pst_p->u64_next_us = u64_floor_us;
        }
    }

    /* ================================================================
     * ★★ 第二步：积压封顶（next 不能比 now 更晚太多）—— 对称的另一半
     *
     * @par 为什么必须有（这是本项目初版算法的真实缺陷）
     * 当上游供给快于目标码率时，`next` 每帧净增
     * `供给时长 - 目标时长`，**一路向前跑，永不收敛**：
     * @code
     *   帧 1: next - now =  57ms
     *   帧 6: next - now = 171ms      ← 单元测试用例 [⑥b] 实测值
     *   帧 60: next - now ≈ 1.7s
     * @endcode
     * 后果：包在 pacing 队列里越压越久，端到端延迟线性增长，
     * 且**没有任何机制能把它拉回来** —— 用户看到的是一块越走越慢的画面。
     *
     * @par 处置：超速，不丢包
     * 触顶说明"想发的比允许的多"。丢包会破坏 H.264 参考帧（直接花屏），
     * 而超速只是短暂超过目标码率、包仍然完整。
     * ⇒ 拉回天花板，记一次 overload（这是"上游该降码率了"的证据，
     *   由拥塞控制在更长的时间尺度上处理）。
     * ================================================================ */
    {
        uint64_t u64_ceiling_us = u64_now_us +
                                  (uint64_t)pst_p->u32_max_backlog_us;

        if (pst_p->u64_next_us > u64_ceiling_us)
        {
            pst_p->u64_next_us = u64_ceiling_us;
            pst_p->u64_overload_cnt++;
        }
    }

    /* ================================================================
     * ★ 第二步：本包该什么时候发
     *
     * `departure = max(now, next)`：
     *   · next <= now  ⇒ 落后了（或首次），立刻发
     *   · next >  now  ⇒ 还在额度用尽的区间内，等到 next
     * ================================================================ */
    u64_departure_us = (pst_p->u64_next_us > u64_now_us)
                           ? pst_p->u64_next_us
                           : u64_now_us;

    u64_sleep_us = u64_departure_us - u64_now_us;

    /* ---- 单包睡眠上限（超载保护）---- */
    if (u64_sleep_us > (uint64_t)pst_p->u32_max_sleep_us)
    {
        /* ★ 截断并记一次超载 —— 这是"上游灌得比目标码率快"的直接证据。
         *   实际会让包发得比目标速率快（牺牲整形精度），
         *   但换来的是延迟不会无限增长。库中有上限即可，不必丢包：
         *   RTP 丢包比延迟更能毁掉画面。*/
        pst_p->u64_overshoot_cnt++;
        u64_sleep_us = (uint64_t)pst_p->u32_max_sleep_us;
        u64_departure_us = u64_now_us + u64_sleep_us;
    }

    pst_out->u32_sleep_us = (uint32_t)u64_sleep_us;

    /* ---- 统计 ---- */
    pst_p->u64_sleep_total_us += u64_sleep_us;
    if (u64_sleep_us > pst_p->u64_sleep_max_us)
    {
        pst_p->u64_sleep_max_us = u64_sleep_us;
    }

    /* ================================================================
     * ★ 第三步：推进
     *
     * ★★ 用 `departure + 时长` 而不是 `now + 时长`：
     *   这样才能把"等待"计入账 —— 若用 now，等待期结束后的 now
     *   已经把那段时间吃掉了，等于白白送出一份额度，pacing 会偏快。
     * ================================================================ */
    u64_send_time_us = pace_send_time_us(u32_size, pst_p->u32_target_bps);

    pst_p->u64_next_us = u64_departure_us + u64_send_time_us;

    return;
}
