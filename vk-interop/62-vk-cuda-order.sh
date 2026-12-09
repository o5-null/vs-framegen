#!/usr/bin/env bash
# 顺序实验：vkfirst（先建图后 cuInit）vs cudafirst（先 cuInit 后建图），验证 208 ALREADY_MAPPED 的成因
source "$(dirname "$0")/env.sh"
cd "$ROOT/test"
CUDA="/c/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v13.2"
clang -std=c11 -O2 -I/clang64/include -I"$CUDA/include" \
      vk_cuda_nv12.c -o vk_cuda_nv12.exe -lvulkan-1 -lole32 -luuid || exit 1

for mode in vkfirst cudafirst; do
  echo "=== $mode ==="
  timeout 120 ./vk_cuda_nv12.exe "$mode" 2>&1 | grep -E 'mode:|mapped|cop|match|FAIL|rc=' | head -8
done
