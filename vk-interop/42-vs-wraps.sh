#!/usr/bin/env bash
set -u
SRC=/e/code/dlssg-vfi/vk-interop/vs-src
echo "== clang64 cython"
pacman -Ss 'clang-x86_64-cython' | head -6
echo "== wraps"
cat "$SRC/subprojects/glslang.wrap"
echo "---"
cat "$SRC/subprojects/vulkan-headers.wrap"
echo "== vulkan headers dir"
ls /clang64/include/vulkan/vulkan_core.h >/dev/null 2>&1 && grep -m1 'VK_HEADER_VERSION ' /clang64/include/vulkan/vulkan_core.h
