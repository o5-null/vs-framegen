#!/usr/bin/env bash
set -u
H=/clang64/lib/python3.14/site-packages/vapoursynth/include
grep -n 'getFrameAsync\|waitFrame\|freeFrame\|frameFrom\|getFrame(' "$H/VapourSynth4.h" | head -20
echo ---
grep -n 'VSNodeFrameFlags\|gfNoCache\|residency\|Residency' "$H/VapourSynth4.h" "$H/VSConstants4.h" | head -30
