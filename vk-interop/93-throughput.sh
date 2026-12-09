#!/usr/bin/env bash
# 吞吐对比：同一段 --untimed 播放，比较 CPU 参考 / gpu-in(CPU 回读输出) 的墙钟时间。
source "$(dirname "$0")/env.sh"
cd "$ROOT"
set +e

export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
LEN="${1:-3}"

t() { # t <tag> <vpy> [extra-vf]
    local tag="$1" vpy="$2" extra="${3:-}"
    local s=$(date +%s%N)
    timeout 120 "$MPV" "$ROOT/matrix/fmt/nv12_bt709_tv.mkv" --no-config --focus-on=never --no-audio \
        --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan --untimed --length="$LEN" \
        --msg-level=all=info,vapoursynth=debug \
        --vf="vapoursynth=file=$(cygpath -m "$ROOT/test/$vpy")$extra" > "/tmp/thr-$tag.log" 2>&1
    local e=$(date +%s%N)
    local ms=$(( (e - s) / 1000000 ))
    local imp=$(grep -ac 'imported frame' "/tmp/thr-$tag.log" || true)
    local msf=$(grep -a 'ms/frame' "/tmp/thr-$tag.log" | tail -1)
    echo "$tag wall=${ms}ms imported=$imp $msf"
}

t cpu mpv_cpu_video.vpy ""
t gpuin mpv_cpu_video.vpy ":gpu-in"
