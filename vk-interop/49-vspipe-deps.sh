#!/usr/bin/env bash
set -u
ROOT=/e/code/dlssg-vfi/vk-interop
echo "== which vspipe"
ls -l /clang64/bin/vspipe.exe 2>&1
echo "== vspipe version"
/clang64/bin/vspipe.exe --version 2>&1 | head -3
echo "== vspipe deps"
objdump -p /clang64/bin/vspipe.exe 2>/dev/null | grep 'DLL Name' | head -8
echo "== dll versions (build82 vs clang64)"
ls -l "$ROOT/vs-build82/libvapoursynth.dll" /clang64/bin/libvapoursynth.dll /clang64/bin/libvsscript.dll 2>&1
echo "== strings check for R82 marker"
strings -a /clang64/bin/libvapoursynth.dll 2>/dev/null | grep -m2 -E '^R8[0-9]$|VapourSynth R'
strings -a "$ROOT/vs-build82/libvapoursynth.dll" | grep -m2 -E '^R8[0-9]$|VapourSynth R'
