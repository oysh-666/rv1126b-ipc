#!/usr/bin/env python3
# ============================================================================
# analyze_noise.py —— 原始 PCM 噪声频谱分析（主机侧，★ 零依赖）
# ============================================================================
#
# ★ 为什么要有这个工具（而不是在板子上算）：
#
#   板子上能算的只有 RMS / 峰值 / 过零率。
#   而本项目的过零率估算给出了 **639 Hz**（中频），
#   用户的口述却是"**嘶嘶**声"（高频）—— 两者矛盾。
#
#   ⚠️ 过零率对【宽带噪声】本来就不可靠：
#      它偏重能量最大的那个分量，而"嘶嘶声"是宽带高频，
#      能量分散在很多频率上 → 过零率给不出正确的"主频"。
#
#   ★ 要真正区分：
#       · 低频哼声（50/100Hz，电源/接地问题）
#       · 宽带"嘶嘶"（高频，麦克风/codec 噪声）
#       · 中频谐振（机械/结构问题）
#     **必须看频谱**。板子上没有 numpy，所以录 PCM 回主机算。
#
# ★★ 为什么是纯 Python（不用 numpy）：
#   实测本机 `pip3 install numpy` 卡在网络（下载不下来）。
#   分析工具是排障的关键路径 —— **不能因为装不上库就用不了**，
#   所以这里自己实现了 radix-2 FFT。
#
#   性能：1024 点 FFT × 200 窗 ≈ 2~4 秒（纯 Python）
#         —— 一次性分析完全够用，不值得为它引入依赖。
#
# ============================ 用法 ============================
#
#   python3 analyze_noise.py /tmp/noise_pga14.pcm
#   python3 analyze_noise.py --compare /tmp/noise_pga14.pcm /tmp/noise_pga10.pcm
#
# ⚠️ 输入格式（与 audio_noise_probe dump 模式一致）：
#     raw S16_LE, 16000 Hz, 2 声道（interleaved，未分流）
#
# ============================================================================

import sys
import os
import math
import array

SAMPLE_RATE = 16000
CHANNELS    = 2
MIC_SLOT    = 1          # ★ 麦克风在 slot1（实测）；slot0 是线路/悬空
REF_SLOT    = 0

NFFT        = 1024       # FFT 点数 → 频率分辨率 15.625 Hz
MAX_SEGS    = 200        # ★ 限制窗数 —— 纯 Python 下控制耗时（够稳了）


# ============================================================================
# 读 PCM
# ============================================================================

def read_pcm(path):
    """
    读原始 interleaved S16_LE 立体声

    ★ 返回两个独立 list（左/右），后续不用再算交错下标
    """
    if not os.path.exists(path):
        raise FileNotFoundError(path)

    with open(path, 'rb') as f:
        raw = f.read()

    frame_bytes = 2 * CHANNELS
    n_frames = len(raw) // frame_bytes

    remainder = len(raw) % frame_bytes
    if remainder != 0:
        print(f"  ⚠️ 文件长度不是帧大小整数倍，尾部 {remainder} 字节被忽略")

    # ★ array('h') = signed short —— 比 struct.unpack 快得多
    samples = array.array('h')
    samples.frombytes(raw[:n_frames * frame_bytes])

    return samples[0::2], samples[1::2], n_frames


# ============================================================================
# FFT（radix-2，迭代 + 位反转）
# ============================================================================

def fft(re, im):
    """
    原地 radix-2 FFT

    ★ 为什么自己写而不等 numpy：
      本机 pip 装不上 numpy（网络受限），而分析工具是排障关键路径。
      1024 点纯 Python 约 5ms，200 窗 ≈ 1 秒，完全够用。

    ⚠️ 长度必须是 2 的幂（调用方保证）
    """
    n = len(re)
    if n & (n - 1):
        raise ValueError(f"FFT 长度必须是 2 的幂，实际 {n}")

    # ---- 位反转置换 ----
    j = 0
    for i in range(1, n):
        bit = n >> 1
        while j & bit:
            j ^= bit
            bit >>= 1
        j |= bit
        if i < j:
            re[i], re[j] = re[j], re[i]
            im[i], im[j] = im[j], im[i]

    # ---- 蝶形 ----
    length = 2
    while length <= n:
        ang  = -2.0 * math.pi / length
        wr   = math.cos(ang)
        wi   = math.sin(ang)
        half = length >> 1

        for i in range(0, n, length):
            cr, ci = 1.0, 0.0
            for k in range(i, i + half):
                ur = re[k]
                ui = im[k]
                vr = re[k + half] * cr - im[k + half] * ci
                vi = re[k + half] * ci + im[k + half] * cr

                re[k]        = ur + vr
                im[k]        = ui + vi
                re[k + half] = ur - vr
                im[k + half] = ui - vi

                ncr = cr * wr - ci * wi
                ci  = cr * wi + ci * wr
                cr  = ncr

        length <<= 1


# 预计算 Hann 窗
_HANN = [0.5 - 0.5 * math.cos(2.0 * math.pi * i / (NFFT - 1))
         for i in range(NFFT)]
_HANN_POWER = sum(w * w for w in _HANN)


# ============================================================================
# 前导静音检测（★ 必须先做，否则后面的结论全错）
# ============================================================================

def skip_leading_silence(seq, thresh=4, min_run=8, win=320, max_skip_sec=2.0):
    """
    跳过开头的【连续零样本段】

    ★★ 为什么必须有这一步 —— 实测踩过的坑：

       录出的 PCM 前 **15 个窗（300ms）全是 0**，导致：
         · p05 "噪声底" = -75 dBFS（其实是被零拉低的）
         · 算出的 SNR = **57 dB**（看起来完美）
         · 谱质心 = **16 Hz**、平坦度 = **0.0000**

       ⚠️ 如果没发现这个，我会得出"底噪很小、不用处理"的完全错误结论。

    ★ 根因：**硬件启动静音期**。
      `snd_pcm_start()` 之后，DMA/codec 大约需要 **~500ms**
      才输出有效数据（前 300~500ms 读到全 0）。
      这是平台特性，**不是采集代码的 bug**。

    ★ 为什么不直接固定跳前 N 个样本：
      不同平台/固件的唤醒时间不同，写死会又踩坑。
      这里用【实际检测】—— 找到第一个非零窗作为起点。

    @param thresh     一个窗内≤thresh 个非零样本就算"静音窗"
    @param min_run    需要连续多少个静音窗才判定为"前导"（防误判）
    @param max_skip_sec  最多跳多少秒（防止全是零时无限跳）

    @return (起点样本下标, 跳过的窗数)
    """
    n_win = len(seq) // win
    max_win = int(max_skip_sec * SAMPLE_RATE / win)
    limit = min(n_win, max_win)

    run = 0
    for i in range(limit):
        seg = seq[i * win:(i + 1) * win]
        nz = sum(1 for v in seg if v != 0)

        if nz <= thresh:
            run += 1
        else:
            if run >= min_run:
                return i * win, run
            run = 0            # ★ 不连续 → 重置（这不是"前导"静音）

    # 全是静音窗（异常）—— 返回 0，交给上层报错
    if run >= min_run and run >= n_win:
        return 0, 0
    return 0, 0


def welch_psd(sig):
    """
    Welch 平均周期图 —— 返回单边功率谱（长度 NFFT/2+1）

    ★ 为什么要 Welch 平均而不是单个 FFT：
      单个 FFT 的频谱方差极大（噪声看起来像随机尖刺），
      **平均多个窗后噪声底才会变平**，真实谱线才凸显。
      这正是区分"宽带噪声"（平底）与"单频干扰"（尖峰）的关键。

    ★ 重叠 50% —— 标准 Welch 做法，同样的数据换更低方差
    """
    n_sig = len(sig)
    if n_sig < NFFT:
        return None, 0

    step = NFFT // 2
    n_seg = (n_sig - NFFT) // step + 1
    if n_seg < 1:
        return None, 0

    # ★ 限制窗数：纯 Python 下控制耗时；均匀抽样覆盖整段
    use_step = 1
    if n_seg > MAX_SEGS:
        use_step = n_seg // MAX_SEGS + 1

    half = NFFT // 2 + 1
    psd  = [0.0] * half
    used = 0

    for s in range(0, n_seg, use_step):
        base = s * step
        re = [0.0] * NFFT
        im = [0.0] * NFFT

        for i in range(NFFT):
            re[i] = sig[base + i] * _HANN[i]

        fft(re, im)

        for k in range(half):
            p = (re[k] * re[k] + im[k] * im[k]) / _HANN_POWER
            if 0 < k < half - 1:
                p *= 2.0            # 单边谱补偿
            psd[k] += p

        used += 1

    if used == 0:
        return None, 0

    for k in range(half):
        psd[k] /= used

    return psd, used


# ============================================================================
# 频谱特征
# ============================================================================

def spectral_centroid(psd):
    """谱质心 —— 能量的重心频率。宽带高频噪声质心高，低频哼声质心低"""
    total = 0.0
    wsum  = 0.0
    df = SAMPLE_RATE / NFFT

    for k in range(1, len(psd)):
        total += psd[k]
        wsum  += (k * df) * psd[k]

    if total <= 0.0:
        return 0.0
    return wsum / total


def spectral_flatness(psd):
    """
    谱平坦度（几何均值 / 算术均值）

    ★★ 区分噪声类型的**关键指标**：
      · 接近 1.0  → 频谱平坦 = **宽带噪声**（嘶嘶/沙沙声）
      · 接近 0.0  → 频谱有尖峰 = **单频/窄带干扰**（哼声、啸叫、时钟耦合）
    """
    vals = [p for p in psd[1:] if p > 0.0]
    if not vals:
        return 0.0

    log_sum = 0.0
    for v in vals:
        log_sum += math.log(v)
    geo = math.exp(log_sum / len(vals))

    ari = sum(vals) / len(vals)
    if ari <= 0.0:
        return 0.0
    return geo / ari


def band_energy(psd):
    """分频段能量占比 —— 判断"嗡嗡"还是"嘶嘶"最直接"""
    df = SAMPLE_RATE / NFFT
    bands = [
        ('20-100Hz  (电源哼声)', 20, 100),
        ('100-500Hz',            100, 500),
        ('500-2kHz',             500, 2000),
        ('2k-4kHz   (嘶嘶主区)', 2000, 4000),
        ('4k-8kHz   (嘶嘶)',     4000, 8000),
    ]

    total = sum(psd[1:])
    if total <= 0.0:
        return {}

    out = {}
    for name, lo, hi in bands:
        k_lo = max(1, int(lo / df))
        k_hi = min(len(psd) - 1, int(hi / df))
        s = 0.0
        for k in range(k_lo, k_hi + 1):
            s += psd[k]
        out[name] = 100.0 * s / total

    return out


def find_peaks(psd, n_peak=5, min_hz=40.0):
    """找最突出的谱峰（识别窄带干扰）"""
    df = SAMPLE_RATE / NFFT
    k_min = max(1, int(min_hz / df))

    idx = []
    for k in range(k_min + 1, len(psd) - 1):
        if psd[k] > psd[k - 1] and psd[k] >= psd[k + 1]:
            idx.append(k)

    if not idx:
        return []

    idx.sort(key=lambda k: -psd[k])

    out = []
    for k in idx:
        f = k * df
        if all(abs(f - fp[0]) > 100.0 for fp in out):
            out.append((f, psd[k]))
        if len(out) >= n_peak:
            break

    return out


# ============================================================================
# 分析
# ============================================================================

def to_dbfs(linear):
    if linear <= 0.0:
        return -120.0
    return 20.0 * math.log10(linear / 32768.0)


def rms_of(seq):
    if not seq:
        return 0.0
    s = 0.0
    for v in seq:
        s += float(v) * float(v)
    return math.sqrt(s / len(seq))


def analyze_file(path, show_detail=True):
    """分析单个 PCM 文件"""
    left, right, n_frames = read_pcm(path)

    # ★★ 先跳前导静音（硬件启动期）—— 否则所有统计都被零拉偏
    skip_n, skip_win = skip_leading_silence(right)

    if skip_n > 0:
        left  = left[skip_n:]
        right = right[skip_n:]
        n_frames = len(right)

    if n_frames < NFFT:
        print(f"  ❌ {path} 有效数据太少（{n_frames} 帧，跳过了 {skip_win} 个静音窗）")
        return None

    dur = n_frames / SAMPLE_RATE
    mic = right          # slot1
    ref = left           # slot0

    # ---- 去 DC ----
    mic_mean = sum(mic) / len(mic)
    ref_mean = sum(ref) / len(ref)
    mic_ac = [v - mic_mean for v in mic]
    ref_ac = [v - ref_mean for v in ref]

    res = {
        'path': path,
        'frames': n_frames,
        'duration': dur,
        'skipped_windows': skip_win,
        'mic_rms_dbfs': to_dbfs(rms_of(mic_ac)),
        'ref_rms_dbfs': to_dbfs(rms_of(ref_ac)),
        'mic_peak_dbfs': to_dbfs(max(abs(v) for v in mic)),
        'clipped': sum(1 for v in mic if abs(v) >= 32767),
        'mic_dc': mic_mean,
    }

    # ---- 分位数分离噪声段/语音段 ----
    win    = 320                    # 20ms
    n_win  = len(mic_ac) // win
    noise_sig = mic_ac

    if n_win > 4:
        levels = []
        for i in range(n_win):
            seg = mic_ac[i * win:(i + 1) * win]
            r = rms_of(seg)
            levels.append(20.0 * math.log10(max(r, 1e-9) / 32768.0))

        levels_sorted = sorted(levels)
        n = len(levels_sorted)
        p05 = levels_sorted[int(0.05 * (n - 1))]
        p75 = levels_sorted[int(0.75 * (n - 1))]
        p95 = levels_sorted[int(0.95 * (n - 1))]

        res['p05_dbfs'] = p05
        res['p75_dbfs'] = p75
        res['p95_dbfs'] = p95
        res['snr_p95']  = p95 - p05
        res['snr_p75']  = p75 - p05

        # ★ 只取"安静窗"做频谱 —— 看**纯噪声**，不被语音污染
        thresh = p05 + 3.0
        quiet = [i for i, lv in enumerate(levels) if lv <= thresh]

        if len(quiet) > 2:
            noise_sig = []
            for i in quiet[:60]:        # 限制窗数控制耗时
                noise_sig.extend(mic_ac[i * win:(i + 1) * win])
            res['quiet_windows'] = len(quiet)
        else:
            res['no_quiet_window'] = True

    # ---- 频谱 ----
    psd, n_seg = welch_psd(noise_sig)
    if psd is not None:
        res['centroid_hz'] = spectral_centroid(psd)
        res['flatness']    = spectral_flatness(psd)
        res['bands']       = band_energy(psd)
        res['peaks']       = find_peaks(psd)
        res['n_seg']       = n_seg

    if show_detail:
        print_analysis(res)

    return res


def print_analysis(r):
    print()
    print("=" * 72)
    print(f"  {os.path.basename(r['path'])}")
    print("=" * 72)
    print(f"  时长        : {r['duration']:.2f} 秒（{r['frames']} 帧）")
    if r.get('skipped_windows'):
        print(f"  ⚠️ 已跳过前 {r['skipped_windows']} 个静音窗"
              f"（{r['skipped_windows']*20} ms 硬件启动期）")
    print(f"  mic (slot{MIC_SLOT})  : RMS {r['mic_rms_dbfs']:7.1f} dBFS  "
          f"peak {r['mic_peak_dbfs']:7.1f} dBFS")
    print(f"  ref (slot{REF_SLOT})  : RMS {r['ref_rms_dbfs']:7.1f} dBFS")
    print(f"  DC 偏置     : {r['mic_dc']:8.2f}")
    print(f"  削波样本    : {r['clipped']}"
          + ("  <== 有削波！" if r['clipped'] > 0 else "  （无）"))

    if 'snr_p75' in r:
        print()
        print(f"  电平分布    : p05 {r['p05_dbfs']:7.1f} | "
              f"p75 {r['p75_dbfs']:7.1f} | p95 {r['p95_dbfs']:7.1f} dBFS")
        print(f"  SNR         : p95-p05 = {r['snr_p95']:5.1f} dB  |  "
              f"保守(p75-p05) = {r['snr_p75']:5.1f} dB")

    if 'centroid_hz' not in r:
        print("\n  ❌ 频谱分析失败（数据不足）")
        return

    tag = ""
    if r.get('no_quiet_window'):
        tag = "  ⚠️ 未找到安静窗，退化为全段"
    elif 'quiet_windows' in r:
        tag = f"  （用了 {r['quiet_windows']} 个安静窗）"

    print()
    print("  ── 噪声频谱" + tag + " ──")
    print(f"  谱质心      : {r['centroid_hz']:8.1f} Hz   "
          f"{'→ 偏低频' if r['centroid_hz'] < 800 else '→ 偏高频'}")

    if r['flatness'] > 0.15:
        ftxt = '→ **宽带噪声**（嘶嘶声特征）'
    elif r['flatness'] < 0.05:
        ftxt = '→ 有强窄带成分（单频干扰）'
    else:
        ftxt = '→ 介于两者之间'
    print(f"  谱平坦度    : {r['flatness']:8.4f}       {ftxt}")

    if r.get('bands'):
        print()
        print("  分频段能量占比:")
        for name, pct in r['bands'].items():
            bar  = '#' * int(pct / 2.0)
            mark = '  <== 主导' if pct > 30.0 else ''
            print(f"    {name:22s} {pct:5.1f}%  {bar}{mark}")

    if r.get('peaks'):
        print()
        print("  主要谱峰:")
        for f, _p in r['peaks']:
            print(f"    {f:8.1f} Hz")

    # ---- 结论 ----
    print()
    print("  ── 结论 ──")
    bands   = r.get('bands', {})
    low_hum = bands.get('20-100Hz  (电源哼声)', 0.0)
    high    = (bands.get('2k-4kHz   (嘶嘶主区)', 0.0) +
               bands.get('4k-8kHz   (嘶嘶)', 0.0))
    flat    = r['flatness']

    if low_hum > 20.0:
        print("    ⚠️ 20-100Hz 占比高 —— 可能是【电源哼声/接地问题】")
        print("       对策：查接地/屏蔽/电源滤波")
        print("       ⚠️ NS 降噪库对此【基本无效】（它是为宽带噪声设计的）")
    elif flat > 0.15 and high > 20.0:
        print("    ★ 宽带高频噪声 —— 典型的【麦克风/codec 固有噪声】")
        print("       ① 先查硬件（麦克风质量、接线、屏蔽）")
        print("       ② NS 降噪库**有效** —— 这类噪声正是它最擅长的")
    elif flat < 0.05 and r.get('peaks'):
        f0 = r['peaks'][0][0]
        print(f"    ★ 窄带干扰（主峰 {f0:.0f} Hz）—— 可能是时钟/开关电源耦合")
        print("       对策：查时钟走线/电源（NS 效果有限，需陷波滤波）")
    else:
        print("    混合型噪声 —— 请结合上面的分频段数据判断")

    print()


# ============================================================================
# 多档增益对比（★ 最关键的判据）
# ============================================================================

def compare(results):
    print()
    print("=" * 72)
    print("  多档增益对比  ——  SNR 是否随增益变化？")
    print("=" * 72)
    print()
    print(f"  {'文件':<22} {'micRMS':>8} {'p05':>8} {'p95':>8} "
          f"{'SNR(75)':>8} {'质心Hz':>8} {'平坦度':>8}")
    print("  " + "-" * 70)

    for r in results:
        if r is None:
            continue
        name = os.path.basename(r['path'])
        print(f"  {name:<22} {r['mic_rms_dbfs']:8.1f} "
              f"{r.get('p05_dbfs', float('nan')):8.1f} "
              f"{r.get('p95_dbfs', float('nan')):8.1f} "
              f"{r.get('snr_p75', float('nan')):8.1f} "
              f"{r.get('centroid_hz', float('nan')):8.0f} "
              f"{r.get('flatness', float('nan')):8.4f}")

    print()
    print("  ── 怎么读 ──")
    print("   · SNR 各档【基本一致】 → 模拟前端受限")
    print("       ⇒ 降增益/调音量都【改不了】音质，只能靠 NS 或改硬件")
    print("   · SNR 在高 PGA 下【明显更好】 → ADC 量化受限")
    print("       ⇒ 应加大 PGA、压低数字音量")
    print("   · 质心/平坦度各档不一致 → 噪声随增益【变了性质】")
    print("       ⇒ 可能同时存在多种噪声（如高增益时削波产生谐波）")
    print()


# ============================================================================
# main
# ============================================================================

def main():
    args = sys.argv[1:]

    if not args or args[0] in ('-h', '--help'):
        print(__doc__)
        return 0

    do_compare = False
    if args[0] == '--compare':
        do_compare = True
        args = args[1:]

    if not args:
        print("❌ 没有输入文件")
        return 1

    print()
    print("=" * 72)
    print("  噪声频谱分析（analyze_noise.py）★ 纯 Python，无第三方依赖")
    print("=" * 72)
    print(f"  输入格式 : raw S16_LE, {SAMPLE_RATE} Hz, {CHANNELS} 声道")
    print(f"  mic = slot{MIC_SLOT}   ref = slot{REF_SLOT}")
    print(f"  FFT      : {NFFT} 点（分辨率 {SAMPLE_RATE/NFFT:.2f} Hz）")

    results = []
    for path in args:
        try:
            r = analyze_file(path, show_detail=not do_compare)
        except FileNotFoundError:
            print(f"\n  ❌ 找不到文件：{path}")
            r = None
        except Exception as e:
            print(f"\n  ❌ 分析 {path} 失败：{type(e).__name__}: {e}")
            r = None
        results.append(r)

    if do_compare and len(results) > 1:
        compare(results)

    return 0


if __name__ == '__main__':
    sys.exit(main())
