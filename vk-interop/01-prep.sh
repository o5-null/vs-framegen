#!/usr/bin/env bash
# 准备第三方头文件：Vulkan-Headers（含 vk_video）与 nv-codec-headers PR #6。
source "$(dirname "$0")/env.sh"

log "install Vulkan-Headers 1.4.363 into $PREFIX"
rm -rf "$PREFIX/include/vulkan" "$PREFIX/include/vk_video"
mkdir -p "$PREFIX/include"
cp -r "$ROOT/vulkan-headers/include/vulkan" "$PREFIX/include/vulkan"
cp -r "$ROOT/vulkan-headers/include/vk_video" "$PREFIX/include/vk_video"
ls "$PREFIX/include/vk_video" | head -3

log "install nv-codec-headers pr6"
cd "$ROOT/nvcodec-src"
git checkout -q pr6
make install PREFIX="$PREFIX" | tail -3
ls "$PREFIX/lib/pkgconfig/ffnvcodec.pc" "$PREFIX/include/ffnvcodec/dynlink_cuda.h"
