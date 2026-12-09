#!/bin/bash
# 用 vulkan 硬解（AV_PIX_FMT_VULKAN）跑格式/色域矩阵：VO= gpu-next + vulkan
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
MPV=./mpv-src/build-interop/mpv.exe
OUT=results/fmtv
mkdir -p "$OUT"
STAT='STAT ${=time-pos} ${=frame-drop-count} ${=decoder-frame-drop-count} ${=estimated-frame-number}'
run() {
  local tag="$1"; shift; local file="$1"; shift
  local log="$OUT/$tag.log"
  $MPV "$file" --no-config --focus-on=never --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan --no-audio \
    --length=4 --speed=1 --term-status-msg="$STAT" -v "$@" >"$log" 2>&1
  local rc=$?
  local hw=$(grep -oE 'Using hardware decoding \([a-z0-9_]+\)' "$log" | tail -1 | sed 's/.*(\(.*\))/\1/')
  local dl=$(grep -c 'HW-downloading' "$log")
  local out=$(grep -m1 '^\[vf\] \[out\]' "$log" | sed 's/^\[vf\] \[out\] //' | cut -c1-38)
  local dis=$(grep -c 'Disabling filter' "$log")
  local st=$(grep '\[statusline\] STAT' "$log" | tail -1 | sed 's/.*STAT //')
  echo "$tag | rc=$rc | hw=${hw:-sw} | dl=$dl | disabled=$dis | out=$out | $st"
}
for f in matrix/fmt/*.mkv; do
  b=$(basename "$f" .mkv)
  run "plain-$b" "$f"
done
echo "### vf=vsgpu"
for f in matrix/fmt/*.mkv; do
  b=$(basename "$f" .mkv)
  run "vsgpu-$b" "$f" --vf=vsgpu
done
