#!/bin/bash
# 跑 vsgpu 上传滤镜：检查是否产出 IMGFMT_VULKAN 帧且 VO 直接采样（无 HW-downloading）
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
LOG=/e/code/dlssg-vfi/vk-interop/mpv-vsgpu.log
rm -f /e/code/dlssg-vfi/vk-interop/shot-vsgpu.png
./mpv-src/build-interop/mpv.exe "/e/code/dlssg-vfi/测试数据/阿哈角色PV 1080p.mkv" \
  --no-config --focus-on=never --geometry=4000:3000 --no-border --vo=gpu-next --gpu-api=vulkan --hwdec=no --no-audio --frames=60 \
  --vf=vsgpu --screenshot-dir="/e/code/dlssg-vfi/vk-interop" \
  --screenshot-format=png --screenshot-template=shot-vsgpu -v > "$LOG" 2>&1
echo "rc=$?"
grep -E '\[vf\]|vsgpu|HW-downloading|vulkan' "$LOG" | tail -25
ls -l /e/code/dlssg-vfi/vk-interop/shot-vsgpu.png 2>/dev/null
