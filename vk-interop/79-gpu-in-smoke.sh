#!/usr/bin/env bash
# gpu-in 冒烟：单样本、暂停截图，用来快速看导入路径是否生效（不判 md5）
# 用法: bash 79-gpu-in-smoke.sh [样本名] [tag] [额外 mpv 参数...]
source "$(dirname "$0")/env.sh"
cd "$ROOT"

export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
OUT="$ROOT/results/gpu-in"
mkdir -p "$OUT"

s="${1:-nv12_bt709_tv}"
tag="${2:-smoke}"
shift 2 2>/dev/null || true

# VSScript 是 Windows 进程，路径必须是 Windows 形式
vpy=$(cygpath -m "$ROOT/test/mpv_cpu_video.vpy")

timeout 90 "$MPV" "$ROOT/matrix/fmt/$s.mkv" --no-config --focus-on=never --geometry=4000:3000 --no-border --no-audio \
    --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan \
    --start=1.0 --pause --script="$ROOT/shot_pause.lua" \
    --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="$tag-$s" \
    --screenshot-sw=no "$@" \
    --msg-level=all=info,vapoursynth=debug,vf=debug \
    --vf="vapoursynth=file=$vpy:gpu-in" \
    > "$OUT/$tag-$s.log" 2>&1
echo "EXIT=$?"
grep -a -E 'gpu-in|imported|fallback|falling back|error|Error' "$OUT/$tag-$s.log" | head -30
