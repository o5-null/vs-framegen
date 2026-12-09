#!/usr/bin/env bash
# 配置 VapourSynth R82（含 GPU 支持），独立 prefix 避免污染现有 ffmpeg/mpv 构建
set -eu
ROOT=/e/code/dlssg-vfi/vk-interop
SRC=$ROOT/vs-src
BUILD=$ROOT/vs-build82
PREFIX=$ROOT/prefix-vs82

export MSYSTEM=CLANG64
export PATH=/clang64/bin:/usr/bin:$PATH
unset PKG_CONFIG_PATH || true

if [ ! -d "$BUILD" ]; then
  meson setup "$BUILD" "$SRC" \
    --buildtype=release \
    --prefix="$PREFIX" \
    -Dpython.install_env=auto
fi
echo "== setup done"
meson configure "$BUILD" | grep -E 'vulkan|python|vsscript|buildtype' | head -10
