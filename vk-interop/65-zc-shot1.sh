#!/usr/bin/env bash
# 单帧（--frames=1）截图对比，验证零拷贝像素正确性
source "$(dirname "$0")/env.sh"
cd "$ROOT"
MPV="$ROOT/mpv-src/build-main/mpv.exe"
OUT="$ROOT/results/zc"
mkdir -p "$OUT"
IN="$ROOT/matrix/fmt/nv12_bt709_tv.mkv"

rm -f "$OUT/plain-t.png" "$OUT/zc-t.png"
timeout 60 "$MPV" "$IN" --no-config --focus-on=never --geometry=4000:3000 --no-border --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec \
    --frames=1 --start=1.0 --pause --no-audio --script="$ROOT/shot_pause.lua" \
    --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="plain-t" \
    --msg-level=all=error > "$OUT/p1.log" 2>&1
timeout 60 "$MPV" "$IN" --no-config --focus-on=never --geometry=4000:3000 --no-border --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec \
    --frames=1 --vf=vsgpu=zero-copy=2:verbose=2 --start=1.0 --pause --no-audio \
    --script="$ROOT/shot_pause.lua" \
    --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="zc-t" \
    --msg-level=all=warn,vsgpu=info > "$OUT/z1.log" 2>&1

md5sum "$OUT/plain-t.png" "$OUT/zc-t.png" 2>&1
grep -n '零拷贝\|超时\|回退' "$OUT/z1.log" | head -5
