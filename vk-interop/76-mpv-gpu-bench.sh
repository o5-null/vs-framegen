# GPU 零拷贝 vs CPU 参考：1080p / 4K 两档吞吐（--untimed，绕过播放时钟）
set -u
cd "$(dirname "$0")"
export PATH="$PWD/prefix/bin:/clang64/bin:/usr/bin"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$PWD/vs-plugin"
MPV="$PWD/mpv-src/build-interop/mpv.exe"

bench() { # $1 vpy $2 标签 $3 尺寸 $4 帧数
    local t0=$(date +%s%N)
    "$MPV" --vo=gpu-next --gpu-api=vulkan --hwdec=no --no-config --focus-on=never --untimed \
        --frames="$4" --vf="vapoursynth=$1" \
        "av://lavfi:testsrc=size=$3:rate=25:duration=30" >/dev/null 2>&1
    local t1=$(date +%s%N)
    python - "$2" "$t0" "$t1" "$4" <<'PY'
import sys
label, t0, t1, n = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
ms = (t1 - t0) / 1e6
print(f"{label}: {ms:.0f} ms / {n} 帧 = {ms/n:.2f} ms/帧")
PY
}

for size in 1920x1080 3840x2160; do
    echo "== $size =="
    bench "test/mpv_gpu.vpy"     "GPU 零拷贝" "$size" 60
    bench "test/mpv_gpu_cpu.vpy" "CPU 参考"   "$size" 60
done
