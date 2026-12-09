#!/usr/bin/env bash
# 编译并运行 VS GPU 帧导出 -> CUDA 导入 -> 主机读回 的端到端探针
source "$(dirname "$0")/env.sh"
cd "$ROOT"

INC="C:/msys64/clang64/lib/python3.14/site-packages/vapoursynth/include"
CUDA_INC="C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v13.2/include"
CC=/clang64/bin/clang

$CC -O2 -std=c11 -D_WIN32_WINNT=0x0A00 -I"$INC" -I"$CUDA_INC" \
    test/vs_export_chain.c -o test/vs_export_chain.exe -luser32 2>&1 | tail -20

[ -f test/vs_export_chain.exe ] || { echo "build failed"; exit 1; }
timeout 120 ./test/vs_export_chain.exe test/gpu_const.vpy 3
