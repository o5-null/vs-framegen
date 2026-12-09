#!/usr/bin/env bash
# 输入侧零拷贝的*解码*验收：播放到 EOF（不加 --pause），只统计导入帧数与耗时。
# 用法: bash 78-gpu-in-decode.sh <样本> <vpy> [tag]
source "$(dirname "$0")/env.sh"
cd "$ROOT"

export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
OUT="$ROOT/results/gpu-in"
mkdir -p "$OUT"

s="${1:?sample}"
vpy="${2:?vpy}"
tag="${3:-decode}"

timeout 300 "$MPV" "$ROOT/matrix/fmt/$s.mkv" --no-config --focus-on=never --no-audio \
    --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan --untimed --length=5 \
    --msg-level=all=info,vapoursynth=debug,vf=debug \
    --vf="vapoursynth=file=$(cygpath -m "$vpy"):gpu-in" \
    > "$OUT/$tag-$s.log" 2>&1
echo "EXIT=$?"
echo "imported=$(grep -ac 'imported frame' "$OUT/$tag-$s.log")"
echo "fallback=$(grep -ac 'falling back' "$OUT/$tag-$s.log")"
grep -a 'gpu-in:.*frames imported' "$OUT/$tag-$s.log"
grep -a -E 'fatal|Segmentation|error' "$OUT/$tag-$s.log" | head -5
