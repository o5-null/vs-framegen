#!/usr/bin/env bash
# 下载官方"写法规范"原文：Vulkan-Docs style、NVIDIA cuda-samples 格式配置
source "$(dirname "$0")/env.sh"
OUT="$ROOT/docs/style"
VK_RAW="https://raw.githubusercontent.com/KhronosGroup/Vulkan-Docs/main"
CU_RAW="https://raw.githubusercontent.com/NVIDIA/cuda-samples/master"

mkdir -p "$OUT/vulkan-docs" "$OUT/nvidia-cuda"

log "Vulkan-Docs styleguide.adoc + style/*.adoc"
curl -sSL "$VK_RAW/styleguide.adoc" -o "$OUT/vulkan-docs/styleguide.adoc"
for f in introduction naming writing markup misc vuid extensions revisions scid; do
  curl -sSL "$VK_RAW/style/$f.adoc" -o "$OUT/vulkan-docs/$f.adoc"
done

log "NVIDIA cuda-samples .clang-format / CONTRIBUTING.md"
curl -sSL "$CU_RAW/.clang-format"     -o "$OUT/nvidia-cuda/.clang-format"
curl -sSL "$CU_RAW/CONTRIBUTING.md"   -o "$OUT/nvidia-cuda/CONTRIBUTING.md"

rm -f "$OUT/.wiki-home.html" "$OUT/vulkan-docs-style-guide.md"

echo "--- 文件大小 ---"
find "$OUT" -type f | while read -r f; do printf "%8d  %s\n" "$(stat -c %s "$f")" "${f#$OUT/}"; done | sort -k2
