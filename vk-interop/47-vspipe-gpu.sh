#!/usr/bin/env bash
set -u
ROOT=/e/code/dlssg-vfi/vk-interop
VSPIPE=/clang64/lib/python3.14/site-packages/vapoursynth/vspipe.exe
export PATH="/clang64/lib/python3.14/site-packages/vapoursynth:/clang64/bin:/usr/bin:$PATH"

echo "== vspipe version"
"$VSPIPE" --version 2>&1 | head -3

echo
echo "== mode A: no output (GPU resident, no download)"
/usr/bin/time -f "elapsed %e s" "$VSPIPE" -- "$ROOT/test/gpu_resident.vpy" 2>&1 | tail -6

echo
echo "== mode B: stdout (downloads to CPU)"
"$VSPIPE" - "$ROOT/test/gpu_resident.vpy" 2> "$ROOT/vspipe82-err.txt" | wc -c
echo "stderr head:"; head -8 "$ROOT/vspipe82-err.txt"
