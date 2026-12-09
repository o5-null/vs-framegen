#!/bin/bash
# 矩阵测试：VO 固定 Vulkan，硬解 → VO 显示
# 用法: 21-run-matrix.sh [mode]  mode=base|vulkan|vsgpu
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
MODE=${1:-base}
OUT=/e/code/dlssg-vfi/vk-interop/results
mkdir -p "$OUT"
MPV=./mpv-src/build-interop/mpv.exe

case $MODE in
  base)   HDEC="--hwdec=nvdec"; VF="" ;;
  vulkan) HDEC="--hwdec=vulkan"; VF="" ;;
  vsgpu)  HDEC="--hwdec=nvdec"; VF="--vf=vsgpu" ;;
esac

printf "%-24s %-18s %8s %8s %s\n" "file" "hwdec" "fps" "drops" "download"
for f in matrix/*.mkv matrix/*.webm; do
  [ -e "$f" ] || continue
  name=$(basename "$f")
  log="$OUT/$MODE-${name}.log"
  "$MPV" "$f" --no-config --focus-on=never --vo=gpu-next --gpu-api=vulkan $HDEC --no-audio \
     --length=5 --term-status-msg='STAT ${=time-pos} ${=frame-drop-count} ${=estimated-frame-rate} VF:${=video-format-name}' \
     $VF -v > "$log" 2>&1
  rc=$?
  hw=$(grep -oE "Using hardware decoding \(\[[a-z0-9_]+\]\)" "$log" | head -1 | sed 's/.*\[\(.*\)\].*/\1/')
  [ -z "$hw" ] && hw="software"
  fps=$(grep -oE 'STAT [0-9.]+ [0-9]+ [0-9.]+ ' "$log" | tail -1 | awk '{print $4}')
  drops=$(grep -oE 'STAT [0-9.]+ [0-9]+ ' "$log" | tail -1 | awk '{print $3}')
  dl=$(grep -cE 'HW-downloading|hwdownload' "$log")
  printf "%-24s %-18s %8s %8s %s\n" "$name" "$hw($rc)" "${fps:-?}" "${drops:-?}" "$dl"
done
