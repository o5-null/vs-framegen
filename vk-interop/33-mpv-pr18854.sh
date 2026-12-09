#!/usr/bin/env bash
set -u
D=/e/code/dlssg-vfi/vk-interop
curl -s "https://api.github.com/repos/mpv-player/mpv/pulls/18854" -o "$D/mpvpr18854.json"
curl -s "https://api.github.com/search/issues?q=repo%3Ampv-player%2Fmpv+%22GPU+resident%22&per_page=20" -o "$D/mpv-issues-gpuresident.json"
curl -s "https://api.github.com/search/repositories?q=vapoursynth+mpv&per_page=20" -o "$D/gh-repos-vsmpv.json"
curl -s "https://api.github.com/search/repositories?q=vapoursynth+preview&per_page=20" -o "$D/gh-repos-vspreview.json"
wc -c "$D"/mpvpr18854.json "$D"/mpv-issues-gpuresident.json "$D"/gh-repos-vsmpv.json "$D"/gh-repos-vspreview.json
