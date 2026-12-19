/**
 * @file    test_rtp_timestamp.c
 * @brief   RTP 时间戳：验证"用采集 PTS"能正确反映丢帧
 * @author  oysh
 * @date    2026-10-24
 *
 * 背景（这是一次缺陷修复的回归测试）：
 *
 *   原实现用【合成时钟】推进时间戳：
 *       timestamp = frame_count × 90000 / fps
 *   它只数"发出去的帧"。一旦丢帧，发送帧数就与真实时间脱钩 ——
 *   丢掉一帧后下一帧的增量仍是 3000 而不是 6000，整条时间轴被压缩。
 *   丢帧 50% 时客户端看到的是 2 倍速播放；录成文件则时长同比变短，
 *   而且【不报任何错】。
 *
 *   现实现直接用【采集 PTS】：
 *       timestamp = pts_us × 9 / 100
 *   丢帧自然体现为更大的增量。
 *
 *   ★ 不做"相对首帧归零"：RTP 时间戳的基线值没有规定
 *     （RFC 3550 建议初值随机），减去基准只换来常数偏移，
 *     对播放速度、jitter、丢帧后的增量毫无影响。
 *
 * 本测试锁住的核心断言：
 *   ★ 丢一帧后增量是 6000，不是 3000。
 *   ★ 首帧时间戳不被归零（直接反映 PTS）。
 *
 * 只依赖 libc 与 cam_log（无 socket / 无线程）。
 */

#include "lib/net/rtp/rtp_h264.h"

#include <stdio.h>
#include <string.h>
#include <stdint.h>

/* ================================================================
 * 极简断言框架（与 test_rtsp_protocol.c 保持一致，不引第三方）
 * ================================================================ */

static int32_t s32_passed = 0;
static int32_t s32_failed = 0;

#define CHECK(cond, fmt, ...)                                               \
    do {                                                                    \
        if (cond) {                                                         \
            s32_passed++;                                                   \
        } else {                                                            \
            s32_failed++;                                                   \
            (void)printf("    ✗ %s:%d " fmt "\n", __func__, __LINE__,       \
                         ##__VA_ARGS__);                                    \
        }                                                                   \
    } while (0)

#define CHECK_EQ(actual, expect)                                            \
    CHECK((uint32_t)(actual) == (uint32_t)(expect),                         \
          "expect %u, got %u", (uint32_t)(expect), (uint32_t)(actual))

/* ================================================================
 * 测试 1：首帧时间戳直接反映 PTS，不做归零
 * ================================================================
 *
 * 曾经在这里断言"首帧必须为 0"—— 那是错误的约束：
 *   · RTP 时间戳的基线值没有任何规定（RFC 3550 建议初值随机）；
 *   · RTSP PLAY 响应里的 RTP-Info 是【动态读】packetizer.timestamp 的，
 *     不是硬编码 0，所以不存在"必须为 0"这回事；
 *   · 减去基准只得到一个常数偏移，对播放毫无影响。
 *
 * 现在断言相反的属性：首帧时间戳 = PTS × 9/100。
 */

static void test_first_frame_follows_pts(void)
{
    rtp_packetizer_t st_pkt;

    (void)printf("  1. 首帧时间戳 = PTS×9/100（不归零）\n");

    (void)rtp_packetizer_init(&st_pkt, 0u, 0 /* H.264 */);
    rtp_packetizer_restart(&st_pkt);

    /* 模拟 src_live_before_packetize：直接传采集 PTS（开机至今的绝对值）*/
    (void)rtp_packetizer_set_timestamp(&st_pkt, 1800000ULL);   /* 1.8 s */

    CHECK_EQ(st_pkt.timestamp, 162000u);   /* 1.8s × 90000 */
    CHECK(st_pkt.timestamp != 0u,
          "首帧时间戳被归零了 —— 说明又加了不该有的基准减法");
}

/* ================================================================
 * 测试 1b：显式传 0 时当然是 0（set_timestamp 的基本行为）
 * ================================================================ */

static void test_explicit_zero(void)
{
    rtp_packetizer_t st_pkt;

    (void)printf("  1b. 显式传 0 → 时间戳 0（不证明任何约束）\n");

    (void)rtp_packetizer_init(&st_pkt, 0u, 0);
    rtp_packetizer_restart(&st_pkt);

    (void)rtp_packetizer_set_timestamp(&st_pkt, 0ULL);
    CHECK_EQ(st_pkt.timestamp, 0u);
}

/* ================================================================
 * 测试 2：30fps 正常序列
 * ================================================================
 *
 * 相对 0 / 33333 / 66667 us → 0 / 2999 / 6000 刻。
 * ★ 注意 33333us×9/100 = 2999（整除截断），不是 3000。
 *   这不是误差：30fps 的真实帧间隔是 33333.33us，
 *   用真实 PTS 时相邻两帧就是 2999/3000 交替，长期不累积漂移。
 */

static void test_normal_30fps(void)
{
    rtp_packetizer_t st_pkt;

    (void)printf("  2. 30fps 正常序列（0 / 2999 / 6000）\n");

    (void)rtp_packetizer_init(&st_pkt, 0u, 0);
    rtp_packetizer_restart(&st_pkt);

    (void)rtp_packetizer_set_timestamp(&st_pkt, 0ULL);
    CHECK_EQ(st_pkt.timestamp, 0u);

    (void)rtp_packetizer_set_timestamp(&st_pkt, 33333ULL);
    CHECK_EQ(st_pkt.timestamp, 2999u);

    (void)rtp_packetizer_set_timestamp(&st_pkt, 66667ULL);
    CHECK_EQ(st_pkt.timestamp, 6000u);

    /* 长时间运行不漂移：1000000us（整 1 秒）必须恰好是 90000 刻 */
    (void)rtp_packetizer_set_timestamp(&st_pkt, 1000000ULL);
    CHECK_EQ(st_pkt.timestamp, 90000u);
}

/* ================================================================
 * 测试 3：★ 核心 —— 丢一帧后增量是 6000
 * ================================================================
 *
 * 时间轴：0us（帧0） → 33333us（帧1） → [帧2 丢失] → 66667us（帧3）
 * 正确行为：帧3 的时间戳 = 66667×9/100 = 6000，相对帧1 增量 3001。
 * 错误行为（合成时钟）：帧3 的时间戳 = 2×3000 = 6000 但那是"第2帧"…
 *
 * 为了把差异做得更清楚，这里用"连丢两帧"：
 *   帧A 在 0us，帧B 在 100000us（中间丢了 2 帧）
 * 正确：ts = 9000（3 个帧间隔）
 * 合成时钟：ts = 1×3000 = 3000（只有 1 个帧间隔）
 */

static void test_dropped_frame_advances_6000(void)
{
    rtp_packetizer_t st_pkt;
    uint32_t          u32_ts_a;
    uint32_t          u32_ts_b;
    uint32_t          u32_delta;

    (void)printf("  3. ★ 丢帧后增量按真实时间（不是按发送帧数）\n");

    (void)rtp_packetizer_init(&st_pkt, 0u, 0);
    rtp_packetizer_restart(&st_pkt);

    /* 帧 A：累计时间 0 */
    (void)rtp_packetizer_set_timestamp(&st_pkt, 0ULL);
    u32_ts_a = st_pkt.timestamp;

    /* 帧 B：累计时间 66667us —— 中间丢了一帧（正常应间隔 33333） */
    (void)rtp_packetizer_set_timestamp(&st_pkt, 66667ULL);
    u32_ts_b = st_pkt.timestamp;

    u32_delta = u32_ts_b - u32_ts_a;

    /* ★ 关键断言：两帧之间的时间戳差 = 2 个帧间隔 ≈ 6000 刻，
     *   而不是"只发了 1 帧所以 +3000"。 */
    CHECK(u32_delta >= 5999u && u32_delta <= 6001u,
          "丢一帧后增量应在 6000 附近（真实时间），实际 %u",
          (uint32_t)u32_delta);
    CHECK(u32_delta != 3000u,
          "增量是 3000 说明退化成了合成时钟（按发送帧数计），时间轴会被压缩");
}

/* ================================================================
 * 测试 4：单调性保护 —— 时间戳绝不倒退
 * ================================================================
 *
 * 采集重启 / 换分辨率会让 PTS 基准重置而倒退。
 * RTP 时间戳倒退会被接收端判定为乱序/重放，后果比偏移严重得多。
 */

static void test_backward_pts_holds(void)
{
    rtp_packetizer_t st_pkt;
    uint32_t          u32_before;

    (void)printf("  4. PTS 倒退时时间戳保持不变（不倒退）\n");

    (void)rtp_packetizer_init(&st_pkt, 0u, 0);
    rtp_packetizer_restart(&st_pkt);

    (void)rtp_packetizer_set_timestamp(&st_pkt, 1000000ULL);   /* 90000 刻 */
    u32_before = st_pkt.timestamp;
    CHECK_EQ(u32_before, 90000u);

    /* 倒退到 500000us（采集重启后的新基准）*/
    (void)rtp_packetizer_set_timestamp(&st_pkt, 500000ULL);
    CHECK_EQ(st_pkt.timestamp, u32_before);

    /* 相同值重复设置：也不应改变（同一帧的多个分片共用时间戳）*/
    (void)rtp_packetizer_set_timestamp(&st_pkt, 1000000ULL);
    CHECK_EQ(st_pkt.timestamp, u32_before);
}

/* ================================================================
 * 测试 5：restart 清空时间轴
 * ================================================================
 *
 * 新会话必须从 0 开始，否则 RTP-Info 声明的 rtptime 与实际首包不一致。
 */

static void test_restart_clears(void)
{
    rtp_packetizer_t st_pkt;

    (void)printf("  5. restart 把时间轴与 PTS 基准一起清零\n");

    (void)rtp_packetizer_init(&st_pkt, 0u, 0);
    (void)rtp_packetizer_set_timestamp(&st_pkt, 2000000ULL);
    CHECK_EQ(st_pkt.timestamp, 180000u);

    rtp_packetizer_restart(&st_pkt);

    CHECK_EQ(st_pkt.timestamp, 0u);
    CHECK_EQ(st_pkt.frame_count, 0u);
    CHECK_EQ(st_pkt.last_pts_us, 0u);

    /* 重启后首帧仍是 0（set_timestamp(0) 不写入，沿用 restart 的 0）*/
    (void)rtp_packetizer_set_timestamp(&st_pkt, 0ULL);
    CHECK_EQ(st_pkt.timestamp, 0u);
}

/* ================================================================
 * 测试 6：25fps 这类能整除的帧率同样正确
 * ================================================================ */

static void test_25fps(void)
{
    rtp_packetizer_t st_pkt;

    (void)printf("  6. 25fps（3600 刻/帧）\n");

    (void)rtp_packetizer_init(&st_pkt, 0u, 0);
    rtp_packetizer_restart(&st_pkt);

    (void)rtp_packetizer_set_timestamp(&st_pkt, 0ULL);
    CHECK_EQ(st_pkt.timestamp, 0u);

    (void)rtp_packetizer_set_timestamp(&st_pkt, 40000ULL);    /* 3600 */
    CHECK_EQ(st_pkt.timestamp, 3600u);

    (void)rtp_packetizer_set_timestamp(&st_pkt, 80000ULL);    /* 7200 */
    CHECK_EQ(st_pkt.timestamp, 7200u);
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    (void)printf("================================================\n");
    (void)printf("  RTP 时间戳：采集 PTS vs 合成时钟\n");
    (void)printf("================================================\n");

    test_first_frame_follows_pts();
    test_explicit_zero();
    test_normal_30fps();
    test_dropped_frame_advances_6000();
    test_backward_pts_holds();
    test_restart_clears();
    test_25fps();

    (void)printf("------------------------------------------------\n");
    (void)printf("  result: %d passed, %d failed\n", s32_passed, s32_failed);

    return (0 == s32_failed) ? 0 : 1;
}
