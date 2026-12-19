/**
 * @file    scaler.c
 * @brief   RGA 硬件缩放实现
 * @author  oysh
 * @date    2026-09-15
 *
 * 数据通路：
 *
 *   1920x1080 NV12 (DMA)  --RGA 硬件-->  160x90 NV12 (普通内存)
 *        p_vaddr                             只用前 14400 字节(Y)
 *
 * 三个关键实现决定（都有实测依据，见 rga_probe.c）：
 *
 *   ① 【wstride 必须传真实 stride】
 *      采集缓冲的行距由驱动给（1920 时恰好等于 width，但换了分辨率
 *      或对齐要求就可能不等）。若拿 width 当行距传给 RGA，图像会
 *      整体斜切 —— 症状是"每行偏移一点点"，肉眼看小图不明显，
 *      但会让移动侦测出现区域性误报。
 *      实测：传对 stride 后与 CPU 参考 96.2% 像素差异 ≤2。
 *
 *   ② 【输出用 NV12 而非 YUV400】
 *      直觉上只要灰度，输出 YUV400 该更省（14400 vs 21600 字节）。
 *      但 imresize 的换格式能力受硬件限制，NV12 -> YUV400 可能不走
 *      resize 通路。多出的 7200 字节 UV 对带宽影响可忽略，换取
 *      通路确定性。调用方只读前 dst_w*dst_h 字节即可。
 *
 *   ③ 【按 VA 缓存 import 句柄】
 *      V4L2 缓冲固定 N 个，p_vaddr 在其中轮转。若每帧 import 一次，
 *      多两次 ioctl；缓存后稳态下零 import 开销。
 *      缓存失效条件：出现新 VA 且缓存已满 —— 此时直接失败而非静默
 *      丢弃，避免"跑一段时间后突然变慢/失败"这种难查的现象。
 *
 * ★ 本文件不 include 任何采集层头文件（v4l2.h）。源帧通过
 *   media/frame.h 的 frame_buf_t 描述，是 HAL 与 vision 的共同词汇。
 */

#define _GNU_SOURCE

#include "lib/vision/scaler/scaler.h"
#include "lib/log/cam_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "im2d.h"
#include "rga.h"

/* ================================================================
 * 内部常量
 * ================================================================ */

/**
 * NV12 的 fourcc 值（= V4L2_PIX_FMT_NV12）。
 *
 * ★ 为什么不 include <linux/videodev2.h> 直接用该宏：
 *   本模块属于 vision 层，应当对"帧来自 V4L2"这件事无感 —— 它只
 *   需要一个"这是 NV12"的标记。fourcc 是跨平台通用约定（MPP /
 *   FFmpeg / V4L2 都用），因此在本层重新定义常量是合理的，
 *   而不引入对 HAL 头文件的依赖。
 *
 *   值 0x3231564E 按小端读出即 ASCII "NV12"。
 */
#define SCALER_FOURCC_NV12  (0x3231564Eu)

/**
 * @brief   判定 imcheck_t 是否表示"检查通过"
 * @note    ★★ 踩过的坑：imcheck_t 成功时返回的是 IM_STATUS_NOERROR (2)，
 *          而 imresize_t 成功时返回的是 IM_STATUS_SUCCESS (1)。
 *          两者【不相等】。若统一用 `== IM_STATUS_SUCCESS` 判成功，
 *          则 imcheck 永远"失败" —— 实测现象是 scaler_create 直接
 *          返回 NULL，日志里却写着 "No errors during operation"，
 *          极具迷惑性（见 im2d_type.h 的 IM_STATUS 枚举）。
 */
#define SCALER_IM_CHECK_OK(en_status) \
    (((IM_STATUS_NOERROR == (en_status)) || \
      (IM_STATUS_SUCCESS == (en_status))) ? 1 : 0)

/* ================================================================
 * 内部类型
 * ================================================================ */

/**
 * @brief   源缓冲 VA -> RGA 句柄 的缓存条目
 * @note    一个 VA 对应一个已 import 的句柄，避免每帧重复 import。
 */
typedef struct
{
    void               *p_va;       /**< 已 import 的虚拟地址，NULL = 空槽 */
    rga_buffer_handle_t u32_handle; /**< RGA 返回的句柄 */
} scaler_va_cache_t;

struct scaler_t
{
    /* ---- 尺寸 ---- */
    uint32_t             u32_src_w;
    uint32_t             u32_src_h;
    uint32_t             u32_dst_w;
    uint32_t             u32_dst_h;
    scaler_fmt_t         en_fmt;        /**< 输出格式（灰度 / RGB888）*/

    /* ---- 输出缓冲（一次分配，循环复用）---- */
    uint8_t             *pu8_dst;       /**< NV12 输出缓冲（dst_w*dst_h*3/2）*/
    uint32_t             u32_dst_size;
    rga_buffer_handle_t  u32_dst_handle;/**< 输出句柄，建一次用到底 */
    rga_buffer_t         st_dst_buf;    /**< 输出描述 */

    /* ---- 源句柄缓存 ---- */
    scaler_va_cache_t    ast_cache[SCALER_HANDLE_CACHE_MAX];
    uint32_t             u32_cache_cnt;

    /* ---- 当前源的描述（每帧按实际 stride 重建）---- */
    rga_buffer_t         st_src_buf;

    /* ---- 统计 ---- */
    uint64_t             u64_runs;
    uint64_t             u64_failures;

    /* ---- 运行态 ---- */
    uint32_t             u32_ready;     /**< 1 = 已成功执行过至少一次 */
};

/* ================================================================
 * 内部函数
 * ================================================================ */

/**
 * @brief   取（必要时创建）指定 VA 的 RGA 句柄
 * @param   pst_sc  缩放器，不可为 NULL
 * @param   p_va    源虚拟地址，不可为 NULL
 * @return  成功: 非 0 句柄; 失败: 0
 * @note    ★ 非线程安全：只允许单消费者线程调用（见 scaler.h）。
 *          ★ 缓存满且未命中时返回失败，不静默淘汰 —— 静默淘汰会
 *            让"某一路缓冲每帧都重新 import"，表现为性能缓慢劣化，
 *            现场极难定位。
 */
static rga_buffer_handle_t scaler_get_src_handle(scaler_t *pst_sc, void *p_va)
{
    uint32_t             u32_i;
    rga_buffer_handle_t  u32_handle;
    im_handle_param_t    st_param;

    /* 先查缓存 */
    for (u32_i = 0u; u32_i < pst_sc->u32_cache_cnt; u32_i++)
    {
        if (pst_sc->ast_cache[u32_i].p_va == p_va)
        {
            return pst_sc->ast_cache[u32_i].u32_handle;
        }
    }

    /* 未命中：缓存满则失败（不做淘汰）*/
    if (pst_sc->u32_cache_cnt >= SCALER_HANDLE_CACHE_MAX)
    {
        CAM_LOG("VA cache full (%u), src=%p not cached",
                pst_sc->u32_cache_cnt, p_va);
        return 0u;
    }

    st_param.width  = pst_sc->u32_src_w;
    st_param.height = pst_sc->u32_src_h;
    st_param.format = RK_FORMAT_YCbCr_420_SP;

    /* ★ 纯 C 下没有 importbuffer_virtualaddr(va, size)：
     *   那是 C++ 重载（im2d_buffer.h 中被 __cplusplus 包住）。
     *   C 下只能用 (va, im_handle_param_t*)。 */
    u32_handle = importbuffer_virtualaddr(p_va, &st_param);
    if (0u == u32_handle)
    {
        CAM_LOG("importbuffer_virtualaddr(%p, %ux%u) failed",
                p_va, pst_sc->u32_src_w, pst_sc->u32_src_h);
        return 0u;
    }

    pst_sc->ast_cache[pst_sc->u32_cache_cnt].p_va       = p_va;
    pst_sc->ast_cache[pst_sc->u32_cache_cnt].u32_handle = u32_handle;
    pst_sc->u32_cache_cnt++;

    CAM_LOG("imported src VA %p -> handle %u (cache %u)",
            p_va, u32_handle, pst_sc->u32_cache_cnt);

    return u32_handle;
}

/* ================================================================
 * 生命周期
 * ================================================================ */

scaler_t *scaler_create(uint32_t u32_src_w, uint32_t u32_src_h,
                        uint32_t u32_dst_w, uint32_t u32_dst_h)
{
    return scaler_create_ex(u32_src_w, u32_src_h, u32_dst_w, u32_dst_h,
                            SCALER_FMT_GRAY);
}

scaler_t *scaler_create_ex(uint32_t u32_src_w, uint32_t u32_src_h,
                           uint32_t u32_dst_w, uint32_t u32_dst_h,
                           scaler_fmt_t en_fmt)
{
    scaler_t          *pst_sc;
    im_handle_param_t  st_param;
    IM_STATUS          en_status;
    rga_buffer_t       st_pat_buf;
    im_rect            st_src_rect;
    im_rect            st_dst_rect;
    im_rect            st_pat_rect;
    const char        *str_info;

    if ((0u == u32_src_w) || (0u == u32_src_h) ||
        (0u == u32_dst_w) || (0u == u32_dst_h))
    {
        CAM_LOG("invalid size: src=%ux%u, dst=%ux%u",
                u32_src_w, u32_src_h, u32_dst_w, u32_dst_h);
        return NULL;
    }

    if ((u32_dst_w > u32_src_w) || (u32_dst_h > u32_src_h))
    {
        CAM_LOG("upscale not supported here: src=%ux%u, dst=%ux%u",
                u32_src_w, u32_src_h, u32_dst_w, u32_dst_h);
        return NULL;
    }

    pst_sc = (scaler_t *)calloc(1u, sizeof(*pst_sc));
    if (NULL == pst_sc)
    {
        CAM_LOG("calloc failed");
        return NULL;
    }

    pst_sc->u32_src_w = u32_src_w;
    pst_sc->u32_src_h = u32_src_h;
    pst_sc->u32_dst_w = u32_dst_w;
    pst_sc->u32_dst_h = u32_dst_h;
    pst_sc->en_fmt    = en_fmt;

    /* 输出缓冲大小按格式算：
     *   GRAY → 仿 NV12 分配 (w*h*3/2)。UV 不写入，但保持与原实现
     *          一致，避免动到已验证的 RGA 通路。
     *   RGB  → w*h*3，紧凑排布。 */
    pst_sc->u32_dst_size = (SCALER_FMT_RGB == en_fmt)
                         ? (u32_dst_w * u32_dst_h * 3u)
                         : (u32_dst_w * u32_dst_h * 3u / 2u);
    pst_sc->pu8_dst = (uint8_t *)malloc(pst_sc->u32_dst_size);
    if (NULL == pst_sc->pu8_dst)
    {
        CAM_LOG("malloc dst %u bytes failed", pst_sc->u32_dst_size);
        free(pst_sc);
        return NULL;
    }
    (void)memset(pst_sc->pu8_dst, 0, pst_sc->u32_dst_size);

    /* 输出句柄：建一次，用到底 */
    st_param.width  = u32_dst_w;
    st_param.height = u32_dst_h;
    st_param.format = (SCALER_FMT_RGB == en_fmt) ? RK_FORMAT_RGB_888
                                                : RK_FORMAT_YCbCr_420_SP;

    pst_sc->u32_dst_handle = importbuffer_virtualaddr(pst_sc->pu8_dst, &st_param);
    if (0u == pst_sc->u32_dst_handle)
    {
        CAM_LOG("importbuffer_virtualaddr(dst) failed");
        free(pst_sc->pu8_dst);
        free(pst_sc);
        return NULL;
    }

    pst_sc->st_dst_buf = wrapbuffer_handle(pst_sc->u32_dst_handle,
                                           (int32_t)u32_dst_w,
                                           (int32_t)u32_dst_h,
                                           (SCALER_FMT_RGB == en_fmt)
                                               ? RK_FORMAT_RGB_888
                                               : RK_FORMAT_YCbCr_420_SP,
                                           (int32_t)u32_dst_w,
                                           (int32_t)u32_dst_h);

    /* ---- 自检：该缩放比/格式是否被硬件支持 ---- */
    /* imcheck_t 需要一个 src 描述。此处借用 dst 缓冲的 VA 做一次
     * 尺寸无关的检查 —— 真正决定成败的是尺寸区间与格式，
     * 而这个检查正是为了在【创建期】暴露"倍率超限"。 */
    pst_sc->st_src_buf = wrapbuffer_virtualaddr_t(pst_sc->pu8_dst,
                                                 (int32_t)u32_src_w,
                                                 (int32_t)u32_src_h,
                                                 (int32_t)u32_src_w,
                                                 (int32_t)u32_src_h,
                                                 RK_FORMAT_YCbCr_420_SP);

    (void)memset(&st_pat_buf, 0, sizeof(st_pat_buf));
    (void)memset(&st_src_rect, 0, sizeof(st_src_rect));
    (void)memset(&st_dst_rect, 0, sizeof(st_dst_rect));
    (void)memset(&st_pat_rect, 0, sizeof(st_pat_rect));

    en_status = imcheck_t(pst_sc->st_src_buf, pst_sc->st_dst_buf, st_pat_buf,
                          st_src_rect, st_dst_rect, st_pat_rect, 0);
    if (0 == SCALER_IM_CHECK_OK(en_status))
    {
        CAM_LOG("imcheck_t failed: %d (%s) - scale %ux%u -> %ux%u unsupported",
                (int32_t)en_status, imStrError_t(en_status),
                u32_src_w, u32_src_h, u32_dst_w, u32_dst_h);
        (void)releasebuffer_handle(pst_sc->u32_dst_handle);
        free(pst_sc->pu8_dst);
        free(pst_sc);
        return NULL;
    }

    /* 记录硬件能力：现场故障时可据此判断是否 HW 差异 */
    str_info = querystring(RGA_VERSION);
    CAM_LOG("RGA version : %s", (NULL != str_info) ? str_info : "(null)");
    str_info = querystring(RGA_SCALE_LIMIT);
    CAM_LOG("scale limit : %s", (NULL != str_info) ? str_info : "(null)");

    CAM_LOG("created: %ux%u -> %ux%u (ratio 1/%u), dst=%u bytes",
            u32_src_w, u32_src_h, u32_dst_w, u32_dst_h,
            u32_src_w / u32_dst_w, pst_sc->u32_dst_size);

    return pst_sc;
}

void scaler_destroy(scaler_t *pst_sc)
{
    uint32_t u32_i;

    if (NULL == pst_sc)
    {
        return;
    }

    /* release 全部缓存的源句柄 */
    for (u32_i = 0u; u32_i < pst_sc->u32_cache_cnt; u32_i++)
    {
        (void)releasebuffer_handle(pst_sc->ast_cache[u32_i].u32_handle);
    }

    if (0u != pst_sc->u32_dst_handle)
    {
        (void)releasebuffer_handle(pst_sc->u32_dst_handle);
    }

    CAM_LOG("destroyed: runs=%llu, failures=%llu, cached_va=%u",
            (unsigned long long)pst_sc->u64_runs,
            (unsigned long long)pst_sc->u64_failures,
            pst_sc->u32_cache_cnt);

    free(pst_sc->pu8_dst);
    free(pst_sc);

    return;
}

/* ================================================================
 * 执行接口
 * ================================================================ */

int32_t scaler_run(scaler_t *pst_sc, const frame_buf_t *pst_buf)
{
    rga_buffer_handle_t u32_src_handle;
    IM_STATUS           en_status;

    if ((NULL == pst_sc) || (NULL == pst_buf))
    {
        CAM_LOG("invalid params: sc=%p, buf=%p",
                (void *)pst_sc, (const void *)pst_buf);
        return -1;
    }

    if (NULL == pst_buf->p_vaddr)
    {
        /* 没有 CPU 映射就走不了 RGA VA 通路。生产环境不应出现：
         * 采集层 request_buffers 必然建立映射。 */
        CAM_LOG("frame has no CPU mapping (p_vaddr is NULL)");
        return -1;
    }

    /* 尺寸必须与创建时一致：不做隐式缩放。
     * 若驱动实际给了别的分辨率（如 ISP 对齐后的 3864x2192），
     * 那是配置问题，应当在创建 scaler 前就对齐，而不是在这里猜。 */
    if ((pst_buf->u32_width != pst_sc->u32_src_w) ||
        (pst_buf->u32_height != pst_sc->u32_src_h))
    {
        CAM_LOG("frame size mismatch: got %ux%u, expect %ux%u",
                pst_buf->u32_width, pst_buf->u32_height,
                pst_sc->u32_src_w, pst_sc->u32_src_h);
        pst_sc->u64_failures++;
        return -1;
    }

    /* 只处理 NV12：其它格式需要完全不同的通路，不在本模块职责内 */
    if (SCALER_FOURCC_NV12 != pst_buf->u32_fourcc)
    {
        CAM_LOG("unsupported fourcc: 0x%08x (expect NV12/0x%08x)",
                pst_buf->u32_fourcc, SCALER_FOURCC_NV12);
        pst_sc->u64_failures++;
        return -1;
    }

    u32_src_handle = scaler_get_src_handle(pst_sc, (void *)pst_buf->p_vaddr);
    if (0u == u32_src_handle)
    {
        pst_sc->u64_failures++;
        return -2;
    }

    /* ★ 每帧重建 src 描述：stride 由驱动给，可能随分辨率变化。
     *   用 pst_buf->u32_stride 而非 u32_width —— 后者是斜切的根源。 */
    pst_sc->st_src_buf = wrapbuffer_handle(u32_src_handle,
                                           (int32_t)pst_sc->u32_src_w,
                                           (int32_t)pst_sc->u32_src_h,
                                           RK_FORMAT_YCbCr_420_SP,
                                           (int32_t)pst_buf->u32_stride,
                                           (int32_t)pst_sc->u32_src_h);

    /* 执行：sync=1 阻塞等硬件完成；降采样用 AVERAGE（硬件原生支持，
     * 相当于对每个输出像素做 NxM 窗口平均，抗噪优于 LINEAR）。 */
    en_status = imresize_t(pst_sc->st_src_buf, pst_sc->st_dst_buf,
                           0.0, 0.0, IM_INTERP_AVERAGE, 1);
    if (IM_STATUS_SUCCESS != en_status)
    {
        CAM_LOG("imresize_t failed: %d (%s)",
                (int32_t)en_status, imStrError_t(en_status));
        pst_sc->u64_failures++;
        return -2;
    }

    pst_sc->u64_runs++;
    pst_sc->u32_ready = 1u;

    return 0;
}

const uint8_t *scaler_get_gray(const scaler_t *pst_sc)
{
    if ((NULL == pst_sc) || (0u == pst_sc->u32_ready))
    {
        return NULL;
    }

    /* NV12 的 Y 平面在最前面，直接返回首地址。
     * 调用方按 dst_w × dst_h 读取即可，无需关心后面的 UV。
     * ★ 若创建时指定了 SCALER_FMT_RGB，这个函数返回的是 RGB 数据，
     *   不是灰度 —— 名字有误导。新代码请用 scaler_get_dst。 */
    return pst_sc->pu8_dst;
}

const uint8_t *scaler_get_dst(const scaler_t *pst_sc)
{
    if ((NULL == pst_sc) || (0u == pst_sc->u32_ready))
    {
        return NULL;
    }

    return pst_sc->pu8_dst;
}

uint32_t scaler_get_dst_width(const scaler_t *pst_sc)
{
    return (NULL != pst_sc) ? pst_sc->u32_dst_w : 0u;
}

uint32_t scaler_get_dst_height(const scaler_t *pst_sc)
{
    return (NULL != pst_sc) ? pst_sc->u32_dst_h : 0u;
}

int32_t scaler_get_stats(const scaler_t *pst_sc, uint64_t *pu64_runs,
                         uint64_t *pu64_failures)
{
    if (NULL == pst_sc)
    {
        CAM_LOG("invalid params: pst_sc is NULL");
        return -1;
    }

    if (NULL != pu64_runs)
    {
        *pu64_runs = pst_sc->u64_runs;
    }

    if (NULL != pu64_failures)
    {
        *pu64_failures = pst_sc->u64_failures;
    }

    return 0;
}
