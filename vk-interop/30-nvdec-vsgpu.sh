#!/bin/bash
# nvdec(CUDA 帧) + vsgpu：验证下载-上传路径与吞吐（全部加 timeout 防卡死）
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
MPV=./mpv-src/build-interop/mpv.exe
OUT=results/nvdec
mkdir -p "$OUT"
FR=120
run() { # tag file extra...
  local tag="$1" file="$2"; shift 2
  local t0=$(date +%s%3N)
  timeout 90 $MPV "$file" --no-config --focus-on=never --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec --no-audio \
    --frames=$FR --term-status-msg='' -v "$@" >"$OUT/$tag.log" 2>&1
  local rc=$?
  local t1=$(date +%s%3N)
  local ms=$((t1 - t0))
  local dis=$(grep -c 'Disabling filter' "$OUT/$tag.log")
  local dl=$(grep -c 'HW-downloading' "$OUT/$tag.log")
  local out=$(grep -m1 '^\[vf\] \[out\]' "$OUT/$tag.log" | sed 's/^\[vf\] \[out\] //' | cut -c1-30)
  local err=$(grep -m1 -E '下载失败|不支持|error|失败' "$OUT/$tag.log" | head -1 | cut -c1-60)
  echo "$tag | rc=$rc | ${ms}ms | dis=$dis dl=$dl | $out | $err"
}
for f in nv12_bt709_tv p010_bt709_tv; do
  run "plain-$f" "matrix/fmt/$f.mkv"
  run "gpu-$f"   "matrix/fmt/$f.mkv" --vf=vsgpu
done
