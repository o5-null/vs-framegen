#!/bin/bash
# 用不同帧数定位退出时段错误的最小复现
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
for n in 120 120 240; do
  ./mpv-src/build-interop/mpv.exe "/e/code/dlssg-vfi/测试数据/阿哈角色PV 1080p.mkv" \
    --no-config --focus-on=never --vo=gpu-next --gpu-api=vulkan --hwdec=no --no-audio \
    --frames=$n --vf=vsgpu > /tmp/vsgpu-$n-$RANDOM.log 2>&1
  echo "frames=$n rc=$?"
done
