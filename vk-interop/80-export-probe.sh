#!/usr/bin/env bash
# 编译并运行 VS GPU 帧导出探针：只用 cuda.h 的类型，函数全部动态装载（不需要 CUDA 导入库）
set -eu
cd /e/code/dlssg-vfi/vk-interop/test
CUDA="/c/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v13.2"
INC=/clang64/lib/python3.14/site-packages/vapoursynth/include
clang -O2 -o vs_export_probe.exe vs_export_probe.c -I"$INC" -I/clang64/include -I"$CUDA/include"
./vs_export_probe.exe
