#!/usr/bin/env bash
# 给 mpv 用的 prefix/bin/VSScript.dll 写一份 vapoursynth.toml 条目（键是 GetModuleFileNameW 的原样路径）。
set -u
CFG=/c/Users/benben/AppData/Roaming/vapoursynth/vapoursynth.toml
MT=$(stat -c %Y /clang64/bin/python.exe)
VALUE="[\"C:/msys64/clang64/bin/python.exe\",\"C:\\\\msys64\\\\clang64\\\\bin\\\\libpython3.14.dll\",\"$MT\"]"
add() { grep -Fq "$1" "$CFG" || printf '"%s" = %s\n' "$1" "$VALUE" >> "$CFG"; }
add 'e:\code\dlssg-vfi\vk-interop\prefix\bin\vsscript.dll'
add 'E:\code\dlssg-vfi\vk-interop\prefix\bin\vsscript.dll'
say() { printf '%s' "$1" | tr 'A-Z' 'a-z'; }
add "$(say 'e:\code\dlssg-vfi\vk-interop\prefix\bin\vsscript.dll')"
tail -4 "$CFG"
