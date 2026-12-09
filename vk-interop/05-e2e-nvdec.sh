#!/usr/bin/env bash
# 重新构建（仅 vf_d3d11vpp 改动，增量）并跑 nvdec + d3d11vpp + Vulkan VO 端到端
set -u
source /e/code/dlssg-vfi/vk-interop/env.sh
cd /e/code/dlssg-vfi/vk-interop/mpv-src
ninja -C build-interop || exit 1
cd /e/code/dlssg-vfi/vk-interop
./mpv-src/build-interop/mpv.exe --no-config --focus-on=never --no-audio --frames=120 \
  --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec \
  --vf=d3d11vpp=format=nv12 --msg-level=all=v \
  --log-file=mpv-interop-nvdec.log \
  "/e/code/dlssg-vfi/测试数据/阿哈角色PV 1080p.mkv"
echo "exit=$?"
grep -nE "Derived a D3D11|Cannot keep|failed to upload|Could not create|Using hardware decoding|HW-uploading|upload .*->|\[d3d11vpp\]|Loading failed|no D3D11 video output|separate device" mpv-interop-nvdec.log | head -40
