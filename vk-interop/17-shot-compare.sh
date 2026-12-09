#!/bin/bash
# 截图对比：vsgpu 输出 vs 直通（都走 VO Vulkan），确认画面一致
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
F="/e/code/dlssg-vfi/测试数据/阿哈角色PV 1080p.mkv"
run() {
  local tag="$1"; shift
  rm -f "/e/code/dlssg-vfi/vk-interop/shot-$tag.png"
  ./mpv-src/build-interop/mpv.exe "$F" --no-config --focus-on=never --geometry=4000:3000 --no-border --vo=gpu-next --gpu-api=vulkan \
    --hwdec=no --no-audio --start=5 --screenshot-format=png \
    --screenshot-template="shot-$tag" --script=shot.lua "$@" > "/tmp/shot-$tag.log" 2>&1
  echo "$tag rc=$? $(ls -l shot-$tag.png 2>/dev/null | awk '{print $5}')"
}
run vsgpu --vf=vsgpu
run plain
ls -l shot-*.png 2>/dev/null
