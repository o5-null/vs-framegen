#!/usr/bin/env bash
set -u
ROOT=/e/code/dlssg-vfi/vk-interop
SP=/clang64/lib/python3.14/site-packages/vapoursynth
INC=$SP/include
LIB=$SP/lib
ls "$LIB" 2>/dev/null | head
set -x
clang -O2 -I"$INC" -o "$ROOT/test/vs_gpu_consume.exe" "$ROOT/test/vs_gpu_consume.c" \
  -L"$LIB" -L/clang64/lib -lvsscript -lvapoursynth
