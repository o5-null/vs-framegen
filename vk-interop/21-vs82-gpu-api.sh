#!/usr/bin/env bash
set -u
echo "== VSVULKANAPI / GPU frame helpers"
grep -n 'VSVULKANAPI\|VkImage\|VkSemaphore\|VkDevice\|newVideoFrameGpu\|getFrame.*Vk\|Gpu' /tmp/vs4r82.h | head -40
echo
echo "== VSMap frame/gpu entries"
grep -n 'pmFrame\|Frame' /tmp/vs4r82.h | head -25
