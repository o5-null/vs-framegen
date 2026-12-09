#!/bin/bash
# 单文件 vsgpu 快速验证：打印滤镜链路与输出格式
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
file="${1:-matrix/fmt/nv12_bt709_tv.mkv}"
hw="${2:-no}"
./mpv-src/build-interop/mpv.exe "$file" --no-config --focus-on=never --vo=gpu-next --gpu-api=vulkan \
  --hwdec="$hw" --no-audio --length=2 --vf=vsgpu -v > results/t420.log 2>&1
echo "rc=$?"
grep -E '\[vsgpu\]|\[vf\] \[out\]|VO: \[gpu|HW-downloading' results/t420.log | head -8
