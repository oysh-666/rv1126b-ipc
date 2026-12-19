/**
 * @file    v4l2_capture.c
 * @brief   V4L2 采集层：通过 sink 回调向上推送帧
 * @author  oysh
 * @date    2026-09-14
 *
 * 数据通路（零拷贝）：
 *   rkisp → [V4L2 缓冲] --dma-buf fd--> sink 回调 → 帧池 → MPP 编码器
 *
 * ★ 本文件不 include 任何上层头文件（帧池/总线/编码器）。
 *   帧的去向由 v4l2_capture_set_sink 注册的回调决定，
 *   回收由调用方调 v4l2_capture_release 触发。
 *   好处：本层可单独编译、单独测试（比如只接一个 dump-to-file 的 sink）。
 *
 * 关键点：
 *   - fd 以 O_NONBLOCK 打开 → 必须 select 再 DQBUF，否则忙等吃满 CPU
 *   - REQBUFS 后所有缓冲在 DEQUEUED，STREAMON 前必须先 QBUF ×N
 *   - DQBUF 多平面下帧长取 plane.bytesused，不是 buf.bytesused
 *   - 回收可在任意线程发生，故 stop 必须与 QBUF 互斥（st_qbuf_lock）
 */

#define _GNU_SOURCE     /* pthread_setname_np */

#include "lib/hal/v4l2/v4l2.h"
#include "lib/log/cam_log.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/time.h>
#include <unistd.h>

/* ================================================================
 * 内部常量
 * ================================================================ */

/** 出帧轮询周期（毫秒）。同时作为停止请求的响应延迟上限 */
#define CAPTURE_POLL_MS             (100)

/** 连续出帧错误达到此值即放弃采集线程（区分"偶发"与"设备已死"）*/
#define CAPTURE_ERR_MAX_CONSECUTIVE (50)

/** 采集线程名（pthread_setname_np 上限 16 字节，含 '\0'）*/
#define CAPTURE_THREAD_NAME         "cam_v4l2"

/* ================================================================
 * 实例定义（对应头文件的不透明类型 v4l2_capture_t）
 * ================================================================ */

struct v4l2_capture_t
{
    /* ---- 配置与协商结果 ---- */
    v4l2_config_t      st_cfg;                        /**< 创建时的配置副本 */
    v4l2_format_t      st_actual;                     /**< 驱动实际采纳的格式 */
    v4l2_buffer_t      ast_buf[V4L2_BUFFER_COUNT_MAX];/**< 缓冲表（dma fd + mmap）*/
    uint32_t           u32_buf_cnt;                   /**< 实际映射的缓冲数 */

    /* ---- 帧去向（由 set_sink 绑定）---- */
    v4l2_push_fn       fn_push;                       /**< 帧推送回调，NULL=未绑定 */
    void              *p_sink_ctx;                    /**< 回传给 fn_push 的上下文 */
    uint32_t           u32_sink_bound;                /**< 1=已绑定，用于 start 前检查 */

    /* ---- 运行态 ---- */
    int32_t            s32_fd;                        /**< 设备 fd，-1 表示未打开 */
    pthread_t          st_thread;                     /**< 取帧线程 */
    volatile uint32_t  u32_running;                   /**< 0=请求停止，1=运行中 */

    /* ---- QBUF 保护 ---- */
    /* ★ 作用：把"帧回收时 QBUF"与"stop 里关设备"串行化。
     *   没有它会出现这种竞态 —— 消费者正在释放最后一帧（即将 QBUF），
     *   同时 stop() 关掉了 fd，QBUF 打在一个已关闭（甚至已被别人复用）
     *   的 fd 上。*/
    pthread_mutex_t    st_qbuf_lock;
    uint32_t           u32_tearing_down;              /**< 1=正在关闭，release 须跳过 QBUF */

    /* ---- 统计（由 st_stats_lock 保护）---- */
    v4l2_stats_t       st_stats;
    int32_t            s32_err_consecutive;           /**< 连续出帧错误计数 */
    pthread_mutex_t    st_stats_lock;

    /**
     * 驱动侧可用缓冲数（0 ~ u32_buf_cnt）。
     *
     * ★ 语义：已被驱动 QBUF 回来、可立即填充的空缓冲个数。
     *   出帧时 --、消费者归还时 ++。
     *   ★ 它持续贴近 0 说明下游归还太慢 —— 驱动会因缺空缓冲而不出帧，
     *     表现为帧率下降（而不是丢帧，这点容易被误判）。
     *   ★ 用 atomic 而非并入 st_stats_lock：release 可能从任意消费者
     *     线程调用，不该为一个计数去抢统计锁。
     */
    atomic_int         s32_buffers_available;
};

/* ================================================================
 * 内部函数
 * ================================================================ */

/**
 * @brief   把一个缓冲交还驱动（QBUF），并维护"可用缓冲数"计数
 * @param   pst_cap   采集实例
 * @param   u32_index 缓冲索引
 * @return  0: 成功; 非 0: 失败
 *
 * ★★ 为什么所有 QBUF 都必须走这一个函数：
 *    "可用缓冲数"是【人工维护的派生量】—— 每次 QBUF 要 +1、
 *    每次 DQBUF 要 -1。一旦有路径绕过它直接调
 *    v4l2_device_queue_buffer()，计数就单向漂移：
 *      · 漏 +1（如 sink 拒收路径）→ 计数值一路跌到 0，
 *        看上去像"驱动没缓冲了"，而实际链路完全正常；
 *      · 漏 -1 → 计数值虚高，掩盖真实背压。
 *    这类缺陷不引起功能故障，只让观测指标说谎 ——
 *    那比没有指标更危险，因为它会把人引向错误的方向。
 *
 * ★ 与 v4l2_capture_release() 的分工：
 *    release 是【对外】归还接口（消费者释放帧时调），额外持
 *    st_qbuf_lock 以与关闭流程串行化；
 *    本函数是【对内】的底层动作，并发安全由调用者保证
 *    （sink 拒收路径在采集线程内，天然串行）。
 */
static int32_t capture_return_buffer(v4l2_capture_t *pst_cap, uint32_t u32_index)
{
    int32_t s32_ret;

    s32_ret = v4l2_device_queue_buffer(pst_cap->s32_fd,
                                       pst_cap->st_actual.u32_ismplane,
                                       u32_index);
    if (0 == s32_ret)
    {
        /* ★ 只有 QBUF 真正成功才计入 —— 失败时缓冲并没回到驱动手里，
         *   算进去会让这个指标失去参考价值。*/
        (void)atomic_fetch_add(&pst_cap->s32_buffers_available, 1);
    }

    return s32_ret;
}

/** 统计字段选择（capture_stat_add 内部用）*/
enum
{
    STAT_FRAMES = 0,        /**< 成功出帧 */
    STAT_TIMEOUTS,          /**< 出帧超时 */
    STAT_ERRORS,            /**< 出帧错误 */
    STAT_POOL_EXHAUSTED,    /**< sink 拒收导致的丢帧 */
    STAT_BYTES              /**< 累计字节数 */
};

/**
 * @brief   累计一次统计
 * @param   pst_cap    采集实例，不可为 NULL
 * @param   s32_field  字段选择（STAT_*）
 * @param   u64_bytes  仅 STAT_BYTES 时使用
 * @return  无
 * @note    阻塞（持锁期间）。锁范围仅覆盖计数，不覆盖任何 IO。
 */
static void capture_stat_add(v4l2_capture_t *pst_cap, int32_t s32_field,
                             uint64_t u64_bytes)
{
    (void)pthread_mutex_lock(&pst_cap->st_stats_lock);

    switch (s32_field)
    {
        case STAT_FRAMES:
            pst_cap->st_stats.u64_frames++;
            break;

        case STAT_TIMEOUTS:
            pst_cap->st_stats.u64_timeouts++;
            break;

        case STAT_ERRORS:
            pst_cap->st_stats.u64_errors++;
            break;

        case STAT_POOL_EXHAUSTED:
            pst_cap->st_stats.u64_pool_exhausted++;
            break;

        case STAT_BYTES:
            pst_cap->st_stats.u64_bytes += u64_bytes;
            break;

        default:
            /* 仅本文件内部调用，走到这里说明代码写错 */
            break;
    }

    (void)pthread_mutex_unlock(&pst_cap->st_stats_lock);

    return;
}

/**
 * @brief   取帧线程主体
 * @param   p_arg  采集实例
 * @return  固定返回 NULL（pthread 约定）
 * @note    阻塞运行，直到 u32_running 被置 0。
 *          ★ fd 以 O_NONBLOCK 打开，故必须先 select 再 DQBUF；
 *            直接 DQBUF 会立即返回 EAGAIN，退化成忙等吃满 CPU。
 */
static void *capture_thread_fn(void *p_arg)
{
    v4l2_capture_t *pst_cap = (v4l2_capture_t *)p_arg;
    const uint32_t  u32_ismplane = pst_cap->st_actual.u32_ismplane;
    uint32_t        u32_index;
    uint32_t        u32_bytes;
    uint64_t        u64_pts_us;
    v4l2_frame_t    st_frame;
    fd_set          st_rfds;
    struct timeval  st_tv;
    int32_t         s32_ret;
    int32_t         s32_err;

    (void)pthread_setname_np(pthread_self(), CAPTURE_THREAD_NAME);

    CAM_LOG("capture thread started: fd=%d, mplane=%u, %ux%u, %s",
            pst_cap->s32_fd, u32_ismplane,
            pst_cap->st_actual.u32_width, pst_cap->st_actual.u32_height,
            v4l2_fourcc_to_string(pst_cap->st_actual.u32_fourcc));

    while (0u != pst_cap->u32_running)
    {
        /* ---------- ① 等帧就绪 ---------- */
        FD_ZERO(&st_rfds);
        FD_SET(pst_cap->s32_fd, &st_rfds);
        st_tv.tv_sec  = 0;
        st_tv.tv_usec = CAPTURE_POLL_MS * 1000;

        s32_ret = select(pst_cap->s32_fd + 1, &st_rfds, NULL, NULL, &st_tv);
        if (0 == s32_ret)
        {
            /* 超时：sensor 没出帧，或已在停止流程中。
             * ★ 不计入 u64_errors —— 出流前的正常超时不该被当成故障。*/
            capture_stat_add(pst_cap, STAT_TIMEOUTS, 0u);
            continue;
        }

        if (s32_ret < 0)
        {
            s32_err = errno;

            /* ★ 被信号打断不是错误：重新判断退出条件即可。
             *   打成错误会让一个无关的信号（如 SIGCHLD）把采集干掉。*/
            if (EINTR == s32_err)
            {
                continue;
            }

            CAM_LOG("select failed: errno=%d(%s)", s32_err, strerror(s32_err));
            capture_stat_add(pst_cap, STAT_ERRORS, 0u);
            break;
        }

        /* ---------- ② 取帧 ---------- */
        s32_ret = v4l2_device_dequeue_buffer(pst_cap->s32_fd, u32_ismplane,
                                             &u32_index, &u32_bytes, &u64_pts_us);

        if (1 == s32_ret)
        {
            /* select 说就绪但 DQBUF 没拿到（窗口期）。
             * 正常现象，不计错误。*/
            continue;
        }

        if (s32_ret < 0)
        {
            pst_cap->s32_err_consecutive++;
            capture_stat_add(pst_cap, STAT_ERRORS, 0u);

            /* ★ 连续错误到阈值才放弃：单次失败可能只是瞬态，
             *   但持续失败说明设备已经不正常，继续空转只是刷日志。*/
            if (pst_cap->s32_err_consecutive >= CAPTURE_ERR_MAX_CONSECUTIVE)
            {
                CAM_LOG("too many consecutive errors(%d), stopping capture",
                        pst_cap->s32_err_consecutive);
                break;
            }

            continue;
        }

        pst_cap->s32_err_consecutive = 0;

        /* ★ 帧已从驱动取出（DQBUF），该缓冲不再"可用"，
         *   要等下游归还（QBUF）才重新计入。*/
        (void)atomic_fetch_sub(&pst_cap->s32_buffers_available, 1);

        /* ---------- ③ 推给 sink ---------- */
        /* ★ 此结构体仅在本次回调期间有效：回调返回后栈帧即失效。
         *   需要长期持有帧的调用方应当把 u32_token 拄到自己的对象里。*/
        (void)memset(&st_frame, 0, sizeof(st_frame));
        st_frame.u32_token    = u32_index;
        st_frame.s32_dma_fd   = pst_cap->ast_buf[u32_index].s32_dma_fd;
        st_frame.p_vaddr      = pst_cap->ast_buf[u32_index].p_start;
        st_frame.u32_size     = u32_bytes;
        st_frame.u32_capacity = pst_cap->ast_buf[u32_index].u32_length;
        st_frame.u64_pts_us   = u64_pts_us;
        st_frame.u32_fourcc   = pst_cap->st_actual.u32_fourcc;
        st_frame.u32_width    = pst_cap->st_actual.u32_width;
        st_frame.u32_height   = pst_cap->st_actual.u32_height;
        st_frame.u32_stride   = pst_cap->st_actual.u32_bytesperline;

        s32_ret = pst_cap->fn_push(pst_cap->p_sink_ctx, &st_frame);
        if (0 != s32_ret)
        {
            /* ★ sink 拒收（典型原因：下游队列满）：当场把缓冲交还驱动，
             *   丢弃本帧。绕绝不能在这里重试或等待 —— 等待会让驱动
             *   缺空缓冲而停摘，把"偶尔丢一帧"放大成"整条链路卡住"。
             *   ★ 走 helper 而非直接 QBUF：否则"可用缓冲数"会漏 +1。*/
            capture_stat_add(pst_cap, STAT_POOL_EXHAUSTED, 0u);
            (void)capture_return_buffer(pst_cap, u32_index);
            continue;
        }

        capture_stat_add(pst_cap, STAT_FRAMES, 0u);
        capture_stat_add(pst_cap, STAT_BYTES, (uint64_t)u32_bytes);
    }

    CAM_LOG("capture thread exiting: running=%u", pst_cap->u32_running);

    return NULL;
}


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
v4l2_capture_t *v4l2_capture_create(const v4l2_config_t *pst_cfg)
{
    v4l2_capture_t *pst_cap;
    int32_t         s32_ret;

    if (NULL == pst_cfg)
    {
        CAM_LOG("invalid params: pst_cfg is NULL");
        return NULL;
    }

    /* 空路径在这里就拦住：等到 start() 里 open() 才失败，错误现场
     * 离病因（配置没填）太远。*/
    if ('\0' == pst_cfg->str_device[0])
    {
        CAM_LOG("invalid params: str_device is empty");
        return NULL;
    }

    if ((0u == pst_cfg->u32_width) || (0u == pst_cfg->u32_height) ||
        (0u == pst_cfg->u32_buffer_count) ||
        (pst_cfg->u32_buffer_count > V4L2_BUFFER_COUNT_MAX))
    {
        CAM_LOG("invalid params: %ux%u, bufs=%u (max %u)",
                pst_cfg->u32_width, pst_cfg->u32_height,
                pst_cfg->u32_buffer_count, V4L2_BUFFER_COUNT_MAX);
        return NULL;
    }

    /* calloc 而非 malloc：锁与回调指针都依赖'\0'初值，
     * 也免去逐个字段清零。*/
    pst_cap = calloc(1u, sizeof(*pst_cap));
    if (NULL == pst_cap)
    {
        CAM_LOG("calloc failed: errno=%d(%s)", errno, strerror(errno));
        return NULL;
    }

    /* 这份拷贝只用于 open/set_format；str_device 在此处强制结尾，
     * 调用方那个数组若没有 '\0'，拷来的也没有，open() 会读到越界。*/
    pst_cap->st_cfg = *pst_cfg;
    pst_cap->st_cfg.str_device[sizeof(pst_cap->st_cfg.str_device) - 1u] = '\0';

    pst_cap->s32_fd = -1;         /* ★ 显式 -1：0 是合法 fd 号 */

    s32_ret = pthread_mutex_init(&pst_cap->st_qbuf_lock, NULL);
    if (0 != s32_ret)
    {
        CAM_LOG("pthread_mutex_init(qbuf) failed: %d(%s)",
                s32_ret, strerror(s32_ret));
        free(pst_cap);
        return NULL;
    }

    s32_ret = pthread_mutex_init(&pst_cap->st_stats_lock, NULL);
    if (0 != s32_ret)
    {
        CAM_LOG("pthread_mutex_init(stats) failed: %d(%s)",
                s32_ret, strerror(s32_ret));
        (void)pthread_mutex_destroy(&pst_cap->st_qbuf_lock);
        free(pst_cap);
        return NULL;
    }

    /* ---------- 预协商格式 ----------
     * ★ 为什么要在 create 阶段就打开设备读一次格式：
     *   零拷贝链路上，下游（MPP 编码器）创建时就必须知道输入 buffer
     *   的真实内存布局 —— 硬件按 hor_stride × ver_stride 算 NV12 的
     *   UV 平面偏移。若等到 start() 才知道，编码器已经用错值建好了，
     *   表现为画面重影 + 底部绿条（见 v4l2_capture_get_format 注释）。
     *
     * ★ 这里只做 S_FMT 读回，随即关闭，不占用设备、不申请缓冲。
     *   start() 时会再协商一次（同一参数，结果一致，幂等）。
     *   探测失败不阻断创建：退化为"未知布局"，由 get_format 兜底，
     *   上层可用显式配置覆盖。 */
    {
        int32_t s32_probe_fd = v4l2_device_open(pst_cap->st_cfg.str_device);

        if (s32_probe_fd >= 0)
        {
            if (0 != v4l2_device_set_format(s32_probe_fd, &pst_cap->st_cfg,
                                            &pst_cap->st_actual))
            {
                CAM_LOG("probe set_format failed, layout unknown until start");
            }
            (void)v4l2_device_close(s32_probe_fd, NULL, 0u);
        }
        else
        {
            /* 异常分支：必须打日志。设备打不开时上层拿不到真实布局，
             * 若此时按"height 对齐 16"硬算，1080p 会错位。 */
            CAM_LOG("probe open(%s) failed: %d, layout unknown until start",
                    pst_cap->st_cfg.str_device, s32_probe_fd);
        }
    }

    CAM_LOG("capture created: dev=%s, %ux%u@%u, %s, bufs=%u, "
            "hor_stride=%u ver_stride=%u sizeimage=%u",
            pst_cap->st_cfg.str_device,
            pst_cap->st_cfg.u32_width, pst_cap->st_cfg.u32_height,
            pst_cap->st_cfg.u32_fps,
            v4l2_fourcc_to_string(pst_cap->st_cfg.u32_pixelformat),
            pst_cap->st_cfg.u32_buffer_count,
            pst_cap->st_actual.u32_bytesperline,
            pst_cap->st_actual.u32_height,
            pst_cap->st_actual.u32_sizeimage);

    return pst_cap;
}

int32_t v4l2_capture_set_sink(v4l2_capture_t *pst_cap,
                              v4l2_push_fn fn_push, void *p_ctx)
{
    if ((NULL == pst_cap) || (NULL == fn_push))
    {
        CAM_LOG("invalid params: cap=%p, fn_push=%p",
                (void *)pst_cap, (void *)fn_push);
        return -1;
    }

    /* ★ 运行中不允许换 sink：已推出去的帧会回到旧 sink 回收，
     *   而新帧推给新 sink —— 两边状态彻底错乱。*/
    if (0u != pst_cap->u32_running)
    {
        CAM_LOG("cannot change sink while running");
        return -1;
    }

    pst_cap->fn_push      = fn_push;
    pst_cap->p_sink_ctx   = p_ctx;
    pst_cap->u32_sink_bound = 1u;

    return 0;
}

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
int32_t v4l2_capture_release(v4l2_capture_t *pst_cap, uint32_t u32_token)
{
    int32_t s32_ret = 0;

    if (NULL == pst_cap)
    {
        return 0;       /* 幂等：实例已销毁视为已归还 */
    }

    if (u32_token >= V4L2_BUFFER_COUNT_MAX)
    {
        CAM_LOG("invalid token: %u (max %u)", u32_token, V4L2_BUFFER_COUNT_MAX);
        return -1;
    }

    (void)pthread_mutex_lock(&pst_cap->st_qbuf_lock);

    /* ★ 关闭流程已开始（或未启动）：fd 无效，绕绝不能碰。
     *   丢失最后一次 QBUF 无所谓 —— 马上就 STREAMOFF 了。*/
    if ((0u == pst_cap->u32_tearing_down) && (pst_cap->s32_fd >= 0))
    {
        s32_ret = capture_return_buffer(pst_cap, u32_token);
    }

    (void)pthread_mutex_unlock(&pst_cap->st_qbuf_lock);

    return s32_ret;
}

/**
 * @brief   启动采集（打开设备、协商格式、申请缓冲、建流、拉起取帧线程）
 * @param   pst_cap  采集实例，不可为 NULL
 * @return  0: 成功; -1: 参数错误或未绑定 sink;
 *          -2: 设备或缓冲操作失败; -3: 线程创建失败
 * @note    非阻塞。内部会拉起采集线程，本函数返回时线程已就绪。
 *          失败时内部已回滚全部资源，调用方无需清理。
 *          ★ 幂等：已在运行时重复调用直接返回成功。
 */
int32_t v4l2_capture_start(v4l2_capture_t *pst_cap)
{
    uint32_t u32_i;
    int32_t  s32_ret;

    if (NULL == pst_cap)
    {
        CAM_LOG("invalid params: pst_cap is NULL");
        return -1;
    }

    /* 幂等：已在运行时不重复建流 */
    if (0u != pst_cap->u32_running)
    {
        CAM_LOG("already running, ignore");
        return 0;
    }

    /* ★ 未接线就启动，帧无处可去 —— 拒绝。
     *   若允许启动，采集线程会在 fn_push 为 NULL 处崩溃。*/
    if (0u == pst_cap->u32_sink_bound)
    {
        CAM_LOG("sink not bound, call v4l2_capture_set_sink() first");
        return -1;
    }

    /* ---------- ① 打开设备 ---------- */
    pst_cap->s32_fd = v4l2_device_open(pst_cap->st_cfg.str_device);
    if (pst_cap->s32_fd < 0)
    {
        CAM_LOG("v4l2_device_open(%s) failed: %d",
                pst_cap->st_cfg.str_device, pst_cap->s32_fd);
        pst_cap->s32_fd = -1;
        return -2;
    }

    /* ---------- ② 协商格式 ---------- */
    if (0 != v4l2_device_set_format(pst_cap->s32_fd, &pst_cap->st_cfg,
                                    &pst_cap->st_actual))
    {
        CAM_LOG("v4l2_device_set_format failed");
        goto fail_close;
    }

    /* ---------- ③ 设置帧率（失败可忽略）---------- */
    /* ★ 部分驱动不支持 VIDIOC_S_PARM。帧率没设上不是致命问题 ——
     *   采集照样能跑，只是可能不是期望的帧率，故不因此中止。*/
    if (0 != v4l2_device_set_fps(pst_cap->s32_fd,
                                 pst_cap->st_actual.u32_ismplane,
                                 pst_cap->st_cfg.u32_fps))
    {
        CAM_LOG("set fps=%u failed, keep driver default",
                pst_cap->st_cfg.u32_fps);
    }

    /* ---------- ④ 申请缓冲 + 导出 dma-buf + mmap ---------- */
    if (0 != v4l2_device_request_buffers(pst_cap->s32_fd,
                                         pst_cap->st_actual.u32_ismplane,
                                         pst_cap->st_cfg.u32_buffer_count,
                                         pst_cap->ast_buf))
    {
        CAM_LOG("v4l2_device_request_buffers failed");
        goto fail_close;
    }

    pst_cap->u32_buf_cnt = pst_cap->st_cfg.u32_buffer_count;

    /* ---------- ⑤ 【关键】把全部缓冲入队，必须在 STREAMON 之前 ---------- */
    /* ★ REQBUFS 之后所有缓冲都在 DEQUEUED 状态（用户态持有）。
     *   驱动手上一个空缓冲都没有时 STREAMON 会直接返回 -EINVAL。
     *   这是写 V4L2 采集最容易漏的一步。*/
    for (u32_i = 0; u32_i < pst_cap->u32_buf_cnt; u32_i++)
    {
        if (0 != capture_return_buffer(pst_cap, u32_i))
        {
            CAM_LOG("initial QBUF failed: index=%u", u32_i);
            goto fail_close;
        }
    }

    /* ★ 预填完毕后全部缓冲都在驱动手里，可用数 = 缓冲总数。
     *   在此直接赋值而非依赖上面的逐个累加：预填是批量操作，
     *   显式赋值让"起始状态"一目了然，也便于与运行期漂移对比。*/
    atomic_store(&pst_cap->s32_buffers_available, (int32_t)pst_cap->u32_buf_cnt);

    /* ---------- ⑥ 启动码流 ---------- */
    if (0 != v4l2_device_stream_on(pst_cap->s32_fd,
                                   pst_cap->st_actual.u32_ismplane))
    {
        CAM_LOG("v4l2_device_stream_on failed");
        goto fail_close;
    }

    /* ---------- ⑦ 拉起取帧线程 ---------- */
    pst_cap->u32_tearing_down    = 0u;
    pst_cap->s32_err_consecutive = 0;
    pst_cap->u32_running         = 1u;

    s32_ret = pthread_create(&pst_cap->st_thread, NULL,
                             capture_thread_fn, pst_cap);
    if (0 != s32_ret)
    {
        CAM_LOG("pthread_create failed: %d(%s)", s32_ret, strerror(s32_ret));
        pst_cap->u32_running = 0u;
        (void)v4l2_device_stream_off(pst_cap->s32_fd,
                                     pst_cap->st_actual.u32_ismplane);
        goto fail_close;
    }

    CAM_LOG("capture started: fd=%d, %ux%u@%u, %s(mplane=%u), bufs=%u",
            pst_cap->s32_fd,
            pst_cap->st_actual.u32_width, pst_cap->st_actual.u32_height,
            pst_cap->st_cfg.u32_fps,
            v4l2_fourcc_to_string(pst_cap->st_actual.u32_fourcc),
            pst_cap->st_actual.u32_ismplane,
            pst_cap->u32_buf_cnt);

    return 0;

fail_close:
    /* ★ 回滚：request_buffers 内部已负责它自己建立的部分；
     *   这里需把设备关掉。传 u32_buf_cnt 而非 0，让已建好的
     *   映射与 dma fd 一并释放（close 内对未映射项是安全的）。*/
    (void)v4l2_device_close(pst_cap->s32_fd, pst_cap->ast_buf,
                            pst_cap->u32_buf_cnt);
    pst_cap->s32_fd      = -1;
    pst_cap->u32_buf_cnt = 0u;

    return -2;
}

/**
 * @brief   停止采集（停线程、停流、释放缓冲、关设备）
 * @param   pst_cap  采集实例，可为 NULL（此时直接返回成功）
 * @return  0: 成功; -1: 参数错误
 * @note    ★ 阻塞调用：会等待采集线程退出，最长等待一个出帧周期。
 *          幂等：未启动或已停止时调用不报错。
 */
int32_t v4l2_capture_stop(v4l2_capture_t *pst_cap)
{
    if (NULL == pst_cap)
    {
        return 0;       /* 幂等：NULL 视为已停止 */
    }

    if (0u == pst_cap->u32_running)
    {
        return 0;       /* 幂等：已停止 */
    }

    /* ---------- ① 请求线程退出并等它结束 ---------- */
    /* ★ 顺序不可颠倒：必须先 join 再 STREAMOFF / close。
     *   反过来的话，采集线程可能正拿着 ast_buf[i].p_start 在读 NV12，
     *   或正 select 在一个即将被关闭的 fd 上。*/
    pst_cap->u32_running = 0u;

    (void)pthread_join(pst_cap->st_thread, NULL);

    /* ---------- ② 关闭流程与帧回收回调互斥 ---------- */
    (void)pthread_mutex_lock(&pst_cap->st_qbuf_lock);

    pst_cap->u32_tearing_down = 1u;

    /* 此刻起 capture_on_frame_release 不再碰 fd */

    if (pst_cap->s32_fd >= 0)
    {
        /* STREAMOFF 会把所有缓冲退回 DEQUEUED 并丢弃队列中未取出的帧 */
        (void)v4l2_device_stream_off(pst_cap->s32_fd,
                                     pst_cap->st_actual.u32_ismplane);

        /* close 内部会 munmap + 关闭所有 dma fd + close(fd)。
         * 传 u32_buf_cnt 而非 0，否则映射和 dma fd 全泄漏。*/
        (void)v4l2_device_close(pst_cap->s32_fd, pst_cap->ast_buf,
                                pst_cap->u32_buf_cnt);

        pst_cap->s32_fd      = -1;
        pst_cap->u32_buf_cnt = 0u;
    }

    (void)pthread_mutex_unlock(&pst_cap->st_qbuf_lock);

    CAM_LOG("capture stopped");

    return 0;
}

/**
 * @brief   销毁采集实例
 * @param   pst_cap  采集实例，可为 NULL（此时直接返回）
 * @note    ★ 阻塞调用。若实例仍在运行，内部会先执行一次 stop。
 *          ★ 释放内存所有权：本函数返回后 pst_cap 即失效，
 *            调用方不可再访问，建议销毁后立即置 NULL。
 */
void v4l2_capture_destroy(v4l2_capture_t *pst_cap)
{
    if (NULL == pst_cap)
    {
        return;
    }

    /* stop 自身幂等，不必在这里判断是否在运行 */
    (void)v4l2_capture_stop(pst_cap);

    (void)pthread_mutex_destroy(&pst_cap->st_stats_lock);
    (void)pthread_mutex_destroy(&pst_cap->st_qbuf_lock);

    free(pst_cap);

    return;
}

/**
 * @brief   读取采集统计
 * @param   pst_cap     采集实例，不可为 NULL
 * @param   pst_stats   输出统计，不可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。只读操作，不会重置计数器；如需清零请重启实例。
 */
int32_t v4l2_capture_get_stats(const v4l2_capture_t *pst_cap,
                               v4l2_stats_t *pst_stats)
{
    if ((NULL == pst_cap) || (NULL == pst_stats))
    {
        CAM_LOG("invalid params: cap=%p, stats=%p",
                (const void *)pst_cap, (void *)pst_stats);
        return -1;
    }

    /* ★ 必须持锁整体拷贝：无锁会读到"帧数已加、字节数还没加"的
     *   半新半旧状态（结构体拷贝不是原子的）。*/
    (void)pthread_mutex_lock((pthread_mutex_t *)&pst_cap->st_stats_lock);
    *pst_stats = pst_cap->st_stats;
    (void)pthread_mutex_unlock((pthread_mutex_t *)&pst_cap->st_stats_lock);

    /* 可用缓冲数用原子量，不归 st_stats_lock 管 */
    pst_stats->s32_buffers_available =
        atomic_load((atomic_int *)&pst_cap->s32_buffers_available);
    pst_stats->u32_buffer_count = pst_cap->u32_buf_cnt;

    return 0;
}

/**
 * @brief   读取驱动协商后的实际格式（含真实垂直行距）
 *
 * ★ ver_stride 由 sizeimage 反推，而不是把 height 向上对齐 16：
 *
 *   硬件（MPP 编码器）计算 NV12 的 UV 平面偏移用的是
 *       off_uv = hor_stride × ver_stride
 *   见 sources/mpp/mpp/hal/rkenc/h264e/hal_h264e_vepu511.c 的
 *   setup_vepu511_io_buf()，VEPU5xx_FMT_YUV420SP 分支。
 *
 *   若此处给出与驱动实际布局不符的值，UV 就会读错位置：
 *     1080p 紧凑布局（sizeimage = 1920×1080×1.5）+ ver_stride=1088
 *     → UV 地址偏 1920×8 = 15360 字节 = 8 行色度 = 16 行图像
 *     → 彩色与亮度分离（画面重影），末尾 16 行色度越界读零（绿条）。
 */
int32_t v4l2_capture_get_format(const v4l2_capture_t *pst_cap,
                                v4l2_actual_format_t *pst_format)
{
    uint32_t u32_hor_stride;
    uint32_t u32_sizeimage;

    if ((NULL == pst_cap) || (NULL == pst_format))
    {
        CAM_LOG("invalid params: cap=%p, format=%p",
                (const void *)pst_cap, (void *)pst_format);
        return -1;
    }

    (void)memset(pst_format, 0, sizeof(*pst_format));

    pst_format->u32_width    = pst_cap->st_actual.u32_width;
    pst_format->u32_height   = pst_cap->st_actual.u32_height;
    pst_format->u32_fourcc   = pst_cap->st_actual.u32_fourcc;
    pst_format->u32_sizeimage = pst_cap->st_actual.u32_sizeimage;

    /* 水平行距：驱动可能给 0（未填），此时按宽度取（rkisp 紧凑布局）。
     * 再向上对齐 16 是 MPP 对 hor_stride 的硬性要求。 */
    u32_hor_stride = pst_cap->st_actual.u32_bytesperline;
    if (0u == u32_hor_stride)
    {
        u32_hor_stride = pst_cap->st_actual.u32_width;
    }
    pst_format->u32_hor_stride = u32_hor_stride;

    u32_sizeimage = pst_cap->st_actual.u32_sizeimage;

    /* 由 sizeimage 反推垂直行距：
     *   sizeimage = hor_stride × ver_stride × 1.5   （NV12）
     * 校验除数非 0 且能整除，否则退化用 height（不用 16 对齐 —— 
     * 对齐会让 UV 偏移，正是本函数要避免的）。 */
    if ((0u != u32_sizeimage) && (0u != pst_format->u32_height))
    {
        uint64_t u64_y_plane = (uint64_t)u32_hor_stride * pst_format->u32_height * 3u / 2u;

        if (u64_y_plane == (uint64_t)u32_sizeimage)
        {
            /* 恰好等于"宽度×高度×1.5" → 紧凑布局，无垂直填充 */
            pst_format->u32_ver_stride = pst_format->u32_height;
        }
        else
        {
            /* 有填充：ver_stride = sizeimage / (hor_stride × 1.5) */
            uint64_t u64_denom = (uint64_t)u32_hor_stride * 3u / 2u;

            if ((0u != u64_denom) &&
                (0u == ((uint64_t)u32_sizeimage % u64_denom)))
            {
                pst_format->u32_ver_stride =
                    (uint32_t)((uint64_t)u32_sizeimage / u64_denom);
            }
            else
            {
                /* 算不出来：退化用 height（保守，宁可紧凑解析）。 */
                pst_format->u32_ver_stride = pst_format->u32_height;
            }
        }
    }
    else
    {
        pst_format->u32_ver_stride = pst_format->u32_height;
    }

    if (pst_format->u32_ver_stride < pst_format->u32_height)
    {
        /* 异常分支：必须打日志。ver_stride 小于图像高度说明驱动
         * 报的 sizeimage 与分辨率不自洽，硬编码会让画面错乱。 */
        CAM_LOG("suspicious ver_stride %u < height %u (sizeimage=%u, hor_stride=%u)",
                pst_format->u32_ver_stride, pst_format->u32_height,
                u32_sizeimage, u32_hor_stride);
        pst_format->u32_ver_stride = pst_format->u32_height;
    }

    CAM_LOG("actual format: %ux%u fourcc=0x%08x hor_stride=%u ver_stride=%u "
            "sizeimage=%u",
            pst_format->u32_width, pst_format->u32_height,
            pst_format->u32_fourcc, pst_format->u32_hor_stride,
            pst_format->u32_ver_stride, pst_format->u32_sizeimage);

    return 0;
}

/* ================================================================
 * 辅助函数 v4l2_fourcc_to_string 的声明在 v4l2.h 中，
 * 实现位于 v4l2_device.c。此处不再重复声明。
 * ================================================================ */