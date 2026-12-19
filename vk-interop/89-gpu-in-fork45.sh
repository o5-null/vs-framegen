#!/usr/bin/env bash
# 用 fork 的 VSScript.dll（4.5，含 clearOutputs）跑一次 P010 gpu-in 整段，验证 4.5 分支不崩。
cd /e/code/dlssg-vfi/vk-interop || exit 1
source ./env.sh
set +e
export PATH="/c/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$PWD/vs-plugin"
export VSSCRIPT_PATH="$PWD/dev/mpv-playkit-resident/VSScript.dll"
LOG=results/gpu-in-accept/eof-p010-fork45.log
timeout 60 mpv-src/build-interop/mpv.exe matrix/fmt/p010_bt709_tv.mkv \
  --no-config --focus-on=never --geometry=4000:3000 --no-border \
  --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec --no-audio \
  --length=4 --untimed --msg-level=all=info,vapoursynth=info \
  --vf="vapoursynth=file=test/mpv_cpu_video.vpy:gpu-in" > "$LOG" 2>&1
echo "fork45 EOF rc=$?"
grep -a 'frames imported\|teardown:\|clearOutputs' "$LOG" | tail -5
