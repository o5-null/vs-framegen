#!/usr/bin/env bash
set -euo pipefail
ROOT=/e/code/dlssg-vfi/vk-interop
SP=/clang64/lib/python3.14/site-packages/vapoursynth
clang -O2 -I"$SP/include" -o "$ROOT/test/vs_gpu_consume.exe" "$ROOT/test/vs_gpu_consume.c"
echo build ok
cd "$ROOT/test"
echo "== gpu_heavy.vpy (GPUUpload + BoxBlur) 30 frames"
./vs_gpu_consume.exe gpu_heavy.vpy 30 2>&1 || true
echo
echo "== cpu_heavy.vpy 30 frames"
./vs_gpu_consume.exe cpu_heavy.vpy 30 2>&1 || true
