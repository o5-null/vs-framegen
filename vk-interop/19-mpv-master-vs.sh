#!/usr/bin/env bash
set -u
curl -sL https://raw.githubusercontent.com/mpv-player/mpv/master/video/filter/vf_vapoursynth.c -o /tmp/vf_vs_master.c
wc -l /tmp/vf_vs_master.c
echo "== resident/gpu refs"
grep -in 'Resident\|AllowGPU\|getOutputNode\|getOutput\|hwctx\|Vulkan' /tmp/vf_vs_master.c | head -30
