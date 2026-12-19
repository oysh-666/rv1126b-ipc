/**
 * @file    npu_detector.c
 * @brief   NPU 目标检测（YOLOv8/RKNN）实现
 * @author  oysh
 * @date    2026-11-15
 *
 * ================================================================
 * 为什么这个文件里有一套手写的 NMS
 * ================================================================
 * RKNN 只负责"算"，不负责"解"。YOLOv8 的原始输出是
 *
 *     output_bbox [1, 4, 8400]   中心点 x,y + 宽高（单位：输入像素）
 *     output_cls  [1, 5, 8400]   各类别概率（已 sigmoid）
 *
 * 8400 个候选框里有用的通常只有几个，必须自己解码 + NMS。
 * 这段逻辑在 SDK 的 demo 里是 RKNNDemoPostProcess（C++），
 * 依赖 OpenCV。这里用纯 C 重写，理由：
 *   · project 已经有自己的构建体系，不引 C++
 *   · NMS 只有几十行，依赖 OpenCV 不划算
 *   · 可单测（配合 tests/unit/vision/fake_rknn.c）
 *
 * ================================================================
 * ★★ 为什么强制要求双输出模型
 * ================================================================
 * 这不是洁癖，是硬性正确性要求。YOLOv8 若保留单输出
 * [1, 9, 8400]，RKNN 的 int8 量化会给整个张量【一个】scale：
 *
 *     为了让 bbox 的 0~640 坐标不失真 → scale ≈ 2.693
 *     类别分数 0~1 → 只有 0.37 个 int8 级差 → 全部舍入成 0
 *
 * 实测后果：ONNX 侧最高类别分 0.911，RKNN int8 侧全 0.000，
 * 解码后一个框都检不出 —— 而且【不报任何错】。
 *
 * 拆成两个张量后各自取 scale（cls 得到 0.0038），精度恢复到
 * 余弦 0.9938。详见 third_party/rockchip_rknn/README.md。
 */

#include "lib/vision/npu/npu_detector.h"
#include "lib/log/cam_log.h"

#include "rknn_api.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ================================================================
 * 内部结构
 * ================================================================ */

struct npu_detector_t
{
    /* ---- 模型 ---- */
    rknn_context        ctx;
    uint32_t            u32_in_w;
    uint32_t            u32_in_h;
    int32_t             s32_ncls;
    uint32_t            u32_nanchors;   /**< 8400（640 输入时）*/
    uint32_t            u32_n_out;      /**< 输出张量个数（应为 2）*/
    int32_t             b_split_output; /**< 1 = 双输出（正确形态）*/

    rknn_tensor_attr   *past_out_attr;
    rknn_output        *past_out;

    /* ---- 可调参数 ---- */
    float               f32_conf_thresh;
    float               f32_nms_iou;
    int32_t             s32_armed_frames;
    int32_t             s32_need_frames;
    int32_t             s32_idle_frames;

    /* ---- 触发 ---- */
    /* ★ 用原子量：notify_motion 从 motion 线程调用，
     *   feed 在 NPU 线程读 —— 跨线程，必须是原子操作。 */
    atomic_int          i_armed_left;   /**< >0 表示还在触发窗口内 */
    atomic_int          i_always;       /**< 非 0：忽略 armed，每帧都推理 */

    /* ---- 运行态（只在 NPU 线程访问）---- */
    int32_t             s32_hit_frames;     /**< 连续检出帧数 */
    int32_t             s32_miss_frames;    /**< 连续未检出帧数 */
    int32_t             s32_state;          /**< 人类存在状态 0/1 */

    /* ---- 回调 ---- */
    npu_event_fn        fn_event;
    void               *p_event_ctx;

    /* ---- 结果与统计 ---- */
    npu_result_t        st_result;
    npu_stats_t         st_stats;
};

/* ================================================================
 * 小工具
 * ================================================================ */

/** 单调时钟（微秒）。用于统计推理耗时。 */
static uint64_t now_us(void)
{
    struct timespec ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000);
}

/** 读整个文件到堆。模型 5MB 左右，不用 mmap 是为了跨文件系统通用。 */
static uint8_t *read_file(const char *str_path, size_t *p_size)
{
    FILE    *f;
    uint8_t *pu8_buf;
    long     l_size;

    f = fopen(str_path, "rb");
    if (NULL == f)
    {
        CAM_LOG("open model '%s' failed: %s", str_path, strerror(errno));
        return NULL;
    }
    if ((0 != fseek(f, 0, SEEK_END)) || ((l_size = ftell(f)) <= 0) ||
        (0 != fseek(f, 0, SEEK_SET)))
    {
        CAM_LOG("seek '%s' failed", str_path);
        (void)fclose(f);
        return NULL;
    }

    pu8_buf = (uint8_t *)malloc((size_t)l_size);
    if (NULL == pu8_buf)
    {
        CAM_LOG("malloc %ld bytes failed", l_size);
        (void)fclose(f);
        return NULL;
    }
    if ((size_t)l_size != fread(pu8_buf, 1u, (size_t)l_size, f))
    {
        CAM_LOG("short read on '%s'", str_path);
        free(pu8_buf);
        (void)fclose(f);
        return NULL;
    }

    (void)fclose(f);
    *p_size = (size_t)l_size;
    return pu8_buf;
}

/* ================================================================
 * YOLOv8 解码
 * ================================================================ */

/** 一个候选框的中间表示，用于排序与 NMS */
typedef struct
{
    float   f32_x1;
    float   f32_y1;
    float   f32_x2;
    float   f32_y2;
    float   f32_conf;
    int32_t s32_class;
} cand_t;

static float cand_iou(const cand_t *a, const cand_t *b)
{
    float f32_x1 = (a->f32_x1 > b->f32_x1) ? a->f32_x1 : b->f32_x1;
    float f32_y1 = (a->f32_y1 > b->f32_y1) ? a->f32_y1 : b->f32_y1;
    float f32_x2 = (a->f32_x2 < b->f32_x2) ? a->f32_x2 : b->f32_x2;
    float f32_y2 = (a->f32_y2 < b->f32_y2) ? a->f32_y2 : b->f32_y2;
    float f32_w  = f32_x2 - f32_x1;
    float f32_h  = f32_y2 - f32_y1;

    if ((f32_w <= 0.0f) || (f32_h <= 0.0f))
    {
        return 0.0f;
    }

    {
        float f32_inter = f32_w * f32_h;
        float f32_a1    = (a->f32_x2 - a->f32_x1) * (a->f32_y2 - a->f32_y1);
        float f32_a2    = (b->f32_x2 - b->f32_x1) * (b->f32_y2 - b->f32_y1);
        float f32_union = f32_a1 + f32_a2 - f32_inter;

        return (f32_union > 0.0f) ? (f32_inter / f32_union) : 0.0f;
    }
}

/** 置信度降序（插入排序：候选数通常 < 100，比 qsort 更省）*/
static void sort_cands(cand_t *past, uint32_t u32_n)
{
    uint32_t i;
    uint32_t j;

    for (i = 1u; i < u32_n; i++)
    {
        cand_t st_key = past[i];

        j = i;
        while ((j > 0u) && (past[j - 1u].f32_conf < st_key.f32_conf))
        {
            past[j] = past[j - 1u];
            j--;
        }
        past[j] = st_key;
    }
}

/**
 * @brief   YOLOv8 输出解码：候选框筛选 + 排序 + NMS
 * @return  有效框数
 *
 * ★ 为什么按类分别做 NMS：
 *   同一位置"人"和"包"重叠是正常的，跨类抑制会把它们吃掉一个。
 *   Ultralytics 默认也是按类做（agnostic=False）。
 *
 * ★ 候选数组用定长而不是动态分配：8400 个 anchor 里超过阈值的
 *   通常只有几十个。给 512 的上限足够，且彻底避免实时线程里 malloc。
 *   极端情况（阈值调到 0.01）会截断，这时日志会提示。
 */
static uint32_t decode_yolov8(const float *past_bbox, const float *past_cls,
                              int32_t s32_ncls, uint32_t u32_nanchors,
                              float f32_conf_thresh, float f32_nms_iou,
                              float f32_max_x, float f32_max_y,
                              npu_box_t *past_boxes, uint32_t u32_max_boxes,
                              int32_t *pb_truncated)
{
    enum { CAND_MAX = 512 };
    cand_t   ast_cand[CAND_MAX];
    uint32_t u32_ncand = 0u;
    uint32_t u32_i;

    if (NULL != pb_truncated)
    {
        *pb_truncated = 0;
    }

    /* ---- ① 逐 anchor 找最高分类别，过阈值就留下 ---- */
    for (u32_i = 0u; u32_i < u32_nanchors; u32_i++)
    {
        float   f32_best = past_cls[u32_i];     /* 先取 cls 0 */
        int32_t s32_best = 0;
        int32_t c;
        cand_t  st_c;

        /* ★★ 索引方式：YOLOv8 输出是 [1, 4+ncls, N]，
         *    即【channel-major】—— 同一类的所有 anchor 连续排在一起。
         *    所以类别 c 的第 i 个 anchor 在  cls[c * N + i]。
         *
         *    ⚠️ 曾经写成 cls[i * ncls + c]（anchor-major），
         *       看起来"更自然"，但那是 Python 里
         *       tensor[i, :].tolist() 才有的视角。写成那样时
         *       读到的全是别的通道的值，现象是"检出的框忽有忽无"，
         *       而且不同 marker 的表现还不一样，极难查。 */
        for (c = 1; c < s32_ncls; c++)
        {
            float f32_v = past_cls[(size_t)c * u32_nanchors + u32_i];

            if (f32_v > f32_best)
            {
                f32_best = f32_v;
                s32_best = c;
            }
        }

        if (f32_best < f32_conf_thresh)
        {
            continue;
        }

        if (u32_ncand >= CAND_MAX)
        {
            if (NULL != pb_truncated)
            {
                *pb_truncated = 1;
            }
            break;
        }

        /* bbox 是 [4, nanchors] 布局：cx, cy, w, h */
        {
            float f32_cx = past_bbox[0u * u32_nanchors + u32_i];
            float f32_cy = past_bbox[1u * u32_nanchors + u32_i];
            float f32_w  = past_bbox[2u * u32_nanchors + u32_i];
            float f32_h  = past_bbox[3u * u32_nanchors + u32_i];
            float f32_hw = f32_w * 0.5f;
            float f32_hh = f32_h * 0.5f;

            st_c.f32_x1    = f32_cx - f32_hw;
            st_c.f32_y1    = f32_cy - f32_hh;
            st_c.f32_x2    = f32_cx + f32_hw;
            st_c.f32_y2    = f32_cy + f32_hh;

            /* ★ 裁到画面边界。
             *
             *   YOLOv8 的框是"回归出来的"，不保证落在输入尺寸内 ——
             *   目标贴边或有部分在画面外时，x2 会大于模型输入宽
             *   （实测 1080p 的 640x640 letterbox 跑出过 x2=646）。
             *
             *   不裁的话，下游换算回原图坐标会算出画面外的点，
             *   画框、裁剪 ROI、上报事件都会跟着越界。
             *
             *   ★ 裁的是对角点，不是直接改宽高 —— 这样即使框一半
             *     在外，留下的也是可见的那一半，而不是整体缩小。*/
            if (st_c.f32_x1 < 0.0f) { st_c.f32_x1 = 0.0f; }
            if (st_c.f32_y1 < 0.0f) { st_c.f32_y1 = 0.0f; }
            if (st_c.f32_x2 > f32_max_x) { st_c.f32_x2 = f32_max_x; }
            if (st_c.f32_y2 > f32_max_y) { st_c.f32_y2 = f32_max_y; }
        }
        st_c.f32_conf  = f32_best;
        st_c.s32_class = s32_best;

        /* 丢掉 NaN / 负尺寸这类坏框。量化异常时会出现，
         * 不滤的话 NMS 的排序会被 NaN 搞乱（NaN 比较全 false）。*/
        if (!((st_c.f32_x2 > st_c.f32_x1) && (st_c.f32_y2 > st_c.f32_y1)))
        {
            continue;
        }

        ast_cand[u32_ncand] = st_c;
        u32_ncand++;
    }

    if (0u == u32_ncand)
    {
        return 0u;
    }

    sort_cands(ast_cand, u32_ncand);

    /* ---- ② 贪心 NMS（同类才互相抑制）---- */
    {
        uint8_t  au8_alive[CAND_MAX];
        uint32_t u32_kept = 0u;

        (void)memset(au8_alive, 1, sizeof(au8_alive));

        for (u32_i = 0u; (u32_i < u32_ncand) && (u32_kept < u32_max_boxes);
             u32_i++)
        {
            uint32_t u32_j;

            if (0u == au8_alive[u32_i])
            {
                continue;
            }

            past_boxes[u32_kept].f32_x1     = ast_cand[u32_i].f32_x1;
            past_boxes[u32_kept].f32_y1     = ast_cand[u32_i].f32_y1;
            past_boxes[u32_kept].f32_x2     = ast_cand[u32_i].f32_x2;
            past_boxes[u32_kept].f32_y2     = ast_cand[u32_i].f32_y2;
            past_boxes[u32_kept].f32_conf   = ast_cand[u32_i].f32_conf;
            past_boxes[u32_kept].s32_class  = ast_cand[u32_i].s32_class;
            u32_kept++;

            for (u32_j = u32_i + 1u; u32_j < u32_ncand; u32_j++)
            {
                if (0u == au8_alive[u32_j])
                {
                    continue;
                }
                if (ast_cand[u32_j].s32_class != ast_cand[u32_i].s32_class)
                {
                    continue;
                }
                if (cand_iou(&ast_cand[u32_i], &ast_cand[u32_j]) > f32_nms_iou)
                {
                    au8_alive[u32_j] = 0u;
                }
            }
        }

        return u32_kept;
    }
}

/* ================================================================
 * 生命周期
 * ================================================================ */

npu_detector_t *npu_detector_create(const char *str_model_path,
                                    uint32_t u32_in_w, uint32_t u32_in_h,
                                    int32_t s32_ncls)
{
    npu_detector_t         *pst_npu;
    uint8_t                *pu8_model = NULL;
    size_t                  st_model_size = 0u;
    rknn_input_output_num   st_io;
    rknn_sdk_version        st_ver;
    int32_t                 s32_ret;

    if ((NULL == str_model_path) || (0u == u32_in_w) || (0u == u32_in_h) ||
        (s32_ncls <= 0))
    {
        CAM_LOG("invalid params: path=%p %ux%u ncls=%d",
                (const void *)str_model_path, u32_in_w, u32_in_h, s32_ncls);
        return NULL;
    }

    pu8_model = read_file(str_model_path, &st_model_size);
    if (NULL == pu8_model)
    {
        return NULL;
    }

    pst_npu = (npu_detector_t *)calloc(1u, sizeof(*pst_npu));
    if (NULL == pst_npu)
    {
        CAM_LOG("calloc failed");
        free(pu8_model);
        return NULL;
    }

    /* ---- rknn_init ---- */
    s32_ret = rknn_init(&pst_npu->ctx, pu8_model, (uint32_t)st_model_size,
                        0, NULL);
    free(pu8_model);
    pu8_model = NULL;
    if (s32_ret < 0)
    {
        /* 两类原因，日志要能区分：
         *   -1~ 一般是没有 NPU 设备（非 RK 平台）
         *   其他  驱动版本不匹配 / 内存不足 */
        CAM_LOG("rknn_init failed: %d (no NPU device, or driver mismatch)",
                s32_ret);
        free(pst_npu);
        return NULL;
    }

    (void)memset(&st_ver, 0, sizeof(st_ver));
    if (0 <= rknn_query(pst_npu->ctx, RKNN_QUERY_SDK_VERSION, &st_ver,
                        sizeof(st_ver)))
    {
        CAM_LOG("rknn api=%s driver=%s", st_ver.api_version,
                st_ver.drv_version);
    }

    /* ---- 输入输出 ---- */
    (void)memset(&st_io, 0, sizeof(st_io));
    s32_ret = rknn_query(pst_npu->ctx, RKNN_QUERY_IN_OUT_NUM, &st_io,
                         sizeof(st_io));
    if (s32_ret < 0)
    {
        CAM_LOG("query in/out num failed: %d", s32_ret);
        goto fail_ctx;
    }

    pst_npu->u32_n_out      = st_io.n_output;
    pst_npu->b_split_output = (2u == st_io.n_output) ? 1 : 0;

    if (0 == pst_npu->b_split_output)
    {
        /* ★ 这不是"兼容性警告"，是硬性错误。
         *   单输出模型在 int8 下 cls 通道必然全零（见文件头说明），
         *   跑起来会"能出结果但永远检不到东西"，比启动失败更难查。
         *   宁可在创建时拒绝。 */
        CAM_LOG("model has %u output(s), but 2 are required "
                "(output_bbox + output_cls). A single-output YOLOv8 model "
                "gets all-zero class scores after int8 quantization. "
                "Run tools/vision/split_yolov8_output.py first.",
                st_io.n_output);
        goto fail_ctx;
    }

    pst_npu->past_out_attr = (rknn_tensor_attr *)calloc(st_io.n_output,
                                                        sizeof(rknn_tensor_attr));
    pst_npu->past_out      = (rknn_output *)calloc(st_io.n_output,
                                                   sizeof(rknn_output));
    if ((NULL == pst_npu->past_out_attr) || (NULL == pst_npu->past_out))
    {
        CAM_LOG("calloc %u outputs failed", st_io.n_output);
        goto fail_ctx;
    }

    {
        uint32_t k;

        for (k = 0u; k < st_io.n_output; k++)
        {
            pst_npu->past_out_attr[k].index = k;
            s32_ret = rknn_query(pst_npu->ctx, RKNN_QUERY_OUTPUT_ATTR,
                                 &pst_npu->past_out_attr[k],
                                 sizeof(rknn_tensor_attr));
            if (s32_ret < 0)
            {
                CAM_LOG("query output[%u] attr failed: %d", k, s32_ret);
                goto fail_bufs;
            }
        }
    }

    /* ---- 校验两个输出的形状，抓"拆错了"这种情况 ---- */
    {
        const rknn_tensor_attr *pst_bbox = NULL;
        const rknn_tensor_attr *pst_cls  = NULL;
        uint32_t k;

        /* ★ 按【dims[1]】认，不按名字认：
         *     bbox 输出是 [1, 4, anchors]，dims[1] == 4
         *     cls  输出是 [1, ncls, anchors]，dims[1] == ncls
         *   名字可能被用户改掉，维度不会骗人。
         *   4 == ncls 的退化情况（4 类）会歧义，那种情况下
         *   退回按输出顺序 —— 但 4 类 YOLOv8 极少见。 */
        for (k = 0u; k < st_io.n_output; k++)
        {
            const rknn_tensor_attr *pst_a = &pst_npu->past_out_attr[k];

            if (pst_a->n_dims < 3u)
            {
                CAM_LOG("output[%u] has %u dims, expect 3", k, pst_a->n_dims);
                goto fail_bufs;
            }

            if ((4u == pst_a->dims[1]) && (NULL == pst_bbox) &&
                ((uint32_t)s32_ncls != 4u))
            {
                pst_bbox = pst_a;
            }
            else if ((uint32_t)s32_ncls == pst_a->dims[1])
            {
                pst_cls = pst_a;
            }
        }

        /* 退化情况与名字兜底：仍按顺序取 */
        if (NULL == pst_bbox)
        {
            pst_bbox = &pst_npu->past_out_attr[0];
        }
        if (NULL == pst_cls)
        {
            pst_cls = (pst_bbox == &pst_npu->past_out_attr[0])
                    ? &pst_npu->past_out_attr[1]
                    : &pst_npu->past_out_attr[0];
        }

        if (4u != pst_bbox->dims[1])
        {
            CAM_LOG("output[%u] is not bbox: dims[1]=%u, expect 4",
                    pst_bbox->index, pst_bbox->dims[1]);
            goto fail_bufs;
        }
        if ((uint32_t)s32_ncls != pst_cls->dims[1])
        {
            CAM_LOG("output[%u] is not cls: dims[1]=%u, expect ncls=%d",
                    pst_cls->index, pst_cls->dims[1], s32_ncls);
            goto fail_bufs;
        }
        if ((pst_bbox->dims[2] != pst_cls->dims[2]) || (0u == pst_bbox->dims[2]))
        {
            CAM_LOG("anchor count invalid: bbox=%u cls=%u",
                    pst_bbox->dims[2], pst_cls->dims[2]);
            goto fail_bufs;
        }

        pst_npu->u32_nanchors = pst_bbox->dims[2];
    }

    /* ---- 输入形状校验 ---- */
    {
        rknn_tensor_attr st_in;

        (void)memset(&st_in, 0, sizeof(st_in));
        st_in.index = 0u;
        s32_ret = rknn_query(pst_npu->ctx, RKNN_QUERY_INPUT_ATTR, &st_in,
                             sizeof(st_in));
        if (s32_ret < 0)
        {
            CAM_LOG("query input attr failed: %d", s32_ret);
            goto fail_bufs;
        }

        /* ★ 模型实际输入与配置不符是最容易犯的错（换了模型忘了改配置），
         *   现象是推理成功但框全错。这里当场拒绝。 */
        if ((st_in.dims[1] != u32_in_h) || (st_in.dims[2] != u32_in_w))
        {
            CAM_LOG("input size mismatch: model is %ux%u (NHWC), "
                    "config says %ux%u",
                    st_in.dims[2], st_in.dims[1], u32_in_w, u32_in_h);
            goto fail_bufs;
        }
    }

    pst_npu->u32_in_w        = u32_in_w;
    pst_npu->u32_in_h        = u32_in_h;
    pst_npu->s32_ncls        = s32_ncls;
    pst_npu->f32_conf_thresh = NPU_CONF_THRESH_DEFAULT;
    pst_npu->f32_nms_iou     = NPU_NMS_IOU_DEFAULT;
    pst_npu->s32_armed_frames = NPU_ARMED_FRAMES_DEFAULT;
    pst_npu->s32_need_frames  = NPU_NEED_FRAMES_DEFAULT;
    pst_npu->s32_idle_frames  = NPU_IDLE_FRAMES_DEFAULT;
    (void)atomic_init(&pst_npu->i_armed_left, 0);
    (void)atomic_init(&pst_npu->i_always, 0);

    pst_npu->st_result.u64_pts_us = 0u;

    CAM_LOG("created: %s %ux%u ncls=%d anchors=%u "
            "conf=%.2f iou=%.2f armed=%d need=%d idle=%d",
            str_model_path, u32_in_w, u32_in_h, s32_ncls,
            pst_npu->u32_nanchors, (double)pst_npu->f32_conf_thresh,
            (double)pst_npu->f32_nms_iou, pst_npu->s32_armed_frames,
            pst_npu->s32_need_frames, pst_npu->s32_idle_frames);

    return pst_npu;

fail_bufs:
    free(pst_npu->past_out_attr);
    free(pst_npu->past_out);
fail_ctx:
    (void)rknn_destroy(pst_npu->ctx);
    free(pst_npu);
    return NULL;
}

void npu_detector_destroy(npu_detector_t *pst_npu)
{
    if (NULL == pst_npu)
    {
        return;
    }

    CAM_LOG("destroyed: infer_frames=%llu triggers=%llu releases=%llu "
            "avg_infer=%.2fms max=%.2fms",
            (unsigned long long)pst_npu->st_stats.u64_frames,
            (unsigned long long)pst_npu->st_stats.u64_triggers,
            (unsigned long long)pst_npu->st_stats.u64_releases,
            (pst_npu->st_stats.u64_frames > 0u)
                ? ((double)pst_npu->st_stats.u64_infer_us / 1000.0 /
                   (double)pst_npu->st_stats.u64_frames) : 0.0,
            (double)pst_npu->st_stats.u64_max_infer_us / 1000.0);

    if (0 != pst_npu->ctx)
    {
        (void)rknn_destroy(pst_npu->ctx);
    }
    free(pst_npu->past_out_attr);
    free(pst_npu->past_out);
    free(pst_npu);

    return;
}

/* ================================================================
 * 触发与数据入口
 * ================================================================ */

int32_t npu_detector_notify_motion(npu_detector_t *pst_npu,
                                   int32_t s32_motion)
{
    if (NULL == pst_npu)
    {
        return -1;
    }

    /* ★★ 语义：motion 处于【活跃状态】时，每帧续期。
     *
     *   这一条被改进过两次，值得记下为什么现在是"无条件续期"：
     *
     *   ① 最初的写法是"只在 0->1 上升沿 arm 一次"，理由是怕
     *      "画面一直在动（车流不断）会让 armed 永不到期，NPU
     *      退化成常开，抵消两级架构的收益"。
     *
     *   ② 但 motion.c 的回调【只在状态翻转那一刻】触发。于是
     *      一次运动事件 arm 30 帧（5fps 下 6 秒）之后，就算人还在
     *      镜头前持续走动，armed 也不会再被续 —— NPU 停摆，
     *      目标状态中断。这不是"省算力"，是漏检。
     *
     *   ③ 现在的做法：调用方（motion 线程）每帧把 motion 的
     *      【当前状态】喂进来，这里无条件续期。
     *
     *   ⇒ 正确的取舍是：
     *      · 画面静止 → 不续期 → 30 帧后休眠（省算力，家庭场景
     *        绝大多数时间属于这种）
     *      · 画面在动 → 持续续期 → NPU 跟到底（该干活的时候
     *        不省，车流不断就让它常开，那本来就有目标要看）
     *      · 由动转静 → 不再续期，但仍保留 30 帧尾巴，
     *        覆盖"人走进画面后停下不动"的过渡窗口
     *
     *   ★ 所以"s32_motion 为 0 时不要调这个函数"并不是要求 ——
     *     传 0 是安全的（不续期），调用方可以每帧无条件调用。 */
    if (0 != s32_motion)
    {
        atomic_store(&pst_npu->i_armed_left, pst_npu->s32_armed_frames);
        return 0;
    }

    /* ★★ 配额耗尽后的"收尾"：必须主动把状态清零。
     *
     *   这一段是板上实测暴露出来的 —— 部署后看到：
     *
     *       npu: frames=821/1535(motion) armed=0 state=1 boxes=1
     *                                     ↑ 早就不跑了  ↑ 却还说有目标
     *
     *   原因：状态机的翻转只发生在 feed() 里，而 feed() 在
     *   armed=0 时直接返回。于是最后一帧"有目标"的结论被永久保留：
     *   s32_state 卡在 1、s32_npu_present 卡在 1，
     *   任何下游消费者（事件录像、告警上报）都会以为画面里一直有人。
     *
     *   这里补上收尾 —— notify_motion 是【每帧】都被调用的，
     *   是唯一能观察到"armed 已经耗尽"的地方。
     *
     *   ★ 为什么顺便发回调：状态从 1 变 0 是一次真实的语义翻转，
     *     静默改字段会让下游永远收不到"人走了"这个事件。
     *     motion 的值不需要参与判断：armed 耗尽本身就说明
     *     "已经连续 30 帧没有新的运动来续期了"。 */
    /* ★ 先排除 always 模式：那里 armed_left 恒为 0（不用配额），
     *   若不加这个判断，每帧都会把状态清成 0 —— 检测功能等于废了。
     *   always 模式下 feed() 每帧都在跑，状态机会自己正常翻转，
     *   不需要也不应该由这里收尾。 */
    if (0 != atomic_load(&pst_npu->i_always))
    {
        return 0;
    }

    if ((0 == atomic_load(&pst_npu->i_armed_left)) &&
        (0 != pst_npu->s32_state))
    {
        CAM_LOG("object -> 0 (armed expired after %d frames without motion; "
                "cant confirm any longer)",
                pst_npu->s32_armed_frames);

        pst_npu->s32_state          = 0;
        pst_npu->st_stats.s32_state = 0;
        pst_npu->st_stats.u64_releases++;

        /* ★ 清掉"最近一帧检出"的快照：它对应的是 30 帧之前那次推理，
         *   留着会让 get_result() 的调用方拿到过期框。 */
        pst_npu->st_result.u32_count = 0u;

        if (NULL != pst_npu->fn_event)
        {
            pst_npu->fn_event(0, pst_npu->st_result.u64_pts_us,
                              pst_npu->p_event_ctx);
        }
    }

    return 0;
}

int32_t npu_detector_is_armed(const npu_detector_t *pst_npu)
{
    if (NULL == pst_npu)
    {
        return 0;
    }

    /* always 模式下恒为 armed。单列一个判断而不是在 feed 里分叉，
     * 是因为调用方（pipeline）也要用 is_armed 决定"要不要做 RGA 缩放"，
     * 那里必须和 feed 的判据完全一致，否则 always 模式下缩放会被跳过。 */
    if (0 != atomic_load(&pst_npu->i_always))
    {
        return 1;
    }

    return (atomic_load(&pst_npu->i_armed_left) > 0) ? 1 : 0;
}

int32_t npu_detector_set_always(npu_detector_t *pst_npu, int32_t s32_on)
{
    if (NULL == pst_npu)
    {
        return -1;
    }

    atomic_store(&pst_npu->i_always, (0 != s32_on) ? 1 : 0);
    CAM_LOG("always mode: %s", (0 != s32_on) ? "ON (ignore motion)" : "OFF");

    return 0;
}

int32_t npu_detector_feed(npu_detector_t *pst_npu, const uint8_t *pu8_rgb,
                          uint32_t u32_w, uint32_t u32_h,
                          uint64_t u64_pts_us)
{
    rknn_input      st_in;
    int32_t         s32_ret;
    uint64_t        u64_t0;
    uint64_t        u64_t1;
    uint32_t        u32_count = 0u;
    int32_t         b_truncated = 0;
    uint32_t        k;

    if ((NULL == pst_npu) || (NULL == pu8_rgb))
    {
        CAM_LOG("invalid params: npu=%p rgb=%p",
                (void *)pst_npu, (const void *)pu8_rgb);
        return -1;
    }
    if ((u32_w != pst_npu->u32_in_w) || (u32_h != pst_npu->u32_in_h))
    {
        CAM_LOG("size mismatch: got %ux%u, expect %ux%u",
                u32_w, u32_h, pst_npu->u32_in_w, pst_npu->u32_in_h);
        return -1;
    }

    /* ---- 未 armed：直接跳过，不做任何计算 ---- */
    if (0 == npu_detector_is_armed(pst_npu))
    {
        return 0;
    }

    /* 消耗一次 armed 配额。放在推理之前：即使推理失败，
     * 配额也照常递减 —— 否则推理一直失败会让它永远 armed。
     * ★ always 模式下不递减，否则配额会被每帧减到负数。 */
    if (0 == atomic_load(&pst_npu->i_always))
    {
        (void)atomic_fetch_sub(&pst_npu->i_armed_left, 1);
    }

    /* ---- 推理 ---- */
    (void)memset(&st_in, 0, sizeof(st_in));
    st_in.index        = 0u;
    st_in.buf          = (void *)(uintptr_t)pu8_rgb;
    st_in.size         = u32_w * u32_h * 3u;
    st_in.pass_through = 0u;
    st_in.type         = RKNN_TENSOR_UINT8;
    st_in.fmt          = RKNN_TENSOR_NHWC;

    u64_t0  = now_us();
    s32_ret = rknn_inputs_set(pst_npu->ctx, 1u, &st_in);
    if (0 != s32_ret)
    {
        CAM_LOG("rknn_inputs_set failed: %d", s32_ret);
        return -2;
    }

    s32_ret = rknn_run(pst_npu->ctx, NULL);
    if (0 != s32_ret)
    {
        CAM_LOG("rknn_run failed: %d", s32_ret);
        return -2;
    }

    for (k = 0u; k < pst_npu->u32_n_out; k++)
    {
        pst_npu->past_out[k].want_float = 1u;   /* 要反量化后的 float */
        pst_npu->past_out[k].index      = k;
    }
    s32_ret = rknn_outputs_get(pst_npu->ctx, pst_npu->u32_n_out,
                               pst_npu->past_out, NULL);
    u64_t1 = now_us();
    if (0 != s32_ret)
    {
        CAM_LOG("rknn_outputs_get failed: %d", s32_ret);
        return -2;
    }

    /* ---- 解码 ---- */
    {
        const float *pf_bbox = NULL;
        const float *pf_cls  = NULL;

        for (k = 0u; k < pst_npu->u32_n_out; k++)
        {
            const rknn_tensor_attr *pst_a = &pst_npu->past_out_attr[k];

            if (4u == pst_a->dims[1])
            {
                pf_bbox = (const float *)pst_npu->past_out[k].buf;
            }
            else if ((uint32_t)pst_npu->s32_ncls == pst_a->dims[1])
            {
                pf_cls = (const float *)pst_npu->past_out[k].buf;
            }
        }

        if ((NULL != pf_bbox) && (NULL != pf_cls))
        {
            u32_count = decode_yolov8(pf_bbox, pf_cls, pst_npu->s32_ncls,
                                      pst_npu->u32_nanchors,
                                      pst_npu->f32_conf_thresh,
                                      pst_npu->f32_nms_iou,
                                      (float)pst_npu->u32_in_w,
                                      (float)pst_npu->u32_in_h,
                                      pst_npu->st_result.ast_boxes,
                                      NPU_MAX_BOXES, &b_truncated);
        }
        else
        {
            /* 创建时已经校验过形状，走到这里说明 RKNN 返回的
             * 输出顺序/类型与 query 结果不一致，属于后端异常。 */
            CAM_LOG("decoded outputs not found (bbox=%p cls=%p)",
                    (const void *)pf_bbox, (const void *)pf_cls);
        }
    }

    (void)rknn_outputs_release(pst_npu->ctx, pst_npu->u32_n_out,
                              pst_npu->past_out);

    if (0 != b_truncated)
    {
        CAM_LOG("candidates truncated at 512, consider raising "
                "conf_thresh (now %.3f)", (double)pst_npu->f32_conf_thresh);
    }

    /* ---- 统计 ---- */
    {
        const uint64_t u64_dt = u64_t1 - u64_t0;
        const uint32_t u32_conf_bp = (u32_count > 0u)
            ? (uint32_t)(pst_npu->st_result.ast_boxes[0].f32_conf * 10000.0f)
            : 0u;

        pst_npu->st_stats.u64_frames++;
        pst_npu->st_stats.u64_infer_us += u64_dt;
        if (u64_dt > pst_npu->st_stats.u64_max_infer_us)
        {
            pst_npu->st_stats.u64_max_infer_us = u64_dt;
        }
        pst_npu->st_stats.u32_last_count       = u32_count;
        pst_npu->st_stats.u32_last_max_conf_bp = u32_conf_bp;
    }

    pst_npu->st_result.u64_pts_us = u64_pts_us;
    pst_npu->st_result.u32_count  = u32_count;

    /* ---- 时序状态机：need / idle ---- */
    {
        int32_t s32_new = pst_npu->s32_state;

        if (u32_count > 0u)
        {
            pst_npu->s32_hit_frames++;
            pst_npu->s32_miss_frames = 0;

            if ((pst_npu->s32_hit_frames >= pst_npu->s32_need_frames) &&
                (0 == pst_npu->s32_state))
            {
                s32_new = 1;
                pst_npu->st_stats.u64_triggers++;
            }
        }
        else
        {
            pst_npu->s32_hit_frames = 0;

            if (0 != pst_npu->s32_state)
            {
                pst_npu->s32_miss_frames++;
                if (pst_npu->s32_miss_frames >= pst_npu->s32_idle_frames)
                {
                    s32_new = 0;
                    pst_npu->st_stats.u64_releases++;
                }
            }
        }

        if (s32_new != pst_npu->s32_state)
        {
            pst_npu->s32_state              = s32_new;
            pst_npu->st_stats.s32_state     = s32_new;

            /* ★ 不打出类别名：本模块不区分类别（见头文件的说明），
             *   打 "human" 之类的字样会让人以为做了过滤。
             *   具体类别索引在调用方逐框打印。*/
            CAM_LOG("object -> %d (boxes=%u best=%.3f armed_left=%d)",
                    s32_new, u32_count,
                    (u32_count > 0u)
                        ? (double)pst_npu->st_result.ast_boxes[0].f32_conf
                        : 0.0,
                    atomic_load(&pst_npu->i_armed_left));

            if (NULL != pst_npu->fn_event)
            {
                pst_npu->fn_event(s32_new, u64_pts_us, pst_npu->p_event_ctx);
            }
        }
    }

    return 0;
}

/* ================================================================
 * 配置与观测
 * ================================================================ */

int32_t npu_detector_set_event_cb(npu_detector_t *pst_npu,
                                  npu_event_fn fn_cb, void *p_ctx)
{
    if (NULL == pst_npu)
    {
        CAM_LOG("invalid params: npu is NULL");
        return -1;
    }

    pst_npu->fn_event    = fn_cb;
    pst_npu->p_event_ctx = p_ctx;

    return 0;
}

int32_t npu_detector_set_threshold(npu_detector_t *pst_npu,
                                   float f32_conf, float f32_iou)
{
    if (NULL == pst_npu)
    {
        CAM_LOG("invalid params: npu is NULL");
        return -1;
    }

    if (f32_conf > 0.0f)
    {
        pst_npu->f32_conf_thresh = f32_conf;
    }
    if (f32_iou > 0.0f)
    {
        pst_npu->f32_nms_iou = f32_iou;
    }

    return 0;
}

int32_t npu_detector_set_timing(npu_detector_t *pst_npu,
                                int32_t s32_armed_frames,
                                int32_t s32_need_frames,
                                int32_t s32_idle_frames)
{
    if (NULL == pst_npu)
    {
        CAM_LOG("invalid params: npu is NULL");
        return -1;
    }

    if (s32_armed_frames > 0)
    {
        pst_npu->s32_armed_frames = s32_armed_frames;
    }
    if (s32_need_frames > 0)
    {
        pst_npu->s32_need_frames = s32_need_frames;
    }
    if (s32_idle_frames > 0)
    {
        pst_npu->s32_idle_frames = s32_idle_frames;
    }

    return 0;
}

int32_t npu_detector_get_result(const npu_detector_t *pst_npu,
                                npu_result_t *pst_result)
{
    if ((NULL == pst_npu) || (NULL == pst_result))
    {
        CAM_LOG("invalid params: npu=%p out=%p",
                (const void *)pst_npu, (void *)pst_result);
        return -1;
    }

    *pst_result = pst_npu->st_result;

    return 0;
}

int32_t npu_detector_get_stats(const npu_detector_t *pst_npu,
                               npu_stats_t *pst_out)
{
    if ((NULL == pst_npu) || (NULL == pst_out))
    {
        CAM_LOG("invalid params: npu=%p out=%p",
                (const void *)pst_npu, (void *)pst_out);
        return -1;
    }

    *pst_out = pst_npu->st_stats;
    /* ★ atomic_load 要的是非 const 指针；这里用强制转换而不用
     *   const 版本，是因为 C11 的 atomic_load 签名就是 _Atomic(T)*。
     *   本质只是读，不会修改。 */
    pst_out->s32_armed_left =
        atomic_load((atomic_int *)&pst_npu->i_armed_left);

    return 0;
}
