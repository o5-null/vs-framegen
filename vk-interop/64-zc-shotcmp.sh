#!/usr/bin/env bash
# CUDA 零拷贝单样本截图对比：用法 zc-shotcmp.sh <样本名> [额外格式后缀]
source "$(dirname "$0")/env.sh"
cd "$ROOT"
s="$1"
MPV="$ROOT/mpv-src/build-main/mpv.exe"
OUT="$ROOT/results/zc"
mkdir -p "$OUT"
IN="$ROOT/matrix/fmt/$s.mkv"
[ -f "$IN" ] || { echo "missing $IN"; exit 1; }

rm -f "$OUT/plain-$s.png" "$OUT/zc-$s.png"
timeout 60 "$MPV" "$IN" --no-config --focus-on=never --geometry=4000:3000 --no-border --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec \
    --start=1.0 --pause --no-audio --script="$ROOT/shot_pause.lua" \
    --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="plain-$s" \
    --msg-level=all=error > "$OUT/play-plain-$s.log" 2>&1
timeout 60 "$MPV" "$IN" --no-config --focus-on=never --geometry=4000:3000 --no-border --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec \
    --vf=vsgpu=zero-copy=1:verbose=2 --start=1.0 --pause --no-audio \
    --script="$ROOT/shot_pause.lua" \
    --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="zc-$s" \
    --msg-level=all=warn,vsgpu=info > "$OUT/play-zc-$s.log" 2>&1

dis=$(grep -c "Disabling filter" "$OUT/play-zc-$s.log")
zc=$(grep -c "CUDA 零拷贝:" "$OUT/play-zc-$s.log")
to=$(grep -c "回收超时" "$OUT/play-zc-$s.log")
if [ -f "$OUT/plain-$s.png" ] && [ -f "$OUT/zc-$s.png" ]; then
  hp=$(md5sum "$OUT/plain-$s.png" | cut -d' ' -f1)
  hz=$(md5sum "$OUT/zc-$s.png" | cut -d' ' -f1)
  [ "$hp" = "$hz" ] && r=MATCH || r=DIFF
else
  r="NO-IMG"
fi
echo "RESULT $s $r disable=$dis zero-copy=$zc timeouts=$to"
