#!/usr/bin/env bash
set -u
curl -sL https://raw.githubusercontent.com/vapoursynth/vapoursynth/R82/include/VapourSynth4.h -o /tmp/vs4r82.h
curl -sL https://raw.githubusercontent.com/vapoursynth/vapoursynth/R82/include/VSScript4.h -o /tmp/vss4r82.h
wc -c /tmp/vs4r82.h /tmp/vss4r82.h
echo "== gpu refs in core header"
grep -in 'resident\|gpu\|Vulkan\|Cuda' /tmp/vs4r82.h | head -30
echo "== vsscript gpu refs"
grep -in 'resident\|gpu' /tmp/vss4r82.h | head -20
echo "== include dir listing"
curl -s https://api.github.com/repos/vapoursynth/vapoursynth/contents/include?ref=R82 > /tmp/vsinc.json
node -e "const j=require('/tmp/vsinc.json'); console.log((j.items||j).map(x=>x.name).join(' '))"
