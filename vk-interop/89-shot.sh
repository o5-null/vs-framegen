#!/usr/bin/env bash
# 单帧截图对比：把 vpy 作为参数，用来看导入的像素是否正确（vo=Vulkan、硬件截图）
source "$(dirname "$0")/env.sh"
cd "$ROOT"

export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
OUT="$ROOT/results/gpu-in/frames"
mkdir -p "$OUT"

s="${1:-nv12_bt709_tv}"
vpy="${2:-$ROOT/test/mpv_cpu_video.vpy}"
tag="${3:-shot}"
start="${4:-1.0}"
mode="${5:-gpu}"    # gpu / cpu
vf="vapoursynth=file=$(cygpath -m "$vpy")"
[ "$mode" = gpu ] && vf="$vf:gpu-in"

rm -f "$OUT/$tag.png"
timeout 60 "$MPV" "$ROOT/matrix/fmt/$s.mkv" --no-config --focus-on=never --geometry=4000:3000 --no-border --no-audio \
    --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan \
    --start="$start" --pause --script="$ROOT/shot_pause.lua" \
    --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="$tag" \
    --screenshot-sw=no --msg-level=all=warn,vapoursynth=info \
    --vf="$vf" > "$OUT/$tag.log" 2>&1
echo "rc=$? file=$(ls -la "$OUT/$tag.png" 2>/dev/null | wc -l)"
