/**
 * @file    test_npu_detector.c
 * @brief   npu_detector 单元测试（★ 宿主机可跑，无需板子/NPU）
 * @author  oysh
 * @date    2026-11-15
 *
 * 运行：
 *   gcc -std=gnu11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
 *       -Iapp -Iapp/third_party/rockchip_rknn/include \
 *       app/tests/unit/vision/test_npu_detector.c \
 *       app/tests/unit/vision/fake_rknn.c \
 *       app/lib/vision/npu/npu_detector.c \
 *       app/lib/log/cam_log.c -o /tmp/test_npu -lpthread
 *   /tmp/test_npu
 *
 * ================================================================
 * 测什么、不测什么
 * ================================================================
 *   ✔ 解码：xywh(中心) → xyxy，坐标换算正确
 *   ✔ NMS：同类重叠去重；跨类不抑制
 *   ✔ 置信度阈值
 *   ✔ armed 触发窗口：motion 通知才工作、配额用尽即休眠
 *   ✔ need/idle 时序状态机与回调时机
 *   ✔ 边界：NULL、尺寸不符、单输出模型被拒
 *
 *   ✘ 不测：NPU 真实推理速度与精度 —— 那只能上板
 *          （结论见 third_party/rockchip_rknn/README.md）
 *
 * ================================================================
 * 夹具：fake_rknn 用【输入图首字节】控制输出
 * ================================================================
 *   0x00 → 0 个框          0xFF → 1 个框 conf=0.90 cls=0
 *   0x80 → 2 个同类框（位置重合，应被 NMS 合 1）
 *   0x40 → 2 个不同类框（位置重合，不应互相抑制）
 *   其它 → 1 个框 conf=0.50
 */

#include "lib/vision/npu/npu_detector.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================
 * 测试框架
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
 * 常量与夹具
 * ================================================================ */

#define IN_W        (640u)
#define IN_H        (640u)
#define NCLS        (5)
#define IN_BYTES    (IN_W * IN_H * 3u)

/** 必须存在一个文件，npu_detector_create 会读它。内容不重要 ——
 *  fake_rknn 的 rknn_init 只看 size 是否非 0。 */
static const char *FAKE_MODEL = "/tmp/fake_model_for_test.rknn";

static uint8_t *s_pu8_img;

/** 把整幅图设成指定标记值（fake 用首字节决定输出）*/
static void fill_marker(uint8_t u8_marker)
{
    (void)memset(s_pu8_img, (int)u8_marker, IN_BYTES);
}

/** 事件回调计数 */
static int32_t  s32_g_ev_count;
static int32_t  s32_g_ev_last;
static uint64_t s_u64_g_ev_last_pts;

static void on_event(int32_t s32_present, uint64_t u64_pts_us, void *p_ctx)
{
    (void)p_ctx;
    s32_g_ev_count++;
    s32_g_ev_last       = s32_present;
    s_u64_g_ev_last_pts = u64_pts_us;
}

static void ev_reset(void)
{
    s32_g_ev_count      = 0;
    s32_g_ev_last       = -1;
    s_u64_g_ev_last_pts = 0u;
}

static void make_fake_model(void)
{
    FILE *f = fopen(FAKE_MODEL, "wb");

    if (NULL != f)
    {
        /* 内容无所谓，但必须非空（rknn_init 会检查 size）*/
        (void)fwrite("FAKEMODEL", 1u, 9u, f);
        (void)fclose(f);
    }
}

/* ================================================================
 * 用例 1：创建 / 销毁与参数校验
 * ================================================================ */

static void test_create_destroy(void)
{
    npu_detector_t *p;

    printf("\n[create/destroy]\n");

    CHECK(NULL == npu_detector_create(NULL, IN_W, IN_H, NCLS),
          "path=NULL 应失败");
    CHECK(NULL == npu_detector_create(FAKE_MODEL, 0u, IN_H, NCLS),
          "width=0 应失败");
    CHECK(NULL == npu_detector_create(FAKE_MODEL, IN_W, IN_H, 0),
          "ncls=0 应失败");
    CHECK(NULL == npu_detector_create("/no/such/file.rknn", IN_W, IN_H, NCLS),
          "文件不存在应失败");

    /* ★ 模型输入尺寸与配置不符必须被拒：换了模型忘改配置是常见错误，
     *   放过去会"能跑但框全错"。fake 模型固定 640x640。 */
    CHECK(NULL == npu_detector_create(FAKE_MODEL, 320u, 320u, NCLS),
          "配置尺寸与模型不符应失败");

    p = npu_detector_create(FAKE_MODEL, IN_W, IN_H, NCLS);
    CHECK(NULL != p, "正常参数创建成功");
    npu_detector_destroy(p);

    npu_detector_destroy(NULL);     /* 幂等 */
    printf("       destroy(NULL) 幂等\n");
}

/* ================================================================
 * 用例 2：armed 触发窗口
 * ================================================================ */

static void test_armed_window(void)
{
    npu_detector_t *p;
    npu_stats_t     st;
    int32_t         i;

    printf("\n[armed window]\n");

    p = npu_detector_create(FAKE_MODEL, IN_W, IN_H, NCLS);
    CHECK(NULL != p, "创建成功");

    /* ---- 未收到 motion 通知：不工作 ---- */
    CHECK(0 == npu_detector_is_armed(p), "初始未 armed");

    fill_marker(0xFF);
    CHECK(0 == npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 1u),
          "未 armed 时 feed 返回 0（跳过）");

    (void)npu_detector_get_stats(p, &st);
    CHECK(0u == st.u64_frames, "未 armed 不计入推理帧数");

    /* ---- 收到 motion 通知：开始工作 ---- */
    CHECK(0 == npu_detector_notify_motion(p, 1), "notify_motion(1)");
    CHECK(1 == npu_detector_is_armed(p), "通知后进入 armed");

    /* ★ 连续通知【不应】重置配额：
     *   否则"画面一直在动"会让 armed 永不到期，退化成常开。 */
    for (i = 0; i < 5; i++)
    {
        (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 2u);
    }
    (void)npu_detector_get_stats(p, &st);
    CHECK(5u == st.u64_frames, "连续 5 帧都在推理");

    /* ★★ 持续通知会【续期】配额。
     *
     *   这是被真实板端行为逼出来的语义（2026-11-14）：
     *   早先的实现只在 armed 耗尽后才重新 arm，理由是"怕画面
     *   一直在动导致 NPU 常开、失去两级架构的意义"。
     *   但 motion 的回调只在状态翻转时触发一次，于是在板上
     *   观察到 —— 人还在画面里持续走动，NPU 却在 6 秒后停摆，
     *   人形状态中断。那不是省算力，是漏检。
     *
     *   现在的取舍：在动就一直跟（该干活时不省），
     *   静止才睡（家庭场景绝大多数时间属于这种）。 */
    {
        int32_t k;

        for (k = 0; k < 10; k++)
        {
            (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 3u);
            (void)npu_detector_notify_motion(p, 1);   /* 每帧续期 */
        }

        (void)npu_detector_get_stats(p, &st);
        CHECK(1 == npu_detector_is_armed(p),
              "★ 持续运动 10 帧后仍 armed（配额被续期）");
        CHECK(0 < st.s32_armed_left, "续期后配额 > 0（未耗尽）");
        CHECK(15u == st.u64_frames, "★ 15 帧全部推理（没有一帧被跳过）");
    }

    /* ---- 停止续期后配额才会被消耗完 ---- */
    {
        int32_t s32_left = st.s32_armed_left;
        int32_t k;

        CHECK(0 < s32_left, "此时仍有配额（前置条件）");

        for (k = 0; k < s32_left; k++)
        {
            (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 4u);
        }
        CHECK(0 == npu_detector_is_armed(p),
              "★ 不再续期后，配额跑完即休眠");

        (void)npu_detector_get_stats(p, &st);
        CHECK(0u == st.s32_armed_left, "剩余配额为 0");
    }

    /* ---- 再次通知可重新 arm ---- */
    CHECK(0 == npu_detector_notify_motion(p, 1), "再次 notify_motion(1)");
    CHECK(1 == npu_detector_is_armed(p), "可重新进入 armed");

    /* ---- motion=0 不应 arm ---- */
    npu_detector_destroy(p);
    p = npu_detector_create(FAKE_MODEL, IN_W, IN_H, NCLS);
    (void)npu_detector_notify_motion(p, 0);
    CHECK(0 == npu_detector_is_armed(p), "notify_motion(0) 不 arm");

    npu_detector_destroy(p);
}

/* ================================================================
 * 用例 3：解码正确性（xywh -> xyxy）
 * ================================================================ */

static void test_decode(void)
{
    npu_detector_t *p;
    npu_result_t    st_res;

    printf("\n[decode]\n");

    p = npu_detector_create(FAKE_MODEL, IN_W, IN_H, NCLS);
    (void)npu_detector_notify_motion(p, 1);

    /* fake 在 marker=0xFF 时输出中心 (320,320) 尺寸 100x200 的框 */
    fill_marker(0xFF);
    CHECK(0 == npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 100u),
          "推理成功");
    CHECK(0 == npu_detector_get_result(p, &st_res), "取结果成功");

    CHECK(1u == st_res.u32_count, "检出 1 个框");
    CHECK(100u == st_res.u64_pts_us, "时间戳透传");

    if (1u == st_res.u32_count)
    {
        const npu_box_t *b = &st_res.ast_boxes[0];

        /* 中心 (320,320)、100x200 → x1=270 y1=220 x2=370 y2=420 */
        CHECK((b->f32_x1 > 269.5f) && (b->f32_x1 < 270.5f),
              "x1 = cx - w/2 = 270");
        CHECK((b->f32_y1 > 219.5f) && (b->f32_y1 < 220.5f),
              "y1 = cy - h/2 = 220");
        CHECK((b->f32_x2 > 369.5f) && (b->f32_x2 < 370.5f),
              "x2 = cx + w/2 = 370");
        CHECK((b->f32_y2 > 419.5f) && (b->f32_y2 < 420.5f),
              "y2 = cy + h/2 = 420");
        CHECK((b->f32_conf > 0.89f) && (b->f32_conf < 0.91f),
              "conf = 0.90");
        CHECK(0 == b->s32_class, "class = 0");
    }

    /* ---- 空场景 ---- */
    fill_marker(0x00);
    (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 200u);
    (void)npu_detector_get_result(p, &st_res);
    CHECK(0u == st_res.u32_count, "空场景检出 0 个框");

    npu_detector_destroy(p);
}

/* ================================================================
 * 用例 4：NMS
 * ================================================================ */

static void test_nms(void)
{
    npu_detector_t *p;
    npu_result_t    st_res;

    printf("\n[NMS]\n");

    p = npu_detector_create(FAKE_MODEL, IN_W, IN_H, NCLS);
    (void)npu_detector_notify_motion(p, 1);

    /* ---- 同类重叠：应合成 1 个 ---- */
    fill_marker(0x80);
    (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 1u);
    (void)npu_detector_get_result(p, &st_res);
    CHECK(1u == st_res.u32_count,
          "2 个同类重合框被 NMS 合成 1 个（保留高置信的那个）");
    if (1u == st_res.u32_count)
    {
        CHECK(st_res.ast_boxes[0].f32_conf > 0.85f,
              "保留的是 0.90 而非 0.70");
    }

    /* ---- 跨类重叠：不应互相抑制 ---- */
    fill_marker(0x40);
    (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 2u);
    (void)npu_detector_get_result(p, &st_res);
    CHECK(2u == st_res.u32_count,
          "2 个不同类重合框都保留（按类做 NMS，不跨类抑制）");
    if (2u == st_res.u32_count)
    {
        CHECK(st_res.ast_boxes[0].s32_class != st_res.ast_boxes[1].s32_class,
              "两个框的类别不同");
        CHECK(st_res.ast_boxes[0].f32_conf >= st_res.ast_boxes[1].f32_conf,
              "结果按置信度降序");
    }

    npu_detector_destroy(p);
}

/* ================================================================
 * 用例 5：置信度阈值
 * ================================================================ */

static void test_conf_threshold(void)
{
    npu_detector_t *p;
    npu_result_t    st_res;

    printf("\n[conf threshold]\n");

    p = npu_detector_create(FAKE_MODEL, IN_W, IN_H, NCLS);
    (void)npu_detector_notify_motion(p, 1);

    /* fake 的 default 分支给 conf=0.50，默认阈值 0.35 → 应保留 */
    fill_marker(0x01);
    (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 1u);
    (void)npu_detector_get_result(p, &st_res);
    CHECK(1u == st_res.u32_count, "conf=0.50 > 0.35 阈值，保留");

    /* 阈值提到 0.6 → 应被过滤 */
    CHECK(0 == npu_detector_set_threshold(p, 0.6f, 0.0f), "conf 阈值设为 0.6");
    CHECK(0 == npu_detector_notify_motion(p, 1), "重新 arm");
    (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 2u);
    (void)npu_detector_get_result(p, &st_res);
    CHECK(0u == st_res.u32_count, "conf=0.50 < 0.6 阈值，被过滤");

    npu_detector_destroy(p);
}

/* ================================================================
 * 用例 6：need / idle 时序状态机
 * ================================================================ */

static void test_state_machine(void)
{
    npu_detector_t *p;
    npu_stats_t     st;
    int32_t         i;

    printf("\n[need/idle state machine]\n");

    p = npu_detector_create(FAKE_MODEL, IN_W, IN_H, NCLS);
    CHECK(0 == npu_detector_set_timing(p, 100, 2, 3),
          "armed=100 need=2 idle=3");
    (void)npu_detector_set_event_cb(p, on_event, NULL);

    ev_reset();
    (void)npu_detector_notify_motion(p, 1);

    /* ---- 第 1 帧有检出，need=2 还不该触发 ---- */
    fill_marker(0xFF);
    (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 10u);
    CHECK(0 == s32_g_ev_count, "need=2 时第 1 帧不触发");

    /* ---- 第 2 帧：触发 ---- */
    (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 20u);
    CHECK(1 == s32_g_ev_count, "第 2 帧触发");
    CHECK(1 == s32_g_ev_last, "回调参数为 1（有目标）");
    CHECK(20u == s_u64_g_ev_last_pts, "时间戳透传");

    /* ---- 持续有检出：不重复回调 ---- */
    for (i = 0; i < 5; i++)
    {
        (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 21u);
    }
    CHECK(1 == s32_g_ev_count, "持续检出期间不重复回调");

    /* ---- 静止 1 帧：idle=3 还不该复位 ---- */
    fill_marker(0x00);
    (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 30u);
    CHECK(1 == s32_g_ev_count, "idle=3 时第 1 帧静止不复位");

    /* ---- 再 2 帧静止：共 3 帧，触发复位 ---- */
    (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 31u);
    (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 32u);
    CHECK(2 == s32_g_ev_count, "静止 3 帧后复位");
    CHECK(0 == s32_g_ev_last, "回调参数为 0（无目标）");

    (void)npu_detector_get_stats(p, &st);
    CHECK(1u == st.u64_triggers, "统计：触发 1 次");
    CHECK(1u == st.u64_releases, "统计：复位 1 次");
    CHECK(0 == st.s32_state, "当前状态 0");

    npu_detector_destroy(p);
}

/* ================================================================
 * 用例 7：统计与边界
 * ================================================================ */

static void test_stats_and_api(void)
{
    npu_detector_t *p;
    npu_stats_t     st;
    npu_result_t    st_res;
    uint8_t         au8_small[100];

    printf("\n[stats / api robustness]\n");

    CHECK(-1 == npu_detector_notify_motion(NULL, 1), "notify(NULL) 应失败");
    CHECK(0 == npu_detector_is_armed(NULL), "is_armed(NULL) 返回 0");
    CHECK(-1 == npu_detector_feed(NULL, s_pu8_img, IN_W, IN_H, 0u),
          "feed(NULL) 应失败");
    CHECK(-1 == npu_detector_set_event_cb(NULL, on_event, NULL),
          "set_cb(NULL) 应失败");
    CHECK(-1 == npu_detector_set_threshold(NULL, 0.5f, 0.5f),
          "set_threshold(NULL) 应失败");
    CHECK(-1 == npu_detector_set_timing(NULL, 1, 1, 1),
          "set_timing(NULL) 应失败");
    CHECK(-1 == npu_detector_get_result(NULL, &st_res),
          "get_result(NULL) 应失败");
    CHECK(-1 == npu_detector_get_stats(NULL, &st), "get_stats(NULL) 应失败");

    p = npu_detector_create(FAKE_MODEL, IN_W, IN_H, NCLS);
    CHECK(NULL != p, "创建成功");

    CHECK(-1 == npu_detector_feed(p, NULL, IN_W, IN_H, 0u),
          "feed(rgb=NULL) 应失败");
    CHECK(-1 == npu_detector_feed(p, au8_small, 320u, 320u, 0u),
          "尺寸不符应失败");
    CHECK(-1 == npu_detector_get_result(p, NULL),
          "get_result(out=NULL) 应失败");
    CHECK(-1 == npu_detector_get_stats(p, NULL),
          "get_stats(out=NULL) 应失败");

    /* ---- 推理耗时统计 ---- */
    (void)npu_detector_set_event_cb(p, NULL, NULL);
    (void)npu_detector_notify_motion(p, 1);
    fill_marker(0xFF);
    (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 1u);
    (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 2u);

    (void)npu_detector_get_stats(p, &st);
    CHECK(2u == st.u64_frames, "统计：推理 2 帧");
    CHECK(st.u64_infer_us > 0u, "累计推理耗时 > 0（计时生效）");
    CHECK(st.u32_last_count == 1u, "最近一帧检出 1 个");
    CHECK(st.u32_last_max_conf_bp > 8900u,
          "最近最高置信度 ≈9000 万分比");

    npu_detector_destroy(p);
}

/* ================================================================
 * 用例 8：always 模式（调试开关）
 * ================================================================ */

static void test_always_mode(void)
{
    npu_detector_t *p;
    npu_stats_t     st;

    printf("\n[always mode]\n");

    CHECK(-1 == npu_detector_set_always(NULL, 1), "set_always(NULL) 应失败");

    p = npu_detector_create(FAKE_MODEL, IN_W, IN_H, NCLS);
    CHECK(NULL != p, "创建成功");
    (void)npu_detector_set_event_cb(p, NULL, NULL);
    (void)npu_detector_set_threshold(p, 0.35f, 0.45f);

    CHECK(0 == npu_detector_is_armed(p), "默认未 armed（没有 motion 触发）");

    /* 关键：不调 notify_motion，直接开 always 就应该 armed */
    CHECK(0 == npu_detector_set_always(p, 1), "开 always 成功");
    CHECK(1 == npu_detector_is_armed(p),
          "★ always 下无需 motion 触发即为 armed");

    /* 推理数十帧，armed 不应被耗尽（旧实现会递减到 0 后停摆）*/
    {
        int32_t i;

        fill_marker(0xFF);
        for (i = 0; i < 50; i++)
        {
            (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H,
                                    (uint64_t)i);
        }

        CHECK(1 == npu_detector_is_armed(p),
              "★ 跑 50 帧后仍然 armed（配额未被消耗）");

        (void)npu_detector_get_stats(p, &st);
        CHECK(50u == st.u64_frames, "统计：50 帧全部推理（没有跳过）");
    }

    /* 关掉 always：立刻回到未 armed（配额是 0，因为从没被 arm 过）*/
    CHECK(0 == npu_detector_set_always(p, 0), "关 always 成功");
    CHECK(0 == npu_detector_is_armed(p), "关闭后回到未 armed");

    CHECK(0u == npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 99u),
          "未 armed 时 feed 返回 0（静默跳过，不是错误）");
    (void)npu_detector_get_stats(p, &st);
    CHECK(50u == st.u64_frames, "★ 跳过的帧不计入统计");

    npu_detector_destroy(p);
}

/* ================================================================
 * 用例 9：坐标边界裁剪
 * ================================================================ */

static void test_clamp(void)
{
    npu_detector_t *p;
    npu_result_t    st;
    int32_t         i;

    printf("\n[clamp to input bounds]\n");

    p = npu_detector_create(FAKE_MODEL, IN_W, IN_H, NCLS);
    CHECK(NULL != p, "创建成功");
    (void)npu_detector_set_event_cb(p, NULL, NULL);
    (void)npu_detector_set_threshold(p, 0.35f, 0.45f);
    (void)npu_detector_set_always(p, 1);

    fill_marker(0x20);
    (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 0u);
    (void)npu_detector_get_result(p, &st);

    CHECK(2u == st.u32_count, "检出 2 个框（两个类别，不互相抑制）");

    for (i = 0; i < (int32_t)st.u32_count; i++)
    {
        char ac_msg[128];

        (void)snprintf(ac_msg, sizeof(ac_msg),
                       "box[%d] x1=%.0f 在 [0, %.0f] 内",
                       i, (double)st.ast_boxes[i].f32_x1, (double)IN_W);
        CHECK(st.ast_boxes[i].f32_x1 >= 0.0f, ac_msg);

        (void)snprintf(ac_msg, sizeof(ac_msg),
                       "box[%d] x2=%.0f 在 [0, %.0f] 内",
                       i, (double)st.ast_boxes[i].f32_x2, (double)IN_W);
        CHECK(st.ast_boxes[i].f32_x2 <= (float)IN_W, ac_msg);

        (void)snprintf(ac_msg, sizeof(ac_msg),
                       "box[%d] y1=%.0f 在 [0, %.0f] 内",
                       i, (double)st.ast_boxes[i].f32_y1, (double)IN_H);
        CHECK(st.ast_boxes[i].f32_y1 >= 0.0f, ac_msg);

        (void)snprintf(ac_msg, sizeof(ac_msg),
                       "box[%d] y2=%.0f 在 [0, %.0f] 内",
                       i, (double)st.ast_boxes[i].f32_y2, (double)IN_H);
        CHECK(st.ast_boxes[i].f32_y2 <= (float)IN_H, ac_msg);

        (void)snprintf(ac_msg, sizeof(ac_msg),
                       "box[%d] 裁剪后仍未退化为零面积", i);
        CHECK((st.ast_boxes[i].f32_x2 > st.ast_boxes[i].f32_x1) &&
              (st.ast_boxes[i].f32_y2 > st.ast_boxes[i].f32_y1), ac_msg);
    }

    CHECK(0u == npu_detector_feed(p, s_pu8_img, IN_W, IN_H, 1u),
          "再次 feed 成功（裁剪不影响后续推理）");
    CHECK(1u == npu_detector_is_armed(p),
          "★ always 下 feed 后仍 armed（配额未被消耗）");

    npu_detector_destroy(p);
}

/* ================================================================
 * 用例 10：armed 耗尽后必须清状态（板上实测发现的 bug）
 * ================================================================ */

static void test_armed_expiry_clears_state(void)
{
    npu_detector_t *p;
    npu_stats_t     st;
    npu_result_t    st_res;
    int32_t         k;

    printf("\n[armed expiry clears state]\n");

    /* ★ 这个 bug 的现象（板端日志）：
     *      npu: frames=821/1535(motion) armed=0 state=1 boxes=1
     *                                    ↑早停了  ↑却还说有目标
     *
     *   根因：状态机只在 feed() 里翻转，而 feed() 在 armed=0 时
     *   直接返回 ⇒ 最后一帧"有目标"的结论被永久保留，
     *   s32_npu_present 也一直是 1。下游（事件录像/告警）会以为
     *   画面里一直有人。 */

    p = npu_detector_create(FAKE_MODEL, IN_W, IN_H, NCLS);
    CHECK(NULL != p, "创建成功");
    (void)npu_detector_set_event_cb(p, on_event, NULL);
    (void)npu_detector_set_threshold(p, 0.35f, 0.45f);
    (void)npu_detector_set_timing(p, 4, 1, 1);   /* armed 小一点，好跑完 */

    s32_g_ev_count = 0;
    s32_g_ev_last  = -1;

    /* ---- 触发 + 检出目标 → state 应变 1 ---- */
    fill_marker(0xFF);
    (void)npu_detector_notify_motion(p, 1);
    for (k = 0; k < 4; k++)
    {
        (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, (uint64_t)k);
        (void)npu_detector_notify_motion(p, 1);      /* 持续续期 */
    }

    (void)npu_detector_get_stats(p, &st);
    CHECK(1 == st.s32_state, "★ 运动期间检出目标 → state=1");

    /* ---- 运动停止，配额走完 ---- */
    for (k = 0; k < 6; k++)
    {
        (void)npu_detector_feed(p, s_pu8_img, IN_W, IN_H, (uint64_t)k);
        (void)npu_detector_notify_motion(p, 0);      /* 不续期 */
    }

    (void)npu_detector_get_stats(p, &st);
    CHECK(0 == st.s32_armed_left, "配额已耗尽");
    CHECK(0 == npu_detector_is_armed(p), "已不再 armed");

    /* ---- ★ 关键断言：状态必须自己归零 ---- */
    CHECK(0 == st.s32_state,
          "★ armed 耗尽后 state 必须归 0（否则下游以为人一直在）");

    (void)npu_detector_get_result(p, &st_res);
    CHECK(0u == st_res.u32_count, "★ 结果快照也被清空（不留过期框）");

    CHECK(s32_g_ev_count >= 2,
          "★ 收到了 1->0 的回调（不是静默改字段）");
    CHECK(0 == s32_g_ev_last, "最后一次回调参数是 0");

    npu_detector_destroy(p);
}

/* ================================================================
 * main
 * ================================================================ */

int main(void)
{
    printf("=== npu_detector 单元测试（后端：fake_rknn 测试替身）===\n");
    printf("输入 %ux%u, %d 类, 默认 conf=%.2f iou=%.2f\n",
           (unsigned)IN_W, (unsigned)IN_H, NCLS,
           (double)NPU_CONF_THRESH_DEFAULT, (double)NPU_NMS_IOU_DEFAULT);

    s_pu8_img = (uint8_t *)malloc(IN_BYTES);
    if (NULL == s_pu8_img)
    {
        printf("malloc %u failed\n", (unsigned)IN_BYTES);
        return 2;
    }

    make_fake_model();

    test_create_destroy();
    test_armed_window();
    test_decode();
    test_nms();
    test_conf_threshold();
    test_state_machine();
    test_stats_and_api();
    test_always_mode();
    test_clamp();
    test_armed_expiry_clears_state();

    free(s_pu8_img);
    (void)remove(FAKE_MODEL);

    printf("\n=== %d/%d passed", s32_g_total - s32_g_failed, s32_g_total);
    if (s32_g_failed > 0)
    {
        printf(", \033[31m%d FAILED\033[0m\n", s32_g_failed);
        return 1;
    }
    printf(", \033[32mALL OK\033[0m\n");
    return 0;
}
