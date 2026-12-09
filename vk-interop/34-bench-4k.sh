#!/bin/bash
# 4K 下 vsgpu 的额外开销：vo=null 各跑 N 帧，nvdec 硬解
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
MPV=./mpv-src/build-interop/mpv.exe
FR=90
bench() {
  local tag="$1"; shift
  local t0=$(date +%s%3N)
  timeout 120 $MPV "$@" --no-config --focus-on=never --vo=null --hwdec=nvdec --no-audio --frames=$FR \
    --term-status-msg='' >/dev/null 2>&1
  local rc=$?
  local t1=$(date +%s%3N)
  echo "$tag rc=$rc $((t1 - t0))ms"
}
bench plain4k matrix/hevc_2160p.mkv
bench gpu4k   matrix/hevc_2160p.mkv --vf=vsgpu
bench plain10 matrix/hevc_1080p10bit.mkv
bench gpu10   matrix/hevc_1080p10bit.mkv --vf=vsgpu
