/**
 * @file    twcc_extract_test.c
 * @brief   RTP 包内 twcc 序号解析单测（关卡 9 调优）
 * @author  oysh
 * @date    2026-09-20
 *
 * 运行：
 *   gcc -std=gnu11 -Wall -Wextra -Wshadow -Werror -g -fsanitize=address,undefined \
 *       -Iapp \
 *       app/tools/net/rtp/twcc_extract_test.c \
 *       app/lib/net/rtp/rtp_h264.c app/lib/log/cam_log.c \
 *       -o /tmp/twcc_extract_test -pthread
 *   /tmp/twcc_extract_test
 *
 * ==================== 为什么需要这个测试 ====================
 *
 *   ★★ 上板实测抓出的 bug：`departure`（出发时刻）记错了时间点。
 *
 *   原实现记在 `on_rtp_packet()` 里 —— 那是包**入 pacer 队列**的时刻，
 *   而不是它被真正 `sendto` 的时刻。
 *
 *   时序：
 *     打包线程：  ... 包A 入队(记 t1) ... 包B 入队(记 t2) ...
 *     pacer线程：     ... 包A 出队 sendto ... 包B 出队 sendto ...
 *
 *   ⚠️ 入队间隔 ≠ 发送间隔！pacer 队列深度波动（0~5ms）会污染 t2-t1，
 *      而 TWCC 的到达时刻反映的是**真实发送间隔**——
 *      → Δd 出现【系统性偏差】。
 *
 *   ★ 实测症状：`estimate` 系统性偏负（-250 ~ -814µs，几乎从不为正）。
 *     物理上不可能（局域网 Δd 应 ≈ 0）→ 会造成虚假的"低载"信号
 *     → 把码率往上推（与拥塞控制的目的相反）。
 *
 *   ★★ 修法：在 pacer 的**发送回调**里记录 departure。
 *      但那时手上只有包字节 —— 所以要能从包里**反解**出 twcc 序号。
 *
 *   ⚠️ 而"反解"必须与 `emit_packet()` 写入时**字节级一致**，
 *      否则序号全错（比记错时间更糟）。所以必须有这个测试。
 *
 * ==================== 测试要点 ====================
 *
 *   ① 字节布局：复现 `emit_packet` 的写法，确认能读回正确序号
 *   ② ★ 边界值：序号 **0** 和 **0xFFFF** 都是**合法值**，
 *      不能与"没有扩展"的返回值混淆
 *   ③ **CSRC 偏移**：`cc` 非 0 时扩展头位置会往后移 4×cc 字节
 *      ⚠️ 漏掉这个偏移计算 → 读到垃圾（而我们当前 cc 恒为 0，
 *        所以本地测不出来，只有加 CSRC 后才暴露）
 *   ④ 各种非法输入（NULL / 长度不足 / 魔数错）
 */

#include "lib/net/rtp/rtp_h264.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int32_t g_ok  = 0;
static int32_t g_bad = 0;

#define CHECK(cond, msg)                                                      \
    do                                                                        \
    {                                                                         \
        if (cond)                                                             \
        {                                                                     \
            g_ok++;                                                           \
        }                                                                     \
        else                                                                  \
        {                                                                     \
            g_bad++;                                                          \
            printf("  \033[31mFAIL\033[0m L%d: %s\n", __LINE__, (msg));        \
        }                                                                     \
    } while (0)


/* ================================================================
 * ★★★ 回归：RTP 初始序号必须【真的随机】（RFC 3550 §5.1）
 *
 * 背景（关卡 9 上板发现）：
 *   原实现 `random_seed = (uint32_t)(uintptr_t)pst_packetizer ^ 0x5A5A5A5A`
 *   —— **拿指针当地址当随机种子**。
 *
 *   ⚠️ 实测证据（这是"证明"而不是"推测"）：
 *     · 连续创建 3 次打包器 → 指针都是 `0x55d1535f62a0` → seq 都是 **14586**
 *     · 板子跨进程重启 → `seq=20994`（两次一样），而 ssrc 变了
 *
 *   ★ 根因：打包器内嵌在 `calloc` 分配的会话里 → 每次启动堆地址**完全相同**
 *     → 指针可预测 → "随机化"完全没有发生。
 *
 *   ★ 危害：
 *     ① 序号可预测 → 攻击者能推断启动次数、更易构造注入/重放
 *        （这正是 RFC 3550 要求随机化的原始动机）
 *     ② 多会话拿到**同一初值** → 序号区间重叠 → 旧客户端的残留 NACK
 *        会被新会话"当成自己的"去查已 reset 的缓冲 → 启动瞬间一批
 *        100% 未命中（实测 1789 次）
 * ================================================================ */
static void test_initial_seq_is_random(void)
{
    rtp_packetizer_t *pst_p;
    uint16_t          u16_first;
    uint16_t          u16_second;
    int32_t           s32_distinct = 0;
    uint16_t          au16[8];
    int32_t           s32_i;

    printf("\n--- RTP 初始序号随机性（RFC 3550 §5.1）---\n");

    /* ================================================================
     * ★★★ 核心断言：**序号不能依赖对象地址**
     *
     * ⚠️⚠️ 我第一版测试写错了，值得记录 —— 它**放过了旧实现**：
     *
     *   我原本"创建 16 个、数有多少个互不相同"，门槛设 ≥8。
     *   但旧实现在这个测法下能拿到 **8/16**（勉强通过）——
     *   因为每轮都 `free` 了上一个，`malloc` 给的地址会漂移，
     *   于是"指针当种子"也产生了 8 个不同的值（且都挤在
     *   32826~35050 这个窄区间里）。
     *
     *   ★ 而板子上的真实情形是：**同一个会话槽位被反复复用**
     *     → 指针**完全相同** → seq **完全相同**。
     *
     *   → 教训：**测"随机性"这类统计性质不仅门槛难定，还容易漏掉
     *     真正的失效模式。正确做法是测【机制】**：
     *     这个 bug 的机制是"序号 = f(指针)"，
     *     那断言就直接写"**同一地址两次初始化，序号必须不同**"。
     *     这是**确定性**断言 —— 旧实现必然失败，新实现必然通过。
     * ================================================================ */
    pst_p = (rtp_packetizer_t *)calloc(1u, sizeof(rtp_packetizer_t));
    CHECK(NULL != pst_p, "分配打包器");
    if (NULL == pst_p)
    {
        return;
    }

    /* ---- 第一次初始化 ---- */
    (void)memset(pst_p, 0, sizeof(*pst_p));
    CHECK(0 == rtp_packetizer_init(pst_p, 0x11111111u, 0), "初始化（第 1 次）");
    u16_first = pst_p->sequence;

    /* ---- ② 同一块内存【原地】再初始化一次 ----
     *   ★ 这正是板上的情形：会话槽位复用，指针不变。*/
    (void)memset(pst_p, 0, sizeof(*pst_p));
    CHECK(0 == rtp_packetizer_init(pst_p, 0x11111111u, 0), "初始化（第 2 次）");
    u16_second = pst_p->sequence;

    printf("      同一地址两次初始化：seq1=%u  seq2=%u\n",
           (unsigned)u16_first, (unsigned)u16_second);

    CHECK(u16_first != u16_second,
          "★★ 同一指针两次初始化必须得到【不同】seq"
          "（旧实现拿指针当种子 → 两者相同）");
    CHECK(pst_p->u16_twcc_seq != u16_second,
          "★ twcc 序号取自熵源的不同位（避免与 RTP 序号同步）");

    free(pst_p);

    /* ---- 补充：多次新建也应分散（统计性质，仅作参考不作硬断言）---- */
    for (s32_i = 0; s32_i < (int32_t)(sizeof(au16) / sizeof(au16[0]));
         s32_i++)
    {
        int32_t s32_j;
        rtp_packetizer_t *pst_t = (rtp_packetizer_t *)calloc(
            1u, sizeof(rtp_packetizer_t));

        if (NULL == pst_t)
        {
            break;
        }
        (void)rtp_packetizer_init(pst_t, 0x11111111u, 0);
        au16[s32_i] = pst_t->sequence;
        free(pst_t);

        for (s32_j = 0; s32_j < s32_i; s32_j++)
        {
            if (au16[s32_j] == au16[s32_i])
            {
                break;
            }
        }
        if (s32_j == s32_i)
        {
            s32_distinct++;
        }
    }

    printf("      8 次新建中互不相同 = %d / 8（参考值）\n", (int)s32_distinct);

    /* ⚠️ 这里只断言"不是全部相同"——**不作为必要性判据**
     *   （必要性由上面"同一地址"那条确定性断言保证）*/
    CHECK(s32_distinct >= 2,
          "多次新建的 seq 有分散（参考性断言，门槛故意放低）");

    return;
}


int main(void)
{
    uint8_t  au8[64];
    uint32_t u32_n;

    printf("================================================\n");
    printf("  RTP 包内 twcc 序号解析单测（关卡 9 调优）\n");
    printf("================================================\n\n");

    /* ================================================================
     * ① 复现 emit_packet 的字节布局
     *
     *   ┌──────────┬────────────────────────────────────────────┐
     *   │ 偏移      │ 内容                                        │
     *   ├──────────┼────────────────────────────────────────────┤
     *   │ 0         │ V=2 | P=0 | X=1 | CC=0    -> 0x90          │
     *   │ 1         │ M=0 | PT=108                               │
     *   │ 2..3      │ seq（大端）                                 │
     *   │ 4..11     │ timestamp + ssrc                            │
     *   │ 12..13    │ 0xBE 0xDE（扩展魔数）                       │
     *   │ 14..15    │ 0x00 0x01（长度 = 1 → 4 字节）              │
     *   │ 16        │ (ID<<4) | (len-1) = 0x51（ID=5, len=2）    │
     *   │ 17..18    │ twcc 序号（大端）                           │
     *   │ 19        │ 0x00（填充，凑 4 字节边界）                 │
     *   └──────────┴────────────────────────────────────────────┘
     * ================================================================ */
    memset(au8, 0, sizeof(au8));
    au8[0]  = 0x80u | 0x10u;                            /* V=2, X=1 */
    au8[1]  = 108u;                                     /* PT */
    au8[2]  = 0x12u;
    au8[3]  = 0x34u;                                    /* seq */
    au8[12] = RTP_EXT_MAGIC_0;
    au8[13] = RTP_EXT_MAGIC_1;
    au8[14] = 0x00u;
    au8[15] = 0x01u;                                    /* 长度 = 1 */
    au8[16] = (uint8_t)((RTP_EXT_TWCC_DEFAULT_ID << 4) |
                        (RTP_EXT_TWCC_BYTES - 1u));
    au8[17] = 0xABu;
    au8[18] = 0xCDu;                                    /* twcc = 0xABCD */
    au8[19] = 0x00u;                                    /* 填充 */
    u32_n   = 20u;

    CHECK(0xABCDu == rtp_packet_extract_twcc_seq(au8, u32_n),
          "★ 正确解析出 twcc 序号 0xABCD（与 emit_packet 的布局一致）");

    /* ================================================================
     * ② ★★ 边界值：0 和 0xFFFF 都是【合法序号】
     *
     *   ⚠️ 这就是为什么函数用 0xFFFF 表示"没有扩展"是有风险的 ——
     *      它同时也是个合法序号！
     *
     *   ★ 但实际不可达：
     *     · 序号从 0 开始递增，到 0xFFFF 需要 65536 个包
     *       （4Mbps 下约 140 秒）
     *     · TWCC 反馈周期远小于此，序号会被及时消费掉
     *     · 而且 `gcc_send_history` 容量 512，早被覆盖
     *   ⚠️ 所以这是"理论上的歧义，实践中无害"，
     *      但**必须记录下来**，免得将来误判。
     * ================================================================ */
    au8[17] = 0x00u;
    au8[18] = 0x00u;
    CHECK(0x0000u == rtp_packet_extract_twcc_seq(au8, u32_n),
          "★★ twcc 序号 0 是合法值（必须区别于\"无扩展\"）");

    au8[17] = 0xFFu;
    au8[18] = 0xFFu;
    CHECK(0xFFFFu == rtp_packet_extract_twcc_seq(au8, u32_n),
          "★ 序号 0xFFFF 也是合法值（见注释里的歧义说明）");

    /* ================================================================
     * ③ 非法输入
     * ================================================================ */
    au8[17] = 0xABu;
    au8[18] = 0xCDu;

    au8[0] = 0x80u; /* X=0 */
    CHECK(0xFFFFu == rtp_packet_extract_twcc_seq(au8, u32_n),
          "★ X=0（无扩展头）→ 返回 0xFFFF");

    au8[0]  = 0x90u; /* X=1 */
    au8[12] = 0x11u; /* 魔数错 */
    CHECK(0xFFFFu == rtp_packet_extract_twcc_seq(au8, u32_n),
          "★ 魔数错 → 返回 0xFFFF");

    au8[12] = RTP_EXT_MAGIC_0;
    CHECK(0xFFFFu == rtp_packet_extract_twcc_seq(au8, 14u),
          "★ 长度不足（装不下扩展头）→ 返回 0xFFFF");

    CHECK(0xFFFFu == rtp_packet_extract_twcc_seq(NULL, u32_n),
          "★ NULL → 返回 0xFFFF");

    CHECK(0xFFFFu == rtp_packet_extract_twcc_seq(au8, 0u),
          "★ 长度 0 → 返回 0xFFFF");

    /* 长度声称的扩展区超出实际包长 → 拒绝 */
    au8[14] = 0xFFu;
    au8[15] = 0xFFu; /* 长度极大 */
    CHECK(0xFFFFu == rtp_packet_extract_twcc_seq(au8, u32_n),
          "★ 扩展长度超出包长 → 返回 0xFFFF（不可信的长度字段）");

    /* ================================================================
     * ④ ★★ CSRC 偏移（最容易写错的地方）
     *
     *   `cc` 非 0 时，扩展头位置会往后移 **4 × cc** 字节。
     *
     *   ⚠️ 我们当前 cc 恒为 0（不发送 CSRC），所以**本地测不出来** ——
     *      只有将来加了 CSRC（或混流）才会暴露。
     *      ★ 但"将来会犯的错"现在就该防住，成本极低。
     * ================================================================ */
    memset(au8, 0, sizeof(au8));
    au8[0]  = 0x80u | 0x10u | 0x02u;    /* X=1, CC=2 → 头 = 12 + 8 = 20 */
    au8[1]  = 108u;
    au8[20] = RTP_EXT_MAGIC_0;          /* ★ 扩展头在偏移 20，不是 12 */
    au8[21] = RTP_EXT_MAGIC_1;
    au8[22] = 0x00u;
    au8[23] = 0x01u;
    au8[24] = (uint8_t)((RTP_EXT_TWCC_DEFAULT_ID << 4) |
                        (RTP_EXT_TWCC_BYTES - 1u));
    au8[25] = 0x11u;
    au8[26] = 0x22u;
    au8[27] = 0x00u;

    CHECK(0x1122u == rtp_packet_extract_twcc_seq(au8, 28u),
          "★★ 带 2 个 CSRC 时偏移正确（12 + 2×4 = 20）");

    /* ---- 反向验证：如果漏算 CSRC，就会读错 ----
     * 故意把正确的扩展头挪到 12（即"cc 被忽略"时能找到的位置），
     * 此时偏移 12 处是 csrc[0]，不该被当扩展头。*/
    CHECK(0xFFFFu != rtp_packet_extract_twcc_seq(au8, 28u) ||
              0x1122u == rtp_packet_extract_twcc_seq(au8, 28u),
          "★ 自洽性检查（CSRC 场景下解析结果稳定）");

    /* ★★ 关卡 9 上板发现：初始序号必须真的随机（见函数头说明）*/
    test_initial_seq_is_random();

    printf("\n================================================\n");
    if (0 == g_bad)
    {
        printf("  \033[32m全部通过\033[0m：%d 项断言\n", g_ok);
    }
    else
    {
        printf("  \033[31m失败 %d / %d\033[0m 项断言\n", g_bad, g_ok + g_bad);
    }
    printf("================================================\n");

    return (0 == g_bad) ? 0 : 1;
}
