#!/usr/bin/env bash
# 重建（含 warning 修正）并验证两条链路：
#   A: nvdec(cuda) -> d3d11vpp -> Vulkan VO   （warning 应消失）
#   B: --hwdec=d3d11va -> d3d11vpp -> Vulkan VO（尝试单次直传链路）
set -u
source /e/code/dlssg-vfi/vk-interop/env.sh
cd /e/code/dlssg-vfi/vk-interop/mpv-src
ninja -C build-interop || exit 1
cd /e/code/dlssg-vfi/vk-interop
MEDIA="/e/code/dlssg-vfi/测试数据/阿哈角色PV 1080p.mkv"

run() {
  local tag=$1; shift
  ./mpv-src/build-interop/mpv.exe --no-config --focus-on=never --no-audio --frames=120 \
    --vo=gpu-next --gpu-api=vulkan --vf=d3d11vpp=format=nv12 \
    --msg-level=all=v --log-file="mpv-fix-$tag.log" "$@" "$MEDIA"
  echo "== $tag exit=$? =="
  grep -nE "Derived a D3D11|No D3D11 video output|Could not derive|Using hardware decoding|HW-uploading|upload .*->|Cannot keep|failed to upload|Could not create|VO: \[" "mpv-fix-$tag.log" | head -20
}

run nvdec --hwdec=nvdec
run d3d11 --hwdec=d3d11va
