#!/usr/bin/env bash
# 构建并运行「CUDA 直接写入可导出 VkImage」原型
set -u
cd /e/code/dlssg-vfi/vk-interop/test || exit 1
CUDA="/c/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v13.2"
clang -std=c11 -O2 -o vk_cuda_image.exe vk_cuda_image.c \
  -I/clang64/include -I"$CUDA/include" \
  -lvulkan-1 -lole32 -luuid || exit 1
echo "=== run ==="
timeout 60 ./vk_cuda_image.exe; echo "rc=$?"
