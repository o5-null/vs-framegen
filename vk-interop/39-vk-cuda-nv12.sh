#!/usr/bin/env bash
# 编译并运行 NV12 CUDA->Vulkan 零拷贝原型
source "$(dirname "$0")/env.sh"
cd "$ROOT/test"
CUDA=/c/Program\ Files/NVIDIA\ GPU\ Computing\ Toolkit/CUDA/v13.2
set -x
clang -std=c11 -O2 -I/clang64/include -I"$CUDA/include" \
  vk_cuda_nv12.c -o vk_cuda_nv12.exe -lvulkan-1 -lole32 -luuid || exit 1
set +x
echo "=== run ==="
timeout 300 ./vk_cuda_nv12.exe
echo "rc=$?"
