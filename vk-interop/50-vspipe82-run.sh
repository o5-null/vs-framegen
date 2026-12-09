#!/usr/bin/env bash
set -u
ROOT=/e/code/dlssg-vfi/vk-interop
echo "== build82 dlls"
ls "$ROOT/vs-build82"/*.dll
echo "== package dir dlls"
ls /clang64/lib/python3.14/site-packages/vapoursynth/*.dll /clang64/lib/python3.14/site-packages/vapoursynth/*.pyd 2>/dev/null
echo "== run build82 vspipe"
export PATH="$ROOT/vs-build82:/clang64/bin:/usr/bin:$PATH"
"$ROOT/vs-build82/vspipe.exe" --version 2>&1 | head -3
echo "== objdump vspipe.exe imports"
objdump -p "$ROOT/vs-build82/vspipe.exe" | grep 'DLL Name' | head -5
