#!/bin/bash
# 像素一致性：plain 与 vsgpu 输出截图 md5 对比（多格式）
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
shot() { # tag hw file extra...
  local tag="$1" hw="$2" file="$3"; shift 3
  rm -f "shots/$tag.png"
  ./mpv-src/build-interop/mpv.exe "$file" --no-config --focus-on=never --geometry=4000:3000 --no-border --vo=gpu-next --gpu-api=vulkan \
    --hwdec="$hw" --no-audio --script=shot.lua --screenshot-dir="$(pwd)/shots" \
    --screenshot-format=png --screenshot-template="$tag" "$@" >/dev/null 2>&1
  md5sum "shots/$tag.png" 2>/dev/null | awk '{print $1}'
}
mkdir -p shots
for f in nv12_bt709_tv p010_bt709_tv yuv444_bt709_tv rgb_gbrp_bt709; do
  a=$(shot "plain-$f" no "matrix/fmt/$f.mkv")
  b=$(shot "gpu-$f"   no "matrix/fmt/$f.mkv" --vf=vsgpu)
  if [ "$a" = "$b" ] && [ -n "$a" ]; then
    echo "MATCH  $f  $a"
  else
    echo "DIFF   $f  plain=$a vsgpu=$b"
  fi
done
ls -l shots | head -12
