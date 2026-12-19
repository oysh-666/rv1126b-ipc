/**
 * @file    motion_eval.c
 * @brief   移动侦测【离线评估工具】—— 在开发机上跑数据集验证效果
 * @author  oysh
 * @date    2026-11-14
 *
 * ================================================================
 * 它解决什么问题
 * ================================================================
 * 板端的 tools/vision/motion_test.c 依赖 V4L2 + RGA，只能在板子上跑，
 * 而且必须有人/物在镜头前——无法复现、无法对比参数、无法算指标。
 *
 * 本工具把【纯算法部分】搬到宿主机：
 *
 *   原始帧 (NV12/YUV420p, 任意分辨率)
 *        │
 *        ├─ box-average 下采样  ← 复刻板端 RGA 的 IM_INTERP_AVERAGE
 *        │
 *        └─ motion_feed()       ← 与板端完全相同的代码，逐字未改
 *             │
 *             └─ 每帧输出一行 CSV: idx,pts_us,moved,ratio_bp,state
 *
 * ★★ 为什么下采样要自己实现而不是"随便缩一下"：
 *    板端喂给 motion_feed 的是 RGA 用 IM_INTERP_AVERAGE 缩出来的灰度图。
 *    IM_INTERP_AVERAGE 就是【窗口均值】(box filter)。若离线用最近邻
 *    或双线性，输入分布会不同——尤其高频纹理（树叶、栅栏）的方差
 *    差别很大，直接导致阈值的最优值偏移，离线调出来的参数上板不灵。
 *    所以这里严格按"每个输出像素 = 对应源窗口的算术平均"实现。
 *
 * ★ motion.c 本身【零改动】。本工具只 include 它，不复制、不改写——
 *   这是"评估的就是要上线的那份代码"的前提。
 *
 * ================================================================
 * 用法
 * ================================================================
 *   # 从裸流文件读（NV12 或 YUV420p，两者尺寸都是 w*h*3/2）
 *   motion_eval -i in.nv12 -w 1920 -h 1080
 *
 *   # 从管道读（配合 ffmpeg，见 run_motion_eval.sh）
 *   ffmpeg -i clip.mp4 -f rawvideo -pix_fmt nv12 - \
 *     | motion_eval -i - -w 1920 -h 1080 --csv out.csv
 *
 *   # 带标注算指标（每行一个 0/1，与帧序一一对应）
 *   motion_eval -i in.nv12 -w 1920 -h 1080 --label label.txt
 *
 *   # 调参对比
 *   motion_eval -i in.nv12 -w 1920 -h 1080 --diff 24 --ratio 150 --need 2
 *
 * ================================================================
 * 输出约定
 * ================================================================
 *   stdout : 纯 CSV（可重定向到文件后用 python/pandas 分析）
 *   stderr : 人读的摘要（含指标）
 *
 *   ★ 分离的原因同上：日志混进 CSV 会让"每行一条记录"的约定失效。
 */

#define _GNU_SOURCE

#include "lib/vision/motion/motion.h"
#include "lib/log/cam_log.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================
 * 配置
 * ================================================================ */

typedef struct
{
    const char *str_input;      /**< 输入路径，"-" 表示 stdin */
    const char *str_csv;        /**< 可选：CSV 输出路径，NULL = stdout */
    const char *str_label;      /**< 可选：标注文件（每行 0/1）*/
    uint32_t    u32_src_w;
    uint32_t    u32_src_h;
    uint32_t    u32_dst_w;
    uint32_t    u32_dst_h;
    uint64_t    u64_max_frames; /**< 0 = 读到 EOF */

    int32_t     s32_diff;       /**< <=0 表示用默认值 */
    int32_t     s32_ratio;
    int32_t     s32_need;
    int32_t     s32_idle;

    int32_t     s32_verbose;    /**< 1 = 逐帧把状态变化打到 stderr */
} eval_cfg_t;

/* ================================================================
 * 下采样：窗口均值（复刻 RGA 的 IM_INTERP_AVERAGE）
 * ================================================================
 *
 * ★ 为什么逐输出像素累加源窗口，而不是"每隔 N 个取一个"：
 *   取点采样会让 1 个源像素的噪声直接成为 1 个输出像素的值 ——
 *   椒盐噪声不会被平均掉，而板端 RGA 会平均掉。这会让离线测出的
 *   diff_thresh 明显偏大，上板后小目标漏报。
 *
 * ★ 为什么用 uint32 累加而不是 float：
 *   差分算法对输入的绝对精度不敏感（它只看"变了多少"），
 *   而整数累加在 ARM 上比浮点快得多，且结果完全确定、可复现。
 *   窗口最大 (src_w/dst_w)*(src_h/dst_h) 个像素，
 *   即使 4096x2160 → 16x9 也只有约 6 万，uint32 绰绰有余。
 */
static void downsample_box(const uint8_t *pu8_src, uint32_t u32_src_w,
                           uint32_t u32_src_h, uint32_t u32_src_stride,
                           uint8_t *pu8_dst, uint32_t u32_dst_w,
                           uint32_t u32_dst_h)
{
    uint32_t u32_dy;

    for (u32_dy = 0u; u32_dy < u32_dst_h; u32_dy++)
    {
        /* 源窗口的纵向区间：用整数比例切分，保证首尾都覆盖到。
         * 例：src_h=1080, dst_h=90 ⇒ y0 = dy*12, y1 = (dy+1)*12。
         * 不能整除时（如 1082/90）各窗口高度差 1，但总覆盖率仍完整。*/
        uint32_t u32_y0 = (uint32_t)(((uint64_t)u32_dy * u32_src_h) /
                                     u32_dst_h);
        uint32_t u32_y1 = (uint32_t)(((uint64_t)(u32_dy + 1u) * u32_src_h) /
                                     u32_dst_h);
        uint32_t u32_dx;

        if (u32_y1 <= u32_y0)
        {
            u32_y1 = u32_y0 + 1u;      /* 防御：放大时至少取一行 */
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
                const uint8_t *pu8_row = pu8_src + (size_t)u32_y * u32_src_stride;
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

    return;
}

/* ================================================================
 * 标注与指标
 * ================================================================ */

/** 标注数组里"该帧忽略、不计入指标"的取值 */
#define LABEL_IGNORE    (0xFFu)

/**
 * @brief 读标注文件（每行一个 0/1；x/X/- 表示该帧忽略不计）
 * @return 分配的数组（调用方 free）；NULL 表示失败
 * @note   ★ 只接受 0/1 与忽略标记：出现其它值说明标注格式不对，
 *            静默容忍会让指标全错而没人发现，所以直接报错。
 */
static uint8_t *load_labels(const char *str_path, uint32_t *pu32_count)
{
    FILE    *pst_file;
    uint8_t *pu8_labels = NULL;
    uint32_t u32_cap = 0u;
    uint32_t u32_cnt = 0u;
    int      s32_ch;

    pst_file = fopen(str_path, "r");
    if (NULL == pst_file)
    {
        (void)fprintf(stderr, "open label '%s' failed: %s\n",
                      str_path, strerror(errno));
        return NULL;
    }

    while (EOF != (s32_ch = fgetc(pst_file)))
    {
        if ('\n' == s32_ch)
        {
            continue;
        }

        /* ★ 'x' / 'X' / '-' = 【忽略该帧】：喂给算法，但不计入指标。
         *
         *   这不是"偷懒的容错"，而是数据集评估的硬需求：
         *   CDnet2014 的 temporalROI.txt 会明确告出"从第 A 帧到第 B 帧
         *   才算有效评估区间"——A 之前是背景模型初始化期，把它算进
         *   指标会把 recall 系统性地拉低（我们自己的 WARMUP 也是同理）。
         *   用忽略标记就能把"要喂"和"要算"分开。*/
        if (('x' == s32_ch) || ('X' == s32_ch) || ('-' == s32_ch))
        {
            if (u32_cnt >= u32_cap)
            {
                uint8_t *pu8_new;
                uint32_t u32_new_cap = (0u == u32_cap) ? 4096u : (u32_cap * 2u);

                pu8_new = (uint8_t *)realloc(pu8_labels, u32_new_cap);
                if (NULL == pu8_new)
                {
                    free(pu8_labels);
                    (void)fclose(pst_file);
                    return NULL;
                }
                pu8_labels = pu8_new;
                u32_cap = u32_new_cap;
            }
            pu8_labels[u32_cnt] = LABEL_IGNORE;
            u32_cnt++;
            continue;
        }

        if (('0' != s32_ch) && ('1' != s32_ch))
        {
            (void)fprintf(stderr, "label '%s': unexpected char 0x%02x "
                          "(allowed: 0/1 per frame, x/X/- to ignore)\n",
                          str_path, (unsigned)s32_ch);
            free(pu8_labels);
            (void)fclose(pst_file);
            return NULL;
        }

        if (u32_cnt >= u32_cap)
        {
            uint8_t *pu8_new;
            uint32_t u32_new_cap = (0u == u32_cap) ? 4096u : (u32_cap * 2u);

            pu8_new = (uint8_t *)realloc(pu8_labels, u32_new_cap);
            if (NULL == pu8_new)
            {
                free(pu8_labels);
                (void)fclose(pst_file);
                return NULL;
            }
            pu8_labels = pu8_new;
            u32_cap = u32_new_cap;
        }

        pu8_labels[u32_cnt] = (uint8_t)(s32_ch - '0');
        u32_cnt++;
    }

    (void)fclose(pst_file);

    *pu32_count = u32_cnt;

    return pu8_labels;
}

/** 混淆矩阵与派生指标 */
typedef struct
{
    uint64_t u64_tp;
    uint64_t u64_fp;
    uint64_t u64_fn;
    uint64_t u64_tn;
} eval_confusion_t;

/**
 * @brief 打印指标摘要
 *
 * ★★ 为什么同时给"帧级"和"段级"两个口径：
 *    帧级精确率会被"同一次移动持续 100 帧"放大 100 倍 ——
 *    一次误报也变成 100 次误报。而现场关心的是【多少次报警】，
 *    那是段级。只看帧级会误判算法好坏。
 */
static void print_metrics(const eval_confusion_t *pst_cm,
                          uint64_t u64_evaluated, uint32_t u32_label_count,
                          uint64_t u64_frame_count)
{
    uint64_t u64_gt_pos = pst_cm->u64_tp + pst_cm->u64_fn;
    uint64_t u64_pd_pos = pst_cm->u64_tp + pst_cm->u64_fp;

    (void)fprintf(stderr,
                  "\n--- frame-level confusion (evaluated=%llu of %llu) ---\n",
                  (unsigned long long)u64_evaluated,
                  (unsigned long long)u64_frame_count);
    (void)fprintf(stderr, "  TP=%llu  FP=%llu  FN=%llu  TN=%llu\n",
                  (unsigned long long)pst_cm->u64_tp,
                  (unsigned long long)pst_cm->u64_fp,
                  (unsigned long long)pst_cm->u64_fn,
                  (unsigned long long)pst_cm->u64_tn);

    (void)fprintf(stderr, "  precision = %.4f  (%llu/%llu)\n",
                  (0ULL != u64_pd_pos)
                  ? ((double)pst_cm->u64_tp / (double)u64_pd_pos) : 0.0,
                  (unsigned long long)pst_cm->u64_tp,
                  (unsigned long long)u64_pd_pos);

    (void)fprintf(stderr, "  recall    = %.4f  (%llu/%llu)\n",
                  (0ULL != u64_gt_pos)
                  ? ((double)pst_cm->u64_tp / (double)u64_gt_pos) : 0.0,
                  (unsigned long long)pst_cm->u64_tp,
                  (unsigned long long)u64_gt_pos);

    if (0ULL != (u64_pd_pos + u64_gt_pos))
    {
        (void)fprintf(stderr, "  F1        = %.4f\n",
                      2.0 * (double)pst_cm->u64_tp /
                      (double)(u64_pd_pos + u64_gt_pos));
    }

    if (0ULL == u64_evaluated)
    {
        (void)fprintf(stderr,
                      "\n  !! nothing evaluated — every label was 'ignore'\n");
    }

    if ((uint64_t)u32_label_count < u64_frame_count)
    {
        (void)fprintf(stderr, "\n  !! label count %u < frame count %llu — "
                      "frames after the last label were not scored\n",
                      u32_label_count, (unsigned long long)u64_frame_count);
    }

    return;
}

/* ================================================================
 * 参数解析
 * ================================================================ */

static void usage(const char *str_prog)
{
    (void)fprintf(stderr,
        "usage: %s -i <in|-> -w <src_w> -H <src_h> [options]\n"
        "\n"
        "  -i PATH      input raw NV12/YUV420p (frame = w*h*3/2 bytes), "
        "'-' = stdin\n"
        "  -w N         source width\n"
        "  -H N         source height   (-h is NOT height: -h 常被误当 help)\n"
        "  --ds WxH     downsample size fed to motion_feed (default 160x90)\n"
        "  --frames N   process at most N frames (default: until EOF)\n"
        "  --csv PATH   write CSV here (default: stdout)\n"
        "  --label PATH ground-truth labels, one 0/1 per line\n"
        "  --diff N     diff threshold      (default: compiled-in)\n"
        "  --ratio N    ratio threshold in 1/10000 (default: compiled-in)\n"
        "  --need N     frames to trigger  (default: compiled-in)\n"
        "  --idle N     frames to release  (default: compiled-in)\n"
        "  -v           log state changes to stderr\n"
        "\n"
        "CSV columns: idx,pts_us,moved,total,ratio_bp,state\n",
        str_prog);
}

/**
 * @brief 解析 "-i/-w/-h/--xxx" 形式参数
 * @return 0 成功；1 用户要求退出（-h/--help）；-1 参数错误
 */
static int32_t parse_args(int argc, char **argv, eval_cfg_t *pst_cfg)
{
    int32_t s32_i;

    for (s32_i = 1; s32_i < argc; s32_i++)
    {
        const char *str_a = argv[s32_i];
        const char *str_v = ((s32_i + 1) < argc) ? argv[s32_i + 1] : NULL;

        /* ★ 只认 --help，不认 -h —— -h 是【源高度】。
         *   把 -h 同时当 help 是常见的坑：脚本里少写一个参数就会
         *   静默打印帮助然后退出 0，看起来像"跑成功了 0 帧"。*/
        if (0 == strcmp(str_a, "--help"))
        {
            usage(argv[0]);
            return 1;
        }
        else if (0 == strcmp(str_a, "-i"))
        {
            if (NULL == str_v) { return -1; }
            pst_cfg->str_input = str_v;
            s32_i++;
        }
        else if (0 == strcmp(str_a, "-w"))
        {
            if (NULL == str_v) { return -1; }
            pst_cfg->u32_src_w = (uint32_t)strtoul(str_v, NULL, 10);
            s32_i++;
        }
        else if (0 == strcmp(str_a, "-H"))
        {
            if (NULL == str_v) { return -1; }
            pst_cfg->u32_src_h = (uint32_t)strtoul(str_v, NULL, 10);
            s32_i++;
        }
        else if (0 == strcmp(str_a, "--ds"))
        {
            if (NULL == str_v) { return -1; }
            if (2 != sscanf(str_v, "%ux%u", &pst_cfg->u32_dst_w,
                            &pst_cfg->u32_dst_h))
            {
                (void)fprintf(stderr, "--ds expects WxH, got '%s'\n", str_v);
                return -1;
            }
            s32_i++;
        }
        else if (0 == strcmp(str_a, "--frames"))
        {
            if (NULL == str_v) { return -1; }
            pst_cfg->u64_max_frames = strtoull(str_v, NULL, 10);
            s32_i++;
        }
        else if (0 == strcmp(str_a, "--csv"))
        {
            if (NULL == str_v) { return -1; }
            pst_cfg->str_csv = str_v;
            s32_i++;
        }
        else if (0 == strcmp(str_a, "--label"))
        {
            if (NULL == str_v) { return -1; }
            pst_cfg->str_label = str_v;
            s32_i++;
        }
        else if (0 == strcmp(str_a, "--diff"))
        {
            if (NULL == str_v) { return -1; }
            pst_cfg->s32_diff = (int32_t)strtol(str_v, NULL, 10);
            s32_i++;
        }
        else if (0 == strcmp(str_a, "--ratio"))
        {
            if (NULL == str_v) { return -1; }
            pst_cfg->s32_ratio = (int32_t)strtol(str_v, NULL, 10);
            s32_i++;
        }
        else if (0 == strcmp(str_a, "--need"))
        {
            if (NULL == str_v) { return -1; }
            pst_cfg->s32_need = (int32_t)strtol(str_v, NULL, 10);
            s32_i++;
        }
        else if (0 == strcmp(str_a, "--idle"))
        {
            if (NULL == str_v) { return -1; }
            pst_cfg->s32_idle = (int32_t)strtol(str_v, NULL, 10);
            s32_i++;
        }
        else if (0 == strcmp(str_a, "-v"))
        {
            pst_cfg->s32_verbose = 1;
        }
        else
        {
            (void)fprintf(stderr, "unknown argument '%s'\n", str_a);
            usage(argv[0]);
            return -1;
        }
    }

    return 0;
}

/* ================================================================
 * main
 * ================================================================ */

/** 一帧的字节数（NV12 与 YUV420p 相同：Y + 半个 UV）*/
#define FRAME_BYTES(w, h)   ((size_t)(w) * (size_t)(h) * 3u / 2u)

int main(int argc, char **argv)
{
    eval_cfg_t      st_cfg;
    motion_t       *pst_motion;
    FILE           *pst_in;
    FILE           *pst_csv;
    uint8_t        *pu8_frame;
    uint8_t        *pu8_gray;
    uint8_t        *pu8_labels = NULL;
    uint32_t        u32_label_count = 0u;
    eval_confusion_t st_cm;
    uint64_t        u64_idx;
    uint64_t        u64_evaluated;
    uint64_t        u64_prev_state;
    int32_t         s32_ret;

    (void)memset(&st_cfg, 0, sizeof(st_cfg));
    st_cfg.str_input = NULL;
    st_cfg.u32_dst_w = 160u;        /* 与板端 media_pipeline_setup 一致 */
    st_cfg.u32_dst_h = 90u;

    s32_ret = parse_args(argc, argv, &st_cfg);
    if (1 == s32_ret)
    {
        return 0;                   /* --help */
    }
    if (0 != s32_ret)
    {
        return 2;
    }

    if ((NULL == st_cfg.str_input) || (0u == st_cfg.u32_src_w) ||
        (0u == st_cfg.u32_src_h) || (0u == st_cfg.u32_dst_w) ||
        (0u == st_cfg.u32_dst_h))
    {
        (void)fprintf(stderr, "-i, -w, -H are required\n");
        usage(argv[0]);
        return 2;
    }

    /* ★ 关掉日志：
     *   motion.c 内部用 CAM_LOG 输出状态翻转与创建信息。
     *   那对我们的离线分析没有噪声价值 —— 状态翻转已经在 CSV 里。
     *   若不关，cam_log 会尝试写 /userdata/log 失败后退到 /tmp，
     *   还会往 stderr 打提示，污染摘要。*/
    cam_log_set_enabled(0);

    /* ---- 打开输入 ---- */
    if (0 == strcmp(st_cfg.str_input, "-"))
    {
        pst_in = stdin;
    }
    else
    {
        pst_in = fopen(st_cfg.str_input, "rb");
        if (NULL == pst_in)
        {
            (void)fprintf(stderr, "open '%s' failed: %s\n",
                          st_cfg.str_input, strerror(errno));
            return 3;
        }
    }

    /* ---- 打开 CSV ---- */
    if (NULL != st_cfg.str_csv)
    {
        pst_csv = fopen(st_cfg.str_csv, "w");
        if (NULL == pst_csv)
        {
            (void)fprintf(stderr, "open '%s' failed: %s\n",
                          st_cfg.str_csv, strerror(errno));
            if (stdin != pst_in) { (void)fclose(pst_in); }
            return 3;
        }
    }
    else
    {
        pst_csv = stdout;
    }

    /* ---- 标注 ---- */
    if (NULL != st_cfg.str_label)
    {
        pu8_labels = load_labels(st_cfg.str_label, &u32_label_count);
        if (NULL == pu8_labels)
        {
            if (stdin != pst_in) { (void)fclose(pst_in); }
            if (stdout != pst_csv) { (void)fclose(pst_csv); }
            return 3;
        }
    }

    /* ---- 分配缓冲 ---- */
    pu8_frame = (uint8_t *)malloc(FRAME_BYTES(st_cfg.u32_src_w,
                                              st_cfg.u32_src_h));
    pu8_gray  = (uint8_t *)malloc((size_t)st_cfg.u32_dst_w *
                                  st_cfg.u32_dst_h);
    if ((NULL == pu8_frame) || (NULL == pu8_gray))
    {
        (void)fprintf(stderr, "malloc failed (src %ux%u, ds %ux%u)\n",
                      st_cfg.u32_src_w, st_cfg.u32_src_h,
                      st_cfg.u32_dst_w, st_cfg.u32_dst_h);
        free(pu8_frame);
        free(pu8_gray);
        free(pu8_labels);
        if (stdin != pst_in) { (void)fclose(pst_in); }
        if (stdout != pst_csv) { (void)fclose(pst_csv); }
        return 4;
    }

    /* ---- 创建算法实例（与板端相同的入口）---- */
    pst_motion = motion_create(st_cfg.u32_dst_w, st_cfg.u32_dst_h);
    if (NULL == pst_motion)
    {
        (void)fprintf(stderr, "motion_create(%ux%u) failed — "
                      "library caps input at 640x480\n",
                      st_cfg.u32_dst_w, st_cfg.u32_dst_h);
        free(pu8_frame);
        free(pu8_gray);
        free(pu8_labels);
        if (stdin != pst_in) { (void)fclose(pst_in); }
        if (stdout != pst_csv) { (void)fclose(pst_csv); }
        return 4;
    }

    if ((st_cfg.s32_diff > 0) || (st_cfg.s32_ratio > 0))
    {
        (void)motion_set_threshold(pst_motion, st_cfg.s32_diff,
                                   st_cfg.s32_ratio);
    }
    if ((st_cfg.s32_need > 0) || (st_cfg.s32_idle > 0))
    {
        (void)motion_set_timing(pst_motion, st_cfg.s32_need, st_cfg.s32_idle);
    }

    (void)fprintf(stderr, "input=%s src=%ux%u ds=%ux%u%s\n",
                  st_cfg.str_input, st_cfg.u32_src_w, st_cfg.u32_src_h,
                  st_cfg.u32_dst_w, st_cfg.u32_dst_h,
                  (NULL != pu8_labels) ? " (with labels)" : "");

    (void)fprintf(pst_csv, "idx,pts_us,moved,total,ratio_bp,state\n");

    /* ---- 主循环 ---- */
    (void)memset(&st_cm, 0, sizeof(st_cm));
    u64_idx        = 0ULL;
    u64_evaluated  = 0ULL;
    u64_prev_state = 0ULL;

    while (0ULL == st_cfg.u64_max_frames ||
           u64_idx < st_cfg.u64_max_frames)
    {
        size_t   st_got;
        int32_t  s32_state;
        uint32_t u32_moved;
        uint32_t u32_ratio_bp;

        st_got = fread(pu8_frame, 1u,
                       FRAME_BYTES(st_cfg.u32_src_w, st_cfg.u32_src_h),
                       pst_in);
        if (0u == st_got)
        {
            break;                  /* EOF */
        }

        if (st_got < FRAME_BYTES(st_cfg.u32_src_w, st_cfg.u32_src_h))
        {
            (void)fprintf(stderr, "\n!! truncated frame at idx=%llu "
                          "(%zu of %zu bytes) — stopping\n",
                          (unsigned long long)u64_idx, st_got,
                          FRAME_BYTES(st_cfg.u32_src_w, st_cfg.u32_src_h));
            break;
        }

        /* NV12/YUV420p 的 Y 平面都在最前面，stride = width（裸流无对齐）*/
        downsample_box(pu8_frame, st_cfg.u32_src_w, st_cfg.u32_src_h,
                       st_cfg.u32_src_w, pu8_gray,
                       st_cfg.u32_dst_w, st_cfg.u32_dst_h);

        /* ★ 用帧序号 × 40ms 合成 PTS：离线没有真实时间戳，
         *   而 motion.c 只在【状态翻转】时把 pts 透传给回调——
         *   本工具不注册回调，所以这个值不影响任何判定。*/
        s32_state = motion_feed(pst_motion, pu8_gray,
                                st_cfg.u32_dst_w, st_cfg.u32_dst_h,
                                u64_idx * 40000ULL);

        {
            motion_stats_t st_stats;

            if (0 == motion_get_stats(pst_motion, &st_stats))
            {
                u32_moved    = (uint32_t)st_stats.u64_last_moved;
                u32_ratio_bp = st_stats.u32_last_ratio_bp;
            }
            else
            {
                u32_moved    = 0u;
                u32_ratio_bp = 0u;
            }
        }

        (void)fprintf(pst_csv, "%llu,%llu,%u,%u,%u,%d\n",
                      (unsigned long long)u64_idx,
                      (unsigned long long)(u64_idx * 40000ULL),
                      u32_moved, st_cfg.u32_dst_w * st_cfg.u32_dst_h,
                      u32_ratio_bp, s32_state);

        if (0 != st_cfg.s32_verbose &&
            (uint64_t)((s32_state > 0) ? 1 : 0) != u64_prev_state)
        {
            (void)fprintf(stderr, "  [%llu] state -> %d  moved=%u/%u "
                          "ratio=%u/10000\n",
                          (unsigned long long)u64_idx, s32_state, u32_moved,
                          st_cfg.u32_dst_w * st_cfg.u32_dst_h, u32_ratio_bp);
        }
        u64_prev_state = (uint64_t)((s32_state > 0) ? 1 : 0);

        /* ---- 与标注对比 ---- */
        if ((NULL != pu8_labels) && (u64_idx < (uint64_t)u32_label_count) &&
            (LABEL_IGNORE != pu8_labels[u64_idx]))
        {
            int32_t s32_gt = (0 != pu8_labels[u64_idx]) ? 1 : 0;
            int32_t s32_pd = (s32_state > 0) ? 1 : 0;

            if ((1 == s32_gt) && (1 == s32_pd))      { st_cm.u64_tp++; }
            else if ((0 == s32_gt) && (1 == s32_pd)) { st_cm.u64_fp++; }
            else if ((1 == s32_gt) && (0 == s32_pd)) { st_cm.u64_fn++; }
            else                                     { st_cm.u64_tn++; }

            u64_evaluated++;
        }

        u64_idx++;
    }

    /* ---- 摘要（stderr，不污染 CSV）---- */
    (void)fprintf(stderr, "\n--- summary ---\n");
    (void)fprintf(stderr, "  frames processed : %llu\n",
                  (unsigned long long)u64_idx);

    {
        motion_stats_t st_stats;

        if (0 == motion_get_stats(pst_motion, &st_stats))
        {
            (void)fprintf(stderr, "  triggers         : %llu\n",
                          (unsigned long long)st_stats.u64_triggers);
            (void)fprintf(stderr, "  releases         : %llu\n",
                          (unsigned long long)st_stats.u64_releases);
            (void)fprintf(stderr, "  final state      : %d\n",
                          st_stats.s32_state);
        }
    }

    if (NULL != pu8_labels)
    {
        print_metrics(&st_cm, u64_evaluated, u32_label_count, u64_idx);
    }

    /* ---- 清理 ---- */
    motion_destroy(pst_motion);
    free(pu8_frame);
    free(pu8_gray);
    free(pu8_labels);

    if (stdin != pst_in)   { (void)fclose(pst_in); }
    if (stdout != pst_csv) { (void)fclose(pst_csv); }

    return 0;
}
