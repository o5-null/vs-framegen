#!/usr/bin/env bash
# gpu-in 对照：同一 vpy、同一 mpv 参数，关掉 gpu-in（CPU 上传路径）跑同样时长
source "$(dirname "$0")/env.sh"
cd "$ROOT"

export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
OUT="$ROOT/results/gpu-in"
mkdir -p "$OUT"

s="${1:-nv12_bt709_tv}"
vpy="${2:-$ROOT/test/import_only.vpy}"
tag="${3:-baseline}"
gf="${4:-}"
extra=""
[ -n "$gf" ] && extra=":gpu-in"

timeout 60 "$MPV" "$ROOT/matrix/fmt/$s.mkv" --no-config --focus-on=never --no-audio \
    --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan --untimed --length=2 \
    --msg-level=all=info,vapoursynth=debug,vf=debug \
    --vf="vapoursynth=file=$(cygpath -m "$vpy")$extra" \
    > "$OUT/$tag-$s.log" 2>&1
echo "EXIT=$?"
echo "imported=$(grep -ac 'imported frame' "$OUT/$tag-$s.log") \
devlost=$(grep -ac 'DEVICE_LOST' "$OUT/$tag-$s.log")"
