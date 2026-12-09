#!/usr/bin/env bash
# gpu-in 实时播放测试（不加 --untimed）
source "$(dirname "$0")/env.sh"
cd "$ROOT"

export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
OUT="$ROOT/results/gpu-in"
mkdir -p "$OUT"

s="${1:-nv12_bt709_tv}"
vpy="${2:-$ROOT/test/import_only.vpy}"
tag="${3:-realtime}"
len="${4:-3}"

timeout 90 "$MPV" "$ROOT/matrix/fmt/$s.mkv" --no-config --focus-on=never --no-audio \
    --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan --length="$len" \
    --msg-level=all=info,vapoursynth=debug,vf=debug \
    --vf="vapoursynth=file=$(cygpath -m "$vpy"):gpu-in" \
    > "$OUT/$tag-$s.log" 2>&1
rc=$?
echo "EXIT=$rc imported=$(grep -ac 'imported frame' "$OUT/$tag-$s.log") \
notready=$(grep -ac 'not ready' "$OUT/$tag-$s.log") \
devlost=$(grep -ac 'DEVICE_LOST' "$OUT/$tag-$s.log")"
grep -a 'imported frame' "$OUT/$tag-$s.log" | tail -3
