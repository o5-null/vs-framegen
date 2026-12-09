#!/bin/bash
# nvdec 路径帧级一致性：plain 与 vsgpu 编码导出后逐帧 MD5
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
MPV=./mpv-src/build-interop/mpv.exe
FF=./prefix/bin/ffmpeg.exe
mkdir -p results/enc2
FR=30
for f in nv12_bt709_tv p010_bt709_tv; do
  timeout 90 $MPV "matrix/fmt/$f.mkv" --no-config --focus-on=never --hwdec=nvdec --no-audio --frames=$FR \
    --o="results/enc2/$f-plain.mkv" --ovc=ffv1 --ovf=yuv420p >results/enc2/$f-plain.log 2>&1
  rc1=$?
  timeout 90 $MPV "matrix/fmt/$f.mkv" --no-config --focus-on=never --hwdec=nvdec --no-audio --frames=$FR \
    --vf=vsgpu --o="results/enc2/$f-gpu.mkv" --ovc=ffv1 --ovf=yuv420p >results/enc2/$f-gpu.log 2>&1
  rc2=$?
  a=$($FF -v error -i "results/enc2/$f-plain.mkv" -f framemd5 - 2>/dev/null | grep -v '^#' | md5sum | awk '{print $1}')
  b=$($FF -v error -i "results/enc2/$f-gpu.mkv" -f framemd5 - 2>/dev/null | grep -v '^#' | md5sum | awk '{print $1}')
  if [ -n "$a" ] && [ "$a" = "$b" ]; then echo "MATCH $f (rc=$rc1/$rc2)"; else echo "DIFF  $f plain=$a gpu=$b (rc=$rc1/$rc2)"; fi
done
