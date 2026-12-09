#!/usr/bin/env bash
# gpu-in 稳定性测试：同一配置连跑 N 次，看每次导入了多少帧、是否崩
source "$(dirname "$0")/env.sh"
cd "$ROOT"

export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
OUT="$ROOT/results/gpu-in"
mkdir -p "$OUT"

s="${1:-nv12_bt709_tv}"
vpy="${2:-$ROOT/test/import_only.vpy}"
tag="${3:-stab}"
n="${4:-3}"

for i in $(seq 1 "$n"); do
    timeout 60 "$MPV" "$ROOT/matrix/fmt/$s.mkv" --no-config --focus-on=never --no-audio \
        --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan --untimed --length=2 \
        --msg-level=all=info,vapoursynth=debug,vf=debug \
        --vf="vapoursynth=file=$(cygpath -m "$vpy"):gpu-in" \
        > "$OUT/$tag$i-$s.log" 2>&1
    echo "run$i EXIT=$? imported=$(grep -ac 'imported frame' "$OUT/$tag$i-$s.log") \
notready=$(grep -ac 'not ready' "$OUT/$tag$i-$s.log") \
busy=$(grep -ac 'still busy' "$OUT/$tag$i-$s.log")"
done
