#!/bin/bash
# 探测测试素材的编解码/分辨率
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
D="/e/code/dlssg-vfi/测试数据"
for f in "阿哈角色PV 720p.mkv" "阿哈角色PV 1080p.mkv" "阿哈角色PV 2k.mkv" "阿哈角色PV 4k.mkv" "p.webm" "hdr10.mkv" "ah_1080p10.mkv"; do
  info=$(./prefix/bin/ffprobe.exe -v error -select_streams v:0 \
         -show_entries stream=codec_name,width,height,r_frame_rate,pix_fmt -of csv=p=0 "$D/$f")
  echo "$f -> $info"
done
