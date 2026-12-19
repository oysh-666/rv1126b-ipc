/**
 * @file    capture_test.c
 * @brief   V4L2 采集 + 帧池端到端验证（板端运行）
 * @author  oysh
 * @date    2026-09-14
 *
 * 目的：证明「采集 → 帧池 → 消费 → 回收 → QBUF」闭环真的转起来了。
 *      不是单元测试（那部分见 test_frame_pool.c），而是上板冒烟测试。
 *
 * 用法：
 *   capture_test <dev> <w> <h> <fps> <frames> [dump_path]
 *   例：capture_test /dev/video-camera0 1920 1080 30 30 /tmp/first.nv12
 *
 * 验证要点（日志里逐条对照）：
 *   1. 驱动实际采纳的格式与请求是否一致（不一致会告警，且画面会花）
 *   2. 是否真的出帧（frames / timeouts / errors）
 *   3. 有无丢帧（pool_exhausted / push_full）
 *   4. 关停后 in_flight 是否为 0 —— 不为 0 就说明有缓冲没归还驱动
 *
 * dump 出来的 .nv12 用 ffmpeg 验证：
 *   ffmpeg -f rawvideo -pix_fmt nv12 -s 1920x1080 -i /tmp/first.nv12 \
 *          -frames:v 1 /tmp/first.png
 *   或直接看像素均值判断是否全黑：
 *   ffprobe -f rawvideo -pix_fmt nv12 -s 1920x1080 -i /tmp/first.nv12
 *
 * 编译（开发机本地）：
 *   gcc -o capture_test -Wall -Wextra -Wshadow -Werror -std=gnu11 -pthread \
 *       -Iapp \
 *       app/tools/capture_test.c \
 *       app/lib/hal/v4l2/v4l2_capture.c app/lib/hal/v4l2/v4l2_device.c \
 *       app/lib/media/frame/frame_pool.c app/lib/log/cam_log.c
 *
 * 编译（交叉到板子）：
 *   把 gcc 换成 aarch64 工具链；若走 Yocto 则写成 recipe 更省事。
 */

#include "lib/hal/isp/aiq.h"
#include "lib/media/frame/frame_pool.h"
#include "lib/hal/v4l2/v4l2.h"

#include "lib/log/cam_log.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ================================================================
 * 装配参数
 * ================================================================ */

/** 帧池容量。★ 必须 < 缓冲数，给驱动留空缓冲周转 */
#define TEST_POOL_CAP       (6u)

/** V4L2 申请缓冲数 */
#define TEST_BUF_CNT        (8u)

/** 主循环最长等待时间（秒），防止无帧时测试永久挂住 */
#define TEST_MAX_SECONDS    (10)

/**
 * dump 的帧序号（第几帧落盘，从 0 计）。
 * ★ 为什么要 dump 【1】而不是【0】：
 *   ISP 的 3A（AE/AWB）需要若干帧才收敛，首帧普遍偏暗 ——
 *   旧项目实测记录过"开机瞬间抓第一帧发黑"。只 dump 首帧无法区分
 *   "采集坏了"与"AE 没收敛"。
 *   填 -1 表示不 dump。
 */
#define TEST_DUMP_FRAME_IDX (10u)

/* ================================================================
 * 全局（信号处理需要）
 * ================================================================ */

static volatile sig_atomic_t g_b_stop = 0;

static void on_signal(int32_t s32_sig)
{
    (void)s32_sig;
    g_b_stop = 1;

    return;
}

/* ================================================================
 * 接线（wiring）
 *
 * 两个回调各自只需要一侧的上下文，所以不需要共享结构体。
 * 这也是「构造 → 绑定」两阶段设计的直接收益。
 *
 * TODO: 接入编码器后（有 2 根以上连线）抽到 lib/media/media_pipeline.c
 * ================================================================ */

/**
 * @brief   采集 → 帧池：把 v4l2 帧描述翻译成中立帧描述并投递
 * @param   p_ctx     帧池（frame_pool_t *）
 * @param   pst_f     采集层给出的帧描述，仅本次调用期间有效
 * @return  0: 已接收；非 0: 池满，采集层会当场归还缓冲
 * @note    ★ 运行在【采集线程】上，必须极短 —— 这里只做结构体拷贝。
 */
static int32_t wire_on_frame(void *p_ctx, const v4l2_frame_t *pst_f)
{
    frame_buf_t st_buf;

    (void)memset(&st_buf, 0, sizeof(st_buf));
    st_buf.s32_dma_fd   = pst_f->s32_dma_fd;
    st_buf.p_vaddr      = pst_f->p_vaddr;
    st_buf.u32_size     = pst_f->u32_size;
    st_buf.u32_capacity = pst_f->u32_capacity;
    st_buf.u32_fourcc   = pst_f->u32_fourcc;
    st_buf.u32_width    = pst_f->u32_width;
    st_buf.u32_height   = pst_f->u32_height;
    st_buf.u32_stride   = pst_f->u32_stride;

    /* 非 0 表示池满；采集层收到后会立刻把缓冲 QBUF 还驱动 */
    return frame_pool_push((frame_pool_t *)p_ctx, pst_f->u32_token,
                           &st_buf, pst_f->u64_pts_us);
}

/**
 * @brief   帧池 → 采集：帧彻底用完，把缓冲交还驱动
 * @param   u32_token  投递时传入的回收令牌（V4L2 缓冲索引）
 * @param   p_ctx      采集实例（v4l2_capture_t *）
 * @return  无
 * @note    ★ 运行在【释放该帧的消费者线程】上，不是采集线程。
 *          ★ 实现必须极短，且不得再调用任何 frame_pool_* 接口。
 */
static void wire_on_recycle(uint32_t u32_token, void *p_ctx)
{
    (void)v4l2_capture_release((v4l2_capture_t *)p_ctx, u32_token);

    return;
}

/* ================================================================
 * 辅助
 * ================================================================ */

/**
 * @brief   把一帧 NV12 落盘
 * @param   str_path  输出路径
 * @param   pst_frame 帧
 * @return  0: 成功; -1: 失败
 * @note    ★ 阻塞调用（写文件）。仅测试用，生产路径不要这么干。
 *          ★ 用 p_vaddr 而非 dma_fd：这是"mmap 调试后路"的存在意义。
 */
static int32_t dump_frame(const char *str_path, const frame_t *pst_frame)
{
    frame_buf_t st_buf;
    FILE       *pst_fp;
    size_t      st_written;

    if (0 != frame_get_buf(pst_frame, &st_buf))
    {
        CAM_LOG("frame_get_buf failed");
        return -1;
    }

    if (NULL == st_buf.p_vaddr)
    {
        CAM_LOG("frame has no CPU mapping (p_vaddr is NULL), cannot dump");
        return -1;
    }

    pst_fp = fopen(str_path, "wb");
    if (NULL == pst_fp)
    {
        CAM_LOG("fopen(%s) failed: errno=%d(%s)", str_path, errno, strerror(errno));
        return -1;
    }

    /* ★ 只写有效字节数 u32_size，不写 u32_capacity：
     *   后者是映射总长（可能含对齐填充），写出去会在图尾多一段垃圾。*/
    st_written = fwrite(st_buf.p_vaddr, 1u, st_buf.u32_size, pst_fp);
    (void)fclose(pst_fp);

    if (st_written != st_buf.u32_size)
    {
        CAM_LOG("short write: %zu/%u bytes", st_written, st_buf.u32_size);
        return -1;
    }

    CAM_LOG("dumped %u bytes (%ux%u, %s, stride=%u) to %s",
            st_buf.u32_size, st_buf.u32_width, st_buf.u32_height,
            v4l2_fourcc_to_string(st_buf.u32_fourcc), st_buf.u32_stride,
            str_path);

    return 0;
}

/**
 * @brief   打印采集统计
 * @param   pst_cap    采集实例，可为 NULL
 * @param   pst_pool   帧池，可为 NULL
 * @return  无
 * @note    阻塞（读统计各持一次锁）。不重置计数器。
 */
static void print_stats(const v4l2_capture_t *pst_cap,
                        const frame_pool_t *pst_pool)
{
    v4l2_stats_t       st_cam;
    frame_pool_stats_t st_pool;

    (void)memset(&st_cam, 0, sizeof(st_cam));
    (void)memset(&st_pool, 0, sizeof(st_pool));

    if ((NULL != pst_cap) && (0 == v4l2_capture_get_stats(pst_cap, &st_cam)))
    {
        printf("  capture: frames=%llu timeouts=%llu errors=%llu "
               "pool_exhausted=%llu bytes=%llu\n",
               (unsigned long long)st_cam.u64_frames,
               (unsigned long long)st_cam.u64_timeouts,
               (unsigned long long)st_cam.u64_errors,
               (unsigned long long)st_cam.u64_pool_exhausted,
               (unsigned long long)st_cam.u64_bytes);
    }

    if ((NULL != pst_pool) && (0 == frame_pool_get_stats(pst_pool, &st_pool)))
    {
        printf("  pool:    pushed=%llu popped=%llu push_full=%llu "
               "recycled=%llu in_flight=%u cap=%u\n",
               (unsigned long long)st_pool.u64_pushed,
               (unsigned long long)st_pool.u64_popped,
               (unsigned long long)st_pool.u64_push_full,
               (unsigned long long)st_pool.u64_recycled,
               st_pool.u32_in_flight, st_pool.u32_capacity);
    }

    return;
}

/**
 * @brief   解析并校验命令行参数
 * @param   argc       参数个数
 * @param   argv       参数数组
 * @param   pst_cfg    输出配置
 * @param   pu32_frames 输出要采集的帧数
 * @param   ppstr_dump 输出 dump 路径（可为 NULL 表示不 dump）
 * @return  0: 成功; -1: 失败
 * @note    非阻塞。失败时已打印用法。
 */
static int32_t parse_args(int32_t argc, char **argv, v4l2_config_t *pst_cfg,
                          uint32_t *pu32_frames, const char **ppstr_dump)
{
    uint32_t u32_fps;

    if (argc < 6)
    {
        printf("usage: %s <dev> <w> <h> <fps> <frames> [dump_path]\n", argv[0]);
        printf("  e.g. %s /dev/video-camera0 1920 1080 30 30 /tmp/first.nv12\n",
               argv[0]);
        return -1;
    }

    (void)memset(pst_cfg, 0, sizeof(*pst_cfg));

    (void)snprintf(pst_cfg->str_device, sizeof(pst_cfg->str_device), "%s", argv[1]);
    pst_cfg->u32_width       = (uint32_t)strtoul(argv[2], NULL, 10);
    pst_cfg->u32_height      = (uint32_t)strtoul(argv[3], NULL, 10);
    u32_fps                  = (uint32_t)strtoul(argv[4], NULL, 10);
    *pu32_frames             = (uint32_t)strtoul(argv[5], NULL, 10);

    pst_cfg->u32_fps          = u32_fps;
    pst_cfg->u32_pixelformat  = V4L2_PIX_FMT_NV12;
    pst_cfg->u32_buffer_count = TEST_BUF_CNT;

    *ppstr_dump = (argc >= 7) ? argv[6] : NULL;

    if ((0u == pst_cfg->u32_width) || (0u == pst_cfg->u32_height) ||
        (0u == *pu32_frames))
    {
        printf("invalid: w/h/frames must be > 0\n");
        return -1;
    }

    return 0;
}

/* ================================================================
 * main
 * ================================================================ */

int32_t main(int32_t argc, char **argv)
{
    v4l2_config_t   st_cfg;
    v4l2_capture_t *pst_cap  = NULL;
    frame_pool_t   *pst_pool = NULL;
    aiq_t           st_aiq;
    frame_t        *pst_frame;
    uint32_t        u32_frames   = 0u;
    uint32_t        u32_got      = 0u;
    uint32_t        u32_drained  = 0u;
    uint32_t        u32_dumped   = 0u;
    const char     *str_dump     = NULL;
    int32_t         s32_ret;
    int32_t         s32_exit     = 0;

    (void)memset(&st_aiq, 0, sizeof(st_aiq));

    if (0 != parse_args(argc, argv, &st_cfg, &u32_frames, &str_dump))
    {
        return 1;
    }

    (void)signal(SIGINT, on_signal);
    (void)signal(SIGTERM, on_signal);

    (void)cam_log_init("cam_test");

    printf("=== capture_test: %s %ux%u@%u, bufs=%u, target=%u frames ===\n",
           st_cfg.str_device, st_cfg.u32_width, st_cfg.u32_height,
           st_cfg.u32_fps, st_cfg.u32_buffer_count, u32_frames);

    /* ---------- ① 装配前先校验零拷贝的软约束 ---------- */
    /* ★ 池容量必须 < 缓冲数，否则下游一旦把帧全握住，驱动就没有空缓冲
     *   可填，表现为"跑一会儿突然不出帧"。
     *   这条约束为什么放在装配处而不是 create 里：create 只认识自己
     *   那一半，只有这里同时知道两个数值。*/
    if (TEST_POOL_CAP >= st_cfg.u32_buffer_count)
    {
        printf("FATAL: pool cap(%u) must be < buffer count(%u)\n",
               TEST_POOL_CAP, st_cfg.u32_buffer_count);
        return 1;
    }

    /* ---------- ② 构造 ---------- */
    pst_pool = frame_pool_create(TEST_POOL_CAP);
    if (NULL == pst_pool)
    {
        printf("FATAL: frame_pool_create failed\n");
        goto cleanup;
    }

    pst_cap = v4l2_capture_create(&st_cfg);
    if (NULL == pst_cap)
    {
        printf("FATAL: v4l2_capture_create failed\n");
        s32_exit = 1;
        goto cleanup;
    }

    /* ---------- ③ 绑定（两阶段：先都建出来，再互相接线）---------- */
    if (0 != frame_pool_set_recycle_cb(pst_pool, wire_on_recycle, pst_cap))
    {
        printf("FATAL: set_recycle_cb failed\n");
        s32_exit = 1;
        goto cleanup;
    }

    if (0 != v4l2_capture_set_sink(pst_cap, wire_on_frame, pst_pool))
    {
        printf("FATAL: set_sink failed\n");
        s32_exit = 1;
        goto cleanup;
    }

    /* ---------- ④ 启动 AIQ 3A ---------- */
    /* ★ 顺序依据 SDK 参考实现 rkipc/src/rv1126b_ipc/main.c:212-216：
     *     rk_isp_init();      <- AIQ 先 start
     *     rk_video_init();    <- 采集后 STREAMON
     *
     *   为什么必须这个顺序：
     *     3A（AE/AWB）要对【已经在跑的 ISP 统计流】做迭代。
     *     AIQ 先起来它会等 STREAM_START 事件，采集一开它就立刻接管。
     *     反过来（先采集）则会跟 AIQ 争 rkisp_mainpath，
     *     AE 收不到 statistics → 曝光停在最小值 → 画面全黑。
     *     实测对比：
     *       只有 rkaiq 在跑:  exposure = 2047（亮）
     *       先采集后 AIQ:    exposure = 225（黑，mean=17）
     *
     *   ★ 同时必须确保【没有另一个 rkaiq_3A_server 在跑】——
     *     SDK 的 S99rkipc 里就有 killall rkaiq_3A_server，
     *     两者是二选一的关系。*/
    s32_ret = aiq_init(&st_aiq, 0u, NULL);
    if (0 != s32_ret)
    {
        printf("FATAL: aiq_init failed: %d (check /tmp writable, iqfiles)\n",
               s32_ret);
        s32_exit = 1;
        goto cleanup;
    }

    printf("aiq: sensor='%s', 3A started\n", aiq_get_sensor_name(&st_aiq));

    /* ---------- ⑤ 启动采集 ---------- */
    s32_ret = v4l2_capture_start(pst_cap);
    if (0 != s32_ret)
    {
        printf("FATAL: v4l2_capture_start failed: %d\n", s32_ret);
        s32_exit = 1;
        goto cleanup;
    }

    printf("capturing... (Ctrl-C to stop early)\n");

    /* ---------- ⑤ 消费循环：扮演"编码线程" ---------- */
    {
        uint32_t u32_waited_ms = 0u;
        const uint32_t u32_max_ms = TEST_MAX_SECONDS * 1000u;

        while ((u32_got < u32_frames) && (0 == g_b_stop))
        {
            if (u32_waited_ms >= u32_max_ms)
            {
                printf("TIMEOUT: no frame for %u s, aborting\n", TEST_MAX_SECONDS);
                s32_exit = 1;
                break;
            }

            pst_frame = frame_pool_wait(pst_pool, 200);
            if (NULL == pst_frame)
            {
                u32_waited_ms += 200u;
                continue;
            }

            u32_waited_ms = 0u;

            /* 按序号 dump（默认第 1 帧，避开 AE 未收敛的首帧）*/
            if ((NULL != str_dump) && (u32_got == TEST_DUMP_FRAME_IDX))
            {
                if (0 == dump_frame(str_dump, pst_frame))
                {
                    u32_dumped = 1u;
                }
            }

            u32_got++;

            /* 模拟消费耗时：真实场景这里是编码器 import + 编码。
             * 故意留一点延时，用来暴露"下游慢时采集是否被拖住"。*/
            (void)usleep(2000u);

            /* ★ 归还 → 触发 wire_on_recycle → QBUF 还驱动。
             *   不归还的话池很快耗尽，采集会停摘。*/
            frame_pool_release(pst_pool, pst_frame);
        }
    }

    /* ---------- ⑥ 停流 ---------- */
    /* ★ 必须先 stop 再排空，顺序不可颠倒：
     *
     *   采集线程是独立跑的，它会一直 push 直到 u32_running 被清 0。
     *   若先排空：wait(0) 取空队列返回 NULL -> 循环结束 -> 但采集线程
     *   随后又 push 一帧 -> 那帧没人取，断言必然看到 in_flight=1。
     *   这个竞态无法靠"多循环几次"消除，只能先把生产者停掉。
     *
     *   stop 内部已保证：join 采集线程 -> 设 tearing_down -> STREAMOFF
     *   -> close。join 之后生产者不再产生新帧，池的内容就固定了。*/
    printf("stopping...\n");
    (void)v4l2_capture_stop(pst_cap);

    /* ---------- 停 3A ---------- */
    /* ★ 必须在 v4l2_capture_stop() 之后：
     *   先停采集再停 3A，否则 3A 可能在采集设备已关闭时
     *   还在尝试读 statistics（会打一堆错误日志）。*/
    aiq_deinit(&st_aiq);

    /* ---------- ⑦ 排空池中剩余帧 ---------- */
    /* ★ 为什么 here 还能 release：stop 里 munmap 了采集缓冲，
     *   但 release 走的路径是【帧池回调 -> v4l2_capture_release -> QBUF】，
     *   而 s32_fd 已置 -1，回调会跳过 QBUF（只递减引用计数、归还槽位）。
     *   所以这一步是安全的，且能把 in_flight 归零。
     *
     *   ⚠ 语义代价：这些帧的缓冲【没有】真正 QBUF 还给驱动。
     *   但无所谓 —— STREAMOFF + close(fd) 已经把全部驱动缓冲回收了
     *   （vb2_queue_release），这正是设备层 close 注释里写明的行为。*/
    {
        frame_t *pst_left;

        for (;;)
        {
            pst_left = frame_pool_wait(pst_pool, 0);
            if (NULL == pst_left)
            {
                break;
            }

            u32_drained++;
            frame_pool_release(pst_pool, pst_left);
        }
    }

    /* ---------- ⑧ 汇报 ---------- */
    printf("\n=== statistics (got=%u, drained=%u, dumped=%u) ===\n",
           u32_got, u32_drained, u32_dumped);
    print_stats(pst_cap, pst_pool);

    /* ★ 核心验收点：排空后每个投递的帧都必须已归还。
     *   recycled != pushed 说明有缓冲没回到驱动 —— 驱动可用缓冲会
     *   逐个耗尽，下次 start 拿不到缓冲。
     *   这是强断言（精确相等），因为上面已经排空了池。*/
    {
        frame_pool_stats_t st_pool_stats;

        if (0 == frame_pool_get_stats(pst_pool, &st_pool_stats))
        {
            if (0u != st_pool_stats.u32_in_flight)
            {
                printf("FAIL: in_flight=%u after drain -- frames not returned\n",
                       st_pool_stats.u32_in_flight);
                s32_exit = 1;
            }
            else if (st_pool_stats.u64_recycled != st_pool_stats.u64_pushed)
            {
                printf("FAIL: pushed=%llu but recycled=%llu -- buffers leaked\n",
                       (unsigned long long)st_pool_stats.u64_pushed,
                       (unsigned long long)st_pool_stats.u64_recycled);
                s32_exit = 1;
            }
            else
            {
                printf("PASS: all %llu frames recycled, driver buffers intact\n",
                       (unsigned long long)st_pool_stats.u64_recycled);
            }
        }
    }

cleanup:
    if (NULL != pst_cap)
    {
        v4l2_capture_destroy(pst_cap);
    }

    if (NULL != pst_pool)
    {
        frame_pool_destroy(pst_pool);
    }

    cam_log_close();

    printf("=== done (exit=%d) ===\n", s32_exit);

    return s32_exit;
}
