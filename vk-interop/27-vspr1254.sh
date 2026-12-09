#!/usr/bin/env bash
set -u
D=/e/code/dlssg-vfi/vk-interop
curl -s https://api.github.com/repos/vapoursynth/vapoursynth/pulls/1254 -o "$D/vspr1254.json"
curl -s "https://api.github.com/repos/vapoursynth/vapoursynth/pulls/1254/files?per_page=100" -o "$D/vspr1254-files.json"
wc -c "$D/vspr1254.json" "$D/vspr1254-files.json"
