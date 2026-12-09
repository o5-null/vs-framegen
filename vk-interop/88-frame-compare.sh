#!/usr/bin/env bash
# 逐帧精确对比：同一 --start 下比较 CPU / gpu-in 的截图，并检查是否存在帧错位
source "$(dirname "$0")/env.sh"
cd "$ROOT"

export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
OUT="$ROOT/results/gpu-in/frames"
mkdir -p "$OUT"
rm -f "$OUT"/*.png

s="${1:-nv12_bt709_tv}"
vpy="$(cygpath -m "$ROOT/test/mpv_cpu_video.vpy")"

grab() { # grab <tag> <start> <mode>
    local tag="$1" start="$2" mode="$3"
    local vf="vapoursynth=file=$vpy"
    [ "$mode" = gpu ] && vf="$vf:gpu-in"
    timeout 60 "$MPV" "$ROOT/matrix/fmt/$s.mkv" --no-config --focus-on=never --geometry=4000:3000 --no-border --no-audio \
        --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan \
        --start="$start" --pause --script="$ROOT/shot_pause.lua" \
        --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="$tag" \
        --screenshot-sw=no --msg-level=all=warn,vapoursynth=info \
        --vf="$vf" > "$OUT/$tag.log" 2>&1
}

grab "cpu-t1000" 1.0000 cpu
grab "gpu-t1000" 1.0000 gpu
grab "cpu-t1033" 1.0333 cpu
grab "cpu-t0967" 0.9667 cpu

cd "$OUT" && md5sum *.png 2>/dev/null | sort
