#!/usr/bin/env bash
# 隔离 rc=208：分别用 (a) 1920x816 单平面 OPTIMAL、(b) 1920x816 单平面 LINEAR 跑同一原型
source "$(dirname "$0")/env.sh"
cd "$ROOT/test"
CUDA="/c/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v13.2"
CFLAGS="-std=c11 -O2 -I/clang64/include -I${CUDA}/include"
LIBS="-lvulkan-1 -lole32 -luuid"

build() { # $1=输出名 $2=tiling
  sed -e 's/#define W 640/#define W 1920/' -e 's/#define H 480/#define H 816/' \
      -e "s/imci.tiling=VK_IMAGE_TILING_OPTIMAL;/imci.tiling=$2;/" \
      vk_cuda_image.c > "vk_big_$1.c"
  clang -std=c11 -O2 -I/clang64/include -I"$CUDA/include" \
        "vk_big_$1.c" -o "vk_big_$1.exe" -lvulkan-1 -lole32 -luuid || return 1
}

for v in "optimal:VK_IMAGE_TILING_OPTIMAL" "linear:VK_IMAGE_TILING_LINEAR"; do
  name=${v%%:*}; tiling=${v#*:}
  echo "=== $name ($tiling) ==="
  build "$name" "$tiling" || { echo "build failed: $name"; continue; }
  timeout 90 "./vk_big_$name.exe" 2>&1 | tail -6
done
