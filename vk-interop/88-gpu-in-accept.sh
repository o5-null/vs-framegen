#!/usr/bin/env bash
# gpu-in 验收（输入侧零拷贝）：
#   1) NV12 / P010 各一次确定性截图，gpu-in 与 CPU 上传逐字节比对；
#   2) NV12 / P010 各一次整段播放，记录 rc、导入帧数与每帧耗时。
# 注意：build-interop 里的旧 VSScript.dll 会挡住 site-packages 的新版，
# 所以显式用 VSSCRIPT_PATH 指定（vf_vapoursynth.c 支持这个环境变量）。
source "$(dirname "$0")/env.sh"
cd "$ROOT"
set +e

export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"
export VSSCRIPT_PATH="C:/msys64/clang64/lib/python3.14/site-packages/vapoursynth/vsscript.dll"

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
OUT="$ROOT/results/gpu-in-accept"
mkdir -p "$OUT"

VPY="$(cygpath -m "$ROOT/test/mpv_cpu_video.vpy")"
LUA="$ROOT/shot_pause_1s.lua"

common=(
    --no-config --focus-on=never --geometry=4000:3000 --no-border
    --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan --no-audio
)

shot() { # shot <sample> <tag> <gpu-in?>
    local s="$1" tag="$2" gf="$3"
    local extra=""
    [ "$gf" = 1 ] && extra=":gpu-in"
    rm -f "$OUT/$tag-$s.png"
    timeout 60 "$MPV" "$ROOT/matrix/fmt/$s.mkv" "${common[@]}" \
        --start=1.0 --pause --script="$LUA" --screenshot-sw=no \
        --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="$tag-$s" \
        --msg-level=all=info,vapoursynth=debug \
        --vf="vapoursynth=file=$VPY$extra" \
        > "$OUT/$tag-$s.log" 2>&1
    echo "$tag-$s rc=$?"
}

for s in nv12_bt709_tv p010_bt709_tv; do
    shot "$s" cpu 0
    shot "$s" gpu 1
    if [ -f "$OUT/cpu-$s.png" ] && [ -f "$OUT/gpu-$s.png" ]; then
        hc=$(md5sum "$OUT/cpu-$s.png" | cut -d' ' -f1)
        hg=$(md5sum "$OUT/gpu-$s.png" | cut -d' ' -f1)
        [ "$hc" = "$hg" ] && r=MATCH || r=DIFF
        echo "SHOT $s $r cpu=$hc gpu=$hg"
    else
        echo "SHOT $s NO-IMG"
    fi
    echo "  imported=$(grep -ac 'imported frame' "$OUT/gpu-$s.log")" \
         "device_lost=$(grep -ac 'DEVICE_LOST' "$OUT/gpu-$s.log")"
done

for s in nv12_bt709_tv p010_bt709_tv; do
    timeout 60 "$MPV" "$ROOT/matrix/fmt/$s.mkv" "${common[@]}" \
        --length=4 --untimed --msg-level=all=info,vapoursynth=info \
        --vf="vapoursynth=file=$VPY:gpu-in" > "$OUT/eof-$s.log" 2>&1
    echo "EOF $s rc=$? $(grep -a 'frames imported' "$OUT/eof-$s.log" | tail -1 | sed 's/^\[vapoursynth\] //')"
done
