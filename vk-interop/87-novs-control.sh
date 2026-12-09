#!/usr/bin/env bash
# 对照：不挂 VapourSynth，只做 Vulkan 硬解 + Vulkan VO，看 10bit 是否会自己丢设备
source "$(dirname "$0")/env.sh"
cd "$ROOT"

export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
MPV="$ROOT/mpv-src/build-interop/mpv.exe"
OUT="$ROOT/results/gpu-in"
mkdir -p "$OUT"

s="${1:-p010_bt709_tv}"
tag="${2:-novs}"

timeout 60 "$MPV" "$ROOT/matrix/fmt/$s.mkv" --no-config --focus-on=never --no-audio \
    --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan --length=4 \
    --msg-level=all=warn \
    > "$OUT/$tag-$s.log" 2>&1
echo "EXIT=$? devlost=$(grep -ac 'DEVICE_LOST' "$OUT/$tag-$s.log")"
