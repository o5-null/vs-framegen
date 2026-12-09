#!/bin/bash
# 滤镜开销基准：--vo=null 下 plain 与 vsgpu 各跑 N 帧的墙钟时间
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
MPV=./mpv-src/build-interop/mpv.exe
FR=600
bench() { # tag hw file extra...
  local tag="$1" hw="$2" file="$3"; shift 3
  local t0=$(date +%s%3N)
  timeout 180 $MPV "$file" --no-config --focus-on=never --vo=null --hwdec="$hw" --no-audio --frames=$FR \
    --term-status-msg='' "$@" >/dev/null 2>&1
  local rc=$?
  local t1=$(date +%s%3N)
  local ms=$((t1 - t0))
  printf '%-26s hw=%-6s %6sms  (%.2f ms/帧, rc=%s)\n' "$tag" "$hw" "$ms" "$(echo "scale=3; $ms/$FR" | bc)" "$rc"
}
bench plain-no  no   "matrix/fmt/nv12_bt709_tv.mkv"
bench gpu-no    no   "matrix/fmt/nv12_bt709_tv.mkv" --vf=vsgpu
bench plain-nv  nvdec "matrix/fmt/nv12_bt709_tv.mkv"
bench gpu-nv    nvdec "matrix/fmt/nv12_bt709_tv.mkv" --vf=vsgpu
bench plain-10  no   "matrix/fmt/p010_bt709_tv.mkv"
bench gpu-10    no   "matrix/fmt/p010_bt709_tv.mkv" --vf=vsgpu
bench plain-nv10 nvdec "matrix/fmt/p010_bt709_tv.mkv"
bench gpu-nv10  nvdec "matrix/fmt/p010_bt709_tv.mkv" --vf=vsgpu
