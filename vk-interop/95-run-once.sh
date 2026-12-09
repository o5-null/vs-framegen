#!/usr/bin/env bash
# 直接跑一次（不定时长），把 stdout/stderr/退出码写进文件：调试崩溃用
source "$(dirname "$0")/env.sh"
cd "$ROOT"
set +e
export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"

tag="${1:-crashtest}"; shift || true
out="$ROOT/results/gpu-in/$tag"; rm -rf "$out"; mkdir -p "$out"
env "$@" timeout 90 "$ROOT/mpv-src/build-interop/mpv.exe" \
    "$ROOT/matrix/fmt/nv12_bt709_tv.mkv" --no-config --focus-on=never --no-audio \
    --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan \
    --frames=40 \
    --msg-level=all=${LVL:-warn},vapoursynth=trace \
    --vf="vapoursynth=file=$(cygpath -m "$ROOT/test/mpv_cpu_video.vpy"):gpu-in" \
    > "$out/run.log" 2>&1
echo "rc=$?" > "$out/rc.txt"
