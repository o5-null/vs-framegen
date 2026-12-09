#!/usr/bin/env bash
# 定向实验：同一配置连跑 N 次，统计出现 DEVICE_LOST / device reset 的次数。
# 用法: bash 90-vs-crash-rate.sh <tag> <runs> [env=val ...]
source "$(dirname "$0")/env.sh"
cd "$ROOT"
set +e

export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
VPY="$(cygpath -m "$ROOT/test/${VPYNAME:-import_only.vpy}")"
tag="$1"; runs="$2"; shift 2 || true

bad=0
imp=0
for i in $(seq 1 "$runs"); do
    log="/tmp/rate-$tag-$i.log"
    env "$@" timeout 60 "$MPV" "$ROOT/matrix/fmt/nv12_bt709_tv.mkv" --no-config --focus-on=never --no-audio \
        --vo=${VO:-gpu-next} --gpu-api=vulkan --hwdec=vulkan --untimed --length=1 \
        --msg-level=all=info,vapoursynth=debug \
        --vf="vapoursynth=file=$VPY:gpu-in" > "$log" 2>&1
    lost=$(grep -ac DEVICE_LOST "$log" || true)
    reset=$(grep -ac "device was reset" "$log" || true)
    got=$(grep -ac "imported frame" "$log" || true)
    imp=$((imp + got))
    if [ $((lost + reset)) -gt 0 ]; then
        bad=$((bad + 1))
        echo "  run$i CRASH imported=$got lost=$lost reset=$reset"
    else
        echo "  run$i ok imported=$got"
    fi
done
echo "RESULT $tag bad=$bad/$runs imported_total=$imp"
