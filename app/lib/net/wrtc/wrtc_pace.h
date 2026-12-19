/**
 * @file    wrtc_pace.h
 * @brief   发送速率整形（pacing）的**纯算法** —— 漏桶模型
 * @author  oysh
 * @date    2026-11-02
 *
 * ★★ 本文件**不依赖 GStreamer**，故意如此 —— 单测才能在开发机上跑。
 *   调用点在 `wrtc_bridge.c` 的 RTP 出口 pad probe
 *   （`wrtc_video_on_rtp_out_buffer`）里，那里每包调一次 `wrtc_pace_plan()`
 *   并按返回的时长安睡。
 *
 * @par 为什么整形做在 pad probe 而不是插一个 GstElement
 *   三种自定义元素实现（独立 src task + 队列 / 链式 pass-through /
 *   GstBaseTransform）**全部**在 webrtcbin 的 sink 侧阻塞，
 *   画面直接出不来（`gst_pad_push` 永不返回）。
 *   而 `pay → webrtcbin` 直连是**已验证可用**的唯一通路
 *   ⇒ 整形就加在这条通路的出口探针上（同一线程，不可能死锁）。
 *
 * ================================================================
 * 为什么需要 pacing
 * ================================================================
 *
 * @par 问题（实测数据，2026-11-02）
 * 板上 `rtph264pay` 的 src pad 出口探针显示 `rtp_lag = -805ms` **恒定负值**，
 * 且 `appsrc_backlog` 峰值仅 8KB（约 2 帧）、`push` 耗时 84us 从不阻塞
 * ⇒ 下游**照单全收，一个环节都没有等待**。
 *
 * 一帧 H.264 约 4.9KB，被 pay 切成 4 个 RTP 包后会在**几微秒内连喷**，
 * 然后死等 33ms（30fps）。TWCC 如实记录了这个突发模型：
 *
 * @code
 *   avg-delta-of-delta: -164502 → +198995 → -289183 → -2483 → +103456 us
 * @endcode
 *
 * @par 为什么这会让拥塞控制失效
 * TWCC 的 `avg-delta-of-delta`（延迟梯度）是 GCC 的**核心输入**。
 * 它本应反映「网络排队在变长还是变短」，但我们的发包模型本身就在剧烈抖动，
 * ⇒ 测出来的梯度是**我们自己的发包节奏**，而不是网络。
 * 在这样的数据上跑 GCC，等于给错误的模型打补丁。
 *
 * @par GStreamer 为什么不提供
 * 已用四种方式核实（不是凭印象）：
 *   ① `gst-inspect rtpbin` 搜 pace|shap|bandwidth|token → 0 条
 *   ② `rtpsession.c` / `gstrtpbin.c` / `gstwebrtcbin.c` 搜 pacing → 0 处
 *   ③ 整个 SDK 源码树搜 `rtppacer` / `PacedSender` → 空
 *   ④ 板上插件集搜 pacer 元素 → 只有误匹配的 colorspace
 *
 * 对照 libwebrtc（Chrome）的发送侧：
 * @code
 *   编码帧 → RtpPacketizer → PacedSender(漏桶, 5ms 粒度) → 网络
 *                              ↑ 队列持有,按目标码率逐个放行
 * @endcode
 * ⇒ 这是 GStreamer webrtcbin 与 libwebrtc 的**架构差距**，不是配置问题。
 *
 * ================================================================
 * 算法：漏桶（leaky bucket）—— 与 libwebrtc PacedSender 同构
 * ================================================================
 *
 * 状态只有一个量：`u64_next_us` = **下一个包允许发出的最早时刻**。
 *
 * @code
 *   对每个包：
 *     now = 单调时钟(us)
 *     if (next < now - max_debt)  next = now - max_debt   ← 欠账封顶
 *     departure = max(now, next)                          ← 本包该发的时刻
 *     sleep     = departure - now                         ← 要等多久
 *     next      = departure + size*8*1e6/bps              ← 推进
 * @endcode
 *
 * @par 为什么需要 `max_debt`（欠账封顶）—— 这是整个算法最容易写错的地方
 *
 * 没有它的话：稳态下 `next` 会**持续落后于 now**（因为上游喂帧是按帧的，
 * 帧内几个包瞬间到齐，算法会把账记成"欠了很多"）。欠账越滚越大，
 * 于是后续每一个包都 `departure = now`（不睡），pacing 完全失效 ——
 * 而且**看不出来**：日志里 sleep 全是 0，看起来"没有积压"。
 *
 * 封顶之后语义变成：**最多允许透支 max_debt 微秒的发送额度**。
 * 超过就丢弃欠账（`next` 抬到 `now - max_debt`），速率重新对齐到目标码率。
 *
 * @par 为什么还需要 `max_sleep`（单包睡眠上限）
 * 如果上游灌入速度远超目标码率，`next` 会跑到很远的未来，
 * 决策出的 sleep 可能是几秒。在 GstElement 里这意味着 pacing 线程
 * 长时间不推包，队列暴涨、延迟爆炸、且 `FLUSH` 都抢救不回来。
 * ⇒ 超过上限就只睡这么多，并记一次 `overshoot`（超载证据）。
 *
 * @par 单位约定
 * 一切时间都是**微秒**（`uint64_t`），与 `wrtc_now_us()` 一致。
 * 计算 `size*8*1e6/bps` 时必须用 `uint64_t`：
 * 1500 字节 × 8 × 1e6 = 1.2e10，`uint32_t` 会溢出。
 */

#ifndef WRTC_PACE_H
#define WRTC_PACE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================ 常量 ============================ */

/** 默认欠账额度（微秒）—— 允许"提前"发多少
 *
 * ★ 50ms 的取舍：
 *   · 太小（如 5ms）⇒ 帧内几个包得不到"一起发"的额度，
 *     每个包都要等，反而制造了新的抖动
 *   · 太大（如 500ms）⇒ 欠账可以滚很久，pacing 失去收敛能力
 *   50ms ≈ 1.5 帧（30fps），既能让一帧的包连贯发出，又足够快地纠偏。
 */
#define WRTC_PACE_DEBT_US_DEFAULT   (50000u)

/** 默认积压上限（微秒）—— 允许"延后"发多少
 *
 * ★★ 漏桶必须**两头都封顶**，只封一头会出事：
 *
 * @par 只封欠账（不封积压）会发生什么 —— 本项目的真实缺陷
 * 当上游供给快于目标码率时（例如编码器输出 2Mbps，pacing 目标 1.2Mbps），
 * `u64_next_us` 每帧净增 `供给时长 - 目标时长`，**一路向前跑**：
 * @code
 *   帧 1: next - now = 57ms
 *   帧 6: next - now = 171ms
 *   帧 60: next - now ≈ 1.7s      ← 延迟线性增长，永不收敛
 * @endcode
 * 本项目的单元测试用例 [⑥b] 就是用这个模型把缺陷逼出来的
 * （初版算法在这里跑到 171ms，而配置的上限是 50ms）。
 *
 * ⇒ 必须在 `u64_next_us` 上再套一个**天花板** `now + max_backlog`。
 *   触顶时丢弃超额积压（相当于瞬时提速率），并记一次 overload。
 *
 * @par 为什么选择"超速"而不是"丢包"
 * 天花板触顶意味着"想发的比被允许的多"。两种处置：
 *   · 丢包      —— RTP 丢包会直接破坏 H.264 参考帧，画面花屏
 *   · 超速发送  —— 短暂超出目标码率，但包是完整的
 * ⇒ 选后者。真正的降码率由拥塞控制负责（它有更长的决策周期），
 *   pacing 只负责把已有的包摊开，不该在这个层级做丢包决策。
 */
#define WRTC_PACE_BACKLOG_US_DEFAULT (50000u)

/** 默认单包睡眠上限（微秒）
 *
 * ★ 100ms 的理由：
 *   超过 100ms 的阻塞已经超过 3 帧，用户会直接看到卡顿。
 *   这种情况下"少睡一点、记一次超载"比"老老实实等"更合理 ——
 *   后者会把延迟推高到不可恢复。
 *
 * ⚠️ 正常情况下用不到它：积压上限（50ms）已经保证 sleep ≤ 50ms。
 *    它只是**最后一道防线** —— 万一 max_backlog 被配成很大的值，
 *    或时间基准突然跳变，也不至于阻塞几秒。
 */
#define WRTC_PACE_MAX_SLEEP_US      (100000u)

/** 目标码率的下限（bps）
 *  ★ 低于这个值就不做 pacing：它不可能是合理的视频码率，
 *    更可能是配置漏填（0）或单位写错（比如把 kbps 当 bps 填了 2048）。
 *    ⇒ 宁可不 pace（行为与改造前一致），也不要按 2kbps 发把画面搞死。*/
#define WRTC_PACE_BPS_MIN           (50000u)

/* ============================ 类型 ============================ */

/**
 * @brief pacing 状态（调用方持有，算法本身无全局状态）
 *
 * ★ 为什么把状态和函数分开，而不是做成 `wrtc_pace_t *wrtc_pace_create()`：
 *   本结构**全部是标量**，可以直接内嵌进 GstElement（零分配、零释放路径）。
 *   而带 create/destroy 的接口会引入"谁负责释放"的问题 ——
 *   项目的原则是：能不放堆上的就不放。
 */
typedef struct
{
    uint64_t u64_next_us;       /**< 下一个包允许发出的最早时刻（us）*/
    uint32_t u32_target_bps;    /**< 目标码率（bps）；0 = 不 pacing */
    uint32_t u32_max_debt_us;   /**< 欠账额度（允许提前发的量，us）*/
    uint32_t u32_max_backlog_us;/**< 积压上限（允许延后发的量，us）*/
    uint32_t u32_max_sleep_us;  /**< 单包睡眠硬上限（us，最后一道防线）*/

    /* ---- 统计（只增不减，供日志/排障）----
     * ★ 这些量是验证"pacing 到底有没有生效"的唯一依据：
     *   看 dump 里的 `sleep_avg` 是否 ≈ size*8/bps，就知道算法在不在工作。
     *   若 sleep 恒为 0，说明欠账封顶没起作用（见 u32_max_debt_us 的说明）。*/
    uint64_t u64_pkts;          /**< 已规划的包数 */
    uint64_t u64_sleep_total_us;/**< 累计睡眠时长 */
    uint64_t u64_sleep_max_us;  /**< 单次睡眠峰值 */
    uint64_t u64_overload_cnt;  /**< 积压触顶次数（上游快于目标码率的证据）*/
    uint64_t u64_overshoot_cnt; /**< 被 max_sleep 硬截断的次数（异常信号）*/
} wrtc_pace_t;

/** @brief 单个包的规划结果 */
typedef struct
{
    uint32_t u32_sleep_us;      /**< 本包需要等待的时长（0 = 立即发）*/
    int32_t  b_paced;           /**< 0 = 未参与 pacing（bps 无效或关闭）*/
} wrtc_pace_plan_t;

/* ============================ 接口 ============================ */

/**
 * @brief   初始化 pacing 状态
 *
 * @param   pst_p        状态（调用方分配）
 * @param   u32_bps      目标码率（bps）；0 或 < WRTC_PACE_BPS_MIN ⇒ 不 pacing
 *
 * ★ 初始 `u64_next_us = 0` 表示"从未发过包"：第一次 `plan()` 时
 *   `max(now, next)` 会取 now ⇒ 第一个包不等待，这是期望行为
 *   （否则会话刚开始就白等一个包的时间）。
 */
void wrtc_pace_init(wrtc_pace_t *pst_p, uint32_t u32_bps);

/**
 * @brief   运行时修改目标码率
 *
 * @param   u32_bps  新码率；0 或过小 ⇒ 停止 pacing（后续包直通）
 *
 * ★ 为什么改码率**不重置** `u64_next_us`：
 *   重置会让下一个包立刻发出（丢掉已积累的账），造成一次突发。
 *   而拥塞控制会频繁小幅调整码率 —— 每次都突发一次就白做了。
 *   ⇒ 只改速率，账目继续按新速率滚动。
 */
void wrtc_pace_set_bps(wrtc_pace_t *pst_p, uint32_t u32_bps);

/**
 * @brief   重置 pacing 状态（清欠账 + 清统计）
 *
 * @param   pst_p        状态
 * @param   u64_now_us   当前单调时钟（us）
 *
 * ★ 什么时候该调：`FLUSH_STOP`（seek/重启）—— 时间轴重置了，
 *   旧的欠账没有任何意义。
 */
void wrtc_pace_reset(wrtc_pace_t *pst_p, uint64_t u64_now_us);

/**
 * @brief   ★ 核心：规划一个包的发送时刻
 *
 * @param   pst_p         状态（会被推进）
 * @param   u64_now_us    当前单调时钟（us）
 * @param   u32_size      包字节数（含 RTP 头）
 * @param   pst_out       出参：需要等多久
 *
 * @par 纯函数性质
 * 只依赖入参与 `pst_p` 的当前值，**不读时钟、不睡眠、无 IO**
 * ⇒ 单测可以喂任意时间序列，精确断言每个 sleep 值。
 *
 * ⚠️ `u32_size == 0` 时只推进 `u64_pkts`，不改变时间账 ——
 *    0 字节包不该占用发送额度（虽然实际不会出现）。
 */
void wrtc_pace_plan(wrtc_pace_t *pst_p, uint64_t u64_now_us,
                    uint32_t u32_size, wrtc_pace_plan_t *pst_out);

/**
 * @brief   查询当前是否在 pacing
 * @return  1 = 正在 pacing；0 = 直通（bps 无效或未启用）
 */
int32_t wrtc_pace_is_active(const wrtc_pace_t *pst_p);

#ifdef __cplusplus
}
#endif

#endif /* WRTC_PACE_H */
