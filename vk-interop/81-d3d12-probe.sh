#!/usr/bin/env bash
# VS -> D3D12 零拷贝探针：先 self 对照，再 vs 实测（vs 若崩溃是驱动层拒绝，单独进程隔离）
set -u
cd /e/code/dlssg-vfi/vk-interop/test
CUDA="/c/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v13.2"
INC=/clang64/lib/python3.14/site-packages/vapoursynth/include
clang++ -std=c++17 -O2 -o vs_d3d12_probe.exe vs_d3d12_probe.cpp \
  -I"$INC" -I/clang64/include -I"$CUDA/include" \
  -ld3d12 -ldxgi -luuid -lole32 || exit 1
echo "=== self ==="; ./vs_d3d12_probe.exe self; echo "rc=$?"
echo "=== vs ==="; ./vs_d3d12_probe.exe vs; echo "rc=$?"
