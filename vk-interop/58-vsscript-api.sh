#!/usr/bin/env bash
set -u
SP=/clang64/lib/python3.14/site-packages/vapoursynth
ls "$SP/include/vapoursynth/" || true
echo ---
grep -n 'getOutputNode\|sgfAllow\|getFrame\|getCore' "$SP/include/vapoursynth/VSScript4.h" | head -40
echo ---
ls /clang64/lib | grep -i -E 'vsscript|vapoursynth'
