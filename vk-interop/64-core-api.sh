#!/usr/bin/env bash
set -u
INC=/clang64/lib/python3.14/site-packages/vapoursynth/include
grep -n 'struct VSCore\|VSCoreAPI\|typedef struct VSAPI\|^typedef struct' "$INC/VapourSynth4.h" | head -30
echo ---
sed -n '370,410p' "$INC/VapourSynth4.h"
echo ---
sed -n '520,560p' "$INC/VapourSynth4.h"
