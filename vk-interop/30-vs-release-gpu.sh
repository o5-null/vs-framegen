#!/usr/bin/env bash
set -u
D=/e/code/dlssg-vfi/vk-interop
curl -s "https://api.github.com/repos/vapoursynth/vapoursynth/commits?sha=R82&path=include/VSVulkan4.h&per_page=100" -o "$D/vsvk4-commits-all.json"
curl -s "https://api.github.com/repos/vapoursynth/vapoursynth/releases?per_page=15" -o "$D/vs-releases.json"
wc -c "$D/vsvk4-commits-all.json" "$D/vs-releases.json"
