#!/bin/sh
# =============================================================================
# prep_ds_payload.sh —— 在【开发机】上把 CDnet 序列预处理成小尺寸灰度帧
# =============================================================================
#
# 为什么需要这一步
# ---------------
# SDK 的 libmd_share.so 有【硬件绑定校验】（反汇编 move_detection_init 可见）：
#   ① 读 /proc/device-tree/compatible，找 "rockchip" / "Rockchip" / "RK30board"
#   ② 找不到则读 /sys/bus/nvmem/devices/rockchip-efuse0/nvmem（或 otp0/nvmem）
#      检查首 4 字节是否 "RK..."
# 两者都没有时 init 直接返回 NULL。
#
# 开发机（x86）上没有这两个路径，所以【必须】在真板子上跑。
# 为了把传输量降到最小，本脚本先在开发机上把 JPG 序列转成
# 【已下采样的小灰度帧】，板子上就只需读 16.9 KB/帧：
#
#   1700 帧 × 176×96 = 28 MB        ← 走这条路
#   1700 帧 × 360×240×1.5 = 220 MB  ← 直接传 NV12
#
# 用法
# ----
#   ./prep_ds_payload.sh <序列目录> <输出目录> [ds宽] [ds高]
#
#   ./prep_ds_payload.sh ~/datasets/cdnet/baseline/highway /tmp/payload_baseline
#
# 输出
# ----
#   <输出目录>/frames.raw     逐帧灰度，每帧 ds_w*ds_h 字节
#   <输出目录>/meta.txt       尺寸/帧数等元信息（板端脚本据此校验）
#
# ★ 为什么用 -sws_flags area 而不是默认的 bicubic：
#   area 就是"覆盖区域求均值"，等价于我们 RGA 用的 IM_INTERP_AVERAGE
#   （也是 motion_eval.c 里 downsample_box 的做法）。用 bicubic 会改变
#   高频纹理的方差，导致两套算法的阈值最优值都偏移，对比就失真了。
# =============================================================================

set -eu

if [ $# -lt 2 ]; then
    echo "usage: $0 <seq_dir> <out_dir> [ds_w] [ds_h]" >&2
    echo "  seq_dir 需含 input/in%06d.jpg" >&2
    exit 2
fi

SEQ_DIR=$1
OUT_DIR=$2
DS_W=${3:-176}
DS_H=${4:-96}

IN_PAT="$SEQ_DIR/input/in%06d.jpg"
if [ ! -f "$SEQ_DIR/input/in000001.jpg" ]; then
    echo "!! 找不到 $SEQ_DIR/input/in000001.jpg" >&2
    exit 3
fi

# SDK 算法要求下采样宽高为 16 的倍数，否则最右/最下块不处理
if [ $(( DS_W % 16 )) -ne 0 ] || [ $(( DS_H % 16 )) -ne 0 ]; then
    echo "⚠ ds=${DS_W}x${DS_H} 不是 16 的倍数 —— SDK 侧会跳过边缘块" >&2
fi

mkdir -p "$OUT_DIR"

# 源分辨率从第一帧读，顺便用于板端核对
SRC_W=$(ffprobe -v error -select_streams v:0 -show_entries stream=width \
        -of csv=p=0 "$SEQ_DIR/input/in000001.jpg")
SRC_H=$(ffprobe -v error -select_streams v:0 -show_entries stream=height \
        -of csv=p=0 "$SEQ_DIR/input/in000001.jpg")

echo "序列 : $SEQ_DIR"
echo "源尺寸: ${SRC_W}x${SRC_H}  ->  ${DS_W}x${DS_H}"

# -sws_flags area 在命令里要放在 -vf 之前才生效
ffmpeg -v error -y -sws_flags area -start_number 1 -i "$IN_PAT" \
       -vf "scale=${DS_W}:${DS_H}" -pix_fmt gray -f rawvideo \
       "$OUT_DIR/frames.raw"

FRAME_BYTES=$(( DS_W * DS_H ))
TOTAL_BYTES=$(stat -c %s "$OUT_DIR/frames.raw")
NFRAMES=$(( TOTAL_BYTES / FRAME_BYTES ))

if [ $(( TOTAL_BYTES % FRAME_BYTES )) -ne 0 ]; then
    echo "!! frames.raw 不是帧长的整数倍（$TOTAL_BYTES / $FRAME_BYTES），删除" >&2
    rm -f "$OUT_DIR/frames.raw"
    exit 4
fi

cat > "$OUT_DIR/meta.txt" <<EOF
src_w=$SRC_W
src_h=$SRC_H
ds_w=$DS_W
ds_h=$DS_H
frames=$NFRAMES
frame_bytes=$FRAME_BYTES
seq=$(basename "$SEQ_DIR")
EOF

echo "帧数 : $NFRAMES"
echo "大小 : $(( TOTAL_BYTES / 1024 / 1024 )) MB ($TOTAL_BYTES 字节)"
echo "输出 : $OUT_DIR/frames.raw + meta.txt"
