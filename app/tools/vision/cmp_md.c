/**
 * @file    cmp_md.c
 * @brief   SDK 移动侦测（libmd_share.so）与我们的 motion.c 的 A/B 对比工具
 *
 * ================================================================
 * 为什么要写这个
 * ================================================================
 * SDK 里有 Rockchip 官方的移动侦测算法（libmd_share.so），但它是
 * **aarch64 二进制**，开发机是 x86_64 —— 不能直接链接。
 *
 * 本工具的做法：
 *   ① 用 SDK 的 aarch64 交叉工具链编译 → aarch64 可执行文件
 *   ② 在开发机上用 qemu-aarch64-static 运行
 *   ③ 同一进程内同时跑【两套算法】，喂【完全相同的下采样图】
 *
 * ★★ 为什么必须在同一进程里跑而不是分两次跑：
 *    下采样是箱式平均，只要参数相同结果就一样。但如果分两次跑，
 *    就必须保证两次的输入、下采样、帧序完全一致 —— 任何一处差异
 *    都会变成"算法差异"的假象。同进程内共用同一块 ds 缓冲最保险。
 *
 * ★★ 为什么用 qemu 而不是上板：
 *    用户在家做项目，没有板子可随时用。而移动侦测是纯 CPU 算法，
 *    没有 NEON 之外的特殊指令，qemu-aarch64 能正确模拟。
 *    ⚠️ 唯一不可信的是【耗时】—— qemu 比真机慢十几倍，所以本工具
 *       不测性能，只测准确率。
 *
 * ================================================================
 * 用法
 * ================================================================
 *   ffmpeg -v error -start_number 1 -i input/in%06d.jpg \
 *     -f rawvideo -pix_fmt nv12 - \
 *     | qemu-aarch64-static -L $SYSROOT ./cmp_md \
 *         -w 360 -H 240 --ds 176x96 --out /tmp/cmp.csv
 *
 * ================================================================
 * 输出
 * ================================================================
 *   CSV: idx,our_moved,our_ratio_bp,our_state,sdk_regions,sdk_area_bp,sdk_state
 *
 *   ★ sdk_state 用的是"有任一有效区域即算有运动"（灵敏度 1）。
 *     这是最宽松的判据，对 SDK 算法有利 —— 若这样它还输，
 *     说明差距是真的。反过来若它赢了，则要在后处理里加面积阈值
 *     再比一次才公平。
 */

#define _GNU_SOURCE

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* SDK 的移动侦测接口 */
#include "move_detection.h"

/* 我们的算法（同一份源码，交叉编译进来） */
#include "lib/vision/motion/motion.h"
#include "lib/log/cam_log.h"

/* SDK 的 info_list 容量（照抄官方 test.c 的 4096）*/
#define SDK_INFO_MAX    (4096)

/** 取单调时钟（微秒），用于统计 CPU 耗时 */
static uint64_t now_us(void)
{
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000);
}

typedef struct
{
    const char *str_input;
    const char *str_csv;
    uint32_t    u32_src_w;
    uint32_t    u32_src_h;
    uint32_t    u32_ds_w;
    uint32_t    u32_ds_h;
    uint64_t    u64_max_frames;
    int32_t     s32_sensitivity;   /**< SDK 灵敏度，-1 = 不设置 */
    int32_t     s32_single_ref;    /**< SDK 单参考帧模式 */
    int32_t     s32_our_ratio;     /**< 我们的比例阈值，<=0 = 用默认 */
    int32_t     s32_our_diff;      /**< 我们的差值阈值，<=0 = 用默认 */
    /** ★ 1 = 输入已经是下采样好的灰度帧（每帧 ds_w*ds_h 字节），
     *       跳过解码与下采样。用于【板端跑】：把数据集在 x86 上
     *       预处理成 16.9 KB/帧 的小文件，1700 帧才 28 MB，
     *       远小于传整段 NV12（220 MB）。*/
    int32_t     s32_ds_in;
} cfg_t;

/* ================================================================
 * 箱式下采样（与 motion_eval.c / RGA 的 IM_INTERP_AVERAGE 一致）
 * ================================================================ */
static void downsample_box(const uint8_t *pu8_src, uint32_t u32_src_w,
                           uint32_t u32_src_h, uint8_t *pu8_dst,
                           uint32_t u32_dst_w, uint32_t u32_dst_h)
{
    uint32_t u32_dy;

    for (u32_dy = 0u; u32_dy < u32_dst_h; u32_dy++)
    {
        uint32_t u32_y0 = (uint32_t)(((uint64_t)u32_dy * u32_src_h) / u32_dst_h);
        uint32_t u32_y1 = (uint32_t)(((uint64_t)(u32_dy + 1u) * u32_src_h) /
                                     u32_dst_h);
        uint32_t u32_dx;

        if (u32_y1 <= u32_y0)
        {
            u32_y1 = u32_y0 + 1u;
        }

        for (u32_dx = 0u; u32_dx < u32_dst_w; u32_dx++)
        {
            uint32_t u32_x0 = (uint32_t)(((uint64_t)u32_dx * u32_src_w) /
                                         u32_dst_w);
            uint32_t u32_x1 = (uint32_t)(((uint64_t)(u32_dx + 1u) * u32_src_w) /
                                         u32_dst_w);
            uint32_t u32_sum = 0u;
            uint32_t u32_cnt = 0u;
            uint32_t u32_y;

            if (u32_x1 <= u32_x0)
            {
                u32_x1 = u32_x0 + 1u;
            }

            for (u32_y = u32_y0; u32_y < u32_y1; u32_y++)
            {
                const uint8_t *pu8_row = pu8_src + (size_t)u32_y * u32_src_w;
                uint32_t       u32_x;

                for (u32_x = u32_x0; u32_x < u32_x1; u32_x++)
                {
                    u32_sum += pu8_row[u32_x];
                    u32_cnt++;
                }
            }

            pu8_dst[(size_t)u32_dy * u32_dst_w + u32_dx] =
                (uint8_t)(u32_sum / u32_cnt);
        }
    }
}

static void usage(const char *p)
{
    (void)fprintf(stderr,
        "usage: %s -w <src_w> -H <src_h> --ds WxH [options]\n"
        "  -i PATH         input raw NV12/YUV420p, '-' or omitted = stdin\n"
        "  -w N            source width\n"
        "  -H N            source height\n"
        "  --ds WxH        downsampled size (SDK 要求宽高为 16 的倍数)\n"
        "  --out PATH      CSV output (default: stdout)\n"
        "  --frames N      max frames\n"
        "  --single-ref    SDK 单参考帧模式 (default: 多参考帧)\n"
        "  --sdk-sens N    SDK 灵敏度 (default: 不设置，用库内默认)\n"
        "  --our-ratio N   我们的 ratio 阈值 (default: 库内默认)\n"
        "  --our-diff N    我们的 diff 阈值 (default: 库内默认)\n"
        "  --ds-in         输入已是下采样灰度帧，跳过解码与下采样\n"
        "                  （板端批量跑用，每帧 ds_w*ds_h 字节）\n",
        p);
}

static int32_t parse(int argc, char **argv, cfg_t *c)
{
    int32_t i;

    for (i = 1; i < argc; i++)
    {
        const char *a = argv[i];
        const char *v = ((i + 1) < argc) ? argv[i + 1] : NULL;

        if (0 == strcmp(a, "-i"))            { if (!v) return -1; c->str_input = v; i++; }
        else if (0 == strcmp(a, "-w"))       { if (!v) return -1; c->u32_src_w = (uint32_t)strtoul(v, NULL, 10); i++; }
        else if (0 == strcmp(a, "-H"))       { if (!v) return -1; c->u32_src_h = (uint32_t)strtoul(v, NULL, 10); i++; }
        else if (0 == strcmp(a, "--ds"))
        {
            if (!v) return -1;
            if (2 != sscanf(v, "%ux%u", &c->u32_ds_w, &c->u32_ds_h)) return -1;
            i++;
        }
        else if (0 == strcmp(a, "--out"))    { if (!v) return -1; c->str_csv = v; i++; }
        else if (0 == strcmp(a, "--frames")) { if (!v) return -1; c->u64_max_frames = strtoull(v, NULL, 10); i++; }
        else if (0 == strcmp(a, "--single-ref")) { c->s32_single_ref = 1; }
        else if (0 == strcmp(a, "--sdk-sens"))   { if (!v) return -1; c->s32_sensitivity = (int32_t)strtol(v, NULL, 10); i++; }
        else if (0 == strcmp(a, "--our-ratio"))  { if (!v) return -1; c->s32_our_ratio = (int32_t)strtol(v, NULL, 10); i++; }
        else if (0 == strcmp(a, "--our-diff"))   { if (!v) return -1; c->s32_our_diff = (int32_t)strtol(v, NULL, 10); i++; }
        else if (0 == strcmp(a, "--ds-in"))      { c->s32_ds_in = 1; }
        else { (void)fprintf(stderr, "unknown arg '%s'\n", a); return -1; }
    }
    return 0;
}

int main(int argc, char **argv)
{
    cfg_t        c;
    FILE        *fin;
    FILE        *fcsv;
    uint8_t     *pu8_frame;
    uint8_t     *pu8_ds;
    motion_t    *our;
    struct md_ctx *sdk;
    ROI_INFO     roi;
    INFO_LIST    info[SDK_INFO_MAX];
    uint64_t     idx = 0ULL;
    size_t       frame_bytes;
    uint64_t     u64_our_us = 0ULL;
    uint64_t     u64_sdk_us = 0ULL;

    (void)memset(&c, 0, sizeof(c));
    c.str_input       = "-";
    c.s32_sensitivity = -1;

    if (0 != parse(argc, argv, &c))
    {
        usage(argv[0]);
        return 2;
    }

    if ((0u == c.u32_src_w) || (0u == c.u32_src_h) ||
        (0u == c.u32_ds_w) || (0u == c.u32_ds_h))
    {
        (void)fprintf(stderr, "-w/-H/--ds are required\n");
        usage(argv[0]);
        return 2;
    }

    /* ★ SDK 算法的已知限制：下采样宽高不是 16 的倍数时，
     *   最右/最下的块不会被处理（官方文档"遗留问题"一节）。
     *   这里【只警告不拒绝】—— 用户可能故意想验证这一点，
     *   但默认值应当是可用的（176x96 而非 160x90）。*/
    if ((0u != (c.u32_ds_w % 16u)) || (0u != (c.u32_ds_h % 16u)))
    {
        (void)fprintf(stderr,
            "⚠ ds=%ux%u 不是 16 的倍数 —— SDK 算法会跳过边缘块，"
            "对比结果对它不利\n", c.u32_ds_w, c.u32_ds_h);
    }

    /* motion.c 内部的 CAM_LOG 会污染输出，关掉 */
    cam_log_set_enabled(0);

    fin = (0 == strcmp(c.str_input, "-")) ? stdin : fopen(c.str_input, "rb");
    if (NULL == fin)
    {
        (void)fprintf(stderr, "open '%s' failed: %s\n", c.str_input,
                      strerror(errno));
        return 3;
    }

    fcsv = (NULL == c.str_csv) ? stdout : fopen(c.str_csv, "w");
    if (NULL == fcsv)
    {
        (void)fprintf(stderr, "open '%s' failed: %s\n", c.str_csv,
                      strerror(errno));
        if (stdin != fin) { (void)fclose(fin); }
        return 3;
    }

    /* --ds-in 时“帧”就是 ds 尺寸的灰度图，否则是 NV12 全帧 */
    frame_bytes = (0 != c.s32_ds_in)
        ? (size_t)c.u32_ds_w * c.u32_ds_h
        : ((size_t)c.u32_src_w * c.u32_src_h * 3u / 2u);
    pu8_frame = (uint8_t *)malloc(frame_bytes);
    pu8_ds    = (uint8_t *)malloc((size_t)c.u32_ds_w * c.u32_ds_h);
    if ((NULL == pu8_frame) || (NULL == pu8_ds))
    {
        (void)fprintf(stderr, "malloc failed\n");
        return 4;
    }

    /* ---- 初始化我们的算法 ---- */
    our = motion_create(c.u32_ds_w, c.u32_ds_h);
    if (NULL == our)
    {
        (void)fprintf(stderr, "motion_create(%ux%u) failed "
                      "(library caps at 640x480)\n", c.u32_ds_w, c.u32_ds_h);
        return 4;
    }
    if ((c.s32_our_ratio > 0) || (c.s32_our_diff > 0))
    {
        (void)motion_set_threshold(our, c.s32_our_diff, c.s32_our_ratio);
    }

    /* ---- 初始化 SDK 算法 ---- */
    sdk = move_detection_init((int)c.u32_src_w, (int)c.u32_src_h,
                              (int)c.u32_ds_w, (int)c.u32_ds_h,
                              c.s32_single_ref);
    if (NULL == sdk)
    {
        (void)fprintf(stderr, "move_detection_init(%ux%u -> %ux%u) failed\n",
                      c.u32_src_w, c.u32_src_h, c.u32_ds_w, c.u32_ds_h);
        return 4;
    }
    if (c.s32_sensitivity >= 0)
    {
        int32_t rc = move_detection_set_sensitivity(sdk, c.s32_sensitivity);
        (void)fprintf(stderr, "sdk sensitivity=%d rc=%d\n",
                      c.s32_sensitivity, rc);
    }

    (void)fprintf(stderr,
        "src=%ux%u ds=%ux%u sdk_mode=%s our_ratio=%d our_diff=%d\n",
        c.u32_src_w, c.u32_src_h, c.u32_ds_w, c.u32_ds_h,
        (0 != c.s32_single_ref) ? "single-ref" : "multi-ref",
        c.s32_our_ratio, c.s32_our_diff);

    (void)fprintf(fcsv,
        "idx,our_moved,our_ratio_bp,our_state,sdk_regions,sdk_area_bp,sdk_state\n");

    while (0ULL == c.u64_max_frames || idx < c.u64_max_frames)
    {
        size_t  got;
        int32_t our_state;
        int32_t sdk_regions = 0;
        uint64_t u64_area = 0ULL;
        int32_t sdk_state;
        uint32_t u32_moved = 0u, u32_ratio_bp = 0u;
        int32_t  i;

        got = fread(pu8_frame, 1u, frame_bytes, fin);
        if (0u == got)
        {
            break;
        }
        if (got < frame_bytes)
        {
            (void)fprintf(stderr, "\n!! truncated at idx=%llu\n",
                          (unsigned long long)idx);
            break;
        }

        if (0 != c.s32_ds_in)
        {
            /* 输入已经是目标尺寸的灰度图，直接共用同一块缓冲 */
            memcpy(pu8_ds, pu8_frame, frame_bytes);
        }
        else
        {
            /* NV12/YUV420p 的 Y 平面在首部，stride = width */
            downsample_box(pu8_frame, c.u32_src_w, c.u32_src_h,
                           pu8_ds, c.u32_ds_w, c.u32_ds_h);
        }

        /* ---- 我们的算法 ---- */
        {
            uint64_t t0 = now_us();
            our_state = motion_feed(our, pu8_ds, c.u32_ds_w, c.u32_ds_h,
                                    idx * 40000ULL);
            u64_our_us += now_us() - t0;
        }
        {
            motion_stats_t st;
            if (0 == motion_get_stats(our, &st))
            {
                u32_moved    = (uint32_t)st.u64_last_moved;
                u32_ratio_bp = st.u32_last_ratio_bp;
            }
        }

        /* ---- SDK 算法 ----
         * ★ info_list 必须先清零（官方文档明确要求）。
         * ★ move_detection() 返回 void，失败是静默的 —— 所以只能靠
         *   "一帧都解析不出区域"来间接判断（在汇总里会明显异常）。*/
        (void)memset(info, 0, sizeof(info));
        roi.flag          = 1;
        roi.is_move       = 0;
        roi.up_left[0]    = 0;                        /* y */
        roi.up_left[1]    = 0;                        /* x */
        roi.down_right[0] = (unsigned short)(c.u32_src_h - 1u);   /* y */
        roi.down_right[1] = (unsigned short)(c.u32_src_w - 1u);   /* x */

        { uint64_t t1 = now_us();

        move_detection(sdk, pu8_ds, &roi, info);
        u64_sdk_us += now_us() - t1;
        }

        for (i = 0; i < SDK_INFO_MAX; i++)
        {
            if (0 == info[i].flag)
            {
                break;      /* 有效项连续排列在前，遇到无效即结束 */
            }
            sdk_regions++;
            {
                /* 坐标是【原始图】坐标（官方文档明确）*/
                int w = (int)info[i].down_right[1] - (int)info[i].up_left[1] + 1;
                int h = (int)info[i].down_right[0] - (int)info[i].up_left[0] + 1;
                if ((w > 0) && (h > 0))
                {
                    u64_area += (uint64_t)w * (uint64_t)h;
                }
            }
        }

        /* 面积占原始画面比例（万分比），便于与我们按 ds 图算的比 */
        {
            uint64_t u64_src_total = (uint64_t)c.u32_src_w * c.u32_src_h;
            uint32_t u32_area_bp = (0ULL != u64_src_total)
                ? (uint32_t)(u64_area * 10000ULL / u64_src_total) : 0u;
            sdk_state = (sdk_regions > 0) ? 1 : 0;

            (void)fprintf(fcsv, "%llu,%u,%u,%d,%d,%u,%d\n",
                          (unsigned long long)idx, u32_moved, u32_ratio_bp,
                          our_state, sdk_regions, u32_area_bp, sdk_state);
        }

        idx++;
    }

    (void)fprintf(stderr, "frames=%llu\n", (unsigned long long)idx);
    if (0ULL != idx)
    {
        (void)fprintf(stderr,
            "timing: ours=%.3f ms/frame  sdk=%.3f ms/frame  (%llu frames)\n",
            (double)u64_our_us / 1000.0 / (double)idx,
            (double)u64_sdk_us / 1000.0 / (double)idx,
            (unsigned long long)idx);
    }

    move_detection_deinit(sdk);
    motion_destroy(our);
    free(pu8_frame);
    free(pu8_ds);
    if (stdin != fin)     { (void)fclose(fin); }
    if (stdout != fcsv)   { (void)fclose(fcsv); }

    return 0;
}
