#!/usr/bin/env bash
# 软解 + d3d11vpp：验证 vpp 输出 d3d11 帧能否经新 transfer 直传 IMGFMT_VULKAN 进 VO
set -u
source /e/code/dlssg-vfi/vk-interop/env.sh
cd /e/code/dlssg-vfi/vk-interop
./mpv-src/build-interop/mpv.exe --no-config --focus-on=never --no-audio --frames=120 \
  --vo=gpu-next --gpu-api=vulkan --hwdec=no \
  --vf=d3d11vpp=format=nv12 --msg-level=all=v \
  --log-file=mpv-interop-swdc.log \
  "/e/code/dlssg-vfi/测试数据/阿哈角色PV 1080p.mkv"
echo "mpv exit=$?"
grep -nE "HW-uploading|upload .*->|Cannot keep|failed to upload|Could not create|Derived a D3D11|VO: \[|no support for this hw format|VOCTRL" mpv-interop-swdc.log | head -30
