/**
 * @file    fake_rknn.c
 * @brief   RKNN C API 的【测试替身】—— 只在宿主机单元测试里用
 *
 * ================================================================
 * 为什么需要它
 * ================================================================
 * librknnrt.so 需要真实的 NPU 设备（/dev/rknpu）。在 x86 开发机上
 * rknn_init() 必然失败，于是 npu_detector_create() 返回 NULL，
 * 一个用例都跑不了。
 *
 * 而 npu_detector.c 里真正需要被测的是【适配逻辑】：
 *   · YOLOv8 解码（xywh → xyxy）
 *   · NMS（同类抑制、跨类不抑制）
 *   · 置信度阈值
 *   · armed / need / idle 状态机
 *   · 回调只在翻转时触发
 *
 * 这些跟 NPU 硬件毫无关系。所以用替身把 RKNN 那一层换掉，
 * 只替换硬件接口，算法逻辑仍是生产代码。
 *
 * ================================================================
 * 替身怎么决定输出
 * ================================================================
 * 不暴露额外的测试接口，而是【根据输入图像内容】决定输出 —— 这样
 * 测试代码构造图像就能控制行为，不需要 include 这个文件，
 * 也不会有"测试专用 API 泄漏到生产代码"的问题。
 *
 *   R 通道 == 0        → 输出 0 个框（静止/空场景）
 *   R 通道 == 0xFF     → 输出 1 个框，置信度 0.90，类别 0
 *   R 通道 == 0x80     → 输出 2 个框，类别都是 0，位置接近
 *                        （用来验 NMS 会不会去重）
 *   R 通道 == 0x40     → 输出 2 个框，类别 0 和 1，位置接近
 *   R 通道 == 0x20     → 输出 2 个框，都有一部分超出 640x640 边界
 *                        （用来验跨类不抑制）
 *   其它               → 输出 1 个框，置信度 0.50
 *
 * ★ 这些约定写在 npu_detector 的单测里作为夹具说明，
 *   生产代码完全不知道有这些约定。
 */

#include "rknn_api.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** 替身支持的输出形状（与真实 YOLOv8n-640 一致，便于对照） */
#define FAKE_IN_W       (640u)
#define FAKE_IN_H       (640u)
#define FAKE_NCLS       (5)
#define FAKE_NANCHORS   (8400u)

/** 替身上下文：记住形状与上一次的输入，供 rknn_run 使用 */
typedef struct
{
    int32_t   s32_inited;
    uint32_t  u32_in_w;
    uint32_t  u32_in_h;
    uint32_t  u32_ncls;
    uint32_t  u32_nanchors;
    uint8_t  *pu8_last_input;
    uint32_t  u32_last_size;
    float    *pf_bbox;      /**< [4, nanchors] */
    float    *pf_cls;       /**< [ncls, nanchors] */
} fake_ctx_t;

/* rknn_context 是 RGA 风格的句柄（void*），这里直接放结构体指针。
 * ★ 真实 API 里 rknn_context 是 uint64_t，但语义是"不透明句柄"，
 *   替身用地址当句柄完全符合契约。 */
static fake_ctx_t *as_ctx(rknn_context c)
{
    return (fake_ctx_t *)(uintptr_t)c;
}

/* ---------------------------------------------------------------- */

int rknn_init(rknn_context *context, void *model, uint32_t size,
              uint32_t flag, rknn_init_extend *extend)
{
    fake_ctx_t *p;

    (void)model;
    (void)flag;
    (void)extend;

    if ((NULL == context) || (0u == size))
    {
        return RKNN_ERR_PARAM_INVALID;
    }

    p = (fake_ctx_t *)calloc(1u, sizeof(*p));
    if (NULL == p)
    {
        return RKNN_ERR_MALLOC_FAIL;
    }

    p->u32_in_w     = FAKE_IN_W;
    p->u32_in_h     = FAKE_IN_H;
    p->u32_ncls     = FAKE_NCLS;
    p->u32_nanchors = FAKE_NANCHORS;

    p->pf_bbox = (float *)calloc(4u * FAKE_NANCHORS, sizeof(float));
    p->pf_cls  = (float *)calloc((size_t)FAKE_NCLS * FAKE_NANCHORS,
                                sizeof(float));
    if ((NULL == p->pf_bbox) || (NULL == p->pf_cls))
    {
        free(p->pf_bbox);
        free(p->pf_cls);
        free(p);
        return RKNN_ERR_MALLOC_FAIL;
    }

    p->s32_inited = 1;
    *context = (rknn_context)(uintptr_t)p;

    return RKNN_SUCC;
}

int rknn_destroy(rknn_context context)
{
    fake_ctx_t *p = as_ctx(context);

    if (NULL == p)
    {
        return RKNN_ERR_PARAM_INVALID;
    }
    free(p->pu8_last_input);
    free(p->pf_bbox);
    free(p->pf_cls);
    free(p);

    return RKNN_SUCC;
}

int rknn_query(rknn_context context, rknn_query_cmd cmd, void *info,
               uint32_t size)
{
    fake_ctx_t *p = as_ctx(context);

    (void)size;

    if ((NULL == p) || (NULL == info))
    {
        return RKNN_ERR_PARAM_INVALID;
    }

    switch (cmd)
    {
        case RKNN_QUERY_SDK_VERSION:
        {
            rknn_sdk_version *v = (rknn_sdk_version *)info;

            (void)snprintf(v->api_version, sizeof(v->api_version),
                           "fake-2.3.2");
            (void)snprintf(v->drv_version, sizeof(v->drv_version), "fake-0.9.8");
            return RKNN_SUCC;
        }

        case RKNN_QUERY_IN_OUT_NUM:
        {
            rknn_input_output_num *io = (rknn_input_output_num *)info;

            io->n_input  = 1u;
            io->n_output = 2u;      /* ★ 必须是 2：生产代码会拒绝单输出 */
            return RKNN_SUCC;
        }

        case RKNN_QUERY_INPUT_ATTR:
        {
            rknn_tensor_attr *a = (rknn_tensor_attr *)info;

            a->n_dims = 4u;
            a->dims[0] = 1u;
            a->dims[1] = p->u32_in_h;
            a->dims[2] = p->u32_in_w;
            a->dims[3] = 3u;
            a->n_elems = p->u32_in_w * p->u32_in_h * 3u;
            a->size    = a->n_elems;
            a->fmt     = RKNN_TENSOR_NHWC;
            a->type    = RKNN_TENSOR_UINT8;
            (void)snprintf(a->name, sizeof(a->name), "images");
            return RKNN_SUCC;
        }

        case RKNN_QUERY_OUTPUT_ATTR:
        {
            rknn_tensor_attr *a = (rknn_tensor_attr *)info;

            a->n_dims = 3u;
            a->dims[0] = 1u;
            if (0u == a->index)
            {
                a->dims[1]  = 4u;
                a->dims[2]  = p->u32_nanchors;
                a->n_elems  = 4u * p->u32_nanchors;
                a->type     = RKNN_TENSOR_FLOAT32;  /* want_float=1 后 */
                (void)snprintf(a->name, sizeof(a->name), "output_bbox");
            }
            else
            {
                a->dims[1]  = p->u32_ncls;
                a->dims[2]  = p->u32_nanchors;
                a->n_elems  = p->u32_ncls * p->u32_nanchors;
                a->type     = RKNN_TENSOR_FLOAT32;
                (void)snprintf(a->name, sizeof(a->name), "output_cls");
            }
            a->size = a->n_elems * 4u;
            return RKNN_SUCC;
        }

        default:
            return RKNN_ERR_PARAM_INVALID;
    }
}

int rknn_inputs_set(rknn_context context, uint32_t n_inputs,
                    rknn_input inputs[])
{
    fake_ctx_t *p = as_ctx(context);

    if ((NULL == p) || (NULL == inputs) || (0u == n_inputs))
    {
        return RKNN_ERR_PARAM_INVALID;
    }

    /* 保存一份输入，rknn_run 要根据它的内容决定输出 */
    free(p->pu8_last_input);
    p->pu8_last_input = (uint8_t *)malloc(inputs[0].size);
    if (NULL == p->pu8_last_input)
    {
        return RKNN_ERR_MALLOC_FAIL;
    }
    (void)memcpy(p->pu8_last_input, inputs[0].buf, inputs[0].size);
    p->u32_last_size = inputs[0].size;

    return RKNN_SUCC;
}

/**
 * @brief   根据输入内容生成输出
 * @note    约定见文件头。写法上刻意"不像"真实推理 ——
 *          替身不应该假装自己有检测能力，它只服务于状态机与解码测试。
 */
static void fake_generate(fake_ctx_t *p)
{
    const uint8_t u8_marker = (p->u32_last_size > 0u)
                            ? p->pu8_last_input[0] : 0u;

    (void)memset(p->pf_bbox, 0, 4u * p->u32_nanchors * sizeof(float));
    (void)memset(p->pf_cls, 0,
                 (size_t)p->u32_ncls * p->u32_nanchors * sizeof(float));

#define FAKE_PUT_BOX(idx, cx, cy, w, h, cls, conf)                          \
    do {                                                                    \
        p->pf_bbox[0u * p->u32_nanchors + (idx)] = (cx);                    \
        p->pf_bbox[1u * p->u32_nanchors + (idx)] = (cy);                    \
        p->pf_bbox[2u * p->u32_nanchors + (idx)] = (w);                     \
        p->pf_bbox[3u * p->u32_nanchors + (idx)] = (h);                     \
        p->pf_cls[(size_t)(cls) * p->u32_nanchors + (idx)] = (conf);        \
    } while (0)

    switch (u8_marker)
    {
        case 0x00:      /* 空场景：无目标 */
            break;

        case 0xFF:      /* 1 个高置信框 */
            FAKE_PUT_BOX(100u, 320.0f, 320.0f, 100.0f, 200.0f, 0, 0.90f);
            break;

        case 0x80:      /* 2 个同类框，位置几乎重合 -> 应被 NMS 去成 1 个 */
            FAKE_PUT_BOX(100u, 320.0f, 320.0f, 100.0f, 200.0f, 0, 0.90f);
            FAKE_PUT_BOX(101u, 322.0f, 321.0f, 100.0f, 200.0f, 0, 0.70f);
            break;

        case 0x40:      /* 2 个不同类的框，位置重合 -> 不应互相抑制 */
            FAKE_PUT_BOX(100u, 320.0f, 320.0f, 100.0f, 200.0f, 0, 0.90f);
            FAKE_PUT_BOX(101u, 320.0f, 320.0f, 100.0f, 200.0f, 1, 0.80f);
            break;

        case 0x20:      /* ★ 框越过画面边界 -> 应被裁到 0..640 / 0..640
                         *
                         *   这是真实模型的行为：YOLOv8 的框是回归出来的，
                         *   不保证落在输入尺寸内。板上实测出现过
                         *   x2=646（输入宽 640）。
                         *
                         *   中心 (636, 620)、宽 100 高 200
                         *   => 原始 x2 = 686, y2 = 720，两侧都越界。
                         *   左/上侧也要测：中心 (10, 20) 会让 x1=-40。*/
            FAKE_PUT_BOX(100u, 636.0f, 620.0f, 100.0f, 200.0f, 0, 0.90f);
            FAKE_PUT_BOX(101u, 10.0f, 20.0f, 100.0f, 200.0f, 1, 0.85f);
            break;

        default:        /* 低置信框，用于测阈值 */
            FAKE_PUT_BOX(100u, 320.0f, 320.0f, 100.0f, 200.0f, 0, 0.50f);
            break;
    }

#undef FAKE_PUT_BOX
}

int rknn_run(rknn_context context, rknn_run_extend *extend)
{
    fake_ctx_t *p = as_ctx(context);

    (void)extend;

    if ((NULL == p) || (0 == p->s32_inited))
    {
        return RKNN_ERR_PARAM_INVALID;
    }

    fake_generate(p);

    return RKNN_SUCC;
}

int rknn_outputs_get(rknn_context context, uint32_t n_outputs,
                     rknn_output outputs[], rknn_output_extend *extend)
{
    fake_ctx_t *p = as_ctx(context);

    (void)extend;

    if ((NULL == p) || (NULL == outputs) || (n_outputs < 2u))
    {
        return RKNN_ERR_PARAM_INVALID;
    }

    /* ★ 模拟真实语义：调用方要 n_outputs 个，就一次给全。
     *   index 决定给哪个张量 —— 与 rknn_npu 的约定一致。 */
    {
        uint32_t k;

        for (k = 0u; k < n_outputs; k++)
        {
            if (0u == outputs[k].index)
            {
                outputs[k].size = 4u * p->u32_nanchors * sizeof(float);
                outputs[k].buf  = malloc(outputs[k].size);
                if (NULL != outputs[k].buf)
                {
                    (void)memcpy(outputs[k].buf, p->pf_bbox,
                                 outputs[k].size);
                }
            }
            else
            {
                outputs[k].size = (uint32_t)p->u32_ncls * p->u32_nanchors *
                                  sizeof(float);
                outputs[k].buf  = malloc(outputs[k].size);
                if (NULL != outputs[k].buf)
                {
                    (void)memcpy(outputs[k].buf, p->pf_cls,
                                 outputs[k].size);
                }
            }
        }
    }

    return RKNN_SUCC;
}

int rknn_outputs_release(rknn_context context, uint32_t n_outputs,
                         rknn_output outputs[])
{
    uint32_t k;

    (void)context;

    if (NULL == outputs)
    {
        return RKNN_ERR_PARAM_INVALID;
    }

    /* 替身里 buf 是 malloc 出来的，必须释放 —— 与真实 API 的
     * "want_float=1 时由 rknn_outputs_release 释放"语义一致。 */
    for (k = 0u; k < n_outputs; k++)
    {
        free(outputs[k].buf);
        outputs[k].buf  = NULL;
        outputs[k].size = 0u;
    }

    return RKNN_SUCC;
}
