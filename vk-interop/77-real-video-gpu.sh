# 真实视频 + GPU 零拷贝输出/CPU 参考输出的吞吐对比
set -u
cd "$(dirname "$0")"
export PATH="$PWD/prefix/bin:/clang64/bin:/usr/bin"
MPV="$PWD/mpv-src/build-interop/mpv.exe"
SRC="E:/code/dlssg-vfi/测试数据/1080p.mkv"
[ -f "$SRC" ] || SRC="E:/code/dlssg-vfi/测试数据/ah_1080p10.mkv"

bench() { # $1 vpy, $2 标签, $3 hwdec
    local t0=$(date +%s%N)
    "$MPV" --vo=gpu-next --gpu-api=vulkan --hwdec="$3" --no-config --focus-on=never --untimed \
        --frames=120 --vf="vapoursynth=$1" "$SRC" >/dev/null 2>&1
    local t1=$(date +%s%N)
    python - "$2" "$t0" "$t1" <<'PY'
import sys
label, t0, t1 = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
ms = (t1 - t0) / 1e6
print(f"{label}: {ms:.0f} ms / 120 帧 = {ms/120:.2f} ms/帧")
PY
}

bench "test/mpv_gpu_video.vpy"     "真实视频 GPU 输出" "no"
bench "test/mpv_gpu_cpu.vpy"        "合成 CPU 参考"    "no"
