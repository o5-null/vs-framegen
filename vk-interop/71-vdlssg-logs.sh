#!/usr/bin/env bash
set -u
cd /e/code/dlssg-vfi/vk-interop/test
SP=/clang64/lib/python3.14/site-packages/vapoursynth
export PATH="$SP:/clang64/bin:/usr/bin:$PATH"
"$SP/vspipe.exe" - vdlssg_r82.vpy 2> "$PWD/vdlssg_r82_err.txt" | wc -c
echo "== stderr"
cat "$PWD/vdlssg_r82_err.txt"
