#!/usr/bin/env bash
set -u
D=/e/code/dlssg-vfi/vk-interop
enc() { printf '%s' "$1" | sed 's/ /%20/g; s/"/%22/g; s/:/%3A/g'; }
curl -s "https://api.github.com/search/issues?q=repo%3Ampv-player%2Fmpv+vapoursynth+gpu&per_page=30" -o "$D/mpv-issues-vsgpu.json"
curl -s "https://api.github.com/search/issues?q=%22GPU+resident%22+vapoursynth&per_page=30" -o "$D/gh-issues-resident.json"
curl -s "https://api.github.com/search/repositories?q=vapoursynth+player+gpu&per_page=20" -o "$D/gh-repos-vsplayer.json"
wc -c "$D"/mpv-issues-vsgpu.json "$D"/gh-issues-resident.json "$D"/gh-repos-vsplayer.json
head -c 200 "$D/mpv-issues-vsgpu.json"
