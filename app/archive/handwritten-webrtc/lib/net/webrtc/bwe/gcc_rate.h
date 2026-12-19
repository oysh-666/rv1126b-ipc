/**
 * @file    gcc_rate.h
 * @brief   码率控制（AIMD + 状态机）—— 关卡 9 步骤④
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== 这个模块回答一个问题 ====================
 *
 *   `gcc_delay` 告诉我们"堵了没"（OVER / NORMAL / UNDER），
 *   **但没告诉我们"那该发多快"**。
 *
 *   本模块把"堵了没"翻译成"目标码率（bps）"。
 *
 *   ┌──────────────┐   usage    ┌──────────────┐   bps   ┌──────────┐
 *   │ gcc_delay    │ ─────────► │ gcc_rate     │ ──────► │ 编码器   │
 *   │ (堵了没)     │            │ (发多快)     │         │          │
 *   └──────────────┘            └──────────────┘         └──────────┘
 *
 * ==================== ⭐⭐ 核心：状态机（不是直接映射）====================
 *
 *   新手最容易写成：
 *
 *     if (OVER)     rate *= 0.85;
 *     if (NORMAL)   rate *= 1.05;
 *     if (UNDER)    rate *= 1.10;
 *
 *   **这是错的**，而且错得很隐蔽 —— 系统能跑，但会震荡。
 *   为什么错：`OVER` 通常会**连续出现好几次**（队列一旦堆起来，
 *   需要时间排空）。上面写法会连续降好几次 → 降过头 → 然后
 *   UDP 空档 → NORMAL → 又猛增 → 再 OVER…… **锯齿震荡**。
 *
 *   GCC 的正确做法：**引入 HOLD 状态做"冷却"**
 *
 *   | 当前状态 | 收到 OVER | 收到 NORMAL | 收到 UNDER |
 *   |---|---|---|---|
 *   | **INCREASE** | → DECREASE | → INCREASE | → HOLD |
 *   | **DECREASE** | → DECREASE | → **HOLD** | → **HOLD** |
 *   | **HOLD**     | → DECREASE | → INCREASE | → HOLD |
 *
 *   ★ 关键在 DECREASE 行：降过一次之后，即使恢复正常也**不立刻回升**，
 *     而是先进 HOLD 观察。等下一次 NORMAL 才转 INCREASE。
 *
 *   ★ 还有一条：**HOLD 状态下什么都不做**（函数直接 return）。
 *     所以 `rate` 保持不变 —— 这就是"冷却期"。
 *
 *   直觉解释：
 *     · DECREASE→HOLD：刚踩了刹车，先滑一会儿看看，别急着给油
 *     · UNDER→HOLD：带宽"很空"反而危险信号 ——
 *       说明我们发得太少，但**也不知道真实上限在哪**，
 *       盲目猛增会立刻撞墙。所以先探一下（HOLD），
 *       等确认是 NORMAL 再稳步增。
 *
 * ==================== ⚠️⚠️ 最反直觉的一点：减的是【接收码率】====================
 *
 *   直觉写法：`target = 0.85 * target`
 *
 *   **GCC 用的是：** `target = 0.85 * received_rate`
 *
 *   区别在哪 —— 举个例子：
 *
 *     假设真实瓶颈 1 Mbps，但 `target` 已经涨到了 4 Mbps。
 *     （因为它一直在增，还没来得及被"打脸"）
 *
 *     ┌─ 用 target 减 ──────────────────────────────┐
 *     │ 4.0 → 3.4 → 2.9 → 2.5 → 2.1 → 1.8 (Mbps)   │
 *     │ ★ 要连降 5 次才接近 1 Mbps                   │
 *     │   这 5 个周期里链路一直是**过载**的           │
 *     │   → 持续丢包、延迟暴涨、画面卡                │
 *     └────────────────────────────────────────────┘
 *
 *     ┌─ 用 received_rate 减 ───────────────────────┐
 *     │ 4.0 → 0.85 × (实测~1.0) = 0.85 Mbps         │
 *     │ ★ 一次就落到瓶颈下方                          │
 *     │   下个周期测到 NORMAL → 稳步回升              │
 *     └────────────────────────────────────────────┘
 *
 *   ★ **为什么 received_rate 是可信的基准**：
 *     它是"实际被收到"的字节数 —— 链路**真实交付**了这么多。
 *     所以真实可用带宽 ≥ received_rate，乘 0.85 保险地落在下方。
 *
 *   ⚠️ 这也解释了为什么必须有"发送侧记录表"（见 `gcc_send_history.h`）：
 *      要知道收到了多少字节，得先知道每个包**有多大**，
 *      而 TWCC 反馈里**只有到达时刻、没有包大小**。
 *
 * ==================== 增加：两种模式 ====================
 *
 *   增的时候不能用同一个公式，因为"离上限多近"不一样：
 *
 *   | 情况 | 方式 | 公式 |
 *   |---|---|---|
 *   | 刚降过，正好在承载点 | **加性增** | `target + max(1000, α × 单包比特)` |
 *   | 正常巡航 | **乘性增** | `target × 1.08^(经过秒数)` |
 *
 *   ★ 加性增的 α 随**距离上次更新的时间**变化：
 *     $\alpha = 0.5 \times \min\left(\frac{\Delta t}{100\text{ms} + RTT},\ 1\right)$
 *
 *     为什么除以 `100ms + RTT`：这是我们**能感知到反馈所需的时间**。
 *     这段时间里发的包，其效果还没被观测到 ——
 *     所以增量要按"一个往返周期"来分摊，否则会冲过头。
 *
 *   ★ 两种模式怎么选：看"最近一次降到的码率"和"现在实测码率"是否吻合。
 *     吻合（差 < 3σ）→ 说明我们正好压在瓶颈上 → 用**小心翼翼的加性增**。
 *     如果差得远 → 说明链路状态变了 → 用**乘性增**快速探路。
 *
 *   ⚠️⚠️ 但**无论哪种模式，上限都是 `1.5 × received_rate`**：
 *
 *       `target = min(target_after_increase, 1.5 × received_rate)`
 *
 *     这条不能省。否则：链路已经满了，但我们乘性增还在翻倍，
 *     下个周期立刻又 OVER → 振荡。
 *     1.5 倍留了"试探余量"，但不足以把缓冲冲爆。
 *
 * ==================== 参数来源 ====================
 *
 *   逐项核对 `pion/interceptor@v0.1.28/pkg/gcc/rate_controller.go`
 *
 *   | 参数 | 值 | 出处 |
 *   |---|---|---|
 *   | β（乘性降）| 0.85 | `rate_controller.go` `beta` |
 *   | 乘性增基数 | 1.08 | `increase()` |
 *   | 增量的下限 | 1000 bps | `increase()` `math.Max(1000.0, ...)` |
 *   | 增量上限倍数 | 1.5 × received | `increase()` |
 *   | 响应时间常数 | 100ms + RTT | `increase()` |
 *   | 接收码率窗口 | 500ms | `delay_based_bwe.go:75` |
 *   | 降码率 EMA α | 0.95 | `rate_controller.go` `decreaseEMAAlpha` |
 */

#ifndef GCC_RATE_H_
#define GCC_RATE_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 参数 ============================ */

/** 乘性降系数 β。★ 降的是【接收码率】不是当前 target，见文件头 */
#define GCC_RATE_BETA               (0.85)

/** 乘性增的底数（1.08^x）。★ x 是【经过的秒数】，不是次数 */
#define GCC_RATE_INCREASE_BASE      (1.08)

/** 增量下限（bps）。避免"经过时间极短"时增量趋近 0（几乎不涨）*/
#define GCC_RATE_MIN_INCREASE_BPS   (1000)

/** 增量/目标的硬上限倍数。★ 不能超过实测接收能力的这么多倍 */
#define GCC_RATE_MAX_RECV_MULT      (1.5)

/** 响应时间常数（毫秒）—— 加上 RTT 后作为增量的分摊周期 */
#define GCC_RATE_RESPONSE_MS        (100)

/** 降码率 EMA 的 α（越大越信任新样本）*/
#define GCC_RATE_EMA_ALPHA          (0.95)

/** 接收码率统计窗口（微秒）。500ms - 来自 pion 的 rateCalculator */
#define GCC_RATE_RECV_WINDOW_US     (500000)

/** 接收码率窗口内的最大样本数。
 *
 *  ⚠️ 容量怎么定：窗口内可能有多少个包。
 *    4 Mbps / 1200 字节 ≈ 416 包/秒 → 500ms 窗口 ≈ 208 包。
 *    取 512 留 2.5 倍余量 —— 因为 IDR 帧会瞬间突发一大串包。
 *
 *  ⚠️⚠️ 容量不足的后果（和 gcc_send_history 一样隐蔽）：
 *    环形缓冲会覆盖还没出窗口的样本 → 窗口内字节数总和偏小
 *    → 接收码率偏低 → 而减码率直接用接收码率
 *    → 码率被系统性压低，画面糊但不报错。*/
#define GCC_RATE_MAX_SAMPLES        (512)

/** 项目默认初始码率（bps）—— 与 video_encoder 的 4096kbps 对齐 */
#define GCC_RATE_DEFAULT_INIT_BPS   (4000000u)

/** 码率下限（bps）。★ 再低也没意义（画面已不可用），且会让编码器异常 */
#define GCC_RATE_MIN_BPS            (100000u)

/** 码率上限（bps）。1080p30 H.264 的合理天花板 */
#define GCC_RATE_MAX_BPS            (8000000u)

/* ============================ 状态 ============================ */

/** 码率控制器状态机（对应 pion 的 state）*/
typedef enum
{
    GCC_STATE_INCREASE = 0, /**< 增（正常巡航）*/
    GCC_STATE_DECREASE,     /**< 降 */
    GCC_STATE_HOLD          /**< 保持（★ 冷却期，什么都不做）*/

} gcc_state_t;

/**
 * @brief 接收码率统计（滑动窗口）
 *
 * @note ★ 只统计【收到】的包 —— 丢掉的包没占用带宽。
 *
 * @note ⚠️ 为什么用"到达时刻窗口"而不是"固定周期统计"：
 *         固定周期（如每秒一次）会让统计值在周期边界剧烈跳变，
 *         而 GCC 的减码率**直接依赖 received_rate** ——
 *         统计值一跳，码率也跟着跳（震荡）。
 *         滑动窗口让统计值平滑，码率就平滑。
 */
typedef struct
{
    /** 窗口内的样本（环形，存到达时刻和字节数）*/
    int64_t  as64_arrive_us[GCC_RATE_MAX_SAMPLES];
    uint32_t au32_size[GCC_RATE_MAX_SAMPLES];
    uint32_t u32_head;          /**< 环形缓冲头（下一个写入位置）*/
    uint32_t u32_count;         /**< 当前样本数*/
    int64_t  s64_window_sum_bytes; /**< 窗口内字节总和（增量维护）*/

    uint32_t u32_last_rate_bps; /**< 最近一次算出的码率（bps）*/
    int32_t  b_valid;           /**< 是否已有有效值*/

} gcc_recv_rate_t;

/**
 * @brief 码率控制器
 */
typedef struct
{
    /* ---- 状态机 ---- */
    gcc_state_t e32_state;      /**< 当前状态 */
    int32_t     b_init;         /**< 是否已第一次喂数据 */

    /* ---- 码率 ---- */
    uint32_t u32_target_bps;    /**< 当前目标码率（★ 本模块的核心输出）*/
    uint32_t u32_min_bps;       /**< 下限 */
    uint32_t u32_max_bps;       /**< 上限 */
    int64_t  s64_last_update_us; /**< 上次调整时刻（算 elapsed 用）*/

    /* ---- RTT（加性增需要）---- */
    int64_t  s64_latest_rtt_us;

    /* ---- 接收码率 ---- */
    gcc_recv_rate_t st_recv;

    /* ---- 降码率时的接收码率 EMA（判断"是否压在承载点上"）---- */
    double   d_dec_ema_avg;     /**< EMA 均值（bps）*/
    double   d_dec_ema_var;     /**< EMA 方差 */
    double   d_dec_ema_std;     /**< 标准差 */
    int32_t  b_dec_ema_valid;   /**< EMA 是否有有效值*/

    /* ---- 丢包路（第二个码率来源）---- */
    double   d_avg_loss;        /**< 平滑后的丢包率 */
    uint32_t u32_loss_bitrate;  /**< 丢包路给出的码率 */
    int64_t  s64_last_loss_update_us;
    int64_t  s64_last_loss_inc_us;
    int64_t  s64_last_loss_dec_us;
    int32_t  b_loss_init;

    /* ---- 统计（排障用）---- */
    uint32_t u32_inc_count;     /**< 增次数 */
    uint32_t u32_dec_count;     /**< 降次数 */
    uint32_t u32_hold_count;    /**< 保持次数 */

} gcc_rate_t;

/**
 * @brief 丢包路的参数
 *
 * @note ★ 为什么要有第二条路（丢包路）：
 *         延迟路能"提前"发现拥塞，但对**随机丢包**（无线、光衰）
 *         不敏感 —— 丢包不一定伴随延迟上升。
 *         如果只靠延迟路，链路丢 20% 包而延迟平稳时，
 *         码率会一直涨 → 白白浪费重传带宽、画面更糟。
 *
 *       ★ 合并方式：`最终 = min(延迟路, 丢包路)`
 *         两路各自独立算，取更保守的那个。
 *         这比"加权平均"好：拥塞是"木桶效应"，
 *         哪一路报警都算报警。
 */
#define GCC_LOSS_INC_THRESHOLD      (0.02)   /**< 低于 2% 才涨 */
#define GCC_LOSS_DEC_THRESHOLD      (0.10)   /**< 高于 10% 就降 */
#define GCC_LOSS_TIME_THRESHOLD_MS  (200)    /**< 增减的最短间隔 */
#define GCC_LOSS_INC_FACTOR         (1.05)   /**< 涨的倍数 */
#define GCC_LOSS_EMA_TAU_MS         (200.0)  /**< 丢包率 EMA 时间常数 */

/* ============================ 生命周期 ============================ */

/**
 * @brief 初始化码率控制器
 *
 * @param pst_r          控制器
 * @param u32_init_bps   初始码率。★ 传 0 用 GCC_RATE_DEFAULT_INIT_BPS
 * @param u32_min_bps    下限。传 0 用 GCC_RATE_MIN_BPS
 * @param u32_max_bps    上限。传 0 用 GCC_RATE_MAX_BPS
 *
 * @note ★ 初始码率的选择很重要：
 *         起点太高 → 一上来就冲垮链路 → 画面卡（用户第一印象差）
 *         起点太低 → 要好几秒才能涨上去 → 开头糊
 *       保守起手（比编码器目标略低）是通行做法。
 */
void gcc_rate_init(gcc_rate_t *pst_r, uint32_t u32_init_bps,
                   uint32_t u32_min_bps, uint32_t u32_max_bps);

/** 重置（新客户端接入时调）★ 必须重置，否则会沿用上个客户端的码率 */
void gcc_rate_reset(gcc_rate_t *pst_r);

/* ============================ 输入 ============================ */

/**
 * @brief 记录一个"已发出且被反馈收到"的包（用于算接收码率）
 *
 * @param pst_r         控制器
 * @param s64_arrive_us 到达时刻（微秒，来自 TWCC 的 arrival）
 * @param u32_bytes     该包的字节数（★ 含 RTP 头 —— 那是真实占用的带宽）
 *
 * @note ★★ 为什么要单独喂，而不是从 twcc_feedback 里直接算：
 *         TWCC 反馈**不含包大小**，只有到达时刻。
 *         所以调用方必须拿"我们发送时记录的 seq→size"去查表补齐。
 *         见 `gcc_send_history.h`。
 */
void gcc_rate_on_packet_acked(gcc_rate_t *pst_r, int64_t s64_arrive_us,
                              uint32_t u32_bytes);

/**
 * @brief 更新 RTT（加性增要用）
 */
void gcc_rate_update_rtt(gcc_rate_t *pst_r, int64_t s64_rtt_us);

/**
 * @brief 喂一次延迟路的判断结果（★ 核心入口）
 *
 * @param pst_r          控制器
 * @param e_usage        gcc_delay 给出的 usage
 * @param s64_now_us     当前时刻（单调时钟）
 *
 * @return 本次是否有码率变化（1=变了，调用方该去通知编码器）
 *
 * @note ★ 调用频率 = 每个到达组一次（不是每个包！见 gcc_delay.h）。
 *         频繁调用会让 `elapsed` 极小 → 增量趋近 0，
 *         虽然不会错，但会让码率涨得很慢。
 */
int32_t gcc_rate_on_delay_usage(gcc_rate_t *pst_r, int32_t e_usage,
                                int64_t s64_now_us);

/**
 * @brief 喂一次丢包统计（★ 第二条路）
 *
 * @param pst_r        控制器
 * @param u32_lost     本批反馈里丢失的包数
 * @param u32_total    本批反馈里的总包数
 * @param s64_now_us   当前时刻
 *
 * @return 1 = 丢包路给出的码率变化了
 */
int32_t gcc_rate_on_loss(gcc_rate_t *pst_r, uint32_t u32_lost,
                         uint32_t u32_total, int64_t s64_now_us);

/* ============================ 输出 ============================ */

/**
 * @brief 取最终目标码率
 *
 * @return bps
 *
 * @note ★★ 返回的是 `min(延迟路码率, 丢包路码率)` —— 木桶效应。
 */
uint32_t gcc_rate_get_bps(gcc_rate_t *pst_r);

/**
 * @brief 取当前状态名（日志用）
 */
const char *gcc_rate_state_name(int32_t e_state);

/**
 * @brief 取当前接收码率（bps）
 */
uint32_t gcc_rate_get_recv_bps(const gcc_rate_t *pst_r);

/**
 * @brief 取平滑后的丢包率（0.0 ~ 1.0）
 */
double gcc_rate_get_loss(const gcc_rate_t *pst_r);

/**
 * @brief 把丢包路的码率夹到不高于延迟路目标（★ 必须在取码率前调）
 *
 * @note ★ 语义：丢包路只能被延迟路**往下拉**，不能自己往上顶。
 *
 *   ⚠️ 少这一步的漏洞很隐蔽：
 *     延迟路已降到 500kbps（真实瓶颈），但丢包路因为"本批丢包 < 2%"
 *     在持续 +5% → 悄悄涨到 2Mbps。
 *     取 min 后当前是 500k，看起来正常 ——
 *     但下一轮丢包路从 2Mbps 继续涨，一旦延迟路短暂回升就冲爆。
 *
 *   ★★ 本函数已在**会破坏不变式的每个入口**自动调用：
 *     · `gcc_rate_on_loss()` 尾部（涨完立刻夹）
 *     · `gcc_rate_on_delay_usage()` 尾部（延迟路降了，把丢包路也拉下来）
 *     · `gcc_rate_get_bps()` 内部（兜底）
 *   所以一般不用手动调。
 */
void gcc_rate_loss_clamp_to_target(gcc_rate_t *pst_r);

#ifdef __cplusplus
}
#endif

#endif /* GCC_RATE_H_ */
