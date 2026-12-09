#!/usr/bin/env bash
# 真实视频吞吐：GPU 零拷贝输出 vs CPU 参考输出（同一文件、同一解码方式）
set -u
cd "$(dirname "$0")"
source "$PWD/env.sh"
export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PWD/mpv-src/build-interop"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$PWD/vs-plugin"
MPV="$PWD/mpv-src/build-interop/mpv.exe"
CLIP="${CLIP:-$PWD/matrix/fmt/nv12_bt709_tv.mkv}"
HW="${HW:-nvdec}"
N="${N:-300}"

bench() { # $1 vpy, $2 标签
    local t0=$(date +%s%N)
    "$MPV" --no-config --focus-on=never --no-audio --untimed --frames="$N" \
        --vo=gpu-next --gpu-api=vulkan --hwdec="$HW" \
        --vf="vapoursynth=$1" "$CLIP" >/dev/null 2>&1
    local t1=$(date +%s%N)
    python - "$2" "$t0" "$t1" "$N" <<'PY'
import sys
label, t0, t1, n = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
ms = (t1 - t0) / 1e6
print(f"{label}: {ms:.0f} ms / {n} 帧 = {ms/n:.2f} ms/帧")
PY
}

bench "test/mpv_gpu_video.vpy" "GPU 零拷贝 (输出不落 CPU)"
bench "test/mpv_gpu_download.vpy" "GPU 处理 + 显式回读"
