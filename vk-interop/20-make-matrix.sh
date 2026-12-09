#!/bin/bash
# 生成解码测试矩阵：h264 / hevc × 720p/1080p/1440p/2160p，各 6 秒
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
FF=./prefix/bin/ffmpeg.exe
SRC="/e/code/dlssg-vfi/测试数据/阿哈角色PV 1080p.mkv"
SRC4K="/e/code/dlssg-vfi/测试数据/阿哈角色PV 4k.mkv"
OUT=/e/code/dlssg-vfi/vk-interop/matrix
mkdir -p "$OUT"

mk() { # codec 宽 源 名称
  local enc="$1" w="$2" src="$3" name="$4"
  "$FF" -y -hide_banner -loglevel error -hwaccel cuda -i "$src" -t 6 -an \
     -vf "scale=${w}:-2" -c:v "$enc" -b:v 25M -g 60 -pix_fmt yuv420p "$OUT/$name.mkv"
  echo "$name rc=$?"
}

for w in 1280 1920 2560 3840; do
  case $w in
    1280) r=720p; src="$SRC" ;;
    1920) r=1080p; src="$SRC" ;;
    2560) r=1440p; src="$SRC" ;;
    3840) r=2160p; src="$SRC4K" ;;
  esac
  mk h264_nvenc $w "$src" "h264_$r"
  mk hevc_nvenc $w "$src" "hevc_$r"
done

# 已有素材直接纳入矩阵
cp -f "/e/code/dlssg-vfi/测试数据/p.webm" "$OUT/av1_1080p.webm"
cp -f "/e/code/dlssg-vfi/测试数据/阿哈角色PV 4k.mkv" "$OUT/vp9_2160p.mkv"
cp -f "/e/code/dlssg-vfi/测试数据/hdr10.mkv" "$OUT/vp9_2160p10bit.mkv"
cp -f "/e/code/dlssg-vfi/测试数据/ah_1080p10.mkv" "$OUT/hevc_1080p10bit.mkv"
ls -1 "$OUT"
