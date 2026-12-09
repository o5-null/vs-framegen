#!/usr/bin/env bash
# 单次校验层运行：可选脚本 / 额外 env。用法: bash 92-val-once.sh <vpy> <tag> [env=val ...]
source "$(dirname "$0")/env.sh"
cd "$ROOT"

export PATH="C:/software/Vulkan-sdk/Bin:C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"
export VS_VULKAN_VALIDATION=1
export VK_LAYER_PATH="C:/software/Vulkan-sdk/Bin"

vpy="$1"; tag="$2"; shift 2 || true
log="/tmp/once-$tag.log"

env "$@" timeout 60 "$ROOT/mpv-src/build-interop/mpv.exe" \
    "$ROOT/matrix/fmt/nv12_bt709_tv.mkv" --no-config --focus-on=never --no-audio \
    --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan --untimed --length=1 \
    --msg-level=all=debug \
    --vf="vapoursynth=file=$(cygpath -m "$vpy"):gpu-in" > "$log" 2>&1

echo "tag=$tag imported=$(grep -ac 'imported frame' "$log" || true) \
bind=$(grep -ac vkBindBufferMemory "$log" || true) \
lost=$(grep -ac DEVICE_LOST "$log" || true)"
grep -a "bufferDeviceAddress" "$log" | head -2
grep -ao "VUID-[A-Za-z0-9_-]*" "$log" | sort | uniq -c
