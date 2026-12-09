#!/usr/bin/env bash
set -u
echo "== R82 source headers"
ls /e/code/dlssg-vfi/vk-interop/vs-src/include/
echo ---
grep -n 'getOutputNode\|sgfAllow\|getFrame\|getCore\|setOutput' /e/code/dlssg-vfi/vk-interop/vs-src/include/VSScript4.h | head -40
echo "== installed header dirs"
find /clang64/lib/python3.14/site-packages/vapoursynth -maxdepth 2 -name '*.h' | head
