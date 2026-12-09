#!/usr/bin/env bash
# 单样本截图对比：用法 shotcmp.sh <样本名>
source "$(dirname "$0")/env.sh"
cd "$ROOT"
s="$1"
MPV="$ROOT/mpv-src/build-main/mpv.exe"
OUT="$ROOT/results/safe"
mkdir -p "$OUT"
IN="$ROOT/matrix/fmt/$s.mkv"
[ -f "$IN" ] || { echo "missing $IN"; exit 1; }

rm -f "$OUT/plain-$s.png" "$OUT/gpu-$s.png"
timeout 40 "$MPV" "$IN" --no-config --focus-on=never --geometry=4000:3000 --no-border --vo=gpu-next --gpu-api=vulkan \
    --start=1.0 --pause --no-audio --script="$ROOT/shot_pause.lua" \
    --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="plain-$s" \
    --msg-level=all=error > "$OUT/play-plain-$s.log" 2>&1
timeout 40 "$MPV" "$IN" --no-config --focus-on=never --geometry=4000:3000 --no-border --vo=gpu-next --gpu-api=vulkan \
    --vf=vsgpu --start=1.0 --pause --no-audio --script="$ROOT/shot_pause.lua" \
    --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="gpu-$s" \
    --msg-level=all=warn,vsgpu=info > "$OUT/play-gpu-$s.log" 2>&1

dis=$(grep -c "Disabling filter" "$OUT/play-gpu-$s.log")
if [ -f "$OUT/plain-$s.png" ] && [ -f "$OUT/gpu-$s.png" ]; then
  hp=$(md5sum "$OUT/plain-$s.png" | cut -d' ' -f1)
  hg=$(md5sum "$OUT/gpu-$s.png" | cut -d' ' -f1)
  [ "$hp" = "$hg" ] && r=MATCH || r=DIFF
else
  r="NO-IMG"
fi
echo "RESULT $s $r disable=$dis"
