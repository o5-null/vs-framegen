#!/usr/bin/env bash
set -u
INC=/clang64/lib/python3.14/site-packages/vapoursynth/include
echo "== installed header: struct/typedef for API"
grep -n 'VSScriptAPI\|getOutputNode\|sgfAllow\|api_version' "$INC/VSScript4.h" | head -30
echo "== compare with R82 source"
grep -n 'VSScriptAPI\|sgfAllow\|getOutputNodeEx' /e/code/dlssg-vfi/vk-interop/vs-src/include/VSScript4.h | head -20
echo "== sizes/dates"
ls -l "$INC/VSScript4.h" /e/code/dlssg-vfi/vk-interop/vs-src/include/VSScript4.h
