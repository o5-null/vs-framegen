#!/usr/bin/env bash
# 参数化单帧截图对比：zc-shot <样本名> [vt=plain 模板后缀]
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
    --frames=1 --start=1.0 --pause --no-audio --script="$ROOT/shot_pause.lua" \
    --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="plain-$s" \
    --msg-level=all=error > "$OUT/p-$s.log" 2>&1
timeout 60 "$MPV" "$IN" --no-config --focus-on=never --geometry=4000:3000 --no-border --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec \
    --frames=1 --vf=vsgpu=zero-copy=2:verbose=2 --start=1.0 --pause --no-audio \
    --script="$ROOT/shot_pause.lua" \
    --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="zc-$s" \
    --msg-level=all=warn,vsgpu=info > "$OUT/z-$s.log" 2>&1

strict_fail=$(grep -c "严格零拷贝模式" "$OUT/z-$s.log" || true)
if [ -f "$OUT/plain-$s.png" ] && [ -f "$OUT/zc-$s.png" ]; then
  hp=$(md5sum "$OUT/plain-$s.png" | cut -d' ' -f1)
  hz=$(md5sum "$OUT/zc-$s.png" | cut -d' ' -f1)
  [ "$hp" = "$hz" ] && r=MATCH || r=DIFF
else
  r="NO-IMG"
fi
echo "RESULT $s $r strict_fail=$strict_fail"
grep -n '零拷贝\|严格\|失败' "$OUT/z-$s.log" | head -5
