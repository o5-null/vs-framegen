#!/usr/bin/env bash
# 下载 CUDA / Vulkan 官方编程指南与规范到 docs/，便于离线查阅与 grep
source "$(dirname "$0")/env.sh"
cd "$ROOT"
mkdir -p docs

fetch() { # name url
  local name="$1" url="$2"
  if [ -s "docs/$name" ]; then
    echo "[skip] $name ($(du -h "docs/$name" | cut -f1))"
    return 0
  fi
  printf '[get ] %-32s ' "$name"
  if curl -fsSL --retry 3 --retry-delay 2 --max-time 600 -o "docs/$name.part" "$url"; then
    mv "docs/$name.part" "docs/$name"
    echo "ok $(du -h "docs/$name" | cut -f1)"
  else
    rm -f "docs/$name.part"
    echo "FAIL $url"
  fi
}

# --- CUDA ---
fetch cuda-c-programming-guide.html  https://docs.nvidia.com/cuda/cuda-c-programming-guide/index.html
fetch cuda-driver-api.html           https://docs.nvidia.com/cuda/cuda-driver-api/index.html
fetch cuda-extres-interop.html       https://docs.nvidia.com/cuda/cuda-driver-api/group__CUDA__EXTRES__INTEROP.html
fetch cuda-external-memory.html      https://docs.nvidia.com/cuda/cuda-driver-api/group__CUDA__EXTERNAL__MEMORY.html
fetch cuda-runtime-api.html          https://docs.nvidia.com/cuda/cuda-runtime-api/index.html
fetch cuda-best-practices.html       https://docs.nvidia.com/cuda/cuda-c-best-practices-guide/index.html

# --- Vulkan ---
fetch vkspec.html                    https://registry.khronos.org/vulkan/specs/1.4-extensions/html/vkspec.html
fetch vkspec.pdf                     https://registry.khronos.org/vulkan/specs/1.4-extensions/pdf/vkspec.pdf
fetch vulkan-guide-index.html        https://docs.vulkan.org/guide/latest/index.html
fetch vulkan-guide.html              https://docs.vulkan.org/guide/latest/guide.html
fetch vk-cuda-interop-readme.md      https://raw.githubusercontent.com/nvpro-samples/vk_cuda_interop/main/README.md

echo
echo "=== 结果 ==="
ls -lh docs | tail -20
