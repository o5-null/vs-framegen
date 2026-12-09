#!/usr/bin/env bash
set -u
cd /e/code/dlssg-vfi/vk-interop/test
SP=/clang64/lib/python3.14/site-packages/vapoursynth
export PATH="$SP:/clang64/bin:/usr/bin:$PATH"
echo "== 120 frames @720p, stdout 输出 (含下载)"
/usr/bin/time -f "elapsed %e s  => %e*1000/120 ms/frame" "$SP/vspipe.exe" - vdlssg_r82.vpy 2>&1 >/dev/null | grep -E "vdlssg|elapsed|Output"
echo
echo "== 同样图无 FrameGen（对照）"
sed 's/^out = core.vdlssg.FrameGen.*$/out = src/' vdlssg_r82.vpy > plain_r82.vpy
/usr/bin/time -f "elapsed %e s" "$SP/vspipe.exe" - plain_r82.vpy 2>&1 >/dev/null | grep -E "elapsed|Output"
