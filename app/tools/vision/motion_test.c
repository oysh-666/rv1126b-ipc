/**
 * @file    motion_test.c
 * @brief   移动侦测端到端测试（板端）
 * @author  oysh
 * @date    2026-09-15
 *
 * 链路：
 *   采集线程 ──push──> 帧池 ──wait──> 侦测线程
 *                                       ├─ scaler_run   (RGA 硬件缩放)
 *                                       ├─ motion_feed  (CPU 算法)
 *                                       └─ release      (立即归还)
 *
 * ★ 本测试要验证的三件事：
 *   ① 全链路能跑通（RGA 缩放 + 算法判定 + 统计回收守恒）
 *   ② 【关键】侦测是"读即用"型消费者：feed 完立刻 release，
 *      不持有原帧 → 不挤占槽位 → push_full 应保持 0
 *   ③ RGA 的实际开销（对比纯采集）
 *
 * ★ 为什么侦测是独立线程而不是在 sink 回调里做：
 *   v4l2_capture_set_sink 只接受【一个】回调。编码、侦测都想拿帧
 *   就必须经过帧池扇出。这正是帧池"集中式账本"的价值：
 *   新增消费者不需要改采集模块。
 *
 * 用法：
 *   motion_test <dev> <w> <h> <fps> <frames> [dump_path]
 *   例：motion_test /dev/video23 1920 1080 30 300 /userdata/md.nv12
 *
 * 输出：
 *   - 每 N 帧打印一行进度（含移动格占比）
 *   - 结束时打印采集/帧池/缩放/侦测四方统计
 *   - 事件翻转（0↔1）时打印带时间戳的日志行
 */

#define _GNU_SOURCE

#include "lib/media/frame/frame_pool.h"
#include "lib/hal/v4l2/v4l2.h"
#include "lib/log/cam_log.h"
#include "lib/vision/motion/motion.h"
#include "lib/vision/scaler/scaler.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ================================================================
 * 测试参数
 * ================================================================ */

#define TEST_POOL_CAP       (6u)    /**< 帧池槽位（须 < 采集缓冲数）*/
#define TEST_BUF_CNT        (8u)    /**< 采集缓冲数 */
/**
 * 缩放输出尺寸（网格）。
 * ★ 必须是 16 的倍数 —— SDK 移动侦测的硬性要求，非 16 倍数的部分
 *   （最右列 / 最下行）官方明确不检测。
 *   原来是 160x90，换成 SDK 后端后 motion_create() 会直接拒绝
 *   （90 不是 16 的倍数），这里一并改成 16 倍数。
 */
#define TEST_DST_W          (320u)  /**< 缩放输出宽（网格）*/
#define TEST_DST_H          (176u)  /**< 缩放输出高（网格）*/
#define TEST_DUMP_FRAME_IDX (30u)   /**< dump 第几帧（避开预热期）*/
#define TEST_PROGRESS_EVERY (30u)   /**< 每多少帧打一行进度 */

/* ================================================================
 * 全局运行态
 * ================================================================ */

static volatile int32_t g_s32_running = 1;

static void on_sigterm(int s32_sig)
{
    (void)s32_sig;
    g_s32_running = 0;

    return;
}

/* ================================================================
 * 侦测上下文
 * ================================================================ */

typedef struct
{
    frame_pool_t  *pst_pool;        /**< 帧池（从这取帧）*/
    scaler_t      *pst_scaler;      /**< RGA 缩放器 */
    motion_t      *pst_motion;      /**< 侦测算法 */
    const char    *str_dump;        /**< dump 路径，NULL = 不 dump */

    /* 统计 */
    atomic_uint    u32_consumed;    /**< 已消费帧数 */
    atomic_uint    u32_scale_fail;  /**< 缩放失败次数 */
    atomic_uint    u32_feed_fail;   /**< 喂入失败次数 */
    atomic_uint    u32_dumped;      /**< 已 dump 次数 */
    atomic_uint    u32_triggers;    /**< 0->1 次数 */
    atomic_uint    u32_releases;    /**< 1->0 次数 */
} motion_ctx_t;

/* ================================================================
 * 移动事件回调（跑在侦测线程上）
 * ================================================================ */

static void on_motion_event(int32_t s32_motion, uint64_t u64_pts_us, void *p_ctx)
{
    motion_ctx_t *pst_ctx = (motion_ctx_t *)p_ctx;

    if (1 == s32_motion)
    {
        (void)atomic_fetch_add(&pst_ctx->u32_triggers, 1u);
    }
    else
    {
        (void)atomic_fetch_add(&pst_ctx->u32_releases, 1u);
    }

    /* ★ 回调里只做记账与打印：不得阻塞。
     *   真实项目应在此投递 MQTT 消息或写事件表。 */
    printf("  [MOTION] %s  pts=%llu us\n",
           (1 == s32_motion) ? "TRIGGER" : "RELEASE ",
           (unsigned long long)u64_pts_us);

    return;
}

/* ================================================================
 * 侦测线程
 * ================================================================ */

static void *motion_thread_fn(void *p_arg)
{
    motion_ctx_t *pst_ctx = (motion_ctx_t *)p_arg;
    frame_t      *pst_frame;
    frame_buf_t   st_buf;
    const uint8_t *pu8_gray;
    uint32_t      u32_seen = 0u;

    (void)pthread_setname_np(pthread_self(), "cam_motion");

    CAM_LOG("motion thread started (dst %ux%u)",
            scaler_get_dst_width(pst_ctx->pst_scaler),
            scaler_get_dst_height(pst_ctx->pst_scaler));

    while (0 != g_s32_running)
    {
        pst_frame = frame_pool_wait(pst_ctx->pst_pool, 200);
        if (NULL == pst_frame)
        {
            continue;       /* 超时：没帧，回去再等 */
        }

        (void)frame_get_buf(pst_frame, &st_buf);

        /* ---- RGA 硬件缩放 ---- */
        if (0 != scaler_run(pst_ctx->pst_scaler, &st_buf))
        {
            (void)atomic_fetch_add(&pst_ctx->u32_scale_fail, 1u);
            frame_pool_release(pst_ctx->pst_pool, pst_frame);
            continue;
        }

        pu8_gray = scaler_get_gray(pst_ctx->pst_scaler);
        if (NULL == pu8_gray)
        {
            (void)atomic_fetch_add(&pst_ctx->u32_scale_fail, 1u);
            frame_pool_release(pst_ctx->pst_pool, pst_frame);
            continue;
        }

        /* ---- 算法判定 ---- */
        {
            int32_t s32_ret;

            s32_ret = motion_feed(pst_ctx->pst_motion, pu8_gray,
                                  scaler_get_dst_width(pst_ctx->pst_scaler),
                                  scaler_get_dst_height(pst_ctx->pst_scaler),
                                  frame_get_pts_us(pst_frame));
            if (s32_ret < 0)
            {
                (void)atomic_fetch_add(&pst_ctx->u32_feed_fail, 1u);
            }
        }

        /* ---- 进度 ---- */
        u32_seen++;
        if (0u == (u32_seen % TEST_PROGRESS_EVERY))
        {
            motion_stats_t st_ms;

            (void)motion_get_stats(pst_ctx->pst_motion, &st_ms);

            printf("  [progress] seen=%u ratio=%u/10000 moved=%llu/%llu "
                   "triggers=%u releases=%u\n",
                   u32_seen, st_ms.u32_last_ratio_bp,
                   (unsigned long long)st_ms.u64_last_moved,
                   (unsigned long long)st_ms.u64_last_total,
                   atomic_load(&pst_ctx->u32_triggers),
                   atomic_load(&pst_ctx->u32_releases));
        }

        /* ---- dump 指定帧的缩放结果（供离线核对）---- */
        if ((NULL != pst_ctx->str_dump) &&
            (u32_seen == TEST_DUMP_FRAME_IDX))
        {
            FILE *p_file = fopen(pst_ctx->str_dump, "wb");

            if (NULL != p_file)
            {
                size_t st_w;

                st_w = (size_t)scaler_get_dst_width(pst_ctx->pst_scaler) *
                       (size_t)scaler_get_dst_height(pst_ctx->pst_scaler);

                if (st_w == fwrite(pu8_gray, 1u, st_w, p_file))
                {
                    (void)atomic_fetch_add(&pst_ctx->u32_dumped, 1u);
                    CAM_LOG("dumped %zu bytes gray -> %s (frame %u)",
                            st_w, pst_ctx->str_dump, u32_seen);
                }
                (void)fclose(p_file);
            }
        }

        (void)atomic_fetch_add(&pst_ctx->u32_consumed, 1u);

        /* ★★ 关键：读即用型消费者 —— 喂完立刻归还。
         *    因为 RGA 已把数据搬到自己的小缓冲，原帧不再需要。
         *    这样侦测算得再慢也不会挤占编码器的槽位。 */
        frame_pool_release(pst_ctx->pst_pool, pst_frame);
    }

    CAM_LOG("motion thread exiting: consumed=%u",
            atomic_load(&pst_ctx->u32_consumed));

    return NULL;
}

/* ================================================================
 * 采集侧接线：采集 → 帧池
 * ================================================================ */

static int32_t on_frame_from_cam(void *p_ctx, const v4l2_frame_t *pst_f)
{
    frame_buf_t  st_buf;
    frame_pool_t *pst_pool = (frame_pool_t *)p_ctx;

    (void)memset(&st_buf, 0, sizeof(st_buf));
    st_buf.s32_dma_fd   = pst_f->s32_dma_fd;
    st_buf.p_vaddr      = pst_f->p_vaddr;
    st_buf.u32_size     = pst_f->u32_size;
    st_buf.u32_capacity = pst_f->u32_capacity;
    st_buf.u32_fourcc   = pst_f->u32_fourcc;
    st_buf.u32_width    = pst_f->u32_width;
    st_buf.u32_height   = pst_f->u32_height;
    st_buf.u32_stride   = pst_f->u32_stride;

    /* 返回非 0 = 池满，采集层会当场把缓冲还驱动（丢帧不阻塞）*/
    return frame_pool_push(pst_pool, pst_f->u32_token, &st_buf,
                           pst_f->u64_pts_us);
}

/* ================================================================
 * 帧池回收回调：帧池 → 采集
 * ================================================================ */

static void on_frame_recycle(uint32_t u32_token, void *p_ctx)
{
    v4l2_capture_t *pst_cap = (v4l2_capture_t *)p_ctx;

    (void)v4l2_capture_release(pst_cap, u32_token);

    return;
}

/* ================================================================
 * 参数解析
 * ================================================================ */

typedef struct
{
    const char *str_dev;
    uint32_t    u32_w;
    uint32_t    u32_h;
    uint32_t    u32_fps;
    uint32_t    u32_frames;
    const char *str_dump;
} test_cfg_t;

static int32_t parse_args(int argc, char *argv[], test_cfg_t *pst_cfg)
{
    if (argc < 6)
    {
        printf("usage: %s <dev> <w> <h> <fps> <frames> [dump_path]\n", argv[0]);
        printf("  e.g. %s /dev/video23 1920 1080 30 300 /userdata/md.gray\n",
               argv[0]);
        return -1;
    }

    pst_cfg->str_dev    = argv[1];
    pst_cfg->u32_w      = (uint32_t)atoi(argv[2]);
    pst_cfg->u32_h      = (uint32_t)atoi(argv[3]);
    pst_cfg->u32_fps    = (uint32_t)atoi(argv[4]);
    pst_cfg->u32_frames = (uint32_t)atoi(argv[5]);
    pst_cfg->str_dump   = (argc >= 7) ? argv[6] : NULL;

    if ((0u == pst_cfg->u32_w) || (0u == pst_cfg->u32_h) ||
        (0u == pst_cfg->u32_frames))
    {
        printf("invalid args\n");
        return -1;
    }

    return 0;
}

/* ================================================================
 * main
 * ================================================================ */

int main(int argc, char *argv[])
{
    test_cfg_t       st_cfg;
    v4l2_config_t    st_vcfg;
    v4l2_stats_t     st_vstats;
    frame_pool_stats_t st_pstats;
    frame_pool_t    *pst_pool = NULL;
    v4l2_capture_t  *pst_cap  = NULL;
    scaler_t        *pst_sc   = NULL;
    motion_t        *pst_motion = NULL;
    motion_ctx_t     st_ctx;
    pthread_t        st_tid;
    int32_t          s32_ret;
    int32_t          s32_exit = 1;

    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    if (0 != parse_args(argc, argv, &st_cfg))
    {
        return 1;
    }

    (void)memset(&st_ctx, 0, sizeof(st_ctx));

    printf("\n########## motion e2e test ##########\n");
    printf("  device   : %s\n", st_cfg.str_dev);
    printf("  capture  : %ux%u @%u fps, bufs=%u\n",
           st_cfg.u32_w, st_cfg.u32_h, st_cfg.u32_fps, TEST_BUF_CNT);
    printf("  pool     : cap=%u\n", TEST_POOL_CAP);
    printf("  scale    : %ux%u -> %ux%u (RGA)\n",
           st_cfg.u32_w, st_cfg.u32_h, TEST_DST_W, TEST_DST_H);
    printf("  frames   : %u\n", st_cfg.u32_frames);

    (void)signal(SIGINT, on_sigterm);
    (void)signal(SIGTERM, on_sigterm);

    /* ---------- ① 帧池 ---------- */
    pst_pool = frame_pool_create(TEST_POOL_CAP);
    if (NULL == pst_pool)
    {
        printf("!! frame_pool_create failed\n");
        goto cleanup;
    }

    /* ---------- ② 缩放器（RGA）---------- */
    pst_sc = scaler_create(st_cfg.u32_w, st_cfg.u32_h, TEST_DST_W, TEST_DST_H);
    if (NULL == pst_sc)
    {
        printf("!! scaler_create failed (RGA 不可用？)\n");
        goto cleanup;
    }

    /* ---------- ③ 侦测算法 ---------- */
    pst_motion = motion_create(TEST_DST_W, TEST_DST_H);
    if (NULL == pst_motion)
    {
        printf("!! motion_create failed\n");
        goto cleanup;
    }
    (void)motion_set_event_cb(pst_motion, on_motion_event, &st_ctx);

    /* ---------- ④ 采集实例 ---------- */
    (void)memset(&st_vcfg, 0, sizeof(st_vcfg));
    (void)strncpy(st_vcfg.str_device, st_cfg.str_dev,
                  sizeof(st_vcfg.str_device) - 1u);
    st_vcfg.u32_width       = st_cfg.u32_w;
    st_vcfg.u32_height      = st_cfg.u32_h;
    st_vcfg.u32_fps         = st_cfg.u32_fps;
    st_vcfg.u32_pixelformat = V4L2_PIX_FMT_NV12;
    st_vcfg.u32_buffer_count = TEST_BUF_CNT;

    pst_cap = v4l2_capture_create(&st_vcfg);
    if (NULL == pst_cap)
    {
        printf("!! v4l2_capture_create failed\n");
        goto cleanup;
    }

    /* ---------- ⑤ 接线 ---------- */
    /* 采集 → 帧池 */
    if (0 != v4l2_capture_set_sink(pst_cap, on_frame_from_cam, pst_pool))
    {
        printf("!! set_sink failed\n");
        goto cleanup;
    }

    /* 帧池 → 采集（回收回调）*/
    if (0 != frame_pool_set_recycle_cb(pst_pool, on_frame_recycle, pst_cap))
    {
        printf("!! set_recycle_cb failed\n");
        goto cleanup;
    }

    /* ---------- ⑥ 启动侦测线程 ---------- */
    st_ctx.pst_pool   = pst_pool;
    st_ctx.pst_scaler = pst_sc;
    st_ctx.pst_motion = pst_motion;
    st_ctx.str_dump   = st_cfg.str_dump;

    s32_ret = pthread_create(&st_tid, NULL, motion_thread_fn, &st_ctx);
    if (0 != s32_ret)
    {
        printf("!! pthread_create failed: %d\n", s32_ret);
        goto cleanup;
    }

    /* ---------- ⑦ 启动采集 ---------- */
    if (0 != v4l2_capture_start(pst_cap))
    {
        printf("!! v4l2_capture_start failed\n");
        g_s32_running = 0;
        (void)pthread_join(st_tid, NULL);
        goto cleanup;
    }

    printf("\n--- running, %u frames ---\n", st_cfg.u32_frames);

    /* ---------- ⑧ 等待目标帧数 ---------- */
    {
        uint32_t u32_waited = 0u;
        uint32_t u32_timeout_ms = 0u;

        /* 超时保护：帧数 * 帧间隔 * 3 倍余量 */
        u32_timeout_ms = (0u != st_cfg.u32_fps)
                       ? (st_cfg.u32_frames * 3000u / st_cfg.u32_fps) + 5000u
                       : 60000u;

        while (u32_waited < u32_timeout_ms)
        {
            if (atomic_load(&st_ctx.u32_consumed) >= st_cfg.u32_frames)
            {
                break;
            }

            if (0 == g_s32_running)
            {
                break;
            }

            (void)usleep(100000);       /* 100ms */
            u32_waited += 100u;
        }
    }

    /* ---------- ⑨ 收尾 ---------- */
    printf("\n--- stopping ---\n");

    (void)v4l2_capture_stop(pst_cap);       /* 先停采集（会 join 采集线程）*/

    g_s32_running = 0;
    (void)pthread_join(st_tid, NULL);       /* 再停侦测线程 */

    /* 排空帧池里残留的帧（采集已停，不该再有新帧进来）*/
    {
        frame_t *pst_frame;
        uint32_t u32_drained = 0u;

        while (NULL != (pst_frame = frame_pool_wait(pst_pool, 0)))
        {
            frame_pool_release(pst_pool, pst_frame);
            u32_drained++;
        }

        printf("  drained leftover frames: %u\n", u32_drained);
    }

    /* ---------- ⑩ 统计 ---------- */
    printf("\n=== statistics ===\n");

    (void)v4l2_capture_get_stats(pst_cap, &st_vstats);
    printf("  capture : frames=%llu timeouts=%llu errors=%llu "
           "pool_exhausted=%llu bytes=%llu\n",
           (unsigned long long)st_vstats.u64_frames,
           (unsigned long long)st_vstats.u64_timeouts,
           (unsigned long long)st_vstats.u64_errors,
           (unsigned long long)st_vstats.u64_pool_exhausted,
           (unsigned long long)st_vstats.u64_bytes);

    (void)frame_pool_get_stats(pst_pool, &st_pstats);
    printf("  pool    : pushed=%llu popped=%llu push_full=%llu "
           "recycled=%llu in_flight=%u cap=%u\n",
           (unsigned long long)st_pstats.u64_pushed,
           (unsigned long long)st_pstats.u64_popped,
           (unsigned long long)st_pstats.u64_push_full,
           (unsigned long long)st_pstats.u64_recycled,
           st_pstats.u32_in_flight, st_pstats.u32_capacity);

    {
        uint64_t u64_runs = 0u;
        uint64_t u64_fails = 0u;
        motion_stats_t st_ms;

        (void)scaler_get_stats(pst_sc, &u64_runs, &u64_fails);
        printf("  scaler  : runs=%llu failures=%llu\n",
               (unsigned long long)u64_runs, (unsigned long long)u64_fails);

        (void)motion_get_stats(pst_motion, &st_ms);
        printf("  motion  : frames=%llu state=%d triggers=%llu releases=%llu\n",
               (unsigned long long)st_ms.u64_frames, st_ms.s32_state,
               (unsigned long long)st_ms.u64_triggers,
               (unsigned long long)st_ms.u64_releases);
    }

    printf("  thread  : consumed=%u scale_fail=%u feed_fail=%u dumped=%u\n",
           atomic_load(&st_ctx.u32_consumed),
           atomic_load(&st_ctx.u32_scale_fail),
           atomic_load(&st_ctx.u32_feed_fail),
           atomic_load(&st_ctx.u32_dumped));

    /* ---------- 判定 ---------- */
    printf("\n=== verdict ===\n");

    if (0u != st_pstats.u64_push_full)
    {
        printf("  ⚠️  push_full=%llu (>0) — 侦测挤占了槽位，\n"
               "      说明'读即用'没做到（不该持有原帧）\n",
               (unsigned long long)st_pstats.u64_push_full);
    }
    else
    {
        printf("  ✅ push_full=0 — 侦测未挤占槽位（读即用生效）\n");
    }

    if (0u != atomic_load(&st_ctx.u32_scale_fail))
    {
        printf("  ⚠️  scaler 失败 %u 次\n", atomic_load(&st_ctx.u32_scale_fail));
    }
    else
    {
        printf("  ✅ scaler 零失败\n");
    }

    if (st_pstats.u64_pushed != st_pstats.u64_recycled)
    {
        printf("  ⚠️  pushed(%llu) != recycled(%llu) — 有帧未归还\n",
               (unsigned long long)st_pstats.u64_pushed,
               (unsigned long long)st_pstats.u64_recycled);
    }
    else
    {
        printf("  ✅ 全部 %llu 帧已回收，无泄漏\n",
               (unsigned long long)st_pstats.u64_pushed);
    }

    s32_exit = 0;

cleanup:
    if (NULL != pst_motion)
    {
        motion_destroy(pst_motion);
    }
    if (NULL != pst_sc)
    {
        scaler_destroy(pst_sc);
    }
    if (NULL != pst_pool)
    {
        frame_pool_destroy(pst_pool);
    }
    if (NULL != pst_cap)
    {
        v4l2_capture_destroy(pst_cap);
    }

    printf("\n=== done (exit=%d) ===\n", s32_exit);

    return s32_exit;
}
