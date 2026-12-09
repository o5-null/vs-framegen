#!/bin/bash
# 像素格式/色域矩阵播放测试：VO 固定 Vulkan，硬解优先 nvdec
# 指标：硬解方式、丢帧、HW-downloading 次数、VO 实际格式、是否报错
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
MPV=./mpv-src/build-interop/mpv.exe
OUT=results/fmt
mkdir -p "$OUT"
STAT='STAT ${=time-pos} ${=frame-drop-count} ${=decoder-frame-drop-count} ${=estimated-frame-number}'

run() {
  local tag="$1"; shift
  local file="$1"; shift
  local log="$OUT/$tag.log"
  $MPV "$file" --no-config --focus-on=never --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec --no-audio \
    --length=4 --speed=1 --term-status-msg="$STAT" -v "$@" >"$log" 2>&1
  local rc=$?
  local hw=$(grep -oE 'Using hardware decoding \([a-z0-9_]+\)' "$log" | tail -1 | sed 's/.*(\(.*\))/\1/')
  local hwdl=$(grep -c 'HW-downloading' "$log")
  local hwup=$(grep -c 'HW-uploading' "$log")
  local fmt=$(grep -oE 'VO: \[gpu-next\] [0-9x]+ [a-z0-9_]+\[[a-z0-9_]+\]' "$log" | tail -1 | sed 's/.* //')
  local chain=$(grep -oE '\[out\] [0-9x]+ [a-z0-9_]+\[[a-z0-9_]+\]' "$log" | tail -1 | sed 's/.* //')
  local last=$(grep '\[statusline\] STAT' "$log" | tail -1 | sed 's/.*STAT //')
  local err=$(grep -m1 -oE '(Cannot load|Failed to|could not|error|[Uu]nsupported)[^,]{0,40}' "$log" | head -1)
  echo "$tag | rc=$rc | hw=${hw:-sw} | dl=$hwdl up=$hwup | vf=$chain | vo=$fmt | $last | ${err:-ok}"
}

echo "### 纯直通（无滤镜）"
for f in matrix/fmt/*.mkv; do
  b=$(basename "$f" .mkv)
  run "plain-$b" "$f"
done
echo ""
echo "### 加 --vf=vsgpu（GPU 帧直通滤镜）"
for f in matrix/fmt/*.mkv; do
  b=$(basename "$f" .mkv)
  run "vsgpu-$b" "$f" --vf=vsgpu
done
