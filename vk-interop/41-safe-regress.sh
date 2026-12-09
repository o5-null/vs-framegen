#!/usr/bin/env bash
# 安全回归：暂停在固定位置各截 1 帧，plain vs vsgpu 逐字节比对（确定性取帧）
source "$(dirname "$0")/env.sh"
cd "$ROOT"
MPV="$ROOT/mpv-src/build-main/mpv.exe"
OUT="$ROOT/results/safe"
mkdir -p "$OUT"

for s in nv12_bt709_tv rgb_gbrp_bt709 p010_bt709_tv; do
  IN="$ROOT/matrix/fmt/$s.mkv"
  [ -f "$IN" ] || { echo "[skip] $s"; continue; }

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
  echo "[shot] $s $r disable=$dis"
done
