#!/bin/bash
# 确定性校验：用 mpv 编码模式导出前 N 帧，帧级 MD5 对比 plain / vsgpu
# 编码器 ffv1（无损），可暴露平面拷贝/色度位置错误
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
MPV=./mpv-src/build-interop/mpv.exe
FF=./prefix/bin/ffmpeg.exe
mkdir -p results/enc
FR=15
for f in nv12_bt709_tv p010_bt709_tv yuv444_bt709_tv rgb_gbrp_bt709; do
  case $f in
    nv12_bt709_tv) OF=ffv1;;
    p010_bt709_tv) OF=ffv1;;
    yuv444_bt709_tv) OF=ffv1;;
    rgb_gbrp_bt709) OF=ffv1;;
  esac
  timeout 60 $MPV "matrix/fmt/$f.mkv" --no-config --focus-on=never --hwdec=no --no-audio --frames=$FR \
    --o="results/enc/$f-plain.mkv" --ovc=$OF --ovf=yuv420p >results/enc/$f-plain.log 2>&1
  timeout 60 $MPV "matrix/fmt/$f.mkv" --no-config --focus-on=never --hwdec=no --no-audio --frames=$FR \
    --vf=vsgpu --o="results/enc/$f-gpu.mkv" --ovc=$OF --ovf=yuv420p >results/enc/$f-gpu.log 2>&1
  a=$($FF -v error -i "results/enc/$f-plain.mkv" -f framemd5 - 2>/dev/null | grep -v '^#' | md5sum | awk '{print $1}')
  b=$($FF -v error -i "results/enc/$f-gpu.mkv" -f framemd5 - 2>/dev/null | grep -v '^#' | md5sum | awk '{print $1}')
  if [ -n "$a" ] && [ "$a" = "$b" ]; then echo "MATCH $f"; else echo "DIFF  $f plain=$a gpu=$b"; fi
done
