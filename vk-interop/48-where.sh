#!/usr/bin/env bash
set -u
ROOT=/e/code/dlssg-vfi/vk-interop
echo "== prefix-vs82"; ls "$ROOT/prefix-vs82" 2>&1 | head
echo "== build outputs"; ls "$ROOT/vs-build82" | head -30
echo "== find vspipe/dlls"; find "$ROOT/vs-build82" -maxdepth 3 -name 'vspipe.exe' -o -maxdepth 3 -name 'libvapoursynth*.dll' | head
echo "== python module location"
ls /clang64/lib/python3.14/site-packages/vapoursynth | head
echo "== is R82 pyd built?"
ls /clang64/lib/python3.14/site-packages/vapoursynth/*.pyd 2>/dev/null | head -3
