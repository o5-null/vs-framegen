#!/usr/bin/env bash
# 单次暂停截图 + 退出测试：把退出码和日志尾部写进结果文件，避免交互式 shell 丢输出。
# 用法: bash 94-pause-exit.sh <tag> [env=val ...]
source "$(dirname "$0")/env.sh"
cd "$ROOT"
set +e     # env.sh 里开了 -e，这里要拿退出码做判断

export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"

tag="$1"; shift || true
out="$ROOT/results/gpu-in/pause-$tag"
rm -rf "$out"; mkdir -p "$out"
log="$out/run.log"

env "$@" timeout 30 "$ROOT/mpv-src/build-interop/mpv.exe" \
    "$ROOT/matrix/fmt/nv12_bt709_tv.mkv" --no-config --focus-on=never --geometry=4000:3000 --no-border --no-audio \
    --vo=${VO:-gpu-next} --gpu-api=vulkan --hwdec=vulkan --start=${START:-1.0} --pause \
    --script="$ROOT/shot_pause.lua" --screenshot-dir="$out" \
    --screenshot-format=png --screenshot-template=shot --screenshot-sw=no \
    --msg-level=all=${LVL:-warn},vapoursynth=info \
    --vf="${VFARGS:-vapoursynth=file=$(cygpath -m "$ROOT/test/mpv_cpu_video.vpy"):gpu-in}" \
    > "$log" 2>&1
rc=$?
{
    echo "tag=$tag rc=$rc"
    ls -1 "$out"/*.png 2>/dev/null
    tail -3 "$log"
} > "$out/result.txt"
