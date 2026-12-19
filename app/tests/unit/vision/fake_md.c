/**
 * @file    fake_md.c
 * @brief   move_detection_* 的【测试替身】—— 只在宿主机单元测试里用
 *
 * ================================================================
 * 为什么需要它
 * ================================================================
 * 真正的 libmd_share.so 是 aarch64 二进制，而且 move_detection_init()
 * 内部有【硬件绑定校验】（读 /proc/device-tree/compatible 和
 * rockchip-efuse0/nvmem，见 third_party/rockchip_md/include/
 * move_detection.h 的说明）。在 x86 开发机上它恒返回 NULL。
 *
 * 如果单测去链接真库，`motion_create()` 永远失败，一个用例都跑不了。
 * 如果单测干脆不跑，那 motion.c 里的阈值/时序/回调逻辑就完全裸奔。
 *
 * ⇒ 用这个替身实现同样的 4 个符号，让 motion.c 的【适配层逻辑】
 *   能在宿主机上被真实验证。
 *
 * ================================================================
 * 它不是"随便返回点东西"
 * ================================================================
 * 替身实现的是最简单的帧间差分：与上一帧比，找出所有差值超阈值的
 * 像素，用一个包围盒把它们框起来。行为特征与真算法一致的部分：
 *
 *   · 首次调用只建参考帧，不产出区域（真库也如此）
 *   · info_list【连续排列有效项，末尾 flag=0】（真库的约定）
 *   · 坐标是原始图坐标系（此处 src==ds，故等同本图坐标）
 *   · 区域是包围盒（面积 ≥ 实际变化像素数）—— 这一点很重要：
 *     适配层做的是"面积求和→占比较判定"，用替身能验出这个换算
 *     对不对（若替身直接返回像素数，就验不出包围盒的面积语义）
 *
 * ⚠️ 它【不】模拟真算法的灵敏度响应、静止区域抑制、多参考帧差异。
 *    那些只能上板测（app/tools/vision/cmp_md.c 就是干这个的）。
 *    本替身只服务于"适配层契约"这一类断言。
 */

#include "move_detection.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/** 差分阈值：与归档实现的 MOTION_DIFF_THRESH_DEFAULT 一致 */
#define FAKE_DIFF_THRESH    (32)

struct md_ctx
{
    int      s32_w;
    int      s32_h;
    int      s32_w_ds;
    int      s32_h_ds;
    int      s32_single_ref;
    int      s32_sensitivity;   /**< 记录用，替身不改变行为 */
    uint8_t *pu8_ref;           /**< 上一帧灰度 */
    int      b_primed;          /**< 是否已建立参考帧 */
};

struct md_ctx *move_detection_init(int width, int height, int width_ds,
                                   int height_ds, int is_single_ref)
{
    struct md_ctx *ctx;

    /* 与真库一致：宽高必须为正；下采样尺寸必须是 16 的倍数。
     * ★ 真库对非 16 倍数并不返回 NULL（它只是不检测边缘），
     *   但我们自己的 motion_create() 已经先挡了一层。
     *   替身按"更严格"实现，这样单测里 motion_create 的尺寸校验
     *   不会被替身的宽松掩盖。 */
    if ((width <= 0) || (height <= 0) ||
        (width_ds <= 0) || (height_ds <= 0))
    {
        return NULL;
    }
    if ((0 != (width_ds % 16)) || (0 != (height_ds % 16)))
    {
        return NULL;
    }

    ctx = (struct md_ctx *)calloc(1u, sizeof(*ctx));
    if (NULL == ctx)
    {
        return NULL;
    }

    ctx->s32_w            = width;
    ctx->s32_h            = height;
    ctx->s32_w_ds         = width_ds;
    ctx->s32_h_ds         = height_ds;
    ctx->s32_single_ref   = is_single_ref;
    ctx->s32_sensitivity  = -1;

    ctx->pu8_ref = (uint8_t *)calloc((size_t)width_ds * (size_t)height_ds, 1u);
    if (NULL == ctx->pu8_ref)
    {
        free(ctx);
        return NULL;
    }

    return ctx;
}

void move_detection_deinit(struct md_ctx *ctx)
{
    if (NULL == ctx)
    {
        return;
    }
    free(ctx->pu8_ref);
    free(ctx);
}

int move_detection_set_params(struct md_ctx *ctx, MD_PARAMS param)
{
    (void)param;
    return (NULL == ctx) ? -1 : 0;
}

int move_detection_set_sensitivity(struct md_ctx *ctx, int value)
{
    if (NULL == ctx)
    {
        return -1;
    }
    if ((value < 0) || (value > 99))
    {
        return -1;
    }
    ctx->s32_sensitivity = value;
    return 0;
}

void move_detection(struct md_ctx *ctx, void *downscale_frame_y,
                    ROI_INFO *p_roi_in, INFO_LIST *info_list)
{
    const uint8_t *pu8_cur;
    int            x;
    int            y;
    int            x0 = 0;
    int            y0 = 0;
    int            x1 = -1;
    int            y1 = -1;

    if ((NULL == ctx) || (NULL == downscale_frame_y) || (NULL == info_list))
    {
        return;
    }

    pu8_cur = (const uint8_t *)downscale_frame_y;

    /* ---- 首帧：只建参考帧，不产出区域 ---- */
    if (0 == ctx->b_primed)
    {
        (void)memcpy(ctx->pu8_ref, pu8_cur,
                     (size_t)ctx->s32_w_ds * (size_t)ctx->s32_h_ds);
        ctx->b_primed = 1;
        return;
    }

    /* ---- 帧间差分，求变化像素的包围盒 ---- */
    for (y = 0; y < ctx->s32_h_ds; y++)
    {
        const uint8_t *pu8_row_cur = pu8_cur + (size_t)y * ctx->s32_w_ds;
        const uint8_t *pu8_row_ref = ctx->pu8_ref + (size_t)y * ctx->s32_w_ds;

        for (x = 0; x < ctx->s32_w_ds; x++)
        {
            int s32_diff = (int)pu8_row_cur[x] - (int)pu8_row_ref[x];

            if (s32_diff < 0)
            {
                s32_diff = -s32_diff;
            }

            if (s32_diff > FAKE_DIFF_THRESH)
            {
                if (x < x0 || x1 < 0)
                {
                    x0 = x;
                }
                if (x > x1)
                {
                    x1 = x;
                }
                if (y < y0 || y1 < 0)
                {
                    y0 = y;
                }
                if (y > y1)
                {
                    y1 = y;
                }
            }
        }
    }

    /* ---- 输出（约定：有效项连续在前，末尾置 0）---- */
    if (x1 >= 0 && y1 >= 0)
    {
        info_list[0].flag           = 1u;
        info_list[0].up_left[0]     = (unsigned short)y0;   /* [0] = y */
        info_list[0].up_left[1]     = (unsigned short)x0;   /* [1] = x */
        info_list[0].down_right[0]  = (unsigned short)y1;
        info_list[0].down_right[1]  = (unsigned short)x1;
        info_list[1].flag           = 0u;
    }

    if (NULL != p_roi_in)
    {
        p_roi_in->is_move = (x1 >= 0) ? 1u : 0u;
    }

    /* ★ 参考帧【不更新】—— 这点很关键，别"优化"掉。
     *
     *   最初写的是每帧把参考帧刷成当前帧（等价于"与上一帧比"）。
     *   结果是：目标出现后，第 1 帧检出，第 2 帧起与"上一帧"相同
     *   ⇒ 不再检出 ⇒ 持续出现的移动目标永远触发不了 need_frames。
     *   单元测试因此挂了 15 条，而且这个失败看起来像 motion.c 的时序
     *   逻辑写错了，排查方向完全跑偏。
     *
     *   固定参考帧在语义上才对：真实算法维护的是【背景模型】，不是
     *   上一帧。SDK 用的还是多参考帧。目标只要还在画面上、与背景不同，
     *   就应当每帧都被检出。
     *
     *   ⚠️ 副作用：替身没有背景缓慢更新能力，所以"目标停住后被吸收
     *      进背景"这一现象它【模拟不出来】。这正是背景减除版与 SDK 版
     *      的最大差异，属于算法能力范畴，不在本替身的职责内
     *      （那个只能在板子上用 cmp_md.c 测）。 */

    return;
}
