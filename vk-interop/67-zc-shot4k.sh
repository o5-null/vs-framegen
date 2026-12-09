#!/usr/bin/env bash
# 4K 单帧截图对比（零拷贝 vs plain），严格模式确认无回退
source "$(dirname "$0")/env.sh"
cd "$ROOT"
MPV="$ROOT/mpv-src/build-main/mpv.exe"
OUT="$ROOT/results/zc"
IN="$ROOT/matrix/hevc_2160p.mkv"
mkdir -p "$OUT"

rm -f "$OUT/plain-4k.png" "$OUT/zc-4k.png"
timeout 90 "$MPV" "$IN" --no-config --focus-on=never --geometry=4000:3000 --no-border --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec \
    --frames=1 --start=1.0 --pause --no-audio --script="$ROOT/shot_pause.lua" \
    --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="plain-4k" \
    --msg-level=all=error > "$OUT/p-4k.log" 2>&1
timeout 90 "$MPV" "$IN" --no-config --focus-on=never --geometry=4000:3000 --no-border --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec \
    --frames=1 --vf=vsgpu=zero-copy=2:verbose=2 --start=1.0 --pause --no-audio \
    --script="$ROOT/shot_pause.lua" \
    --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="zc-4k" \
    --msg-level=all=warn,vsgpu=info > "$OUT/z-4k.log" 2>&1

md5sum "$OUT/plain-4k.png" "$OUT/zc-4k.png" 2>&1
grep -n '严格\|零拷贝:' "$OUT/z-4k.log" | head -3
