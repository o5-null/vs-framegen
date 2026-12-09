#!/usr/bin/env bash
set -u
D=/e/code/dlssg-vfi/vk-interop
q() {
  curl -s "https://api.github.com/search/issues?q=repo%3Avapoursynth%2Fvapoursynth+is%3Apr+$1&per_page=30" -o "$D/$2.json"
}
q "interop" vspr-interop
q "cuda+in%3Atitle" vspr-cuda
q "import+in%3Atitle" vspr-import
q "mpv" vspr-mpv
curl -s "https://api.github.com/repos/vapoursynth/vapoursynth/commits?sha=R82&path=include/VSVulkan4.h&per_page=100&page=2" -o "$D/vsvk4-commits2.json"
wc -c "$D"/vspr-interop.json "$D"/vspr-cuda.json "$D"/vspr-import.json "$D"/vspr-mpv.json "$D"/vsvk4-commits2.json
