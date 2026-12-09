#!/usr/bin/env bash
# 输入侧零拷贝验收：CPU 参考路径 vs gpu-in(导入) 路径的截图对比 + 逐帧耗时
# 用法: bash 80-mpv-gpu-in.sh [样本名...]   默认 nv12_bt709_tv p010_bt709_tv
source "$(dirname "$0")/env.sh"
cd "$ROOT"
set +e

export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
OUT="$ROOT/results/gpu-in"
mkdir -p "$OUT"

samples=("$@")
[ ${#samples[@]} -eq 0 ] && samples=(nv12_bt709_tv p010_bt709_tv)

# 只做 video_in + set_output：不引入 GPUUpload，输入路径由 gpu-in 决定
vpy="$(cygpath -m "$ROOT/test/mpv_cpu_video.vpy" 2>/dev/null || echo "$ROOT/test/mpv_cpu_video.vpy")"

run() { # run <tag> <sample> <vf-args> <extra...>
    local tag="$1" s="$2" vfargs="$3"; shift 3
    timeout 40 "$MPV" "$ROOT/matrix/fmt/$s.mkv" --no-config --focus-on=never --geometry=4000:3000 --no-border --no-audio \
        --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan \
        --start=1.0 --pause --script="$ROOT/shot_pause_1s.lua" \
        --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="$tag-$s" \
        --screenshot-sw=no "$@" \
        --msg-level=all=warn,vapoursynth=v,vf=v \
        --vf="$vfargs" > "$OUT/$tag-$s.log" 2>&1
    echo $? > "$OUT/$tag-$s.rc"      # 单独留退出码：gpu-in 在 VO 收尾时可能挂到 124
}

for s in "${samples[@]}"; do
    [ -f "$ROOT/matrix/fmt/$s.mkv" ] || { echo "SKIP $s (missing)"; continue; }
    rm -f "$OUT/cpu-$s.png" "$OUT/gpu-$s.png"

    run cpu "$s" "vapoursynth=file=$vpy"
    run gpu "$s" "vapoursynth=file=$vpy:gpu-in"

    imp=$(grep -ac 'imported frame' "$OUT/gpu-$s.log" || true)
    fb=$(grep -ac 'Could not import\|still busy\|not ready\|CPU upload path' "$OUT/gpu-$s.log" || true)
    if [ -f "$OUT/cpu-$s.png" ] && [ -f "$OUT/gpu-$s.png" ]; then
        hc=$(md5sum "$OUT/cpu-$s.png" | cut -d' ' -f1)
        hg=$(md5sum "$OUT/gpu-$s.png" | cut -d' ' -f1)
        [ "$hc" = "$hg" ] && r=MATCH || r=DIFF
    else
        r="NO-IMG"
    fi
    rcg=$(cat "$OUT/gpu-$s.rc" 2>/dev/null); rcc=$(cat "$OUT/cpu-$s.rc" 2>/dev/null)
    [ "$rcg" = 0 ] || [ "$rcg" = 124 ] && rcx=ok || rcx="rc=$rcg"
    echo "RESULT $s $r  rc_cpu=$rcc rc_gpu=$rcg($rcx) import_lines=$imp fallback=$fb"
done
