# ==============================================================================
# ffmpeg_%.bbappend —— 本项目只保留「MP4 封装/解封装」所需的最小功能集
# ==============================================================================
#
# 需求来源：录像模块用 libavformat 写 fragmented MP4（流拷贝，不重编码），
#           回放模块用它读 MP4 并转 Annex-B。
#
# ★ 为什么要 bbappend 而不是新写 recipe：
#   poky 的 ffmpeg_6.1.3.bb 已处理了交叉编译、pkgconfig、pkg拆分等
#   一大堆琐事。我们只需要改 configure 参数，重写 recipe 是重复劳动
#   且容易在版本升级时失配。
#
# ★ 裁剪内容与理由见 files/ffmpeg-minimal.inc 的注释（那里记录了几个
#   实测踩过的坑，比如 muxer 用 "mp4" 而 demuxer 用 "mov" 的非对称）。
# ==============================================================================

FILESEXTRAPATHS:prepend := "${THISDIR}/files:"

SRC_URI += "file://ffmpeg-minimal.inc"

# ---- 强制重新 configure ----
# ★ 这个 .inc 是【被 include 进来】而不是作为 patch 的，所以 yocto 的
#   依赖追踪看不到它 —— 改了它，bitbake 不会自动重新 configure ffmpeg。
#   显式声明 file-checksums 让依赖生效（与 SRC_URI 里的 file:// 对应）。
do_configure[file-checksums] += "${THISDIR}/files/ffmpeg-minimal.inc:True"

# ---- 应用裁剪 ----
# 用 :prepend 让我们的 --disable-everything 在最前面生效，
# 这样 recipe 里后续的 ${@bb.utils.contains('PACKAGECONFIG', ...)} 展开的
# --enable-xxx 仍会追加在后 —— 但那些我们不需要的（如 alsa）已在下面关掉。
EXTRA_OECONF:prepend = " \
    ${FFMPEG_DISABLE_COMPONENTS} \
    ${FFMPEG_MINIMAL_ENABLE} \
"

include ${THISDIR}/files/ffmpeg-minimal.inc

# ---- 依次关掉不需要的 PACKAGECONFIG 项 ----
# ★ 必须逐个 append 而不是直接赋值：recipe 里的 PACKAGECONFIG ??= 只在
#   未定义时生效，而 :remove 会在解析顺序上产生不确定性。
PACKAGECONFIG:remove = " \
    ${FFMPEG_DISABLE_DEPS} \
    x264 \
    x265 \
    vpx \
    mp3lame \
    libvorbis \
    speex \
    fdk-aac \
    gsm \
    jack \
    sdl2 \
    vaapi \
    vdpau \
    xcb \
    xv \
    v4l2 \
    srt \
    mfx \
"

# ---- 体积优化 ----
# 说明：FFmpeg 的 -O2 由配方继承的 CFLAGS 决定，这里只额外关掉
# 调试符号与汇编优化之外的东西。
# ★ --disable-doc 已经在 recipe 里，无需重复。
EXTRA_OECONF:append = " --disable-debug --disable-doc --disable-htmlpages"

# ★ 注意：不能加 --disable-asm。本平台是 aarch64，FFmpeg 的 NEON
#   优化对色彩空间转换、位流解析有明显加速，关掉得不偿失。
