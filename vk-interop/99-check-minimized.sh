#!/usr/bin/env bash
# 找一种"不抢焦点、不挡视线、仍能渲染截图"的组合
cd /e/code/dlssg-vfi/vk-interop || exit 1
source ./env.sh >/dev/null 2>&1
MPV=./mpv-src/build-interop/mpv.exe
CLIP=matrix/fmt/nv12_bt709_tv.mkv
OUT=/tmp/minshot2
rm -rf "$OUT"; mkdir -p "$OUT"

run() {
  local name="$1"; shift
  timeout 30 "$MPV" "$CLIP" --no-config --no-audio --vo=gpu-next \
    --hwdec=no --start=1.0 --pause --script=./shot_pause.lua \
    --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="$name" \
    --screenshot-sw=no "$@" > "$OUT/$name.log" 2>&1
  local rc=$?
  local png
  png=$(ls "$OUT/$name"*.png 2>/dev/null | head -1)
  local err
  err=$(grep -c "Could not initialize" "$OUT/$name.log")
  printf '%s rc=%s png=%s vofail=%s\n' "$name" "$rc" "${png:-none}" "$err"
}

# 1) 基线：只不抢焦点
run base --gpu-api=vulkan --focus-on=never --geometry=4000:3000 --no-border
# 2) 移到屏幕外（假设 1920x1080，放在 4000,3000）
run offscreen --gpu-api=vulkan --focus-on=never --geometry=4000:3000 --no-border --geometry=4000:3000 --no-border
# 3) 最小化 + OpenGL 后端
run min_gl --gpu-api=opengl --gpu-context=win --focus-on=never --geometry=4000:3000 --no-border
# 4) 最小化 + Vulkan（对照，预期失败）
run min_vk --gpu-api=vulkan --focus-on=never --geometry=4000:3000 --no-border
