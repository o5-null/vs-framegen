#!/usr/bin/env bash
set -u
curl -sL https://raw.githubusercontent.com/vapoursynth/vapoursynth/R82/include/VSVulkan4.h -o /tmp/vsvk82.h
wc -c /tmp/vsvk82.h
echo "== API surface"
grep -nE '\*[a-zA-Z]+\(' /tmp/vsvk82.h | sed 's/^[ ]*//' | head -60
