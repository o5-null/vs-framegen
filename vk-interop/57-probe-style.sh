#!/usr/bin/env bash
# 查 Vulkan-Docs / cuda-samples 仓库里是否有官方 style 文档
source "$(dirname "$0")/env.sh"
q() { curl -sS "$1"; }

log "Vulkan-Docs 根目录"
q https://api.github.com/repos/KhronosGroup/Vulkan-Docs/contents/ \
  | grep -oE '"name": "[^"]+"' | sed 's/"name": //' | tr '\n' ' '
echo
log "Vulkan-Docs style 目录"
q https://api.github.com/repos/KhronosGroup/Vulkan-Docs/contents/style \
  | grep -oE '"name": "[^"]+"' | sed 's/"name": //' | tr '\n' ' '
echo
log "cuda-samples 仓库根目录"
q https://api.github.com/repos/NVIDIA/cuda-samples/contents/ \
  | grep -oE '"name": "[^"]+"' | sed 's/"name": //' | tr '\n' ' '
echo
