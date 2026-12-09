#!/usr/bin/env bash
# 解码帧能否直入 CUDA（逐格式），用 ffmpeg CLI 的 hwmap 做最小验证
cd /e/code/dlssg-vfi/vk-interop || exit 1
source ./env.sh >/dev/null 2>&1
M=results/xfer/media
for f in nv12_hevc_nvenc.mkv p010_hevc_nvenc.mkv yuv444p10_hevc_nvenc.mkv yuv444p_ffv1.mkv; do
  [ -f "$M/$f" ] || { echo "$f: 缺样本"; continue; }
  out=$(ffmpeg -v error -hwaccel vulkan -i "$M/$f" -frames:v 3 \
        -vf 'hwmap=derive_device=cuda' -f null - 2>&1 | tail -2 | tr '\n' ' ')
  echo "$f => ${out:-OK}"
done
