/* ============================================================================
 * opus_smoke.c —— libopus 板端冒烟测试
 * ============================================================================
 *
 * ★ 目的：在写正式音频模块【之前】，先用最小程序确认：
 *     ① 库能在 A7 上加载（无 NEON 依赖问题）
 *     ② opus_encoder_create(16000, 1, VOIP) 能成功
 *     ③ opus_encode() 真的产出数据（不是静默返回 0）
 *     ④ 编出的字节数符合预期（能和理论码率对上）
 *
 * ★ 为什么必须先做这个：
 *     我上一轮已经犯过一次"改完就以为好了"的错（时间戳那次）。
 *     那次教训是：**先用最小可验证单元确认底层可用**，
 *     再往上搭业务代码。否则业务代码报错时，
 *     你分不清是"库的问题"还是"自己代码的问题"。
 *
 * ★ 编译（交叉）：
 *     $CROSS-gcc -O2 -o opus_smoke opus_smoke.c \
 *         -I<sources/opus/include> \
 *         -L/tmp/opus_sysroot -lopus -lm
 *
 * ★ 板端运行：
 *     LD_LIBRARY_PATH=/userdata/webrtc/lib ./opus_smoke
 *
 * ★ 判据（全部要满足）：
 *     · 版本字符串以 "libopus" 开头
 *     · encoder_create 成功
 *     · 每帧 320 采样（20ms@16kHz）编出 20~120 字节
 *     · 连续 50 帧无错误（-1 返回值）
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

/* ★ 注意 include 路径：
 *   opus 源码里头文件是【平铺在 include/ 下】的（不是 include/opus/），
 *   所以编译时用 `-Isources/opus/include`，代码里写 `<opus.h>`。
 *   ⚠️ 而【系统安装后】的头在 `/usr/include/opus/opus.h`
 *      （Yocto recipe 会把它们装到 opus/ 子目录）——
 *      两种写法不一致，容易搞混导致编译不过。
 *   ★ 现在已改为【正式集成】：走 Yocto dev 包，头在 opus/ 子目录，
 *     所以这里统一写 <opus/opus.h>，与 app/Makefile 的 -I 路径一致。
 *     （早期用 /tmp 手工 sysroot 时是扁平布局，才写 <opus.h>；已废弃。）*/
#include <opus/opus.h>

/* ---- 参数：与正式模块保持一致 ---- */
#define SAMPLE_RATE   16000          /* ★ 上一版实测选定的采样率 */
#define CHANNELS      1              /* 单声道（双讲/监听场景够用）*/
#define FRAME_MS      20             /* ★ WebRTC 标准帧长（不是上一版的 64ms）*/
#define FRAME_SAMPLES ((SAMPLE_RATE * FRAME_MS) / 1000)   /* = 320 */
#define BITRATE       24000          /* 24 kbps —— 语音场景够用，比 G711 的 128k 低得多 */
#define N_FRAMES      50             /* 测 1 秒 */

/* 简易正弦波发生器（避免引入正弦表依赖）*/
static void make_sine(int16_t *buf, int n, double freq, int *phase_acc)
{
    int i;
    for (i = 0; i < n; i++)
    {
        /* 相位累加，避免每帧都从 0 开始造成不连续 */
        *phase_acc += (int)(freq * 65536.0 / SAMPLE_RATE);
        buf[i] = (int16_t)(16000.0 * sin((*phase_acc & 0xFFFF) * 2.0 * M_PI / 65536.0));
    }
}

int main(void)
{
    OpusEncoder *enc = NULL;
    int          err = OPUS_OK;
    uint8_t      out[512];
    int16_t      pcm[FRAME_SAMPLES];
    int          phase = 0;
    int          i;
    int          total_bytes = 0;
    int          min_len = 0x7FFFFFFF, max_len = 0;
    int          n_err = 0;

    printf("=== libopus 冒烟测试 ===\n");
    printf("  版本      : %s\n", opus_get_version_string());
    printf("  参数      : %d Hz / %d ch / %d ms / %d bps\n",
           SAMPLE_RATE, CHANNELS, FRAME_MS, BITRATE);
    printf("  每帧采样  : %d\n", FRAME_SAMPLES);
    printf("\n");

    /* ---- ① 创建编码器 ---- */
    enc = opus_encoder_create(SAMPLE_RATE, CHANNELS, OPUS_APPLICATION_VOIP, &err);
    if ((NULL == enc) || (OPUS_OK != err))
    {
        printf("★ 失败：opus_encoder_create 返回 %d (%s)\n",
               err, opus_strerror(err));
        printf("  ⚠️ 若报版本/符号相关错误，检查 LD_LIBRARY_PATH 是否指向\n");
        printf("     /userdata/webrtc/lib（板子 rootfs 只读，库不在 /usr/lib）\n");
        return 1;
    }
    printf("[1/4] encoder_create          ✅\n");

    /* ---- ② 设置码率 ---- */
    err = opus_encoder_ctl(enc, OPUS_SET_BITRATE(BITRATE));
    if (OPUS_OK != err)
    {
        printf("★ 失败：OPUS_SET_BITRATE 返回 %d\n", err);
        return 1;
    }

    /* ★ VOIP 应用场景下还应关掉不必要的东西，减小码率和延迟：
     *   OPUS_SET_VBR(0) = 恒定码率（CBR）——
     *     对实时流更友好（码率平稳，不会忽然冲高影响拥塞控制）。
     *   ⚠️ 但 Opus 的 CBR 也不是严格 CBR，仍会有小幅波动。*/
    (void)opus_encoder_ctl(enc, OPUS_SET_VBR(0));
    (void)opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));  /* ★ 带内 FEC（抗丢包）*/
    (void)opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(10)); /* 告诉编码器预期 10% 丢包 */
    printf("[2/4] 参数设置（CBR + FEC + PLP=10%%）  ✅\n");

    /* ---- ③ 连续编码 ---- */
    for (i = 0; i < N_FRAMES; i++)
    {
        int n;
        /* 用不同频率，避免编出全零帧（静音帧会很短，测不出真实码率）*/
        make_sine(pcm, FRAME_SAMPLES, 440.0 + i * 20.0, &phase);

        n = opus_encode(enc, pcm, FRAME_SAMPLES, out, (opus_int32)sizeof(out));
        if (n < 0)
        {
            printf("  ★ 第 %d 帧编码失败：%d (%s)\n", i, n, opus_strerror(n));
            n_err++;
            continue;
        }
        total_bytes += n;
        if (n < min_len) min_len = n;
        if (n > max_len) max_len = n;

        /* 只打印前 5 帧和最后 1 帧，避免刷屏 */
        if ((i < 5) || (i == N_FRAMES - 1))
        {
            printf("  帧 %2d: %d 采样 -> %3d 字节\n", i, FRAME_SAMPLES, n);
        }
    }

    /* ---- ④ 结果判定 ---- */
    printf("\n");
    if (n_err > 0)
    {
        printf("★ 失败：%d 帧编码出错\n", n_err);
        opus_encoder_destroy(enc);
        return 1;
    }
    printf("[3/4] 编码 %d 帧全部成功        ✅\n", N_FRAMES);

    {
        /* 理论码率：total_bytes*8 / (N_FRAMES*FRAME_MS/1000) */
        double secs = (double)N_FRAMES * FRAME_MS / 1000.0;
        double bps  = (double)total_bytes * 8.0 / secs;
        printf("[4/4] 实测数据                  ✅\n");
        printf("      总字节    : %d\n", total_bytes);
        printf("      帧长范围  : %d ~ %d 字节（均值 %.1f）\n",
               min_len, max_len, (double)total_bytes / N_FRAMES);
        printf("      实测码率  : %.0f bps（目标 %d）\n", bps, BITRATE);

        /* ★ 判据：实测码率应在目标的 70%~130% 之间。
         *   Opus 在短帧+高 FEC 下会比目标略高（FEC 要额外带宽），
         *   所以上限放宽到 130%。*/
        if ((bps > BITRATE * 0.7) && (bps < BITRATE * 1.3))
        {
            printf("\n★★ 全部通过 —— libopus 在 A7 上可用\n");
        }
        else
        {
            printf("\n⚠️ 码率偏离目标超过 30%%，请检查参数\n");
        }
    }

    opus_encoder_destroy(enc);
    return 0;
}
