/**
 * @file    audio_ring.h
 * @brief   音频样本环形缓冲（采集侧抖动吸收）—— 关卡 10
 * @author  oysh
 * @date    2026-09-21
 *
 * ==================== 它存在的唯一理由 ====================
 *
 *   把「ALSA 返回的样本数不确定」变成「固定帧长输出」。
 *
 *   ⚠️ 为什么这件事必须做：
 *     ① `snd_pcm_readi()` 返回的帧数**不保证**等于请求值。
 *        本次实测 150 次读取都恰好是 320 —— 但那是调度顺利时的
 *        运气，**不是 API 契约**。
 *
 *     ② Opus **要求固定帧长**（320）。长度不对会编码失败。
 *
 *     ③ RTP 时间戳增量必须恒定（960/帧）。若帧长浮动，
 *        时间戳就要"按实际样本数算"，于是时间轴变成推算的 ——
 *        这正是视频侧刚踩过的坑（按固定 fps 合成时间戳，
 *        摄像头降帧后时间轴脱节、浏览器丢帧 66%）。
 *
 *   → 读到的样本先进环形缓冲，编码侧**固定取 320**。
 *     不够就等下一轮，多了就留着。
 *
 * ==================== 为什么抽成独立模块 ====================
 *
 *   ★ 它有两个**容易写错的语义**，而且错了不容易发现：
 *
 *     ① **满了丢最老的，不是丢最新的**
 *        丢最新 → 当前时刻的音频缺失 → 听感是断续咔哒声
 *        丢最老 → 播放位置略前跳 → 听感是极短的"跳过"
 *        实时通话要后者。⚠️ 写成丢最新也能"跑起来"，
 *        只是音质差 —— 靠听很难定位到是这里的问题。
 *
 *     ② **`pop` 不足量时不能部分取出**
 *        部分取出会让 Opus 收到 <320 样本 → 编码失败。
 *        必须"要么给足，要么一个不给"。
 *
 *   两者都是"纯逻辑"，与 ALSA 无关 —— 抽出来就能在宿主机
 *   快速验证（含边界：恰好满、恰好空、跨越绕回点）。
 *
 *   ⚠️ 另一个好处：`audio_capture.c` 因此不再需要把
 *      环形缓冲的实现细节写在采集线程旁边，
 *      采集线程只看到 `push` / `pop` 两个动作。
 *
 * ==================== 单线程假设 ====================
 *
 *   ⚠️ 本模块**不加锁**（有意）：
 *     生产者 = 采集线程（唯一）
 *     消费者 = 采集线程自己（回调里编码）
 *     → 同一线程，无需同步。
 *
 *   ⚠️ 若将来把编码挪到别的线程，这里必须加锁 ——
 *      否则 head/tail/count 三者会出现不一致的中间态。
 *      这个假设写在这里是为了让改动者能看到它。
 */

#ifndef AUDIO_RING_H_
#define AUDIO_RING_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 结构 ============================ */

/**
 * @brief 环形缓冲
 *
 * @note  ⚠️ 本结构**很大**（默认 3200 样本 = 6400 字节），
 *          建议由调用方分配在堆上或作为更大结构的成员，
 *          不要在栈上频繁创建。
 */
typedef struct
{
    int16_t *pi16_buf;      /**< 样本缓冲（调用方提供，长度 = u32_capacity）*/
    uint32_t u32_capacity;  /**< 容量（样本数）*/
    uint32_t u32_head;      /**< 写指针（下一个要写的位置）*/
    uint32_t u32_tail;      /**< 读指针（下一个要读的位置）*/
    uint32_t u32_count;     /**< 当前已有样本数 */

    /* ---- 统计 ---- */
    uint64_t u64_pushed;    /**< 累计写入的样本数 */
    uint64_t u64_popped;    /**< 累计取出的样本数 */
    uint64_t u64_dropped;   /**< 因满而丢弃的样本数（★ 应长期为 0）*/
    uint64_t u64_overflows; /**< 发生"满"的次数（每次不一定只丢 1 个）*/

} audio_ring_t;

/* ============================ 接口 ============================ */

/**
 * @brief   初始化（绑定一块调用方提供的缓冲）
 *
 * @param   pst_ring    环形缓冲，不可为 NULL
 * @param   pi16_buf    样本缓冲，不可为 NULL，长度必须 = u32_capacity
 * @param   u32_capacity 容量（样本数），必须 > 0
 *
 * @return  0 成功；-1 参数错误
 *
 * @note    ★ 缓冲由调用方提供（而不是内部 malloc）：
 *            调用方通常把缓冲和结构体放在一起分配，
 *            少一次 malloc 失败路径的处理。
 */
int32_t audio_ring_init(audio_ring_t *pst_ring, int16_t *pi16_buf,
                        uint32_t u32_capacity);

/**
 * @brief   重置（清空，但保留统计）
 * @param   pst_ring 可为 NULL（安全）
 */
void audio_ring_reset(audio_ring_t *pst_ring);

/**
 * @brief   写入多个样本
 *
 * @param   pst_ring  环形缓冲
 * @param   pi16_src  源样本
 * @param   u32_n     样本数
 *
 * @note    ★★ 满了丢**最老的**（详见文件头说明）。
 *            丢弃数记入 `u64_dropped` —— 它在正常情况下应长期为 0。
 *
 *          ⚠️ 若 `u64_dropped` 持续增长，说明消费者跟不上
 *             （编码/发送阻塞了采集线程）。这是**必须排查的信号**，
 *             不是"可以容忍的轻微丢样"。
 */
void audio_ring_push(audio_ring_t *pst_ring, const int16_t *pi16_src,
                     uint32_t u32_n);

/**
 * @brief   取恰好 u32_n 个样本
 *
 * @param   pst_ring  环形缓冲
 * @param   pi16_dst  目标缓冲（容量至少 u32_n）
 * @param   u32_n     要取的样本数
 *
 * @return  1 = 取到了；0 = 不够（**一个都没取**）
 *
 * @note    ★★ "不够就一个都不取"是关键语义（详见文件头说明）：
 *            部分取出会让 Opus 收到 <320 样本 → 编码失败。
 *            而且会破坏"时间戳增量恒定 960"的前提。
 *
 *          ⚠️ 调用方应当用 `while` 循环反复取，直到返回 0 ——
 *             因为一次 `readi` 可能够好几帧。
 */
int32_t audio_ring_pop(audio_ring_t *pst_ring, int16_t *pi16_dst,
                       uint32_t u32_n);

/**
 * @brief   当前可用样本数
 */
uint32_t audio_ring_count(const audio_ring_t *pst_ring);

/**
 * @brief   是否为空
 */
int32_t audio_ring_is_empty(const audio_ring_t *pst_ring);

/**
 * @brief   取统计快照
 *
 * @param   pst_ring     环形缓冲
 * @param   pu64_pushed  【出，可 NULL】
 * @param   pu64_popped  【出，可 NULL】
 * @param   pu64_dropped 【出，可 NULL】
 * @param   pu64_overflows 【出，可 NULL】
 */
void audio_ring_get_stats(const audio_ring_t *pst_ring, uint64_t *pu64_pushed,
                          uint64_t *pu64_popped, uint64_t *pu64_dropped,
                          uint64_t *pu64_overflows);

#ifdef __cplusplus
}
#endif

#endif /* AUDIO_RING_H_ */
