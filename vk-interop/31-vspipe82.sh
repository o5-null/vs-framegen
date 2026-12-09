#!/usr/bin/env bash
set -u
D=/e/code/dlssg-vfi/vk-interop
curl -sL https://raw.githubusercontent.com/vapoursynth/vapoursynth/R82/src/vspipe/vspipe.cpp -o "$D/vspipe82.cpp"
wc -l "$D/vspipe82.cpp"
echo "== gpu/resident refs"
grep -in 'gpu\|resident\|matroska\|download' "$D/vspipe82.cpp" | head -30
