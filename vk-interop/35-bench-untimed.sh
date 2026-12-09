#!/bin/bash
# 真实 VO 下的滤镜开销：--untimed 全速跑 N 帧（gpu-next + vulkan）
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
MPV=./mpv-src/build-interop/mpv.exe
FR=200
bench() {
  local tag="$1"; shift
  local t0=$(date +%s%3N)
  timeout 180 $MPV "$@" --no-config --focus-on=never --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec \
    --untimed --no-audio --frames=$FR --term-status-msg='' >/dev/null 2>&1
  local rc=$?
  local t1=$(date +%s%3N)
  local ms=$((t1 - t0))
  echo "$tag rc=$rc ${ms}ms"
}
bench plain-1080 matrix/hevc_1080p.mkv
bench gpu-1080   matrix/hevc_1080p.mkv --vf=vsgpu
bench plain-4k   matrix/hevc_2160p.mkv
bench gpu-4k     matrix/hevc_2160p.mkv --vf=vsgpu
