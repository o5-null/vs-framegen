#!/bin/bash
# lavfi 三种用法试错：让 vf 产出 vulkan 帧，看 VO 能否直接采样
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
F="/e/code/dlssg-vfi/测试数据/阿哈角色PV 1080p.mkv"
try() {
  local tag="$1" vf="$2"
  local log="/e/code/dlssg-vfi/vk-interop/mpv-lavfi-$tag.log"
  ./mpv-src/build-interop/mpv.exe "$F" --no-config --focus-on=never --vo=gpu-next --gpu-api=vulkan \
    --hwdec=no --no-audio --frames=30 --vf="$vf" --gpu-hwdec-interop=all -v > "$log" 2>&1
  echo "== $tag rc=$? vf=$vf"
  grep -E 'AVFilterGraph|lavfi|hwdownload|HW-downloading|Using hardware decoding|VO:|Error' "$log" | head -6
}
try derive 'lavfi=[hwupload=derive_device=vulkan]'
try fmt 'lavfi=[format=vulkan]'
try both 'lavfi=[format=vulkan,hwupload]'
