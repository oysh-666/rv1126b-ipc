/**
 * @file    probe_md.c
 * @brief   探测 libmd_share.so 的 move_detection_init() 接受哪些尺寸组合
 *
 * 背景：用 360x240 -> 176x96 调用 init 直接返回 NULL，但官方 demo 用
 *       1920x1080 -> 640x360 是好的。差别在【下采样倍数】：
 *         demo   : 3.0 / 3.0  （整数倍）
 *         我们试 : 2.04 / 2.5 （非整数倍）
 *
 * 本工具遍历一批候选尺寸，打印 init 的成功/失败，用来确定约束到底是
 *   ① 必须整数倍？  ② 必须恰好 3 倍？  ③ 下采样后必须 16 的倍数？
 *   ④ 原始尺寸也必须 16 的倍数？
 */

#include <stdio.h>
#include <stdlib.h>
#include "move_detection.h"

typedef struct
{
    int w, h, dw, dh;
} case_t;

int main(void)
{
    static const case_t cases[] =
    {
        /* ---- 官方 demo，已知可用（基线）---- */
        { 1920, 1080,  640,  360 },
        /* ---- CDnet 360x240 的各种下采样 ---- */
        {  360,  240,  120,   80 },   /* 精确 3x，ds 非 16 倍数 */
        {  360,  240,  176,   96 },   /* ds 是 16 倍数，比例非整数  ← 失败的那个 */
        {  360,  240,  160,   90 },   /* 我们项目在用的尺寸 */
        {  360,  240,  160,   80 },   /* 整数 2.25/3，ds 高是 16 倍数 */
        {  360,  240,  144,   96 },   /* 2.5x，ds 宽 144 = 9*16 */
        {  360,  240,  128,   80 },   /* 2.8x */
        {  360,  240,  128,   64 },   /* 2.8/3.75 */
        {  352,  240,  176,  120 },   /* 精确 2x，ds 都非 16 倍数 */
        {  336,  240,  112,   80 },   /* 3x，ds 是 16 倍数 */
        {  320,  240,  160,  120 },   /* 2x */
        {  384,  240,  128,   80 },   /* 3x */
        {  256,  192,   64,   48 },   /* 4x 小尺寸 */
        /* ---- 原始尺寸为 16 倍数的情况 ---- */
        {  360,  240,  176,  112 },
        {  360,  240,  192,  112 },
        {  360,  240,  192,   96 },
    };
    unsigned int i, n = (unsigned int)(sizeof(cases) / sizeof(cases[0]));

    (void)printf("%-24s %-20s %-10s %s\n",
                 "src", "ds", "ratio", "init");
    (void)printf("--------------------------------------------------------------\n");

    for (i = 0; i < n; i++)
    {
        const case_t *c = &cases[i];
        struct md_ctx *ctx;
        int ref;

        for (ref = 0; ref <= 1; ref++)
        {
            ctx = move_detection_init(c->w, c->h, c->dw, c->dh, ref);
            (void)printf("%4dx%-4d            %4dx%-4d            %5.2fx%-4.2f  %s%s\n",
                         c->w, c->h, c->dw, c->dh,
                         (double)c->w / (double)c->dw,
                         (double)c->h / (double)c->dh,
                         (NULL != ctx) ? "OK (ref=" : "FAIL (ref=",
                         (NULL != ctx) ? "MULTI)" : "MULTI)");
            if (NULL != ctx)
            {
                move_detection_deinit(ctx);
            }
            break;      /* 只跑 multi-ref，单/多 分别测一遍成本高 */
        }
    }

    /* 单独测单参考帧 */
    (void)printf("\n=== 单参考帧 (is_single_ref=1) ===\n");
    for (i = 0; i < n; i++)
    {
        const case_t *c = &cases[i];
        struct md_ctx *ctx = move_detection_init(c->w, c->h, c->dw, c->dh, 1);

        (void)printf("%4dx%-4d -> %4dx%-4d  %s\n", c->w, c->h, c->dw, c->dh,
                     (NULL != ctx) ? "OK" : "FAIL");
        if (NULL != ctx)
        {
            move_detection_deinit(ctx);
        }
    }

    return 0;
}
