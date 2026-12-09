#!/usr/bin/env bash
# gpu-in + Vulkan 校验层：抓我们自己的提交有没有 API 误用
source "$(dirname "$0")/env.sh"
cd "$ROOT"

export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"
export VK_LAYER_PATH="C:/software/Vulkan-sdk/Bin"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
export VK_LOADER_DEBUG=error,warn

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
OUT="$ROOT/results/gpu-in"
mkdir -p "$OUT"

s="${1:-nv12_bt709_tv}"
vpy="${2:-$ROOT/test/import_only.vpy}"
tag="${3:-validate}"

timeout 90 "$MPV" "$ROOT/matrix/fmt/$s.mkv" --no-config --focus-on=never --no-audio \
    --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan --untimed --length=2 \
    --msg-level=all=info,vapoursynth=debug,vf=debug \
    --vf="vapoursynth=file=$(cygpath -m "$vpy"):gpu-in" \
    > "$OUT/$tag-$s.log" 2>&1
echo "EXIT=$?"
echo "imported=$(grep -ac 'imported frame' "$OUT/$tag-$s.log")"
echo "validation=$(grep -ac 'VUID\|Validation Error' "$OUT/$tag-$s.log")"
grep -a -m 12 'VUID\|Validation Error' "$OUT/$tag-$s.log"
