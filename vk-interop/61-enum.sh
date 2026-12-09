#!/usr/bin/env bash
set -u
H=/clang64/lib/python3.14/site-packages/vapoursynth/include
sed -n '185,195p' "$H/VapourSynth4.h"
echo ---
grep -n 'evaluateFile\|evaluateBuffer\|getError\|init(' "$H/VSScript4.h" | head -20
echo ---
grep -n 'efDisable\|efSet\|VSPresetVideoFormat\|ffGPUOutput' "$H/VSScript4.h" "$H/VapourSynth4.h" | head -20
