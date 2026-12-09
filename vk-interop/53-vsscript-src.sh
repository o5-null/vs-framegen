#!/usr/bin/env bash
set -u
D=/e/code/dlssg-vfi/vk-interop
curl -sL https://raw.githubusercontent.com/vapoursynth/vapoursynth/R82/src/vsscript/vsscript.cpp -o "$D/vsscript82.cpp"
wc -l "$D/vsscript82.cpp"
grep -n 'couldn.t be determined\|toml\|ModuleFileName\|GetModuleHandle\|config' "$D/vsscript82.cpp" | head -30
