#!/usr/bin/env bash
# 用 lldb 抓 gpu-in 崩溃栈（没有符号也能看出崩在哪个模块）
source "$(dirname "$0")/env.sh"
cd "$ROOT"

export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"
export VSI_NO_RELEASE=1

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
OUT="$ROOT/results/gpu-in"
mkdir -p "$OUT"

s="${1:-nv12_bt709_tv}"
vpy="${2:-$ROOT/test/import_only.vpy}"

cd "$ROOT/mpv-src/build-interop"
timeout 180 lldb --batch \
    -o "settings set stop-line-count-before 3" \
    -o "settings set stop-line-count-after 12" \
    -o "run" \
    -o "bt" \
    -o "quit" \
    -- "$MPV" "$ROOT/matrix/fmt/$s.mkv" --no-config --focus-on=never --no-audio \
    --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan --length=3 \
    --msg-level=all=info,vapoursynth=debug,vf=debug \
    --vf="vapoursynth=file=$(cygpath -m "$vpy"):gpu-in" \
    > "$OUT/lldb-$s.log" 2>&1
echo "EXIT=$? (lldb)"
grep -a -n 'stop reason\|frame #\|EXC_BAD\|SIGSEGV' "$OUT/lldb-$s.log" | head -25
