#!/usr/bin/env bash
set -u
D=/e/code/dlssg-vfi/vk-interop
curl -s "https://api.github.com/search/issues?q=repo%3Avapoursynth%2Fvapoursynth+is%3Apr+gpu+in%3Atitle&per_page=50" -o "$D/vspr-gpu.json"
curl -s "https://api.github.com/search/issues?q=repo%3Avapoursynth%2Fvapoursynth+is%3Apr+vulkan+in%3Atitle&per_page=50" -o "$D/vspr-vulkan.json"
curl -s "https://api.github.com/search/issues?q=repo%3Avapoursynth%2Fvapoursynth+is%3Aissue+gpu+resident&per_page=50" -o "$D/vsiss-gpu.json"
wc -c "$D/vspr-gpu.json" "$D/vspr-vulkan.json" "$D/vsiss-gpu.json"
