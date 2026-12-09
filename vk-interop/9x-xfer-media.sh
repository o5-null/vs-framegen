#!/usr/bin/env bash
# 9x-xfer-media.sh —— 生成传输矩阵测试素材（1280x720 / 30 帧 / 带运动与色条）
#
# 每个素材：testsrc2 0.5s + smptebars 0.5s 拼接，保证颜色多样且有运动。
# 编码尽量无损并保留源像素格式；无法保留的格式用 rawvideo 存原始像素。
# 生成后把每个文件的实际 pix_fmt 写入 media/pixfmt.tsv。
set -e

cd "$(dirname "$0")"
source ./env.sh

MEDIA=results/xfer/media
mkdir -p "$MEDIA"
W=1280
H=720
R=30

# 拼一个 1 秒（30 帧）的 lavfi 源，指定格式
src() {
    local fmt=$1
    echo "testsrc2=s=${W}x${H}:r=${R}:d=0.5,format=${fmt}[a];\
smptebars=s=${W}x${H}:r=${R}:d=0.5,format=${fmt}[b];[a][b]concat=n=2:v=1:a=0"
}

# mk <outfile> <pix_fmt> <encoder> [extra args...]
mk() {
    local out=$1 fmt=$2 enc=$3
    shift 3
    log "生成 $out ($fmt / $enc)"
    ffmpeg -hide_banner -loglevel error -y -f lavfi -i "$(src "$fmt")" \
        -c:v "$enc" -pix_fmt "$fmt" "$@" -t 1 "$MEDIA/$out"
}

# --- 8bit 420：NVENC 两种编码（RTX 3080 无 AV1 编码器）---
mk nv12_h264_nvenc.mkv yuv420p h264_nvenc -b:v 4M
mk nv12_hevc_nvenc.mkv yuv420p hevc_nvenc -b:v 4M

# --- 10bit 420：P010 ---
mk p010_hevc_nvenc.mkv yuv420p10le hevc_nvenc -b:v 6M

# --- 444：HEVC 可硬件解码（Vulkan 解码器会选 nv24）---
mk yuv444p_hevc_nvenc.mkv   yuv444p   hevc_nvenc -b:v 6M
mk yuv444p10_hevc_nvenc.mkv yuv444p10le hevc_nvenc -b:v 8M

# --- 444 lossless（软件解码参考）---
mk yuv444p_ffv1.mkv   yuv444p   ffv1 -level 3
mk yuv444p10_ffv1.mkv yuv444p10le ffv1 -level 3

# --- RGB：能保留格式的无损编码 ---
mk gbrp_h264_nvenc.mkv gbrp h264_nvenc -b:v 6M
mk gbrp_ffvhuff.mkv    gbrp ffvhuff
mk bgra_ffv1.mkv       bgra ffv1 -level 3

# --- RGB：本构建没有无损视频编码器能保留 x2bgr10le，改用 gbrp10le 作 10bit RGB ---
mk gbrp10_ffv1.mkv     gbrp10le ffv1 -level 3

# --- RGB：rgba 只有 rawvideo 能保留，存 .nut ---
mk rgba_rawvideo.nut    rgba     rawvideo

# --- 记录实际像素格式 ---
log "记录实际 pix_fmt"
{
    printf "file\tcodec\twidth\theight\tpix_fmt\n"
    for f in "$MEDIA"/*.mkv "$MEDIA"/*.nut; do
        [ -e "$f" ] || continue
        ffprobe -v error -select_streams v:0 \
            -show_entries stream=codec_name,pix_fmt,width,height \
            -of csv=p=0 "$f" | awk -v n="$(basename "$f")" -F, \
            '{printf "%s\t%s\t%s\t%s\t%s\n", n, $1, $2, $3, $4}'
    done
} > "$MEDIA/pixfmt.tsv"

log "完成，清单："
cat "$MEDIA/pixfmt.tsv"
