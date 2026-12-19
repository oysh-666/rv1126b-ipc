/**
 * @file    gcc_pacer.c
 * @brief   令牌桶匀速发送实现（关卡 9 步骤⑤）
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== 与参考实现对照 ====================
 *
 *   pion/interceptor@v0.1.28/pkg/gcc/leaky_bucket_pacer.go
 *     · pacingInterval = 5ms      → GCC_PACER_INTERVAL_MS
 *     · f = 1.5                   → GCC_PACER_RATE_MULT
 *     · budget = Δt_ms × rate / 8000  ★ 注意除以 8000，不是 8
 *     · 队列满：pion 无上限（无限增长）→ ★ 我们加了上限，见下
 *
 * ==================== ⚠️ 三个实现陷阱（都踩过或差点踩）====================
 *
 *   ① **`budget` 的除数必须是 8000，不是 8**
 *
 *      预算公式：`budget_bytes = Δt_ms × rate_bps / 8000`
 *
 *      推导：`字节 = 比特 / 8`，而 `Δt_ms` 要换成秒要除以 1000
 *            → `budget = (Δt_ms/1000) × rate / 8 = Δt_ms × rate / 8000`
 *
 *      ⚠️ 写成 `/8` 的话预算是**1000 倍**大 → 等于没有 pacing
 *         （一次性把整个队列发完，和原来一样突发）。
 *         而且因为每轮都超发，`budget -= n` 后还剩很多，
 *         内层 while 会一直取，直到队列空 —— **看起来"在工作"**
 *         （每个包都发出去了，没有丢失），但**完全没有起到摊平作用**。
 *         ⚠️ 这是本模块最隐蔽的 bug：没有任何错误，只是"没效果"。
 *         唯一能发现的途径就是**测量包间隔**。
 *
 *   ② **`lastSent` 的更新时机 + 夹住 Δt**
 *
 *      pion 每发一个包就 `lastSent = now`，预算基准是
 *      "上一个包发出的时刻"。这样在**队列持续非空**时
 *      不会累积误差（永远严格匀速）。
 *
 *      ⚠️⚠️ 但我最初以为"用上一个包当基准 → 永不累积"是**错的**：
 *         队列一旦**排空**（正常现象！），就再也没有包触发
 *         `lastSent` 更新 → Δt 无限增长 → 下次入队瞬间全发。
 *
 *      ★ 实测抓到的数据：空闲 500ms 后入队 30 个包，
 *        **20ms 内全部发出**（本应需要 96ms）。
 *
 *      ★ 修正：把 Δt 夹在 2 个 tick（10ms）以内。
 *        详见 `GCC_PACER_MAX_BUDGET_DELTA_US` 的注释。
 *      ⚠️ 这个 bug 是**测试 6 抓出来的**，靠"包都发出去了"这种弱断言
 *         完全测不到 —— 必须**测量发送时刻**才能发现。
 *
 *   ③ **`sendto` 必须在锁外**
 *
 *      SRTP 加密是有状态的（包计数器进 IV），必须串行。
 *      但 `sendto` 可能阻塞（网卡队列满、UDP 缓冲满）。
 *      如果持锁做 sendto，会把**入队**也一起卡住
 *      （发送线程在 gcc_pacer_enqueue 里等锁）
 *      → stream_queue 积压 → 帧被丢弃。
 *
 *      ★ 所以：锁内只做"取出包"（拷贝出队列、更新统计），
 *        锁外做 sendto。取出的那块缓存在队列槽位里，
 *        但槽位在 head 前移后就不再被生产/消费碰到 ——
 *        用局部拷贝更保险（1556 字节栈上拷贝，代价可接受）。
 */

/* ★ 项目约定：_GNU_SOURCE 必须在所有 include 之前（pthread_setname_np）*/
#define _GNU_SOURCE

#include "gcc_pacer.h"

/* ★ 用 GCC_RATE_DEFAULT_INIT_BPS 作为缺省速率（保持全项目一个来源）*/
#include "gcc_rate.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>/* ============================ 内部结构 ============================ */

struct gcc_pacer_t
{
    /* ---- 队列（环形）---- */
    gcc_pacer_packet_t *past_ring;      /**< 槽位数组（堆分配）*/
    uint32_t            u32_capacity;   /**< 槽位总数 */
    uint32_t            u32_head;       /**< 下一个取出位置 */
    uint32_t            u32_tail;       /**< 下一个写入位置 */
    uint32_t            u32_count;      /**< 当前包数 */

    /* ---- 配置 ---- */
    volatile uint32_t u32_target_bps;   /**< 目标码率（未乘 1.5）*/
    gcc_pacer_send_fn fn_send;
    void             *p_user;

    /* ---- 线程 ---- */
    pthread_t       st_thread;
    pthread_mutex_t st_lock;
    volatile int32_t s32_running;       /**< 1 = 线程在跑 */
    volatile int32_t s32_thread_live;   /**< 0 = 线程该退出 */

    /* ---- 统计（★ 只在锁内更新，避免需要原子操作）---- */
    gcc_pacer_stats_t st_stats;

    /* ---- pacing 状态（只在 pacer 线程里读写，无需锁）---- */
    int64_t s64_last_send_us;           /**< 上次真正发出包的时刻 */
};

/* ============================ 单调时钟 ============================ */

/** 取单调微秒。
 *  ★ 与 gcc_delay.c 同一个理由：板子无 RTC 电池，
 *    系统时间会被校正（2021 → 2026），用 CLOCK_REALTIME 会出现
 *    巨大的负时间差 → 预算算成无穷大 → 一次性全发（等于没有 pacing）。*/
static int64_t pacer_now_us(void)
{
    struct timespec st_ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &st_ts);

    return ((int64_t)st_ts.tv_sec * 1000000LL) +
           ((int64_t)st_ts.tv_nsec / 1000LL);
}

/* ============================ 队列操作（调用方已持锁）============================ */

static void ring_push(gcc_pacer_t *pst_pacer, const uint8_t *pu8_data,
                      uint32_t u32_len, int32_t s32_marker)
{
    gcc_pacer_packet_t *pst_slot = &pst_pacer->past_ring[pst_pacer->u32_tail];

    pst_slot->u32_len     = u32_len;
    pst_slot->s32_marker  = s32_marker;

    /* ★ 拷贝整个包字节 —— 见头文件里"为什么不存指针" */
    (void)memcpy(pst_slot->au8_data, pu8_data, u32_len);

    pst_pacer->u32_tail = (pst_pacer->u32_tail + 1u) % pst_pacer->u32_capacity;
    pst_pacer->u32_count++;

    return;
}

/* ============================ 创建 / 销毁 ============================ */

gcc_pacer_t *gcc_pacer_create(uint32_t u32_target_bps, gcc_pacer_send_fn fn_send,
                              void *p_user)
{
    gcc_pacer_t *pst_pacer;

    if (NULL == fn_send)
    {
        return NULL;
    }

    if (0u == u32_target_bps)
    {
        u32_target_bps = GCC_RATE_DEFAULT_INIT_BPS;
    }

    pst_pacer = (gcc_pacer_t *)calloc(1u, sizeof(*pst_pacer));
    if (NULL == pst_pacer)
    {
        return NULL;
    }

    pst_pacer->u32_capacity = GCC_PACER_MAX_QUEUE;
    pst_pacer->past_ring = (gcc_pacer_packet_t *)calloc(
        (size_t)pst_pacer->u32_capacity, sizeof(gcc_pacer_packet_t));

    if (NULL == pst_pacer->past_ring)
    {
        free(pst_pacer);
        return NULL;
    }

    pst_pacer->u32_target_bps = u32_target_bps;
    pst_pacer->fn_send        = fn_send;
    pst_pacer->p_user         = p_user;

    (void)pthread_mutex_init(&pst_pacer->st_lock, NULL);

    pst_pacer->s32_running     = 0;
    pst_pacer->s32_thread_live = 0;
    pst_pacer->s64_last_send_us = 0;

    return pst_pacer;
}

void gcc_pacer_destroy(gcc_pacer_t *pst_pacer)
{
    if (NULL == pst_pacer)
    {
        return;
    }

    /* ★ 先停线程（会 join），再释放内存 —— 顺序不能反，
     *   否则线程还在访问已经 free 的内存。*/
    (void)gcc_pacer_stop(pst_pacer);

    (void)pthread_mutex_destroy(&pst_pacer->st_lock);

    free(pst_pacer->past_ring);
    free(pst_pacer);

    return;
}

/* ============================ pacer 线程 ============================ */

static void *pacer_thread(void *p_arg)
{
    gcc_pacer_t *pst_pacer = (gcc_pacer_t *)p_arg;
    char         asz_name[16];

    (void)snprintf(asz_name, sizeof(asz_name), "gcc_pacer");
    (void)pthread_setname_np(pthread_self(), asz_name);

    /* ★ 基准时刻取"线程启动时刻"（不是 0）。
     *   用 0 的话第一次 tick 的 Δt 是"从系统启动到现在的微秒数"
     *   → 预算是天文数字 → 一次性把队列全发出去（突发）。*/
    pst_pacer->s64_last_send_us = pacer_now_us();

    while (0 != pst_pacer->s32_thread_live)
    {
        int64_t  s64_now;
        int64_t  s64_delta_us;
        uint32_t u32_rate;
        int64_t  s64_budget;
        int32_t  b_sent_any = 0;

        (void)usleep(GCC_PACER_INTERVAL_MS * 1000u);

        if (0 == pst_pacer->s32_thread_live)
        {
            break;
        }

        s64_now = pacer_now_us();

        /* ★ 时间基准是"上一个包发出的时刻"（见文件头陷阱 ②）*/
        s64_delta_us = s64_now - pst_pacer->s64_last_send_us;

        if (s64_delta_us <= 0)
        {
            continue;
        }

        /* ================================================================
         * ★★★ 关键：夹住 Δt（预算【绝不能】跨空闲累积）
         *
         * ⚠️⚠️ 这是本模块最容易写错、后果最严重的一处。原始实现
         *      （以及 pion）都直接用 `now - lastSent`，看起来合理，
         *      但有个致命漏洞：
         *
         *   **lastSent 只在"发出包"时更新。队列空的时候没有任何包
         *     发出 → lastSent 永远不动 → Δt 无限增长。**
         *
         *   追踪一个真实场景（4Mbps 目标 → pacer 6Mbps）：
         *
         *     帧率 30fps → 每 33ms 一帧 → 一帧约 16.5 KB
         *     16.5 KB 在 6Mbps 下只需 22ms 发完
         *     → 每帧后都有约 11ms 队列是【空的】
         *     → 下帧入队时 Δt 已累积 11ms
         *     → 预算 = 11ms × 6Mbps / 8 = 8.25 KB ≈ **7 个包瞬间发出**
         *
         *   ★ 而且队列排空是【常态】而非异常（只要 pacer 速率 > 平均码率，
         *     队列就一定会周期性排空）。所以这个突发【每帧都会发生】。
         *
         *   ⚠️ 极端情况更糟：卡顿 / 低帧率 / 重连后空闲 500ms
         *     → 预算累积 375 KB → **整个 IDR 帧一次性冲出去** ——
         *     比不加 pacer 还差（因为更集中）。
         *
         *   ★ 修法：把 Δt 夹在 2 个 tick 以内。
         *     上限 2 tick = 10ms → 最大突发 = 10ms × 6Mbps = 7.5 KB ≈ 6 个包。
         *     相比无 pacer 的一帧 95 个包，仍是 15 倍以上的改善。
         *
         *   ★ 为什么不用"每个 tick 无条件更新 last_sent"：
         *     那样会把"tick 内没用完的零头"也丢掉 ——
         *     预算 3750 字节但只用了 3600，剩 150 会被丢弃。
         *     虽然损失不大（约 4%），但更重要的是：那样就失去了
         *     对 tick 唤醒抖动的容忍能力（VM/负载高时 tick 会迟到）。
         *     夹住 Δt 既阻止长空闲累积，又保留小范围的补齐能力。
         * ================================================================ */
        if (s64_delta_us > GCC_PACER_MAX_BUDGET_DELTA_US)
        {
            s64_delta_us = GCC_PACER_MAX_BUDGET_DELTA_US;
        }

        /* ---- 读速率并乘 1.5（★ 见头文件"为什么 1.5 倍"）---- */
        u32_rate = (uint32_t)((double)pst_pacer->u32_target_bps *
                              GCC_PACER_RATE_MULT);

        /* ---- 算预算（★ 除 8000，见文件头陷阱 ①）----
         *
         *  budget_bytes = Δt_us × rate_bps / 8e6
         *               = Δt_us / 1000 (ms) × rate / 8000
         *
         * ⚠️ 用 int64 计算防溢出：
         *    Δt_us 最大约 1e6（1 秒），rate 最大 12 Mbps → 积 1.2e13，
         *    超过 32 位（2.1e9），必须用 64 位。*/
        s64_budget = (s64_delta_us * (int64_t)u32_rate) / 8000000LL;

        /* ---- 内层循环：预算够就发 ---- */
        for (;;)
        {
            gcc_pacer_packet_t st_pkt;      /* ★ 局部拷贝，锁外 sendto */
            int32_t            b_have = 0;

            if (s64_budget <= 0)
            {
                break;
            }

            (void)pthread_mutex_lock(&pst_pacer->st_lock);

            if (pst_pacer->u32_count > 0u)
            {
                gcc_pacer_packet_t *pst_slot =
                    &pst_pacer->past_ring[pst_pacer->u32_head];

                (void)memcpy(&st_pkt, pst_slot, sizeof(st_pkt));

                pst_pacer->u32_head =
                    (pst_pacer->u32_head + 1u) % pst_pacer->u32_capacity;
                pst_pacer->u32_count--;

                b_have = 1;
            }

            pst_pacer->st_stats.u32_queue_len = pst_pacer->u32_count;

            (void)pthread_mutex_unlock(&pst_pacer->st_lock);

            if (0 == b_have)
            {
                break;      /* 队列空 */
            }

            /* ---- ★ sendto 在锁外（见文件头陷阱 ③）---- */
            {
                int32_t s32_ret = pst_pacer->fn_send(pst_pacer->p_user,
                                                     st_pkt.au8_data,
                                                     st_pkt.u32_len,
                                                     st_pkt.s32_marker);

                (void)pthread_mutex_lock(&pst_pacer->st_lock);

                if (0 == s32_ret)
                {
                    /* ★ 计数的是【包字节数】，含 RTP 头 —— 那才是真实占用。
                     *   注意这里用 u32_len 而不是加 12：u32_len 已经是
                     *   完整包长（打包时算好的）。*/
                    pst_pacer->st_stats.u64_sent++;
                    pst_pacer->st_stats.u64_bytes_sent += (uint64_t)st_pkt.u32_len;
                }
                else
                {
                    pst_pacer->st_stats.u64_send_errors++;
                }

                (void)pthread_mutex_unlock(&pst_pacer->st_lock);
            }

            /* ---- 扣预算 + 前移时间基准（★ 陷阱 ②）---- */
            s64_budget -= (int64_t)st_pkt.u32_len;
            pst_pacer->s64_last_send_us = pacer_now_us();
            b_sent_any = 1;
        }

        if (0 == b_sent_any)
        {
            (void)pthread_mutex_lock(&pst_pacer->st_lock);
            pst_pacer->st_stats.u64_budget_ticks++;
            (void)pthread_mutex_unlock(&pst_pacer->st_lock);
        }
    }

    return NULL;
}

/* ============================ 启动 / 停止 ============================ */

int32_t gcc_pacer_start(gcc_pacer_t *pst_pacer)
{
    int32_t s32_ret = 0;

    if (NULL == pst_pacer)
    {
        return -1;
    }

    /* ★ 用锁保护整个状态转换（而不是只保护 s32_running 一次读）。
     *   为什么不能只查一下：两个线程同时通过检查 → 会创建两个 pacer 线程
     *   → 两个线程同时从队列取包 → **包被重复发送**，且统计翻倍。
     *   ⚠️ 这是"依赖调用方约定"与"由构造保证"的差别 —— 后者才可靠。
     *      （参考关卡 8 的 `srtp_init()` 竞态：同样是"裸静态标志"的问题。）*/
    (void)pthread_mutex_lock(&pst_pacer->st_lock);

    if (0 != pst_pacer->s32_running)
    {
        s32_ret = 0;        /* 幂等 */
    }
    else
    {
        pst_pacer->s32_thread_live = 1;

        if (0 != pthread_create(&pst_pacer->st_thread, NULL, pacer_thread,
                                pst_pacer))
        {
            pst_pacer->s32_thread_live = 0;
            s32_ret = -1;
        }
        else
        {
            pst_pacer->s32_running = 1;
        }
    }

    (void)pthread_mutex_unlock(&pst_pacer->st_lock);

    return s32_ret;
}

int32_t gcc_pacer_stop(gcc_pacer_t *pst_pacer)
{
    int32_t s32_need_join = 0;

    if (NULL == pst_pacer)
    {
        return -1;
    }

    /* ★ 锁内只做状态转换，【不能】在锁内 join ——
     *   pacer_thread 也要拿这把锁（取包/写统计），
     *   持锁 join 会形成**自己等自己**的死锁。*/
    (void)pthread_mutex_lock(&pst_pacer->st_lock);

    if (0 != pst_pacer->s32_running)
    {
        pst_pacer->s32_thread_live = 0;
        s32_need_join = 1;
    }

    (void)pthread_mutex_unlock(&pst_pacer->st_lock);

    if (0 == s32_need_join)
    {
        return 0;       /* 幂等 */
    }

    (void)pthread_join(pst_pacer->st_thread, NULL);

    (void)pthread_mutex_lock(&pst_pacer->st_lock);
    pst_pacer->s32_running = 0;
    (void)pthread_mutex_unlock(&pst_pacer->st_lock);

    return 0;
}

/* ============================ 入队 ============================ */

int32_t gcc_pacer_enqueue(gcc_pacer_t *pst_pacer, const uint8_t *pu8_data,
                          uint32_t u32_len, int32_t s32_marker)
{
    int32_t s32_ret = 0;

    if ((NULL == pst_pacer) || (NULL == pu8_data))
    {
        return -2;
    }

    if ((0u == u32_len) || (u32_len > GCC_PACER_MAX_PACKET_BYTES))
    {
        return -2;
    }

    (void)pthread_mutex_lock(&pst_pacer->st_lock);

    if (pst_pacer->u32_count >= pst_pacer->u32_capacity)
    {
        /* ★ 队列满 → 丢【新】包（见头文件"丢最旧还是丢最新"）
         *   保持队列的顺序性和完整性。*/
        pst_pacer->st_stats.u64_dropped_queue_full++;
        s32_ret = -1;
    }
    else
    {
        ring_push(pst_pacer, pu8_data, u32_len, s32_marker);
        pst_pacer->st_stats.u64_enqueued++;
        pst_pacer->st_stats.u32_queue_len = pst_pacer->u32_count;
    }

    (void)pthread_mutex_unlock(&pst_pacer->st_lock);

    return s32_ret;
}

/* ============================ 码率 ============================ */

void gcc_pacer_set_target_bps(gcc_pacer_t *pst_pacer, uint32_t u32_target_bps)
{
    if (NULL == pst_pacer)
    {
        return;
    }

    if (0u == u32_target_bps)
    {
        return;
    }

    /* ★ 不加锁 —— 读多写少，且"差一个 tick 用旧值"完全无害。
     *   用 volatile 保证不会被编译器优化成只读一次。*/
    pst_pacer->u32_target_bps = u32_target_bps;

    return;
}

uint32_t gcc_pacer_get_target_bps(const gcc_pacer_t *pst_pacer)
{
    if (NULL == pst_pacer)
    {
        return 0u;
    }

    return pst_pacer->u32_target_bps;
}

/* ============================ 统计 / flush ============================ */

void gcc_pacer_get_stats(const gcc_pacer_t *pst_pacer,
                         gcc_pacer_stats_t *pst_out)
{
    if ((NULL == pst_pacer) || (NULL == pst_out))
    {
        return;
    }

    /* ★ const 指针转非 const 去加锁 —— 统计读需要一致的快照。
     *   这是唯一在 const 函数里加锁的地方，可接受。*/
    (void)pthread_mutex_lock((pthread_mutex_t *)&pst_pacer->st_lock);
    (void)memcpy(pst_out, &pst_pacer->st_stats, sizeof(*pst_out));
    (void)pthread_mutex_unlock((pthread_mutex_t *)&pst_pacer->st_lock);

    return;
}

void gcc_pacer_flush(gcc_pacer_t *pst_pacer)
{
    if (NULL == pst_pacer)
    {
        return;
    }

    (void)pthread_mutex_lock(&pst_pacer->st_lock);

    pst_pacer->u32_head  = 0u;
    pst_pacer->u32_tail  = 0u;
    pst_pacer->u32_count = 0u;
    pst_pacer->st_stats.u32_queue_len = 0u;

    /* ★ 时间基准也要重置 —— 否则新客户端接入后第一个 tick 的
     *   Δt 是"距上次发送的间隔"，可能很大 → 一次性全发。
     *
     *   ⚠️ 这一步必须在【锁内】：pacer 线程正在读 s64_last_send_us，
     *      锁外写它是数据竞争（虽然 int64 赋值在 x86-64 上原子，
     *      但语义上不干净，且换到 32 位平台就会撕裂）。
     *
     *   ⚠️ 注意 Δt 本来就被 GCC_PACER_MAX_BUDGET_DELTA_US 夹住了，
     *      所以即使这里不重置也不会造成大突发。但重置更符合意图
     *      （新客户端不该继承旧客户端的 pacing 相位）。*/
    pst_pacer->s64_last_send_us = pacer_now_us();

    (void)pthread_mutex_unlock(&pst_pacer->st_lock);

    return;
}
