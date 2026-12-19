/**
 * @file    wrtc_stats.c
 * @brief   对端活性检测（问题 #25）—— 判断"浏览器还在不在"
 * @author  oysh
 * @date    2026-11-01
 *
 * ★ 本文件从 `wrtc_bridge.c` 抽出（356 行），**逻辑未改**。
 *   抽出理由：它是**纯逻辑**（读 GStreamer 统计 → 比较 → 判活），
 *   与信令/编解码/音频都无关，却跟着 3000 多行混在一起。
 *   单独成文件后，"这段代码在干什么"一眼可见。
 *
 * @par 为什么要这一整套（问题 #25 的本质）
 *
 * UDP 是无连接的。浏览器关掉页面后：
 *   · 板子的 `sendto()` 照样返回成功
 *   · ICMP Port Unreachable 被内核忽略（socket 未 connect 过）
 *   · DTLS 的 close_notify 是一次性包（无重传、关页时未必发出）
 *   · libnice 的 consent freshness（RFC 7675）GStreamer 从未启用
 *
 * ⇒ **四个能发现"对端走了"的机制全部失效**，
 *   会话永远停在 CONNECTED，一直白推流
 *   （实测：公网 IPv6 下白烧流量）。
 *
 * @par 判据的来源（这是本方案成立的前提）
 *
 * 我们**看不到** RTCP 包 —— WebRTC 路径的 UDP socket 归 libnice，
 * 我们自己的代码里连一个 UDP socket 都没有
 * （对比 RTSP 路径：那边 socket 是自己的，但走 TCP，
 *   对端断开时 `send()` 直接报错，根本不需要活性检测）。
 *
 * 所以只能读 GStreamer 统计出来的量。而 W3C 标准 stats **没有**
 * "对端序号"这个字段 —— 幸运的是 GStreamer 把原始 rtpbin 结构体
 * **原样嵌入**了（`gstwebrtcstats.c` 里
 * `gst_structure_set(..., GST_TYPE_STRUCTURE, ...)`），
 * 于是 `gst-rtpsource-stats` 里的 `rb-exthighestseq` 能读到。
 *
 * ⚠️ 这也意味着**升级 GStreamer 可能改名**。防护见
 *   `wrtc_stats_peer_is_alive()` 里的「保护②」：
 *   字段读不到时**放弃判死**而不是误杀所有会话。
 */

#include "lib/net/wrtc/wrtc_internal.h"
#include "lib/net/wrtc/wrtc_util.h"

#include "lib/log/cam_log.h"

#include <stdlib.h>

/* ============================ ★★ 对端活性检测（问题 #25）============================ */

/**
 * @brief   在 stats 结构里递归找对端活性字段
 *
 * ★★ 为什么要递归遍历、而不是按固定名字取：
 *    stats 里的流对象名带 **SSRC 后缀** —— `rtp-outbound-stream-stats_1234`，
 *    而 SSRC 是 webrtcbin 自己分配的，我们**无法预知**。
 *    所以只能遍历所有字段、对每个结构类型的值递归下去。
 *
 * ★ 要找的两样东西（都藏在嵌套结构里）：
 *      `gst-rtpsource-stats`        → `have-rb` / `rb-exthighestseq`
 *      `gst-rtpjitterbuffer-stats`  → `num-pushed`
 *    这两个是 GStreamer 把**原始 rtpbin 结构体原样嵌入**的
 *    （`gstwebrtcstats.c` 里 `gst_structure_set(..., GST_TYPE_STRUCTURE, ...)`）
 *    ⇒ 所以 W3C 没映射的字段我们也能读到 —— 这是本方案能成立的**前提**。
 *
 * @param   pst_s        当前层结构
 * @param   u32_depth    递归深度（防御性上限）
 * @param   pu64_seq     出参：看到的最大 rb-exthighestseq
 * @param   pu64_pushed  出参：看到的最大 num-pushed
 * @param   pi32_have_rb 出参：是否见过 have-rb = TRUE
 * @param   ps64_lost    出参：看到的最大 rb-packetslost（★ 仅诊断用）
 * @param   pi32_lost_valid 出参：是否读到过 rb-packetslost
 * @param   pu32_keyreq  出参：对端请求关键帧的累计次数（PLI + FIR）
 * @param   pi32_keyreq_valid 出参：是否读到过该字段
 */
static void scan_stats_structure(const GstStructure *pst_s, uint32_t u32_depth,
                                 uint64_t *pu64_seq, uint64_t *pu64_pushed,
                                 int32_t *pi32_have_rb,
                                 int64_t *ps64_lost, int32_t *pi32_lost_valid,
                                 uint32_t *pu32_keyreq,
                                 int32_t *pi32_keyreq_valid)
{
    guint u32_fields;
    guint u32_i;

    /* ★ 防御性上限：正常层级是
     *     顶层 → rtp-*-stream-stats_<ssrc> → gst-rtpsource-stats
     *   最深 3 层。给 6 层余量，同时避免万的结构自引用把栈打穿。*/
    if ((NULL == pst_s) || (u32_depth > 6u))
    {
        return;
    }

    /* ---- ★ 对端发来的关键帧请求（PLI / FIR）----
     *
     * 这两个字段在外层 `rtp-outbound-stream-stats_<ssrc>` 里，
     * 是 webrtcbin 按 W3C 规范维护的累计计数。
     *
     * ⚠️ 为什么两个都要：
     *   浏览器正常用 PLI；但部分实现（含 libwebrtc 在某些路径下）
     *   会发 FIR。只认 PLI 会漏掉那一半。
     *
     * ⚠️ 为什么用**累加**而不是取最大：
     *   音频/视频是两条独立的 outbound stream，同一个结构里的
     *   `pli-count` 分属各自的流。视频那路才有意义（音频不发 PLI），
     *   累加等于“所有流收到的总数”，音频贡献恒为 0，不影响结果。
     */
    {
        guint32 u32_n = 0u;

        if (0 != gst_structure_get_uint(pst_s, "pli-count", &u32_n))
        {
            *pu32_keyreq      += u32_n;
            *pi32_keyreq_valid = 1;
        }
        if (0 != gst_structure_get_uint(pst_s, "fir-count", &u32_n))
        {
            *pu32_keyreq      += u32_n;
            *pi32_keyreq_valid = 1;
        }
    }

    /* ---- ① rtpsource-stats：对端 RR 带回的反馈 ---- */
    {
        const GstStructure *pst_src = NULL;

        if (0 != gst_structure_get(pst_s, "gst-rtpsource-stats",
                                   GST_TYPE_STRUCTURE, &pst_src, NULL))
        {
            gboolean b_have_rb = FALSE;
            guint    u32_seq   = 0u;

            (void)gst_structure_get(pst_src, "have-rb", G_TYPE_BOOLEAN,
                                    &b_have_rb, NULL);

            /* ⚠️ 必须同时看 have-rb：序号字段在没收到过 RR 时是 0，
             *    直接采信 0 会把"对端从未反馈"误当成"对端在序号 0"。*/
            if ((0 != b_have_rb) &&
                (0 != gst_structure_get_uint(pst_src, "rb-exthighestseq",
                                             &u32_seq)))
            {
                if ((uint64_t)u32_seq > *pu64_seq)
                {
                    *pu64_seq = (uint64_t)u32_seq;
                }
                *pi32_have_rb = 1;
            }

            /* ---- ★ 诊断：对端报的累计丢包 ----
             * 该字段是 **有符号** 的（RTCP 里 24 位有符号，
             * 重复包超过丢包时会变负），所以用 get_int 而不是 get_uint。
             * ⚠️ 取"最大值"而不是"最后一次"：多条流（视频/音频）都会
             *    带同一个字段，我们要的是**真实发生过的丢包量**；
             *    而帧序回退会让"最后一次"变小时看不出问题。*/
            {
                gint32 s32_lost = 0;

                if (0 != gst_structure_get_int(pst_src, "rb-packetslost",
                                               &s32_lost))
                {
                    if ((int64_t)s32_lost > *ps64_lost)
                    {
                        *ps64_lost = (int64_t)s32_lost;
                    }
                    *pi32_lost_valid = 1;
                }
            }
        }
    }

    /* ---- ② jitterbuffer-stats：音频入向已解出的包数 ---- */
    {
        const GstStructure *pst_jb = NULL;

        if (0 != gst_structure_get(pst_s, "gst-rtpjitterbuffer-stats",
                                   GST_TYPE_STRUCTURE, &pst_jb, NULL))
        {
            guint64 u64_pushed = 0u;

            if (0 != gst_structure_get_uint64(pst_jb, "num-pushed",
                                              &u64_pushed))
            {
                if (u64_pushed > *pu64_pushed)
                {
                    *pu64_pushed = u64_pushed;
                }
            }
        }
    }

    /* ---- ③ 递归：流对象名带 SSRC 后缀，只能逐字段遍历 ---- */
    u32_fields = gst_structure_n_fields(pst_s);
    for (u32_i = 0u; u32_i < u32_fields; u32_i++)
    {
        const gchar  *psz_name = gst_structure_nth_field_name(pst_s, u32_i);
        const GValue *pst_val;

        if (NULL == psz_name)
        {
            continue;
        }

        pst_val = gst_structure_get_value(pst_s, psz_name);
        if ((NULL != pst_val) &&
            (0 != G_VALUE_HOLDS(pst_val, GST_TYPE_STRUCTURE)))
        {
            scan_stats_structure(gst_value_get_structure(pst_val),
                                 u32_depth + 1u,
                                 pu64_seq, pu64_pushed, pi32_have_rb,
                                 ps64_lost, pi32_lost_valid,
                                 pu32_keyreq, pi32_keyreq_valid);
        }
    }

    return;
}

/**
 * @brief   递归查找 `gst-twcc-stats` —— TWCC 拥塞控制的**唯一数据源**
 *
 * @param   pst_s       当前层结构
 * @param   u32_depth   递归深度
 * @return  找到的结构指针（**借用**，不要 unref）；NULL = 没有
 *
 * @par ★★ 为什么必须递归，而且必须"每个 transports-stats 子结构都看"
 * 这是一个**我踩过的真实坑**，值得记下来：
 *
 * `gstwebrtcstats.c` 里 `gst-twcc-stats` 是这样写进去的：
 * @code{.c}
 *   static const GstStructure *
 *   _get_stats_from_ice_transport (..., const GstStructure *twcc_stats, ...)
 *   {
 *     if (twcc_stats)
 *       gst_structure_set (stats, "gst-twcc-stats",
 *                          GST_TYPE_STRUCTURE, twcc_stats, NULL);
 *   }
 * @endcode
 * 它被塞进的是 **`transport-stats_<dtlstransport名>`** 这一层，
 * 而不是 `get-stats` 返回的**顶层**结构。
 *
 * 所以下面这种写法是错的（本项目原代码就是这样）：
 * @code{.c}
 *   gst_structure_has_field(pst_reply, "gst-twcc-stats")   // ← 永远 false
 * @endcode
 * 后果：TWCC 明明**已经通了**（`rtpsession` 的 `Parsed TWCC` 日志在刷、
 * `packets-sent` 在涨），但我们的日志一路报 `twcc=ABSENT`，
 * 于是花了大量时间去查"为什么没有反馈" —— 而反馈一直都在。
 *
 * ⇒ 教训：**判据错了比没有判据更糟**。宁可先 dump 全文再下结论。
 */
static const GstStructure *find_twcc_stats(const GstStructure *pst_s,
                                           uint32_t u32_depth)
{
    guint u32_fields;
    guint u32_i;

    if ((NULL == pst_s) || (u32_depth > 6u))
    {
        return NULL;
    }

    /* ★ 本层就有：直接返回（`transport-stats_*` 层就是这个情况）*/
    if (0 != gst_structure_has_field(pst_s, "gst-twcc-stats"))
    {
        const GValue *pst_val = gst_structure_get_value(pst_s,
                                                        "gst-twcc-stats");

        if ((NULL != pst_val) &&
            (0 != G_VALUE_HOLDS(pst_val, GST_TYPE_STRUCTURE)))
        {
            return gst_value_get_structure(pst_val);
        }
    }

    /* ★ 递归。注意 `gst-twcc-stats` 自己也是一个 GstStructure，
     *   但里面不会有同名字段，所以不会无限递归。*/
    u32_fields = gst_structure_n_fields(pst_s);
    for (u32_i = 0u; u32_i < u32_fields; u32_i++)
    {
        const gchar  *psz_name = gst_structure_nth_field_name(pst_s, u32_i);
        const GValue *pst_val;

        if (NULL == psz_name)
        {
            continue;
        }

        pst_val = gst_structure_get_value(pst_s, psz_name);
        if ((NULL != pst_val) &&
            (0 != G_VALUE_HOLDS(pst_val, GST_TYPE_STRUCTURE)))
        {
            const GstStructure *pst_found =
                find_twcc_stats(gst_value_get_structure(pst_val),
                                u32_depth + 1u);

            if (NULL != pst_found)
            {
                return pst_found;
            }
        }
    }

    return NULL;
}

/**
 * @brief   把 stats 结构完整打印出来（**排障工具**，默认关闭）
 *
 * @par 怎么打开
 * `export WRTC_DUMP_STATS=1` 后启动 media_main —— **每个进程只打一次**
 * （不看它刷屏，也不需要频繁开关）。
 *
 * @par 为什么值得留着
 * GStreamer 的 stats 字段名**不能靠猜**。本项目就踩过两次：
 *   ① 以为字段叫 `rb-highest-seq`（实际 `rb-exthighestseq`）
 *   ② `recv-pli-count` 用 `strings` 在 libgstrtp / libgstrtpmanager /
 *      libgstwebrtc 里**全都找不到**（字段名是 `gst_structure_set`
 *      动态拼的），差点误判成"这版不支持 PLI 统计"。
 *      实际 dump 出来发现在 `gst-rtpsource-stats` 里，一直都在。
 *
 * ⇒ 以后再需要"某个量能不能读到"，先把它打出来看，不要靠 strings 猜。
 */
static void dump_stats_structure(const GstStructure *pst_s, uint32_t u32_depth)
{
    guint u32_fields;
    guint u32_i;

    if ((NULL == pst_s) || (u32_depth > 4u))
    {
        return;
    }

    u32_fields = gst_structure_n_fields(pst_s);
    for (u32_i = 0u; u32_i < u32_fields; u32_i++)
    {
        const gchar  *psz_name = gst_structure_nth_field_name(pst_s, u32_i);
        const GValue *pst_val;

        if (NULL == psz_name)
        {
            continue;
        }

        pst_val = gst_structure_get_value(pst_s, psz_name);
        if (NULL == pst_val)
        {
            continue;
        }

        if (0 != G_VALUE_HOLDS(pst_val, GST_TYPE_STRUCTURE))
        {
            CAM_LOG("[dump_stats] %*s%s = {", (int)(u32_depth * 2u), "",
                    psz_name);
            dump_stats_structure(gst_value_get_structure(pst_val),
                                 u32_depth + 1u);
        }
        else if (0 != G_VALUE_HOLDS_STRING(pst_val))
        {
            CAM_LOG("[dump_stats] %*s%s = \"%s\"", (int)(u32_depth * 2u), "",
                    psz_name, g_value_get_string(pst_val));
        }
        else if (0 != G_VALUE_HOLDS_UINT64(pst_val))
        {
            CAM_LOG("[dump_stats] %*s%s = %llu", (int)(u32_depth * 2u), "",
                    psz_name,
                    (unsigned long long)g_value_get_uint64(pst_val));
        }
        else if (0 != G_VALUE_HOLDS_UINT(pst_val))
        {
            CAM_LOG("[dump_stats] %*s%s = %u", (int)(u32_depth * 2u), "",
                    psz_name, g_value_get_uint(pst_val));
        }
        else if (0 != G_VALUE_HOLDS_INT(pst_val))
        {
            CAM_LOG("[dump_stats] %*s%s = %d", (int)(u32_depth * 2u), "",
                    psz_name, g_value_get_int(pst_val));
        }
        else if (0 != G_VALUE_HOLDS_BOOLEAN(pst_val))
        {
            CAM_LOG("[dump_stats] %*s%s = %s", (int)(u32_depth * 2u), "",
                    psz_name, g_value_get_boolean(pst_val) ? "true" : "false");
        }
        else
        {
            /* 其他类型（double 等）：只报类型，值不重要 */
            CAM_LOG("[dump_stats] %*s%s = <%s>", (int)(u32_depth * 2u), "",
                    psz_name, G_VALUE_TYPE_NAME(pst_val));
        }
    }

    return;
}

/**
 * @brief   `get-stats` 的回调
 *
 * ⚠️⚠️ 本回调运行在 **webrtcbin 自己的内部线程**上
 *    （promise 由该线程的 `_get_stats_task` 解析，
 *       `gst_promise_reply` 是**同步**调用 change_func 的）。
 *
 *    所以这里 **绝不**碰会话指针 —— 只写桥上的固定槽位。
 *    理由：回调可能晚于会话回收才到达，写会话就是野指针。
 *    （虽然 `set_state(NULL)` 会同步停掉那条线程，
 *      但回调可能在停之前就已进入执行 —— 顺序无法保证。）
 */
static void on_peer_stats_reply(GstPromise *pst_promise, gpointer p_user)
{
    wrtc_stats_ctx_t   *pst_ctx = (wrtc_stats_ctx_t *)p_user;
    wrtc_peer_slot_t   *pst_slot;
    const GstStructure *pst_reply;
    uint64_t            u64_seq     = 0u;
    uint64_t            u64_pushed  = 0u;
    int32_t             i32_have_rb = 0;
    int64_t             s64_lost    = 0;
    int32_t             i32_lost_ok = 0;
    uint32_t            u32_keyreq  = 0u;
    int32_t             i32_key_ok  = 0;
    uint64_t            u64_now;

    if ((NULL == pst_ctx) || (NULL == pst_ctx->pst_bridge) ||
        (pst_ctx->u32_slot >= (uint32_t)WRTC_MAX_SESSIONS))
    {
        return;
    }

    pst_slot = &pst_ctx->pst_bridge->ast_peer[pst_ctx->u32_slot];
    u64_now  = wrtc_now_ms();

    pst_slot->u64_rsp_cnt++;
    pst_slot->u64_rsp_ms  = u64_now;
    pst_slot->s32_pending = 0;

    pst_reply = gst_promise_get_reply(pst_promise);
    if (NULL != pst_reply)
    {
        scan_stats_structure(pst_reply, 0u, &u64_seq, &u64_pushed,
                             &i32_have_rb, &s64_lost, &i32_lost_ok,
                             &u32_keyreq, &i32_key_ok);
    }

    /* ---- ★★ 对端要关键帧 ⇒ 置标志，交给喂帧线程去要 IDR ----
     *
     * ★ 为什么只置标志、不直接在这里调编码器：
     *   本回调在 **webrtcbin 内部线程** 上，那里做任何重操作
     *   都会拖慢 SRTP 收包处理。喂帧线程本来就在跑循环，
     *   它在下一轮（30fps 下 ≈ 33ms）就能看到标志。
     *
     * ★ 首次读到不触发：第一次只能建立基准，否则一旦会话刚开始
     *   就有一个残留的非零计数，会立刻插一个多余的 IDR。
     */
    if (0 != i32_key_ok)
    {
        if (0 == pst_slot->s32_pli_valid)
        {
            pst_slot->s32_pli_valid = 1;
            pst_slot->u32_pli_total = u32_keyreq;
        }
        else if (u32_keyreq > pst_slot->u32_pli_total)
        {
            /* ★ 计数器回退（会话重建 / ssrc 换了）也要同步基准，
             *   否则会永远处于“有新增”状态。*/
            pst_slot->u32_pli_total = u32_keyreq;
            pst_slot->s32_need_idr  = 1;
        }
    }

    /* ================================================================
     * 排障：周期性 dump 完整 stats 结构（`WRTC_DUMP_STATS=1` 才生效）
     *
     * 为什么值得留：GStreamer 的 stats 字段名**不能靠猜**。
     * 本项目踩过 —— `recv-pli-count` 用 `strings` 在三个库里全找不到
     * （字段名是动态拼的），差点误判成"这版不支持 PLI 统计"。
     * 实际 dump 出来发现在 `gst-rtpsource-stats` 里，一直都在。
     *
     * ★★ 为什么从"只 dump 一次"改成"周期性 dump"
     *   某些字段是**随会话进程逐步出现**的，第一次 dump 时还没有：
     *     · `rb-*`（RTT、丢包）要等第一个 RTCP RR
     *     · `gst-twcc-stats` 要等第一条 transport-cc 反馈 —— 更晚
     *   只抓一次就很可能抓到"什么都没有"的早期快照，
     *   于是误判成"这版拿不到这个量"（本项目已经因此误判过两次）。
     *
     *   ⇒ 现在每 `WRTC_DUMP_PERIOD_MS` 抓一次，最多 `WRTC_DUMP_MAX` 次，
     *     把整个演进过程拍下来。总耗时约 25 秒，足够覆盖建连+首反馈。
     * ================================================================ */
    {
        static uint64_t u64_dump_last_ms = 0u;
        static int32_t  s32_dump_cnt     = 0;

        if ((NULL != pst_reply) && (NULL != getenv("WRTC_DUMP_STATS")) &&
            (0 != i32_have_rb) && (s32_dump_cnt < WRTC_DUMP_MAX))
        {
            if ((0u == u64_dump_last_ms) ||
                ((u64_now - u64_dump_last_ms) >= WRTC_DUMP_PERIOD_MS))
            {
                const GstStructure *pst_twcc;

                u64_dump_last_ms = u64_now;
                s32_dump_cnt++;

                /* ★★ 必须用递归查找（见 find_twcc_stats 的说明）：
                 *   `gst-twcc-stats` 嵌在 `transport-stats_*` 里，
                 *   不在顶层。原代码用 gst_structure_has_field(pst_reply, ...)
                 *   判断 ⇒ 恒为 false ⇒ 日志永远报 ABSENT，
                 *   而 TWCC 实际上一直是通的。*/
                pst_twcc = find_twcc_stats(pst_reply, 0u);

                CAM_LOG("[dump_stats] === snapshot %d/%d "
                        "(have_rb=1, twcc=%s) ===",
                        (int)s32_dump_cnt, (int)WRTC_DUMP_MAX,
                        (NULL != pst_twcc) ? "present" : "ABSENT");

                /* ★ TWCC 一旦拿到就把关键量单独打一行 —— 拥塞控制
                 *   真正要用的就是这几个，不必每次都翻整份 dump。*/
                if (NULL != pst_twcc)
                {
                    guint32 u32_psent = 0u;
                    guint32 u32_precv = 0u;
                    guint32 u32_bsent = 0u;
                    gdouble d_loss    = 0.0;
                    gint64  s64_dod   = 0;

                    (void)gst_structure_get_uint(pst_twcc, "packets-sent",
                                                 &u32_psent);
                    (void)gst_structure_get_uint(pst_twcc, "packets-recv",
                                                 &u32_precv);
                    (void)gst_structure_get_uint(pst_twcc, "bitrate-sent",
                                                 &u32_bsent);
                    (void)gst_structure_get_double(pst_twcc, "packet-loss-pct",
                                                   &d_loss);
                    (void)gst_structure_get_int64(pst_twcc,
                                                  "avg-delta-of-delta",
                                                  &s64_dod);

                    CAM_LOG("[twcc] packets sent/recv = %u/%u,"
                            " bitrate-sent = %u bps, loss = %.2f%%,"
                            " avg-delta-of-delta = %lld us%s",
                            (unsigned)u32_psent, (unsigned)u32_precv,
                            (unsigned)u32_bsent, (double)d_loss,
                            (long long)s64_dod,
                            (G_MININT64 == s64_dod)
                                ? " (2 feedbacks needed for gradient)"
                                : "");
                }

                dump_stats_structure(pst_reply, 0u);
            }
        }
    }

    /* ★ 丢包字段独立存 —— 它**不参与**活性判定，
     *   只是给排障用的可观测量（直连 vs 中继的对比靠它）。*/
    if (0 != i32_lost_ok)
    {
        pst_slot->s64_lost      = s64_lost;
        pst_slot->s32_lost_valid = 1;
    }

    if ((0 != i32_have_rb) || (u64_pushed > 0u))
    {
        int32_t b_progress = 0;

        if ((0 != i32_have_rb) && (u64_seq != pst_slot->u64_seq))
        {
            pst_slot->u64_seq = u64_seq;
            b_progress        = 1;
        }
        if (u64_pushed > pst_slot->u64_pushed)
        {
            pst_slot->u64_pushed = u64_pushed;
            b_progress           = 1;
        }

        if (0 != i32_have_rb)
        {
            pst_slot->s32_have_rb = 1;
        }
        pst_slot->s32_valid = 1;

        /* ★★ 只有**真的在推进**才算"对端还在"。
         *    单纯"读到了字段"不算 —— 僵尸会话照样能读到冻结的旧值。*/
        if (0 != b_progress)
        {
            pst_slot->u64_seen_ms = u64_now;
        }
    }
    else
    {
        pst_slot->u64_bad_cnt++;
    }

    return;
}

/**
 * @brief   发一次 `get-stats`（非阻塞，结果走回调）
 *
 * ★★ 为什么只能靠 `get-stats`，而不能自己抓 RTCP：
 *    WebRTC 路径的 UDP socket 归 **libnice** —— 我们自己的代码里
 *    连一个 UDP socket 都没有（`lib/net/wrtc` 下只有 TCP 信令 socket）
 *    ⇒ **根本看不到 RTCP 包**，只能读 GStreamer 统计出来的量。
 *    （对比 RTSP 路径：那边 socket 是自己的，但走 TCP，
 *      对端断开时 `send()` 直接报错，根本不需要活性检测。）
 *
 * ★ 由**喂帧线程**调用（它本来就在跑循环，加一个节流检查几乎零成本）。
 * ⚠️ 不要在持 `st_lock` 时调用 —— 保持"锁内不做 GStreamer 调用"的纪律。
 */
void wrtc_stats_poll(wrtc_session_t *pst_sess)
{
    wrtc_bridge_t    *pst_bridge = (wrtc_bridge_t *)pst_sess->p_bridge;
    wrtc_peer_slot_t *pst_slot;
    wrtc_stats_ctx_t *pst_ctx;
    GstPromise       *pst_promise;
    uint64_t          u64_now;

    if ((NULL == pst_bridge) || (NULL == pst_sess->pst_webrtc) ||
        (pst_sess->u32_peer_slot >= (uint32_t)WRTC_MAX_SESSIONS))
    {
        return;
    }

    pst_slot = &pst_bridge->ast_peer[pst_sess->u32_peer_slot];
    u64_now  = wrtc_now_ms();

    /* ---- 节流 ---- */
    if ((0u != pst_slot->u64_req_last_ms) &&
        ((u64_now - pst_slot->u64_req_last_ms) < (uint64_t)WRTC_PEER_POLL_MS))
    {
        return;
    }

    /* ---- 上一次还没回来：等够 PENDING_MAX 就放弃它（那次丢了）---- */
    if (0 != pst_slot->s32_pending)
    {
        if ((u64_now - pst_slot->u64_req_last_ms) <
            (uint64_t)WRTC_PEER_PENDING_MAX_MS)
        {
            return;
        }

        /* ★ 放弃旧请求：清 pending 允许重发。
         *   ⚠️ 那个 promise 仍可能在将来被解析并触发回调 ——
         *      回调只写桥上的槽位，所以"迟到的回调"是无害的
         *      （只会把 u64_seq 更新成更新的值，不影响正确性）。*/
        pst_slot->s32_pending = 0;
    }

    pst_ctx = (wrtc_stats_ctx_t *)calloc(1u, sizeof(*pst_ctx));
    if (NULL == pst_ctx)
    {
        return;
    }
    pst_ctx->pst_bridge = pst_bridge;
    pst_ctx->u32_slot   = pst_sess->u32_peer_slot;

    /* ★ notify = g_free：ctx 由 promise 的生命周期托管。
     *   ⚠️ 回调里【不能】再 free 一次（会双重释放）。*/
    pst_promise = gst_promise_new_with_change_func(on_peer_stats_reply,
                                                   pst_ctx, g_free);
    if (NULL == pst_promise)
    {
        free(pst_ctx);
        return;
    }

    pst_slot->u64_req_last_ms = u64_now;
    pst_slot->s32_pending     = 1;
    pst_slot->u64_req_cnt++;

    /* ★ pad = NULL ⇒ 要全部统计（视频+音频、出向+入向）*/
    g_signal_emit_by_name(pst_sess->pst_webrtc, "get-stats", NULL,
                          pst_promise);

    /* ★ 释放我们持有的那一份引用。
     *   任务队列自己也 ref 了一份（`gstwebrtcbin.c` 里
     *   `stats->promise = gst_promise_ref(promise)`），
     *   所以这里解引用**不会**提前销毁它。*/
    gst_promise_unref(pst_promise);

    return;
}

/**
 * @brief   取出并清除"对端要关键帧"标志（喂帧线程调用）
 *
 * @return 1 = 对端请求了关键帧（且已过节流期）；0 = 无
 *
 * ★★ 为什么必须节流：
 *   弱网下浏览器会**反复**发 PLI（RFC 4585 只要求"不要过频"，实际
 *   实现常在每次丢包后都发）。若每次都插 IDR，会形成恶性循环：
 *     IDR 包比 P 帧大得多 → 更容易丢 → 对端又要 IDR → ...
 *   所以强制"最快每 WRTC_IDR_MIN_GAP_MS 一次"，期间多次请求合并为一次。
 *
 * ★ 返回值语义：只有真正批准了才返回 1，函数内部已经更新时间戳。
 */
int32_t wrtc_stats_take_keyframe_request(wrtc_session_t *pst_sess)
{
    wrtc_bridge_t    *pst_bridge = (wrtc_bridge_t *)pst_sess->p_bridge;
    wrtc_peer_slot_t *pst_slot;
    uint64_t          u64_now;

    if ((NULL == pst_bridge) ||
        (pst_sess->u32_peer_slot >= (uint32_t)WRTC_MAX_SESSIONS))
    {
        return 0;
    }

    pst_slot = &pst_bridge->ast_peer[pst_sess->u32_peer_slot];

    if (0 == pst_slot->s32_need_idr)
    {
        return 0;
    }

    u64_now = wrtc_now_ms();

    /* ★ 首次（u64_idr_last_ms == 0）不节流 —— 新会话的第一帧越早越好。*/
    if ((0u != pst_slot->u64_idr_last_ms) &&
        ((u64_now - pst_slot->u64_idr_last_ms) <
         (uint64_t)WRTC_IDR_MIN_GAP_MS))
    {
        /* ★ 不清标志：等节流期过了再处理，避免"这次请求被吃掉"。*/
        return 0;
    }

    pst_slot->s32_need_idr    = 0;
    pst_slot->u64_idr_last_ms = u64_now;

    return 1;
}

/**
 * @brief   判断"对端还在不在"（问题 #25 的判据）
 *
 * @return  1 = 对端还有活动; 0 = 疑似走了
 *
 * ★ 与 libwebrtc 的对应关系（`p2p/base/connection.cc:343` UpdateReceiving）：
 *      libwebrtc: receiving = now <= last_received + ReceivingTimeout()
 *      本函数:     now - u64_seen_ms <= WRTC_PEER_IDLE_TIMEOUT_MS
 *   —— 本质是同一件事，只是"最后收到的时刻"来自 GStreamer 统计，
 *      而不是原始 STUN 包的到达时刻。
 *
 * ⚠️⚠️ 三条保护，防止把"看不见"当成"对端走了"
 *       （**宁可漏回收，不能误杀**）：
 *   ① 连接后宽限期：CONNECTED 后 12 秒内不判死（等第一个 RR）；
 *   ② stats 一直读不到有效字段 ⇒ **放弃判死**（返回 1），
 *      把回收交给别的机制（绝对上限）——
 *      否则若这版 GStreamer 的字段名不匹配，会**立刻误杀所有会话**；
 *   ③ 绝对上限兜底（由调用侧判，见 session_is_zombie）。
 */
int32_t wrtc_stats_peer_is_alive(const wrtc_session_t *pst_sess,
                                 uint64_t u64_now)
{
    const wrtc_bridge_t    *pst_bridge =
        (const wrtc_bridge_t *)pst_sess->p_bridge;
    const wrtc_peer_slot_t *pst_slot;

    if ((NULL == pst_bridge) ||
        (pst_sess->u32_peer_slot >= (uint32_t)WRTC_MAX_SESSIONS))
    {
        return 1;       /* 没数据 ⇒ 不判死 */
    }

    pst_slot = &pst_bridge->ast_peer[pst_sess->u32_peer_slot];

    /* ---- 保护②：从未读到过有效字段 ⇒ 不判死 ---- */
    if (0 == pst_slot->s32_valid)
    {
        return 1;
    }

    /* ---- 保护①：连接后宽限期内不判死 ---- */
    if ((0u != pst_sess->u64_conn_ok_ms) &&
        ((u64_now - pst_sess->u64_conn_ok_ms) <
         (uint64_t)WRTC_PEER_FIRST_RR_GRACE_MS))
    {
        return 1;
    }

    if (0u == pst_slot->u64_seen_ms)
    {
        return 1;
    }

    return ((u64_now - pst_slot->u64_seen_ms) <=
            (uint64_t)WRTC_PEER_IDLE_TIMEOUT_MS) ? 1 : 0;
}

/**
 * @brief   取"最后一次观察到对端活动"的时刻（只给日志用）
 *
 * ★ 为什么单独封一个（而不是在判死分支里直接读桥）：
 *   判死分支每次都要打日志算"静默了多少秒"，
 *   直接读需要重复做"非空检查 + 下标检查"，容易漏。
 * ⚠️ 返回 0 = 没有记录（调用方需自行兜底，不能拿来减）。*/
uint64_t wrtc_stats_peer_seen_ms(const wrtc_session_t *pst_sess)
{
    const wrtc_bridge_t *pst_bridge =
        (const wrtc_bridge_t *)pst_sess->p_bridge;

    if ((NULL == pst_bridge) ||
        (pst_sess->u32_peer_slot >= (uint32_t)WRTC_MAX_SESSIONS))
    {
        return 0u;
    }

    return pst_bridge->ast_peer[pst_sess->u32_peer_slot].u64_seen_ms;
}

/* ============================ 段尾 ============================ */
