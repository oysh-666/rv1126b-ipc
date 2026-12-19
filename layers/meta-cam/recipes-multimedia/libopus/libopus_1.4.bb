# ==================================================================
# libopus 1.4 —— Opus 音频编解码器（RFC 6716）
# ==================================================================
#
# ★ 为什么用 Opus 而不是 G711（音频编码选型的理由）
#
#   本项目关卡 10 要做 WebRTC 双向音频，Opus 是【必选】而非可选：
#
#   | 维度        | G711A      | Opus        |
#   |-------------|------------|-------------|
#   | 码率@16k    | 128 kbps   | 24~40 kbps  |  ← 低 3~5 倍
#   | 音质        | 一般       | 好得多      |
#   | 丢包隐藏PLC | ✗ 无       | ✓ 有        |  ← ★ 弱网关键
#   | 延迟可调    | 固定       | 2.5~60ms    |
#   | Chrome 支持 | 需额外协商 | 默认首选    |
#
#   ★★ 其中【PLC（Packet Loss Concealment）】是最重要的：
#      G711 丢一个包 = 直接爆音（因为它是纯 PCM 压缩，无帧间预测）；
#      Opus 丢包时可以靠前一帧"外推"出一个近似波形 → 听感平滑得多。
#      移动网络必然丢包，这一条基本决定了必须用 Opus。
#
#   ★ 另：RV1126B【没有音频硬件编码器】（实测确认），
#     所以 Opus 是纯软件编码 —— 16kHz 单声道在 A7 核上开销很小。
#
# ★ 源码来源与集成方式
#
#   源码放在本项目【自己】的 `sources/opus/`（不是 SDK 的外部路径），
#   用 `externalsrc` 引入 —— 与 libsrtp / mpp / linux-rga 完全一致。
#   → 项目自包含：拷走整个 rv1126b-ipc 目录就能构建，不依赖 SDK 残留物。
#
# ★ 为什么不直接用 meta-oe 里的 libopus
#
#   与 libsrtp 同样的理由：不引入额外 layer 依赖，完全自主可控。
#   照 meta-cam 里已有的 recipe 惯例写完整 recipe。
#
# ★ 不写 SRC_URI / SRCREV / S：
#   externalsrc.bbclass 会覆盖三者 —— SRC_URI 收窄为本地 file:// 项、
#   S 强制改为 EXTERNALSRC、B 改为 EXTERNALSRC_BUILD。
#   留着 SRCREV 会让 bb.fetch.get_hashvalue 去解析 git 版本。

SUMMARY = "Opus interactive audio codec (RFC 6716)"
DESCRIPTION = "Opus is a lossy audio coding format designed for interactive \
speech and music transmission over the Internet. It combines SILK \
(speech-oriented linear prediction) and CELT (music-oriented MDCT)."
HOMEPAGE = "https://opus-codec.org/"
SECTION = "libs"
LICENSE = "BSD-3-Clause"
# ★ md5 必须用【实测值】：tar xzf 后 `md5sum COPYING` 得来，
#   ⚠️ 不能凭印象写（我第一版就是猜的，是错的）。
#   BitBake 会校验，写错会直接报 "LIC_FILES_CHKSUM 不匹配" 并中止。
LIC_FILES_CHKSUM = "file://COPYING;md5=e304cdf74c2a1b0a33a5084c128a23a3"

inherit externalsrc
EXTERNALSRC = "${TOPDIR}/../sources/opus"
EXTERNALSRC_BUILD = "${WORKDIR}/build"

inherit autotools pkgconfig

# ★ tarball 已 bootstrap（含 configure / Makefile.in），
#   所以【不需要】autoreconf —— 省一轮构建时间。
#   ⚠️ 若将来换成 git clone（无 configure），必须加：
#      do_configure:prepend() { autoreconf -fvi }

# ==================================================================
# 编译选项 —— ★ 每一项都说明为什么
# ==================================================================
#
# ★★ 先讲一个【踩过的坑】：不加 `--without-NE10` 会构建失败
#
#   错误：`ERROR: QA Issue: ... configure-unsafe`
#   细节：config.log 里出现
#       cc1: warning: include location "/usr/include" is unsafe for
#                       cross-compilation [-Wpoison-system-directories]
#       ... -L/usr/lib -lNE10 -lm
#
#   ★ 根因：opus 的 configure 会【主动探测 NE10】（ARM NEON 加速数学库）。
#     我们的 sysroot 里没有 NE10 → 它 fallback 去查【宿主机】的
#     `/usr/include` 和 `/usr/lib` → 被 Yocto 的 poison-system-directories
#     检测到 → QA 直接判失败。
#
#   ★ 为什么【本来就不该用 NE10】：
#     RV1126B 是 4×Cortex-A7，**A7 没有 NEON**（NEON 从 A8/A9 才开始有，
#     且 A7 上即使有也是极弱的实现）。NE10 是为有 NEON 的核准备的。
#     → 显式关掉，避免无意义的探测和潜在的宿主机污染。
#
# ★ `--disable-rtcd`：关掉运行时 CPU 能力检测
#   rtcd = run-time CPU detection。它会尝试检测 NEON/EDSP 等能力，
#   同样会在 configure 阶段做宿主机探测。A7 上我们没有要检测的东西。
#
# ★ `--disable-intrinsics`：关掉 SIMD intrinsics 优化
#   我们既然没有 NEON，开着它只是多一堆编译分支。
#
# ★ `--enable-fixed-point`：用定点实现
#   A7 的 VFP 是【软浮点较重】的（相比 A53 的硬件浮点弱很多），
#   而音频编码是**逐采样点**的密集运算 → 定点实现快得多。
#   ⚠️ 注意：`--enable-fixed-point` 与 `--disable-float-api` 是【两件事】：
#      · fixed-point  = 内部运算用定点
#      · disable-float-api = 不导出 opus_encode_float() 等浮点 API
#   两者一起用 = 完全定点的编码器（这正是我们想要的）。
#   我们的调用方用 int16 PCM（`opus_encode`），不受影响。
#
# ★ `--disable-extra-programs` / `--disable-doc` / `--disable-static`
#   只要动态库。不要 opus_demo/opusenc/文档/静态库 —— 减体积。
EXTRA_OECONF = " \
    --enable-fixed-point \
    --disable-float-api \
    --without-NE10 \
    --disable-rtcd \
    --disable-intrinsics \
    --disable-extra-programs \
    --disable-doc \
    --disable-static \
"

# ★ 关于 PCM 采样率
#   我们采集用 16000 Hz（见关卡 10 设计），
#   而 Opus 【内部固定工作在 48kHz】（这是它的设计：所有输入都会被
#   重采样到 48kHz 做 MDCT，但 API 层支持 8/12/16/24/48k 输入）。
#   → 我们传 16000 给 opus_encoder_create，它内部处理，无需我们重采样。
#   ⚠️ 但 RTP 时间戳用的是【采样率 16000】，不是 48000 ——
#      这个区别很重要（见 rtp 音频打包的设计）。

PACKAGECONFIG ??= ""
# 可选：如果将来换到有 NEON 的平台（如 A53/A55），把 NE10 打开
# ⚠️ 打开前要先在 PACKAGECONFIG 里声明 ne10 依赖，并且确认 sysroot 里有 libNE10
PACKAGECONFIG[ne10] = "--with-NE10=${STAGING_DIR_TARGET}/usr,,libne10"
# 可选：有硬件浮点且运算量大的平台可以开浮点
PACKAGECONFIG[float] = "--enable-float-api,--disable-float-api"

# 并行编译（opus 源文件较多，提速）
PARALLEL_MAKE = "-j 8"
