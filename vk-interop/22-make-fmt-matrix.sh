#!/bin/bash
# 生成像素格式 / 色域测试矩阵（1080p 基准，4s）
# 覆盖：NV12(420p) / P010(420p10) / YUV444 / YUV422 / RGB(gbrp) × 色域(tv/pc/bt709/bt2020PQ/HLG标签/unknown)
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set -x
FF=./prefix/bin/ffmpeg.exe
BASE=matrix/hevc_1080p.mkv
OUT=matrix/fmt
mkdir -p "$OUT"
D=4

COMMON="-hide_banner -y -t $D"

# 1) NV12 8bit bt709 有限范围（最常见硬解输出）
$FF $COMMON -i "$BASE" -vf "format=yuv420p" -c:v hevc_nvenc -profile:v main -pix_fmt yuv420p \
  -color_range tv -colorspace bt709 -color_primaries bt709 -color_trc bt709 -b:v 10M "$OUT/nv12_bt709_tv.mkv"

# 2) NV12 8bit bt709 全范围（JFIF full range）
$FF $COMMON -i "$BASE" -vf "format=yuv420p" -c:v hevc_nvenc -profile:v main -pix_fmt yuv420p \
  -color_range pc -colorspace bt709 -color_primaries bt709 -color_trc bt709 -b:v 10M "$OUT/nv12_bt709_pc.mkv"

# 3) P010 10bit bt709
$FF $COMMON -i "$BASE" -vf "format=yuv420p10le" -c:v hevc_nvenc -profile:v main10 -pix_fmt yuv420p10le \
  -color_range tv -colorspace bt709 -color_primaries bt709 -color_trc bt709 -b:v 12M "$OUT/p010_bt709_tv.mkv"

# 4) YUV444 8bit bt709（本机 nvenc 只暴露 main/main10，444 走 ffv1 无损，软解）
$FF $COMMON -i "$BASE" -vf "format=yuv444p" -c:v ffv1 -level 3 -pix_fmt yuv444p \
  -color_range tv -colorspace bt709 -color_primaries bt709 -color_trc bt709 "$OUT/yuv444_bt709_tv.mkv"

# 5) YUV444 10bit bt709
$FF $COMMON -i "$BASE" -vf "format=yuv444p10le" -c:v ffv1 -level 3 -pix_fmt yuv444p10le \
  -color_range tv -colorspace bt709 -color_primaries bt709 -color_trc bt709 "$OUT/yuv44410_bt709_tv.mkv"

# 6) YUV422 10bit（nvenc 不支持 422，用 ffv1 无损）
$FF $COMMON -i "$BASE" -vf "format=yuv422p10le" -c:v ffv1 -level 3 -pix_fmt yuv422p10le \
  -color_range tv -colorspace bt709 -color_primaries bt709 -color_trc bt709 "$OUT/yuv42210_bt709_tv.mkv"

# 7) RGB(gbrp) 无损 ffv1，bt709 矩阵
$FF $COMMON -i "$BASE" -vf "scale=out_color_matrix=bt709:out_range=pc,format=gbrp" -c:v ffv1 -level 3 -pix_fmt gbrp \
  -color_range pc -colorspace rgb -color_primaries bt709 -color_trc iec61966-2-1 "$OUT/rgb_gbrp_bt709.mkv"

# 8) P010 10bit BT2020 + PQ（真 HDR10，从 4K HDR 源缩到 1080p，不做色调映射）
$FF $COMMON -i "/e/code/dlssg-vfi/测试数据/hdr10.mkv" -vf "scale=1920:-2:flags=lanczos,format=yuv420p10le" -c:v hevc_nvenc -profile:v main10 \
  -pix_fmt yuv420p10le -color_range tv -colorspace bt2020nc -color_primaries bt2020 -color_trc smpte2084 -b:v 16M "$OUT/p010_bt2020_pq.mkv"

# 9) 同上但只改标签为 HLG（测试标签/曲线不匹配时的处理，非真实 HLG 转换）
$FF -hide_banner -y -i "$OUT/p010_bt2020_pq.mkv" -c copy -color_trc arib_std_b67 "$OUT/p010_bt2020_hlg_tag.mkv"

# 10) 色域标签 unknown（沿用 output3 的情况）
$FF $COMMON -i "$BASE" -vf "format=yuv420p10le" -c:v hevc_nvenc -profile:v main10 -pix_fmt yuv420p10le \
  -color_range tv -colorspace unknown -color_primaries unknown -color_trc unknown -b:v 12M "$OUT/p010_unknown_tags.mkv"

ls -1 "$OUT"
