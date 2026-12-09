#!/usr/bin/env bash
# 真实视频：VS 输出 GPU 帧交给 mpv（输入解码方式可用参数切换）
set -u
source "$(dirname "$0")/env.sh"
cd "$ROOT"
export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"
MPV="$ROOT/mpv-src/build-interop/mpv.exe"
CLIP="${CLIP:-$ROOT/matrix/fmt/nv12_bt709_tv.mkv}"
HW="${HW:-nvdec}"
OUT="${OUT:-mpv-gpu-real.log}"

"$MPV" --no-config --focus-on=never --no-audio --frames=120 \
    --vo=gpu-next --gpu-api=vulkan --hwdec="$HW" \
    --vf=vapoursynth=test/mpv_gpu_video.vpy "$CLIP" \
    --log-file="$ROOT/$OUT" >/dev/null 2>&1
rc=$?

echo "== $OUT (hwdec=$HW) rc=$rc =="
grep -a "GPU path enabled" "$ROOT/$OUT" | head -1
grep -a "output node residency" "$ROOT/$OUT" | head -1
grep -a "input: fmt=" "$ROOT/$OUT" | sort -u | head -3
grep -a "finished playback" "$ROOT/$OUT" | head -1
grep -a "failed\|Error\|error" "$ROOT/$OUT" | grep -av "residency" | head -3
