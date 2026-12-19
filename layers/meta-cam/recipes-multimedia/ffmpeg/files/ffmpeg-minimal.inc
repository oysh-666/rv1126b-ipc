# ==============================================================================
# FFmpeg 裁剪配置（cam 项目专用）
# ==============================================================================
#
# 目标：只保留【写 MP4 录像】与【读 MP4 回放】所需的最小功能集。
#
# 为什么必须裁剪：
#   FFmpeg 默认全功能编译（含 libx264/x265/vpx/avfilter/sdl2…）后
#   libavcodec + libavformat + 依赖会膨胀到几十 MB。而 rootfs 是
#   squashfs 只读镜像，体积直接进固件。
#
# 本项目的实际需求（很窄）：
#   ① 录像：H.264/H.265 Annex-B 码流 → fragmented MP4（不重编码，只封装）
#      → 需要 mp4 muxer + file 协议 + h264/hevc 解析器
#   ② 回放：MP4 → Annex-B
#      → 需要 mov demuxer + h264_mp4toannexb BSF
#   ③ 都是【流拷贝】，不需要任何编解码器（我们用自己的硬件编码器）
#
# ★ 踩过的坑（旧项目实测，逐条都是真金白银）：
#   1. PROTOCOLS 必须含 "file"：否则 avio_open 打不开本地文件，
#      而 avformat_alloc_output_context2 不会报错 —— 表现为写文件静默失败。
#   2. MUXERS 用 "mp4" 不是 "mov"：mov 与 mp4 在 FFmpeg 里是同一个 muxer
#      （movenc），但 configure 只认 "mp4"。
#      ★ 而 DEMUXERS 反过来要用 "mov" —— 因为 demuxer 名字是 mov。
#      这一处非对称极易写错，写错了 configure 静默忽略该选项。
#   3. BSFS 必须显式含 "h264_mp4toannexb"：回放要把 MP4 的 AVCC 格式
#      转成 Annex-B，否则解析出的码流没有起始码。
#      同理 "hevc_mp4toannexb" 给 H.265。
#   4. 改本文件后必须 `bitbake -c cleansstate ffmpeg` 强制重新 configure：
#      否则 build 目录里的 config.mak 是旧的，改动不生效。
#   5. --disable-everything 之后逐个 --enable-xxx 白名单，
#      比"默认开+逐个关"更可靠 —— 前者不会因为上游加了新组件而悄悄变大。
#
# 用法：本文件由 ../ffmpeg_%.bbappend 通过 EXTRA_OECONF 引入。
# ==============================================================================

# ---- 组件开关：只留 avformat/avcodec/avutil，砍掉 avdevice/avfilter/swscale ----
# avfilter 是滤镜框架，我们不做滤镜（OSD 走软件叠加或用编码器的 OSD）
FFMPEG_DISABLE_COMPONENTS = " \
    --disable-avdevice \
    --disable-avfilter \
    --disable-swscale \
    --disable-swresample \
    --disable-postproc \
"

# ---- 清空默认，再逐个白名单 ----
# ★ 用 --disable-everything 起手：它关掉所有 muxer/demuxer/codec/parser/bsf/protocol，
#   之后的 --enable-xxx 才是唯一来源。这样即使 FFmpeg 版本升级新增了组件，
#   也不会悄悄混进固件。
FFMPEG_MINIMAL_ENABLE = " \
    --disable-everything \
    \
    --enable-muxer=mp4 \
    --enable-muxer=mov \
    --enable-demuxer=mov \
    --enable-demuxer=h264 \
    --enable-demuxer=hevc \
    \
    --enable-parser=h264 \
    --enable-parser=hevc \
    \
    --enable-bsf=h264_mp4toannexb \
    --enable-bsf=hevc_mp4toannexb \
    --enable-bsf=aac_adtstoasc \
    \
    --enable-protocol=file \
    --enable-protocol=pipe \
    \
    --enable-encoder=copy \
    --enable-decoder=copy \
"

# ---- 关掉不需要的外部依赖 ----
# alsa：我们用自己的 ALSA 采集，不经过 FFmpeg
# theora/bzlib/lzma/zlib：与我们无关
# x11/xcb/xv/sdl2：无显示
# openssl：不需要 FFmpeg 的网络能力（不用 rtsp/http 协议）
FFMPEG_DISABLE_DEPS = " \
    alsa \
    bzlib \
    lzma \
    theora \
    zlib \
    gpl \
    avdevice \
    avfilter \
    swscale \
    postproc \
"
