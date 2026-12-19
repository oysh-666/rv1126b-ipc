/**
 * @file    alsa_pb_probe.c
 * @brief   侦察 ALSA **播放**侧：mixer 控件清单 + PCM 能力
 *
 * ★★ 本工具【绝不播放任何声音】。
 *    只做：枚举 mixer 控件 / 打开 PCM 查参数范围（不开流、不写数据）。
 *
 * ============================ 为什么需要它 ============================
 *
 * 板子上**没有 amixer/aplay**（Yocto 固件精简掉了 alsa-utils），
 * 所以"播放侧有哪些控件、当前值多少、是否被静音"只能靠代码查。
 *
 * 而播放无声的原因几乎总是这四类之一：
 *   ① 某个 switch 是 off（最常见：Speaker / DAC / HP 开关）
 *   ② 音量是 0（出厂值经常是 0，与麦克风侧 PGA=0 是同一类问题）
 *   ③ 设备路径不对（LOUT vs HPOUT vs Speaker）
 *   ④ PCM 参数协商不到（采样率/声道不被支持）
 *
 * 这个工具一次把 ①②③④ 全部列出来，避免反复试错。
 *
 * 用法（板子上）：
 *     ./alsa_pb_probe
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <alsa/asoundlib.h>

/* ★ mixer 卡名必须是 "hw:0" 而不是 "hw:0,0" ——
 *   采集侧踩过这个坑（"hw:0,0" 会 attach fail）。*/
#define PB_MIXER_CARD   "hw:0"
#define PB_DEVICE       "hw:0,0"

static void probe_mixer(void)
{
    snd_mixer_t          *mixer = NULL;
    snd_mixer_elem_t     *pe;
    snd_mixer_selem_id_t *psid = NULL;
    int                   ret;
    int                   n = 0;

    printf("\n================ mixer 控件（card %s）================\n",
           PB_MIXER_CARD);

    ret = snd_mixer_open(&mixer, 0);
    if (ret < 0)
    {
        printf("  snd_mixer_open 失败: %s\n", snd_strerror(ret));
        return;
    }

    ret = snd_mixer_attach(mixer, PB_MIXER_CARD);
    if (ret < 0)
    {
        printf("  snd_mixer_attach(%s) 失败: %s\n", PB_MIXER_CARD,
               snd_strerror(ret));
        printf("  ⚠️ 卡名不能写 hw:0,0（采集侧踩过）\n");
        snd_mixer_close(mixer);
        return;
    }

    ret = snd_mixer_selem_register(mixer, NULL, NULL);
    if (ret < 0)
    {
        printf("  selem_register 失败: %s\n", snd_strerror(ret));
        snd_mixer_close(mixer);
        return;
    }

    ret = snd_mixer_load(mixer);
    if (ret < 0)
    {
        printf("  snd_mixer_load 失败: %s\n", snd_strerror(ret));
        snd_mixer_close(mixer);
        return;
    }

    snd_mixer_selem_id_alloca(&psid);

    for (pe = snd_mixer_first_elem(mixer); NULL != pe;
         pe = snd_mixer_elem_next(pe))
    {
        const char *psz_name;
        int         has_pv, has_ps, has_cv, has_cs, is_enum;

        snd_mixer_selem_get_id(pe, psid);
        psz_name = snd_mixer_selem_id_get_name(psid);

        has_pv = (int)snd_mixer_selem_has_playback_volume(pe);
        has_ps = (int)snd_mixer_selem_has_playback_switch(pe);
        has_cv = (int)snd_mixer_selem_has_capture_volume(pe);
        has_cs = (int)snd_mixer_selem_has_capture_switch(pe);
        is_enum = (int)snd_mixer_selem_is_enumerated(pe);

        n++;
        printf("\n  [%02d] \"%s\"\n", n, psz_name);
        printf("       能力: %s%s%s%s%s\n",
               has_pv ? "P-vol "  : "",
               has_ps ? "P-sw "   : "",
               has_cv ? "C-vol "  : "",
               has_cs ? "C-sw "   : "",
               is_enum ? "ENUM"   : "");

        /* ★ 播放音量：范围 + 当前值（判断"音量是不是 0"）*/
        if (0 != has_pv)
        {
            long pmin = 0, pmax = 0, cur = 0;

            (void)snd_mixer_selem_get_playback_volume_range(pe, &pmin, &pmax);

            if (0 == snd_mixer_selem_get_playback_volume(pe,
                    SND_MIXER_SCHN_FRONT_LEFT, &cur))
            {
                printf("       ★ 播放音量 = %ld  (范围 %ld..%ld)%s\n",
                       cur, pmin, pmax,
                       (cur <= pmin) ? "  ⚠️⚠️ 最小值 = 可能无声！" : "");
            }
        }

        /* ★ 播放开关：判断是否被静音 */
        if (0 != has_ps)
        {
            int sw = 0;

            if (0 == snd_mixer_selem_get_playback_switch(pe,
                    SND_MIXER_SCHN_FRONT_LEFT, &sw))
            {
                printf("       ★ 播放开关 = %s%s\n",
                       sw ? "on" : "OFF",
                       sw ? "" : "  ⚠️⚠️ 关闭 = 必然无声！");
            }
        }

        /* 枚举控件：把可选项全列出来（如 DAC 输出路径选择）*/
        if (0 != is_enum)
        {
            unsigned int i, cnt = snd_mixer_selem_get_enum_items(pe);
            int          idx = 0;

            printf("       枚举项:");
            for (i = 0; i < cnt; i++)
            {
                char buf[64];
                if (0 == snd_mixer_selem_get_enum_item_name(pe, i,
                         sizeof(buf), buf))
                {
                    printf(" [%u]%s", i, buf);
                }
            }
            if (0 == snd_mixer_selem_get_enum_item(pe,
                    SND_MIXER_SCHN_FRONT_LEFT, (unsigned int *)&idx))
            {
                printf("   ← 当前 [%d]\n", idx);
            }
            else
            {
                printf("\n");
            }
        }
    }

    printf("\n  共 %d 个控件\n", n);
    snd_mixer_close(mixer);

    return;
}

static void probe_pcm(void)
{
    snd_pcm_t           *pcm = NULL;
    snd_pcm_hw_params_t *phw = NULL;
    unsigned int         rate_min = 0, rate_max = 0;
    unsigned int         ch_min = 0, ch_max = 0;
    int                  ret;
    int                  dir = 0;

    printf("\n================ PCM 能力（%s PLAYBACK）================\n",
           PB_DEVICE);

    ret = snd_pcm_open(&pcm, PB_DEVICE, SND_PCM_STREAM_PLAYBACK, 0);
    if (ret < 0)
    {
        printf("  snd_pcm_open(PLAYBACK) 失败: %s\n", snd_strerror(ret));
        printf("  （可能被 media_main 占用？播放与采集是不同 substream，"
               "正常应能同时打开）\n");
        return;
    }
    printf("  snd_pcm_open 成功\n");

    snd_pcm_hw_params_alloca(&phw);
    if (0 > snd_pcm_hw_params_any(pcm, phw))
    {
        printf("  hw_params_any 失败\n");
        snd_pcm_close(pcm);
        return;
    }

    if (0 == snd_pcm_hw_params_get_rate_min(phw, &rate_min, &dir))
    {
        printf("  采样率范围 : %u .. ", rate_min);
    }
    if (0 == snd_pcm_hw_params_get_rate_max(phw, &rate_max, &dir))
    {
        printf("%u Hz\n", rate_max);
    }

    if (0 == snd_pcm_hw_params_get_channels_min(phw, &ch_min))
    {
        printf("  声道范围   : %u .. ", ch_min);
    }
    if (0 == snd_pcm_hw_params_get_channels_max(phw, &ch_max))
    {
        printf("%u\n", ch_max);
    }

    printf("  建议参数   : 16000Hz / 2ch / S16_LE / period=320 / buffer=1280\n");
    printf("               （与采集侧同参数，便于 AEC 直接对齐）\n");

    snd_pcm_close(pcm);

    return;
}

int main(void)
{
    printf("==== ALSA 播放侧侦察（★ 本工具不播放任何声音）====\n");

    probe_mixer();
    probe_pcm();

    printf("\n==== 完成 ====\n");

    return 0;
}
