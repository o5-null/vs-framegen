#!/usr/bin/env bash
set -u
cd /e/code/dlssg-vfi/vk-interop/test
SP=/clang64/lib/python3.14/site-packages/vapoursynth
export PATH="$SP:/clang64/bin:/usr/bin:$PATH"
echo "== 60->120 frames 720p 运动图, 输出到 stdout(含下载)"
/usr/bin/time -f "elapsed %e s" "$SP/vspipe.exe" - vdlssg_motion.vpy 2>&1 >/dev/null | grep -E "vdlssg|elapsed|Output|error"
echo
echo "== 对照: 不做 FrameGen, 60 frames"
sed 's/^out = core.vdlssg.FrameGen.*$/out = moving/' vdlssg_motion.vpy > motion_plain.vpy
/usr/bin/time -f "elapsed %e s" "$SP/vspipe.exe" - motion_plain.vpy 2>&1 >/dev/null | grep -E "elapsed|Output"
