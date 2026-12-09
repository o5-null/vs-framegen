#!/usr/bin/env bash
set -u
ROOT=/e/code/dlssg-vfi/vk-interop
SP=/clang64/lib/python3.14/site-packages/vapoursynth
VSPIPE=$SP/vspipe.exe
export PATH="$SP:/clang64/bin:/usr/bin:$PATH"
PY=/clang64/bin/python.exe

echo "== vdlssg(R65 build) on R82"
cd "$ROOT/test" && "$PY" vdlssg_on_r82.py 2>&1 | tail -8
echo

echo "== GPU heavy: 1920x816 x30, GPUUpload + BoxBlur(r64,3pass)"
/usr/bin/time -f "elapsed %e s" "$VSPIPE" -- "$ROOT/test/gpu_heavy.vpy" 2>&1 | grep -E "Vulkan|Output|elapsed"

echo
echo "== CPU heavy: 1920x816 x30, BoxBlur(r64,3pass)"
/usr/bin/time -f "elapsed %e s" "$VSPIPE" -- "$ROOT/test/cpu_heavy.vpy" 2>&1 | grep -E "Vulkan|Output|elapsed"
