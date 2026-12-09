#!/usr/bin/env bash
set -u
D=/e/code/dlssg-vfi/vk-interop
curl -s "https://api.github.com/repos/vapoursynth/vapoursynth/commits?sha=R82&path=include/VSVulkan4.h&per_page=20" -o "$D/vsvk4-commits.json"
curl -s "https://api.github.com/repos/vapoursynth/vapoursynth/commits/ad0172ec2ab4a17fb1b0dd71e4aea9574abd4be2" -o "$D/vspr1254-head.json"
curl -s "https://api.github.com/repos/vapoursynth/vapoursynth/compare/R82...ad0172ec2ab4a17fb1b0dd71e4aea9574abd4be2" -o "$D/vs-compare.json"
curl -s "https://api.github.com/search/commits?q=repo%3Avapoursynth%2Fvapoursynth+gpu&per_page=20" -o "$D/vs-gpu-commits.json"
wc -c "$D"/vsvk4-commits.json "$D"/vspr1254-head.json "$D"/vs-compare.json "$D"/vs-gpu-commits.json
