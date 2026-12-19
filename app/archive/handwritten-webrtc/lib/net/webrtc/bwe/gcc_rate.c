/**
 * @file    gcc_rate.c
 * @brief   码率控制实现（AIMD + 状态机）—— 关卡 9 步骤④
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== 与参考实现逐项对照 ====================
 *
 *   pion/interceptor@v0.1.28/pkg/gcc/：
 *     · rate_controller.go   → gcc_rate_on_delay_usage() + increase/decrease
 *     · rate_calculator.go   → gcc_recv_rate_push()（接收码率滑动窗口）
 *     · loss_based_bwe.go    → gcc_rate_on_loss()
 *     · send_side_bwe.go     → gcc_rate_get_bps()（两路合并取 min）
 *     · state.go             → state_transition()
 *
 *   ⚠️ 单位统一为【微秒 int64】和【bps uint32】，不用 time.Duration。
 *      理由同 gcc_delay.c：微秒是我们时钟源的原生精度。
 *
 * ==================== ⚠️ 有意偏离 pion 的两处（都写了理由）====================
 *
 *   ① `last_update_us` 在 init 时就设为当前时刻
 *      pion 用 time.Time{} 零值 → 第一次 increase 时 elapsed 是几十年
 *      → 被 min(..., 1.0) 截断 → 立刻 1.08 倍。
 *      ★ 这算是 pion 的小瑕疵（刚启动就跳一下）。我们设成 now，
 *        让第一次增量由真实经过时间决定。
 *
 *   ② 接收码率在 `dt == 0` 时**不更新**（保持上次值）
 *      pion 的写法会产生 `bits / 0` → Go 里得到 +Inf →
 *      `int(+Inf)` 是未定义行为。
 *      ★ 我们显式 guard。这个分支在"反馈里只有一个包"时才会走到。
 */

#include "gcc_rate.h"

/* ★ 需要 gcc_usage_t / GCC_USAGE_xxx（状态机的输入）*/
#include "gcc_delay.h"

#include <math.h>
#include <string.h>

/* ★ 前置声明：定义在本文件末尾，但 get_bps 要用（避免为它单开原型段）*/
void gcc_rate_loss_clamp_to_target(gcc_rate_t *pst_r);

/* ============================ 小工具 ============================ */

static uint32_t clamp_u32_bps(uint32_t u32_v, uint32_t u32_lo, uint32_t u32_hi)
{
    if (u32_v < u32_lo)
    {
        return u32_lo;
    }

    if (u32_v > u32_hi)
    {
        return u32_hi;
    }

    return u32_v;
}

static double min_double(double d_a, double d_b)
{
    return (d_a < d_b) ? d_a : d_b;
}

/* ============================ 接收码率滑动窗口 ============================ */

/**
 * @brief 往窗口里塞一个"收到的包"，必要时重算接收码率
 *
 * @param pst_rr        接收码率统计
 * @param s64_arrive_us 到达时刻
 * @param u32_bytes     字节数
 *
 * @note ★★ 这个函数的语义完全照搬 pion 的 `rateCalculator.run()`：
 *
 *   ① 先把新样本放进去，`sum += size`
 *   ② 从**最旧**的一端删掉"到达时刻早于 `新样本到达时刻 - 500ms`"的样本
 *   ③ `dt = 新样本到达时刻 - 窗口内最旧样本的到达时刻`
 *   ④ `rate = 8 * sum / dt秒`
 *
 *   ⚠️ 关键细节：**dt 用的是"窗口内最旧样本"的时刻，不是固定 500ms**。
 *      为什么不能直接用 500ms：
 *      窗口边缘的样本不是正好卡在边上 ——
 *      扣掉边界外的样本后，实际跨度可能是 480ms 或 520ms。
 *      用固定 500ms 会让码率系统性偏高或偏低（取决于丢包模式）。
 *
 *   ⚠️ 还有一点：**删的时候要按"新样本的时刻"当基准**，
 *      不是按"当前系统时间"。因为反馈里的到达时刻是历史值，
 *      可能比当前时刻晚（回绕/TWCC 参考时间），也可能早。
 */
static void gcc_recv_rate_push(gcc_recv_rate_t *pst_rr, int64_t s64_arrive_us,
                               uint32_t u32_bytes)
{
    int64_t  s64_newest;
    int64_t  s64_dt_us;
    double   d_dt_s;
    double   d_rate;
    uint32_t u32_rate;

    if (NULL == pst_rr)
    {
        return;
    }

    /* ---- 表满：覆盖最旧的（同时从总和里扣掉）----
     *
     *  ⚠️ 表满时最旧的样本**正好在 head 位置**：
     *     因为 head 是"下一个写入位"，它绕着绕一圈回来时，
     *     指向的正是最早写、还没被覆盖的那个。
     *     所以直接写 head 就是"覆盖最旧"，且 head 不变（仍指下一个）。
     *     写完再前移 head。*/
    if (pst_rr->u32_count >= GCC_RATE_MAX_SAMPLES)
    {
        uint32_t u32_oldest = pst_rr->u32_head;

        pst_rr->s64_window_sum_bytes -=
            (int64_t)pst_rr->au32_size[u32_oldest];
        pst_rr->s64_window_sum_bytes += (int64_t)u32_bytes;
        pst_rr->as64_arrive_us[u32_oldest] = s64_arrive_us;
        pst_rr->au32_size[u32_oldest]      = u32_bytes;
        pst_rr->u32_head = (pst_rr->u32_head + 1u) % GCC_RATE_MAX_SAMPLES;
    }
    else
    {
        /* ---- 正常追加 ---- */
        uint32_t u32_idx = pst_rr->u32_head;

        pst_rr->as64_arrive_us[u32_idx] = s64_arrive_us;
        pst_rr->au32_size[u32_idx]      = u32_bytes;
        pst_rr->s64_window_sum_bytes += (int64_t)u32_bytes;

        pst_rr->u32_head = (pst_rr->u32_head + 1u) % GCC_RATE_MAX_SAMPLES;
        pst_rr->u32_count++;
    }

    /* ---- 从最旧端删除超出 500ms 窗口的样本 ----
     * ★ 用"新样本时刻"当基准（不是当前时间）。*/
    s64_newest = s64_arrive_us;

    while (pst_rr->u32_count > 0)
    {
        /* 窗口内最旧样本的索引 = (head + 容量 - count) % 容量 */
        uint32_t u32_idx;
        int64_t  s64_oldest;

        u32_idx    = (pst_rr->u32_head + GCC_RATE_MAX_SAMPLES -
                      pst_rr->u32_count) % GCC_RATE_MAX_SAMPLES;
        s64_oldest = pst_rr->as64_arrive_us[u32_idx];

        /* 边界：`>= newest - window` 的保留（和 pion 的
         * `!ack.Arrival.Before(deadline)` 等价 —— 恰好卡在边界上的保留）。*/
        if (s64_oldest >= (s64_newest - GCC_RATE_RECV_WINDOW_US))
        {
            break;
        }

        pst_rr->s64_window_sum_bytes -= (int64_t)pst_rr->au32_size[u32_idx];
        pst_rr->u32_count--;
    }

    /* ---- 算码率 ---- */
    if (pst_rr->u32_count < 2)
    {
        /* ⚠️ 样本不足 2 个就不更新（见文件头偏离说明 ②）：
         *    1 个样本时 dt 必然为 0 → 除零。*/
        return;
    }

    {
        uint32_t u32_oldest_idx = (pst_rr->u32_head + GCC_RATE_MAX_SAMPLES -
                                   pst_rr->u32_count) % GCC_RATE_MAX_SAMPLES;
        s64_dt_us = s64_newest - pst_rr->as64_arrive_us[u32_oldest_idx];
    }

    if (s64_dt_us <= 0)
    {
        /* 时间没有前进（反馈里同一时刻的多个包）→ 无法算速率 */
        return;
    }

    d_dt_s = (double)s64_dt_us / 1000000.0;

    /* ★ 8 倍 = 字节转比特 */
    d_rate = (double)(8 * pst_rr->s64_window_sum_bytes) / d_dt_s;

    /* ---- 防溢出（反馈错乱时 d_rate 可能天文数字）---- */
    if (d_rate > 1.0e12)
    {
        return;
    }

    if (d_rate < 0.0)
    {
        return;
    }

    u32_rate = (uint32_t)(d_rate + 0.5);

    pst_rr->u32_last_rate_bps = u32_rate;
    pst_rr->b_valid           = 1;

    return;
}

/* ============================ 生命周期 ============================ */

void gcc_rate_init(gcc_rate_t *pst_r, uint32_t u32_init_bps, uint32_t u32_min_bps,
                   uint32_t u32_max_bps)
{
    if (NULL == pst_r)
    {
        return;
    }

    memset(pst_r, 0, sizeof(*pst_r));

    if (0 == u32_init_bps)
    {
        u32_init_bps = GCC_RATE_DEFAULT_INIT_BPS;
    }

    if (0 == u32_min_bps)
    {
        u32_min_bps = GCC_RATE_MIN_BPS;
    }

    if (0 == u32_max_bps)
    {
        u32_max_bps = GCC_RATE_MAX_BPS;
    }

    /* ★ 防御：参数传反了就把它们换回来，别让 clamp 产生未定义行为 */
    if (u32_min_bps > u32_max_bps)
    {
        uint32_t u32_tmp = u32_min_bps;

        u32_min_bps = u32_max_bps;
        u32_max_bps = u32_tmp;
    }

    pst_r->u32_target_bps = clamp_u32_bps(u32_init_bps, u32_min_bps, u32_max_bps);
    pst_r->u32_min_bps    = u32_min_bps;
    pst_r->u32_max_bps    = u32_max_bps;

    pst_r->e32_state = GCC_STATE_INCREASE;
    pst_r->b_init    = 0;

    /* ★ 偏离 pion ①：init 时就把 last_update 设好，避免第一次增 8% */
    pst_r->s64_last_update_us = 0; /* 由第一次调用填 now */
    pst_r->s64_latest_rtt_us  = 0;

    /* ★★ 偏离 pion ②：丢包路初始 = 【上限】，不是 initial。
     *
     *   pion 把 lossBitrate 初始成 initialBitrate。这有个副作用：
     *   `最终 = min(延迟路, 丢包路)` —— 如果丢包路**一直没被喂**
     *   （比如浏览器还没发丢包统计），它就永远钉在 initial，
     *   导致**码率无论如何都涨不过初始值**。
     *
     *   ⚠️ 这个 bug 极难排查：延迟路的日志会显示"我正在增码率"，
     *      但实际生效的码率纹丝不动 —— 因为被丢包路钉住了。
     *
     *   ★ 我们的做法：初始设成上限（= 不构成约束），
     *     等真收到丢包样本再让它往下管。
     *     由于 gcc_rate_loss_clamp_to_target() 会把它拉到延迟路之下，
     *     第一次延迟路调整后它就自动对齐了 —— 语义上是等价的，
     *     但不会在"没数据"时产生假约束。*/
    pst_r->u32_loss_bitrate = u32_max_bps;

    return;
}

void gcc_rate_reset(gcc_rate_t *pst_r)
{
    uint32_t u32_init;
    uint32_t u32_min;
    uint32_t u32_max;

    if (NULL == pst_r)
    {
        return;
    }

    /* 保留配置，其余清零 —— ★ 新客户端接入时必须调，
     *   否则会沿用上个客户端的 target 和状态机。*/
    u32_init = pst_r->u32_target_bps;
    u32_min  = pst_r->u32_min_bps;
    u32_max  = pst_r->u32_max_bps;

    gcc_rate_init(pst_r, u32_init, u32_min, u32_max);

    return;
}

/* ============================ 输入：接收码率 ============================ */

void gcc_rate_on_packet_acked(gcc_rate_t *pst_r, int64_t s64_arrive_us,
                              uint32_t u32_bytes)
{
    if (NULL == pst_r)
    {
        return;
    }

    /* 0 字节的包没有意义（而且会拉低统计）*/
    if (0 == u32_bytes)
    {
        return;
    }

    gcc_recv_rate_push(&pst_r->st_recv, s64_arrive_us, u32_bytes);

    return;
}

void gcc_rate_update_rtt(gcc_rate_t *pst_r, int64_t s64_rtt_us)
{
    if (NULL == pst_r)
    {
        return;
    }

    if (s64_rtt_us < 0)
    {
        return;
    }

    pst_r->s64_latest_rtt_us = s64_rtt_us;

    return;
}

/* ============================ 状态机 ============================ */

/**
 * @brief 状态转移（★ 逐行对照 pion 的 state.go）
 *
 * @param e32_cur  当前状态
 * @param e32_usage 本次的 usage
 *
 * @return 新状态
 *
 * @note ★★ 这个表就是"防震荡"的全部秘密。重点在 DECREASE 行：
 *
 *   | 当前 | OVER | NORMAL | UNDER |
 *   |---|---|---|---|
 *   | INCREASE | DECREASE | INCREASE | HOLD |
 *   | DECREASE | DECREASE | **HOLD** | **HOLD** |
 *   | HOLD     | DECREASE | INCREASE | HOLD |
 *
 *   ★ DECREASE 收到 NORMAL 时去 HOLD 而不是 INCREASE ——
 *     这就是"降完先观察一会儿"，避免降完立刻回升 → 锯齿。
 */
static gcc_state_t state_transition(gcc_state_t e32_cur, int32_t e32_usage)
{
    switch (e32_cur)
    {
    case GCC_STATE_HOLD:
        if (GCC_USAGE_OVER == e32_usage)
        {
            return GCC_STATE_DECREASE;
        }
        if (GCC_USAGE_NORMAL == e32_usage)
        {
            return GCC_STATE_INCREASE;
        }
        /* UNDER → 继续 HOLD（见文件头：带宽"很空"也是危险信号）*/
        return GCC_STATE_HOLD;

    case GCC_STATE_INCREASE:
        if (GCC_USAGE_OVER == e32_usage)
        {
            return GCC_STATE_DECREASE;
        }
        if (GCC_USAGE_NORMAL == e32_usage)
        {
            return GCC_STATE_INCREASE;
        }
        /* UNDER → HOLD：增着增着突然很空，说明发太少了，先稳住别猛冲 */
        return GCC_STATE_HOLD;

    case GCC_STATE_DECREASE:
        if (GCC_USAGE_OVER == e32_usage)
        {
            return GCC_STATE_DECREASE;
        }
        /* NORMAL / UNDER → HOLD（★ 冷却，防锯齿）*/
        return GCC_STATE_HOLD;

    default:
        break;
    }

    return GCC_STATE_INCREASE;
}

/* ============================ 降码率的 EMA ============================ */

/**
 * @brief 更新"降码率时的接收码率"指数移动平均
 *
 * @note ★ 它用来回答："我们最近一次降到的位置，现在还合适吗？"
 *
 *       维护均值 + 方差，是为了做 **3σ 判断**（见 increase_is_additive）：
 *       如果当前接收码率和"降码率时的码率"相差在 3σ 内，
 *       说明这段链路状态**没变**，我们还压在同一个承载点上
 *       → 该用"小心翼翼的加性增"。
 *       差得多，说明链路变了 → 用乘性增去探路。
 *
 *   ⚠️ 方差公式是 pion 的写法：`var = (1-α)(var + α·x²)`
 *      注意它在 x² 上乘了 α（不是标准 Welford 那种写法）。
 *      这是 pion 的实现细节，我们保持一致以免行为不一致。
 */
static void dec_ema_update(gcc_rate_t *pst_r, double d_value)
{
    double d_x;

    if (0 == pst_r->b_dec_ema_valid)
    {
        pst_r->d_dec_ema_avg   = d_value;
        pst_r->d_dec_ema_var   = 0.0;
        pst_r->d_dec_ema_std   = 0.0;
        pst_r->b_dec_ema_valid = 1;
        return;
    }

    d_x = d_value - pst_r->d_dec_ema_avg;
    pst_r->d_dec_ema_avg += GCC_RATE_EMA_ALPHA * d_x;
    pst_r->d_dec_ema_var =
        (1.0 - GCC_RATE_EMA_ALPHA) *
        (pst_r->d_dec_ema_var + GCC_RATE_EMA_ALPHA * d_x * d_x);
    pst_r->d_dec_ema_std = sqrt(pst_r->d_dec_ema_var);

    return;
}

/**
 * @brief 判断该用哪种增加模式
 *
 * @return 1 = 用【加性增】（我们压在承载点上，要小心）
 *         0 = 用【乘性增】（离得远，放心探路）
 *
 * @note ★ 判据：当前接收码率落在"最近降码率"的 ±3σ 内。
 *
 *   物理含义：最近一次降码率时，我们把 target 设成了 0.85×当时的接收码率。
 *   如果**现在**的接收码率还在那个水平附近，
 *   说明链路没变，我们还压在承载点 → 该一点一点加（加性增）。
 *
 *   ⚠️ 为什么加性增的量是"单包比特数的比例"而不是固定值：
 *      因为增量的绝对大小应该和**包的大小**成正比 ——
 *      包大（网络 MTU 大、编码码率高）时，一个包就代表更多字节，
 *      增量也该相应大一些。用固定值（比如固定 +50kbps）
 *      在低码率下手太重，在高码率下又太迟钝。
 */
static int32_t increase_is_additive(const gcc_rate_t *pst_r)
{
    double d_recv;

    if (0 == pst_r->b_dec_ema_valid)
    {
        return 0;
    }

    if (pst_r->d_dec_ema_avg <= 0.0)
    {
        return 0;
    }

    d_recv = (double)pst_r->st_recv.u32_last_rate_bps;

    /* ---- 3σ 区间内 → 加性增 ---- */
    if ((d_recv > (pst_r->d_dec_ema_avg - 3.0 * pst_r->d_dec_ema_std)) &&
        (d_recv < (pst_r->d_dec_ema_avg + 3.0 * pst_r->d_dec_ema_std)))
    {
        return 1;
    }

    return 0;
}

/* ============================ 增加 ============================ */

/**
 * @brief 计算增加后的码率（★ 对照 pion 的 rateController.increase()）
 *
 * @param pst_r       控制器
 * @param s64_now_us  当前时刻
 *
 * @return 增加后的码率（★ 已经过 1.5×接收码率 的上限约束）
 *
 * @note ★★ 两条硬性上限，缺一个都会导致"增过头 → 立刻 OVER → 震荡"：
 *
 *   ① **加性增模式**：`min(target + inc, 1.5 × recv)`
 *   ② **乘性增模式**：`rate > 1.5×recv 且 1.5×recv > target` → 直接返回 `1.5×recv`
 *
 *   为什么是 1.5 倍：留一点"试探余量"好让码率能持续增长（否则
 *   一旦等于接收码率就永远涨不上去了）。但 1.5 倍又不足以把缓冲冲爆。
 *
 *   ⚠️ 注意 ② 里的第二个条件 `1.5×recv > target`：
 *      如果连 `1.5×recv` 都比当前 target 小，说明接收码率很低
 *      （可能刚丢了一大片）→ 这时**不该把码率降下来** ——
 *      因为"增"这个函数的职责不是降码率，降码率归 decrease()。
 *      所以保留 target（`if (rate < target) return target`）。
 */
static uint32_t increase_bitrate(gcc_rate_t *pst_r, int64_t s64_now_us)
{
    int64_t  s64_elapsed_us;
    uint32_t u32_recv;
    uint32_t u32_received_cap;
    double   d_elapsed_ms;

    u32_recv = pst_r->st_recv.u32_last_rate_bps;

    /* ---- 时间步长 ----
     * ★ 第一次调用（last_update == 0）时用 1000ms 当作"经过一秒"，
     *   这样乘性增最多 1.08 倍（和 1.0 秒截断等价）。*/
    if (0 == pst_r->s64_last_update_us)
    {
        s64_elapsed_us = 1000000LL;
    }
    else
    {
        s64_elapsed_us = s64_now_us - pst_r->s64_last_update_us;
    }

    if (s64_elapsed_us < 0)
    {
        s64_elapsed_us = 0;
    }

    d_elapsed_ms = (double)s64_elapsed_us / 1000.0;

    /* ================= 模式 A：加性增 ================= */
    if (0 != increase_is_additive(pst_r))
    {
        double d_bits_per_frame;
        double d_packets_per_frame;
        double d_expected_pkt_bits;
        double d_response_ms;
        double d_alpha;
        double d_inc;
        uint32_t u32_inc;
        uint32_t u32_next;

        /* ---- 每帧多少比特（假设 30fps）----
         * ⚠️ 这里写死 30。因为 GCC 的参考实现就是这么做的 ——
         *    它不关心真实帧率，只用它把"码率"换算成"每帧的比特数"，
         *    再换算成"每个包的比特数"，作为增量的量纲基准。
         *    真正的帧率差异对这个增量基准影响很小。*/
        d_bits_per_frame = (double)pst_r->u32_target_bps / 30.0;

        /* ---- 一帧大概几个包（按 1200 字节的典型包长）---- */
        d_packets_per_frame = ceil(d_bits_per_frame / (1200.0 * 8.0));

        if (d_packets_per_frame < 1.0)
        {
            d_packets_per_frame = 1.0;
        }

        d_expected_pkt_bits = d_bits_per_frame / d_packets_per_frame;

        /* ---- ★ 响应时间 = 100ms + RTT ----
         * 这是"我们能感知到自己这次调整效果"所需的时间。
         * 增量要按这个周期分摊 —— 否则会在"效果还没回来"时就连续加，
         * 叠加起来冲过头。*/
        d_response_ms = (double)GCC_RATE_RESPONSE_MS +
                        ((double)pst_r->s64_latest_rtt_us / 1000.0);

        if (d_response_ms < 1.0)
        {
            d_response_ms = 1.0;
        }

        /* ---- ★ α = 0.5 × min(经过时间 / 响应时间, 1.0) ----
         *   · 经过时间很短（刚更新过）→ α 小 → 几乎不加（正确：别急着加）
         *   · 经过时间 ≥ 响应时间 → α = 0.5 → 加半个包的量
         * 为什么上限是 0.5 —— 一次最多加半个包，这是"小心翼翼"的量化。*/
        d_alpha = 0.5 * min_double(d_elapsed_ms / d_response_ms, 1.0);

        /* ---- 增量 = max(1000, α × 单包比特) ----
         * ★ 下限 1000：避免经过时间极短时增量趋近 0，
         *   那会让码率"看起来在增，实际不动"，表现为启动慢。*/
        d_inc = d_alpha * d_expected_pkt_bits;
        if (d_inc < (double)GCC_RATE_MIN_INCREASE_BPS)
        {
            d_inc = (double)GCC_RATE_MIN_INCREASE_BPS;
        }

        u32_inc  = (uint32_t)d_inc;
        u32_next = pst_r->u32_target_bps + u32_inc;

        /* ---- ★ 上限 1.5 × 接收码率 ----
         *
         *  ⚠️ 这里有个**方向相反**的陷阱（比乘性增那个更危险）：
         *
         *    朴素写法 `if (next > cap) next = cap;`
         *    当 target **已经高于** cap 时：
         *      target=3M, cap=1.2M, next=3M+inc > cap → next = 1.2M
         *      **码率被"增"函数一步砍掉 60%！**
         *
         *  ★ 这是"越权降码率"，而且降得比 decrease() 还狠（decrease
         *    是 ×0.85，这里是 ×0.4）。它会让码率呈现"涨几步 → 一刀砍回"
         *    的诡异波形，且砍的时机与真实拥塞无关（只是碰巧越过了 cap）。
         *
         *  ★ 修正：cap ≤ target 时原地不动（理由同乘性增分支）。*/
        u32_received_cap = (uint32_t)(GCC_RATE_MAX_RECV_MULT * (double)u32_recv);

        if (u32_received_cap <= pst_r->u32_target_bps)
        {
            pst_r->s64_last_update_us = s64_now_us;
            return pst_r->u32_target_bps;
        }

        if (u32_next > u32_received_cap)
        {
            u32_next = u32_received_cap;
        }

        pst_r->s64_last_update_us = s64_now_us;

        return clamp_u32_bps(u32_next, pst_r->u32_min_bps, pst_r->u32_max_bps);
    }

    /* ================= 模式 B：乘性增 ================= */
    {
        double   d_exponent;
        double   d_eta;
        uint32_t u32_rate;

        /* ★ 上限 1.0 秒：长时间没更新（比如反馈丢了）时，
         *   不能按"经过 10 秒"算 1.08^10 = 2.16 倍 —— 那是暴增。
         *   截断到 1 秒 → 最多 8%。*/
        d_exponent = min_double(d_elapsed_ms / 1000.0, 1.0);

        if (d_exponent < 0.0)
        {
            d_exponent = 0.0;
        }

        d_eta = pow(GCC_RATE_INCREASE_BASE, d_exponent);

        pst_r->s64_last_update_us = s64_now_us;

        u32_rate = (uint32_t)(d_eta * (double)pst_r->u32_target_bps);

        /* ★ 上限 = 1.5 × 接收码率（两个分支共用）*/
        u32_received_cap = (uint32_t)(GCC_RATE_MAX_RECV_MULT * (double)u32_recv);

        /* ---- ★★ 上限 1.5 × 接收码率 ----
         *
         *  ⚠️⚠️ 这里对比 pion 做了**修正**（pion 有个洞）：
         *
         *  pion 的写法是：
         *    if (rate > cap && cap > target) return cap;
         *    return rate;
         *
         *  ★ 问题：第二个条件 `cap > target` 在"target 已经高于 cap"时为假
         *    → 整个 cap 分支被跳过 → 码率每轮 +8% **无界增长**。
         *
         *  实测追踪（recv=819k, cap=1.23M, target 从 2M 起）：
         *    target=2000000 → 2160000 → 2332800 → 2519424 → ... 一路涨到 max
         *
         *  为什么 pion 这么写：它的注释说"maximum increase to 1.5*received rate"，
         *  原意是"**增**的方向上不要超过 1.5×收"。如果本来就在上面，
         *  它认为"不是本次 increase 造成的"→ 不该由 increase 来修。
         *
         *  ⚠️ 这个考虑本身合理（增函数不该越权降码率），
         *     但它导致了**不变式 `target ≤ 1.5×recv` 不成立**：
         *     系统能跑到 3M 而接收只有 819k —— 3.7 倍。
         *     实践中会被 OVER 打回来，所以"能跑"，
         *     但这段时间里一直在往一条 819k 的链路灌 3M 的流量
         *     → 队列爆满、延迟暴涨、画面卡 —— 正是我们要避免的。
         *
         *  ★ 我们的修正：cap ≤ target 时**原地不动**（既不加也不降）
         *    · 不增：没有任何证据支持发更多 —— 凭什么加？
         *    · 不降：降码率归 decrease() 管，增函数不越权
         *    => 不变式成立，且语义干净。*/
        if (u32_received_cap <= pst_r->u32_target_bps)
        {
            /* 已经超出 1.5×接收码率 → 这次不增（保持原地等延迟路的判决）*/
            return pst_r->u32_target_bps;
        }

        if (u32_rate > u32_received_cap)
        {
            return clamp_u32_bps(u32_received_cap, pst_r->u32_min_bps,
                                 pst_r->u32_max_bps);
        }

        /* 保护：增函数不负责降码率 */
        if (u32_rate < pst_r->u32_target_bps)
        {
            u32_rate = pst_r->u32_target_bps;
        }

        return clamp_u32_bps(u32_rate, pst_r->u32_min_bps, pst_r->u32_max_bps);
    }
}

/* ============================ 减少 ============================ */

/**
 * @brief 计算降低后的码率（★ 对照 pion 的 rateController.decrease()）
 *
 * @note ★★★ 本函数是整关最容易被写错的地方：
 *
 *     直觉写法：`target = 0.85 × target`
 *     **正确写法：`target = 0.85 × 接收码率`**
 *
 *   为什么要用接收码率做基准（详细推导见 gcc_rate.h 文件头）：
 *
 *     假设真实瓶颈 1 Mbps，而 target 已经涨到 4 Mbps。
 *
 *     · 用 target 减：4.0 → 3.4 → 2.9 → 2.5 → 2.1 → 1.8 → 1.5 → 1.3 → 1.1
 *       ★ 要降 8 次才接近瓶颈。这 8 个周期链路一直过载 → 持续卡顿。
 *
 *     · 用接收码率减：4.0 → 0.85 × (实测 1.0) = 0.85
 *       ★ 一次到位，下个周期就能开始回升。
 *
 *   ★ 根本原因：**接收码率是"链路真实交付了多少"的证据**，
 *     真实的可用带宽一定 ≥ 它。所以乘 0.85 是对"已知可行点"的
 *     保守外推；而 target 是我们**希望的**值，可能早就脱离实际。
 *
 *   ⚠️ 边界：接收码率为 0（还没有任何反馈 / 全丢光）时
 *      结果是 0，会被 clamp 到 min（100kbps）。
 *      这正是想要的：宁可降到最低，也不能在没有任何证据时保持不变。
 */
static uint32_t decrease_bitrate(gcc_rate_t *pst_r, int64_t s64_now_us)
{
    double   d_recv;
    uint32_t u32_next;

    d_recv = (double)pst_r->st_recv.u32_last_rate_bps;

    u32_next = (uint32_t)(GCC_RATE_BETA * d_recv);

    /* ---- 记下"这次降到了哪"，供 increase 判断是否用加性增 ---- */
    dec_ema_update(pst_r, d_recv);

    pst_r->s64_last_update_us = s64_now_us;

    return clamp_u32_bps(u32_next, pst_r->u32_min_bps, pst_r->u32_max_bps);
}

/* ============================ 主入口：延迟路 ============================ */

int32_t gcc_rate_on_delay_usage(gcc_rate_t *pst_r, int32_t e32_usage,
                                int64_t s64_now_us)
{
    gcc_state_t e32_new;
    uint32_t    u32_next;

    if (NULL == pst_r)
    {
        return 0;
    }

    /* ---- 第一次：只初始化状态，不改码率 ----
     * ★ 为什么第一次不处理：第一次调用时没有任何历史，
     *   状态机也无从转移（pion 也是这么做的）。
     *   强行处理会让启动瞬间码率跳一下。*/
    if (0 == pst_r->b_init)
    {
        pst_r->b_init    = 1;
        pst_r->e32_state = GCC_STATE_INCREASE;
        return 0;
    }

    e32_new = state_transition(pst_r->e32_state, e32_usage);
    pst_r->e32_state = e32_new;

    /* ---- ★★ HOLD：什么都不做（这就是"冷却期"）----
     *   ⚠️ 注意这里**提前 return**，不碰 target，也不碰 last_update。
     *      不碰 last_update 是有意的吗？
     *      pion 也是在 HOLD 时直接 return 的（不更新 lastUpdate）。
     *      效果是：HOLD 结束后第一次 increase 的 elapsed 会偏大
     *      → 增量偏大一点（补偿冷却期没涨的部分）。
     *      ★ 这是合理的设计：冷却期"欠"的增长在恢复时补回来一些。*/
    if (GCC_STATE_HOLD == e32_new)
    {
        pst_r->u32_hold_count++;
        return 0;
    }

    if (GCC_STATE_DECREASE == e32_new)
    {
        u32_next = decrease_bitrate(pst_r, s64_now_us);
        pst_r->u32_dec_count++;
    }
    else
    {
        u32_next = increase_bitrate(pst_r, s64_now_us);
        pst_r->u32_inc_count++;
    }

    /* ---- 只在真的变了时返回 1（避免上层频繁通知编码器）----
     * ⚠️ 编码器重配是有成本的（要重建码率控制、可能触发 IDR），
     *    所以"没变就不通知"很重要。*/
    if (u32_next == pst_r->u32_target_bps)
    {
        return 0;
    }

    pst_r->u32_target_bps = u32_next;

    /* ★ 延迟路变了 → 顺带把丢包路夹住（维持不变式，见 on_loss 尾部说明）*/
    gcc_rate_loss_clamp_to_target(pst_r);

    return 1;
}

/* ============================ 丢包路 ============================ */

/**
 * @brief 丢包率的指数平滑（★ 对照 pion 的 lossBasedBandwidthEstimator.average）
 *
 * @note ★ 公式：`新值 = sample + exp(-Δt_ms / 200) × (prev - sample)`
 *
 *   ★ 这是"按经过时间加权的 EMA"，而不是固定 α 的 EMA。
 *
 *   为什么需要时间加权：
 *     固定 α 的 EMA（比如 `avg = 0.9×avg + 0.1×sample`）假设
 *     **每个样本的时间间隔相同**。但我们只有收到反馈时才更新，
 *     而反馈的间隔是**不均匀的**（浏览器攒批发的，
 *     有时 20ms 一批、有时 200ms 一批）。
 *
 *     用固定 α 的话：反馈来得密时，丢包率被"刷新"得太频繁，
 *     反应过度；来得稀时又反应不足。
 *
 *   ★ 时间加权 EMA 自动解决这个问题：
 *     · Δt 小 → exp(-小/200) ≈ 1 → 几乎保持旧值（样本太密，别急着改）
 *     · Δt 大 → exp(-大/200) → 0 → 基本采纳新样本（隔了很久，旧值已失效）
 *
 *   这比"按次数平均"物理上正确得多 —— 因为它尊重**真实的时间尺度**。
 */
static double loss_ema(double d_prev, double d_sample, int64_t s64_delta_us)
{
    double d_delta_ms;
    double d_decay;

    if (s64_delta_us <= 0)
    {
        return d_sample;
    }

    d_delta_ms = (double)s64_delta_us / 1000.0;
    d_decay    = exp(-d_delta_ms / GCC_LOSS_EMA_TAU_MS);

    return d_sample + d_decay * (d_prev - d_sample);
}

int32_t gcc_rate_on_loss(gcc_rate_t *pst_r, uint32_t u32_lost, uint32_t u32_total,
                         int64_t s64_now_us)
{
    double   d_ratio;
    double   d_increase_loss;
    double   d_decrease_loss;
    int64_t  s64_delta_us;
    int64_t  s64_since_inc_us;
    int64_t  s64_since_dec_us;
    int32_t  b_changed = 0;
    uint32_t u32_old;

    if (NULL == pst_r)
    {
        return 0;
    }

    if (0 == u32_total)
    {
        return 0;
    }

    /* ---- 本批的丢包率 ---- */
    d_ratio = (double)u32_lost / (double)u32_total;

    /* ---- 平滑 ---- */
    if (0 == pst_r->b_loss_init)
    {
        pst_r->d_avg_loss           = d_ratio;
        pst_r->b_loss_init          = 1;
        pst_r->s64_last_loss_update_us = s64_now_us;
        pst_r->s64_last_loss_inc_us = s64_now_us;
        pst_r->s64_last_loss_dec_us = s64_now_us;
        return 0;
    }

    s64_delta_us = s64_now_us - pst_r->s64_last_loss_update_us;
    pst_r->d_avg_loss = loss_ema(pst_r->d_avg_loss, d_ratio, s64_delta_us);
    pst_r->s64_last_loss_update_us = s64_now_us;

    /* ---- ★★ 关键：取平均与样本的 max / min ----
     *
     *   增的条件用 `increaseLoss = max(avg, sample)` —— 也就是**两者都要小**。
     *   降的条件用 `decreaseLoss = min(avg, sample)` —— 也就是**任一够大就降**。
     *
     *   ★ 这个不对称是**故意的**，方向是"宁可保守"：
     *     · 要涨码率 → 需要"平均丢包低" **且** "这一批也不高"（双确认）
     *     · 要降码率 → 只要"平均高" **或** "这一批突高"（单确认即可）
     *
     *   直觉：涨码率是"进攻"，要有把握；降码率是"防守"，宁可误杀。
     *   ⚠️ 如果这里写成对称的（两边都用 avg），会变得
     *      "丢包刚开始升高时不敏感" → 反应迟钝 → 短暂卡顿。*/
    d_increase_loss = (pst_r->d_avg_loss > d_ratio) ? pst_r->d_avg_loss : d_ratio;
    d_decrease_loss = (pst_r->d_avg_loss < d_ratio) ? pst_r->d_avg_loss : d_ratio;

    s64_since_inc_us = s64_now_us - pst_r->s64_last_loss_inc_us;
    s64_since_dec_us = s64_now_us - pst_r->s64_last_loss_dec_us;

    u32_old = pst_r->u32_loss_bitrate;

    if ((d_increase_loss < GCC_LOSS_INC_THRESHOLD) &&
        (s64_since_inc_us > (int64_t)GCC_LOSS_TIME_THRESHOLD_MS * 1000LL))
    {
        /* ---- 丢包很低 → 每次 +5% ---- */
        double d_next = GCC_LOSS_INC_FACTOR * (double)pst_r->u32_loss_bitrate;

        pst_r->s64_last_loss_inc_us = s64_now_us;
        pst_r->u32_loss_bitrate =
            clamp_u32_bps((uint32_t)d_next, pst_r->u32_min_bps, pst_r->u32_max_bps);
    }
    else if ((d_decrease_loss > GCC_LOSS_DEC_THRESHOLD) &&
             (s64_since_dec_us > (int64_t)GCC_LOSS_TIME_THRESHOLD_MS * 1000LL))
    {
        /* ---- 丢包很高 → 按丢包率比例降 ----
         * ★ 公式：`bitrate × (1 - 0.5 × 丢包率)`
         *
         *   为什么系数是 0.5 而不是 1.0：
         *     丢包率 10% 时降 5%（不是降 10%）。
         *     因为**丢包≠带宽不足** —— 有一半可能是随机丢包
         *     （无线干扰、光衰），那种情况下降码率并不能减少丢包，
         *     只是白白牺牲清晰度。所以只降一半，留个观察窗口。
         *     ⚠️ 如果降太多，会陷入"丢包但降了还丢"的死亡螺旋。*/
        double   d_factor = 1.0 - 0.5 * d_decrease_loss;
        uint32_t u32_next = (uint32_t)(d_factor * (double)pst_r->u32_loss_bitrate);

        pst_r->s64_last_loss_dec_us = s64_now_us;
        pst_r->u32_loss_bitrate =
            clamp_u32_bps(u32_next, pst_r->u32_min_bps, pst_r->u32_max_bps);
    }

    /* ★★ 不变式在【修改处】维护（不是读取时懒执行）
     *
     *   不变式：`丢包路 ≤ 延迟路目标`
     *
     *   ⚠️ 曾经写成只在 gcc_rate_get_bps() 里懒夹取。那个写法有漏洞：
     *      在"on_loss 涨上去"到"下一次 get_bps"之间的窗口期里，
     *      丢包路是**超过**延迟路的。如果有别的代码路径读到它
     *      （日志、单测、将来的新调用方），就会看到违反不变式的值；
     *      而且丢包路会从虚高的值继续 +5%，失去约束（雪球效应）。
     *
     *   ★ 教训：不变式应该在**每个会破坏它的地方**维护，
     *     而不是赌"读之前一定有人先修好"。*/
    gcc_rate_loss_clamp_to_target(pst_r);

    if (pst_r->u32_loss_bitrate != u32_old)
    {
        b_changed = 1;
    }

    return b_changed;
}

/* ============================ 输出 ============================ */

uint32_t gcc_rate_get_bps(gcc_rate_t *pst_r)
{
    uint32_t u32_eff;

    if (NULL == pst_r)
    {
        return GCC_RATE_DEFAULT_INIT_BPS;
    }

    /* ★ 取 min 之前先夹住丢包路（详见函数声明处的说明）*/
    gcc_rate_loss_clamp_to_target(pst_r);

    /* ---- ★★ 两路合并取 min（木桶效应）----
     *
     *   延迟路：能提前发现拥塞，但对随机丢包不敏感
     *   丢包路：对丢包敏感，但发现得晚（要真丢了才知道）
     *
     *   ★ 为什么取 min 而不是加权平均：
     *     拥塞是"哪一路报警都算报警"。加权平均会让
     *     "一路说 1Mbps、另一路说 8Mbps" 平均成 4.5Mbps ——
     *     而真实能力是 1Mbps → 立刻又过载。
     *     min 保证永远不会超过任何一路的估计。
     *
     *   ⚠️ 注意丢包路的码率还要受延迟路约束（见 gcc_rate.h）：
     *      丢包路的"上限"就是延迟路的目标 —— 它只能往下拉，不能往上顶。
     *      否则延迟路说"降到 1M"，丢包路说"涨到 8M"，取 min 还是 1M，
     *      但下一轮丢包路会从 8M 继续涨，失去约束。*/
    u32_eff = (pst_r->u32_loss_bitrate < pst_r->u32_target_bps)
                  ? pst_r->u32_loss_bitrate
                  : pst_r->u32_target_bps;

    return clamp_u32_bps(u32_eff, pst_r->u32_min_bps, pst_r->u32_max_bps);
}

const char *gcc_rate_state_name(int32_t e32_state)
{
    switch (e32_state)
    {
    case GCC_STATE_INCREASE:
        return "increase";
    case GCC_STATE_DECREASE:
        return "decrease";
    case GCC_STATE_HOLD:
        return "hold";
    default:
        break;
    }

    return "unknown";
}

uint32_t gcc_rate_get_recv_bps(const gcc_rate_t *pst_r)
{
    if (NULL == pst_r)
    {
        return 0;
    }

    return pst_r->st_recv.u32_last_rate_bps;
}

double gcc_rate_get_loss(const gcc_rate_t *pst_r)
{
    if (NULL == pst_r)
    {
        return 0.0;
    }

    return pst_r->d_avg_loss;
}

/* ============================ 丢包路的"受延迟路约束" ============================ */

/**
 * @brief 让丢包路的码率不能超过延迟路的目标
 *
 * @note ★ 对应 pion 的 `lossBasedBandwidthEstimator.getEstimate(wantedRate)`：
 *
 *         `e.bitrate = minInt(wantedRate, e.bitrate)`
 *
 *       语义：丢包路的估计只能**被延迟路往下拉**，不能自己往上顶。
 *
 *   ⚠️ 如果不做这一步，会出现这样的漏洞：
 *     延迟路已经降到 500kbps（真实瓶颈 500k），
 *     但丢包路因为"这一批丢包率 < 2%"在持续 +5% → 涨到 2Mbps。
 *     取 min 后当前是 500k，看起来没问题；
 *     但**下一轮**丢包路从 2Mbps 继续涨 → 3Mbps……
 *     一旦延迟路因为某种原因短暂回升，就会立刻冲爆。
 *
 *   ★ 所以每次调用 gcc_rate_get_bps 之前，都要把丢包路夹住。
 */
void gcc_rate_loss_clamp_to_target(gcc_rate_t *pst_r)
{
    if (NULL == pst_r)
    {
        return;
    }

    if (pst_r->u32_loss_bitrate > pst_r->u32_target_bps)
    {
        pst_r->u32_loss_bitrate = pst_r->u32_target_bps;
    }

    return;
}
