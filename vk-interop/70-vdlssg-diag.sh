#!/usr/bin/env bash
set -u
cd /e/code/dlssg-vfi/vk-interop/test
./vs_gpu_consume.exe vdlssg_r82.vpy 20; echo "rc=$?"
echo "== vspipe route"
SP=/clang64/lib/python3.14/site-packages/vapoursynth
export PATH="$SP:/clang64/bin:/usr/bin:$PATH"
"$SP/vspipe.exe" -- vdlssg_r82.vpy 2>&1 | tail -15; echo "vspipe rc=$?"
