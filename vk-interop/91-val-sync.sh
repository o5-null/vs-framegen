#!/usr/bin/env bash
# 开校验层 + 同步校验跑 N 次，只为在崩掉的那一次里抓到第一条 VUID。
source "$(dirname "$0")/env.sh"
cd "$ROOT"

export PATH="C:/software/Vulkan-sdk/Bin:C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"
export VS_VULKAN_VALIDATION=1
export VK_LAYER_PATH="C:/software/Vulkan-sdk/Bin"
export VK_LAYER_ENABLES="VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT"

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
VPY="$(cygpath -m "$ROOT/test/import_only.vpy")"
tag="${1:-val}"; runs="${2:-4}"

for i in $(seq 1 "$runs"); do
    log="/tmp/val-$tag-$i.log"
    timeout 60 "$MPV" "$ROOT/matrix/fmt/nv12_bt709_tv.mkv" --no-config --focus-on=never --no-audio \
        --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan --untimed --length=1 \
        --msg-level=all=info,vapoursynth=debug \
        --vf="vapoursynth=file=$VPY:gpu-in" > "$log" 2>&1
    vuid=$(grep -ac "VUID" "$log" || true)
    sync=$(grep -ac "SYNC-HAZARD" "$log" || true)
    imp=$(grep -ac "imported frame" "$log" || true)
    echo "run$i imported=$imp vuid=$vuid sync=$sync"
    if [ "$sync" -gt 0 ]; then
        grep -a "SYNC-HAZARD" "$log" | head -3
    fi
done
