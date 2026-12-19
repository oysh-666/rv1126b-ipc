/* ============================================================================
 * test_rtp_opus.c —— rtp_opus 宿主机单测（关卡 10）
 * ============================================================================
 *
 * ★★ 本测试存在的核心目的：【把 960 这个数字钉死】
 *
 *   本模块最容易错、后果最严重的地方是 RTP 时间戳增量：
 *
 *       960 = 20ms × 48000Hz   ← ✅ 正确（RFC 7587）
 *       320 = 20ms × 16000Hz   ← ❌ 直觉陷阱（那是采集率）
 *
 *   写错的后果：浏览器认为音频慢了 3 倍 → 抖动缓冲无限增长
 *   → 声音越来越延迟，最终丢弃。而**板子侧一切正常**
 *   （采集正常、编码正常、发包正常）——
 *   与视频侧刚修的"按固定 fps 合成时间戳"是同一类错误，
 *   那次花了很久才定位。
 *
 *   → 所以这个单测不测"大概对不对"，而是**逐帧断言**：
 *       第 N 帧的时间戳必须精确等于  ts0 + N × 960
 *
 * ★ 编译运行（在 app/ 目录下）：
 *     gcc -std=gnu11 -O2 -Wall -Wextra -Werror -Wshadow -I. \
 *         tools/net/rtp/test_rtp_opus.c lib/net/rtp/rtp_opus.c \
 *         lib/log/cam_log.c -o /tmp/test_rtp_opus -lm -lpthread
 * ============================================================================ */

#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define _GNU_SOURCE
#include "lib/net/rtp/rtp_opus.h"
#include "lib/net/rtp/rtp_twcc_counter.h"
#include <pthread.h>
#include "lib/codec/audio/opus_encoder.h"

/* ================================================================
 * ★★ 编译期断言：两个模块的帧长必须一致
 *
 *   为什么需要（设计说明）：
 *     `rtp_opus.c` 【有意】不 include `opus_encoder.h` ——
 *     它是纯打包逻辑，不该依赖编码库（否则单测要链 libopus）。
 *
 *     ⚠️ 代价：两边各自定义了 FRAME_MS = 20，
 *        若有人只改一边（比如编码改成 40ms 帧），
 *        编译**不会报错** —— 但 RTP 时间戳增量会与实际帧长脱节
 *        → 接收端时间轴错乱（正是本模块最怕的那类 bug）。
 *
 *   ★ 所以把耦合关系在这里钉死：两边不一致 → **编译直接失败**。
 *     这比"靠 include 传递 + 没人检查"可靠得多。
 * ================================================================ */
#if (RTP_OPUS_FRAME_MS != AUDIO_OPUS_FRAME_MS)
#error "rtp_opus 与 audio_opus 的帧长不一致！\
RTP 时间戳增量会与实际帧长脱节 → 接收端时间轴错乱。\
请同步修改 rtp_opus.h 的 RTP_OPUS_FRAME_MS 与 opus_encoder.h 的 AUDIO_OPUS_FRAME_MS"
#endif

/* ★ 同理：RTP 时钟必须恒为 48000（RFC 7587）*/
#if (RTP_OPUS_CLOCK_HZ != 48000u)
#error "Opus 的 RTP 时钟必须恒为 48000（RFC 7587 §4.1）"
#endif

/* ★ 时间戳增量必须等于 帧长(ms) × 48 —— 把公式本身也钉住 */
#if (RTP_OPUS_TS_INCREMENT != (RTP_OPUS_FRAME_MS * 48u))
#error "RTP 时间戳增量公式错误：应为 帧长(ms) × 48"
#endif

/* ============================ 测试框架 ============================ */

static int32_t g_pass = 0;
static int32_t g_fail = 0;

#define CHECK(cond, fmt, ...)                                                 \
    do                                                                        \
    {                                                                         \
        if (cond)                                                             \
        {                                                                     \
            g_pass++;                                                         \
        }                                                                     \
        else                                                                  \
        {                                                                     \
            g_fail++;                                                         \
            printf("  ✗ [%s:%d] " fmt "\n", __FILE__, __LINE__,               \
                   ##__VA_ARGS__);                                            \
        }                                                                     \
    } while (0)

/* ============================ 捕获回调 ============================ */

#define MAX_CAP_PKTS (256)

typedef struct
{
    uint8_t  au8_data[MAX_CAP_PKTS][RTP_MAX_PACKET_BYTES];
    uint32_t au32_len[MAX_CAP_PKTS];
    int32_t  as32_marker[MAX_CAP_PKTS];
    int32_t  s32_count;
    int32_t  s32_fail_next;     /**< 非 0 = 下一个回调返回失败 */
} capture_t;

static int32_t on_send(void *p_ctx, const uint8_t *pu8_data, uint32_t u32_len,
                       int32_t s32_marker)
{
    capture_t *pst_cap = (capture_t *)p_ctx;

    if (0 != pst_cap->s32_fail_next)
    {
        pst_cap->s32_fail_next = 0;
        return -1;
    }

    if (pst_cap->s32_count < MAX_CAP_PKTS)
    {
        (void)memcpy(pst_cap->au8_data[pst_cap->s32_count], pu8_data, u32_len);
        pst_cap->au32_len[pst_cap->s32_count] = u32_len;
        pst_cap->as32_marker[pst_cap->s32_count] = s32_marker;
        pst_cap->s32_count++;
    }

    return 0;
}

/* 从 RTP 头取字段（大端）*/
static uint16_t rtp_seq(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[2] << 8) | (uint16_t)p[3]);
}

static uint32_t rtp_ts(const uint8_t *p)
{
    return ((uint32_t)p[4] << 24) | ((uint32_t)p[5] << 16) |
           ((uint32_t)p[6] << 8) | (uint32_t)p[7];
}

static uint32_t rtp_ssrc(const uint8_t *p)
{
    return ((uint32_t)p[8] << 24) | ((uint32_t)p[9] << 16) |
           ((uint32_t)p[10] << 8) | (uint32_t)p[11];
}

/* ============================ 测试 1：时间戳增量 ★★★ ============================ */

static void test_timestamp_increment(void)
{
    rtp_opus_t  st_opus;
    capture_t   st_cap;
    uint8_t     au8_opus[80];
    uint32_t    u32_ts0;
    int32_t     i;
    int32_t     s32_bad = 0;

    printf("\n[1] ★★★ 时间戳增量必须是 %u（不是 %u）\n",
           RTP_OPUS_TS_INCREMENT, AUDIO_OPUS_FRAME_SAMPLES);

    /* ---- 先验证宏本身 ---- */
    CHECK(960u == RTP_OPUS_TS_INCREMENT,
          "RTP_OPUS_TS_INCREMENT 应为 960（20ms × 48kHz），实为 %u",
          RTP_OPUS_TS_INCREMENT);
    CHECK(320u == AUDIO_OPUS_FRAME_SAMPLES,
          "AUDIO_OPUS_FRAME_SAMPLES 应为 320（20ms × 16kHz），实为 %u",
          AUDIO_OPUS_FRAME_SAMPLES);
    CHECK(RTP_OPUS_TS_INCREMENT != AUDIO_OPUS_FRAME_SAMPLES,
          "★ 两个值必须不同！相同说明有人把时钟率搞混了");

    (void)memset(&st_cap, 0, sizeof(st_cap));
    (void)memset(au8_opus, 0xAA, sizeof(au8_opus));

    (void)rtp_opus_init(&st_opus, 0x11223344u, RTP_OPUS_DEFAULT_PT);
    u32_ts0 = st_opus.u32_timestamp;

    /* ---- 发 50 帧，逐帧断言时间戳 ---- */
    for (i = 0; i < 50; i++)
    {
        uint32_t u32_expect = u32_ts0 + (uint32_t)i * RTP_OPUS_TS_INCREMENT;
        int32_t  s32_ret;

        s32_ret = rtp_opus_pack_frame(&st_opus, au8_opus,
                                      (uint32_t)sizeof(au8_opus),
                                      on_send, &st_cap);
        CHECK(RTP_OPUS_OK == s32_ret, "第 %d 帧打包失败 (%d)", i, s32_ret);

        /* ★ 核心断言：这一包【头上】的时间戳必须精确等于期望值 */
        {
            uint32_t u32_got = rtp_ts(st_cap.au8_data[i]);

            if (u32_got != u32_expect)
            {
                s32_bad++;
                if (s32_bad <= 3)    /* 只打前 3 个，避免刷屏 */
                {
                    printf("      ✗ 第 %d 帧时间戳错误："
                           "got=%u expect=%u (差 %d)\n",
                           i, u32_got, u32_expect,
                           (int32_t)(u32_got - u32_expect));
                }
            }
        }
    }

    CHECK(0 == s32_bad, "有 %d 帧时间戳不符合 ts0 + N×%u",
          s32_bad, RTP_OPUS_TS_INCREMENT);

    /* ---- 再验一次"相邻差 == 960"（独立于起点，更能说明问题）---- */
    {
        int32_t s32_gap_bad = 0;

        for (i = 1; i < 50; i++)
        {
            uint32_t u32_prev = rtp_ts(st_cap.au8_data[i - 1]);
            uint32_t u32_cur  = rtp_ts(st_cap.au8_data[i]);

            if ((u32_cur - u32_prev) != RTP_OPUS_TS_INCREMENT)
            {
                s32_gap_bad++;
            }
        }

        CHECK(0 == s32_gap_bad, "有 %d 处相邻帧时间戳差 != %u",
              s32_gap_bad, RTP_OPUS_TS_INCREMENT);
    }

    printf("      50 帧全部符合 ts = ts0 + N×%u ✓\n", RTP_OPUS_TS_INCREMENT);
}

/* ============================ 测试 2：载荷无额外头 ============================ */

static void test_no_extra_header(void)
{
    rtp_opus_t  st_opus;
    capture_t   st_cap;
    uint8_t     au8_opus[80];
    int32_t     s32_ret;
    uint32_t    u32_expect_len;

    printf("\n[2] Opus 载荷后不加任何额外头\n");

    (void)memset(&st_cap, 0, sizeof(st_cap));
    (void)memset(au8_opus, 0x5A, sizeof(au8_opus));

    (void)rtp_opus_init(&st_opus, 0x11223344u, RTP_OPUS_DEFAULT_PT);
    /* ★ 关掉 twcc，让包长只含 RTP 头 + 载荷 */
    (void)rtp_opus_set_twcc_ext_id(&st_opus, 0u);

    s32_ret = rtp_opus_pack_frame(&st_opus, au8_opus,
                                  (uint32_t)sizeof(au8_opus),
                                  on_send, &st_cap);
    CHECK(RTP_OPUS_OK == s32_ret, "打包失败 (%d)", s32_ret);

    u32_expect_len = RTP_HEADER_BYTES + (uint32_t)sizeof(au8_opus);
    CHECK(u32_expect_len == st_cap.au32_len[0],
          "包长应为 %u (12 头 + 80 载荷)，实为 %u —— 多了或少了几字节？",
          u32_expect_len, st_cap.au32_len[0]);

    /* ---- 逐字节核对载荷内容（★ 确认没被改动/加头）---- */
    {
        uint32_t u32_i;
        int32_t  s32_diff = 0;

        for (u32_i = 0; u32_i < sizeof(au8_opus); u32_i++)
        {
            if (st_cap.au8_data[0][RTP_HEADER_BYTES + u32_i] != au8_opus[u32_i])
            {
                s32_diff++;
            }
        }

        CHECK(0 == s32_diff, "载荷有 %d 字节被改动", s32_diff);
    }

    /* ---- 验 RTP 头字段 ---- */
    CHECK(0x80u == st_cap.au8_data[0][0],
          "RTP 头第 0 字节应为 0x80（V=2,无扩展），实为 0x%02X",
          st_cap.au8_data[0][0]);
    CHECK(RTP_OPUS_DEFAULT_PT == (st_cap.au8_data[0][1] & 0x7Fu),
          "PT 应为 %u，实为 %u",
          RTP_OPUS_DEFAULT_PT, st_cap.au8_data[0][1] & 0x7Fu);
    CHECK(0u == (st_cap.au8_data[0][1] & 0x80u),
          "★ M 位必须为 0（音频恒置 0，见 rtp_opus.h 说明）");
    CHECK(0x11223344u == rtp_ssrc(st_cap.au8_data[0]),
          "SSRC 应为 0x11223344，实为 0x%08X", rtp_ssrc(st_cap.au8_data[0]));
}

/* ============================ 测试 3：twcc 共享分配器 ============================ */

static void test_twcc_sharing(void)
{
    rtp_opus_t         st_a;
    rtp_opus_t         st_b;
    capture_t          st_cap;
    uint8_t            au8_opus[80];
    rtp_twcc_counter_t st_counter;
    int32_t            i;

    printf("\n[3] TWCC 序号共享分配器（音视频共用序号空间）\n");

    (void)memset(&st_cap, 0, sizeof(st_cap));
    (void)memset(au8_opus, 0x11, sizeof(au8_opus));

    /* ---- 模拟两个打包器（视频 / 音频）共用一个分配器 ---- */
    (void)rtp_twcc_counter_init(&st_counter, 0x1000u);

    (void)rtp_opus_init(&st_a, 0xAAAA0001u, 111u);
    (void)rtp_opus_init(&st_b, 0xBBBB0002u, 111u);
    (void)rtp_opus_set_twcc_ext_id(&st_a, 5u);
    (void)rtp_opus_set_twcc_ext_id(&st_b, 5u);
    CHECK(RTP_OPUS_OK == rtp_opus_set_twcc_counter(&st_a, &st_counter),
          "st_a 设置共享分配器失败");
    CHECK(RTP_OPUS_OK == rtp_opus_set_twcc_counter(&st_b, &st_counter),
          "st_b 设置共享分配器失败");

    /* ---- 交替发包，序号必须是连续的单一序列 ---- */
    for (i = 0; i < 10; i++)
    {
        uint16_t u16_expect = (uint16_t)(0x1000u + (uint16_t)i);

        (void)rtp_opus_pack_frame(&st_a, au8_opus, 80u, on_send, &st_cap);

        /* ★ 关键：打包【之后】读缓存 —— 它记的是本包用的号 */
        CHECK(u16_expect == rtp_opus_get_last_twcc_seq(&st_a),
              "第 %d 次: st_a 序号应为 0x%04X，实为 0x%04X",
              i, u16_expect, rtp_opus_get_last_twcc_seq(&st_a));
    }

    for (i = 0; i < 10; i++)
    {
        uint16_t u16_expect = (uint16_t)(0x1000u + 10u + (uint16_t)i);

        (void)rtp_opus_pack_frame(&st_b, au8_opus, 80u, on_send, &st_cap);

        CHECK(u16_expect == rtp_opus_get_last_twcc_seq(&st_b),
              "第 %d 次: st_b 序号应为 0x%04X，实为 0x%04X（共享失败？）",
              i, u16_expect, rtp_opus_get_last_twcc_seq(&st_b));
    }

    CHECK((0x1000u + 20u) == rtp_twcc_counter_peek(&st_counter),
          "共享分配器的下一个值应为 0x1000+20 = %u，实为 %u",
          0x1000u + 20u, rtp_twcc_counter_peek(&st_counter));

    /* ---- 验包内扩展区的序号确实是这个共享序列 ---- */
    {
        int32_t s32_bad = 0;

        for (i = 0; i < 20; i++)
        {
            const uint8_t *p = st_cap.au8_data[i];
            uint16_t       u16_want = (uint16_t)(0x1000u + (uint16_t)i);
            uint16_t       u16_got;

            /* 扩展在 RTP 头之后：12 = 魔数(2) + 长度(2) + 元素头(1) */
            u16_got = (uint16_t)(((uint16_t)p[12u + 5u] << 8) |
                                 (uint16_t)p[12u + 6u]);

            if (u16_got != u16_want)
            {
                s32_bad++;
            }
        }

        CHECK(0 == s32_bad,
              "有 %d 个包的 twcc 扩展序号与共享序列不符", s32_bad);
    }

    printf("      20 个包（两个打包器交替）序号连续 0x1000~0x1013 ✓\n");

    rtp_twcc_counter_destroy(&st_counter);
}

/* ============================ 测试 3b：分配器并发 ★★★ ============================ */

/**
 * @brief ★★★ 多线程并发分配 —— 验证"绝不重号"
 *
 * ⚠️⚠️ 这个测试是本模块存在的**唯一理由**，必须理解它在防什么：
 *
 *   `transport-cc` 是 per-transport 的 → 音视频必须共用一个序号空间。
 *   而音视频在**不同线程**（视频发送线程 / 音频采集线程）——
 *   于是并发出现。
 *
 *   ⚠️ 如果用"读当前值 → 填包头 → 发包 → 递增"的写法，
 *      两个线程会在中间交错，**拿到同一个号**：
 *
 *          线程A 读 100 | 线程B 读 100 | A 写 101 | B 写 101
 *
 *   ★ 后果：TWCC 反馈里两个不同包报同一序号 →
 *     浏览器算到达间隔时把它们当成同一个包 →
 *     延迟梯度出现**系统性偏差** → 虚假拥塞信号 → 无端降码率。
 *     ⚠️ 而这是**偶发**的（取决于调度），靠人肉测试几乎不可能发现。
 *
 *   ★★ 所以必须用**多线程压力测试**来验证：
 *        4 个线程 × 各分配 25000 个 = 10 万个号，
 *        收集起来检查是否有重复。
 *
 *   ⚠️ 但要注意：加锁的原子性只能保证"不重号"，
 *      不能保证"号与分配顺序一致"（那需要更大的临界区，没必要）。
 *      所以断言的是：
 *        ① 无重复
 *        ② 总数正确
 *        ③ 值的集合恰好是连续的区间（证明没有跳号/丢号）
 */
#define CONC_THREADS    (4)
#define CONC_PER_THREAD (25000)
#define CONC_TOTAL      (CONC_THREADS * CONC_PER_THREAD)

typedef struct
{
    rtp_twcc_counter_t *pst_counter;
    uint16_t            au16_out[CONC_PER_THREAD];
} conc_ctx_t;

static void *conc_worker(void *p_arg)
{
    conc_ctx_t *pst_ctx = (conc_ctx_t *)p_arg;
    int32_t     i;

    for (i = 0; i < CONC_PER_THREAD; i++)
    {
        pst_ctx->au16_out[i] = rtp_twcc_counter_alloc(pst_ctx->pst_counter);
    }

    return NULL;
}

static void test_counter_concurrency(void)
{
    rtp_twcc_counter_t st_counter;
    conc_ctx_t         ast_ctx[CONC_THREADS];
    pthread_t          ast_th[CONC_THREADS];
    /* ★ 每个值被分配的次数（65536 个 uint16 = 128KB，栈上放不下 → static）*/
    static uint16_t    au16_count[65536];
    int32_t            i, t;
    int32_t            s32_too_many = 0;
    int32_t            s32_never    = 0;
    int32_t            s32_expect2  = 0;
    uint32_t           u32_total    = 0u;

    printf("\n[3b] ★★★ 分配器并发（%d 线程 × %d 次 = %d 个号）\n",
           CONC_THREADS, CONC_PER_THREAD, CONC_TOTAL);

    /* ================================================================
     * ★★ 计数方式的选择（这里我第一版写错了一次，记下来）
     *
     * ⚠️ 第一版我用的判据是："按【收集顺序】取前 65536 个，
     *    检查每个值恰好出现一次"。
     *
     *   ★ 这是**错的**：收集顺序（线程0 的全部 → 线程1 的全部 → ...）
     *     与**分配顺序**完全不同（4 个线程在时间上是交错的）。
     *     所以"前 65536 个"这个集合本身就是零散的 ——
     *     里面既有 >65535 的值（回绕后与小的重复），
     *     又缺了很多 <65536 的值。
     *     结果是**测试自己报了 17734 个"重复"**，而实现是对的。
     *
     *   ⚠️ 这是本会话第三次"验证程序自己出错"：
     *     ① audio_chain_test 的"理论跨度"off-by-one
     *     ② test_rtp_opus 的 `20u == u16_shared` 漏了起点
     *     ③ 本例（收集顺序 ≠ 分配顺序）
     *   ★ 教训已经很清楚了：**看到"数据明显不对"时，
     *     先检查测试的辅助逻辑（顺序假设/公式/边界），再怀疑被测代码。**
     *
     * ★★ 正确判据：统计每个值出现的**次数**。
     *    16 位空间有 65536 个值，我们分配 CONC_TOTAL(100000) 次。
     *
     *    若分配是原子的 → 分配序列恰好是
     *        0,1,2,...,65535, 0,1,2,...,34463
     *    即每个值出现 **1 或 2 次**，且：
     *      · 没有任何值出现 0 次（因为 100000 > 65536）
     *      · 没有任何值出现 ≥3 次
     *      · 出现 2 次的值恰好有 100000 - 65536 = 34464 个
     *
     *    ⚠️ 若分配**不是**原子的（丢失递增）→
     *       某些值会被拿 3+ 次，另一些 0 次 ——
     *       这正是我们要抓的。
     * ================================================================ */
    (void)memset(au16_count, 0, sizeof(au16_count));

    (void)rtp_twcc_counter_init(&st_counter, 0u);

    for (t = 0; t < CONC_THREADS; t++)
    {
        ast_ctx[t].pst_counter = &st_counter;
        if (0 != pthread_create(&ast_th[t], NULL, conc_worker, &ast_ctx[t]))
        {
            CHECK(0, "线程 %d 创建失败", t);
            return;
        }
    }

    for (t = 0; t < CONC_THREADS; t++)
    {
        (void)pthread_join(ast_th[t], NULL);
    }

    /* ---- 统计每个值的出现次数 ---- */
    for (t = 0; t < CONC_THREADS; t++)
    {
        for (i = 0; i < CONC_PER_THREAD; i++)
        {
            uint16_t u16_v = ast_ctx[t].au16_out[i];

            au16_count[u16_v]++;
            u32_total++;
        }
    }

    /* ---- 逐条判据 ---- */
    {
        uint32_t k;

        for (k = 0u; k < 65536u; k++)
        {
            if (0u == au16_count[k])
            {
                s32_never++;
            }
            else if (au16_count[k] > 2u)
            {
                s32_too_many++;
            }
            else if (2u == au16_count[k])
            {
                s32_expect2++;
            }
        }
    }

    CHECK(0 == s32_too_many,
          "★★★ 有 %d 个值被分配了 3 次以上！—— 说明分配不是原子的"
          "（并发下丢号，会让 TWCC 反馈失去意义）", s32_too_many);

    CHECK(0 == s32_never,
          "★★★ 有 %d 个值从未被分配（跳号）—— 说明递增有丢失",
          s32_never);

    CHECK((CONC_TOTAL - 65536) == s32_expect2,
          "★ 出现 2 次的值应为 %d 个（%d - 65536），实为 %d",
          CONC_TOTAL - 65536, CONC_TOTAL, s32_expect2);

    CHECK(CONC_TOTAL == (int32_t)u32_total,
          "★ 总分配数应为 %d，实为 %u", CONC_TOTAL, u32_total);

    printf("      %d 个号在 %d 线程下：每个值恰好出现 1 或 2 次"
           "（无 0 次、无 ≥3 次）✓\n", CONC_TOTAL, CONC_THREADS);

    rtp_twcc_counter_destroy(&st_counter);
}

/* ============================ 测试 4：扩展格式 ============================ */

static void test_twcc_extension_format(void)
{
    rtp_opus_t st_opus;
    capture_t  st_cap;
    uint8_t    au8_opus[80];

    printf("\n[4] twcc 头扩展字节格式（RFC 8285 one-byte）\n");

    (void)memset(&st_cap, 0, sizeof(st_cap));
    (void)memset(au8_opus, 0x22, sizeof(au8_opus));

    (void)rtp_opus_init(&st_opus, 0x11223344u, 111u);
    (void)rtp_opus_set_twcc_ext_id(&st_opus, 5u);
    (void)rtp_opus_pack_frame(&st_opus, au8_opus, 80u, on_send, &st_cap);

    {
        const uint8_t *p = st_cap.au8_data[0];

        /* ---- X 位必须置起（否则浏览器忽略扩展）---- */
        CHECK(0u != (p[0] & 0x10u), "RTP 头第 0 字节的 X 位必须为 1");

        /* ---- 包长 = 12 + 8(扩展) + 80 ---- */
        CHECK((RTP_HEADER_BYTES + RTP_EXT_TOTAL_BYTES + 80u) ==
              st_cap.au32_len[0],
              "包长应为 %u，实为 %u",
              RTP_HEADER_BYTES + RTP_EXT_TOTAL_BYTES + 80u,
              st_cap.au32_len[0]);

        /* ---- 魔数 0xBEDE ---- */
        CHECK(0xBEu == p[12], "扩展魔数高字节应为 0xBE，实为 0x%02X", p[12]);
        CHECK(0xDEu == p[13], "扩展魔数低字节应为 0xDE，实为 0x%02X", p[13]);

        /* ---- 长度字段 = 1（单位 4 字节，不含这 4 字节）---- */
        CHECK(0x00u == p[14], "扩展长度高字节应为 0，实为 0x%02X", p[14]);
        CHECK(0x01u == p[15], "扩展长度低字节应为 1，实为 0x%02X", p[15]);

        /* ---- 元素头 = (ID << 4) | (数据长度 - 1) = (5<<4)|1 = 0x51 ---- */
        CHECK(0x51u == p[16],
              "元素头应为 0x51 (ID=5, 长度-1=1)，实为 0x%02X", p[16]);

        /* ---- 填充字节（补齐到 4 字节边界）---- */
        CHECK(0x00u == p[19], "填充字节应为 0，实为 0x%02X", p[19]);
    }
}

/* ============================ 测试 5：发送失败不递增 ============================ */

static void test_send_fail_no_increment(void)
{
    rtp_opus_t st_opus;
    capture_t  st_cap;
    uint8_t    au8_opus[80];
    uint16_t   u16_seq_before;
    uint32_t   u32_ts_before;
    int32_t    s32_ret;

    printf("\n[5] 发送失败时 seq / timestamp 不递增\n");

    (void)memset(&st_cap, 0, sizeof(st_cap));
    (void)memset(au8_opus, 0x33, sizeof(au8_opus));

    (void)rtp_opus_init(&st_opus, 0x11223344u, 111u);
    (void)rtp_opus_set_twcc_ext_id(&st_opus, 5u);

    u16_seq_before = st_opus.u16_sequence;
    u32_ts_before  = st_opus.u32_timestamp;

    st_cap.s32_fail_next = 1;
    s32_ret = rtp_opus_pack_frame(&st_opus, au8_opus, 80u, on_send, &st_cap);
    CHECK(RTP_OPUS_ERR_SEND == s32_ret, "回调失败时应返回 %d，实为 %d",
          RTP_OPUS_ERR_SEND, s32_ret);

    CHECK(u16_seq_before == st_opus.u16_sequence,
          "★ 发送失败后 seq 不该递增（before=%u after=%u）",
          u16_seq_before, st_opus.u16_sequence);
    CHECK(u32_ts_before == st_opus.u32_timestamp,
          "★ 发送失败后 timestamp 不该递增");
    CHECK(0u == st_opus.u64_packets, "失败不该计入 statistics");

    /* ---- 恢复后再发一次，seq 应该正好用刚才那个值 ---- */
    s32_ret = rtp_opus_pack_frame(&st_opus, au8_opus, 80u, on_send, &st_cap);
    CHECK(RTP_OPUS_OK == s32_ret, "恢复后打包应成功");
    CHECK(u16_seq_before == rtp_seq(st_cap.au8_data[0]),
          "恢复后应该用回原 seq %u，实为 %u",
          u16_seq_before, rtp_seq(st_cap.au8_data[0]));
}

/* ============================ 测试 6：SSRC/seq 随机性 ============================ */

static void test_randomness(void)
{
    rtp_opus_t st_prev;
    rtp_opus_t st_cur;
    int32_t    i;
    int32_t    s32_same_ssrc = 0;
    int32_t    s32_same_seq  = 0;

    printf("\n[6] SSRC / 初始 seq 随机性（RFC 3550 要求）\n");

    /* ★ 为什么要测这个（视频侧踩过的坑）：
     *   原来视频侧用 (uintptr_t)指针 ^ 常量 当种子，
     *   但打包器嵌在 calloc 的结构里 → 每次堆地址相同
     *   → 初始 seq 永远是同一个值（实测 14586）。
     *
     *   ⚠️ 这里连续造 8 个打包器，若出现大量重复就说明
     *      熵源有问题（比如 getrandom 不可用且退路也很差）。*/
    (void)memset(&st_prev, 0, sizeof(st_prev));
    (void)memset(&st_cur, 0, sizeof(st_cur));

    for (i = 0; i < 8; i++)
    {
        (void)rtp_opus_init(&st_cur, 0u, 111u);

        if (0 == i)
        {
            st_prev = st_cur;
            continue;
        }

        /* 与前一个比较 —— 相邻相同即为可疑（极端巧合概率 1/2^32）*/
        if (st_cur.u32_ssrc == st_prev.u32_ssrc)       { s32_same_ssrc++; }
        if (st_cur.u16_sequence == st_prev.u16_sequence) { s32_same_seq++; }

        st_prev = st_cur;
    }

    CHECK(0 == s32_same_ssrc, "有 %d 对相邻 SSRC 相同（熵源有问题）",
          s32_same_ssrc);
    CHECK(0 == s32_same_seq, "有 %d 对相邻初始 seq 相同（熵源有问题）",
          s32_same_seq);

    /* ---- SSRC 不为 0（RFC 3550 保留值）---- */
    (void)rtp_opus_init(&st_cur, 0u, 111u);
    CHECK(0u != st_cur.u32_ssrc, "★ SSRC 不能为 0");

    printf("      8 次初始化，SSRC / seq 均无重复 ✓\n");
}

/* ============================ 测试 7：参数与边界 ============================ */

static void test_param_and_bounds(void)
{
    rtp_opus_t st_opus;
    capture_t  st_cap;
    uint8_t    au8_big[2000];
    int32_t    s32_ret;

    printf("\n[7] 参数校验与边界\n");

    CHECK(RTP_OPUS_ERR_PARAM == rtp_opus_init(NULL, 0u, 111u),
          "init(NULL) 应返回参数错误");

    (void)memset(&st_cap, 0, sizeof(st_cap));
    (void)rtp_opus_init(&st_opus, 0x11223344u, 111u);

    /* ---- 超过 max_payload 应被拒 ---- */
    (void)memset(au8_big, 0x44, sizeof(au8_big));
    s32_ret = rtp_opus_pack_frame(&st_opus, au8_big,
                                  (uint32_t)sizeof(au8_big), on_send, &st_cap);
    CHECK(RTP_OPUS_ERR_TOO_LARGE == s32_ret,
          "载荷 %u > max_payload %u 应返回 %d，实为 %d",
          (uint32_t)sizeof(au8_big), st_opus.u32_max_payload,
          RTP_OPUS_ERR_TOO_LARGE, s32_ret);

    /* ---- 非法扩展 ID（15 是保留值）---- */
    CHECK(RTP_OPUS_ERR_PARAM == rtp_opus_set_twcc_ext_id(&st_opus, 15u),
          "扩展 ID 15 是保留值，应被拒");

    /* ---- NULL 回调 ---- */
    s32_ret = rtp_opus_pack_frame(&st_opus, au8_big, 80u, NULL, &st_cap);
    CHECK(RTP_OPUS_ERR_PARAM == s32_ret, "NULL 回调应返回参数错误");

    /* ---- 未启用 twcc 时取序号应返回 NONE ---- */
    (void)rtp_opus_set_twcc_ext_id(&st_opus, 0u);
    CHECK(RTP_OPUS_TWCC_SEQ_NONE == rtp_opus_get_last_twcc_seq(&st_opus),
          "未启用 twcc 时应返回 0xFFFF");
}

/* ============================ main ============================ */

int main(void)
{
    printf("\n");
    printf("==============================================================\n");
    printf("  rtp_opus 单元测试（关卡 10）\n");
    printf("==============================================================\n");

    test_timestamp_increment();     /* ★★★ 最重要的一个 */
    test_no_extra_header();
    test_twcc_sharing();
    test_counter_concurrency();    /* ★★★ 并发防重号 */
    test_twcc_extension_format();
    test_send_fail_no_increment();
    test_randomness();
    test_param_and_bounds();

    printf("\n");
    printf("==============================================================\n");
    if (0 == g_fail)
    {
        printf("  ✅ 全部通过（%d 个断言）\n", g_pass);
    }
    else
    {
        printf("  ❌ 失败 %d 个（通过 %d）\n", g_fail, g_pass);
    }
    printf("==============================================================\n\n");

    return (0 == g_fail) ? 0 : 1;
}
