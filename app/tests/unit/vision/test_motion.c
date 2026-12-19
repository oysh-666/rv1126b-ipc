/**
 * @file    test_motion.c
 * @brief   motion 模块单元测试（★ 宿主机可跑，无需板子）
 * @author  oysh
 * @date    2026-09-15（2026-11-14 换后端后重写）
 *
 * 运行：
 *   gcc -std=gnu11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
 *       -Iapp -Iapp/third_party/rockchip_md/include \
 *       app/tests/unit/vision/test_motion.c \
 *       app/tests/unit/vision/fake_md.c \
 *       app/lib/vision/motion/motion.c \
 *       app/lib/log/cam_log.c -o /tmp/test_motion -lpthread
 *   /tmp/test_motion
 *
 * ================================================================
 * 这个测试现在测什么、不测什么
 * ================================================================
 * 换后端（2026-11-14）后，motion.c 不再含算法，只剩**适配层**。
 * 测试重点因此整体平移：
 *
 *   ✔ 测：尺寸校验（16 倍数）、面积换算（包围盒→占比）、
 *         比例阈值、need/idle 时序状态机、回调只在翻转时触发、统计
 *   ✘ 不测：SDK 算法本身的检出能力 —— 那个只能在板子上用
 *          app/tools/vision/cmp_md.c 配 CDnet 数据集测
 *          （结论见 archive/vision-motion-bgsub/README.md）
 *
 * ★ 为什么链接 fake_md.c 而不是真库：
 *   真库是 aarch64 且有硬件绑定校验，x86 上 move_detection_init()
 *   恒返回 NULL。fake_md.c 是测试替身，见其文件头说明。
 *
 * ================================================================
 * 合成图约定
 * ================================================================
 *   · 底色 100（不用 0，0 容易被误当"未初始化"）
 *   · "目标" = 一块 200 的矩形，面积可控，便于验占比阈值
 *   · 尺寸一律 320x176（16 的倍数，且等于板上实际配置）
 */

#include "lib/vision/motion/motion.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================
 * 测试框架（纯断言，无第三方依赖）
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

/* 320x176：16 的倍数，且等于 1080p + motion_width=320 的实际配置 */
#define TW          (320u)
#define TH          (176u)
#define TSIZE       (TW * TH)

#define BG_VAL      (100u)      /**< 背景灰度 */
#define OBJ_VAL     (200u)      /**< 目标灰度（差值 100 >> 差分阈值 32）*/

/* ================================================================
 * 夹具
 * ================================================================ */

static uint8_t  s_au8_bg[TSIZE];    /**< 纯背景 */
static uint8_t  s_au8_big[TSIZE];   /**< 大目标（面积远超阈值）*/
static uint8_t  s_au8_tiny[TSIZE];  /**< 极小目标（面积远低于阈值）*/

/** 在 pu8_dst 上以 (x0,y0) 为左上角画一个 w x h 的亮块 */
static void draw_rect(uint8_t *pu8_dst, uint32_t x0, uint32_t y0,
                      uint32_t w, uint32_t h)
{
    uint32_t x;
    uint32_t y;

    for (y = y0; y < (y0 + h) && y < TH; y++)
    {
        for (x = x0; x < (x0 + w) && x < TW; x++)
        {
            pu8_dst[y * TW + x] = OBJ_VAL;
        }
    }
}

static void fixture_init(void)
{
    (void)memset(s_au8_bg, (int)BG_VAL, sizeof(s_au8_bg));

    (void)memcpy(s_au8_big, s_au8_bg, sizeof(s_au8_big));
    /* 160x88 = 14080 px，占 320x176=56320 的 25% —— 远超 0.8% */
    draw_rect(s_au8_big, 80u, 44u, 160u, 88u);

    (void)memcpy(s_au8_tiny, s_au8_bg, sizeof(s_au8_tiny));
    /* 8x8 = 64 px，占 0.11% —— 低于 0.8% 阈值 */
    draw_rect(s_au8_tiny, 100u, 100u, 8u, 8u);
}

/** 事件计数器（回调里只允许做这种非阻塞的事）*/
static int32_t  s32_g_ev_count;
static int32_t  s32_g_ev_last;
static uint64_t s_u64_g_ev_last_pts;

static void on_event(int32_t s32_motion, uint64_t u64_pts_us, void *p_ctx)
{
    (void)p_ctx;
    s32_g_ev_count++;
    s32_g_ev_last       = s32_motion;
    s_u64_g_ev_last_pts = u64_pts_us;
}

static void ev_reset(void)
{
    s32_g_ev_count      = 0;
    s32_g_ev_last       = -1;
    s_u64_g_ev_last_pts = 0u;
}

/** 跳过预热期：连喂 bg 帧直到 active */
static void skip_warmup(motion_t *pst)
{
    uint32_t i;

    for (i = 0u; i < MOTION_WARMUP_FRAMES; i++)
    {
        (void)motion_feed(pst, s_au8_bg, TW, TH, (uint64_t)i * 40000u);
    }
}

/* ================================================================
 * 用例 1：创建 / 销毁 + 尺寸校验
 * ================================================================ */

static void test_create_destroy(void)
{
    motion_t *pst;

    printf("\n[create/destroy]\n");

    CHECK(NULL == motion_create(0u, 176u), "width=0 应当失败");
    CHECK(NULL == motion_create(320u, 0u), "height=0 应当失败");

    /* 超出"这是已降采样小图"的防御上限 */
    CHECK(NULL == motion_create(1920u, 1088u),
          "1920x1088 太大，应当失败（说明调用方漏了 scaler）");

    /* ★ SDK 硬性要求：16 的倍数。这是换后端后新增的约束。
     *   320x180 是旧实现能接受、新后端必须拒绝的典型值 ——
     *   若放行，最下面 4 行永远不检测，且极难发现。 */
    CHECK(NULL == motion_create(320u, 180u),
          "320x180 不是 16 倍数，应当被拒（否则底部永久漏检）");
    CHECK(NULL == motion_create(160u, 90u),
          "160x90 不是 16 倍数，应当被拒");

    pst = motion_create(TW, TH);
    CHECK(NULL != pst, "320x176 创建成功");
    motion_destroy(pst);

    motion_destroy(NULL);       /* 幂等，不应崩 */
    printf("       destroy(NULL) 幂等\n");
}

/* ================================================================
 * 用例 2：预热期不判定
 * ================================================================ */

static void test_warmup(void)
{
    motion_t *pst;
    uint32_t  i;
    int32_t   s32_rc = 0;

    printf("\n[warmup]\n");

    ev_reset();
    pst = motion_create(TW, TH);
    CHECK(NULL != pst, "创建成功");
    (void)motion_set_event_cb(pst, on_event, NULL);

    /* ★ 夹具顺序很重要：先喂 1 帧背景，让后端把【背景】建成参考帧，
     *   之后再喂大目标。若反过来（第一帧就是大目标），参考帧里就有
     *   目标了，后面再怎么喂都不产生"变化"，这个用例会假失败。 */
    (void)motion_feed(pst, s_au8_bg, TW, TH, 0u);

    /* 预热期剩余帧喂"大目标"：后端确实检出了变化，但适配层必须
     * 因为预热还没结束而返回 0 —— 上电瞬间增益收敛会导致全屏变化，
     * 那时报警就是误报。 */
    for (i = 1u; i < MOTION_WARMUP_FRAMES; i++)
    {
        s32_rc = motion_feed(pst, s_au8_big, TW, TH, (uint64_t)i * 40000u);
        CHECK(0 == s32_rc, "预热期内即使有大目标也返回 0");
    }
    CHECK(0 == s32_g_ev_count, "预热期内不触发回调");

    /* 预热结束后同样的输入应当开始生效 */
    for (i = 0u; i < MOTION_NEED_FRAMES_DEFAULT; i++)
    {
        s32_rc = motion_feed(pst, s_au8_big, TW, TH, 1000000u);
    }
    CHECK(1 == s32_rc, "预热结束后开始判定并触发");

    motion_destroy(pst);
}

/* ================================================================
 * 用例 3：静止场景不误报
 * ================================================================ */

static void test_static(void)
{
    motion_t       *pst;
    motion_stats_t  st;
    uint32_t        i;
    int32_t         s32_rc = 0;

    printf("\n[static]\n");

    ev_reset();
    pst = motion_create(TW, TH);
    (void)motion_set_event_cb(pst, on_event, NULL);
    skip_warmup(pst);

    for (i = 0u; i < 50u; i++)
    {
        s32_rc = motion_feed(pst, s_au8_bg, TW, TH, 0u);
        if (0 != s32_rc)
        {
            break;
        }
    }
    CHECK(0 == s32_rc, "静止 50 帧恒返回 0");

    CHECK(0 == s32_g_ev_count, "静止 50 帧无任何回调");

    (void)motion_get_stats(pst, &st);
    CHECK(0u == st.u64_last_moved, "静止时移动像素数为 0");
    CHECK(0u == st.u32_last_ratio_bp, "静止时占比为 0");

    motion_destroy(pst);
}

/* ================================================================
 * 用例 4：大目标必触发，且面积换算正确
 * ================================================================ */

static void test_big_motion(void)
{
    motion_t       *pst;
    motion_stats_t  st;
    uint32_t        i;
    int32_t         s32_rc = 0;

    printf("\n[big motion]\n");

    ev_reset();
    pst = motion_create(TW, TH);
    (void)motion_set_event_cb(pst, on_event, NULL);
    skip_warmup(pst);

    for (i = 0u; i < MOTION_NEED_FRAMES_DEFAULT; i++)
    {
        s32_rc = motion_feed(pst, s_au8_big, TW, TH, (uint64_t)i * 40000u);
    }
    CHECK(1 == s32_rc, "大目标连续 N 帧后触发");

    (void)motion_get_stats(pst, &st);
    /* 包围盒 160x88 = 14080 px，占 56320 的 25.0% = 2500‱。
     * 允许取整误差：不小于 2400 就算对。 */
    CHECK(st.u32_last_ratio_bp >= 2400u,
          "占比≈2500‱（验的是包围盒面积换算，不是像素计数）");
    CHECK(st.u64_last_moved >= 14080u, "移动像素数≈14080（包围盒面积）");

    motion_destroy(pst);
}

/* ================================================================
 * 用例 5：小于比例的微小变化不触发
 * ================================================================ */

static void test_ratio_threshold(void)
{
    motion_t *pst;
    uint32_t  i;
    int32_t   s32_rc = 0;

    printf("\n[ratio threshold]\n");

    ev_reset();
    pst = motion_create(TW, TH);
    (void)motion_set_event_cb(pst, on_event, NULL);
    skip_warmup(pst);

    /* 8x8 = 0.11%，低于默认 0.8% —— 应当不触发 */
    for (i = 0u; i < 30u; i++)
    {
        s32_rc = motion_feed(pst, s_au8_tiny, TW, TH, 0u);
    }
    CHECK(0 == s32_rc, "0.11% 的变化低于 0.8% 阈值，不触发");
    CHECK(0 == s32_g_ev_count, "无回调");

    /* 把阈值降到 0.05%（5‱），同样的输入就该触发了 */
    CHECK(0 == motion_set_threshold(pst, 0, 5), "把 ratio 降到 5‱");
    ev_reset();
    for (i = 0u; i < MOTION_NEED_FRAMES_DEFAULT; i++)
    {
        s32_rc = motion_feed(pst, s_au8_tiny, TW, TH, 0u);
    }
    CHECK(1 == s32_rc, "同样输入在低阈值下触发（证明阈值真的生效）");

    motion_destroy(pst);
}

/* ================================================================
 * 用例 6：单帧闪光被时间滤波滤掉
 * ================================================================ */

static void test_single_flash(void)
{
    motion_t *pst;
    int32_t   s32_rc = 0;
    uint32_t  i;

    printf("\n[single flash]\n");

    ev_reset();
    pst = motion_create(TW, TH);
    (void)motion_set_event_cb(pst, on_event, NULL);
    skip_warmup(pst);

    /* 一大片变化，但只持续 1 帧（need_frames=3）→ 不该触发 */
    s32_rc = motion_feed(pst, s_au8_big, TW, TH, 0u);
    CHECK(0 == s32_rc, "单帧大面积变化不触发（时间滤波生效）");

    /* 恢复正常，连续帧数计数应被清零 */
    for (i = 0u; i < 10u; i++)
    {
        s32_rc = motion_feed(pst, s_au8_bg, TW, TH, 0u);
    }
    CHECK(0 == s32_rc, "恢复正常后仍为 0");
    CHECK(0 == s32_g_ev_count, "全程无回调");

    motion_destroy(pst);
}

/* ================================================================
 * 用例 7：触发与复位（idle_frames）
 * ================================================================ */

static void test_trigger_and_release(void)
{
    motion_t       *pst;
    motion_stats_t  st;
    uint32_t        i;

    printf("\n[trigger / release]\n");

    ev_reset();
    pst = motion_create(TW, TH);
    (void)motion_set_event_cb(pst, on_event, NULL);
    skip_warmup(pst);

    /* --- 触发 --- */
    for (i = 0u; i < MOTION_NEED_FRAMES_DEFAULT; i++)
    {
        (void)motion_feed(pst, s_au8_big, TW, TH, 111u);
    }
    CHECK(1 == s32_g_ev_count, "触发时回调恰好 1 次");
    CHECK(1 == s32_g_ev_last, "回调参数为 1（有移动）");
    CHECK(111u == s_u64_g_ev_last_pts, "回调透传了触发帧的时间戳");

    /* --- 持续有移动，不应重复回调 --- */
    for (i = 0u; i < 20u; i++)
    {
        (void)motion_feed(pst, s_au8_big, TW, TH, 222u);
    }
    CHECK(1 == s32_g_ev_count, "持续移动期间不重复回调（只在翻转时）");

    /* --- 静止 idle_frames 帧后复位 --- */
    for (i = 0u; i < (uint32_t)MOTION_IDLE_FRAMES_DEFAULT; i++)
    {
        (void)motion_feed(pst, s_au8_bg, TW, TH, 333u);
    }
    CHECK(2 == s32_g_ev_count, "复位时再回调 1 次");
    CHECK(0 == s32_g_ev_last, "回调参数为 0（复位）");
    CHECK(333u == s_u64_g_ev_last_pts, "复位也透传时间戳");

    (void)motion_get_stats(pst, &st);
    CHECK(1u == st.u64_triggers, "统计：触发 1 次");
    CHECK(1u == st.u64_releases, "统计：复位 1 次");
    CHECK(0 == st.s32_state, "统计：当前状态 0");

    motion_destroy(pst);
}

/* ================================================================
 * 用例 8：时序参数可调
 * ================================================================ */

static void test_timing_knobs(void)
{
    motion_t *pst;
    int32_t   i;

    printf("\n[timing knobs]\n");

    ev_reset();
    pst = motion_create(TW, TH);
    (void)motion_set_event_cb(pst, on_event, NULL);
    skip_warmup(pst);

    /* need_frames 调到 5：4 帧还不该触发 */
    CHECK(0 == motion_set_timing(pst, 5, 3), "need=5 idle=3");

    for (i = 0; i < 4; i++)
    {
        (void)motion_feed(pst, s_au8_big, TW, TH, 0u);
    }
    CHECK(0 == s32_g_ev_count, "need=5 时 4 帧尚不触发");

    (void)motion_feed(pst, s_au8_big, TW, TH, 0u);
    CHECK(1 == s32_g_ev_count, "第 5 帧触发");

    motion_destroy(pst);
}

/* ================================================================
 * 用例 9：API 健壮性（NULL / 越界 / 尺寸不符）
 * ================================================================ */

static void test_api_robustness(void)
{
    motion_t       *pst;
    motion_stats_t  st;
    uint8_t         au8_buf[TSIZE];

    printf("\n[api robustness]\n");

    (void)memset(au8_buf, (int)BG_VAL, sizeof(au8_buf));

    CHECK(-1 == motion_feed(NULL, au8_buf, TW, TH, 0u), "feed(NULL) 应失败");

    pst = motion_create(TW, TH);
    CHECK(NULL != pst, "创建成功");

    CHECK(-1 == motion_feed(pst, NULL, TW, TH, 0u), "feed(gray=NULL) 应失败");
    CHECK(-1 == motion_feed(pst, au8_buf, TW / 2u, TH, 0u), "宽度不符应失败");
    CHECK(-1 == motion_feed(pst, au8_buf, TW, TH / 2u, 0u), "高度不符应失败");

    CHECK(-1 == motion_set_event_cb(NULL, on_event, NULL), "set_cb(NULL) 应失败");
    CHECK(0 == motion_set_event_cb(pst, NULL, NULL), "解绑回调应成功");

    CHECK(-1 == motion_set_threshold(NULL, 10, 100), "set_threshold(NULL) 应失败");
    CHECK(0 == motion_set_threshold(pst, 40, 300), "正常调参");
    CHECK(0 == motion_set_threshold(pst, 0, 0), "<=0 表示不改，应成功");

    CHECK(-1 == motion_set_timing(NULL, 1, 1), "set_timing(NULL) 应失败");
    CHECK(0 == motion_set_timing(pst, 2, 3), "正常调时序");

    /* ★ 灵敏度 0~99。越界必须拒绝 —— 真库内部按此值索引
     *   100 项的参数表（stMDSensitivityTable，1200 字节），越界是读穿。 */
    CHECK(-1 == motion_set_sensitivity(NULL, 50), "set_sens(NULL) 应失败");
    CHECK(-1 == motion_set_sensitivity(pst, -1), "灵敏度 -1 越界应失败");
    CHECK(-1 == motion_set_sensitivity(pst, 100), "灵敏度 100 越界应失败");
    CHECK(0 == motion_set_sensitivity(pst, 0), "灵敏度 0 应成功");
    CHECK(0 == motion_set_sensitivity(pst, 99), "灵敏度 99 应成功");

    CHECK(-1 == motion_get_stats(NULL, &st), "get_stats(NULL) 应失败");
    CHECK(-1 == motion_get_stats(pst, NULL), "get_stats(out=NULL) 应失败");
    CHECK(0 == motion_get_stats(pst, &st), "正常取统计");

    motion_destroy(pst);
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("=== motion 模块单元测试（后端：fake_md 测试替身）===\n");
    printf("尺寸 %ux%u, 默认 ratio=%d‱ need=%d idle=%d warmup=%d\n",
           (unsigned)TW, (unsigned)TH, MOTION_RATIO_THRESH_DEFAULT,
           MOTION_NEED_FRAMES_DEFAULT, MOTION_IDLE_FRAMES_DEFAULT,
           MOTION_WARMUP_FRAMES);

    fixture_init();

    test_create_destroy();
    test_warmup();
    test_static();
    test_big_motion();
    test_ratio_threshold();
    test_single_flash();
    test_trigger_and_release();
    test_timing_knobs();
    test_api_robustness();

    printf("\n=== %d/%d passed", s32_g_total - s32_g_failed, s32_g_total);
    if (s32_g_failed > 0)
    {
        printf(", \033[31m%d FAILED\033[0m\n", s32_g_failed);
        return 1;
    }
    printf(", \033[32mALL OK\033[0m\n");
    return 0;
}
