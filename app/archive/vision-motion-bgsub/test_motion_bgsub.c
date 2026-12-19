/**
 * @file    test_motion.c
 * @brief   motion 模块单元测试（★ 宿主机可跑，无需板子）
 * @author  oysh
 * @date    2026-09-15
 *
 * 运行：
 *   gcc -std=gnu11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
 *       -Iapp \
 *       app/tests/unit/vision/test_motion.c \
 *       app/lib/vision/motion/motion.c \
 *       app/lib/log/cam_log.c -o /tmp/test_motion -lpthread
 *   /tmp/test_motion
 *
 * ★ 为什么这个测试能在宿主机跑：
 *   motion 是纯算法 —— 零硬件依赖、零平台依赖。这正是把它从
 *   "NV12 大帧 + stride" 改造成 "小灰度图" 的收益。
 *   旧实现因为内嵌 downsample_y（要用 stride 走大图），
 *   必须造出完整 NV12 帧才能测，成本高得多。
 *
 * 用例设计原则：
 *   每个用例只验证一个抑制层，且用"最小可判别的合成图"，
 *   避免用例之间互相掩盖。
 */

#include "lib/vision/motion/motion.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================
 * 测试框架（沿用帧池测试的风格：纯断言，无第三方依赖）
 * ================================================================ */

static int32_t s32_g_total  = 0;
static int32_t s32_g_failed = 0;

#define CHECK(cond, msg)                                                    \
    do                                                                      \
    {                                                                       \
        s32_g_total++;                                                      \
        if (!(cond))                                                        \
        {                                                                   \
            s32_g_failed++;                                                 \
            printf("  \033[31mFAIL\033[0m line %d: %s\n", __LINE__, (msg)); \
        }                                                                   \
        else                                                                \
        {                                                                   \
            printf("  \033[32mok\033[0m   %s\n", (msg));                    \
        }                                                                   \
    } while (0)

/* ================================================================
 * 测试用常量
 * ================================================================ */

#define TW          (160u)
#define TH          (90u)
#define TSIZE       (TW * TH)

/** 背景亮度基准（避免用 0，便于构造"有纹理的背景"）*/
#define BASE_GRAY   (100u)

/* ================================================================
 * 合成图工具
 * ================================================================ */

/** 填充纯色 */
static void fill_const(uint8_t *pu8_img, uint8_t u8_val)
{
    (void)memset(pu8_img, u8_val, TSIZE);
}

/**
 * @brief   填充带纹理的背景（模拟真实场景：草地/墙面有细纹）
 * @note    加棋盘格纹理是为了让"移动"有对比基础 ——
 *          纯色背景下移动物体也难与背景区分。
 */
static void fill_textured(uint8_t *pu8_img)
{
    uint32_t u32_x;
    uint32_t u32_y;

    for (u32_y = 0u; u32_y < TH; u32_y++)
    {
        for (u32_x = 0u; u32_x < TW; u32_x++)
        {
            /* 8x8 棋盘，幅度 ±8，模拟细微纹理 */
            uint8_t u8_off = (((u32_x / 8u) + (u32_y / 8u)) % 2u) ? 8u : 0u;

            pu8_img[u32_y * TW + u32_x] = (uint8_t)(BASE_GRAY + u8_off);
        }
    }

    return;
}

/** 在指定矩形区域填充指定灰度 */
static void fill_rect(uint8_t *pu8_img, uint32_t u32_x0, uint32_t u32_y0,
                      uint32_t u32_rw, uint32_t u32_rh, uint8_t u8_val)
{
    uint32_t u32_x;
    uint32_t u32_y;

    for (u32_y = u32_y0; u32_y < (u32_y0 + u32_rh) && u32_y < TH; u32_y++)
    {
        for (u32_x = u32_x0; u32_x < (u32_x0 + u32_rw) && u32_x < TW; u32_x++)
        {
            pu8_img[u32_y * TW + u32_x] = u8_val;
        }
    }

    return;
}

/** 加椒盐噪声（模拟 sensor 噪声），比例以万分比给 */
static void add_salt_pepper(uint8_t *pu8_img, uint32_t u32_bp, uint32_t u32_seed)
{
    uint32_t u32_i;
    uint32_t u32_count = TSIZE * u32_bp / 10000u;
    uint32_t u32_rnd   = u32_seed;

    for (u32_i = 0u; u32_i < u32_count; u32_i++)
    {
        /* 简单 LCG，避免依赖 rand() 的可移植性 */
        u32_rnd = (u32_rnd * 1103515245u + 12345u) & 0x7FFFFFFFu;

        uint32_t u32_pos = u32_rnd % TSIZE;

        u32_rnd = (u32_rnd * 1103515245u + 12345u) & 0x7FFFFFFFu;

        /* 一半变黑一半变白 */
        pu8_img[u32_pos] = ((u32_rnd & 1u) != 0u) ? 255u : 0u;
    }

    return;
}

/**
 * @brief   加低幅度噪声（模拟真实 sensor 噪声）
 * @param   u32_amp  幅度（如 15 表示 ±15）
 * @note    ★ 与 add_salt_pepper 的区别：椒盐是 ±100+ 的极端值，
 *          拦它的是【比例阈值】（面积）；低幅度噪声要靠
 *          【差值阈值】来拦（幅度）。两者测的是不同的抑制层。
 */
static void add_low_noise(uint8_t *pu8_img, uint32_t u32_amp,
                          uint32_t u32_seed)
{
    uint32_t u32_i;
    uint32_t u32_rnd = u32_seed;

    for (u32_i = 0u; u32_i < TSIZE; u32_i++)
    {
        u32_rnd = (u32_rnd * 1103515245u + 12345u) & 0x7FFFFFFFu;

        int32_t s32_v = (int32_t)pu8_img[u32_i] +
                        (int32_t)(u32_rnd % (2u * u32_amp + 1u)) -
                        (int32_t)u32_amp;

        if (s32_v < 0)
        {
            s32_v = 0;
        }
        if (s32_v > 255)
        {
            s32_v = 255;
        }
        pu8_img[u32_i] = (uint8_t)s32_v;
    }

    return;
}

static int32_t  g_s32_cb_count = 0;
static int32_t  g_s32_cb_last  = -1;
static uint64_t g_u64_cb_last_pts = 0u;

static void on_event(int32_t s32_motion, uint64_t u64_pts_us, void *p_ctx)
{
    (void)p_ctx;

    g_s32_cb_count++;
    g_s32_cb_last      = s32_motion;
    g_u64_cb_last_pts  = u64_pts_us;

    return;
}

static void cb_reset(void)
{
    g_s32_cb_count    = 0;
    g_s32_cb_last     = -1;
    g_u64_cb_last_pts = 0u;

    return;
}

/* ================================================================
 * 用例 1：创建/销毁与参数校验
 * ================================================================ */

static void test_create_destroy(void)
{
    motion_t *pst_motion;

    printf("\n=== [1] create / destroy ===\n");

    CHECK(NULL == motion_create(0u, 90u), "width=0 应当失败");
    CHECK(NULL == motion_create(160u, 0u), "height=0 应当失败");

    /* 防御性上限：防止调用方漏了 scaler 直接传原始分辨率 */
    CHECK(NULL == motion_create(1920u, 1080u),
          "1920x1080 应当失败（提示应先降采样）");

    pst_motion = motion_create(TW, TH);
    CHECK(NULL != pst_motion, "正常尺寸应当成功");

    motion_destroy(pst_motion);
    motion_destroy(NULL);          /* 幂等 */
    printf("  ok   destroy(NULL) 幂等\n");

    return;
}

/* ================================================================
 * 用例 2：静止场景 —— 应当恒为 0
 * ================================================================ */

static void test_static(void)
{
    motion_t *pst_motion;
    uint8_t   au8_img[TSIZE];
    int32_t   s32_state;
    uint32_t  u32_i;
    int32_t   s32_any_motion = 0;

    printf("\n=== [2] 静止场景（含轻微噪声）应为 0 ===\n");

    pst_motion = motion_create(TW, TH);
    CHECK(NULL != pst_motion, "create");
    (void)motion_set_event_cb(pst_motion, on_event, NULL);
    cb_reset();

    fill_textured(au8_img);

    for (u32_i = 0u; u32_i < 30u; u32_i++)
    {
        /* 每帧加 1% 的椒盐噪声：真实 sensor 必然有噪声，
         * 静止判定必须在有噪声的前提下成立，否则回到板子上会误报。 */
        fill_textured(au8_img);
        add_salt_pepper(au8_img, 100u, u32_i + 1u);

        s32_state = motion_feed(pst_motion, au8_img, TW, TH,
                                (uint64_t)u32_i * 33333u);
        if (1 == s32_state)
        {
            s32_any_motion = 1;
        }
    }

    CHECK(0 == s32_any_motion, "30 帧静止（含 1% 噪声）不应触发");
    CHECK(0 == g_s32_cb_count, "不应有任何回调");

    motion_destroy(pst_motion);

    return;
}

/* ================================================================
 * 用例 3：大面积移动 —— 应在 need_frames 帧内触发
 * ================================================================ */

static void test_big_motion(void)
{
    motion_t *pst_motion;
    uint8_t   au8_img[TSIZE];
    int32_t   s32_state;
    uint32_t  u32_i;
    int32_t   s32_trigger_at = -1;

    printf("\n=== [3] 大面积移动应触发 ===\n");

    pst_motion = motion_create(TW, TH);
    CHECK(NULL != pst_motion, "create");
    (void)motion_set_event_cb(pst_motion, on_event, NULL);
    cb_reset();

    /* 先跑 10 帧静止，让背景模型稳定 */
    fill_textured(au8_img);
    for (u32_i = 0u; u32_i < 10u; u32_i++)
    {
        (void)motion_feed(pst_motion, au8_img, TW, TH, 0u);
    }
    cb_reset();

    /* 然后放入一个 60x40 的亮块（约占 1/6 面积），并逐帧移动 */
    for (u32_i = 0u; u32_i < 20u; u32_i++)
    {
        fill_textured(au8_img);

        /* 亮块从左向右移动 */
        fill_rect(au8_img, 10u + u32_i * 3u, 30u, 60u, 40u, 240u);

        s32_state = motion_feed(pst_motion, au8_img, TW, TH,
                                (uint64_t)(u32_i + 10u) * 33333u);
        if ((1 == s32_state) && (-1 == s32_trigger_at))
        {
            s32_trigger_at = (int32_t)u32_i;
        }
    }

    CHECK(s32_trigger_at >= 0, "20 帧内应触发");
    printf("      触发发生在移动开始后第 %d 帧（expect <= %d）\n",
           s32_trigger_at, MOTION_NEED_FRAMES_DEFAULT);
    CHECK(s32_trigger_at <= MOTION_NEED_FRAMES_DEFAULT,
          "应在 need_frames 帧内触发");
    CHECK(g_s32_cb_count >= 1, "应至少触发一次回调");
    CHECK(1 == g_s32_cb_last, "最后一次回调应为 1");

    {
        motion_stats_t st_stats;

        (void)motion_get_stats(pst_motion, &st_stats);
        CHECK(1 == st_stats.s32_state, "统计状态应为 1");
        CHECK(st_stats.u64_triggers >= 1u, "triggers 统计 >= 1");
    }

    motion_destroy(pst_motion);

    return;
}

/* ================================================================
 * 用例 4：单帧闪光 —— 时间滤波应滤掉
 * ================================================================ */

static void test_single_flash(void)
{
    motion_t *pst_motion;
    uint8_t   au8_img[TSIZE];
    uint32_t  u32_i;

    printf("\n=== [4] 单帧闪光应被时间滤波滤掉 ===\n");

    pst_motion = motion_create(TW, TH);
    CHECK(NULL != pst_motion, "create");
    (void)motion_set_event_cb(pst_motion, on_event, NULL);

    fill_textured(au8_img);
    for (u32_i = 0u; u32_i < 10u; u32_i++)
    {
        (void)motion_feed(pst_motion, au8_img, TW, TH, 0u);
    }
    cb_reset();

    /* 第 11 帧全屏变白（模拟闪光灯/闪电），第 12 帧立刻恢复 */
    fill_const(au8_img, 250u);
    (void)motion_feed(pst_motion, au8_img, TW, TH, 0u);

    fill_textured(au8_img);
    (void)motion_feed(pst_motion, au8_img, TW, TH, 0u);

    CHECK(0 == g_s32_cb_count, "单帧闪光不应触发（need_frames 时间滤波）");

    motion_destroy(pst_motion);

    return;
}

/* ================================================================
 * 用例 5：椒盐噪声（小面积 + 大幅度）—— 由【比例阈值】拦下
 * ================================================================ */

static void test_salt_pepper(void)
{
    motion_t      *pst_motion;
    uint8_t        au8_img[TSIZE];
    uint32_t       u32_i;
    motion_stats_t st_stats;

    printf("\n=== [5] 椒盐噪声（1.5%% 面积）应由比例阈值拦下 ===\n");

    pst_motion = motion_create(TW, TH);
    CHECK(NULL != pst_motion, "create");
    (void)motion_set_event_cb(pst_motion, on_event, NULL);

    fill_textured(au8_img);
    for (u32_i = 0u; u32_i < 10u; u32_i++)
    {
        (void)motion_feed(pst_motion, au8_img, TW, TH, 0u);
    }
    cb_reset();

    /* ★ 实测确认：椒盐噪声幅度 100+，远超 diff_thresh(32)，
     *   所以【差值阈值拦不住它】—— 真正起作用的是【比例阈值】。
     *   1.5% 面积 < ratio_thresh(2%)，故不触发。
     *   （若噪声面积超过阈值，判定为移动是【正确】行为，
     *     因为那面积确实够大 —— 见下方"边界说明"用例。）*/
    for (u32_i = 0u; u32_i < 10u; u32_i++)
    {
        fill_textured(au8_img);
        add_salt_pepper(au8_img, 150u, 100u + u32_i);

        (void)motion_feed(pst_motion, au8_img, TW, TH, 0u);
    }

    (void)motion_get_stats(pst_motion, &st_stats);
    printf("      噪声 1.5%%, 实测移动占比 %u/10000 (阈值 %d)\n",
           st_stats.u32_last_ratio_bp, MOTION_RATIO_THRESH_DEFAULT);

    CHECK(0 == g_s32_cb_count, "1.5% 椒盐噪声不应触发（低于比例阈值）");
    CHECK(st_stats.u32_last_ratio_bp < (uint32_t)MOTION_RATIO_THRESH_DEFAULT,
          "移动占比应低于阈值");

    motion_destroy(pst_motion);

    return;
}

/* ================================================================
 * 用例 5b：低幅度噪声 —— 由【差值阈值】拦下
 * ================================================================ */

static void test_low_amplitude_noise(void)
{
    motion_t *pst_motion;
    uint8_t   au8_img[TSIZE];
    uint32_t  u32_i;
    motion_stats_t st_stats;

    printf("\n=== [5b] 低幅度噪声（全屏 +-15）应由差值阈值(32)拦下 ===\n");

    pst_motion = motion_create(TW, TH);
    CHECK(NULL != pst_motion, "create");
    (void)motion_set_event_cb(pst_motion, on_event, NULL);

    fill_textured(au8_img);
    for (u32_i = 0u; u32_i < 10u; u32_i++)
    {
        (void)motion_feed(pst_motion, au8_img, TW, TH, 0u);
    }
    cb_reset();

    /* ★ 全屏【每个像素】都加 ±15 噪声 —— 面积 100%，远超比例阈值 2%。
     *   若没有差值阈值，这必然触发。
     *   这是唯一能单独验证 diff_thresh 生效的构造方式：
     *   用"大面积 + 低幅度"把比例阈值排除掉，只剩差值阈值起作用。 */
    for (u32_i = 0u; u32_i < 10u; u32_i++)
    {
        fill_textured(au8_img);
        add_low_noise(au8_img, 15u, 200u + u32_i);

        (void)motion_feed(pst_motion, au8_img, TW, TH, 0u);
    }

    (void)motion_get_stats(pst_motion, &st_stats);
    printf("      全屏 +-15 噪声, 实测移动占比 %u/10000 (阈值 %d)\n",
           st_stats.u32_last_ratio_bp, MOTION_RATIO_THRESH_DEFAULT);

    CHECK(0 == g_s32_cb_count, "全屏 +-15 噪声不应触发");
    CHECK(st_stats.u32_last_ratio_bp < (uint32_t)MOTION_RATIO_THRESH_DEFAULT,
          "移动占比应远低于阈值（差值阈值已把大部分格排除）");

    motion_destroy(pst_motion);

    return;
}

/* ================================================================
 * 用例 5c：噪声边界说明 —— 大面积大幅度噪声【应当】触发
 * ================================================================ */

static void test_noise_boundary(void)
{
    motion_t *pst_motion;
    uint8_t   au8_img[TSIZE];
    uint32_t  u32_i;
    motion_stats_t st_stats;

    printf("\n=== [5c] 边界：5%% 椒盐噪声【应当】触发（面积超阈值）===\n");
    printf("      （这不是 bug：5%% 面积确实构成'大片变化'，\n");
    printf("        算法无法也不应区分它和真实移动）\n");

    pst_motion = motion_create(TW, TH);
    CHECK(NULL != pst_motion, "create");
    (void)motion_set_event_cb(pst_motion, on_event, NULL);

    fill_textured(au8_img);
    for (u32_i = 0u; u32_i < 10u; u32_i++)
    {
        (void)motion_feed(pst_motion, au8_img, TW, TH, 0u);
    }
    cb_reset();

    for (u32_i = 0u; u32_i < 10u; u32_i++)
    {
        fill_textured(au8_img);
        add_salt_pepper(au8_img, 500u, 300u + u32_i);

        (void)motion_feed(pst_motion, au8_img, TW, TH, 0u);
    }

    (void)motion_get_stats(pst_motion, &st_stats);
    printf("      噪声 5%%, 实测移动占比 %u/10000 (阈值 %d)\n",
           st_stats.u32_last_ratio_bp, MOTION_RATIO_THRESH_DEFAULT);

    CHECK(st_stats.u32_last_ratio_bp >= (uint32_t)MOTION_RATIO_THRESH_DEFAULT,
          "5% 噪声面积确实超过阈值（记录行为边界）");
    CHECK(g_s32_cb_count >= 1, "因此【应当】触发 —— 这是设计预期，非缺陷");

    motion_destroy(pst_motion);

    return;
}

/* ================================================================
 * 用例 6：缓慢光影变化 —— 背景模型应吸收
 * ================================================================ */

static void test_slow_light_change(void)
{
    motion_t *pst_motion;
    uint8_t   au8_img[TSIZE];
    uint32_t  u32_i;
    int32_t   s32_state;
    int32_t   s32_any_motion = 0;

    printf("\n=== [6] 缓慢整体亮度变化应被背景模型吸收 ===\n");

    pst_motion = motion_create(TW, TH);
    CHECK(NULL != pst_motion, "create");
    (void)motion_set_event_cb(pst_motion, on_event, NULL);

    /* 先稳定背景 */
    fill_textured(au8_img);
    for (u32_i = 0u; u32_i < 10u; u32_i++)
    {
        (void)motion_feed(pst_motion, au8_img, TW, TH, 0u);
    }
    cb_reset();

    /* 整体亮度每帧 +2（模拟云影/日落），共 30 帧 */
    for (u32_i = 0u; u32_i < 30u; u32_i++)
    {
        uint32_t u32_x;
        uint32_t u32_y;
        int32_t  s32_add = (int32_t)(u32_i + 1u) * 2;

        fill_textured(au8_img);
        for (u32_y = 0u; u32_y < TH; u32_y++)
        {
            for (u32_x = 0u; u32_x < TW; u32_x++)
            {
                int32_t s32_v = (int32_t)au8_img[u32_y * TW + u32_x] + s32_add;

                if (s32_v > 255)
                {
                    s32_v = 255;
                }
                au8_img[u32_y * TW + u32_x] = (uint8_t)s32_v;
            }
        }

        s32_state = motion_feed(pst_motion, au8_img, TW, TH, 0u);
        if (1 == s32_state)
        {
            s32_any_motion = 1;
        }
    }

    /* 说明：单帧 +2 小于 diff_thresh(32)，所以逐帧看没有格子"变化"。
     * 但累计 30 帧后亮度涨了 60 —— 背景模型必须跟上，否则
     * 到某一帧差会突然超过阈值。本用例验证的就是"跟得上"。 */
    CHECK(0 == s32_any_motion, "缓慢亮度变化不应触发");

    motion_destroy(pst_motion);

    return;
}

/* ================================================================
 * 用例 7：触发后复位
 * ================================================================ */

static void test_trigger_and_release(void)
{
    motion_t *pst_motion;
    uint8_t   au8_img[TSIZE];
    uint32_t  u32_i;
    int32_t   s32_release_at = -1;
    motion_stats_t st_stats;

    printf("\n=== [7] 触发后静止应复位 ===\n");

    pst_motion = motion_create(TW, TH);
    CHECK(NULL != pst_motion, "create");
    (void)motion_set_event_cb(pst_motion, on_event, NULL);

    /* 稳定背景 */
    fill_textured(au8_img);
    for (u32_i = 0u; u32_i < 10u; u32_i++)
    {
        (void)motion_feed(pst_motion, au8_img, TW, TH, 0u);
    }
    cb_reset();

    /* 移动 10 帧 → 应触发 */
    for (u32_i = 0u; u32_i < 10u; u32_i++)
    {
        fill_textured(au8_img);
        fill_rect(au8_img, 20u + u32_i * 4u, 25u, 60u, 40u, 240u);
        (void)motion_feed(pst_motion, au8_img, TW, TH, 0u);
    }
    CHECK(1 == g_s32_cb_last, "应触发（回调最后值 = 1）");

    cb_reset();

    /* 转为静止（保留原亮块位置，不再移动）—— 背景模型会逐渐吸收 */
    for (u32_i = 0u; u32_i < 60u; u32_i++)
    {
        fill_textured(au8_img);
        fill_rect(au8_img, 60u, 25u, 60u, 40u, 240u);   /* 固定位置 */

        int32_t s32_state = motion_feed(pst_motion, au8_img, TW, TH, 0u);

        if ((0 == s32_state) && (-1 == s32_release_at) && (g_s32_cb_count > 0))
        {
            s32_release_at = (int32_t)u32_i;
        }
    }

    CHECK(g_s32_cb_count >= 1, "应至少有一次复位回调");
    CHECK(0 == g_s32_cb_last, "最后一次回调应为 0");
    printf("      复位发生在静止后第 %d 帧（idle_frames=%d）\n",
           s32_release_at, MOTION_IDLE_FRAMES_DEFAULT);

    (void)motion_get_stats(pst_motion, &st_stats);
    CHECK(st_stats.u64_triggers >= 1u, "triggers 统计 >= 1");
    CHECK(st_stats.u64_releases >= 1u, "releases 统计 >= 1");

    motion_destroy(pst_motion);

    return;
}

/* ================================================================
 * 用例 8：预热期不判定
 * ================================================================ */

static void test_warmup(void)
{
    motion_t *pst_motion;
    uint8_t   au8_img[TSIZE];
    uint32_t  u32_i;
    int32_t   s32_state;

    printf("\n=== [8] 预热期（前 %d 帧）不判定 ===\n", MOTION_WARMUP_FRAMES);

    pst_motion = motion_create(TW, TH);
    CHECK(NULL != pst_motion, "create");
    (void)motion_set_event_cb(pst_motion, on_event, NULL);
    cb_reset();

    /* 上电瞬间画面剧烈变化（sensor 增益还在收敛）：
     * 每帧全屏不同亮度 —— 若预热期判定必然误报 */
    for (u32_i = 0u; u32_i < MOTION_WARMUP_FRAMES; u32_i++)
    {
        fill_const(au8_img, (uint8_t)(20u + u32_i * 40u));

        s32_state = motion_feed(pst_motion, au8_img, TW, TH, 0u);

        CHECK(0 == s32_state, "预热期内应恒返回 0");
    }

    CHECK(0 == g_s32_cb_count, "预热期内不应有回调");

    motion_destroy(pst_motion);

    return;
}

/* ================================================================
 * 用例 9：参数接口与错误处理
 * ================================================================ */

static void test_api_robustness(void)
{
    motion_t *pst_motion;
    uint8_t   au8_img[TSIZE];
    motion_stats_t st_stats;

    printf("\n=== [9] 参数校验与接口健壮性 ===\n");

    CHECK(-1 == motion_feed(NULL, au8_img, TW, TH, 0u), "feed(NULL) 应失败");

    pst_motion = motion_create(TW, TH);
    CHECK(NULL != pst_motion, "create");

    CHECK(-1 == motion_feed(pst_motion, NULL, TW, TH, 0u), "feed(gray=NULL) 应失败");
    CHECK(-1 == motion_feed(pst_motion, au8_img, 80u, TH, 0u), "宽度不符应失败");
    CHECK(-1 == motion_feed(pst_motion, au8_img, TW, 45u, 0u), "高度不符应失败");

    CHECK(-1 == motion_set_event_cb(NULL, on_event, NULL), "set_cb(NULL) 应失败");
    CHECK(0 == motion_set_event_cb(pst_motion, NULL, NULL), "解绑回调应成功");

    CHECK(-1 == motion_set_threshold(NULL, 10, 100), "set_threshold(NULL) 应失败");
    CHECK(0 == motion_set_threshold(pst_motion, 40, 300), "正常调参");
    CHECK(0 == motion_set_threshold(pst_motion, 0, 0), "<=0 表示不改，应成功");

    CHECK(-1 == motion_set_timing(NULL, 1, 1), "set_timing(NULL) 应失败");
    CHECK(0 == motion_set_timing(pst_motion, 2, 3), "正常调时序");

    CHECK(-1 == motion_get_stats(NULL, &st_stats), "get_stats(NULL) 应失败");
    CHECK(-1 == motion_get_stats(pst_motion, NULL), "get_stats(out=NULL) 应失败");
    CHECK(0 == motion_get_stats(pst_motion, &st_stats), "正常取统计");

    motion_reset_state(NULL);      /* 幂等 */
    motion_reset_state(pst_motion);
    printf("  ok   reset_state 幂等，且不触发回调\n");

    motion_destroy(pst_motion);

    return;
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("\n########## motion unit tests ##########\n");
    printf("grid       : %ux%u (%u cells)\n", TW, TH, TSIZE);
    printf("defaults   : diff=%d ratio=%d/10000 need=%d idle=%d alpha=%d\n",
           MOTION_DIFF_THRESH_DEFAULT, MOTION_RATIO_THRESH_DEFAULT,
           MOTION_NEED_FRAMES_DEFAULT, MOTION_IDLE_FRAMES_DEFAULT,
           MOTION_BG_ALPHA_DEFAULT);

    test_create_destroy();
    test_static();
    test_big_motion();
    test_single_flash();
    test_salt_pepper();
    test_low_amplitude_noise();
    test_noise_boundary();
    test_slow_light_change();
    test_trigger_and_release();
    test_warmup();
    test_api_robustness();

    printf("\n########## result ##########\n");
    printf("assertions : %d\n", s32_g_total);
    printf("failed     : %d\n", s32_g_failed);

    if (0 == s32_g_failed)
    {
        printf("\033[32mPASS: all %d assertions\033[0m\n", s32_g_total);
        return 0;
    }

    printf("\033[31mFAIL: %d of %d assertions failed\033[0m\n",
           s32_g_failed, s32_g_total);

    return 1;
}
