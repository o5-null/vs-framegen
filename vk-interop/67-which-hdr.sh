#!/usr/bin/env bash
set -u
ROOT=/e/code/dlssg-vfi/vk-interop
SP=/clang64/lib/python3.14/site-packages/vapoursynth
clang -O2 -H -I"$SP/include" -o /tmp/vsgc.exe "$ROOT/test/vs_gpu_consume.c" 2>&1 | grep -E '^\.[ ]/' | head -20
echo "== grep package header for keys"
grep -c 'getFrameResidency' "$SP/include/VapourSynth4.h"
grep -c 'sgfAllowGPUResident' "$SP/include/VSScript4.h"
echo "== other copies"
ls /clang64/include/vapoursynth/ 2>/dev/null | head
grep -c 'getFrameResidency' /clang64/include/vapoursynth/VapourSynth4.h 2>/dev/null
