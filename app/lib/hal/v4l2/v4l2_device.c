/**
 * @file    v4l2_device.c
 * @brief   V4L2 设备层（rkisp 主通路，NV12）
 * @author  oysh
 * @date    2026-09-03
 *
 * 关键点：
 *   - rkisp 是 MPLANE 接口（V4L2_CAP_VIDEO_CAPTURE_MPLANE）
 *   - 多平面 mmap 用 plane.m.mem_offset、帧长用 plane.bytesused
 *   - S_FMT 后需回读确认分辨率（驱动可能拒绝）
 *   - 每帧 DQBUF 后必须 QBUF 归还，否则驱动无缓冲丢帧
 */

/*
* V4L2_PIX_FMT_NV12	  0x3231564E	"NV12"
* V4L2_PIX_FMT_NV21	  0x3132564E	"NV21"
* V4L2_PIX_FMT_YUYV	  0x56595559	"YUYV"
* V4L2_PIX_FMT_MJPEG  0x47504A4D	"MJPG"
* V4L2_PIX_FMT_H264	  0x34363248	"H264"
* V4L2_PIX_FMT_RGB24  0x33424752	"RGB3"
*/


#include "lib/hal/v4l2/v4l2.h"
#include "lib/log/cam_log.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/time.h>
#include <unistd.h>
#include <linux/videodev2.h>

static unsigned int buf_type_of(uint32_t u32_ismplane)
{
    return u32_ismplane ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE
                     : V4L2_BUF_TYPE_VIDEO_CAPTURE;
}

static int xioctl(int32_t s32_fd, uint64_t u64_req, void *arg)
{
    int32_t s32_ret = 0;
    do {
        s32_ret = ioctl(s32_fd, u64_req, arg);
    }
    while (s32_ret == -1 && errno == EINTR);
    /*errno == EINTR 的意思是：这个 ioctl 系统调用被信号中断了。
    它通常不是 V4L2 设备错误，也不是驱动/摄像头故障，而是 Linux 
    系统调用在阻塞等待期间收到了一个信号，内核提前返回用户空间，
    并设置 errno = EINTR。此时重新ioctl即可*/
    return s32_ret;
}

const char *v4l2_fourcc_to_string(uint32_t u32_fourcc)
{
    static char s_str_fourcc[5];
    uint32_t    u32_i;
    uint8_t     u8_ch;

    for (u32_i = 0; u32_i < 4u; u32_i++)
    {
        u8_ch = (uint8_t)((u32_fourcc >> (8u * u32_i)) & 0xFFu);

        /* 不可打印字符用 '.' 占位，保证返回的总是 4 个可读字符 */
        s_str_fourcc[u32_i] = ((u8_ch < 0x20u) || (u8_ch > 0x7Eu)) ? '.' : (char)u8_ch;
    }

    s_str_fourcc[4] = '\0';

    return s_str_fourcc;
}

/**
 * @brief   打开 V4L2 设备节点
 * @param   str_dev     设备路径，不可为 NULL，须以 '\0' 结尾
 * @return  >=0: 文件描述符; -1: 参数错误; -2: open 失败（errno 保留）
 * @note    非阻塞调用。
 */
int32_t v4l2_device_open(const char *str_dev)
{
    int32_t s32_fd = 0;

    if (NULL == str_dev)
    {
        CAM_LOG("ERROR: str_dev is NULL.");
        return -1;
    }
    
    s32_fd = open(str_dev, O_RDWR | O_NONBLOCK);
    if (s32_fd < 0)
    {
        int32_t s32_err = errno;
        CAM_LOG("Failed to open %s, errno =%d(%s)", str_dev, s32_err, strerror(s32_err));
        return -1;  
    }

    CAM_LOG("Open video device successfully!");
    return s32_fd;
}

/**
 * @brief   协商并设置像素格式
 * @param   s32_fd      设备 fd（由 v4l2_device_open 返回）
 * @param   pst_cfg     期望配置，不可为 NULL
 * @param   pst_actual  输出实际生效格式，不可为 NULL
 * @return  0: 成功（含"格式/分辨率被驱动改动"—— 会告警但不报错）;
 *          -1: 参数错误，或设备既非 capture 也非 capture-mplane;
 *          -2: VIDIOC_QUERYCAP / VIDIOC_S_FMT 失败;
 *          -3: 驱动回填的 sizeimage 或 bytesperline 为 0（无法用于下游解析）
 * @note    非阻塞。失败时不修改 pst_actual 内容。
 *          不转移内存所有权。
 *
 *          ★ 分辨率与像素格式**被驱动改动**时只告警、不返回失败：
 *            rkisp 会 clamp 越界分辨率（不是拒绝），且部分格式会被换成
 *            最接近的支持项。改动后的值仍是可用的（pst_actual 里就是实际值），
 *            调用方若要求"必须精确一致"，应自行比对 pst_cfg 与 pst_actual 后放弃。
 *
 *          ★ 但 sizeimage/bytesperline 为 0 会返回 -3：它们是下游算
 *            ver_stride 的输入（v4l2_capture.c 由 sizeimage 反推），
 *            为零必然导致图像错乱，属"明确不可用"而非"可接受的降级"。
 */
int32_t v4l2_device_set_format(int32_t s32_fd, const v4l2_config_t *pst_cfg,
                               v4l2_format_t *pst_actual)
{
    int32_t s32_ret = 0;
    struct v4l2_capability st_v4l2cap;
    struct v4l2_format st_v4l2fmt;

    (void)memset(&st_v4l2cap, 0, sizeof(st_v4l2cap));
    (void)memset(&st_v4l2fmt, 0, sizeof(st_v4l2fmt));

    if ((s32_fd < 0) || (NULL == pst_cfg) || (NULL == pst_actual))
    {
        CAM_LOG("invalid params: fd=%d, cfg=%p, actual=%p",
                s32_fd, (const void *)pst_cfg, (void *)pst_actual);
        return -1;
    }

    s32_ret = xioctl(s32_fd, (uint64_t)VIDIOC_QUERYCAP, &st_v4l2cap);
    if (s32_ret < 0)
    {
        int32_t s32_err = errno;
        CAM_LOG("VIDIOC_QUERYCAP failed: errno=%d(%s)", s32_err, strerror(s32_err));
        return -2;
    }

    /* 兼容单平面 / 多平面两种采集设备 */
    if (0 == (st_v4l2cap.capabilities & (V4L2_CAP_VIDEO_CAPTURE |
                                         V4L2_CAP_VIDEO_CAPTURE_MPLANE)))
    {
        CAM_LOG("%s is neither capture nor capture-mplane device", pst_cfg->str_device);
        return -1;
    }

    /* 记录该设备是否要求用 MPLANE 类型的 ioctl：后面对应不同的联合体
     * 成员（pix_mp / pix）与不同的 buf 布局（需挂 m.planes）。
     *
     * ★ 注意这里判断的是 **API 类型**，不是"缓冲区有几个内存平面"。
     *   rkisp 只置 V4L2_CAP_VIDEO_CAPTURE_MPLANE、不置 V4L2_CAP_VIDEO_CAPTURE，
     *   所以必须走 MPLANE 分支；但它的 NV12 只有 1 个内存平面
     *   （半平面紧凑布局，Y/UV 同在 plane[0]，mem_planes == 1）。
     *   实测见 docs/摄像头驱动学习路线.md 的"MPLANE ≠ 多平面"一节。
     *
     * 用 !=0 归一化成 0/1，避免直接存驱动返回的位掩码。*/
    pst_actual->u32_ismplane =
        (0 != (st_v4l2cap.capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE)) ? 1u : 0u;

    if (1 == pst_actual->u32_ismplane) /* MPLANE API（平面数仍可能为 1）*/
    {
        st_v4l2fmt.type                     = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        st_v4l2fmt.fmt.pix_mp.width         = pst_cfg->u32_width;
        st_v4l2fmt.fmt.pix_mp.height        = pst_cfg->u32_height;
        st_v4l2fmt.fmt.pix_mp.pixelformat   = pst_cfg->u32_pixelformat;
        st_v4l2fmt.fmt.pix_mp.field         = V4L2_FIELD_ANY;

        /* ★★ 平面数必须显式填，不能依赖驱动的宽容。
         *
         *   V4L2 规范要求 S_FMT 时 num_planes 等于该设备的平面数，
         *   传 0 属非法输入。rkisp 的 rkisp1_try_fmt() 恰好会无条件
         *   覆盖它（pixm->num_planes = info->mem_planes），所以现在
         *   能跑通 —— 但那是"驱动不检查"，不是"我们传对了"。
         *
         *   别的驱动、或上游 rkisp 后续加上入参校验后，传 0 会直接
         *   返回 -EINVAL。症状是"换块板子/升级内核后摄像头打不开"，
         *   而根因在用户态少填一个字段，事后归因极难。
         *
         *   ★ 填 1 的依据（内核 rkisp1-capture.c:1084）：
         *       pixm->num_planes = info->mem_planes;
         *     NV12 虽有两个分量平面（Y/UV），但它是半平面紧凑布局，
         *     两块共享同一段 DMA 内存 → mem_planes == 1。
         *     驱动甚至在 rkisp1-capture.c:786 专门处理
         *     "1 个 plane 但 2 个分量"：让 plane_fmt[0].sizeimage
         *     累计全部分量（Y + UV），并据此算出 UV 的 DMA 地址。
         *
         *   ⚠️ 本项目只支持 mem_planes == 1 的格式（NV12 / NV21 等
         *      半平面格式）。若要支持真多平面格式（如 YUV420M，
         *      mem_planes == 3），这里不能写死 1 —— 那时应先用
         *      VIDIOC_G_FMT / VIDIOC_TRY_FMT 探测，或按格式查表。*/
        st_v4l2fmt.fmt.pix_mp.num_planes    = 1u;
    }
    else
    {
        st_v4l2fmt.type                     = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        st_v4l2fmt.fmt.pix.width            = pst_cfg->u32_width;
        st_v4l2fmt.fmt.pix.height           = pst_cfg->u32_height;
        st_v4l2fmt.fmt.pix.pixelformat      = pst_cfg->u32_pixelformat;
        st_v4l2fmt.fmt.pix.field            = V4L2_FIELD_ANY;
    }

    s32_ret = xioctl(s32_fd, (uint64_t)VIDIOC_S_FMT, &st_v4l2fmt);
    if (s32_ret < 0)
    {
        int32_t s32_err = errno;
        CAM_LOG("Failed to set VIDIOC_S_FMT(%s %ux%u): errno=%d(%s)",
                v4l2_fourcc_to_string(pst_cfg->u32_pixelformat),
                pst_cfg->u32_width, pst_cfg->u32_height,
                s32_err, strerror(s32_err));
        return -2;
    }

    /*   S_FMT 是 input/output ioctl：内核会在【同一个结构体】上
     *   回填实际生效值，所以这里直接读 st_v4l2fmt 就是正确的回读，
     *   不必再补一次 VIDIOC_G_FMT（多一次 ioctl 且可能读到中间状态）。
     *
     *   但"读回来"不等于"校验过" —— 驱动可以静默改成别的值，
     *      下面的三项检查才是真正把关的地方。*/
    if (1u == pst_actual->u32_ismplane)
    {
        pst_actual->u32_fourcc       = st_v4l2fmt.fmt.pix_mp.pixelformat;
        pst_actual->u32_width        = st_v4l2fmt.fmt.pix_mp.width;
        pst_actual->u32_height       = st_v4l2fmt.fmt.pix_mp.height;
        pst_actual->u32_bytesperline = st_v4l2fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
        pst_actual->u32_sizeimage    = st_v4l2fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    }
    else
    {
        pst_actual->u32_fourcc       = st_v4l2fmt.fmt.pix.pixelformat;
        pst_actual->u32_width        = st_v4l2fmt.fmt.pix.width;
        pst_actual->u32_height       = st_v4l2fmt.fmt.pix.height;
        pst_actual->u32_bytesperline = st_v4l2fmt.fmt.pix.bytesperline;
        pst_actual->u32_sizeimage    = st_v4l2fmt.fmt.pix.sizeimage;
    }

    /* ---------- 回读校验①：像素格式 ----------
     * 下游按请求的格式解析（如 NV12 的 Y/UV 布局）。
     * 驱动给了别的格式时，NV12 当 YUYV 解析不会报错，只会花屏。*/
    if (pst_actual->u32_fourcc != pst_cfg->u32_pixelformat)
    {
        CAM_LOG("V4L2 did not adopt the requested format. %s(0x%08X), actually %s(0x%08X)",
                v4l2_fourcc_to_string(pst_cfg->u32_pixelformat),
                pst_cfg->u32_pixelformat,
                v4l2_fourcc_to_string(pst_actual->u32_fourcc),
                pst_actual->u32_fourcc);
    }

    /* ---------- 回读校验②：分辨率 ----------
     * ★★ 必须检查，且必须告警 —— 这是"静默错图"的第二条通路。
     *
     *   rkisp 的 rkisp1_try_fmt() 对越界分辨率做 clamp（不是拒绝）：
     *       pixm->width  = clamp_t(u32, pixm->width, MIN, max_widths[id]);
     *       pixm->height = clamp_t(u32, pixm->height, MIN, max_heights[id]);
     *   于是"请求一个超限的分辨率"不会返回错误，而是**悄悄换成别的尺寸**。
     *
     *   为什么后果严重（比 fourcc 不匹配更隐蔽）：
     *     v4l2_capture.c 用 sizeimage 反推 ver_stride
     *     （sizeimage = hor_stride × ver_stride × 1.5），
     *     而下游 RTSP 的 SPS/PPS、MPP 编码器的 w/h 都取自
     *     pst_actual —— 只要**所有下游都改用回读值**就自洽。
     *     ⚠️ 但任何一处仍按"我请求的 1080"硬编码，画面就会错位/撕裂，
     *        而日志里一条错误都没有。
     *
     *   这里只告警不返回失败：分辨率被改成另一个合法值（如 1920x1088）
     *   本身是可用的（下游统一按回读值走即可），是否接受由调用方决定。
     *   若调用方要求"必须精确"，应比对 pst_actual 与 pst_cfg 后自行放弃。*/
    if ((pst_actual->u32_width  != pst_cfg->u32_width) ||
        (pst_actual->u32_height != pst_cfg->u32_height))
    {
        CAM_LOG("V4L2 changed the requested size: %ux%u -> %ux%u "
                "(rkisp clamps out-of-range sizes instead of rejecting)",
                pst_cfg->u32_width, pst_cfg->u32_height,
                pst_actual->u32_width, pst_actual->u32_height);
    }

    /* ---------- 回读校验③：sizeimage / bytesperline 不得为 0 ----------
     * ★ 这两项是下游的**输入**，为零会让它们算出垃圾：
     *     v4l2_capture.c 由 sizeimage 反推 ver_stride
     *       （见其注释：由 sizeimage 反推，而不是把 height 上对齐 16）
     *   驱动未实现该字段时会留 0，那时算出 ver_stride=0，
     *   后续按 0 行距解析 → 图像完全错乱，而此处若不拦，
     *   排查会从"图像错乱"一路查到编码器，方向完全偏。
     *
     *   ⚠️ 0 是**明确无效**（NV12 至少 hor_stride × height × 1.5 字节），
     *      所以这里判失败而不是告警 —— 与上面两项性质不同。*/
    if ((0u == pst_actual->u32_sizeimage) || (0u == pst_actual->u32_bytesperline))
    {
        CAM_LOG("driver returned zero sizeimage(%u)/bytesperline(%u) "
                "for %ux%u -- unusable for downstream stride calc",
                pst_actual->u32_sizeimage, pst_actual->u32_bytesperline,
                pst_actual->u32_width, pst_actual->u32_height);
        return -3;
    }

    /* 正常路径也留一条：便于对照"驱动实际给了什么"，
     * 排查花屏/错位时这是第一个要看的值。*/
    CAM_LOG("format negotiated: %s %ux%u stride=%u sizeimage=%u mplane=%u",
            v4l2_fourcc_to_string(pst_actual->u32_fourcc),
            pst_actual->u32_width, pst_actual->u32_height,
            pst_actual->u32_bytesperline, pst_actual->u32_sizeimage,
            pst_actual->u32_ismplane);

    return 0;
}

/**
 * @brief   设置帧率
 * @param   s32_fd        设备 fd
 * @param   u32_ismplane  是否用 MPLANE 类型的 ioctl（1=是, 0=否）；来自
 *                        v4l2_device_set_format 回填的 v4l2_format_t.u32_ismplane
 * @param   u32_fps       帧率；传 0 表示跳过设置直接返回成功
 * @return  0: 成功; -1: 参数错误; -2: 驱动不支持该帧率
 * @note    非阻塞。部分驱动不支持 VIDIOC_S_PARM，返回 -2 时上层可忽略。
 */
int32_t v4l2_device_set_fps(int32_t s32_fd, uint32_t u32_ismplane,
                            uint32_t u32_fps)
{
    int32_t ret = 0;
    struct v4l2_streamparm st_sp;

    if ((s32_fd < 0) || (u32_ismplane > 1u))
    {
        CAM_LOG("invalid params: fd=%d, mplane=%u", s32_fd, u32_ismplane);
        return -1;
    }

    /* fps=0：不碰驱动，保持默认帧率 */
    if (0u == u32_fps)
    {
        CAM_LOG("fps=0, keep driver default");
        return 0;
    }

    (void)memset(&st_sp, 0, sizeof(st_sp));

    st_sp.type = buf_type_of(u32_ismplane);
    ret = xioctl(s32_fd, VIDIOC_G_PARM, &st_sp);
    if (0 > ret)
    {
        CAM_LOG("Failed to get VIDIOC_G_PARM, ret = %d", ret);
        return -1;
    }

    if (!(st_sp.parm.capture.capability & V4L2_CAP_TIMEPERFRAME))
    {
        CAM_LOG("ERROR: The driver does not support setting the frame rate.");
        return -2;
    }

    st_sp.parm.capture.timeperframe.numerator = 1;
    st_sp.parm.capture.timeperframe.denominator = u32_fps;

    ret = xioctl(s32_fd, VIDIOC_S_PARM, &st_sp);
    if (ret < 0)
    {
        CAM_LOG("Failed to set the framerate.");
        return -2;
    }

    CAM_LOG("request fps:%u actual fps:%u/%u", 
        u32_fps, 
        st_sp.parm.capture.timeperframe.numerator,
        st_sp.parm.capture.timeperframe.denominator);

    return 0;
}

/**
 * @brief   申请缓冲、导出 dma-buf fd 并建立 CPU 映射
 * @param   s32_fd        设备 fd
 * @param   u32_ismplane  是否用 MPLANE 类型的 ioctl（1=是, 0=否）；来自
 *                        v4l2_device_set_format 回填的 v4l2_format_t.u32_ismplane
 * @param   u32_count     缓冲数量，须在 1~V4L2_BUFFER_COUNT_MAX 之间
 * @param   past_bufs     输出缓冲数组，长度至少 u32_count；不可为 NULL
 * @return  0: 成功; -1: 参数错误;
 *          -2: VIDIOC_REQBUFS 失败 / 驱动给的缓冲数不等于 u32_count /
 *              VIDIOC_QUERYBUF 失败 / 缓冲长度为 0 / mmap 或 EXPBUF 失败
 * @note    非阻塞。失败时内部会回滚已建资源并归还驱动侧缓冲，
 *          调用方无需清理。
 *          ★ 缓冲计数不符一律判失败，不做降级。
 *          ★ 每个缓冲占【两个 fd】：设备 fd（自持）与 EXPBUF 导出的
 *            dma-buf fd（每缓冲一个）。两者均须由 v4l2_device_close 释放。
 *          ★ EXPBUF 属可选能力（V4L2_CAP_... 未单独标志位）。个别驱动
 *            不支持时本函数会失败；若需兼容，可在 EXPBUF 失败处降级为
 *            "只有 p_start、s32_dma_fd = -1"，代价是回退到 memcpy 路径。
 */
int32_t v4l2_device_request_buffers(int32_t s32_fd, uint32_t u32_ismplane,
                                    uint32_t u32_count,
                                    v4l2_buffer_t *past_bufs)
{
    struct v4l2_requestbuffers st_req;
    struct v4l2_buffer         st_buf;
    struct v4l2_plane          st_plane;
    struct v4l2_exportbuffer   st_exp;
    uint32_t                   u32_ready = 0;
    uint32_t                   u32_len;
    uint32_t                   u32_i;
    int32_t                    s32_ret = -1;

    if ((s32_fd < 0) || (NULL == past_bufs) || (0 == u32_count) ||
        (u32_count > V4L2_BUFFER_COUNT_MAX) || (u32_ismplane > 1u))
    {
        CAM_LOG("invalid params: fd=%d, count=%u, mplane=%u",
                s32_fd, u32_count, u32_ismplane);
        return -1;
    }

    /* 输出数组先清零。回滚时只认 u32_ready 计数，不依赖数组已清零，
     * 这样调用方不用预先 memset，也不会误 munmap 到垃圾指针。*/
    (void)memset(past_bufs, 0, sizeof(past_bufs[0]) * u32_count);

    /* ---------- ① 向驱动申请缓冲（QUERYBUF 之前必须做）---------- */
    (void)memset(&st_req, 0, sizeof(st_req));
    st_req.count  = u32_count;
    st_req.type   = buf_type_of(u32_ismplane);
    st_req.memory = V4L2_MEMORY_MMAP;

    if (xioctl(s32_fd, (uint64_t)VIDIOC_REQBUFS, &st_req) < 0)
    {
        int32_t s32_err = errno;
        CAM_LOG("VIDIOC_REQBUFS failed(count=%u): errno=%d(%s)",
                u32_count, s32_err, strerror(s32_err));
        return -2;
    }

    /* ★ 个数不足一律判失败，不做降级。
     *   调用方是按 u32_count 遍历 past_bufs 的，少一个就会踩到空槽
     *   （表现为读写 NULL 指针），比"直接报错"难查得多。
     *   rkisp 在内存紧张时确实会少给缓冲，这时必须让上层明确知道并处理。*/
    if (st_req.count != u32_count)
    {
        CAM_LOG("not enough buffers: requested %u, driver gave %u", u32_count, st_req.count);
        s32_ret = -2;
        goto cleanup;
    }

    /* ---------- ② 逐个 QUERYBUF + EXPBUF + mmap ---------- */
    for (u32_i = 0; u32_i < u32_count; u32_i++)
    {
        (void)memset(&st_buf, 0, sizeof(st_buf));
        (void)memset(&st_plane, 0, sizeof(st_plane));

        st_buf.type   = buf_type_of(u32_ismplane);
        st_buf.memory = V4L2_MEMORY_MMAP;
        st_buf.index  = u32_i;

        if (1u == u32_ismplane)
        {
            /* ★ 多平面：plane 数组必须挂到 buf 上，并声明平面个数。
             *   不挂的话驱动无处回填 mem_offset/length，读到的全是 0。*/
            st_buf.m.planes = &st_plane;
            st_buf.length   = 1u;
        }

        if (xioctl(s32_fd, (uint64_t)VIDIOC_QUERYBUF, &st_buf) < 0)
        {
            int32_t s32_err = errno;
            CAM_LOG("VIDIOC_QUERYBUF failed(index=%u): errno=%d(%s)",
                    u32_i, s32_err, strerror(s32_err));
            goto cleanup;
        }

        /* ★ 长度 = 这一个缓冲的【字节数】，不是缓冲个数。
         *   单平面取 st_buf.length，多平面取 st_plane.length。
         *   （若误传缓冲个数，只会映射几字节，一访问就 SIGBUS）*/
        u32_len = (1u == u32_ismplane) ? st_plane.length : st_buf.length;
        if (0 == u32_len)
        {
            CAM_LOG("driver returned zero buffer length(index=%u)", u32_i);
            goto cleanup;
        }

        /* ---------- ② -1 导出 dma-buf fd（零拷贝主路）----------
         * ★ 必须在 QUERYBUF 之后：EXPBUF 要求缓冲已存在。
         * ★ O_CLOEXEC：防止将来 fork/exec 时把一串 dma fd 泄进子进程。
         *   本进程内仍能正常 dup/传递（CLOEXEC 只影响 exec）。*/
        (void)memset(&st_exp, 0, sizeof(st_exp));
        st_exp.type  = buf_type_of(u32_ismplane);
        st_exp.index = u32_i;
        st_exp.flags = O_CLOEXEC;
        if (1u == u32_ismplane)
        {
            /* 多平面要指明导的是哪个平面。plane 数组须在调用前可达：
             * 内核会往 st_exp.plane 写入实际平面号。*/
            st_exp.plane = 0u;
        }

        if (xioctl(s32_fd, (uint64_t)VIDIOC_EXPBUF, &st_exp) < 0)
        {
            int32_t s32_err = errno;
            CAM_LOG("VIDIOC_EXPBUF failed(index=%u): errno=%d(%s)",
                    u32_i, s32_err, strerror(s32_err));
            goto cleanup;
        }

        past_bufs[u32_i].s32_dma_fd = st_exp.fd;

        /* ---------- ② -2 mmap（CPU 视图，生产路径也需要）----------
         *
         * ★★ 这不是"dma-buf 的备用方案"，而是【同一块内存的另一个句柄】：
         *    EXPBUF 与 mmap 用的是同一个 offset（多平面取
         *    st_plane.m.mem_offset），只是交给不同的消费者：
         *      s32_dma_fd → 别的驱动（MPP 编码器 import）
         *      p_start    → CPU 指令（RGA 的 VA 导入、调试 dump）
         *
         * ★ 为什么必须做（两个生产消费者，不是只有调试）：
         *    ① RGA 运动侦测：lib/vision/scaler/scaler.c 用
         *       wrapbuffer_handle(p_vaddr) 走 VA 导入通路，
         *       p_vaddr 为 NULL 时直接返回 -1（运动侦测失效）。
         *    ② 调试：capture_test 用 p_start dump 帧看像素。
         *
         * ★ 但生产路径【不要】用它 memcpy 整帧数据 —— 那等于把
         *   dma-buf 省下的带宽又赔回去（1080p30 整帧拷贝 93MB/s）。
         *   要传整帧给别的设备时，传 s32_dma_fd。
         *   RGA 能用是因为它按 VA 导入只读 Y 平面（缩放成 320x176），
         *   不碰色度平面。*/
        past_bufs[u32_i].p_start = mmap(NULL, u32_len,
                                        PROT_READ | PROT_WRITE,
                                        MAP_SHARED, s32_fd,
                                        (off_t)((1u == u32_ismplane)
                                                ? st_plane.m.mem_offset
                                                : st_buf.m.offset));
        if (MAP_FAILED == past_bufs[u32_i].p_start)
        {
            int32_t s32_err = errno;
            CAM_LOG("mmap failed(index=%u, len=%u): errno=%d(%s)",
                    u32_i, u32_len, s32_err, strerror(s32_err));
            past_bufs[u32_i].p_start = NULL;
            goto cleanup;
        }

        past_bufs[u32_i].u32_length = u32_len;
        past_bufs[u32_i].u32_index  = u32_i;
        u32_ready++;
    }

    CAM_LOG("requested %u buffers: dma-buf exported + mmap (mplane=%u)",
            u32_ready, u32_ismplane);
    s32_ret = 0;

cleanup:
    if (0 != s32_ret)
    {
        /* ★ 回滚：只处理本次已就绪的那几个。
         *   用 u32_ready 计数，而不是判 p_start 是否为空 ——
         *   后者在调用方未清零数组时会把垃圾指针交给 munmap。*/
        for (u32_i = 0; u32_i < u32_ready; u32_i++)
        {
            (void)munmap(past_bufs[u32_i].p_start, past_bufs[u32_i].u32_length);
            past_bufs[u32_i].p_start = NULL;

            /* ★ dma fd 是真实 fd，不关就泄漏。反复 start/stop 会耗尽
             *   进程 fd（默认上限 1024）。*/
            if (past_bufs[u32_i].s32_dma_fd >= 0)
            {
                (void)close(past_bufs[u32_i].s32_dma_fd);
                past_bufs[u32_i].s32_dma_fd = -1;
            }

            past_bufs[u32_i].u32_length = 0;
        }

        /* 驱动侧缓冲也要归还：只解映射不还缓冲的话，
         * 调用方重试 REQBUFS 会拿到 -EBUSY（缓冲被本进程占着）*/
        (void)memset(&st_req, 0, sizeof(st_req));
        st_req.count  = 0;
        st_req.type   = buf_type_of(u32_ismplane);
        st_req.memory = V4L2_MEMORY_MMAP;
        (void)xioctl(s32_fd, (uint64_t)VIDIOC_REQBUFS, &st_req);

        CAM_LOG("buffer alloc failed, rolled back %u entries and released driver buffers",
                u32_ready);
    }

    return s32_ret;
}

/**
 * @brief   把指定缓冲重新入队（交给驱动填充）
 * @param   s32_fd        设备 fd
 * @param   u32_ismplane  是否用 MPLANE 类型的 ioctl（1=是, 0=否）
 * @param   u32_index     缓冲索引（来自 v4l2_buffer_t.u32_index）
 * @return  0: 成功; -1: 参数错误; -2: VIDIOC_QBUF 失败
 * @note    非阻塞。索引越界由驱动判为 -EINVAL。
 *          ★ 取帧后必须归还，否则可用缓冲逐个耗尽，DQBUF 最终永久超时。
 */
int32_t v4l2_device_queue_buffer(int32_t s32_fd, uint32_t u32_ismplane,
                                 uint32_t u32_index)
{
    struct v4l2_buffer st_buf;
    struct v4l2_plane  st_plane;
    int32_t            s32_err;

    if ((s32_fd < 0) || (u32_ismplane > 1u))
    {
        CAM_LOG("invalid params: fd=%d, mplane=%u", s32_fd, u32_ismplane);
        return -1;
    }

    (void)memset(&st_buf, 0, sizeof(st_buf));
    (void)memset(&st_plane, 0, sizeof(st_plane));

    st_buf.type   = buf_type_of(u32_ismplane);
    st_buf.memory = V4L2_MEMORY_MMAP;
    st_buf.index  = u32_index;

    if (1u == u32_ismplane)
    {
        /* 多平面必须挂上 plane 数组并声明个数，与 QUERYBUF 时一致 */
        st_buf.m.planes = &st_plane;
        st_buf.length   = 1u;
    }

    if (xioctl(s32_fd, (uint64_t)VIDIOC_QBUF, &st_buf) < 0)
    {
        s32_err = errno;
        CAM_LOG("VIDIOC_QBUF failed(index=%u): errno=%d(%s)",
                u32_index, s32_err, strerror(s32_err));
        return -2;
    }

    return 0;
}

/**
 * @brief   取出一帧已填充的缓冲
 * @param   s32_fd        设备 fd
 * @param   u32_ismplane  是否用 MPLANE 类型的 ioctl（1=是, 0=否）
 * @param   pu32_index    输出缓冲索引，不可为 NULL
 * @param   pu32_bytes    输出该帧字节数；可传 NULL 表示不关心
 * @param   pu64_pts_us   输出时间戳（微秒）；可传 NULL 表示不关心
 * @return  0: 成功; 1: 当前无帧可出（EAGAIN，非错误）;
 *          -1: 参数错误; -2: VIDIOC_DQBUF 失败
 * @note    ★ 非阻塞（fd 以 O_NONBLOCK 打开）：无帧就绪时立即返回 1，
 *          不会在此等待。上层须先 select() 再调用，否则会高频空转。
 *          ★ 时间戳时钟域由驱动决定（rkisp 为 MONOTONIC，即开机以来），
 *          切勿直接与 gettimeofday() 相减，详见 v4l2_capture.c 说明。
 *          ★ 返回 0 后必须把同一索引通过 v4l2_device_queue_buffer 归还。
 */
int32_t v4l2_device_dequeue_buffer(int32_t s32_fd, uint32_t u32_ismplane,
                                   uint32_t *pu32_index, uint32_t *pu32_bytes,
                                   uint64_t *pu64_pts_us)
{
    struct v4l2_buffer st_buf;
    struct v4l2_plane  st_plane;
    int32_t            s32_err;

    if ((s32_fd < 0) || (u32_ismplane > 1u) || (NULL == pu32_index))
    {
        CAM_LOG("invalid params: fd=%d, mplane=%u, index=%p",
                s32_fd, u32_ismplane, (void *)pu32_index);
        return -1;
    }

    (void)memset(&st_buf, 0, sizeof(st_buf));
    (void)memset(&st_plane, 0, sizeof(st_plane));

    st_buf.type   = buf_type_of(u32_ismplane);
    st_buf.memory = V4L2_MEMORY_MMAP;

    if (1u == u32_ismplane)
    {
        /* 与 QUERYBUF / QBUF 保持一致：plane 数组必须挂上并声明平面个数，
         * 否则驱动无处回填 bytesused 与 timestamp，读到全 0。*/
        st_buf.m.planes = &st_plane;
        st_buf.length   = 1u;
    }

    if (xioctl(s32_fd, (uint64_t)VIDIOC_DQBUF, &st_buf) < 0)
    {
        s32_err = errno;

        /* fd 是 O_NONBLOCK 的，无帧就绪时驱动立即返回 EAGAIN。
         * 这是"暂时没数据"而非故障：归一成返回值 1，让上层与真正的
         * 失败（-2）区分开，避免把正常空转计入错误统计。*/
        if (EAGAIN == s32_err)
        {
            CAM_LOG("VIDIOC_DQBUF failed: EAGAIN");
            return 1;
        }

        CAM_LOG("VIDIOC_DQBUF failed: errno=%d(%s)", s32_err, strerror(s32_err));
        return -2;
    }

    *pu32_index = st_buf.index;

    if (NULL != pu32_bytes)
    {
        /* ★ 多平面下 st_buf.bytesused 是保留字段（读到的是平面个数，不是字节数），
         *   真实帧长只能从 plane.bytesused 取。*/
        *pu32_bytes = (1u == u32_ismplane) ? st_plane.bytesused : st_buf.bytesused;
    }

    if (NULL != pu64_pts_us)
    {
        *pu64_pts_us = ((uint64_t)st_buf.timestamp.tv_sec * 1000000ULL) +
                       (uint64_t)st_buf.timestamp.tv_usec;
    }

    return 0;
}

/**
 * @brief   启动码流
 * @param   s32_fd        设备 fd
 * @param   u32_ismplane  是否用 MPLANE 类型的 ioctl（1=是, 0=否）
 * @return  0: 成功; -1: 参数错误; -2: VIDIOC_STREAMON 失败
 * @note    非阻塞。
 */
int32_t v4l2_device_stream_on(int32_t s32_fd, uint32_t u32_ismplane)
{
    enum v4l2_buf_type e_type;

    if ((s32_fd < 0) || (u32_ismplane > 1u))
    {
        CAM_LOG("invalid params: fd=%d, mplane=%u", s32_fd, u32_ismplane);
        return -1;
    }

    e_type = (enum v4l2_buf_type)buf_type_of(u32_ismplane);

    if (xioctl(s32_fd, (uint64_t)VIDIOC_STREAMON, &e_type) < 0)
    {
        int32_t s32_err = errno;

        /* 常见失败：
         *   EINVAL —— 未做 REQBUFS，或 STREAMOFF 后没重新 QBUF
         *   EBUSY  —— 已在流中（部分驱动）
         * 都不是瞬态错误，交上层处理。*/
        CAM_LOG("VIDIOC_STREAMON failed(type=0x%X): errno=%d(%s)",
                (uint32_t)e_type, s32_err, strerror(s32_err));
        return -2;
    }

    CAM_LOG("stream on (type=0x%X)", (uint32_t)e_type);

    return 0;
}

/**
 * @brief   停止码流
 * @param   s32_fd        设备 fd
 * @param   u32_ismplane  是否用 MPLANE 类型的 ioctl（1=是, 0=否）
 * @return  0: 成功; -1: 参数错误; -2: VIDIOC_STREAMOFF 失败
 * @note    非阻塞。幂等：未建流时内核返回成功，无需特殊处理。
 *          ★ 副作用：STREAMOFF 会把【所有】缓冲退回 DEQUEUED 状态并
 *            丢弃队列中未取出的帧。若不重新 QBUF 就直接 STREAMON，
 *            会拿到 -EINVAL。
 *          ★ 本函数不释放缓冲（不解 mmap、不归还驱动），仅停流。
 *            资源释放由 v4l2_device_close 负责。
 *          ★ 返回 -2 且 errno 为 EINVAL 时，绝大多数情况是
 *            u32_ismplane 与实际设备类型不符（buf_type 传错）。
 */
int32_t v4l2_device_stream_off(int32_t s32_fd, uint32_t u32_ismplane)
{
    enum v4l2_buf_type e_type;

    if ((s32_fd < 0) || (u32_ismplane > 1u))
    {
        CAM_LOG("invalid params: fd=%d, mplane=%u", s32_fd, u32_ismplane);
        return -1;
    }

    /* 先校验再换算：脏值会让 buf_type_of 静默取 MPLANE 分支 */
    e_type = (enum v4l2_buf_type)buf_type_of(u32_ismplane);

    if (xioctl(s32_fd, (uint64_t)VIDIOC_STREAMOFF, &e_type) < 0)
    {
        int32_t s32_err = errno;

        /* 不吞 EINVAL：vb2 语义下它表示 buf_type 不匹配（编程错误），
         * 不是"未建流"。吞掉会让 ismplane 传反的 bug 彻底隐形。*/
        CAM_LOG("VIDIOC_STREAMOFF failed(type=0x%X): errno=%d(%s)",
                (uint32_t)e_type, s32_err, strerror(s32_err));
        return -2;
    }

    return 0;
}

/**
 * @brief   解除映射、释放 dma fd 并关闭设备
 * @param   s32_fd      设备 fd；小于 0 时直接返回成功
 * @param   past_bufs   缓冲数组，可为 NULL
 * @param   u32_count   缓冲数量
 * @return  0: 成功; -1: 参数错误，或 munmap / close 过程中出错（errno 保留）
 * @note    非阻塞。内部会 munmap 所有 p_start 非 NULL 的项、关闭所有
 *          s32_dma_fd >= 0 的项，最后 close(fd)。
 *          本函数不释放 past_bufs 本身（其内存由调用方持有）。
 *
 *          ★ 前置条件：调用方必须已停流（VIDIOC_STREAMOFF），且已确认
 *            没有任何线程仍在访问各缓冲。否则驱动可能仍在向已解除映射
 *            的内存 DMA 写数据；munmap 立即生效，正在读该缓冲的线程会
 *            踩到未映射地址而 SIGSEGV。
 *            零拷贝下还多一层约束：任何持有 s32_dma_fd 的下游（如已
 *            mpp_buffer_import 的编码器）必须已释放，否则它仍在读这块内存。
 *
 *          ★ dma fd 必须在此关闭：close(s32_fd) 只释放 V4L2 设备 fd，
 *            不会连带关闭 VIDIOC_EXPBUF 导出的那些 fd。
 *            按需推流反复 start/stop 时，不关会耗尽进程 fd（默认 1024）。
 *
 *          ★ 无需自行归还驱动侧缓冲：close(fd) 触发内核 vb2_queue_release，
 *            自动回收全部缓冲，不必额外发 REQBUFS(count=0)。
 *            若将来在此函数内补 REQBUFS(0)，签名须改为
 *            (s32_fd, u32_ismplane, past_bufs, u32_count)，以维持
 *            "fd 后紧跟 ismplane"的参数约定。
 */
int32_t v4l2_device_close(int32_t s32_fd, v4l2_buffer_t *past_bufs,
                          uint32_t u32_count)
{
    uint32_t u32_i;
    uint32_t u32_freed = 0;
    int32_t  s32_ret   = 0;

    /* fd 已无效：视为已关闭，按幂等直接返回成功。
     * 上层常写成 if (fd >= 0) { close(); fd = -1; }，
     * 这里再兜一层，避免重复调用被误报成错误。*/
    if (s32_fd < 0)
    {
        return 0;
    }

    /* ---------- 参数校验 ---------- */
    /* ★ 校验失败【不能】提前 return：那样会把 fd 泄漏掉。
     *   参数是调用方的错，但 fd 是我们持有的资源，必须释放。*/
    if (NULL == past_bufs)
    {
        if (0 != u32_count)
        {
            CAM_LOG("invalid params: bufs=NULL but count=%u", u32_count);
            s32_ret = -1;
        }
    }
    else if (u32_count > V4L2_BUFFER_COUNT_MAX)
    {
        /* 越界读会踩崩，宁可不解映射也要拦住 —— 缓冲泄漏是内存问题，
         * 越界读属于内存破坏，后者严重得多。*/
        CAM_LOG("invalid params: count=%u exceeds max %u",
                u32_count, V4L2_BUFFER_COUNT_MAX);
        s32_ret = -1;
    }
    else
    {
        /* ---------- ① 释放每缓冲资源（mmap + dma fd）---------- */
        for (u32_i = 0; u32_i < u32_count; u32_i++)
        {
            if (NULL != past_bufs[u32_i].p_start)
            {
                /* munmap(p, 0) 返回 EINVAL 且不解除任何映射。
                 * request_buffers 成功时 length 必然 > 0，为 0 说明内部
                 * 状态已损坏，提前拦下以免静默留下一个悬空映射。*/
                if (0 == past_bufs[u32_i].u32_length)
                {
                    CAM_LOG("skip munmap: index=%u has p_start but zero length", u32_i);
                }
                else if (munmap(past_bufs[u32_i].p_start,
                                past_bufs[u32_i].u32_length) < 0)
                {
                    /* ★ 单个失败不中断循环：其余缓冲仍须释放。
                     *   中途 return 会把剩下的全泄漏掉，比"部分失败"更糟。*/
                    int32_t s32_err = errno;
                    CAM_LOG("munmap failed(index=%u, addr=%p, len=%u): errno=%d(%s)",
                            u32_i, past_bufs[u32_i].p_start,
                            past_bufs[u32_i].u32_length,
                            s32_err, strerror(s32_err));
                    s32_ret = -1;
                }

                /* ★ 无论成功与否都置空：防止调用方二次 close 时重复 munmap。
                 *   对已解除的地址再 munmap 属未定义行为，可能误伤相邻映射；
                 *   裸指针比"映射还在"危险得多。*/
                past_bufs[u32_i].p_start    = NULL;
                past_bufs[u32_i].u32_length = 0;
            }

            if (past_bufs[u32_i].s32_dma_fd >= 0)
            {
                /* 同理：失败也置 -1。留着已关闭的 fd 号，二次 close 时
                 * 若该号已被别的线程复用，关掉的就是别人的 fd。*/
                if (close(past_bufs[u32_i].s32_dma_fd) < 0)
                {
                    int32_t s32_err = errno;
                    CAM_LOG("close(dma_fd=%d, index=%u) failed: errno=%d(%s)",
                            past_bufs[u32_i].s32_dma_fd, u32_i,
                            s32_err, strerror(s32_err));
                    s32_ret = -1;
                }

                past_bufs[u32_i].s32_dma_fd = -1;
            }

            u32_freed++;
        }
    }

    /* ---------- ② 关闭设备 ---------- */
    /* ★ 不用 xioctl 那套 EINTR 重试，close 也不能重试：
     *   Linux 上 close() 返回 EINTR 时 fd 已在内核侧释放，
     *   重试可能关掉另一个恰好复用了该号的新 fd（经典踩坑）。*/
    if (close(s32_fd) < 0)
    {
        int32_t s32_err = errno;
        CAM_LOG("close(fd=%d) failed: errno=%d(%s)",
                s32_fd, s32_err, strerror(s32_err));
        s32_ret = -1;
    }

    CAM_LOG("device closed: fd=%d, released=%u/%u", s32_fd, u32_freed, u32_count);

    return s32_ret;
}