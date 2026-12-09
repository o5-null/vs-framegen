#!/usr/bin/env bash
# gpu-in 诊断：带自检（每帧等自己的信号量）跑几帧，看提交是否完成
source "$(dirname "$0")/env.sh"
cd "$ROOT"

export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"
export VSI_SELFCHECK=1

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
OUT="$ROOT/results/gpu-in"
mkdir -p "$OUT"

s="${1:-nv12_bt709_tv}"
vpy="${2:-$ROOT/test/import_only.vpy}"
tag="${3:-selfcheck}"

timeout 60 "$MPV" "$ROOT/matrix/fmt/$s.mkv" --no-config --focus-on=never --no-audio \
    --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan --untimed --length=3 \
    --msg-level=all=info,vapoursynth=debug,vf=debug \
    --vf="vapoursynth=file=$(cygpath -m "$vpy"):gpu-in" \
    > "$OUT/$tag-$s.log" 2>&1
echo "EXIT=$?"
grep -a 'selfcheck' "$OUT/$tag-$s.log" | head -20
echo "--- last lines"
tail -8 "$OUT/$tag-$s.log"
