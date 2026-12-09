#!/usr/bin/env bash
set -u
SP=/clang64/lib/python3.14/site-packages/vapoursynth
cp -n /clang64/bin/*.dll "$SP/" 2>/dev/null || true
echo "copied dlls: $(ls "$SP"/*.dll | wc -l)"
"$SP/vspipe.exe" --version 2>&1 | head -3
