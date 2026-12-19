/**
 * @file    test_rtp_h264.c
 * @brief   RTP 打包单元测试（★ 宿主机可跑，无需板子/网络）
 * @author  oysh
 * @date    2026-09-16
 *
 * 运行：
 *   gcc -std=gnu11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
 *       -Iapp \
 *       app/tests/unit/net/rtp/test_rtp_h264.c \
 *       app/lib/net/rtp/rtp_h264.c \
 *       app/lib/log/cam_log.c -o /tmp/test_rtp_h264 -lpthread
 *   /tmp/test_rtp_h264
 *
 * ★ 本测试的价值：RTP 打包是纯函数（字节流进、RTP 包出），
 *   所有边界都能离线验证 —— 不必在板子上用 VLC 试错。
 *   上一版这些坑都是靠抓包+看花屏现象定位的，代价很高。
 *
 * 逐条覆盖上一版的踩坑记录：
 *   坑① 4 字节起始码被重复计数 → M 位永不置位
 *   坑② 帧尾 3 字节漏算 → 底部一行花屏
 *   坑③ FU indicator 写死 0x1C → IDR 变非参考帧，I 帧全错
 *   坑④ FU-A 载荷从 NAL 头开始 → NAL 头重复，slice 错位
 *   坑⑤ marker 放在错误的包上
 */

#include "lib/net/rtp/rtp_h264.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================
 * 测试框架
 * ================================================================ */

static int32_t g_total_checks = 0;
static int32_t g_failed_checks = 0;

#define CHECK(condition, message)                                           \
    do                                                                      \
    {                                                                       \
        g_total_checks++;                                                   \
        if (!(condition))                                                   \
        {                                                                   \
            g_failed_checks++;                                              \
            printf("  \033[31mFAIL\033[0m line %d: %s\n", __LINE__, (message)); \
        }                                                                   \
        else                                                                \
        {                                                                   \
            printf("  \033[32mok\033[0m   %s\n", (message));                \
        }                                                                   \
    } while (0)

/* ================================================================
 * 发送回调：把每个 RTP 包存下来供校验
 * ================================================================ */

#define MAX_CAPTURED_PACKETS    (64u)

typedef struct
{
    uint8_t  data[2048];
    uint32_t size;
    int32_t  marker;
} captured_packet_t;

static captured_packet_t g_packets[MAX_CAPTURED_PACKETS];
static uint32_t          g_packet_count = 0u;
static int32_t           g_send_fail_after = -1;    /* >=0 时第 N 个包起失败 */

static int32_t capture_send(void *p_ctx, const uint8_t *pu8_packet,
                            uint32_t u32_size, int32_t s32_marker)
{
    (void)p_ctx;

    if ((g_send_fail_after >= 0) &&
        ((int32_t)g_packet_count >= g_send_fail_after))
    {
        return -1;
    }

    if (g_packet_count >= MAX_CAPTURED_PACKETS)
    {
        return -1;
    }

    (void)memcpy(g_packets[g_packet_count].data, pu8_packet, u32_size);
    g_packets[g_packet_count].size   = u32_size;
    g_packets[g_packet_count].marker = s32_marker;
    g_packet_count++;

    return 0;
}

static void capture_reset(void)
{
    (void)memset(g_packets, 0, sizeof(g_packets));
    g_packet_count = 0u;
    g_send_fail_after = -1;
}

/* ================================================================
 * RTP 头解析辅助
 * ================================================================ */

static uint16_t rtp_sequence(const uint8_t *packet)
{
    return (uint16_t)(((uint16_t)packet[2] << 8) | packet[3]);
}

static uint32_t rtp_timestamp(const uint8_t *packet)
{
    return ((uint32_t)packet[4] << 24) | ((uint32_t)packet[5] << 16) |
           ((uint32_t)packet[6] << 8)  | (uint32_t)packet[7];
}

static uint32_t rtp_ssrc(const uint8_t *packet)
{
    return ((uint32_t)packet[8] << 24) | ((uint32_t)packet[9] << 16) |
           ((uint32_t)packet[10] << 8) | (uint32_t)packet[11];
}

static int32_t rtp_marker(const uint8_t *packet)
{
    return (0 != (packet[1] & 0x80u)) ? 1 : 0;
}

static uint32_t rtp_payload_type(const uint8_t *packet)
{
    return (uint32_t)(packet[1] & 0x7Fu);
}

/* ================================================================
 * 构造测试码流
 * ================================================================ */

/** 往缓冲写一个 4 字节起始码的 NAL */
static uint32_t append_nal_4byte(uint8_t *buffer, uint32_t offset,
                                 const uint8_t *payload, uint32_t payload_size)
{
    buffer[offset + 0u] = 0x00u;
    buffer[offset + 1u] = 0x00u;
    buffer[offset + 2u] = 0x00u;
    buffer[offset + 3u] = 0x01u;

    (void)memcpy(&buffer[offset + 4u], payload, payload_size);

    return offset + 4u + payload_size;
}

/** 往缓冲写一个 3 字节起始码的 NAL */
static uint32_t append_nal_3byte(uint8_t *buffer, uint32_t offset,
                                 const uint8_t *payload, uint32_t payload_size)
{
    buffer[offset + 0u] = 0x00u;
    buffer[offset + 1u] = 0x00u;
    buffer[offset + 2u] = 0x01u;

    (void)memcpy(&buffer[offset + 3u], payload, payload_size);

    return offset + 3u + payload_size;
}

/** 构造一个 NAL 载荷：首字节是 NAL 头，后面填递增数据 */
static void make_nal_payload(uint8_t *buffer, uint32_t size, uint8_t nal_header)
{
    uint32_t index;

    buffer[0] = nal_header;

    for (index = 1u; index < size; index++)
    {
        buffer[index] = (uint8_t)(index & 0xFFu);
    }
}

/* ================================================================
 * 用例 1：单 NAL 单包（最小路径）
 * ================================================================ */

static void test_single_nal(void)
{
    rtp_packetizer_t packetizer;
    uint8_t          au8_payload[64];
    uint8_t          au8_stream[256];
    uint32_t         u32_size;

    printf("\n=== [1] 单个小 NAL → 单包 ===\n");

    capture_reset();
    CHECK(0 == rtp_packetizer_init(&packetizer, 0x11223344u, 0), "init");

    make_nal_payload(au8_payload, 32u, 0x65u);      /* IDR slice，nal_ref_idc=3 */
    u32_size = append_nal_4byte(au8_stream, 0u, au8_payload, 32u);

    CHECK(0 == rtp_packetizer_set_timestamp(&packetizer, 1000000u),
          "set_timestamp");
    CHECK(1 == rtp_packetize_frame(&packetizer, au8_stream, u32_size,
                                   capture_send, NULL),
          "packetize 返回包数 1");
    CHECK(1u == g_packet_count, "产生 1 个 RTP 包");

    /* RTP 头校验 */
    CHECK(0x80u == g_packets[0].data[0], "V=2");
    CHECK(96u == rtp_payload_type(g_packets[0].data), "PT=96");
    CHECK(0x11223344u == rtp_ssrc(g_packets[0].data), "SSRC 正确");
    CHECK(RTP_HEADER_BYTES + 32u == g_packets[0].size, "包长 = 头 + NAL");
    CHECK(1 == rtp_marker(g_packets[0].data), "★ 单 NAL 也要置 marker");
    CHECK(0 == memcmp(&g_packets[0].data[RTP_HEADER_BYTES], au8_payload, 32u),
          "载荷与 NAL 一致");

    /* 时间戳：1000000us → 90000 */
    CHECK(90000u == rtp_timestamp(g_packets[0].data), "时间戳换算正确");

    return;
}

/* ================================================================
 * 用例 2：★ 坑① + 坑⑤ —— 多 NAL 时 marker 只在一个包上
 * ================================================================ */

static void test_multi_nal_marker(void)
{
    rtp_packetizer_t packetizer;
    uint8_t          au8_payload[64];
    uint8_t          au8_stream[512];
    uint32_t         u32_size = 0u;
    uint32_t         index;
    uint32_t         u32_marker_count = 0u;

    printf("\n=== [2] ★ 多 NAL：marker 只在最后一个 NAL ===\n");

    capture_reset();
    (void)rtp_packetizer_init(&packetizer, 0u, 0);

    /* 构造 SPS + PPS + IDR（典型关键帧结构），全部用 4 字节起始码
     * —— 这正是上一版"重复计数"坑的触发条件 */
    make_nal_payload(au8_payload, 20u, 0x67u);      /* SPS */
    u32_size = append_nal_4byte(au8_stream, u32_size, au8_payload, 20u);

    make_nal_payload(au8_payload, 8u, 0x68u);       /* PPS */
    u32_size = append_nal_4byte(au8_stream, u32_size, au8_payload, 8u);

    make_nal_payload(au8_payload, 40u, 0x65u);      /* IDR */
    u32_size = append_nal_4byte(au8_stream, u32_size, au8_payload, 40u);

    (void)rtp_packetizer_set_timestamp(&packetizer, 500000u);
    CHECK(3 == rtp_packetize_frame(&packetizer, au8_stream, u32_size,
                                   capture_send, NULL),
          "3 个 NAL → 3 个包");
    CHECK(3u == g_packet_count, "产生 3 个包");

    for (index = 0u; index < g_packet_count; index++)
    {
        if (0 != g_packets[index].marker)
        {
            u32_marker_count++;
        }
    }

    CHECK(1u == u32_marker_count, "★ 有且仅有 1 个包带 marker");
    CHECK(1 == rtp_marker(g_packets[2].data), "★ marker 在最后一个包上");
    CHECK(0 == rtp_marker(g_packets[0].data), "第一个包无 marker");
    CHECK(0 == rtp_marker(g_packets[1].data), "第二个包无 marker");

    /* seq 连续递增 */
    CHECK(1u == (uint16_t)(rtp_sequence(g_packets[1].data) -
                           rtp_sequence(g_packets[0].data)), "seq 连续");
    CHECK(1u == (uint16_t)(rtp_sequence(g_packets[2].data) -
                           rtp_sequence(g_packets[1].data)), "seq 连续");

    /* 同一帧的所有包共用同一时间戳 —— 解码器据此归帧 */
    CHECK(rtp_timestamp(g_packets[0].data) == rtp_timestamp(g_packets[1].data),
          "★ 同帧各包时间戳相同");
    CHECK(rtp_timestamp(g_packets[1].data) == rtp_timestamp(g_packets[2].data),
          "★ 同帧各包时间戳相同");

    return;
}

/* ================================================================
 * 用例 3：★ 坑③ —— FU indicator 必须保留 NRI
 * ================================================================ */

static void test_fu_indicator_preserves_nri(void)
{
    rtp_packetizer_t packetizer;
    uint8_t          au8_payload[4000];
    uint8_t          au8_stream[4100];
    uint32_t         u32_size;

    printf("\n=== [3] ★ FU-A：indicator 保留 F+NRI，载荷不含 NAL 头 ===\n");

    capture_reset();
    (void)rtp_packetizer_init(&packetizer, 0u, 0);

    /* 造一个 4000 字节的 IDR（0x65 = F=0, NRI=3, type=5）
     * 超过 max_payload(1400)，必然分片 */
    make_nal_payload(au8_payload, 4000u, 0x65u);
    u32_size = append_nal_4byte(au8_stream, 0u, au8_payload, 4000u);

    (void)rtp_packetizer_set_timestamp(&packetizer, 0u);
    CHECK(1 == rtp_packetize_frame(&packetizer, au8_stream, u32_size,
                                   capture_send, NULL),
          "分片成功");
    CHECK(g_packet_count >= 3u, "大 NAL 应切成多个包");

    {
        const uint8_t *pu8_first = &g_packets[0].data[RTP_HEADER_BYTES];
        const uint8_t *pu8_last  = &g_packets[g_packet_count - 1u].data[RTP_HEADER_BYTES];

        /* ★ 坑③：indicator 必须是 (原NAL头 & 0xE0) | 28 = 0x60 | 0x1C = 0x7C
         *   若写死 0x1C，NRI 被清零 → 解码端重建出 0x05 而非 0x65
         *   → IDR 被当作非参考帧 → I 帧全错 */
        CHECK(0x7Cu == pu8_first[0],
              "★ FU indicator = 0x7C（保留 NRI=3，type=28）");
        CHECK(28u == (pu8_first[0] & 0x1Fu), "其 type 字段为 28(FU-A)");

        /* FU header：S 位（首包）*/
        CHECK(0x80u == (pu8_first[1] & 0x80u), "首包 S=1");
        CHECK(0x00u == (pu8_first[1] & 0x40u), "首包 E=0");
        CHECK(5u == (pu8_first[1] & 0x1Fu), "FU header 的 type=5(IDR)");

        /* FU header：E 位（末包）*/
        CHECK(0x00u == (pu8_last[1] & 0x80u), "末包 S=0");
        CHECK(0x40u == (pu8_last[1] & 0x40u), "末包 E=1");

        /* ★ 坑④：载荷必须从 NAL 头【之后】开始。
         *   NAL 头是 0x65，若从 off=0 拷贝，首包载荷头两字节会是
         *   0x65 0x65（FU头+NAL头重复）→ 解码端 slice 错位。 */
        CHECK(0x01u == pu8_first[2],
              "★ 首包数据首字节 = NAL 第 2 字节（0x01），非 NAL 头");
        CHECK(0x65u != pu8_first[2], "★ 载荷中不重复出现 NAL 头");
    }

    /* ★ marker 只在最后一个分片 */
    CHECK(1 == rtp_marker(g_packets[g_packet_count - 1u].data),
          "★ marker 在最后一个分片");
    {
        uint32_t index;
        uint32_t u32_marker_count = 0u;

        for (index = 0u; index < g_packet_count; index++)
        {
            if (0 != g_packets[index].marker)
            {
                u32_marker_count++;
            }
        }
        CHECK(1u == u32_marker_count, "★ 整个分片序列只有 1 个 marker");
    }

    printf("      分片数 = %u（4000 字节 / 1398 载荷）\n", g_packet_count);

    return;
}

/* ================================================================
 * 用例 4：★ 坑② —— 帧尾字节不能漏
 * ================================================================ */

static void test_tail_bytes_not_lost(void)
{
    rtp_packetizer_t packetizer;
    uint8_t          au8_payload[3000];
    uint8_t          au8_stream[3100];
    uint32_t         u32_size;
    uint32_t         u32_reassembled = 0u;
    uint32_t         index;

    printf("\n=== [4] ★ 分片重组后字节数完整（帧尾不漏）===\n");

    capture_reset();
    (void)rtp_packetizer_init(&packetizer, 0u, 0);

    /* 构造 3000 字节 NAL：总长不是分片大小的整数倍，
     * 末片会带着"零头"结束 —— 这正是漏字节的触发条件 */
    make_nal_payload(au8_payload, 3000u, 0x41u);    /* 非 IDR slice：NRI=2 */
    u32_size = append_nal_3byte(au8_stream, 0u, au8_payload, 3000u);

    (void)rtp_packetizer_set_timestamp(&packetizer, 0u);
    (void)rtp_packetize_frame(&packetizer, au8_stream, u32_size,
                              capture_send, NULL);

    /* 重组：把每个分片去掉 FU 头（2 字节）后拼接，长度应为 NAL 长度 - 1
     * （因为 FU-A 载荷不含 NAL 头） */
    for (index = 0u; index < g_packet_count; index++)
    {
        u32_reassembled += g_packets[index].size - RTP_HEADER_BYTES - 2u;
    }

    printf("      NAL=%u, 重组载荷=%u（应 = NAL-1 = %u）\n",
           3000u, u32_reassembled, 3000u - 1u);

    CHECK(u32_reassembled == (3000u - 1u),
          "★ 重组后字节数 = NAL 长度 - NAL头（无遗漏）");

    /* ★ 更直接的验证：重组出的最后一字节应等于 NAL 的最后一字节。
     *   NAL 内容 = index & 0xFF，所以最后一字节 = 2999 & 0xFF = 0xB7 */
    {
        uint32_t u32_last_payload_bytes = g_packets[g_packet_count - 1u].size
                                        - RTP_HEADER_BYTES - 2u;
        const uint8_t *pu8_last_data =
            &g_packets[g_packet_count - 1u].data[RTP_HEADER_BYTES + 2u];
        uint8_t u8_expected = (uint8_t)((3000u - 1u) & 0xFFu);  /* NAL 末字节 */

        printf("      末分片载荷 %u 字节，最后字节=0x%02X（期望 0x%02X）\n",
               u32_last_payload_bytes,
               pu8_last_data[u32_last_payload_bytes - 1u], u8_expected);

        CHECK(u8_expected == pu8_last_data[u32_last_payload_bytes - 1u],
              "★ 末分片最后一字节 = NAL 最后一字节（帧尾未丢）");
    }

    return;
}

/* ================================================================
 * 用例 5：★ 混合起始码长度（3 字节 + 4 字节）
 * ================================================================ */

static void test_mixed_start_codes(void)
{
    rtp_packetizer_t packetizer;
    uint8_t          au8_payload[64];
    uint8_t          au8_stream[512];
    uint32_t         u32_size = 0u;
    uint32_t         index;
    uint32_t         u32_marker_count = 0u;

    printf("\n=== [5] ★ 3 字节与 4 字节起始码混用 ===\n");

    capture_reset();
    (void)rtp_packetizer_init(&packetizer, 0u, 0);

    /* 真实码流里两种起始码可能混用（如 SPS/PPS 用 4 字节、
     * slice 用 3 字节） */
    make_nal_payload(au8_payload, 16u, 0x67u);
    u32_size = append_nal_4byte(au8_stream, u32_size, au8_payload, 16u);

    make_nal_payload(au8_payload, 8u, 0x68u);
    u32_size = append_nal_3byte(au8_stream, u32_size, au8_payload, 8u);

    make_nal_payload(au8_payload, 24u, 0x65u);
    u32_size = append_nal_4byte(au8_stream, u32_size, au8_payload, 24u);

    make_nal_payload(au8_payload, 12u, 0x41u);
    u32_size = append_nal_3byte(au8_stream, u32_size, au8_payload, 12u);

    CHECK(4 == rtp_packetize_frame(&packetizer, au8_stream, u32_size,
                                   capture_send, NULL),
          "★ 4 个 NAL 被正确识别（起始码长度混用不影响）");
    CHECK(4u == g_packet_count, "产生 4 个包");

    for (index = 0u; index < g_packet_count; index++)
    {
        if (0 != g_packets[index].marker)
        {
            u32_marker_count++;
        }
    }

    CHECK(1u == u32_marker_count, "★ 仍只有 1 个 marker（未重复计数）");

    /* 校验每个包的 NAL 头正确（证明没有把起始码误当 NAL 数据） */
    CHECK(0x67u == g_packets[0].data[RTP_HEADER_BYTES], "包1 = SPS(0x67)");
    CHECK(0x68u == g_packets[1].data[RTP_HEADER_BYTES], "包2 = PPS(0x68)");
    CHECK(0x65u == g_packets[2].data[RTP_HEADER_BYTES], "包3 = IDR(0x65)");
    CHECK(0x41u == g_packets[3].data[RTP_HEADER_BYTES], "包4 = slice(0x41)");

    return;
}

/* ================================================================
 * 用例 6：SPS/PPS 提取
 * ================================================================ */

static void test_extract_sps_pps(void)
{
    uint8_t  au8_payload[64];
    uint8_t  au8_stream[512];
    uint8_t  au8_sps[64];
    uint8_t  au8_pps[64];
    uint32_t u32_sps_len = sizeof(au8_sps);
    uint32_t u32_pps_len = sizeof(au8_pps);
    uint32_t u32_size = 0u;

    printf("\n=== [6] SPS/PPS 提取（供 SDP 下发）===\n");

    make_nal_payload(au8_payload, 20u, 0x67u);      /* SPS */
    u32_size = append_nal_4byte(au8_stream, u32_size, au8_payload, 20u);

    make_nal_payload(au8_payload, 8u, 0x68u);       /* PPS */
    u32_size = append_nal_4byte(au8_stream, u32_size, au8_payload, 8u);

    make_nal_payload(au8_payload, 40u, 0x65u);      /* IDR */
    u32_size = append_nal_4byte(au8_stream, u32_size, au8_payload, 40u);

    CHECK(0 == rtp_extract_sps_pps(au8_stream, u32_size,
                                   au8_sps, &u32_sps_len,
                                   au8_pps, &u32_pps_len),
          "提取成功");
    CHECK(20u == u32_sps_len, "SPS 长度 20");
    CHECK(8u == u32_pps_len, "PPS 长度 8");
    CHECK(0x67u == au8_sps[0], "SPS NAL 头正确");
    CHECK(0x68u == au8_pps[0], "PPS NAL 头正确");

    /* 只有 slice、没有参数集时（P 帧）应返回 -2 */
    {
        uint8_t  au8_only_slice[128];
        uint32_t u32_only_size = 0u;
        uint32_t u32_sps_len2 = sizeof(au8_sps);
        uint32_t u32_pps_len2 = sizeof(au8_pps);

        make_nal_payload(au8_payload, 32u, 0x41u);
        u32_only_size = append_nal_4byte(au8_only_slice, 0u, au8_payload, 32u);

        CHECK(-2 == rtp_extract_sps_pps(au8_only_slice, u32_only_size,
                                        au8_sps, &u32_sps_len2,
                                        au8_pps, &u32_pps_len2),
              "无参数集时返回 -2（正常：仅关键帧带）");
    }

    return;
}

/* ================================================================
 * 用例 7：IDR 检测
 * ================================================================ */

static void test_contains_idr(void)
{
    uint8_t  au8_payload[64];
    uint8_t  au8_stream[512];
    uint32_t u32_size;

    printf("\n=== [7] IDR 检测（新客户端同步用）===\n");

    /* P 帧：无 IDR */
    {
        uint32_t u32_size_p = 0u;

        make_nal_payload(au8_payload, 32u, 0x41u);
        u32_size_p = append_nal_4byte(au8_stream, 0u, au8_payload, 32u);

        CHECK(0 == rtp_contains_idr(au8_stream, u32_size_p, 0), "P 帧：无 IDR");
    }

    /* 关键帧：SPS + PPS + IDR */
    {
        uint32_t u32_size_k = 0u;

        make_nal_payload(au8_payload, 16u, 0x67u);
        u32_size_k = append_nal_4byte(au8_stream, u32_size_k, au8_payload, 16u);

        make_nal_payload(au8_payload, 8u, 0x68u);
        u32_size_k = append_nal_4byte(au8_stream, u32_size_k, au8_payload, 8u);

        make_nal_payload(au8_payload, 40u, 0x65u);      /* IDR */
        u32_size_k = append_nal_4byte(au8_stream, u32_size_k, au8_payload, 40u);

        CHECK(1 == rtp_contains_idr(au8_stream, u32_size_k, 0),
              "★ 关键帧：检测到 IDR");
    }

    /* H.265 的 IDR 是 type 19/20，用 2 字节 NAL 头 */
    {
        uint32_t u32_size_h265 = 0u;
        uint8_t  au8_h265_nal[64];

        au8_h265_nal[0] = (uint8_t)(19u << 1);      /* IDR_W_RADL */
        au8_h265_nal[1] = 0x01u;
        u32_size_h265 = append_nal_4byte(au8_stream, 0u, au8_h265_nal, 32u);

        CHECK(1 == rtp_contains_idr(au8_stream, u32_size_h265, 1),
              "★ H.265 IDR 检测");
        CHECK(0 == rtp_contains_idr(au8_stream, u32_size_h265, 0),
              "同一数据按 H.264 解析则不是 IDR");
    }

    (void)u32_size;

    return;
}

/* ================================================================
 * 用例 8：边界与健壮性
 * ================================================================ */

static void test_robustness(void)
{
    rtp_packetizer_t packetizer;
    uint8_t          au8_payload[64];
    uint8_t          au8_stream[256];
    uint32_t         u32_size;

    printf("\n=== [8] 参数校验与健壮性 ===\n");

    capture_reset();

    CHECK(-1 == rtp_packetizer_init(NULL, 0u, 0), "init(NULL) 应失败");

    (void)rtp_packetizer_init(&packetizer, 0u, 0);

    make_nal_payload(au8_payload, 16u, 0x65u);
    u32_size = append_nal_4byte(au8_stream, 0u, au8_payload, 16u);

    CHECK(-1 == rtp_packetize_frame(NULL, au8_stream, u32_size, capture_send, NULL),
          "packetize(NULL) 应失败");
    CHECK(-1 == rtp_packetize_frame(&packetizer, NULL, u32_size, capture_send, NULL),
          "packetize(data=NULL) 应失败");
    CHECK(-1 == rtp_packetize_frame(&packetizer, au8_stream, 0u, capture_send, NULL),
          "packetize(size=0) 应失败");
    CHECK(-1 == rtp_packetize_frame(&packetizer, au8_stream, u32_size, NULL, NULL),
          "packetize(send=NULL) 应失败");

    CHECK(-1 == rtp_packetizer_set_timestamp(NULL, 0u), "set_timestamp(NULL) 应失败");

    /* 全 0 数据（无起始码）→ 0 个包 */
    {
        uint8_t au8_zeros[64];

        (void)memset(au8_zeros, 0, sizeof(au8_zeros));
        CHECK(0 == rtp_packetize_frame(&packetizer, au8_zeros, sizeof(au8_zeros),
                                       capture_send, NULL),
              "无有效 NAL 时返回 0（不崩）");
    }

    /* 只有起始码没有数据 */
    {
        uint8_t  au8_bare[8] = { 0u, 0u, 0u, 1u, 0u, 0u, 0u, 1u };
        int32_t  s32_ret = rtp_packetize_frame(&packetizer, au8_bare,
                                               sizeof(au8_bare),
                                               capture_send, NULL);

        CHECK(0 == s32_ret, "只有起始码时返回 0（不崩）");
    }

    /* send 回调失败应中止并返回 -2 */
    {
        capture_reset();
        g_send_fail_after = 0;

        CHECK(-2 == rtp_packetize_frame(&packetizer, au8_stream, u32_size,
                                        capture_send, NULL),
              "★ send 失败时返回 -2（供调用方断开客户端）");

        g_send_fail_after = -1;
    }

    return;
}

/* ================================================================
 * 用例 9：时间戳换算与复用
 * ================================================================ */

static void test_timestamp(void)
{
    rtp_packetizer_t packetizer;
    uint8_t          au8_payload[32];
    uint8_t          au8_stream[128];
    uint32_t         u32_size;

    printf("\n=== [9] 时间戳换算（微秒 → 90kHz）===\n");

    capture_reset();
    (void)rtp_packetizer_init(&packetizer, 0u, 0);

    make_nal_payload(au8_payload, 16u, 0x65u);
    u32_size = append_nal_4byte(au8_stream, 0u, au8_payload, 16u);

    /* 1 秒 = 1000000 us → 90000 */
    (void)rtp_packetizer_set_timestamp(&packetizer, 1000000u);
    (void)rtp_packetize_frame(&packetizer, au8_stream, u32_size,
                              capture_send, NULL);
    CHECK(90000u == rtp_timestamp(g_packets[0].data), "1s → 90000");

    /* 33.333ms ≈ 1 帧 → 3000（30fps）*/
    (void)rtp_packetizer_set_timestamp(&packetizer, 1033333u);
    (void)rtp_packetize_frame(&packetizer, au8_stream, u32_size,
                              capture_send, NULL);
    printf("      1033333us → %u（期望 92999，即 90000+2999）\n",
           rtp_timestamp(g_packets[1].data));
    CHECK(92999u == rtp_timestamp(g_packets[1].data), "帧间隔换算正确");

    /* 同一时间戳重复设置不应改变值（同帧多分片共用）*/
    {
        uint32_t u32_before = rtp_timestamp(g_packets[1].data);

        (void)rtp_packetizer_set_timestamp(&packetizer, 1033333u);
        (void)rtp_packetize_frame(&packetizer, au8_stream, u32_size,
                                  capture_send, NULL);
        CHECK(u32_before == rtp_timestamp(g_packets[2].data),
              "同一 PTS 重复设置保持同值");
    }

    return;
}

/* ================================================================
 * 用例 10：合成时钟（实时流推流用）
 * ================================================================ */

static void test_synthetic_clock(void)
{
    rtp_packetizer_t packetizer;
    uint8_t          au8_payload[32];
    uint8_t          au8_stream[128];
    uint32_t         u32_size;
    uint32_t         index;

    printf("\n=== [10] 合成时钟（每帧恒定步长）===\n");

    capture_reset();
    make_nal_payload(au8_payload, 16u, 0x65u);
    u32_size = append_nal_4byte(au8_stream, 0u, au8_payload, 16u);

    /* ---- 30fps：每帧恰好 3000，且首帧为 0 ---- */
    (void)rtp_packetizer_init(&packetizer, 0u, 0);
    CHECK(0 == rtp_packetizer_set_fps(&packetizer, 30u), "set_fps(30)");
    CHECK(-1 == rtp_packetizer_set_fps(NULL, 30u), "set_fps(NULL) 应失败");
    CHECK(-1 == rtp_packetizer_set_fps(&packetizer, 0u), "set_fps(0) 应失败");

    capture_reset();
    for (index = 0u; index < 5u; index++)
    {
        (void)rtp_packetize_frame(&packetizer, au8_stream, u32_size,
                                  capture_send, NULL);
        (void)rtp_packetizer_advance_timestamp(&packetizer);
    }

    /* ★ 首帧必须是 0 —— 客户端靠 PLAY 的 RTP-Info 把 rtptime 锚定
     *   到 NPT 零点，两者必须精确一致。*/
    CHECK(0u == rtp_timestamp(g_packets[0].data), "★ 首帧时间戳 = 0");

    for (index = 1u; index < 5u; index++)
    {
        uint32_t u32_step = rtp_timestamp(g_packets[index].data) -
                            rtp_timestamp(g_packets[index - 1u].data);

        CHECK(3000u == u32_step, "★ 帧间隔恒为 3000（30fps）");
    }

    /* ---- 帧内多分片共用同一时间戳 ---- */
    capture_reset();
    (void)rtp_packetizer_init(&packetizer, 0u, 0);
    (void)rtp_packetizer_set_fps(&packetizer, 30u);
    {
        uint8_t  au8_big[3000];
        uint32_t u32_big = 0u;

        make_nal_payload(au8_big, sizeof(au8_big), 0x41u);
        u32_big = append_nal_3byte(au8_stream, 0u, au8_big, sizeof(au8_big));
        (void)rtp_packetize_frame(&packetizer, au8_stream, u32_big,
                                  capture_send, NULL);
        CHECK(g_packet_count > 2u, "大 NAL 切出多个分片");

        /* 分片期间【未调用 advance】，所有分片时间戳必须相同 */
        for (index = 1u; index < g_packet_count; index++)
        {
            CHECK(rtp_timestamp(g_packets[index].data) ==
                  rtp_timestamp(g_packets[0].data),
                  "同一帧的多个分片共用时间戳");
        }
    }

    /* ---- 非整除帧率不累积漂移 ---- */
    {
        uint64_t u64_frame;

        capture_reset();
        (void)rtp_packetizer_init(&packetizer, 0u, 0);
        (void)rtp_packetizer_set_fps(&packetizer, 7u);

        for (u64_frame = 0u; u64_frame < 700u; u64_frame++)
        {
            (void)rtp_packetizer_advance_timestamp(&packetizer);
        }

        /* 700 帧 @7fps = 100 秒 → 9000000 刻度（允许 ±1 舍入）*/
        printf("      7fps × 700 帧 → ts=%u（期望 9000000±1）\n",
               packetizer.timestamp);
        CHECK((packetizer.timestamp >= 8999999u) &&
              (packetizer.timestamp <= 9000001u),
              "★ 非整除帧率无累积漂移");
    }

    /* ---- restart 把时间轴复位 ---- */
    (void)rtp_packetizer_set_fps(&packetizer, 30u);
    (void)rtp_packetizer_advance_timestamp(&packetizer);
    CHECK(0u != packetizer.timestamp, "advance 后时间戳已推进");

    rtp_packetizer_restart(&packetizer);
    CHECK(0u == packetizer.timestamp, "★ restart 后 rtptime = 0");
    CHECK(0u == packetizer.sequence, "★ restart 后 seq = 0");

    /* restart 是幂等的、且容忍 NULL（客户端清理路径会无脑调）*/
    rtp_packetizer_restart(&packetizer);
    CHECK(0u == packetizer.timestamp, "restart 幂等");
    rtp_packetizer_restart(NULL);
    CHECK(1, "restart(NULL) 不崩");

    /* ---- 未设 fps 时 advance 应报错而不是静默算错 ---- */
    {
        rtp_packetizer_t st_fresh;

        (void)rtp_packetizer_init(&st_fresh, 0u, 0);
        st_fresh.fps = 0u;      /* 模拟调用方漏设 */
        CHECK(-1 == rtp_packetizer_advance_timestamp(&st_fresh),
              "未设 fps 时 advance 应失败");
        CHECK(-1 == rtp_packetizer_advance_timestamp(NULL),
              "advance(NULL) 应失败");
    }

    return;
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("\n########## rtp_h264 unit tests ##########\n");
    printf("max_payload=%u, rtp header=%u\n",
           RTP_DEFAULT_MAX_PAYLOAD, RTP_HEADER_BYTES);

    test_single_nal();
    test_multi_nal_marker();
    test_fu_indicator_preserves_nri();
    test_tail_bytes_not_lost();
    test_mixed_start_codes();
    test_extract_sps_pps();
    test_contains_idr();
    test_robustness();
    test_timestamp();
    test_synthetic_clock();

    printf("\n########## result ##########\n");
    printf("assertions : %d\n", g_total_checks);
    printf("failed     : %d\n", g_failed_checks);

    if (0 == g_failed_checks)
    {
        printf("\033[32mPASS: all %d assertions\033[0m\n", g_total_checks);
        return 0;
    }

    printf("\033[31mFAIL: %d of %d assertions failed\033[0m\n",
           g_failed_checks, g_total_checks);

    return 1;
}
