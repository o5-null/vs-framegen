#!/usr/bin/env bash
set -u
CFG=/c/Users/benben/AppData/Roaming/vapoursynth/vapoursynth.toml
SP=/clang64/lib/python3.14/site-packages/vapoursynth
VALUE='["C:/msys64/clang64/bin/python.exe","C:\\msys64\\clang64\\bin\\libpython3.14.dll","1794750005"]'
if ! grep -q 'libvsscript.dll' "$CFG"; then
  echo "\"c:/msys64/clang64/lib/python3.14/site-packages/vapoursynth/libvsscript.dll\" = $VALUE" >> "$CFG"
fi
cat "$CFG"
echo "== vspipe version"
"$SP/vspipe.exe" --version 2>&1 | head -3
