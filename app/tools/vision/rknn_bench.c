/**
 * @file    rknn_bench.c
 * @brief   在板端实测 RKNN 模型的推理耗时（不依赖 OpenCV）
 *
 * ================================================================
 * 为什么要写这个而不是用 SDK 的 demo
 * ================================================================
 * SDK 的 rknn_yolov5_demo 依赖 OpenCV 做前处理，编译和部署都重；
 * 而我们这一步只想知道**一帧推理要多少毫秒**，不需要真实的检测结果。
 *
 * 所以本程序：
 *   · 只链接 librknnrt.so，零第三方依赖
 *   · 输入用合成图（可重复、无 IO 抖动）
 *   · 分别统计 rknn_run（纯 NPU）与整条链路（含输入量化/输出取回）
 *
 * ★ 为什么不测 end-to-end（含 V4L2 采集 + RGA 缩放 + 后处理）：
 *   那些部件的耗时已经由 media_pipeline_diag 报出来了，
 *   这里只补上缺失的一环：NPU。混在一起测反而分不清瓶颈。
 *
 * ================================================================
 * 用法
 * ================================================================
 *   ./rknn_bench model.rknn                # 默认跑 100 次，预热 10 次
 *   ./rknn_bench model.rknn --iters 200
 *   ./rknn_bench model.rknn --dump out.bin # 顺便把输出张量落盘
 *
 * 输出（stdout 为 CSV，stderr 为人读摘要）
 * ================================================================ */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rknn_api.h"

/** 取单调时钟（微秒）。NPU 推理是毫秒级，用 CLOCK_MONOTONIC 才稳。 */
static uint64_t now_us(void)
{
    struct timespec ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000);
}

static void print_err(const char *str_what, int32_t s32_ret)
{
    (void)fprintf(stderr, "%s failed: %d\n", str_what, s32_ret);
}

/** 读整个文件到堆。模型通常几十 MB，不用 mmap 是为了跨文件系统通用。 */
static uint8_t *read_file(const char *str_path, size_t *p_size)
{
    FILE    *f;
    uint8_t *pu8_buf;
    long     l_size;

    f = fopen(str_path, "rb");
    if (NULL == f)
    {
        (void)fprintf(stderr, "open '%s' failed: %s\n", str_path,
                      strerror(errno));
        return NULL;
    }
    if (0 != fseek(f, 0, SEEK_END) || (l_size = ftell(f)) < 0 ||
        0 != fseek(f, 0, SEEK_SET))
    {
        (void)fprintf(stderr, "seek '%s' failed\n", str_path);
        (void)fclose(f);
        return NULL;
    }

    pu8_buf = (uint8_t *)malloc((size_t)l_size);
    if (NULL == pu8_buf)
    {
        (void)fprintf(stderr, "malloc %ld failed\n", l_size);
        (void)fclose(f);
        return NULL;
    }
    if ((size_t)l_size != fread(pu8_buf, 1u, (size_t)l_size, f))
    {
        (void)fprintf(stderr, "short read on '%s'\n", str_path);
        free(pu8_buf);
        (void)fclose(f);
        return NULL;
    }

    (void)fclose(f);
    *p_size = (size_t)l_size;
    return pu8_buf;
}

int main(int argc, char **argv)
{
    const char *str_model = NULL;
    const char *str_dump  = NULL;
    const char *str_input = NULL;   /**< 真实输入 raw（NHWC uint8）*/
    int32_t     s32_iters = 100;
    int32_t     s32_warm  = 10;
    uint8_t    *pu8_model = NULL;
    size_t      st_model_size = 0u;
    rknn_context ctx = 0;
    int32_t     s32_ret;
    rknn_input_output_num  st_io_num;
    rknn_tensor_attr       st_in_attr;
    rknn_tensor_attr      *past_out_attr = NULL;
    /* ★ 不能用 rknn_tensor_attr 当版本容器：它的 sizeof 比
     *   rknn_sdk_version 小，rknn_query 会报
     *   "info_len(376) < sizeof(rknn_sdk_version)(512)"。*/
    rknn_sdk_version       st_ver;
    uint32_t   u32_in_elems;
    uint8_t   *pu8_in = NULL;
    rknn_output *past_out = NULL;
    uint64_t   u64_run_us = 0u;
    uint64_t   u64_all_us = 0u;
    uint64_t   u64_min_us = UINT64_MAX;
    uint64_t   u64_max_us = 0u;
    int32_t    i;
    uint32_t   k;

    /* ---------------- 参数 ---------------- */
    for (i = 1; i < argc; i++)
    {
        if ((0 == strcmp(argv[i], "--iters")) && (i + 1 < argc))
        {
            s32_iters = atoi(argv[++i]);
            if (s32_iters <= 0) { s32_iters = 1; }
        }
        else if ((0 == strcmp(argv[i], "--warm")) && (i + 1 < argc))
        {
            s32_warm = atoi(argv[++i]);
            if (s32_warm < 0) { s32_warm = 0; }
        }
        else if ((0 == strcmp(argv[i], "--dump")) && (i + 1 < argc))
        {
            str_dump = argv[++i];
        }
        else if ((0 == strcmp(argv[i], "--input")) && (i + 1 < argc))
        {
            str_input = argv[++i];
        }
        else if ('-' != argv[i][0])
        {
            str_model = argv[i];
        }
        else
        {
            (void)fprintf(stderr, "unknown arg '%s'\n", argv[i]);
            return 2;
        }
    }
    if (NULL == str_model)
    {
        (void)fprintf(stderr,
            "usage: %s <model.rknn> [--iters N] [--warm N] "
            "[--dump out.bin] [--input raw.bin]\n",
            argv[0]);
        return 2;
    }

    pu8_model = read_file(str_model, &st_model_size);
    if (NULL == pu8_model)
    {
        return 3;
    }

    /* ---------------- 初始化 ----------------
     * flag=0：常规模式，由 RKNN 自己挑选 NPU 核心。
     * ★ RV1126B 只有一颗 NPU，没有 RK3588 那种多核调度问题。 */
    s32_ret = rknn_init(&ctx, pu8_model, (uint32_t)st_model_size, 0, NULL);
    if (s32_ret < 0)
    {
        print_err("rknn_init", s32_ret);
        free(pu8_model);
        return 4;
    }
    free(pu8_model);
    pu8_model = NULL;

    /* ---------------- 版本 ---------------- */
    (void)memset(&st_ver, 0, sizeof(st_ver));
    s32_ret = rknn_query(ctx, RKNN_QUERY_SDK_VERSION, &st_ver,
                         sizeof(st_ver));
    if (s32_ret >= 0)
    {
        (void)fprintf(stderr, "api version: %s\ndriver     : %s\n",
                      st_ver.api_version, st_ver.drv_version);
    }

    /* ---------------- 输入输出属性 ---------------- */
    (void)memset(&st_io_num, 0, sizeof(st_io_num));
    s32_ret = rknn_query(ctx, RKNN_QUERY_IN_OUT_NUM, &st_io_num,
                         sizeof(st_io_num));
    if (s32_ret < 0)
    {
        print_err("query in/out num", s32_ret);
        rknn_destroy(ctx);
        return 5;
    }

    (void)fprintf(stderr, "in=%u out=%u\n",
                  st_io_num.n_input, st_io_num.n_output);

    (void)memset(&st_in_attr, 0, sizeof(st_in_attr));
    st_in_attr.index = 0u;
    s32_ret = rknn_query(ctx, RKNN_QUERY_INPUT_ATTR, &st_in_attr,
                         sizeof(st_in_attr));
    if (s32_ret < 0)
    {
        print_err("query input attr", s32_ret);
        rknn_destroy(ctx);
        return 5;
    }

    (void)fprintf(stderr, "input  '%s': ", st_in_attr.name);
    for (k = 0u; k < st_in_attr.n_dims; k++)
    {
        (void)fprintf(stderr, "%s%u", (0u == k) ? "" : "x", st_in_attr.dims[k]);
    }
    (void)fprintf(stderr, "  fmt=%d type=%d qnt=%d zp=%d scale=%f\n",
                  (int32_t)st_in_attr.fmt, (int32_t)st_in_attr.type,
                  (int32_t)st_in_attr.qnt_type, (int32_t)st_in_attr.zp,
                  (double)st_in_attr.scale);

    past_out_attr = (rknn_tensor_attr *)calloc(st_io_num.n_output,
                                               sizeof(rknn_tensor_attr));
    past_out   = (rknn_output *)calloc(st_io_num.n_output, sizeof(rknn_output));
    if ((NULL == past_out_attr) || (NULL == past_out))
    {
        (void)fprintf(stderr, "calloc failed\n");
        rknn_destroy(ctx);
        free(past_out_attr);
        free(past_out);
        return 6;
    }

    for (k = 0u; k < st_io_num.n_output; k++)
    {
        past_out_attr[k].index = k;
        s32_ret = rknn_query(ctx, RKNN_QUERY_OUTPUT_ATTR, &past_out_attr[k],
                             sizeof(rknn_tensor_attr));
        if (s32_ret < 0)
        {
            print_err("query output attr", s32_ret);
            rknn_destroy(ctx);
            free(past_out_attr);
            free(past_out);
            return 5;
        }
        (void)fprintf(stderr, "output[%u] '%s': ", k, past_out_attr[k].name);
        for (i = 0; (uint32_t)i < past_out_attr[k].n_dims; i++)
        {
            (void)fprintf(stderr, "%s%u", (0 == i) ? "" : "x",
                          past_out_attr[k].dims[i]);
        }
        /* ★ 把量化参数打出来。排查"输出全是 0"这类问题时，
         *   zp/scale 是关键证据：
         *   scale 过大 → 小的激活值全部压到 0（量化死区）；
         *   scale 过小 → 大的激活值饱和（截断）。
         *   没有这两行，只能看到"结果不对"，看不出为什么。*/
        (void)fprintf(stderr,
                      "  size=%u type=%d qnt=%d zp=%d scale=%.6f\n",
                      past_out_attr[k].size, (int32_t)past_out_attr[k].type,
                      (int32_t)past_out_attr[k].qnt_type,
                      (int32_t)past_out_attr[k].zp,
                      (double)past_out_attr[k].scale);
    }

    /* ---------------- 合成输入 ----------------
     * 用 UINT8 + NHWC（图像最常见的表示）。pass_through=0 让 RKNN
     * 内部做 uint8→int8 的量化，这也正是接入真实帧时的路径，
     * 因此测出来的时间包含量化开销 —— 那部分本来就要付。
     *
     * ★ 输入内容不重要：NPU 的执行时间与像素值无关（没有动态跳转），
     *   所以合成图足以测出耗时。做精度评估才需要真实图。 */
    u32_in_elems = 1u;
    for (k = 0u; k < st_in_attr.n_dims; k++)
    {
        u32_in_elems *= st_in_attr.dims[k];
    }
    pu8_in = (uint8_t *)malloc(u32_in_elems);
    if (NULL == pu8_in)
    {
        (void)fprintf(stderr, "malloc input %u failed\n", u32_in_elems);
        rknn_destroy(ctx);
        free(past_out_attr);
        free(past_out);
        return 6;
    }
    /* ---- 输入内容 ----
     * 有两件事要分开看待：
     *   ① 测【速度】：输入内容无关（NPU 无动态跳转），合成图即可
     *   ② 测【精度】：必须用真实图，否则比对的是噪声
     * 给了 --input 就读真实数据，否则退回合成图。 */
    if (NULL != str_input)
    {
        FILE  *f = fopen(str_input, "rb");
        size_t got;

        if (NULL == f)
        {
            (void)fprintf(stderr, "open '%s' failed: %s\n", str_input,
                          strerror(errno));
            rknn_destroy(ctx);
            free(past_out_attr);
            free(past_out);
            return 6;
        }
        got = fread(pu8_in, 1u, u32_in_elems, f);
        (void)fclose(f);
        if (got != u32_in_elems)
        {
            (void)fprintf(stderr, "input size mismatch: got %zu, expect %u\n",
                          got, u32_in_elems);
            rknn_destroy(ctx);
            free(past_out_attr);
            free(past_out);
            free(pu8_in);
            return 6;
        }
        (void)fprintf(stderr, "input: %s (%u bytes, real data)\n",
                      str_input, u32_in_elems);
    }
    else
    {
    /* 灰底 + 一个亮块，形似"画面里有个目标"，便于人眼核对输出非全零 */
    {
        uint32_t u32_w = (st_in_attr.n_dims >= 2)
                       ? st_in_attr.dims[st_in_attr.n_dims - 2] : 0u;
        uint32_t u32_h = (st_in_attr.n_dims >= 1)
                       ? st_in_attr.dims[st_in_attr.n_dims - 1] : 0u;
        uint32_t x, y;

        (void)memset(pu8_in, 114, u32_in_elems);

        for (y = u32_h / 4u; (y < u32_h * 3u / 4u) && (u32_h > 0u); y++)
        {
            for (x = u32_w / 4u; (x < u32_w * 3u / 4u) && (u32_w > 0u); x++)
            {
                pu8_in[(y * u32_w + x) * 3u + 0u] = 200u;
                pu8_in[(y * u32_w + x) * 3u + 1u] = 60u;
                pu8_in[(y * u32_w + x) * 3u + 2u] = 60u;
            }
        }
    }
    }

    /* ---------------- 预热 ----------------
     * ★ 必须预热：首次推理要建 NPU 内部缓冲、加载权重到片上，
     *   耗时是稳态的好几倍。不预热测出来的数字没有任何参考价值。 */
    for (i = 0; i < s32_warm; i++)
    {
        rknn_input st_in;

        (void)memset(&st_in, 0, sizeof(st_in));
        st_in.index        = 0u;
        st_in.buf          = pu8_in;
        st_in.size         = u32_in_elems;
        st_in.pass_through = 0u;
        st_in.type         = RKNN_TENSOR_UINT8;
        st_in.fmt          = RKNN_TENSOR_NHWC;

        if (0 != rknn_inputs_set(ctx, 1u, &st_in)) { break; }
        if (0 != rknn_run(ctx, NULL))              { break; }

        for (k = 0u; k < st_io_num.n_output; k++)
        {
            past_out[k].want_float = 0u;
            past_out[k].index      = k;
        }
        if (0 != rknn_outputs_get(ctx, st_io_num.n_output, past_out, NULL))
        {
            break;
        }
        (void)rknn_outputs_release(ctx, st_io_num.n_output, past_out);
    }

    /* ---------------- 计时 ----------------
     * 分别统计：
     *   run  : 只有 rknn_run —— 纯 NPU 计算时间
     *   all  : inputs_set + run + outputs_get —— 一次完整推理的真实代价
     * 两者的差值就是输入量化 + 输出取回 + 同步开销。 */
    for (i = 0; i < s32_iters; i++)
    {
        rknn_input st_in;
        uint64_t   u64_t0;
        uint64_t   u64_t1;
        uint64_t   u64_t2;
        uint64_t   u64_t3;

        (void)memset(&st_in, 0, sizeof(st_in));
        st_in.index        = 0u;
        st_in.buf          = pu8_in;
        st_in.size         = u32_in_elems;
        st_in.pass_through = 0u;
        st_in.type         = RKNN_TENSOR_UINT8;
        st_in.fmt          = RKNN_TENSOR_NHWC;

        u64_t0 = now_us();
        s32_ret = rknn_inputs_set(ctx, 1u, &st_in);
        u64_t1 = now_us();
        if (0 != s32_ret) { print_err("inputs_set", s32_ret); break; }

        s32_ret = rknn_run(ctx, NULL);
        u64_t2 = now_us();
        if (0 != s32_ret) { print_err("run", s32_ret); break; }

        for (k = 0u; k < st_io_num.n_output; k++)
        {
            past_out[k].want_float = 0u;    /* 只要 int8，省去反量化 */
            past_out[k].index      = k;
        }
        s32_ret = rknn_outputs_get(ctx, st_io_num.n_output, past_out, NULL);
        u64_t3 = now_us();
        if (0 != s32_ret) { print_err("outputs_get", s32_ret); break; }

        {
            uint64_t u64_run = u64_t2 - u64_t1;

            u64_run_us += u64_run;
            u64_all_us += (u64_t3 - u64_t0);
            if (u64_run < u64_min_us) { u64_min_us = u64_run; }
            if (u64_run > u64_max_us) { u64_max_us = u64_run; }
        }

        (void)rknn_outputs_release(ctx, st_io_num.n_output, past_out);
    }

    if (0 == u64_run_us)
    {
        (void)fprintf(stderr, "no successful iteration\n");
        rknn_destroy(ctx);
        free(past_out_attr);
        free(past_out);
        free(pu8_in);
        return 7;
    }

    /* ---------------- 报告 ---------------- */
    {
        double d_run = (double)u64_run_us / 1000.0 / (double)s32_iters;
        double d_all = (double)u64_all_us / 1000.0 / (double)s32_iters;

        (void)fprintf(stderr,
            "\niters=%d warm=%d\n"
            "npu_run : %8.3f ms  (min %.3f  max %.3f)\n"
            "full    : %8.3f ms  (io overhead %.3f ms)\n"
            "fps     : %8.1f\n",
            s32_iters, s32_warm,
            d_run, (double)u64_min_us / 1000.0, (double)u64_max_us / 1000.0,
            d_all, d_all - d_run,
            (d_all > 0.0) ? (1000.0 / d_all) : 0.0);

        /* 输入尺寸解析要区分 NHWC / NCHW。
         * fmt=1 是 RKNN_TENSOR_NHWC（图像常常是这个），此时
         * dims 是 [N,H,W,C]；NCHW 则是 [N,C,H,W]。
         * ★ 曾经不看 fmt 直接取最后两维，对 NHWC 会得到 (640, 3)，
         *   把通道数当成高度，报出来的 in_h 是错的。*/
        {
            uint32_t u32_h = 0u;
            uint32_t u32_w = 0u;
            uint32_t u32_c = 0u;

            if (RKNN_TENSOR_NHWC == st_in_attr.fmt)
            {
                u32_h = st_in_attr.dims[1];
                u32_w = st_in_attr.dims[2];
                u32_c = st_in_attr.dims[3];
            }
            else
            {
                u32_c = st_in_attr.dims[1];
                u32_h = st_in_attr.dims[2];
                u32_w = st_in_attr.dims[3];
            }

            /* CSV 到 stdout，便于脚本聚合多个模型 */
            (void)printf("model,%s\n", str_model);
            (void)printf("in_w,%u\n", u32_w);
            (void)printf("in_h,%u\n", u32_h);
            (void)printf("in_c,%u\n", u32_c);
            (void)printf("run_ms,%.3f\n", d_run);
            (void)printf("full_ms,%.3f\n", d_all);
            (void)printf("fps,%.1f\n",
                         (d_all > 0.0) ? (1000.0 / d_all) : 0.0);
        }
    }

    /* ---------------- 可选：落盘输出张量 ----------------
     * 用于和 ONNX Runtime 的结果逐元素比对，验证量化后精度。
     * 这里只落 int8 原始数据，反量化由比对脚本做。 */
    if (NULL != str_dump)
    {
        FILE *f = fopen(str_dump, "wb");

        if (NULL == f)
        {
            (void)fprintf(stderr, "open '%s' failed: %s\n", str_dump,
                          strerror(errno));
        }
        else
        {
            /* ★ 必须【一次性】取回全部输出。
             *   曾经写成 for(k) { rknn_outputs_get(ctx, 1u, &o); ... }
             *   想按索引单独取，结果只拿到 output[0]，第二个输出
             *   的 size 是 0 —— rknn_outputs_get 的语义是"取这一轮
             *   推理的所有输出"，把 n_outputs 传 1 只会给第一个，
             *   而且 release 之后同轮的其余输出就拿不到了。 */
            rknn_output *past_all;
            uint32_t     u32_ok;
            int32_t      b_all_ok = 1;

            past_all = (rknn_output *)calloc(st_io_num.n_output,
                                             sizeof(rknn_output));
            if (NULL == past_all)
            {
                (void)fprintf(stderr, "calloc dump outputs failed\n");
            }
            else
            {
                for (u32_ok = 0u; u32_ok < st_io_num.n_output; u32_ok++)
                {
                    past_all[u32_ok].want_float = 1u;   /* 转 float */
                    past_all[u32_ok].index      = u32_ok;
                }

                if (0 != rknn_outputs_get(ctx, st_io_num.n_output,
                                          past_all, NULL))
                {
                    (void)fprintf(stderr, "outputs_get for dump failed\n");
                    b_all_ok = 0;
                }
                else
                {
                    for (u32_ok = 0u; u32_ok < st_io_num.n_output; u32_ok++)
                    {
                        (void)fwrite(past_all[u32_ok].buf, 1u,
                                     past_all[u32_ok].size, f);
                        (void)fprintf(stderr,
                                      "dumped output[%u] '%s' %u bytes\n",
                                      u32_ok, past_out_attr[u32_ok].name,
                                      past_all[u32_ok].size);
                    }
                    (void)rknn_outputs_release(ctx, st_io_num.n_output,
                                               past_all);
                }
                free(past_all);
            }

            (void)fclose(f);
            if (0 == b_all_ok)
            {
                (void)fprintf(stderr, "dump incomplete\n");
            }
        }
    }

    rknn_destroy(ctx);
    free(past_out_attr);
    free(past_out);
    free(pu8_in);

    return 0;
}
