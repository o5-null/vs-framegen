#!/usr/bin/env bash
set -u
SP=/clang64/lib/python3.14/site-packages/vapoursynth
cp -v "$SP/libvsscript.dll" "$SP/vsscript.dll"
echo "== rerun config"
/clang64/bin/python.exe -m vapoursynth config
cat /c/Users/benben/AppData/Roaming/vapoursynth/vapoursynth.toml
echo "== vspipe version"
"$SP/vspipe.exe" --version 2>&1 | head -3
