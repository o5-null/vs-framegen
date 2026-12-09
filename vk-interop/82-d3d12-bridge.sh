#!/usr/bin/env bash
# 编译并运行 D3D12 中转桥验证（VS plane -> CUDA -> D3D12 资源，零 CPU 数据路径）
set -u
cd /e/code/dlssg-vfi/vk-interop/test
CUDA="/c/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v13.2"
INC=/clang64/lib/python3.14/site-packages/vapoursynth/include
clang++ -std=c++17 -O2 -o vs_d3d12_bridge.exe vs_d3d12_bridge.cpp \
  -I"$INC" -I/clang64/include -I"$CUDA/include" \
  -ld3d12 -ldxgi -luuid -lole32 2>&1 | head -12
./vs_d3d12_bridge.exe
