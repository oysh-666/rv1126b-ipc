/**
 * @file    v4l2.h
 * @brief   V4L2 采集 HAL：设备层 + 采集层
 * @author  oysh
 * @date    2026-09-13
 *
 * 分层说明：
 *   1. Device 层（v4l2_device.c）—— 直接封装 ioctl，只被 Capture 层调用；
 *   2. Capture 层（v4l2_capture.c）—— 对外公共 API，通过 sink 回调
 *      向上推送帧。
 *
 * ★ 本模块【不认识】帧池、总线、编码器等任何上层概念。
 *   帧的去向由 sink 回调决定，回收由调用方调用 v4l2_capture_release()。
 *   因此本头文件不 include 上层任何头文件，可单独编译与测试。
 *
 * 典型用法（接到帧池）：
 *
 *     v4l2_config_t st_cfg;
 *     memset(&st_cfg, 0, sizeof(st_cfg));
 *     strncpy(st_cfg.str_device, "/dev/video0", sizeof(st_cfg.str_device) - 1);
 *     st_cfg.u32_width       = 1920;
 *     st_cfg.u32_height      = 1080;
 *     st_cfg.u32_fps         = 30;
 *     st_cfg.u32_pixelformat = V4L2_PIX_FMT_NV12;   // 直接用内核宏
 *     st_cfg.u32_buffer_count = 8;
 *
 *     v4l2_capture_t *pst_cap = v4l2_capture_create(&st_cfg);
 *     if (NULL == pst_cap)
 *     {
 *         return -1;
 *     }
 *
 *     // 接线：
 *     //   采集 → 帧池：fn_push 里调 frame_pool_push()
 *     //   帧池 → 采集：回收回调里调 v4l2_capture_release()
 *     (void)v4l2_capture_set_sink(pst_cap, on_frame_from_cam, pst_pool);
 *
 *     (void)v4l2_capture_start(pst_cap);
 *     // ... 运行中 ...
 *     (void)v4l2_capture_stop(pst_cap);
 *     v4l2_capture_destroy(pst_cap);   // 释放 pst_cap，调用方无需再 free
 *     pst_cap = NULL;
 *
 * 返回值约定（全模块统一）：
 *     0  = 成功
 *    -1  = 参数错误
 *    -2  = 系统调用失败（errno 由被调方保留）
 *    其他负数含义见各函数说明。
 */

#ifndef V4L2_H_
#define V4L2_H_

/* 像素格式等 V4L2 ABI 常量来自内核 UAPI 头文件。
 * 必须放在这里而不是 .c 里：调用者要用 V4L2_PIX_FMT_NV12 之类的宏填配置。 */
#include <linux/videodev2.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 * 1. 常量
 * ================================================================ */

/** 设备路径最大长度（含结尾 '\0'）*/
#define V4L2_DEVICE_PATH_MAX    (64)

/** 缓冲队列深度上限（受内核 VIDIOC_REQBUFS 限制）*/
#define V4L2_BUFFER_COUNT_MAX   (8)

/* ================================================================
 * 3. 类型定义
 * ================================================================ */

/*
 * ★ 像素格式【不再自定义枚举】，直接用内核 UAPI 的 V4L2_PIX_FMT_*。
 *
 * 为什么：
 *   1. 驱动 ABI 就是 fourcc，中间多一层枚举 = 多一次转换、多一处出错点；
 *   2. 内核已定义全部格式，自定义宏/枚举属重复造轮子，且可能与内核失步；
 *   3. 少一层映射后，S_FMT 请求值可直接与驱动回读值比对，判断驱动是否采纳。
 *
 * 常用 fourcc（内存里按小端读即 ASCII 字符串）：
 *   V4L2_PIX_FMT_NV12    0x3231564E   "NV12"   YUV420 半平面（rkisp 主通路）
 *   V4L2_PIX_FMT_NV21    0x3132564E   "NV21"
 *   V4L2_PIX_FMT_YUYV    0x56595559   "YUYV"   YUV422 打包
 *   V4L2_PIX_FMT_MJPEG   0x47504A4D   "MJPG"
 *   V4L2_PIX_FMT_H264    0x34363248   "H264"
 *   V4L2_PIX_FMT_RGB24   0x33424752   "RGB3"
 */

/**
 * @brief   采集配置（创建实例时传入）
 */
typedef struct
{
    char     str_device[V4L2_DEVICE_PATH_MAX];  /**< 设备节点路径，须以 '\0' 结尾 */
    uint32_t u32_width;                         /**< 期望宽度，须 > 0 */
    uint32_t u32_height;                        /**< 期望高度，须 > 0 */
    uint32_t u32_fps;                           /**< 期望帧率，0 表示不设置 */
    uint32_t u32_pixelformat;                   /**< 期望像素格式，填 V4L2_PIX_FMT_* */
    uint32_t u32_buffer_count;                  /**< 申请缓冲数，取值范围 1~V4L2_BUFFER_COUNT_MAX */
} v4l2_config_t;

/**
 * @brief   实际生效的格式（由驱动协商后回填）
 */
typedef struct
{
    uint32_t u32_fourcc;        /**< V4L2 四字符码，如 V4L2_PIX_FMT_NV12 */
    uint32_t u32_width;         /**< 实际宽度 */
    uint32_t u32_height;        /**< 实际高度 */
    uint32_t u32_bytesperline;  /**< 每行字节数（含驱动对齐填充）*/
    uint32_t u32_sizeimage;     /**< 单帧图像字节数 */
    uint32_t u32_ismplane;      /**< 是否用 MPLANE 类型的 ioctl（1=是, 0=否）
                                 *
                                 *  ⚠️ 名字里的 "mplane" 指的是
                                 *  V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE 这个
                                 *  **API 形态**，不是"这块格式有多个内存平面"。
                                 *
                                 *  对我们的 NV12 来说它是 1，但缓冲区里
                                 *  只有 **1 个平面**（sizeimage 全在
                                 *  plane[0] 里）—— NV12 是半平面紧凑布局，
                                 *  Y/UV 共享同一段 DMA 内存。
                                 *  见 v4l2_device_set_format() 里的详细说明。
                                 *
                                 *  ★ 判据来自 VIDIOC_QUERYCAP 的
                                 *    V4L2_CAP_VIDEO_CAPTURE_MPLANE 位，
                                 *    不要靠猜格式推。*/
} v4l2_format_t;

/**
 * @brief   单个采集缓冲
 * @note    ★★ 同一块 DMA 内存有【两个句柄】，它们并列存在、不互相替代：
 *
 *            s32_dma_fd（VIDIOC_EXPBUF 导出）→ 给别的驱动用
 *            p_start   （mmap）              → 给 CPU 用
 *
 *          ★ 走 dma-buf 省掉的是【memcpy】，不是【mmap】。
 *            mmap 只是建页表（几乎无开销），贵的是每帧拷几 MB。
 *            旧实现 mpp_buffer_get + memcpy(3.1MB) 在 1080p30 下
 *            白烧 93MB/s —— 那才是要优化掉的东西。
 *
 *          ★ p_start 在【生产路径】上也是必需的，不能省：
 *            · MPP 视频编码器走 s32_dma_fd（零拷贝 import）
 *            · RGA 运动侦测的 scaler 走 p_start（VA 导入通路）
 *              见 lib/vision/scaler/scaler.c —— 它明确要求
 *              p_vaddr 非 NULL，否则直接返回 -1。
 *            · 调试路径（dump 帧、看像素）也用它
 *            所以 v4l2_device_request_buffers() 必然建立映射。
 *
 *          ⚠️ 生产路径【不要】用 p_start 去 memcpy 整帧数据 —— 那会
 *            把 dma-buf 省下的带宽又赔回去。RGA 之所以能用，是因为
 *            它按 VA 导入只读取 Y 平面（缩放成 320x176 的小图），
 *            不碰色度平面，开销可忽略。
 *            真要拷整帧，应该传 s32_dma_fd 而不是拷 p_start。
 */
typedef struct
{
    int32_t   s32_dma_fd;       /**< dma-buf fd（由 VIDIOC_EXPBUF 导出），-1 表示无效 */
    void     *p_start;          /**< mmap 起始地址（与 s32_dma_fd 同一块内存）；
                                     NULL 表示未映射。★ 生产路径需要它，见上方说明 */
    uint32_t  u32_length;       /**< 映射长度（字节）*/
    uint32_t  u32_index;        /**< 驱动侧缓冲索引，入队时使用 */
} v4l2_buffer_t;

/**
 * @brief   采集统计（由 v4l2_capture_get_stats 回填）
 */
typedef struct
{
    uint64_t u64_frames;            /**< 成功出帧总数 */
    uint64_t u64_timeouts;          /**< 出帧超时次数 */
    uint64_t u64_errors;            /**< 出帧错误次数 */
    uint64_t u64_pool_exhausted;    /**< 帧池满导致丢帧次数 */
    uint64_t u64_bytes;             /**< 累计出帧字节数 */

    /* ---- 瞬时状态：看采集是否被下游拖住 ----
     * ★ 驱动侧可用缓冲数。它持续偏小（接近 0）说明下游归还太慢 ——
     *   驱动会因缺空缓冲而停止出帧，表现为帧率掉下来。
     *   ★ 与 frame_pool 的 in_flight 对照着看：
     *     in_flight 高 + 可用缓冲低  → 下游积压（消费者跟不上）
     *     in_flight 低 + 可用缓冲低  → 驱动自身问题
     * ★ 值为 -1 表示当前实例未登记（如由外部直接 queue 的模式）。*/
    int32_t  s32_buffers_available; /**< 驱动可立即填充的空缓冲数 */
    uint32_t u32_buffer_count;      /**< 驱动缓冲总数 */
} v4l2_stats_t;

/**
 * @brief   采集实例句柄（不透明，完整定义在 v4l2_capture.c）
 */
typedef struct v4l2_capture_t v4l2_capture_t;

/* ================================================================
 * 4. Device 层接口（内部使用，仅 v4l2_capture.c 调用）
 * ================================================================ */

/**
 * @brief   打开 V4L2 设备节点
 * @param   str_dev     设备路径，不可为 NULL，须以 '\0' 结尾
 * @return  >=0: 文件描述符; -1: 参数错误; -2: open 失败（errno 保留）
 * @note    非阻塞调用。
 */
int32_t v4l2_device_open(const char *str_dev);

/**
 * @brief   协商并设置像素格式
 * @param   s32_fd      设备 fd（由 v4l2_device_open 返回）
 * @param   pst_cfg     期望配置，不可为 NULL
 * @param   pst_actual  输出实际生效格式，不可为 NULL
 * @return  0: 成功; -1: 参数错误; -2: VIDIOC_S_FMT 失败
 * @note    非阻塞。失败时不修改 pst_actual 内容。不转移内存所有权。
 */
int32_t v4l2_device_set_format(int32_t s32_fd, const v4l2_config_t *pst_cfg,
                               v4l2_format_t *pst_actual);

/**
 * @brief   设置帧率
 * @param   s32_fd        设备 fd
 * @param   u32_ismplane  是否用 MPLANE 类型的 ioctl（1=是, 0=否）；
 *                        来自 v4l2_device_set_format 回填的
 *                        v4l2_format_t.u32_ismplane。
 *                        ★ 与"缓冲区有几个内存平面"无关，详见
 *                          v4l2_format_t.u32_ismplane 的说明
 * @param   u32_fps       帧率；传 0 表示跳过设置直接返回成功
 * @return  0: 成功; -1: 参数错误; -2: 驱动不支持该帧率
 * @note    非阻塞。部分驱动不支持 VIDIOC_S_PARM，返回 -2 时上层可忽略。
 */
int32_t v4l2_device_set_fps(int32_t s32_fd, uint32_t u32_ismplane,
                            uint32_t u32_fps);

/**
 * @brief   申请并 mmap 采集缓冲
 * @param   s32_fd        设备 fd
 * @param   u32_ismplane  是否用 MPLANE 类型的 ioctl（1=是, 0=否）；
 *                        来自 v4l2_device_set_format 回填的
 *                        v4l2_format_t.u32_ismplane。
 *                        ★ 与"缓冲区有几个内存平面"无关
 * @param   u32_count     缓冲数量，须在 1~V4L2_BUFFER_COUNT_MAX 之间
 * @param   past_bufs     输出缓冲数组，长度至少 u32_count；不可为 NULL
 * @return  0: 成功; -1: 参数错误;
 *          -2: VIDIOC_REQBUFS 失败 / 驱动给的缓冲数不等于 u32_count /
 *              VIDIOC_QUERYBUF 失败 / 缓冲长度为 0 / mmap 失败
 * @note    非阻塞。失败时内部会回滚已建立的 mmap 并归还驱动侧缓冲，
 *          调用方无需清理。
 *          ★ 缓冲计数不符一律判失败，不做降级。
 *
 *          ★ 本函数固定按【1 个内存平面】处理（st_buf.length = 1）：
 *            对 NV12 这类半平面格式正确（Y/UV 同在 plane[0]，
 *            见 v4l2_device_set_format 的说明）。
 *            若要支持真多平面格式（mem_planes > 1），须改为按
 *            QUERYBUF 回填的 plane 个数循环导出/mmap。
 */
int32_t v4l2_device_request_buffers(int32_t s32_fd, uint32_t u32_ismplane,
                                    uint32_t u32_count,
                                    v4l2_buffer_t *past_bufs);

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
                                 uint32_t u32_index);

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
 *          切勿直接与 gettimeofday() 相减。
 *          ★ 返回 0 后必须把同一索引通过 v4l2_device_queue_buffer 归还。
 */
int32_t v4l2_device_dequeue_buffer(int32_t s32_fd, uint32_t u32_ismplane,
                                   uint32_t *pu32_index, uint32_t *pu32_bytes,
                                   uint64_t *pu64_pts_us);

/**
 * @brief   启动码流
 * @param   s32_fd        设备 fd
 * @param   u32_ismplane  是否用 MPLANE 类型的 ioctl（1=是, 0=否）
 * @return  0: 成功; -1: 参数错误; -2: VIDIOC_STREAMON 失败
 * @note    非阻塞。
 */
int32_t v4l2_device_stream_on(int32_t s32_fd, uint32_t u32_ismplane);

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
int32_t v4l2_device_stream_off(int32_t s32_fd, uint32_t u32_ismplane);

/**
 * @brief   解除映射并关闭设备
 * @param   s32_fd      设备 fd；小于 0 时直接返回成功
 * @param   past_bufs   缓冲数组，可为 NULL
 * @param   u32_count   缓冲数量
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。内部会 munmap 所有 p_start 非 NULL 的项并 close(fd)。
 *          本函数不释放 past_bufs 本身（其内存由调用方持有）。
 *
 *          ★ 前置条件：调用方必须已停流（VIDIOC_STREAMOFF），且已确认
 *            没有任何线程仍在访问各缓冲。否则驱动可能仍在向已解除映射
 *            的内存 DMA 写数据；munmap 立即生效，正在读该缓冲的线程会
 *            踩到未映射地址而 SIGSEGV。
 *
 *          ★ 无需自行归还驱动侧缓冲：close(fd) 触发内核 vb2_queue_release，
 *            自动回收全部缓冲，不必额外发 REQBUFS(count=0)。
 *            若将来在此函数内补 REQBUFS(0)，签名须改为
 *            (s32_fd, u32_ismplane, past_bufs, u32_count)，以维持
 *            "fd 后紧跟 ismplane"的参数约定。
 */
int32_t v4l2_device_close(int32_t s32_fd, v4l2_buffer_t *past_bufs,
                          uint32_t u32_count);

/* ================================================================
 * 4. Capture 层接口（公共 API，其他模块使用）
 * ================================================================ */

/**
 * @brief   一帧采集结果（仅指针有效期内的裸描述，不含所有权）
 * @note    ★ 本结构体仅在 fn_push 回调期间有效；回调返回后其内容不可再用。
 *          需要长期持有帧的，应把 u32_token 与句柄抄到自己对象里。
 *          ★ s32_dma_fd 的所有权【属于本模块】，回调内不得 close，
 *          只可传给编码器 import，或 dup() 后自持。
 */
typedef struct
{
    uint32_t    u32_token;      /**< 不透明回收令牌，须原样存下；
                                     v4l2_capture_release() 用它归还缓冲 */
    int32_t     s32_dma_fd;     /**< 零拷贝 dma-buf fd；-1 表示无 */
    const void *p_vaddr;        /**< CPU 映射地址（调试用）；NULL 表示无 */
    uint32_t    u32_size;       /**< 本帧有效字节数 */
    uint32_t    u32_capacity;   /**< 映射总长度 */
    uint64_t    u64_pts_us;     /**< 时间戳（微秒） */

    /* ---- 格式：随帧携带，使本结构体自描述 ---- */
    /* ★ 为什么放在帧里而不是让调用方查一次 get_format 缓存起来：
     *   真相的所有者是采集层的 st_actual。随帧拷贝永远不会陈旧；
     *   缓存在调用方则一旦将来支持运行时改分辨率就会静默失配。*/
    uint32_t    u32_fourcc;     /**< 像素格式，如 V4L2_PIX_FMT_NV12 */
    uint32_t    u32_width;      /**< 宽（像素）*/
    uint32_t    u32_height;     /**< 高（像素）*/
    uint32_t    u32_stride;     /**< 每行字节数（含驱动对齐填充）*/
} v4l2_frame_t;

/**
 * @brief   帧推送回调（sink）—— 采集线程每取到一帧就调用一次
 * @param   p_ctx       v4l2_capture_set_sink 时传入的上下文
 * @param   pst_frame   帧描述，仅在本次调用期间有效
 * @return  0:  已接收。调用方【必须】在将来调 v4l2_capture_release() 归还
 *          非0: 拒收。采集层当场把缓冲交还驱动，本帧丢弃
 * @note    ★ 在【采集线程】上下文执行，不得阻塞。
 *          实现应当是"投递到队列后立即返回"（如 frame_pool_push()），
 *          绝不在本回调里做编码、写文件等耗时操作 —— 那会直接抽掉帧率。
 *          ★ 本回调【不得】调用 v4l2_capture_release()：
 *            那会在采集线程里递归归还，语义混乱。
 *          ★ 返回非 0 时不要存下 u32_token，该缓冲已归还。
 */
typedef int32_t (*v4l2_push_fn)(void *p_ctx, const v4l2_frame_t *pst_frame);

/**
 * @brief   创建采集实例
 * @param   pst_cfg  采集配置，不可为 NULL
 * @return  成功: 实例指针（须由 v4l2_capture_destroy 释放）;
 *          失败: NULL（参数错误或内存不足）
 * @note    非阻塞。
 *          ★ 转移内存所有权：返回的指针由调用方持有并负责释放。
 *          ★ 本函数不碰设备：open/建流都在 v4l2_capture_start 里。
 *          ★ 必须在 v4l2_capture_start 之前调用 v4l2_capture_set_sink
 *            接线，否则 start 返回 -1。
 */
v4l2_capture_t *v4l2_capture_create(const v4l2_config_t *pst_cfg);

/**
 * @brief   绑定帧去向（sink）
 * @param   pst_cap   采集实例，不可为 NULL
 * @param   fn_push   帧推送回调，不可为 NULL
 * @param   p_ctx     回传给 fn_push 的上下文，可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。
 *          ★ 必须在 v4l2_capture_start 之前调用；运行中改 sink 不受支持
 *            （需要停机重启），否则会出现"帧推给新 sink、回收回到旧 sink"。
 *          ★ 本模块不接管 fn_push / p_ctx 的生命周期，二者须比实例活得久。
 *          ★ 调用方还须持有一个采集实例指针用于 v4l2_capture_release()：
 *            典型做法是把实例指针自己作为 p_ctx 里的字段。
 */
int32_t v4l2_capture_set_sink(v4l2_capture_t *pst_cap,
                              v4l2_push_fn fn_push, void *p_ctx);

/**
 * @brief   归还帧（把缓冲交还驱动）
 * @param   pst_cap   采集实例，可为 NULL（此时直接返回）
 * @param   u32_token 帧描述里的 u32_token，原样传入
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。★ 可从【任意线程】调用（通常是消费者线程）。
 *          ★ 不归还的后果：可用缓冲逐个耗尽，采集停摘。
 *          ★ 采集已停止后调用是安全的（内部跳过 QBUF），但仍应尽量
 *            在 stop 之前归还完毕，否则最后一帧的数据处理结果会被丢弃。
 */
int32_t v4l2_capture_release(v4l2_capture_t *pst_cap, uint32_t u32_token);

/**
 * @brief   启动采集（打开设备、协商格式、申请缓冲、建流、拉起取帧线程）
 * @param   pst_cap  采集实例，不可为 NULL
 * @return  0: 成功; -1: 参数错误或未绑定 sink;
 *          -2: 设备或缓冲操作失败; -3: 线程创建失败
 * @note    非阻塞。内部会拉起采集线程，本函数返回时线程已就绪。
 *          失败时内部已回滚全部资源，调用方无需清理。
 *          ★ 幂等：已在运行时重复调用直接返回成功。
 */
int32_t v4l2_capture_start(v4l2_capture_t *pst_cap);

/**
 * @brief   停止采集（停线程、停流、释放缓冲、关设备）
 * @param   pst_cap  采集实例，可为 NULL（此时直接返回成功）
 * @return  0: 成功; -1: 参数错误
 * @note    ★ 阻塞调用：会等待采集线程退出，最长等待一个出帧周期。
 *          幂等：未启动或已停止时调用不报错。
 */
int32_t v4l2_capture_stop(v4l2_capture_t *pst_cap);

/**
 * @brief   销毁采集实例
 * @param   pst_cap  采集实例，可为 NULL（此时直接返回）
 * @note    ★ 阻塞调用。若实例仍在运行，内部会先执行一次 stop。
 *          ★ 释放内存所有权：本函数返回后 pst_cap 即失效，
 *            调用方不可再访问，建议销毁后立即置 NULL。
 */
void v4l2_capture_destroy(v4l2_capture_t *pst_cap);

/**
 * @brief   读取采集统计
 * @param   pst_cap     采集实例，不可为 NULL
 * @param   pst_stats   输出统计，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。只读操作，不会重置计数器；如需清零请重启实例。
 */
int32_t v4l2_capture_get_stats(const v4l2_capture_t *pst_cap,
                               v4l2_stats_t *pst_stats);

/**
 * @brief   读取驱动协商后的实际格式
 * @param   pst_cap     采集实例，不可为 NULL
 * @param   pst_format  输出格式，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 *
 * @note    ★ 零拷贝链路上，下游（如 MPP 编码器）必须知道本 buffer 的
 *          【真实内存布局】才能正确寻址。尤其 NV12 的 UV 平面偏移，
 *          硬件是按 hor_stride × ver_stride 算的。
 *          ★ ver_stride 由 sizeimage 反推，而不是简单地把 height 向上
 *            对齐 16 —— 两者在 1080p 上不同（1080 vs 1088）：
 *            rkisp 走紧凑布局（bytesused = w×h×1.5），
 *            若下游按 1088 寻址，UV 会偏 8 行 → 画面重影 + 底部绿条。
 */
typedef struct
{
    uint32_t u32_width;         /**< 实际宽度 */
    uint32_t u32_height;        /**< 实际高度 */
    uint32_t u32_hor_stride;    /**< 水平行距（字节）= sizeimage 推算用的 bytesperline */
    uint32_t u32_ver_stride;    /**< 垂直行距（行）= sizeimage / (hor_stride × 1.5) */
    uint32_t u32_sizeimage;     /**< 驱动报的单帧字节数（bytsused）*/
    uint32_t u32_fourcc;        /**< 实际像素格式 */
} v4l2_actual_format_t;

int32_t v4l2_capture_get_format(const v4l2_capture_t *pst_cap,
                                v4l2_actual_format_t *pst_format);

/* ================================================================
 * 5. 辅助函数（调试用）
 * ================================================================ */

/**
 * @brief   fourcc 转可读字符串
 * @param   u32_fourcc  V4L2_PIX_FMT_* 值
 * @return  静态字符串常量（如 "NV12"）；无法识别时返回 "UNKNOWN"
 * @note    非阻塞。返回值为静态存储，调用方【不可】释放。
 *          内部直接按 fourcc 的 4 个字节还原 ASCII，无需查表，
 *          故支持全部内核格式（含本模块未特别列出的）。
 */
const char *v4l2_fourcc_to_string(uint32_t u32_fourcc);

#ifdef __cplusplus
}
#endif

#endif /* V4L2_H_ */