/**
 * @file    alsa_duplex_probe.c
 * @brief   全双工冲突诊断 —— 「开了播放，采集就停摆」到底是不是设备/采样率冲突？
 *
 * ============================ 为什么需要它 ============================
 *
 * **现象**（iPhone 实测）：
 *   · 板子扬声器没声音（但日志显示 PCM 已解出并送进 alsasink）
 *   · iPhone 也听不到板子的声音
 *   · 板子日志：`cam_audio` 线程停在 `wchan=__snd_pcm_lib_xfer`
 *   · `/proc/asound/card0/pcm0c/sub0/status` → `delay: 0`、`hw_ptr == appl_ptr`
 *     ⇒ **采集硬件指针不动了**
 *
 * **对照实验已确认因果**：
 *   | 条件 | 采集 |
 *   |---|---|
 *   | 不带 `--webrtc-speaker` | `delay: 160`，稳定产出 50 帧/秒 ✅ |
 *   | 带 `--webrtc-speaker`     | `delay: 0`，**完全停摆** ❌ |
 *   ⇒ `alsasink` 一开，采集就死。
 *
 * **但"为什么"还没确定**，候选假设：
 *   ① **采样率冲突** —— 采集 16kHz，而 alsasink 经 `default` 协商到 48kHz。
 *      ES8389 的 ADC/DAC 共享时钟域时，两个方向必须同采样率。
 *   ② **设备独占** —— `default` 解析到 `hw:0,0`，播放独占整张卡。
 *   ③ **plug/dmix 层副作用** —— `default` 经过 plug 转换，改变了底层参数。
 *
 * ============================ 本工具怎么区分 ============================
 *
 * 完全复刻 media_main 的采集配置（16kHz/2ch/S16LE/period 320/buffer 1280），
 * 然后**在播放运行的同时**持续读采集，统计读到的帧数：
 *
 *   阶段 A：只读采集 2 秒        → **基线**（无播放干扰）
 *   阶段 B：播放运行 + 读采集 3 秒 → **关键判据**
 *
 * 判据：
 *   · B ≈ A  ⇒ 该播放配置**无害**（这就是修复方向）
 *   · B ≈ 0  ⇒ **冲突复现**（该配置就是元凶）
 *
 * 用法（板子上）：
 *     ./alsa_duplex_probe <播放设备> <采样率> [顺序]
 *       <播放设备>  default（= alsasink 的默认）或 hw:0,0
 *       <采样率>    0 = 不指定、让 ALSA 自己协商；或 16000 / 48000
 *       [顺序]      cap-first（默认，采集先开）| pb-first（播放先开）
 *
 *     例：
 *       ./alsa_duplex_probe default 0                # 复现 alsasink 的行为
 *       ./alsa_duplex_probe default 16000            # default + 钉死 16kHz
 *       ./alsa_duplex_probe hw:0,0  16000            # 直连硬件 + 16kHz
 *       ./alsa_duplex_probe default 16000 pb-first   # ★ 播放先开（找 workaround）
 *
 * ★★ 为什么要测【顺序】：
 *   media_main 的采集是**常驻**的（从上电就开始录），播放是**后加的**。
 *   若“先采集后播放”必死、而“先播放后采集”能活，
 *   那就说明只是**启动顺序**问题 ⇒ 在应用层先起一个静音播放占位即可绕开，
 *   不需要改内核。反之则必须在驱动/设备树层面解决。
 *
 * ⚠️ 本工具**不设置任何 mixer** —— 复用 media_main 已写入的 codec 寄存器状态。
 *    目的就是"除了播放路径，其它条件与 media_main 完全一致"。
 *
 * ★ 非阻塞模式是必须的：采集停摆时 `snd_pcm_readi` 会**永久阻塞**，
 *   阻塞住就永远走不到 deadline 判断，统计会变成"卡死"而不是"读到 0 帧"。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>

#include <alsa/asoundlib.h>

/* ---- 采集参数：与 media_main（audio_capture.c）保持一致，否则复现不了 ---- */
#define CAP_DEVICE   "hw:0"
#define CAP_RATE     16000u
#define CAP_CHANNELS 2u
#define CAP_PERIOD   320u
#define CAP_BUFFER   1280u

/* ---- 阶段时长 ---- */
#define PHASE_A_MS   2000
#define PHASE_B_MS   3000

/* ---- 测试模式 ---- */
#define MODE_CAP_FIRST 0    /**< 采集先开（media_main 的当前顺序）*/
#define MODE_PB_FIRST  1    /**< 播放先开（寻找 workaround）*/
#define MODE_PB_TOUCH  2    /**< ★ 开播放→关掉→开采集→再开播放
                             *     （模拟 media_main 【改造后】的真实流程）*/
#define MODE_DUAL_PB   3    /**< ★★ 双播放共存：播放 A 常驻 + 采集 + 播放 B
                             *     （模拟 media_main 需要的最小改造：
                             *      "常驻静音播放占位" + "alsasink"）*/

static int64_t now_ms(void)
{
    struct timespec ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);

    return ((int64_t)ts.tv_sec * 1000) + ((int64_t)ts.tv_nsec / 1000000);
}

/* ============================ 采集 ============================ */

static snd_pcm_t *cap_open(void)
{
    snd_pcm_t           *pcm = NULL;
    snd_pcm_hw_params_t *hw;
    unsigned int         rate = CAP_RATE;
    snd_pcm_uframes_t    period = CAP_PERIOD;
    snd_pcm_uframes_t    buffer = CAP_BUFFER;
    int                  dir = 0;
    int                  ret;

    /* ★ 非阻塞：见文件头说明 —— 停摆时必须能返回 -EAGAIN 而不是挂住 */
    ret = snd_pcm_open(&pcm, CAP_DEVICE, SND_PCM_STREAM_CAPTURE,
                       SND_PCM_NONBLOCK);
    if (ret < 0)
    {
        printf("  ✗ 采集打开失败(%s): %s\n", CAP_DEVICE, snd_strerror(ret));
        return NULL;
    }

    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(pcm, hw);
    snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(pcm, hw, CAP_CHANNELS);
    (void)snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, &dir);
    (void)snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, &dir);
    (void)snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer);

    ret = snd_pcm_hw_params(pcm, hw);
    if (ret < 0)
    {
        printf("  ✗ 采集 hw_params 失败: %s\n", snd_strerror(ret));
        snd_pcm_close(pcm);
        return NULL;
    }

    printf("  采集已配置: %.0fHz %uch period=%lu buffer=%lu\n",
           (double)rate, (unsigned)snd_pcm_hw_params_get_channels(hw, NULL),
           (unsigned long)period, (unsigned long)buffer);

    (void)snd_pcm_prepare(pcm);
    (void)snd_pcm_start(pcm);

    return pcm;
}

/**
 * @brief   在 ms 毫秒内持续读采集，返回读到的总帧数
 * @return  帧数；-1 表示采集句柄已不可用
 * @note    用非阻塞 + 1ms 轮询 —— 停摆时会稳定返回 0 帧（而不是卡死）
 */
static long cap_drain(snd_pcm_t *pcm, int ms)
{
    static int16_t buf[CAP_PERIOD * CAP_CHANNELS];
    int64_t        deadline = now_ms() + ms;
    long           total    = 0;
    long           periods  = 0;

    while (now_ms() < deadline)
    {
        int ret = snd_pcm_readi(pcm, buf, CAP_PERIOD);

        if (ret > 0)
        {
            total += ret;
            periods++;
        }
        else if ((-EAGAIN == ret) || (-EPIPE == ret) || (-ESTRPIPE == ret))
        {
            /* ★ 采集停摆时 hw_ptr 不动 → 永远 -EAGAIN，这是**预期路径**。
             *   -EPIPE（xrun）后必须 prepare+start，否则设备卡死状态不恢复。*/
            if (-EAGAIN != ret)
            {
                (void)snd_pcm_prepare(pcm);
                (void)snd_pcm_start(pcm);
            }
            (void)usleep(1000);
        }
        else
        {
            printf("  ✗ 采集读失败: %s\n", snd_strerror(ret));
            return -1;
        }
    }

    printf("      读成功 %ld 次（每次 %u 帧）\n", periods, CAP_PERIOD);

    return total;
}

/* ============================ 播放 ============================ */

static snd_pcm_t *pb_open(const char *dev, unsigned int want_rate,
                          unsigned int *p_out_ch,
                          snd_pcm_uframes_t *p_out_period)
{
    snd_pcm_t           *pcm = NULL;
    snd_pcm_hw_params_t *hw;
    unsigned int         rate = want_rate;
    snd_pcm_uframes_t    period = 0;
    unsigned int         channels = 0;
    snd_pcm_format_t     format;
    int                  dir = 0;
    int                  ret;

    ret = snd_pcm_open(&pcm, dev, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
    if (ret < 0)
    {
        printf("  ✗ 播放打开失败(%s): %s\n", dev, snd_strerror(ret));
        return NULL;
    }

    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(pcm, hw);
    snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE);

    if (0u != want_rate)
    {
        (void)snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, &dir);
    }
    else
    {
        /* ★ 不指定采样率 = 复现 alsasink 的行为：
         *   GStreamer 的 alsasink 也是走"让 ALSA 在支持集里挑"。
         *   ⚠️ set_rate_near 要的是【可写变量地址】，不能传宏（CAP_RATE）。*/
        rate = CAP_RATE;
        (void)snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, &dir);
    }

    ret = snd_pcm_hw_params(pcm, hw);
    if (ret < 0)
    {
        printf("  ✗ 播放 hw_params 失败(%s): %s\n", dev, snd_strerror(ret));
        snd_pcm_close(pcm);
        return NULL;
    }

    /* ---- ★★ 读回【实际协商到】的参数 ---- */
    (void)snd_pcm_hw_params_get_rate(hw, &rate, NULL);
    (void)snd_pcm_hw_params_get_channels(hw, &channels);
    (void)snd_pcm_hw_params_get_format(hw, &format);
    (void)snd_pcm_hw_params_get_period_size(hw, &period, NULL);

    printf("  播放实际协商: %.0fHz %uch %s period=%lu\n",
           (double)rate, channels, snd_pcm_format_name(format),
           (unsigned long)period);

    /* ★ 把实际值传回调用方 —— **不能硬编码 2ch/320 帧**：
     *   `default` 经 plug 层后声道数可能是 2，而 period 可能完全不同。
     *   用错值会导致写播放时帧数不匹配（写太多/太少），污染实验。*/
    if (NULL != p_out_ch)     { *p_out_ch = channels; }
    if (NULL != p_out_period) { *p_out_period = period; }

    (void)snd_pcm_prepare(pcm);

    return pcm;
}

/** 写一帧静音（pcm 为非阻塞，失败时返回负值，由调用方忽略）*/
static int pb_write_silence(snd_pcm_t *pcm, snd_pcm_uframes_t frames,
                            unsigned int channels)
{
    static int16_t silence[4096];
    snd_pcm_uframes_t left = frames;

    if ((frames * channels) > (sizeof(silence) / sizeof(silence[0])))
    {
        left = (sizeof(silence) / sizeof(silence[0])) / channels;
    }

    return snd_pcm_writei(pcm, silence, left);
}

/** 启动播放（先把 buffer 灌满静音，否则一 start 就 underrun）*/
static void pb_prime(snd_pcm_t *pcm, snd_pcm_uframes_t period,
                     unsigned int channels)
{
    int i;

    for (i = 0; i < 4; i++)
    {
        (void)pb_write_silence(pcm, period, channels);
    }

    (void)snd_pcm_start(pcm);
}

/* ============================ 双播放共存 ============================ */

/**
 * @brief   播放 A 常驻 + 采集 + 播放 B（同时）+ 持续读采集
 *
 * ★★ 为什么这个模式最关键：
 *   media_main 的架构是「采集常驻」+「会话建立时才建 alsasink」。
 *   而 workaround 需要「**全程保持**一个播放流」才能让 SAI 维持 TX+RX。
 *   ⇒ 实际改造会是：启动时开一个静音播放占位（A）并永不关闭，
 *     会话建立时再开 alsasink（B）。
 *   ⇒ 所以必须验证两件事：
 *      ① 播放 A 占用设备时，B 还能不能打开（subdevices_count=1 是个坎）
 *      ② 两路播放 + 采集 三者同时存在时，采集是否还活着
 */
static void run_dual_pb(const char *dev, unsigned int rate,
                        int32_t b_use_dmix)
{
    snd_pcm_t        *pb_a = NULL;
    snd_pcm_t        *pb_b = NULL;
    snd_pcm_t        *cap  = NULL;
    snd_pcm_uframes_t pa   = CAP_PERIOD;
    snd_pcm_uframes_t pb_p = CAP_PERIOD;
    unsigned int      ca   = 2u;
    unsigned int      cb   = 2u;
    long              frames_before;
    long              frames_after;
    int64_t           t_end;
    int64_t           t_next;
    unsigned long     wrote_a = 0;
    unsigned long     wrote_b = 0;
    static int16_t    buf[CAP_PERIOD * CAP_CHANNELS];

    printf("\n========================================================\n");
    printf("  测试：★双播放共存  设备=%s 采样率=%u  dmix=%s\n", dev,
           (0u == rate) ? 16000u : rate,
           (0 != b_use_dmix) ? "要（plugins）" : "不要（直连 hw）");
    printf("========================================================\n");

    /* ---- ① 播放 A：常驻静音占位 ---- */
    pb_a = pb_open(dev, rate, &ca, &pa);
    if (NULL == pb_a)
    {
        return;
    }
    pb_prime(pb_a, pa, ca);
    printf("      [①] 播放 A 已启动（占位，不关）\n");

    /* ---- ② 开采集 ---- */
    cap = cap_open();
    if (NULL == cap)
    {
        (void)snd_pcm_drop(pb_a);
        snd_pcm_close(pb_a);
        return;
    }

    frames_before = cap_drain(cap, PHASE_A_MS);
    printf("      [②] 采集基线：%ld 帧（%.0f 帧/秒）\n", frames_before,
           (double)frames_before * 1000.0 / (double)PHASE_A_MS);

    /* ---- ③ 播放 B：模拟会话建立时的 alsasink ---- */
    printf("      [③] ★ 尝试打开第二个播放（= alsasink）\n");
    pb_b = pb_open(dev, rate, &cb, &pb_p);
    if (NULL == pb_b)
    {
        printf("      ❌ 第二个播放打不开 —— ALSA 只有 1 个 playback 子设备\n");
        printf("     ⇒ 必须让 alsasink 复用那个占位播放，"
               "或改用自研 ALSA 播放\n");
        snd_pcm_close(cap);
        (void)snd_pcm_drop(pb_a);
        snd_pcm_close(pb_a);
        return;
    }
    pb_prime(pb_b, pb_p, cb);
    printf("      ✅ 第二个播放也打开了（两路共存）\n");

    /* ---- ④ 三路共存，持续读采集 ---- */
    printf("      [④] ★★★ 两路播放 + 采集 三者共存 %d ms\n", PHASE_B_MS);
    frames_after = 0;
    t_end  = now_ms() + PHASE_B_MS;
    t_next = now_ms();

    while (now_ms() < t_end)
    {
        int ret = snd_pcm_readi(cap, buf, CAP_PERIOD);

        if (ret > 0)
        {
            frames_after += ret;
        }
        else if ((-EPIPE == ret) || (-ESTRPIPE == ret))
        {
            (void)snd_pcm_prepare(cap);
            (void)snd_pcm_start(cap);
        }

        if (now_ms() >= t_next)
        {
            ret = pb_write_silence(pb_a, pa, ca);
            if (ret > 0) { wrote_a += (unsigned long)ret; }
            else if ((-EPIPE == ret) || (-ESTRPIPE == ret))
            {
                (void)snd_pcm_prepare(pb_a);
                pb_prime(pb_a, pa, ca);
            }

            ret = pb_write_silence(pb_b, pb_p, cb);
            if (ret > 0) { wrote_b += (unsigned long)ret; }
            else if ((-EPIPE == ret) || (-ESTRPIPE == ret))
            {
                (void)snd_pcm_prepare(pb_b);
                pb_prime(pb_b, pb_p, cb);
            }

            t_next = now_ms() + 10;
        }
        (void)usleep(500);
    }

    printf("      → 采集 %ld 帧（%.0f 帧/秒）A写%lu B写%lu\n",
           frames_after,
           (double)frames_after * 1000.0 / (double)PHASE_B_MS,
           wrote_a, wrote_b);

    (void)snd_pcm_drop(pb_b);
    snd_pcm_close(pb_b);
    snd_pcm_close(cap);
    (void)snd_pcm_drop(pb_a);
    snd_pcm_close(pb_a);

    printf("\n  ── 判决（双播放共存）──\n");
    if (frames_before <= 0)
    {
        printf("  ⚠️ 基线为 0，本次测试无效\n");
    }
    else if (frames_after <= frames_before / 10)
    {
        printf("  ❌ 三路共存时采集仍会死（%.0f 帧/秒）\n",
               (double)frames_after * 1000.0 / (double)PHASE_B_MS);
    }
    else
    {
        printf("  ✅✅✅ 三路共存，采集正常（%.0f 帧/秒）！！\n",
               (double)frames_after * 1000.0 / (double)PHASE_B_MS);
        printf("     ⇒ workaround 成立：常驻静音播放占位 + alsasink 可共存\n");
    }
}


static void run_case(const char *dev, unsigned int rate, int32_t b_mode)
{
    snd_pcm_t *cap = NULL;
    snd_pcm_t *pb  = NULL;
    long       frames_a = 0;
    long       frames_b = 0;
    snd_pcm_uframes_t pb_period = CAP_PERIOD;
    unsigned int      pb_ch     = 2u;
    int64_t            t_end;
    unsigned long      pb_written = 0;
    int32_t            b_pb_first = (MODE_PB_FIRST == b_mode) ? 1 : 0;

    printf("\n========================================================\n");
    printf("  测试：播放设备=%-10s 请求采样率=%u 模式=%s\n", dev,
           (0u == rate) ? 16000u : rate,
           (MODE_PB_FIRST == b_mode) ? "★播放先开" :
           (MODE_PB_TOUCH == b_mode) ? "★碰一下播放再关" : "采集先开");
    printf("========================================================\n");

    /* ================= 模式 2：先碰一下播放，再采集，最后真正开播放 =====
     * ★★ 这个模式直接模拟 media_main【改造后】的流程：
     *     ① 启动时用播放"激活"SAI 的 TX 能力，然后关掉
     *     ② 启动采集（关键：此时采集是否正常？）
     *     ③ 会话建立时真正开播放（= alsasink）
     *        ★★★ 最关键：这时采集还能活吗？
     *   若 ③ 之后采集仍正常 ⇒ workaround 成立（改动极小）*/
    if (MODE_PB_TOUCH == b_mode)
    {
        snd_pcm_uframes_t p2 = CAP_PERIOD;
        unsigned int      c2 = 2u;

        printf("  [①] 先打开播放并写静音（激活 SAI 的 TX 路径）\n");
        pb = pb_open(dev, rate, &c2, &p2);
        if (NULL == pb)
        {
            return;
        }
        pb_prime(pb, p2, c2);
        {
            int64_t t = now_ms() + 300;

            while (now_ms() < t)
            {
                (void)pb_write_silence(pb, p2, c2);
                (void)usleep(5000);
            }
        }
        (void)snd_pcm_drop(pb);
        snd_pcm_close(pb);
        pb = NULL;
        printf("      播放已关闭（SAI 应保持已初始化状态）\n");

        printf("  [②] 现在开采集，测基线 %d ms\n", PHASE_A_MS);
        cap = cap_open();
        if (NULL == cap)
        {
            return;
        }
        frames_a = cap_drain(cap, PHASE_A_MS);
        if (frames_a < 0)
        {
            snd_pcm_close(cap);
            return;
        }
        printf("      → %ld 帧（%.0f 帧/秒）\n", frames_a,
               (double)frames_a * 1000.0 / (double)PHASE_A_MS);

        printf("  [③] ★关键：再次打开播放（= 会话建立时的 alsasink）\n");
        pb = pb_open(dev, rate, &c2, &p2);
        if (NULL == pb)
        {
            printf("      ❌ 第二次打开播放失败 —— 说明设备不能重复打开\n");
            snd_pcm_close(cap);
            return;
        }
        pb_prime(pb, p2, c2);

        {
            snd_pcm_uframes_t chunk = p2;
            int64_t           t_next = now_ms();
            static int16_t    buf[CAP_PERIOD * CAP_CHANNELS];

            printf("  [④] ★★★ 播放再次运行时的采集 %d ms\n", PHASE_B_MS);
            t_end = now_ms() + PHASE_B_MS;
            while (now_ms() < t_end)
            {
                int ret = snd_pcm_readi(cap, buf, CAP_PERIOD);

                if (ret > 0)
                {
                    frames_b += ret;
                }
                else if ((-EPIPE == ret) || (-ESTRPIPE == ret))
                {
                    (void)snd_pcm_prepare(cap);
                    (void)snd_pcm_start(cap);
                }

                if (now_ms() >= t_next)
                {
                    ret = pb_write_silence(pb, chunk, c2);
                    if (ret > 0)
                    {
                        pb_written += (unsigned long)ret;
                    }
                    else if ((-EPIPE == ret) || (-ESTRPIPE == ret))
                    {
                        (void)snd_pcm_prepare(pb);
                        pb_prime(pb, chunk, c2);
                    }
                    t_next = now_ms() + 10;
                }
                (void)usleep(500);
            }
        }

        printf("      → 采集 %ld 帧（%.0f 帧/秒），播放写入 %lu 帧\n",
               frames_b, (double)frames_b * 1000.0 / (double)PHASE_B_MS,
               pb_written);

        snd_pcm_close(cap);
        snd_pcm_close(pb);

        printf("\n  ── 判决（模式：碰一下播放再关）──\n");
        if (frames_b <= frames_a / 10)
        {
            printf("  ❌ 第二次开播放后采集又死了（%.0f 帧/秒）\n",
                   (double)frames_b * 1000.0 / (double)PHASE_B_MS);
            printf("     ⇒ 「碰一下」不够，必须**全程保持**一个播放流占位\n");
        }
        else
        {
            printf("  ✅✅✅ 采集仍然正常（%.0f 帧/秒）！！\n",
                   (double)frames_b * 1000.0 / (double)PHASE_B_MS);
            printf("     ⇒ ★ workaround 成立：启动时只需「碰一下」播放设备，\n");
            printf("        之后 capture + alsasink 可以长期共存\n");
        }

        return;
    }

    if (0 != b_pb_first)
    {
        /* ================= 播放先开 → 再开采集 ================= */
        pb = pb_open(dev, rate, &pb_ch, &pb_period);
        if (NULL == pb)
        {
            return;
        }
        pb_prime(pb, pb_period, pb_ch);
        printf("  播放已启动（先）\n");

        cap = cap_open();
        if (NULL == cap)
        {
            snd_pcm_close(pb);
            return;
        }

        printf("  [A] 播放【已在跑】的情况下读采集 %d ms\n", PHASE_A_MS);
        frames_a = cap_drain(cap, PHASE_A_MS);
        if (frames_a < 0)
        {
            snd_pcm_close(cap);
            snd_pcm_close(pb);
            return;
        }
        printf("      → %ld 帧（%.0f 帧/秒）\n", frames_a,
               (double)frames_a * 1000.0 / (double)PHASE_A_MS);

        /* [B] 保持播放继续跑，再测一段时间 */
        printf("  [B] 保持播放，再读采集 %d ms\n", PHASE_B_MS);
        {
            snd_pcm_uframes_t chunk = pb_period;
            int64_t           t_next = now_ms();
            static int16_t    buf[CAP_PERIOD * CAP_CHANNELS];

            t_end = now_ms() + PHASE_B_MS;
            while (now_ms() < t_end)
            {
                int ret = snd_pcm_readi(cap, buf, CAP_PERIOD);

                if (ret > 0)
                {
                    frames_b += ret;
                }
                else if ((-EPIPE == ret) || (-ESTRPIPE == ret))
                {
                    (void)snd_pcm_prepare(cap);
                    (void)snd_pcm_start(cap);
                }

                if (now_ms() >= t_next)
                {
                    ret = pb_write_silence(pb, chunk, pb_ch);
                    if (ret > 0)
                    {
                        pb_written += (unsigned long)ret;
                    }
                    else if ((-EPIPE == ret) || (-ESTRPIPE == ret))
                    {
                        (void)snd_pcm_prepare(pb);
                        pb_prime(pb, chunk, pb_ch);
                    }
                    t_next = now_ms() + 10;
                }
                (void)usleep(500);
            }
        }
        printf("      → 采集 %ld 帧（%.0f 帧/秒），播放写入 %lu 帧\n",
               frames_b, (double)frames_b * 1000.0 / (double)PHASE_B_MS,
               pb_written);

        snd_pcm_close(cap);
        snd_pcm_close(pb);

        printf("\n  ── 判决（顺序：播放先开）──\n");
        if (frames_b <= frames_a / 10)
        {
            printf("  ❌ 即使播放先开，采集仍然无法工作（%.0f 帧/秒）\n",
                   (double)frames_b * 1000.0 / (double)PHASE_B_MS);
            printf("     ⇒ 不是启动顺序问题，改应用层无用\n");
        }
        else
        {
            printf("  ✅✅ 播放先开时采集可正常工作（%.0f 帧/秒）\n",
                   (double)frames_b * 1000.0 / (double)PHASE_B_MS);
            printf("     ⇒ 是启动顺序问题！应用层先起一个静音播放占位即可\n");
        }

        return;
    }

    /* ================= 采集先开 → 再加播放（原路径）================= */
    cap = cap_open();
    if (NULL == cap)
    {
        return;
    }

    printf("  [A] 基线：只跑采集 %d ms\n", PHASE_A_MS);
    frames_a = cap_drain(cap, PHASE_A_MS);
    if (frames_a < 0)
    {
        snd_pcm_close(cap);
        return;
    }
    printf("      → %ld 帧（%.0f 帧/秒）\n", frames_a,
           (double)frames_a * 1000.0 / (double)PHASE_A_MS);

    /* ---- 阶段 B：播放运行时的采集 ---- */
    pb = pb_open(dev, rate, &pb_ch, &pb_period);
    if (NULL == pb)
    {
        snd_pcm_close(cap);
        return;
    }

    printf("  [B] 播放运行 + 采集，共 %d ms\n", PHASE_B_MS);

    /* ★ 先灌静音再 start —— 否则播放立刻 underrun，设备可能退回 stop 状态，
     *   那就测不到"播放【正在跑】时采集如何"了。*/
    pb_prime(pb, pb_period, pb_ch);

    /* ★ 边写边读：既能保持播放 RUNNING，又能统计采集。
     *   若写成"灌满后只读采集"，播放会在几十 ms 后 underrun 而停 ——
     *   那就变成测"播放已停止时采集如何"，与故障场景不符。*/
    t_end = now_ms() + PHASE_B_MS;

    {
        snd_pcm_uframes_t chunk = pb_period;
        int64_t           next_write = now_ms();

        while (now_ms() < t_end)
        {
            int ret;

            /* 采集侧 */
            {
                static int16_t buf[CAP_PERIOD * CAP_CHANNELS];

                ret = snd_pcm_readi(cap, buf, CAP_PERIOD);
                if (ret > 0)
                {
                    frames_b += ret;
                }
                else if ((-EPIPE == ret) || (-ESTRPIPE == ret))
                {
                    (void)snd_pcm_prepare(cap);
                    (void)snd_pcm_start(cap);
                }
                else if (ret < 0 && -EAGAIN != ret)
                {
                    printf("      ✗ 采集读失败: %s\n", snd_strerror(ret));
                    break;
                }
                /* -EAGAIN 是停摆时的正常返回，什么都不做 */
            }

            /* 播放侧：按 10ms 节奏补静音，保持 RUNNING */
            if (now_ms() >= next_write)
            {
                ret = pb_write_silence(pb, chunk, pb_ch);
                if (ret > 0)
                {
                    pb_written += (unsigned long)ret;
                }
                else if ((-EPIPE == ret) || (-ESTRPIPE == ret))
                {
                    (void)snd_pcm_prepare(pb);
                    pb_prime(pb, chunk, pb_ch);
                }
                next_write = now_ms() + 10;
            }

            (void)usleep(500);
        }
    }

    printf("      → 采集 %ld 帧（%.0f 帧/秒），播放写入 %lu 帧\n",
           frames_b, (double)frames_b * 1000.0 / (double)PHASE_B_MS,
           pb_written);

    snd_pcm_close(pb);

    /* ---- 阶段 C：播放关闭后，采集是否恢复 ---- */
    printf("  [C] 播放已关，再读采集 %d ms\n", PHASE_A_MS);
    {
        long frames_c = cap_drain(cap, PHASE_A_MS);

        printf("      → %ld 帧（%.0f 帧/秒）\n", frames_c,
               (double)frames_c * 1000.0 / (double)PHASE_A_MS);
    }

    snd_pcm_close(cap);

    /* ---- 判决 ---- */
    printf("\n  ── 判决 ──\n");
    if (frames_a <= 0)
    {
        printf("  ⚠️ 基线就是 0 —— 采集本身有问题，本次测试无效\n");
    }
    else if (frames_b <= frames_a / 10)
    {
        printf("  ❌❌ 冲突复现：播放一开，采集从 %.0f 帧/秒 掉到 %.0f 帧/秒\n",
               (double)frames_a * 1000.0 / (double)PHASE_A_MS,
               (double)frames_b * 1000.0 / (double)PHASE_B_MS);
        printf("     ⇒ 这个播放配置就是元凶\n");
    }
    else
    {
        printf("  ✅ 无害：播放运行期间采集仍为 %.0f 帧/秒（基线 %.0f）\n",
               (double)frames_b * 1000.0 / (double)PHASE_B_MS,
               (double)frames_a * 1000.0 / (double)PHASE_A_MS);
        printf("     ⇒ 可以采用这个播放配置\n");
    }
}

/* ============================ main ============================ */

/** 静默 libasound 的内部错误输出（见 main 里的说明）*/
static void silent_alsa_error(const char *file, int line, const char *func,
                              int err, const char *fmt, ...)
{
    (void)file; (void)line; (void)func; (void)err; (void)fmt;
}

static void usage(const char *argv0)
{
    printf("用法: %s <播放设备> <采样率> [模式]\n", argv0);
    printf("      <播放设备>  default 或 hw:0,0\n");
    printf("      <采样率>    0 = 让 ALSA 协商；或 16000 / 48000\n");
    printf("      [模式]      cap-first（默认）| pb-first | pb-touch | dual-pb\n");
    printf("\n例:\n");
    printf("  %s default 0              # 复现 alsasink 的行为\n", argv0);
    printf("  %s default 16000          # default + 钉死 16kHz\n", argv0);
    printf("  %s hw:0,0 16000           # 直连硬件 + 16kHz\n", argv0);
    printf("  %s default 16000 pb-first # 播放先开（已验证可行）\n", argv0);
    printf("  %s default 16000 dual-pb  # ★ 双播放共存（找最小改动方案）\n", argv0);
}

int main(int argc, char **argv)
{
    const char  *dev;
    unsigned int rate  = 0u;
    int32_t      b_mode = MODE_CAP_FIRST;

    if (argc < 3)
    {
        usage(argv[0]);
        return 1;
    }

    dev  = argv[1];
    rate = (unsigned int)strtoul(argv[2], NULL, 10);

    if ((argc > 3) && (0 == strcmp(argv[3], "pb-first")))
    {
        b_mode = MODE_PB_FIRST;
    }
    else if ((argc > 3) && (0 == strcmp(argv[3], "pb-touch")))
    {
        b_mode = MODE_PB_TOUCH;
    }
    else if ((argc > 3) && (0 == strcmp(argv[3], "dual-pb")))
    {
        b_mode = MODE_DUAL_PB;
    }

    printf("ALSA 全双工冲突诊断\n");
    printf("  采集固定为 %s %uHz %uch（与 media_main 一致）\n",
           CAP_DEVICE, CAP_RATE, CAP_CHANNELS);

    /* ★ 采集频繁 xrun 是正常的（我们读得比实际生产慢）：
     *   libasound 会往 stderr 刷 "underrun occurred"，会淹掉本工具自己的输出。
     *   用空 handler 静默掉 —— 我们的统计本来就是"读到多少帧"。*/
    (void)snd_lib_error_set_handler(silent_alsa_error);

    if (MODE_DUAL_PB == b_mode)
    {
        run_dual_pb(dev, rate, 0);
        return 0;
    }

    run_case(dev, rate, b_mode);

    return 0;
}
