#!/bin/bash
# 探测 HDR 素材与矩阵素材的像素格式/色域/传输曲线
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
probe() {
  ./prefix/bin/ffprobe.exe -v error -select_streams v:0 -show_entries \
    stream=codec_name,profile,width,height,pix_fmt,color_range,color_space,color_transfer,color_primaries,r_frame_rate \
    -of default=noprint_wrappers=1 "$1" | tr '\n' ' '
  echo
}
echo "== hdr 素材"
for f in /e/code/dlssg-vfi/测试数据/hdr/*; do
  echo -n "$(basename "$f"): "; probe "$f"
done
echo "== 矩阵样本"
for f in matrix/h264_1080p.mkv matrix/hevc_1080p10bit.mkv matrix/av1_1080p.webm; do
  echo -n "$(basename "$f"): "; probe "$f"
done
