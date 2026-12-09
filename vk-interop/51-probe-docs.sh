#!/usr/bin/env bash
# 先探测候选 URL 的状态，避免反复 404
probe() { printf '%-95s %s\n' "$1" "$(curl -sIL --max-time 30 -o /dev/null -w '%{http_code} %{size_download}' "$1")"; }

probe https://registry.khronos.org/vulkan/specs/latest/html/vkspec.html
probe https://registry.khronos.org/vulkan/specs/latest/pdf/vkspec.pdf
probe https://registry.khronos.org/vulkan/specs/1.3-extensions/html/vkspec.html
probe https://docs.nvidia.com/cuda/pdf/CUDA_C_Programming_Guide.pdf
probe https://docs.nvidia.com/cuda/pdf/CUDA_Driver_API.pdf
probe https://docs.nvidia.com/cuda/pdf/CUDA_Runtime_API.pdf
probe https://docs.nvidia.com/cuda/pdf/CUDA_C_Best_Practices_Guide.pdf
probe https://docs.vulkan.org/tutorial/latest/
probe https://raw.githubusercontent.com/nvpro-samples/vk_cuda_interop/master/README.md
probe https://api.github.com/repos/nvpro-samples/vk_cuda_interop
probe https://docs.vulkan.org/guide/latest/chapter_overview.html
