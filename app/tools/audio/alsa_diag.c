/* ============================================================================
 * alsa_diag.c —— ALSA 板端诊断（关卡 10 前置）
 * ============================================================================
 *
 * ★ 目的：在写正式音频采集模块【之前】，把三件不确定的事一次性问清楚：
 *
 *   ① **mixer 控件到底叫什么名字**
 *      增益固化代码是靠【字符串比较】匹配控件名的
 *      （`snd_mixer_selem_find(elem, "ADCL PGA")` 之类）。
 *      名字对不上 → **静默失效**（不报错，就是不生效）。
 *
 *      ⚠️⚠️ 为什么不能照抄上一版项目的控件名：
 *        · 上一版是【带 PulseAudio 的 buildroot 构建】
 *        · 现在是【Yocto build（core-image-minimal）】
 *        · 两次的内核 dts / codec 驱动来源不同
 *        → 控件树完全可能不一样。**必须实测**，不能猜。
 *
 *   ② **hw_params 协商结果**
 *      上一版验证过「必须用详细 hw_params 流程，不能用
 *      snd_pcm_set_params（后者 readi 报 -5）」，
 *      也验证过 period=1024 可用。但：
 *        · 那是 64ms 一个周期（对 RTSP 录像够用）
 *        · WebRTC 要 **20ms**（=320 采样 @16kHz）
 *      ⚠️ 驱动会不会接受这么小的 period？会不会悄悄改成别的值？
 *        这件事【直接决定】音频模块要不要做软件重切块。
 *
 *   ③ **麦克风真的能采到声音吗**
 *      即使 hw_params 全绿，也可能：
 *        · 麦克风物理通道选错（上一版实测：mic 在【右】声道 slot1）
 *        · 出厂默认 PGA=0 导致 −66dBFS（"几乎无声"）
 *      → 所以程序会【真的读一段音频】并算 RMS / 峰值，
 *        而不是只报告"打开成功"。
 *
 * ★★ 为什么必须先做这个（血泪教训）：
 *   本会话我已经犯过一次"改完就以为好了"的错
 *   （RTP 时间戳按固定 fps 合成那个 bug，导致浏览器丢帧 66%）。
 *   两次踩坑（libopus 缺库、alsa-lib 缺库）也都是
 *   "写完代码上板才发现依赖不存在"。
 *   → 纪律：**先用最小可验证单元确认底层可用**，再往上搭业务。
 *
 * ============================ 用法 ============================
 *
 *   ./alsa_diag                  全量诊断（设备 + mixer + hw_params 矩阵 + 采集）
 *   ./alsa_diag mix              只 dump mixer 控件（最常用）
 *   ./alsa_diag pcm              只列 PCM 设备/能力
 *   ./alsa_diag hw               只跑 hw_params 协商矩阵
 *   ./alsa_diag cap [秒数]       只做采集测试（默认 3 秒）
 *   ./alsa_diag gain             只做增益设置（照正式模块的逻辑）
 *
 * ============================ 编译 ============================
 *   见 tools/audio/build_alsa_diag.sh
 *
 * ============================ 板端运行 ============================
 *   adb push alsa_diag /userdata/
 *   adb shell 'cd /userdata && chmod +x alsa_diag && ./alsa_diag'
 *
 * ⚠️ 采集测试时【不要】让板子喇叭放音（会啸叫/吓人）。
 *    本程序只读不写（永不打开 playback 流）。
 * ============================================================================ */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <errno.h>

#include <alsa/asoundlib.h>

/* ============================ 目标配置 ============================ */

/* ★ 采样率：沿用上一版实测选定的 16000（3 天试错确认，不动它）
 *
 *  ⚠️ 注意 RTP 侧的时钟是 48000（RFC 7587 规定 Opus 恒用 48k 时钟），
 *     与这里的采集率是【两件事】。详见正式模块。
 */
#define TARGET_RATE         (16000u)

/* ★ 硬件通道数：必须 2
 *   上一版实测：RV1126B 的 SAI **不支持 mono**，强行要 1 通道会失败。
 *   逻辑上的单声道靠抽取麦克风所在的那个 slot 实现。
 */
#define TARGET_CHANNELS     (2)

/* ★ 麦克风所在的物理 slot
 *   上一版实测（dts: Main Mic → INPUT2 → PGAR → ADCR）：
 *   麦克风在【右】声道 → slot1（0 基）。
 *   ⚠️ 本次要验证这个结论在 Yocto 构建上是否依然成立
 *      （靠 RMS 对比：哪个 slot 有信号就是它）。
 */
#define TARGET_MIC_SLOT     (1)

/* ★ 希望的 period / buffer
 *   period=320 → 正好 20ms @16kHz，一个 ALSA 周期 = 一个 Opus 帧。
 *   buffer=1280 → 4 个周期（80ms 硬件缓冲，够吸收调度抖动）。
 */
#define WANT_PERIOD_SAMPLES (320u)
#define WANT_BUFFER_SAMPLES (1280u)

/* ============================ 小工具 ============================ */

static void hr(void)
{
    printf("──────────────────────────────────────────────────────────────\n");
}

static void title(const char *s)
{
    printf("\n");
    hr();
    printf("  %s\n", s);
    hr();
}

/* 声道号 → 可读名
 *
 * ★ 直接调 ALSA 自带的 snd_mixer_selem_channel_name()，【不要自己写表】。
 *
 * ⚠️ 实测踩过（第一版就是自己写的 switch 表，编译直接报错）：
 *    ① `SND_MIXER_SCHN_CENTER` **不存在** —— 真名是
 *       `SND_MIXER_SCHN_FRONT_CENTER`。
 *    ② `SND_MIXER_SCHN_MONO` 只是 `SND_MIXER_SCHN_FRONT_LEFT` 的
 *       **别名**（mixer.h:195 `MONO = FRONT_LEFT`），两个 case 同值 →
 *       "duplicate case value" 编译错误。
 *    ③ 自己写表会漏掉 SIDE_LEFT / SIDE_RIGHT / REAR_CENTER。
 *  → 用库函数一次解决全部三个问题。 */
static const char *chn_name(int c)
{
    const char *psz = snd_mixer_selem_channel_name(
                          (snd_mixer_selem_channel_id_t)c);
    return (NULL != psz) ? psz : "?";
}

/**
 * @brief 枚举一个控件在某方向上的【有效通道】
 *
 * @param pe         控件
 * @param is_capture 1=采集方向，0=播放方向
 * @param out        出参：有效通道列表
 * @param max        out 的容量
 * @return 有效通道个数
 *
 * ★★ 为什么需要自己枚举（ALSA 居然没有直接 API）：
 *   mixer.h 里【没有】"给我通道数"的函数 —— 我一开始按直觉写了
 *   `snd_mixer_selem_get_playback_channels()`，编译报
 *   implicit declaration（不存在）。可用的只有：
 *     · snd_mixer_selem_is_playback_mono()     —— 是否单声道
 *     · snd_mixer_selem_has_playback_channel() —— 某通道存在吗
 *   → 只能"先问是否 mono，不是就逐个通道试"。
 *
 * ⚠️ 这个探测很重要：**单声道控件**（codec 里大量存在，
 *    比如 "Main Mic" 开关）只响应 SND_MIXER_SCHN_MONO。
 *    用 FRONT_RIGHT 去问它会被判为"不存在"→ 漏设。
 */
static int enum_channels(snd_mixer_elem_t *pe, int is_capture,
                         snd_mixer_selem_channel_id_t *out, int max)
{
    int n = 0;
    int ch;
    int b_mono;

    b_mono = is_capture ? (int)snd_mixer_selem_is_capture_mono(pe)
                        : (int)snd_mixer_selem_is_playback_mono(pe);
    if (0 != b_mono)
    {
        if (max > 0)
        {
            out[n++] = SND_MIXER_SCHN_MONO;
        }
        return n;
    }

    for (ch = (int)SND_MIXER_SCHN_FRONT_LEFT;
         ch <= (int)SND_MIXER_SCHN_REAR_CENTER; ch++)
    {
        int b_has = is_capture
                    ? (int)snd_mixer_selem_has_capture_channel(
                          pe, (snd_mixer_selem_channel_id_t)ch)
                    : (int)snd_mixer_selem_has_playback_channel(
                          pe, (snd_mixer_selem_channel_id_t)ch);

        if ((0 != b_has) && (n < max))
        {
            out[n++] = (snd_mixer_selem_channel_id_t)ch;
        }
    }

    return n;
}

/* ============================================================================
 * ① mixer 控件全量 dump
 * ============================================================================ */

/**
 * @brief 打印一个 mixer 元素（控件）的全部信息
 *
 * ★ 为什么要打得这么细：
 *   正式模块需要知道【控件类型】才能选对 API：
 *     · 音量（volume）  → snd_mixer_selem_set_capture_volume_all()
 *     · 开关（switch）  → snd_mixer_selem_set_capture_switch_all()
 *     · 枚举（enum）    → snd_mixer_selem_set_enum_item()
 *   ⚠️⚠️ 用错 API 不会报错，只是**无声地不生效** ——
 *      上一版就踩过：'Main Mic' 是 **playback switch**（pswitch）
 *      而不是 capture switch（cswitch），用 cswitch API 设它毫无效果。
 */
static void dump_one_selem(snd_mixer_elem_t *pe)
{
    const char *name = snd_mixer_selem_get_name(pe);
    snd_mixer_selem_channel_id_t apch[16];
    snd_mixer_selem_channel_id_t acch[16];
    int          n_pch, n_cch;
    long         pmin = 0, pmax = 0, cmin = 0, cmax = 0;
    int          cap_pvol, cap_cvol, cap_psw, cap_csw, cap_enum;

    if (NULL == name)
    {
        return;
    }

    /* ★ 必须先枚举出有效通道，后面所有 get/set 都以它们为索引
     *   （ALSA 没有"通道数"API，见 enum_channels 的说明）*/
    n_pch = enum_channels(pe, 0, apch, 16);
    n_cch = enum_channels(pe, 1, acch, 16);

    cap_pvol = (int)snd_mixer_selem_has_playback_volume(pe);
    cap_cvol = (int)snd_mixer_selem_has_capture_volume(pe);
    cap_psw  = (int)snd_mixer_selem_has_playback_switch(pe);
    cap_csw  = (int)snd_mixer_selem_has_capture_switch(pe);
    cap_enum = (int)snd_mixer_selem_is_enumerated(pe);

    if (cap_pvol)
    {
        (void)snd_mixer_selem_get_playback_volume_range(pe, &pmin, &pmax);
    }
    if (cap_cvol)
    {
        (void)snd_mixer_selem_get_capture_volume_range(pe, &cmin, &cmax);
    }

    /* ---- 第一行：名字 + 它支持哪些能力（用简写，一行看完）---- */
    printf("  %-22s", name);

    if (0 == (int)snd_mixer_selem_is_active(pe))
    {
        printf(" [inactive]");
    }
    if (cap_cvol) { printf(" cvol"); }
    if (cap_pvol) { printf(" pvol"); }
    if (cap_csw)  { printf(" csw");  }
    if (cap_psw)  { printf(" psw");  }
    if (cap_enum) { printf(" enum"); }
    printf("\n");

    /* ---- 枚举类型：把所有可选值列出来（★ 增益代码要靠它找 "ALC OFF"）---- */
    if (cap_enum)
    {
        int  idx;
        char buf[128];

        printf("      enum 取值: ");
        for (idx = 0; idx < 64; idx++)
        {
            if (0 != snd_mixer_selem_get_enum_item_name(pe, (unsigned)idx,
                                                        sizeof(buf), buf))
            {
                break;      /* 到末尾了 */
            }
            printf("[%d]%s  ", idx, buf);
        }
        printf("\n");

        /* 当前值（每个通道可能有独立值）*/
        printf("      当前: ");
        for (idx = 0; idx < n_cch && idx < 4; idx++)
        {
            unsigned int v = 0;
            if (0 == snd_mixer_selem_get_enum_item(pe, acch[idx], &v))
            {
                char nb[128];
                if (0 == snd_mixer_selem_get_enum_item_name(pe, v,
                                                            sizeof(nb), nb))
                {
                    printf("%s=%u(%s) ", chn_name((int)acch[idx]), v, nb);
                }
            }
        }
        printf("\n");
    }

    /* ---- 采集音量：范围 + 每通道当前值 ---- */
    if (cap_cvol)
    {
        int i;

        printf("      cvol 范围 [%ld..%ld]", cmin, cmax);
        for (i = 0; i < n_cch && i < 4; i++)
        {
            long v = 0;
            if (0 == snd_mixer_selem_get_capture_volume(pe, acch[i], &v))
            {
                printf("  %s=%ld", chn_name((int)acch[i]), v);
            }
        }
        printf("\n");
    }

    /* ---- 播放音量 ---- */
    if (cap_pvol)
    {
        int i;

        printf("      pvol 范围 [%ld..%ld]", pmin, pmax);
        for (i = 0; i < n_pch && i < 4; i++)
        {
            long v = 0;
            if (0 == snd_mixer_selem_get_playback_volume(pe, apch[i], &v))
            {
                printf("  %s=%ld", chn_name((int)apch[i]), v);
            }
        }
        printf("\n");
    }

    /* ---- 采集开关 ---- */
    if (cap_csw)
    {
        int i;

        printf("      csw:");
        for (i = 0; i < n_cch && i < 4; i++)
        {
            int v = 0;
            if (0 == snd_mixer_selem_get_capture_switch(pe, acch[i], &v))
            {
                printf("  %s=%s", chn_name((int)acch[i]), v ? "on" : "off");
            }
        }
        printf("\n");
    }

    /* ---- 播放开关（★ 上一版的 'Main Mic' 就在这一类！）---- */
    if (cap_psw)
    {
        int i;

        printf("      psw:");
        for (i = 0; i < n_pch && i < 4; i++)
        {
            int v = 0;
            if (0 == snd_mixer_selem_get_playback_switch(pe, apch[i], &v))
            {
                printf("  %s=%s", chn_name((int)apch[i]), v ? "on" : "off");
            }
        }
        printf("\n");
    }
}

/**
 * @brief dump 一张声卡的所有 mixer 控件
 * @param card  卡名，如 "hw:0" 或 "hw:0,0"
 * @note  ⚠️ 上一版实测：attach 必须用 **"hw:0"**（不带子设备），
 *          写成 "hw:0,0" 会失败。所以这里两种都试，把结果打出来。
 */
static int dump_mixer_card(const char *card)
{
    snd_mixer_t     *pmixer = NULL;
    snd_mixer_elem_t *pe;
    int               n = 0;

    printf("\n  ── 卡 %s ──\n", card);

    if (snd_mixer_open(&pmixer, 0) < 0)
    {
        printf("     ✗ snd_mixer_open 失败\n");
        return -1;
    }

    /* ---- attach（★ 用 result 变量而不是短路 ||，才能把失败点打出来）---- */
    {
        int r1, r2, r3;

        r1 = snd_mixer_attach(pmixer, card);
        if (r1 < 0)
        {
            printf("     ✗ attach(%s) 失败: %s\n", card, snd_strerror(r1));
            snd_mixer_close(pmixer);
            return -1;
        }

        r2 = snd_mixer_selem_register(pmixer, NULL, NULL);
        if (r2 < 0)
        {
            printf("     ✗ selem_register 失败: %s\n", snd_strerror(r2));
            snd_mixer_close(pmixer);
            return -1;
        }

        r3 = snd_mixer_load(pmixer);
        if (r3 < 0)
        {
            printf("     ✗ mixer_load 失败: %s\n", snd_strerror(r3));
            snd_mixer_close(pmixer);
            return -1;
        }
    }

    for (pe = snd_mixer_first_elem(pmixer); NULL != pe;
         pe = snd_mixer_elem_next(pe))
    {
        dump_one_selem(pe);
        n++;
    }

    printf("\n     （共 %d 个控件）\n", n);

    snd_mixer_close(pmixer);
    return n;
}

/* ============================================================================
 * ② PCM 设备枚举与能力查询
 * ============================================================================ */

/**
 * @brief 列出声卡 + 每条 PCM 流支持的 rate / format / 通道数范围
 *
 * ★ 为什么值得花代码查这个：
 *   要知道驱动**实际上**接受什么，而不是我们以为它接受什么。
 *   上一版"mono 打不开"、"set_params 报 -5"都是这类问题。
 */
static void list_pcm_devices(void)
{
    int card = -1;

    title("① PCM 设备与硬件能力");

    if (snd_card_next(&card) < 0 || card < 0)
    {
        printf("  ✗ 没找到任何声卡（检查 /dev/snd 与内核驱动）\n");
        return;
    }

    do
    {
        char        *psz_card_name = NULL;
        char        *psz_card_long = NULL;
        snd_ctl_t   *pctl = NULL;
        int          dev = -1;
        char         cardid[64] = {0};

        /* ★ 注意 snd_card_get_name 的签名是 (int card, char **name)，
         *   且它返回的是【库内部的静态/堆缓冲指针】，不能传自己的数组进去。
         *   为避免版本差异导致的接口问题，这里直接用 card id。*/
        (void)snd_card_get_name(card, &psz_card_name);
        (void)snd_card_get_longname(card, &psz_card_long);

        printf("\n  ── 卡 %d: %s ──\n", card,
               psz_card_name ? psz_card_name : "(未知)");
        printf("     longname: %s\n",
               psz_card_long ? psz_card_long : "(未知)");

        (void)snprintf(cardid, sizeof(cardid), "hw:%d", card);
        if (snd_ctl_open(&pctl, cardid, 0) < 0)
        {
            printf("     ✗ snd_ctl_open 失败\n");
            continue;
        }

        if (snd_ctl_pcm_next_device(pctl, &dev) < 0 || dev < 0)
        {
            printf("     （没有 PCM 设备）\n");
            snd_ctl_close(pctl);
            continue;
        }

        do
        {
            snd_pcm_info_t *pinfo;
            int             stream;

            snd_pcm_info_alloca(&pinfo);
            snd_pcm_info_set_device(pinfo, (unsigned)dev);

            for (stream = 0; stream < 2; stream++)
            {
                snd_pcm_t              *ppcm = NULL;
                snd_pcm_hw_params_t    *phw;
                unsigned int            rmin = 0, rmax = 0;
                unsigned int            cmin = 0, cmax = 0;
                snd_pcm_uframes_t       pmin = 0, pmax = 0;
                int                     dir = 0;
                char                    devname[64];
                const char             *sdir;

                /* pcmCxDy c=capture p=playback */
                snd_pcm_info_set_stream(pinfo, (stream == 0)
                                        ? SND_PCM_STREAM_PLAYBACK
                                        : SND_PCM_STREAM_CAPTURE);
                if (snd_ctl_pcm_info(pctl, pinfo) < 0)
                {
                    continue;   /* 该方向不存在 */
                }

                sdir = (stream == 0) ? "playback" : "capture";
                printf("     ── pcmC%dD%d%s (%s) ──\n", card, dev,
                       (stream == 0) ? "p" : "c", sdir);
                printf("        id=%s  name=%s\n",
                       snd_pcm_info_get_id(pinfo),
                       snd_pcm_info_get_name(pinfo));

                (void)snprintf(devname, sizeof(devname), "hw:%d,%d", card, dev);

                if (snd_pcm_open(&ppcm, devname,
                                 (stream == 0) ? SND_PCM_STREAM_PLAYBACK
                                               : SND_PCM_STREAM_CAPTURE,
                                 SND_PCM_NONBLOCK) < 0)
                {
                    printf("        ✗ 打不开 %s（可能被占用）\n", devname);
                    continue;
                }

                snd_pcm_hw_params_alloca(&phw);
                if (snd_pcm_hw_params_any(ppcm, phw) < 0)
                {
                    printf("        ✗ hw_params_any 失败\n");
                    snd_pcm_close(ppcm);
                    continue;
                }

                /* 采样率范围 */
                if (0 == snd_pcm_hw_params_get_rate_min(phw, &rmin, &dir) &&
                    0 == snd_pcm_hw_params_get_rate_max(phw, &rmax, &dir))
                {
                    printf("        rate  : %u ~ %u Hz\n", rmin, rmax);
                }

                /* 通道数范围 */
                if (0 == snd_pcm_hw_params_get_channels_min(phw, &cmin) &&
                    0 == snd_pcm_hw_params_get_channels_max(phw, &cmax))
                {
                    printf("        ch    : %u ~ %u\n", cmin, cmax);
                }

                /* period 范围 */
                if (0 == snd_pcm_hw_params_get_period_size_min(phw, &pmin, &dir) &&
                    0 == snd_pcm_hw_params_get_period_size_max(phw, &pmax, &dir))
                {
                    printf("        period: %lu ~ %lu 帧\n",
                           (unsigned long)pmin, (unsigned long)pmax);
                }

                /* 格式支持情况（只查几个关心的）*/
                printf("        fmt   :");
                {
                    static const snd_pcm_format_t afmt[] = {
                        SND_PCM_FORMAT_S16_LE, SND_PCM_FORMAT_S24_LE,
                        SND_PCM_FORMAT_S32_LE, SND_PCM_FORMAT_U8
                    };
                    static const char *aname[] = {
                        "S16_LE", "S24_LE", "S32_LE", "U8"
                    };
                    unsigned i;
                    for (i = 0; i < sizeof(afmt) / sizeof(afmt[0]); i++)
                    {
                        if (snd_pcm_hw_params_test_format(ppcm, phw, afmt[i]) == 0)
                        {
                            printf(" %s", aname[i]);
                        }
                    }
                }
                printf("\n");

                /* ★ 直接问关键的：16kHz / 2ch / S16_LE 行不行 */
                {
                    int r_ok = snd_pcm_hw_params_test_rate(ppcm, phw,
                                                           TARGET_RATE, 0);
                    int c_ok = snd_pcm_hw_params_test_channels(ppcm, phw,
                                                               TARGET_CHANNELS);
                    int f_ok = snd_pcm_hw_params_test_format(ppcm, phw,
                                                             SND_PCM_FORMAT_S16_LE);
                    printf("        ★ 目标配置(%uHz/%uch/S16_LE): rate=%s ch=%s fmt=%s\n",
                           TARGET_RATE, TARGET_CHANNELS,
                           (r_ok == 0) ? "✓" : "✗",
                           (c_ok == 0) ? "✓" : "✗",
                           (f_ok == 0) ? "✓" : "✗");
                }

                snd_pcm_close(ppcm);
            }

        } while (snd_ctl_pcm_next_device(pctl, &dev) == 0 && dev >= 0);

        snd_ctl_close(pctl);

    } while (snd_card_next(&card) == 0 && card >= 0);
}

/* ============================================================================
 * ③ hw_params 协商矩阵
 * ============================================================================ */

/**
 * @brief 用【正式模块的流程】协商一次 hw_params，报告实际得到的参数
 *
 * @param dev           设备名，如 "hw:0,0"
 * @param want_period   期望 period（帧）
 * @param want_buffer   期望 buffer（帧）
 * @param out_period    【出】实际 period
 * @param out_buffer    【出】实际 buffer
 * @param out_rate      【出】实际 rate
 * @return 0 成功；负数 = 失败步数（-1..-8 对应第几步失败）
 *
 * ★★ 为什么必须照抄「详细 hw_params 流程」：
 *
 *   上一版实测：`snd_pcm_set_params()`（高层便捷接口）在这块
 *   SAI 上会让 `readi` 返回 **-5（EIO）**。
 *
 *   ⚠️ 这个坑很隐蔽 —— `snd_pcm_set_params` 返回 0（成功），
 *      只有真正 read 的时候才暴露。所以"打开成功"不能作为判据，
 *      **必须真的读一次**（本程序后面会做）。
 *
 * ★ 为什么用 `_near` 系列：驱动可能不支持精确值，
 *   `_near` 会协商出最接近的可用值。**必须回读**才知道真相 ——
 *   否则你以为 period=320，实际驱动给了 1024，
 *   结果每个 ALSA 周期 = 64ms 而 Opus 帧要 20ms → 节奏全乱。
 */
static int try_hwparams(const char *dev,
                        snd_pcm_uframes_t want_period,
                        snd_pcm_uframes_t want_buffer,
                        snd_pcm_uframes_t *out_period,
                        snd_pcm_uframes_t *out_buffer,
                        unsigned int *out_rate,
                        snd_pcm_t **out_pcm)
{
    snd_pcm_t           *ppcm = NULL;
    snd_pcm_hw_params_t *phw;
    unsigned int         rate = TARGET_RATE;
    snd_pcm_uframes_t    period = want_period;
    snd_pcm_uframes_t    buffer = want_buffer;
    int                  dir = 0;
    int                  ret;

    if (snd_pcm_open(&ppcm, dev, SND_PCM_STREAM_CAPTURE, 0) < 0)
    {
        return -1;
    }

    snd_pcm_hw_params_alloca(&phw);

    /* ---- 严格按正式模块的顺序（任何一步失败都要报出来）---- */
    if ((ret = snd_pcm_hw_params_any(ppcm, phw)) < 0)
    {
        printf("      ✗ 步骤1 hw_params_any: %s\n", snd_strerror(ret));
        snd_pcm_close(ppcm);
        return -1;
    }
    if ((ret = snd_pcm_hw_params_set_access(ppcm, phw,
              SND_PCM_ACCESS_RW_INTERLEAVED)) < 0)
    {
        printf("      ✗ 步骤2 set_access: %s\n", snd_strerror(ret));
        snd_pcm_close(ppcm);
        return -2;
    }
    if ((ret = snd_pcm_hw_params_set_format(ppcm, phw,
              SND_PCM_FORMAT_S16_LE)) < 0)
    {
        printf("      ✗ 步骤3 set_format(S16_LE): %s\n", snd_strerror(ret));
        snd_pcm_close(ppcm);
        return -3;
    }
    if ((ret = snd_pcm_hw_params_set_channels(ppcm, phw,
              TARGET_CHANNELS)) < 0)
    {
        printf("      ✗ 步骤4 set_channels(%u): %s\n", TARGET_CHANNELS,
               snd_strerror(ret));
        snd_pcm_close(ppcm);
        return -4;
    }
    if ((ret = snd_pcm_hw_params_set_rate_near(ppcm, phw,
              &rate, &dir)) < 0)
    {
        printf("      ✗ 步骤5 set_rate_near(%u): %s\n", TARGET_RATE,
               snd_strerror(ret));
        snd_pcm_close(ppcm);
        return -5;
    }
    if ((ret = snd_pcm_hw_params_set_period_size_near(ppcm, phw,
              &period, &dir)) < 0)
    {
        printf("      ✗ 步骤6 set_period_size_near: %s\n", snd_strerror(ret));
        snd_pcm_close(ppcm);
        return -6;
    }
    if ((ret = snd_pcm_hw_params_set_buffer_size_near(ppcm, phw,
              &buffer)) < 0)
    {
        printf("      ✗ 步骤7 set_buffer_size_near: %s\n", snd_strerror(ret));
        snd_pcm_close(ppcm);
        return -7;
    }
    if ((ret = snd_pcm_hw_params(ppcm, phw)) < 0)
    {
        printf("      ✗ 步骤8 hw_params（提交）: %s\n", snd_strerror(ret));
        snd_pcm_close(ppcm);
        return -8;
    }

    *out_period = period;
    *out_buffer = buffer;
    *out_rate   = rate;
    *out_pcm    = ppcm;
    return 0;
}

/**
 * @brief 跑 period 矩阵，找出驱动真正接受的 period
 *
 * ★ 为什么需要矩阵而不是只测一个值：
 *   我们要 period=320（20ms）来对齐 Opus 帧长。
 *   但如果驱动只接受 1024（上一版的值 = 64ms），
 *   就必须在音频模块里做【软件重切块】——
 *   这是个架构级差异，必须现在就知道。
 */
static void hw_matrix(const char *dev)
{
    /* 候选 period（帧 @16kHz）：换算成毫秒便于判断 */
    static const snd_pcm_uframes_t acand[] = { 160, 320, 480, 640, 1024, 2048 };
    unsigned i;

    title("③ hw_params 协商矩阵");

    printf("  设备: %s\n", dev);
    printf("  %-8s %-10s %-12s %-12s %-10s %s\n",
           "期望帧", "期望ms", "实际period", "实际buffer", "实际rate", "结果");

    for (i = 0; i < sizeof(acand) / sizeof(acand[0]); i++)
    {
        snd_pcm_uframes_t want    = acand[i];
        snd_pcm_uframes_t wantbuf = want * 4u;      /* buffer = 4 * period */
        snd_pcm_uframes_t pgot = 0, bgot = 0;
        unsigned int      rgot = 0;
        snd_pcm_t        *ppcm = NULL;
        double            want_ms = (double)want * 1000.0 / (double)TARGET_RATE;

        /* ★ 先静默试（失败信息由 try_hwparams 打，但矩阵里太多噪音，
         *   所以这里临时把 stderr 也一起看 —— 直接调用即可）*/
        if (0 == try_hwparams(dev, want, wantbuf, &pgot, &bgot, &rgot, &ppcm))
        {
            double got_ms = (double)pgot * 1000.0 / (double)rgot;

            printf("  %-8lu %-10.1f %-12lu %-12lu %-10u ✓ %.1fms\n",
                   (unsigned long)want, want_ms,
                   (unsigned long)pgot, (unsigned long)bgot, rgot, got_ms);

            snd_pcm_close(ppcm);
        }
        else
        {
            printf("  %-8lu %-10.1f %-12s %-12s %-10s ✗\n",
                   (unsigned long)want, want_ms, "-", "-", "-");
        }
    }
}

/* ============================================================================
 * ④ 采集测试（★ 真的读音频，算 RMS）
 * ============================================================================ */

/**
 * @brief 读取若干秒音频，统计每声道的 RMS / 峰值
 *
 * @param pcm        已打开的采集句柄
 * @param period     实际 period（帧）
 * @param seconds    采集时长
 * @param do_gain    是否先设置增益（1=设置，0=用当前值）
 *
 * ★★ 为什么必须"真的读"：
 *   ① hw_params 返回 0 ≠ 能采到数据。上一版的 -5 错误就是
 *      "打开成功但 readi 失败"。
 *   ② RMS 能告诉我们【麦克风在哪个 slot】——
 *      哪个声道有大信号，mic 就在那。
 *   ③ RMS 还能告诉我们【增益够不够】——
 *      上一版出厂默认 PGA=0 时 RMS 极小（-66dBFS，"几乎无声"）。
 *
 * ⚠️ 判据说明：安静环境下 RMS 可能也很小（正常）。
 *    所以测试时最好【对着板子说句话】或【拍下手】看峰值变化。
 *    程序会打印实时峰值，方便观察。
 */
static void capture_test(snd_pcm_t *ppcm, snd_pcm_uframes_t period,
                         int seconds, int do_gain)
{
    int16_t       *pbuf;
    int            total_frames;
    int            periods;
    int            k;
    double         sum_sq[2] = { 0.0, 0.0 };
    int16_t        peak[2]   = { 0, 0 };
    uint64_t       nsamp[2]  = { 0, 0 };
    int            n_read_ok = 0;
    int            n_err     = 0;
    int            ret;

    (void)do_gain;

    title("④ 采集测试（真的读音频）");

    printf("  period = %lu 帧 (%.1f ms @ %uHz)\n",
           (unsigned long)period,
           (double)period * 1000.0 / (double)TARGET_RATE, TARGET_RATE);
    printf("  时长   = %d 秒\n", seconds);
    printf("  ★ 现在对着板子说话 / 拍手，观察峰值变化\n\n");

    /* ---- 先 prepare + start ----
     *
     * ★★ 为什么必须显式调用（上一版实测）：
     *    RV1126B 的 SAI 需要【先 start 触发 DMA】才开始出数据。
     *    依赖 readi 自动 start 会失败。
     *    对齐 alsa_hwparams_test 的成功流程。
     */
    ret = snd_pcm_prepare(ppcm);
    printf("  snd_pcm_prepare = %d (%s)\n", ret,
           (ret < 0) ? snd_strerror(ret) : "OK");
    ret = snd_pcm_start(ppcm);
    printf("  snd_pcm_start   = %d (%s)\n\n", ret,
           (ret < 0) ? snd_strerror(ret) : "OK");

    pbuf = (int16_t *)malloc((size_t)period * TARGET_CHANNELS * sizeof(int16_t));
    if (NULL == pbuf)
    {
        printf("  ✗ malloc 失败\n");
        return;
    }

    periods   = (int)((double)seconds * (double)TARGET_RATE / (double)period);
    total_frames = 0;

    for (k = 0; k < periods; k++)
    {
        snd_pcm_sframes_t got;

        got = snd_pcm_readi(ppcm, pbuf, period);

        if (got < 0)
        {
            n_err++;

            /* ★ 用 recover 尝试恢复（-EPIPE 溢出 / -ESTRPIPE 挂起）*/
            {
                int rr = snd_pcm_recover(ppcm, (int)got, 1);
                printf("  ✗ readi = %ld (%s)，recover = %d\n",
                       (long)got, snd_strerror((int)got), rr);
            }

            if (n_err > 5)
            {
                printf("  ✗ 连续错误过多，中止\n");
                break;
            }
            continue;
        }

        if (0 == got)
        {
            continue;
        }

        n_read_ok++;

        /* ---- 逐声道统计（★ 顺便验证 mic 在哪个 slot）---- */
        {
            snd_pcm_sframes_t i;

            for (i = 0; i < got; i++)
            {
                int c;

                for (c = 0; c < TARGET_CHANNELS; c++)
                {
                    int16_t v = pbuf[(size_t)i * TARGET_CHANNELS + (size_t)c];
                    double  d = (double)v;

                    sum_sq[c] += d * d;
                    nsamp[c]++;

                    if (v > peak[c]) { peak[c] = v; }
                    if ((int16_t)(-v) > peak[c]) { peak[c] = (int16_t)(-v); }
                }
            }
        }

        total_frames += (int)got;
    }

    printf("\n");
    printf("  读取周期: 成功 %d，失败 %d，共 %d 帧 (%.2f 秒)\n",
           n_read_ok, n_err, total_frames,
           (double)total_frames / (double)TARGET_RATE);

    /* ---- 每声道 RMS / 峰值 / dBFS ---- */
    {
        int c;

        for (c = 0; c < TARGET_CHANNELS; c++)
        {
            double rms   = (nsamp[c] > 0) ? sqrt(sum_sq[c] / (double)nsamp[c]) : 0.0;
            double dbfs  = (rms > 0.5) ? (20.0 * log10(rms / 32768.0)) : -999.0;
            double peakf = (double)peak[c] / 32768.0;

            printf("  slot%d (%s): RMS=%.1f  %.1f dBFS   peak=%d (%.3f 满幅)%s\n",
                   c, chn_name(c), rms, dbfs, peak[c], peakf,
                   (c == TARGET_MIC_SLOT) ? "   ← 预期是麦克风" : "");
        }

        /* ---- 判定：哪个 slot 有信号 ---- */
        {
            double ratio = 0.0;

            if (nsamp[0] > 0 && nsamp[1] > 0)
            {
                double r0 = sqrt(sum_sq[0] / (double)nsamp[0]);
                double r1 = sqrt(sum_sq[1] / (double)nsamp[1]);

                if (r0 > 0.5 && r1 > 0.5)
                {
                    ratio = r1 / r0;
                }
            }

            printf("\n");
            if (ratio > 2.0)
            {
                printf("  ▶ 结论：信号主要在 slot1（右）→ 与上一版结论【一致】\n");
            }
            else if ((ratio > 0.0) && (ratio < 0.5))
            {
                printf("  ▶ 结论：信号主要在 slot0（左）\n");
                printf("     ⚠️ 与上一版结论【不一致】！TARGET_MIC_SLOT 要改成 0\n");
            }
            else if (0.0 == ratio)
            {
                printf("  ▶ 结论：两个 slot 都没有明显信号（可能没说话/增益为 0）\n");
            }
            else
            {
                printf("  ▶ 结论：两个 slot 信号接近（比值 %.2f），无法区分\n",
                       ratio);
            }
        }
    }

    free(pbuf);
}

/* ============================================================================
 * ⑤ 增益设置（照正式模块逻辑写，用实测出的控件名）
 * ============================================================================ */

/*
 * ★★ 这一节是【本诊断程序最有价值的部分】——
 *    因为控件名必须实测才知道，写正式模块前要拿它的输出当依据。
 *
 * 上一版（带 PulseAudio 的 buildroot 构建）的控件名：
 *     ADCL PGA / ADCR PGA   —— 采集音量，0~14（3dB/档）
 *     ADCL / ADCR           —— 采集数字音量，0~255
 *     ALC                   —— 枚举，取值 "ALC ON"/"ALC OFF"
 *     Main Mic / Headset Mic —— ⚠️ 是 **playback switch**（pswitch）
 *
 * ⚠️ 现在换成 Yocto 构建，控件树可能不同 → 本程序先把真实清单打出来。
 */

/* 想设置的增益值（与上一版定稿一致）*/
#define GAIN_PGA_DEFAULT    (14)
#define GAIN_VOL_DEFAULT    (255)

/**
 * @brief 按白名单设置 codec 增益（只设我们认识的控件，不动其它）
 *
 * @param card        mixer 卡名（★ "hw:0"，不带子设备）
 * @param pga_target  ADC PGA 目标值
 * @param vol_target  ADC 数字音量目标值
 * @param alc_on      1=开 ALC，0=关
 * @param dry_run     1=只打印将要做什么，不真改
 *
 * ★ 为什么用白名单（而不是"遍历所有控件全设一遍"）：
 *   板子上还有别的 codec 控件（音箱、耳机、旁路等）。
 *   乱设会改变播放路径的配置 —— 虽然本程序不播，
 *   但改了别人（比如出厂的 audio 服务）的配置是不负责任的。
 *
 * ★ 为什么 ALC 默认关（上一版实测）：
 *   ALC 会在安静段狂拉增益 → 泵吸噪声，实测【反而更差】。
 *   同理 ADC OSR Volume 也不开（会放大模拟底噪）。
 */
static void apply_gain(const char *card, long pga_target, long vol_target,
                       int alc_on, int dry_run)
{
    snd_mixer_t      *pmixer = NULL;
    snd_mixer_elem_t *pe;
    int               n_hit = 0;
    int               n_miss = 0;

    title("⑤ 增益设置");

    printf("  card=%s  PGA=%ld  VOL=%ld  ALC=%s  %s\n\n",
           card, pga_target, vol_target, alc_on ? "ON" : "OFF",
           dry_run ? "[DRY-RUN 只打印]" : "[实际写入]");

    if (snd_mixer_open(&pmixer, 0) < 0)
    {
        printf("  ✗ snd_mixer_open 失败\n");
        return;
    }
    if (snd_mixer_attach(pmixer, card) < 0 ||
        snd_mixer_selem_register(pmixer, NULL, NULL) < 0 ||
        snd_mixer_load(pmixer) < 0)
    {
        printf("  ✗ attach/register/load 失败\n");
        snd_mixer_close(pmixer);
        return;
    }

    for (pe = snd_mixer_first_elem(pmixer); NULL != pe;
         pe = snd_mixer_elem_next(pe))
    {
        const char *nm = snd_mixer_selem_get_name(pe);
        int         handled = 0;

        if (NULL == nm)
        {
            continue;
        }

        /* ---- ① ADC PGA（采集音量）：名字含 "PGA" ---- */
        if ((NULL != strstr(nm, "PGA")) &&
            (int)snd_mixer_selem_has_capture_volume(pe))
        {
            long lo = 0, hi = 0;
            long v = pga_target;
            int  r;

            (void)snd_mixer_selem_get_capture_volume_range(pe, &lo, &hi);
            if (v > hi) { v = hi; }
            if (v < lo) { v = lo; }

            if (dry_run)
            {
                printf("  · %-20s cvol %ld (范围 %ld..%ld)  [将设置]\n",
                       nm, v, lo, hi);
            }
            else
            {
                r = snd_mixer_selem_set_capture_volume_all(pe, v);
                printf("  %s %-20s cvol → %ld (范围 %ld..%ld) ret=%d\n",
                       (r < 0) ? "✗" : "✓", nm, v, lo, hi, r);
            }
            handled = 1;
            n_hit++;
        }
        /* ---- ② ADC 数字音量：名字是 ADCL / ADCR（整串相等）---- */
        else if ((!strcmp(nm, "ADCL") || !strcmp(nm, "ADCR")) &&
                 (int)snd_mixer_selem_has_capture_volume(pe))
        {
            long lo = 0, hi = 0;
            long v = vol_target;
            int  r;

            (void)snd_mixer_selem_get_capture_volume_range(pe, &lo, &hi);
            if (v > hi) { v = hi; }
            if (v < lo) { v = lo; }

            if (dry_run)
            {
                printf("  · %-20s cvol %ld (范围 %ld..%ld)  [将设置]\n",
                       nm, v, lo, hi);
            }
            else
            {
                r = snd_mixer_selem_set_capture_volume_all(pe, v);
                printf("  %s %-20s cvol → %ld (范围 %ld..%ld) ret=%d\n",
                       (r < 0) ? "✗" : "✓", nm, v, lo, hi, r);
            }
            handled = 1;
            n_hit++;
        }
        /* ---- ③ ALC 枚举 ---- */
        else if ((NULL != strstr(nm, "ALC")) &&
                 (int)snd_mixer_selem_is_enumerated(pe))
        {
            int        idx;
            char       buf[128];
            int        found = -1;
            const char *want = alc_on ? "ALC ON" : "ALC OFF";

            for (idx = 0; idx < 64; idx++)
            {
                if (0 != snd_mixer_selem_get_enum_item_name(pe, (unsigned)idx,
                                                            sizeof(buf), buf))
                {
                    break;
                }
                if (NULL != strstr(buf, want))
                {
                    found = idx;
                    break;
                }
            }

            if (found < 0)
            {
                printf("  ⚠ %-20s enum 里找不到 \"%s\"（跳过）\n", nm, want);
            }
            else if (dry_run)
            {
                printf("  · %-20s enum → [%d]%s  [将设置]\n", nm, found, want);
            }
            else
            {
                int r = snd_mixer_selem_set_enum_item(
                            pe, SND_MIXER_SCHN_MONO, (unsigned)found);
                printf("  %s %-20s enum → [%d]%s ret=%d\n",
                       (r < 0) ? "✗" : "✓", nm, found, want, r);
            }
            handled = 1;
            n_hit++;
        }
        /* ---- ④ 麦克风输入开关：名字含 "Mic" ----
         *
         * ★★ 关键陷阱（上一版踩过）：
         *    这类开关是 **playback switch（pswitch）**，
         *    不是 capture switch！ALSA 的命名反直觉 ——
         *    "把麦克风信号路由进 ADC" 在 codec 里算 playback 路径。
         *
         *  ⚠️ 用 snd_mixer_selem_set_capture_switch_all() 设它
         *     **不会报错，也不生效** —— 只能靠"录音还是没声"来发现。
         */
        else if ((NULL != strstr(nm, "Mic")) &&
                 (int)snd_mixer_selem_has_playback_switch(pe))
        {
            int on = (NULL != strstr(nm, "Main"));

            if (dry_run)
            {
                printf("  · %-20s psw → %s  [将设置]\n", nm, on ? "on" : "off");
            }
            else
            {
                int r = snd_mixer_selem_set_playback_switch_all(pe, on);
                printf("  %s %-20s psw → %s ret=%d\n",
                       (r < 0) ? "✗" : "✓", nm, on ? "on" : "off", r);
            }
            handled = 1;
            n_hit++;
        }

        if (0 == handled)
        {
            n_miss++;
        }
    }

    printf("\n  命中 %d 个控件，未处理 %d 个\n", n_hit, n_miss);

    if (0 == n_hit)
    {
        printf("  ⚠️⚠️ 一个都没命中！说明控件名与预期完全不同 ——\n");
        printf("       请看上面 ② 节的完整清单，据此改写正式模块的匹配逻辑\n");
    }

    snd_mixer_close(pmixer);
}

/* ============================================================================
 * main
 * ============================================================================ */

int main(int argc, char **argv)
{
    const char *dev  = "hw:0,0";
    const char *card = "hw:0";
    const char *cmd  = (argc > 1) ? argv[1] : "all";

    printf("\n");
    printf("==============================================================\n");
    printf("  alsa_diag —— ALSA 板端诊断（关卡 10 前置）\n");
    printf("==============================================================\n");
    printf("  目标配置: %uHz / %uch(S16_LE) / mic 预期在 slot%d\n",
           TARGET_RATE, TARGET_CHANNELS, TARGET_MIC_SLOT);
    printf("  命令    : %s\n", cmd);

    /* ---------------------------------------------------------------
     * mix：只 dump mixer（最常用）
     * --------------------------------------------------------------- */
    if (!strcmp(cmd, "mix"))
    {
        title("② mixer 控件全量 dump");
        printf("  ★ 下面列出每个控件的【名字 + 能力 + 范围 + 当前值】\n");
        printf("    正式模块要靠这些【字符串】匹配控件，名字必须完全一致\n");
        dump_mixer_card(card);
        dump_mixer_card(dev);       /* ★ 对比：上一版说带子设备会失败 */
        printf("\n");
        return 0;
    }

    /* ---------------------------------------------------------------
     * pcm：只列设备
     * --------------------------------------------------------------- */
    if (!strcmp(cmd, "pcm"))
    {
        list_pcm_devices();
        printf("\n");
        return 0;
    }

    /* ---------------------------------------------------------------
     * hw：只跑协商矩阵
     * --------------------------------------------------------------- */
    if (!strcmp(cmd, "hw"))
    {
        hw_matrix(dev);
        printf("\n");
        return 0;
    }

    /* ---------------------------------------------------------------
     * gain：只做增益设置（dry-run 好让你先看清单）
     * --------------------------------------------------------------- */
    if (!strcmp(cmd, "gain"))
    {
        apply_gain(card, GAIN_PGA_DEFAULT, GAIN_VOL_DEFAULT, 0, 1);
        printf("\n");
        return 0;
    }

    /* ---------------------------------------------------------------
     * cap [秒数]：只做采集测试
     * --------------------------------------------------------------- */
    if (!strcmp(cmd, "cap"))
    {
        int                seconds = (argc > 2) ? atoi(argv[2]) : 3;
        snd_pcm_t         *ppcm = NULL;
        snd_pcm_uframes_t  pgot = 0, bgot = 0;
        unsigned int       rgot = 0;

        if (seconds <= 0) { seconds = 3; }

        /* ★ 先设增益（否则出厂 PGA=0 → 录到的是 -66dBFS 噪声）*/
        apply_gain(card, GAIN_PGA_DEFAULT, GAIN_VOL_DEFAULT, 0, 0);

        printf("\n  ── 打开采集（period 期望 %u）──\n", WANT_PERIOD_SAMPLES);
        if (0 != try_hwparams(dev, WANT_PERIOD_SAMPLES, WANT_BUFFER_SAMPLES,
                              &pgot, &bgot, &rgot, &ppcm))
        {
            printf("  ✗ 打开失败\n");
            return 1;
        }
        printf("  ✓ 实际: rate=%u period=%lu(%.1fms) buffer=%lu\n",
               rgot, (unsigned long)pgot,
               (double)pgot * 1000.0 / (double)rgot, (unsigned long)bgot);

        capture_test(ppcm, pgot, seconds, 0);

        snd_pcm_close(ppcm);
        printf("\n");
        return 0;
    }

    /* ---------------------------------------------------------------
     * all（默认）：全量诊断
     * --------------------------------------------------------------- */
    {
        snd_pcm_t         *ppcm = NULL;
        snd_pcm_uframes_t  pgot = 0, bgot = 0;
        unsigned int       rgot = 0;

        /* ---- ① PCM 设备与能力 ---- */
        list_pcm_devices();

        /* ---- ② mixer 全量 dump（★ 最重要的一节）---- */
        title("② mixer 控件全量 dump");
        printf("  ★ 下面列出每个控件的【名字 + 能力 + 范围 + 当前值】\n");
        printf("    正式模块要靠这些【字符串】匹配控件，名字必须完全一致\n");
        dump_mixer_card(card);
        dump_mixer_card(dev);       /* ★ 对比：上一版说带子设备会失败 */

        /* ---- ③ hw_params 矩阵 ---- */
        hw_matrix(dev);

        /* ---- ④ 增益（先 dry-run 打印，再实际写）---- */
        apply_gain(card, GAIN_PGA_DEFAULT, GAIN_VOL_DEFAULT, 0, 1);
        apply_gain(card, GAIN_PGA_DEFAULT, GAIN_VOL_DEFAULT, 0, 0);

        /* ---- ⑤ 采集测试 ---- */
        printf("\n  ── 打开采集（period 期望 %u）──\n", WANT_PERIOD_SAMPLES);
        if (0 == try_hwparams(dev, WANT_PERIOD_SAMPLES, WANT_BUFFER_SAMPLES,
                              &pgot, &bgot, &rgot, &ppcm))
        {
            printf("  ✓ 实际: rate=%u period=%lu(%.1fms) buffer=%lu\n",
                   rgot, (unsigned long)pgot,
                   (double)pgot * 1000.0 / (double)rgot, (unsigned long)bgot);

            capture_test(ppcm, pgot, 3, 0);
            snd_pcm_close(ppcm);
        }
        else
        {
            printf("  ✗ 用 period=%u 打不开，改用 1024 再试\n",
                   WANT_PERIOD_SAMPLES);
            if (0 == try_hwparams(dev, 1024, 4096, &pgot, &bgot, &rgot, &ppcm))
            {
                printf("  ✓ 实际: rate=%u period=%lu buffer=%lu\n",
                       rgot, (unsigned long)pgot, (unsigned long)bgot);
                capture_test(ppcm, pgot, 3, 0);
                snd_pcm_close(ppcm);
            }
            else
            {
                printf("  ✗ 两种 period 都打不开 —— 先解决这个再看别的\n");
            }
        }
    }

    printf("\n");
    printf("==============================================================\n");
    printf("  诊断结束\n");
    printf("==============================================================\n\n");

    return 0;
}
