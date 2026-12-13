#!/usr/bin/env bash
# 诊断：P010 + gpu-in 的 VO 截图为常量。分别开/关 shift 与 interleave 分支，
# 看哪个组合能让 VO 渲染正确（与 CPU 参考 4a86b450… 一致）。
source "$(dirname "$0")/env.sh"
cd "$ROOT"
set +e
export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"
export VSSCRIPT_PATH="C:/msys64/clang64/lib/python3.14/site-packages/vapoursynth/vsscript.dll"

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
OUT="$ROOT/results/p010-probe"
mkdir -p "$OUT"
VPY="$(cygpath -m "$ROOT/test/mpv_cpu_video.vpy")"
S=p010_bt709_tv
# hwdec 值从验收脚本里取，避免在这里重复写死
HW=$(grep -o -- '--hwdec=[^ ]*' "$ROOT/88-gpu-in-accept.sh" | head -1)
echo "using $HW"

run() { # run <tag> [env assignments...]
    local tag="$1"; shift
    rm -f "$OUT/$tag.png"
    env "$@" timeout 60 "$MPV" "$ROOT/matrix/fmt/$S.mkv" \
        --no-config --focus-on=never --geometry=4000:3000 --no-border \
        --vo=gpu-next --gpu-api=vulkan "$HW" --no-audio \
        --start=1.0 --pause --script="$ROOT/shot_pause_1s.lua" --screenshot-sw=no \
        --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="$tag" \
        --msg-level=all=info,vapoursynth=debug \
        --vf="vapoursynth=file=$VPY:gpu-in" > "$OUT/$tag.log" 2>&1
    echo "$tag rc=$?"
}

run base
run ilv_shift VSI_ILV=1 VSI_SHIFT10=1
run ilv VSI_ILV=1
run shift VSI_SHIFT10=1

python - "$OUT" <<'EOF'
import sys, hashlib, os
try:
    from PIL import Image
except ImportError:
    Image = None
d = sys.argv[1]
ref = "4a86b450a4d2bc8b0d3ba9c0a5a1e6f4"
for f in sorted(os.listdir(d)):
    if not f.endswith(".png"): continue
    p = os.path.join(d, f)
    h = hashlib.md5(open(p, "rb").read()).hexdigest()
    px = ""
    if Image:
        im = Image.open(p).convert("RGBA")
        w, hh = im.size
        px = "px=%s" % (im.getpixel((w // 2, hh // 2)),)
    print("%-12s %s %s" % (f[:-4], h, px))
EOF
