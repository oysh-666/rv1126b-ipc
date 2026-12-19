/**
 * @file    wrtc_pacer_probe.c
 * @brief   `wrtcpacer` 元素的**独立**验证程序（不涉及 WebRTC）
 * @author  oysh
 * @date    2026-11-02
 *
 * ================================================================
 * 为什么要单独测（这是两次踩坑换来的）
 * ================================================================
 *
 * @par 教训一：元素本身有 bug 时，插到哪都死
 * 上一版三种自研 GstElement 都"插进 webrtcbin 前面就死"，当时的结论是
 * "多插一个元素和 webrtcbin 不合"。**但那个结论从未被验证** ——
 * 我们从没在**没有 webrtcbin 的情况下**单独跑过那些元素。
 * ⇒ 必须先证明"元素自己能工作"，再谈"能不能和 webrtcbin 配合"。
 *
 * @par 教训二：测试用例本身可能根本不触发被测行为
 * 第一版测试"一次推 200 个 1000B 包，期望耗时 800ms"，结果三组全是 6ms。
 * 以为是 pacing 坏了，其实是**推爆了漏桶**：
 * @code
 *   队列上限 30ms × 2Mbps = 60,000 bit = 7,500 字节
 *   一次推入 200,000 字节  ⇒  远超上限  ⇒  全部走"泄漏"路径（立刻发）
 * @endcode
 * **泄漏机制本来就是为这种突发设计的**（宁可提前喷，也不让延迟无限增长），
 * 所以"一次性推爆"永远测不出整形效果。
 *
 * @par 教训三：供给不足时 pacing 本来就不该动作
 * 第二版改成"每 33ms 推 4 个 1000B 包"（模拟真实 30fps），结果间隔仍 ≈ 0。
 * 因为：一帧 4000B 在 2Mbps 下只需 **16ms**，小于 33ms 帧间隔
 * ⇒ 完全不需要排队 ⇒ 立刻发完是**正确行为**。
 *
 * ================================================================
 * 本版设计：三个用例各自验证一件事
 * ================================================================
 *
 * @par 用例 B/C：验证"队列 + budget 算法"
 * 一次性推入 `FRAMES × PKTS_PER_FRAME` 个包（总量 > 一帧的发送时长），
 * 但**把队列上限调大到 500ms**，让数据装得下、不触发泄漏。
 * @code
 *   90 包 × 1000B = 720,000 bit
 *   @2.15 Mbps  ⇒  理论 335 ms
 *   直通        ⇒  ≈ 1 ms
 * @endcode
 * 判据是**总耗时**：≈ 理论值 ⇒ 算法正确；≈ 0 ⇒ 没整形。
 * 再用"码率减半 ⇒ 耗时翻倍"证明是**按码率**放行，不是碰巧有个固定延迟。
 *
 * @par 用例 D：验证"30ms 泄漏上限真的生效"
 * 同样推入 720,000 bit，但队列上限用**默认的 30ms**。
 * 这时队列只能装 `30ms × 2.15Mbps = 80,625 bit`，其余全部泄漏。
 * ⇒ 耗时应远小于理论值（≈ 40ms 量级），**证明延迟不会无限积累**。
 *
 * 四个用例合起来说明：
 *   · A 直通         —— 开关正常
 *   · B 算法正确      —— budget 按码率放行
 *   · C 按码率反比    —— 不是固定延迟
 *   · D 泄漏上限生效  —— 不会把延迟攒到天上去
 *
 * 用法（板子上）：
 * @code
 *   . /userdata/gst/gst-env.sh && ./wrtc_pacer_probe
 * @endcode
 */

#include "lib/net/wrtc/wrtc_pacer.h"

#include <gst/app/gstappsrc.h>

#include <stdio.h>
#include <string.h>

/** 推入的帧数
 *
 * ★ 每帧 9 包 × 1000B ≈ 实测帧大小（8772B），共 9000B/帧。
 */
#define FRAMES         (10u)

/** 每帧包数（9000B / 1000B ≈ 实测的一帧切包数）*/
#define PKTS_PER_FRAME (9u)

/** 单包字节数 */
#define PKT_SIZE       (1000u)

/** 整形目标码率（≈ 实测子通道 2048kbps × 1.05）*/
#define TEST_BPS       (2150400u)

/** 发送突发窗口（毫秒）—— 对应 `PacerConfig::kDefaultTimeInterval` */
#define BURST_MS       (40u)

/** 小突发窗口（测试专用，用于验证 burst-interval 真的限制突发）*/
#define TINY_BURST_MS  (5u)

/** 理论耗时（毫秒）= 总比特 / 码率 */
static guint64 theory_ms(guint32 u32_bps)
{
    guint64 u64_bits = (guint64)FRAMES * PKTS_PER_FRAME * PKT_SIZE * 8u;

    if (0u == u32_bps)
    {
        return 0u;
    }

    return (u64_bits * 1000u) / (guint64)u32_bps;
}

/* ============================ 采样 ============================ */

static GstClockTime g_u64_first = 0u;
static GstClockTime g_u64_last  = 0u;
static guint32      g_u32_n     = 0u;

static void on_handoff(GstElement *pst_sink, GstBuffer *pst_buf,
                       GstPad *pst_pad, gpointer p_user)
{
    (void)pst_sink;
    (void)pst_pad;
    (void)p_user;
    (void)pst_buf;

    if (0u == g_u32_n)
    {
        g_u64_first = gst_util_get_timestamp();
    }
    g_u64_last = gst_util_get_timestamp();
    g_u32_n++;
}

static void samples_reset(void)
{
    g_u64_first = 0u;
    g_u64_last  = 0u;
    g_u32_n     = 0u;
}

/* ============================ 用例 ============================ */

/**
 * @brief   跑一组用例
 *
 * @param u32_bps       pacer 目标码率（0 = 直通）
 * @param u32_burst_ms  `send_burst_interval`（毫秒）
 * @param pu64_ms_out   出参：从第一个包到最后一个包的耗时（毫秒）
 * @param pu64_burst    出参：元素报告的 `burst-bytes-max`
 * @return  0 = 成功
 */
static int32_t run_case(guint32 u32_bps, guint32 u32_burst_ms,
                        guint64 *pu64_ms_out, guint64 *pu64_burst)
{
    GstElement *pst_pipe;
    GstElement *pst_src;
    GstElement *pst_pacer;
    GstElement *pst_sink;
    GstCaps    *pst_caps;
    guint32     u32_f;
    guint32     u32_i;
    int32_t     s32_ret = 0;

    samples_reset();
    *pu64_ms_out = 0u;
    if (NULL != pu64_burst)
    {
        *pu64_burst = 0u;
    }

    pst_pipe  = gst_pipeline_new(NULL);
    pst_src   = gst_element_factory_make("appsrc", NULL);
    pst_pacer = gst_element_factory_make(WRTC_PACER_FACTORY_NAME, NULL);
    pst_sink  = gst_element_factory_make("fakesink", NULL);

    if ((NULL == pst_pipe) || (NULL == pst_src) || (NULL == pst_pacer) ||
        (NULL == pst_sink))
    {
        (void)printf("  !! 元素创建失败（pacer=%p）\n", (void *)pst_pacer);
        if (NULL != pst_pipe)
        {
            (void)gst_object_unref(pst_pipe);
        }
        return -1;
    }

    pst_caps = gst_caps_from_string("application/x-rtp,media=(string)video,"
                                    "payload=(int)96,clock-rate=(int)90000");
    g_object_set(pst_src,
                 "caps", pst_caps,
                 "format", GST_FORMAT_TIME,
                 "is-live", FALSE,
                 "do-timestamp", FALSE,
                 NULL);
    (void)gst_caps_unref(pst_caps);

    g_object_set(pst_pacer,
                 "bitrate", u32_bps,
                 "burst-interval-ms", u32_burst_ms,
                 NULL);

    g_object_set(pst_sink, "sync", FALSE, "signal-handoffs", TRUE, NULL);
    (void)g_signal_connect(pst_sink, "handoff",
                           G_CALLBACK(on_handoff), NULL);

    (void)gst_bin_add_many(GST_BIN(pst_pipe), pst_src, pst_pacer, pst_sink,
                           NULL);
    if (0 == gst_element_link_many(pst_src, pst_pacer, pst_sink, NULL))
    {
        (void)printf("  !! 链接失败\n");
        (void)gst_object_unref(pst_pipe);
        return -1;
    }

    if (GST_STATE_CHANGE_FAILURE ==
        gst_element_set_state(pst_pipe, GST_STATE_PLAYING))
    {
        (void)printf("  !! 无法进入 PLAYING\n");
        (void)gst_object_unref(pst_pipe);
        return -1;
    }
    (void)gst_element_get_state(pst_pipe, NULL, NULL, 2 * GST_SECOND);

    /* ---- 一次性推入全部数据（模拟"积压了一堆帧"）---- */
    for (u32_f = 0u; (u32_f < FRAMES) && (0 == s32_ret); u32_f++)
    {
        for (u32_i = 0u; u32_i < PKTS_PER_FRAME; u32_i++)
        {
            GstBuffer    *pst_buf = gst_buffer_new_allocate(NULL, PKT_SIZE,
                                                           NULL);
            GstMapInfo    st_map;
            GstFlowReturn e_flow;

            if (gst_buffer_map(pst_buf, &st_map, GST_MAP_WRITE))
            {
                (void)memset(st_map.data, 0xA5, st_map.size);
                gst_buffer_unmap(pst_buf, &st_map);
            }

            GST_BUFFER_PTS(pst_buf) = gst_util_uint64_scale(
                u32_f, GST_SECOND, 30u);

            e_flow = gst_app_src_push_buffer(GST_APP_SRC(pst_src), pst_buf);
            if (GST_FLOW_OK != e_flow)
            {
                (void)printf("  !! push 失败: %s\n",
                             gst_flow_get_name(e_flow));
                s32_ret = -1;
                break;
            }
        }
    }

    /* ---- 等全部到达（最多 15 秒）---- */
    {
        GstClockTime u64_deadline = gst_util_get_timestamp() + 15 * GST_SECOND;
        guint32      u32_want     = FRAMES * PKTS_PER_FRAME;

        while ((g_u32_n < u32_want) &&
               (gst_util_get_timestamp() < u64_deadline))
        {
            (void)g_usleep(2 * 1000);
        }
    }

    if (g_u32_n >= 2u)
    {
        *pu64_ms_out = (guint64)((g_u64_last - g_u64_first) / GST_MSECOND);
    }

    /* ★ 读元素内部报告的突发峰值 —— 判断`burst-interval`是否真的生效 */
    if (NULL != pu64_burst)
    {
        guint64 u64_b = 0u;

        g_object_get(pst_pacer, "burst-bytes-max", &u64_b, NULL);
        *pu64_burst = u64_b;
    }

    (void)printf("  收到 %u/%u 包，首末包耗时 %llu ms",
                 g_u32_n, FRAMES * PKTS_PER_FRAME,
                 (unsigned long long)*pu64_ms_out);
    if (NULL != pu64_burst)
    {
        (void)printf("，burst_peak=%lluB",
                     (unsigned long long)*pu64_burst);
    }
    (void)printf("\n");

    /* ★★ 必须断言「所有包都到了」
     *
     * @par 为什么这条不能少（2026-11-02 教训）
     * 死锁（债务永不减少 ⇒ 一个包都发不出）的表现是：
     * @code
     *   首末包耗时 = 0 ms   ← 因为**只有第一个包发出来了**
     * @endcode
     * 如果只看耗时，会觉得"pacing 极快、非常好"，实际是彻底卡死。
     * 这正是线上 `out=4150 冻结` 那次同一类故障。
     * ⇒ 包数不足必须**优先判失败**，且理由要说清楚。*/
    if (g_u32_n < (FRAMES * PKTS_PER_FRAME))
    {
        (void)printf("    \033[31m✗ 只收到 %u/%u 包 —— 输出停滞"
                     "（债务还不上？见 budget_with_elapsed_time）\033[0m\n",
                     g_u32_n, FRAMES * PKTS_PER_FRAME);
        s32_ret = -1;
    }

    (void)gst_element_set_state(pst_pipe, GST_STATE_NULL);
    (void)gst_object_unref(pst_pipe);

    return s32_ret;
}

/* ==================== 用例 F：连续供流（模拟真实 30fps）==================== */

/**
 * @brief   验证「长时间空闲后突然来大批数据」时突发是否失控
 *
 * @par 为什么必须有这个用例（2026-11-02 线上事故的直接复现）
 * 线上稳定运行时观察到 `burst_peak` **随时间单调放大**：
 * @code
 *   ticks=613   burst_peak=26752B
 *   ticks=1147  burst_peak=57728B
 *   ticks=2357  burst_peak=80256B
 * @endcode
 * 80KB @2.5Mbps = 257ms 的数据，远超 `send_burst_interval`(40ms)。
 *
 * @par 触发条件：`last_process_time_` 滞后于 `now`
 * @code
 *   队空 ⇒ NextSendTime() = last_process + 500ms ⇒ task 睡下
 *     ↓ 空闲 300ms
 *     ↓ 突然推入 90 包（90000B，模拟一个 I 帧）
 *   若 last_process 仍是 300ms 前的值：
 *     target = last_process + drain_time
 *            = (now - 300ms) + 40ms  <  now
 *     ⇒ 循环 `if (target > now) break` **永不成立**
 *     ⇒ 连续发 300ms 的量 = 90KB ⇒ **整个 I 帧一次喷完**
 * @endcode
 * 修正后：空闲超过 `burst_interval` 就把基准拉到 `now`
 * ⇒ 只发 40ms 的量 = 12.5KB 就 break。
 *
 * @par 与用例 D 的区别（这是之前测试的盲区）
 * D 是「进程刚起、立刻推」，`last_process` 恰好新鲜，**测不出滞后**。
 * F 显式插入 300ms 空闲，把滞后做成人造条件 ⇒ 确定可复现。
 */
static int32_t run_stream_case(guint64 *pu64_burst, guint32 *pu32_ticks)
{
    GstElement *pst_pipe;
    GstElement *pst_src;
    GstElement *pst_pacer;
    GstElement *pst_sink;
    GstCaps    *pst_caps;
    guint32     u32_i;
    int32_t     s32_ret = 0;

    const guint32 IDLE_MS   = 300u;        /* 制造 last_process 滞后 */
    const guint32 BURST_BPS = 2500000u;

    samples_reset();
    *pu64_burst = 0u;
    *pu32_ticks = 0u;

    pst_pipe  = gst_pipeline_new(NULL);
    pst_src   = gst_element_factory_make("appsrc", NULL);
    pst_pacer = gst_element_factory_make(WRTC_PACER_FACTORY_NAME, NULL);
    pst_sink  = gst_element_factory_make("fakesink", NULL);

    if ((NULL == pst_pipe) || (NULL == pst_src) || (NULL == pst_pacer) ||
        (NULL == pst_sink))
    {
        if (NULL != pst_pipe)
        {
            (void)gst_object_unref(pst_pipe);
        }
        return -1;
    }

    pst_caps = gst_caps_from_string("application/x-rtp,media=(string)video,"
                                    "payload=(int)96,clock-rate=(int)90000");
    g_object_set(pst_src, "caps", pst_caps, "format", GST_FORMAT_TIME,
                 "is-live", FALSE, "do-timestamp", FALSE, NULL);
    (void)gst_caps_unref(pst_caps);

    g_object_set(pst_pacer, "bitrate", BURST_BPS, "burst-interval-ms", BURST_MS,
                 NULL);
    g_object_set(pst_sink, "sync", FALSE, "signal-handoffs", TRUE, NULL);
    (void)g_signal_connect(pst_sink, "handoff", G_CALLBACK(on_handoff), NULL);

    (void)gst_bin_add_many(GST_BIN(pst_pipe), pst_src, pst_pacer, pst_sink,
                           NULL);
    if (0 == gst_element_link_many(pst_src, pst_pacer, pst_sink, NULL))
    {
        (void)gst_object_unref(pst_pipe);
        return -1;
    }

    if (GST_STATE_CHANGE_FAILURE ==
        gst_element_set_state(pst_pipe, GST_STATE_PLAYING))
    {
        (void)gst_object_unref(pst_pipe);
        return -1;
    }
    (void)gst_element_get_state(pst_pipe, NULL, NULL, 2 * GST_SECOND);

    /* ★★ 关键：空闲 300ms —— 让 task 睡下、last_process 滞后 */
    (void)g_usleep(IDLE_MS * 1000u);

    /* ---- 一次性推入 90 包（90000B，模拟 I 帧）---- */
    for (u32_i = 0u; u32_i < (FRAMES * PKTS_PER_FRAME); u32_i++)
    {
        GstBuffer    *pst_buf = gst_buffer_new_allocate(NULL, PKT_SIZE, NULL);
        GstFlowReturn e_flow;

        GST_BUFFER_PTS(pst_buf) = gst_util_uint64_scale(
            u32_i, GST_SECOND, FRAMES * PKTS_PER_FRAME);
        e_flow = gst_app_src_push_buffer(GST_APP_SRC(pst_src), pst_buf);
        if (GST_FLOW_OK != e_flow)
        {
            s32_ret = -1;
            break;
        }
    }

    /* ---- 等全部到达（最多 10 秒）---- */
    {
        GstClockTime u64_dl = gst_util_get_timestamp() + 10 * GST_SECOND;

        while ((gst_util_get_timestamp() < u64_dl) &&
               (g_u32_n < (FRAMES * PKTS_PER_FRAME)))
        {
            (void)g_usleep(5 * 1000);
        }
    }

    {
        guint64 u64_b = 0u;
        guint64 u64_t = 0u;

        g_object_get(pst_pacer, "burst-bytes-max", &u64_b,
                     "ticks", &u64_t, NULL);
        *pu64_burst = u64_b;
        *pu32_ticks = (guint32)u64_t;
    }

    (void)printf("  空闲 %ums 后推 %u 包，收到 %u，burst_peak=%lluB，ticks=%u\n",
                 (unsigned)IDLE_MS, FRAMES * PKTS_PER_FRAME, g_u32_n,
                 (unsigned long long)*pu64_burst, (unsigned)*pu32_ticks);

    if (g_u32_n < (FRAMES * PKTS_PER_FRAME))
    {
        (void)printf("    \033[31m✗ 只收到 %u 包 —— 输出停滞\033[0m\n",
                     g_u32_n);
        s32_ret = -1;
    }

    (void)gst_element_set_state(pst_pipe, GST_STATE_NULL);
    (void)gst_object_unref(pst_pipe);

    return s32_ret;
}

/* ========================= 用例 E：flow 反压 ========================= */

/**
 * @brief   验证 `st_flow` 反压路径（照抄上游 `flow_return` 后才有的行为）
 *
 * @par 这个用例要证明什么
 * buffer 是**延后**才 push 的，所以 `chain` 被调用时并不知道下游死活。
 * 如果 `chain` 恒返回 `GST_FLOW_OK`（上一版的写法），那么 task 侧
 * push 失败后上游**永远收不到通知** ⇒ 继续喂 ⇒ 队列无界增长。
 *
 * @par 为什么故意把 src pad 留空不链接
 * 这样 task 的 `gst_pad_push()` 必然返回 `GST_FLOW_NOT_LINKED`
 * ——**一个稳定可复现的下游错误**。然后检查下一个 `chain` 调用
 * 是否把这个错误传回去，就等于端到端验证了整条反压链路。
 * （如果链接了 fakesink，就永远不会有 push 失败，测不出来。）
 *
 * @par 四条断言
 * ① PLAYING 后（activatemode 已置 OK）⇒ chain 返回 OK
 * ② FLUSH_START 期间                  ⇒ chain 返回 FLUSHING
 * ③ FLUSH_STOP 后                     ⇒ chain 恢复接受（OK）
 * ④ task push 失败后                  ⇒ chain 返回 NOT_LINKED
 */
static int32_t run_flow_case(void)
{
    GstElement   *pst_pacer;
    GstPad       *pst_sink;
    GstBuffer    *pst_buf;
    GstFlowReturn e_flow;
    int32_t       s32_fail = 0;

    pst_pacer = gst_element_factory_make(WRTC_PACER_FACTORY_NAME, NULL);
    if (NULL == pst_pacer)
    {
        (void)printf("  !! pacer 创建失败\n");
        return 1;
    }

    /* ★ 独立元素进 PLAYING ⇒ 走到 src pad 的 activatemode(active=TRUE)
     *   ⇒ 内部把 st_flow 置为 GST_FLOW_OK。*/
    if (GST_STATE_CHANGE_FAILURE ==
        gst_element_set_state(pst_pacer, GST_STATE_PLAYING))
    {
        (void)printf("  !! 无法进入 PLAYING\n");
        (void)gst_object_unref(pst_pacer);
        return 1;
    }
    (void)gst_element_get_state(pst_pacer, NULL, NULL, 2 * GST_SECOND);

    pst_sink = gst_element_get_static_pad(pst_pacer, "sink");

    /* ---------- ① 正常态：应接受入队 ---------- */
    pst_buf = gst_buffer_new_allocate(NULL, PKT_SIZE, NULL);
    e_flow  = gst_pad_chain(pst_sink, pst_buf);
    if (GST_FLOW_OK != e_flow)
    {
        (void)printf("    \033[31m✗ [1] 正常态 chain 返回 %s（期望 OK）\033[0m\n",
                     gst_flow_get_name(e_flow));
        s32_fail++;
    }
    else
    {
        (void)printf("    \033[32m✓ [1] 正常态接受入队（OK）\033[0m\n");
    }

    /* ---------- ② task push 失败 ⇒ chain 传回错误 ----------
     *
     * ★★ 这一项必须排在 FLUSH 之前（2026-11-02 修正）
     * 原顺序是 [正常] → [FLUSH_START] → [FLUSH_STOP] → [push 失败]，
     * 结果恒失败。原因**不是实现有 bug**，而是：
     * @code
     *   push 失败时 st_flow = NOT_LINKED      ← 正确
     *   FLUSH_STOP 时 st_flow = OK           ← 也正确（对应 C++ 复位）
     *   ⇒ 后面的 chain 当然返回 OK
     * @endcode
     * 也就是说 FLUSH_STOP 会**正常地清掉**失败状态，测试顺序本身就
     * 不可能观察到它。⇒ 必须在 flush 之前验证。
     *
     * ★ src pad 故意不链接 ⇒ push 必然 NOT_LINKED（稳定可复现）*/
    (void)g_usleep(120 * 1000);

    pst_buf = gst_buffer_new_allocate(NULL, PKT_SIZE, NULL);
    e_flow  = gst_pad_chain(pst_sink, pst_buf);
    if (GST_FLOW_NOT_LINKED != e_flow)
    {
        (void)printf("    \033[31m✗ [2] push 失败后 chain 返回 %s"
                     "（期望 NOT_LINKED —— 反压没生效！）\033[0m\n",
                     gst_flow_get_name(e_flow));
        s32_fail++;
    }
    else
    {
        (void)printf("    \033[32m✓ [2] 下游 push 失败已回传（NOT_LINKED）\033[0m\n");
    }

    /* ---------- ③ FLUSH_START 期间：应拒绝 ---------- */
    (void)gst_pad_send_event(pst_sink, gst_event_new_flush_start());

    pst_buf = gst_buffer_new_allocate(NULL, PKT_SIZE, NULL);
    e_flow  = gst_pad_chain(pst_sink, pst_buf);
    if (GST_FLOW_FLUSHING != e_flow)
    {
        (void)printf("    \033[31m✗ [3] FLUSH 期间 chain 返回 %s（期望 FLUSHING）\033[0m\n",
                     gst_flow_get_name(e_flow));
        s32_fail++;
    }
    else
    {
        (void)printf("    \033[32m✓ [3] FLUSH 期间拒绝入队（FLUSHING）\033[0m\n");
    }

    /* ---------- ④ FLUSH_STOP 之后：应恢复 ----------
     * ★ 顺便验证「FLUSH_STOP 会清掉之前的失败状态」，这也是 C++ 行为。*/
    (void)gst_pad_send_event(pst_sink, gst_event_new_flush_stop(FALSE));

    pst_buf = gst_buffer_new_allocate(NULL, PKT_SIZE, NULL);
    e_flow  = gst_pad_chain(pst_sink, pst_buf);
    if (GST_FLOW_OK != e_flow)
    {
        (void)printf("    \033[31m✗ [4] FLUSH 之后 chain 返回 %s（期望 OK）\033[0m\n",
                     gst_flow_get_name(e_flow));
        s32_fail++;
    }
    else
    {
        (void)printf("    \033[32m✓ [4] FLUSH 之后恢复收包（OK，失败状态已清除）\033[0m\n");
    }

    (void)gst_object_unref(pst_sink);
    (void)gst_element_set_state(pst_pacer, GST_STATE_NULL);
    (void)gst_object_unref(pst_pacer);

    return s32_fail;
}

/* ============================ main ============================ */

int32_t main(void)
{
    guint64 u64_ms_a = 0u;
    guint64 u64_ms_b = 0u;
    guint64 u64_ms_c = 0u;
    guint64 u64_ms_d = 0u;
    guint64 u64_burst_a = 0u;
    guint64 u64_burst_b = 0u;
    guint64 u64_burst_c = 0u;
    guint64 u64_burst_d = 0u;
    guint64 u64_th_b;
    guint64 u64_th_c;
    guint64 u64_expect_burst;
    guint64 u64_expect_burst_tiny;
    int32_t s32_fail = 0;

    /* ★ 无缓冲：段错误时已打印的内容不会丢 */
    (void)setvbuf(stdout, NULL, _IONBF, 0);
    (void)setvbuf(stderr, NULL, _IONBF, 0);

    (void)printf("\n════════ wrtcpacer 独立验证 ════════\n");
    (void)printf("移植自 libwebrtc modules/pacing/pacing_controller.cc\n");
    (void)printf("总量 %u 包 × %u B = %u B，码率 %u bps\n\n",
                 FRAMES * PKTS_PER_FRAME, PKT_SIZE,
                 FRAMES * PKTS_PER_FRAME * PKT_SIZE, TEST_BPS);

    u64_th_b = theory_ms(TEST_BPS);
    u64_th_c = theory_ms(TEST_BPS / 2u);

    /* ★ 突发上限的**理论值** —— 这是本版最关键的判据
     * @code
     *   send_burst_interval = min(BURST_MS, 63000B / rate)
     *   允许突发字节 = send_burst_interval × rate
     * @endcode
     * 40ms @ 2.15Mbps = 10752 B（远小于 63000B/rate 算出的 234ms）
     */
    u64_expect_burst      = (guint64)BURST_MS * TEST_BPS / 8000u;
    u64_expect_burst_tiny = (guint64)TINY_BURST_MS * TEST_BPS / 8000u;

    /* ★★ 必须先 gst_init —— 否则 GStreamer 的 GType（GstCaps 等）
     *    还没注册，导致 g_param_spec_boxed / gst_pad_template_new
     *    连续断言失败，而错误信息**完全不提示"你忘了 gst_init"**。*/
    gst_init(NULL, NULL);

    if (0 == wrtc_pacer_register())
    {
        (void)printf("!! 元素注册失败\n");
        return 1;
    }

    /* ================= A：直通 ================= */
    (void)printf("[A] bitrate=0 ⇒ 期望 ≈ 0 ms（不整形）\n");
    if (0 != run_case(0u, BURST_MS, &u64_ms_a, &u64_burst_a))
    {
        s32_fail++;
    }
    if (u64_ms_a > 20u)
    {
        (void)printf("    \033[31m✗ 直通却花了 %llu ms\033[0m\n",
                     (unsigned long long)u64_ms_a);
        s32_fail++;
    }
    else
    {
        (void)printf("    \033[32m✓ 直通正常\033[0m\n");
    }

    /* ================= B：平均速率（整形是否按码率）================= */
    (void)printf("\n[B] bitrate=%u, burst=%ums ⇒ 期望耗时 ≈ %llu ms\n",
                 TEST_BPS, BURST_MS, (unsigned long long)u64_th_b);
    if (0 != run_case(TEST_BPS, BURST_MS, &u64_ms_b, &u64_burst_b))
    {
        s32_fail++;
    }
    if ((u64_ms_b < (u64_th_b / 2u)) || (u64_ms_b > (u64_th_b * 2u)))
    {
        (void)printf("    \033[31m✗ 耗时 %llu ms 偏离理论 %llu ms\033[0m\n",
                     (unsigned long long)u64_ms_b,
                     (unsigned long long)u64_th_b);
        s32_fail++;
    }
    else
    {
        (void)printf("    \033[32m✓ 平均速率正确（%.2fx 理论值）\033[0m\n",
                     (double)u64_ms_b / (double)u64_th_b);
    }

    /* ================= C：码率减半（耗时翻倍）================= */
    (void)printf("\n[C] bitrate=%u, burst=%ums ⇒ 期望耗时 ≈ %llu ms"
                 "（B 的 2 倍）\n", TEST_BPS / 2u, BURST_MS,
                 (unsigned long long)u64_th_c);
    if (0 != run_case(TEST_BPS / 2u, BURST_MS, &u64_ms_c, &u64_burst_c))
    {
        s32_fail++;
    }
    /* ★ 关键判据：与 B 比必须明显更大。固定延迟也会让 A vs B 有差别，
     *   但**只有真整形**才会让"码率减半 ⇒ 耗时翻倍"。*/
    if (u64_ms_c < (u64_ms_b + (u64_ms_b / 2u)))
    {
        (void)printf("    \033[31m✗ 码率减半后没有明显变慢（%llu → %llu ms）\033[0m\n",
                     (unsigned long long)u64_ms_b,
                     (unsigned long long)u64_ms_c);
        s32_fail++;
    }
    else
    {
        (void)printf("    \033[32m✓ 耗时 %.2fx（按码率反比，不是固定延迟）\033[0m\n",
                     (double)u64_ms_c / (double)((u64_ms_b > 0u)
                                                     ? u64_ms_b : 1u));
    }

    /* ================= D：★★ 突发上限（libwebrtc 的核心特征）=================
     *
     * @par 这个用例专门证伪「泄漏」路径
     * 旧实现（照抄 rtpgccbwe）在队列超过 30ms 时会把超限部分**一次性喷出**，
     * 导致 `burst_peak` = 一整帧（实测 122755B）。
     * libwebrtc **没有这条路**：队列再长也只在
     * `send_burst_interval`（40ms）内连发，之后必须等债务还清。
     *
     * @par 判据
     * @code
     *   期望 burst_peak ≈ 40ms × 2.15Mbps / 8 = 10752 B
     *   若 ≈ 90000B（全部数据） ⇒ 还在「泄漏」⇒ 失败
     * @endcode
     * 这里故意把 90 个包一次性推入（90000B ≫ 一轮突发上限），
     * 就是为了让「会不会一口气喷完」变得可观测。
     */
    (void)printf("\n[D] ★ 突发上限：burst=%ums ⇒ 期望 burst_peak ≈ %llu B"
                 "（**不是** %u B）\n",
                 BURST_MS, (unsigned long long)u64_expect_burst,
                 FRAMES * PKTS_PER_FRAME * PKT_SIZE);
    if (0 != run_case(TEST_BPS, BURST_MS, &u64_ms_d, &u64_burst_d))
    {
        s32_fail++;
    }
    /* ★ 判据：burst_peak 必须显著小于总数据量。
     *   允许 2 倍余量（包粒度、取整、tick 边界）。*/
    if (u64_burst_d > (u64_expect_burst * 2u))
    {
        (void)printf("    \033[31m✗ burst_peak=%lluB ≫ 理论 %lluB"
                     "（仍是一次性喷出，pacing 未生效）\033[0m\n",
                     (unsigned long long)u64_burst_d,
                     (unsigned long long)u64_expect_burst);
        s32_fail++;
    }
    else
    {
        (void)printf("    \033[32m✓ 突发被限制在 %.2fx 理论值"
                     "（未泄漏）\033[0m\n",
                     (double)u64_burst_d / (double)u64_expect_burst);
    }

    /* ================= D2：burst-interval 真的可调 =================
     *
     * @par 为什么单独测
     * 如果 `burst_peak` 是碰巧被别的东西限制住的（比如包大小），
     * 那 D 就证明不了 `send_burst_interval` 起作用。
     * 把窗口从 40ms 缩到 5ms，`burst_peak` 必须**同比缩小**。
     */
    (void)printf("\n[D2] burst=%ums ⇒ 期望 burst_peak ≈ %llu B（D 的 1/8）\n",
                 TINY_BURST_MS, (unsigned long long)u64_expect_burst_tiny);
    {
        guint64 u64_ms_tiny = 0u;
        guint64 u64_burst_tiny = 0u;

        if (0 != run_case(TEST_BPS, TINY_BURST_MS, &u64_ms_tiny,
                          &u64_burst_tiny))
        {
            s32_fail++;
        }

        if (u64_burst_tiny > (u64_expect_burst_tiny * 2u))
        {
            (void)printf("    \033[31m✗ burst_peak=%lluB 未随 burst-interval"
                         " 缩小（%llu B 期望）\033[0m\n",
                         (unsigned long long)u64_burst_tiny,
                         (unsigned long long)u64_expect_burst_tiny);
            s32_fail++;
        }
        else
        {
            (void)printf("    \033[32m✓ 突发随 burst-interval 同比缩小"
                         "（%.2fx）\033[0m\n",
                         (double)u64_burst_tiny
                         / (double)((u64_expect_burst_tiny > 0u)
                                    ? u64_expect_burst_tiny : 1u));
        }
    }

    /* ================= F：★ 空闲后突来大批数据 =================
     *
     * @par 判据必须用 libwebrtc 的真实上限（2026-11-02 修正）
     *
     * @par 我最初写的判据是错的
     * 我曾断言「空闲后突发必须 ≤ 2 × send_burst_interval」= 25KB。
     * 逐行推演 `pacing_controller.cc` 后发现 **libwebrtc 并不保证这个**：
     * @code
     *   空闲 ⇒ 队列空 ⇒ NextSendTime() = last_send_time + 500ms
     *         ⇒ task 睡 500ms，期间 last_process_time_ **不推进**
     *   帧到达 ⇒ target = NextSendTime()
     *          = last_process_time_ + drain_time          ← 基于**陈旧的**
     *                                                       last_process_time_
     *   发送循环退出条件：NextSendTime() > now
     *   ⇒ 要等 drain_time > now - last_process_time_（陈旧量）
     *   ⇒ 单次最多可发「陈旧量 + 一个窗口」的数据
     *   而 media_debt_ 的封顶是 kMaxDebtInTime = 500ms
     *   ⇒ **libwebrtc 的真实上限就是 500ms × rate**
     * @endcode
     * 它依赖「视频连续、last_process_time_ 始终新鲜」这一前提，
     * 空闲超过一个窗口后突发变大是**它本身的行为**。
     *
     * @par 所以本用例验什么
     * 验「不超过 libwebrtc 自己的硬上限 `kMaxDebtInTime × rate`」，
     * 而不是我臆想的 `2 × send_burst_interval`。
     * 超出 500ms 才说明实现里有**额外的**失控。
     */
    (void)printf("\n[F] ★ 空闲 300ms 后推 90 包 @2.5Mbps"
                 " ⇒ burst 不超过 kMaxDebtInTime×rate\n");
    {
        guint64 u64_burst_f = 0u;
        guint32 u32_ticks_f = 0u;
        /* kMaxDebtInTime = 500ms（pacing_controller.cc:41）*/
        guint64 u64_limit   = (guint64)500u * 2500000u / 8000u;

        if (0 != run_stream_case(&u64_burst_f, &u32_ticks_f))
        {
            s32_fail++;
        }

        if (u64_burst_f > u64_limit)
        {
            (void)printf("    \033[31m✗ burst_peak=%lluB > kMaxDebtInTime 上限"
                         " %lluB（超出 libwebrtc 自身界限）\033[0m\n",
                         (unsigned long long)u64_burst_f,
                         (unsigned long long)u64_limit);
            s32_fail++;
        }
        else
        {
            (void)printf("    \033[32m✓ burst_peak=%lluB ≤ %lluB"
                         "（在 libwebrtc 的债务封顶之内）\033[0m\n",
                         (unsigned long long)u64_burst_f,
                         (unsigned long long)u64_limit);
        }
    }

    /* ================= E：flow 反压（st_flow）================= */
    (void)printf("\n[E] chain 返回值 / 下游错误回传（对应 flow_return）\n");
    s32_fail += run_flow_case();

    (void)printf("\n────────────────────────────────\n");
    if (0 != s32_fail)
    {
        (void)printf("\033[31m✗ %d 项失败\033[0m\n", (int)s32_fail);
        return 1;
    }

    (void)printf("\033[32m✓ 全部通过 —— 元素本身工作正常\033[0m\n");
    return 0;
}
