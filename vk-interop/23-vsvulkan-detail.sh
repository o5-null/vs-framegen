#!/usr/bin/env bash
set -u
echo "== struct defs"
grep -nE 'struct VSVULKANAPI|typedef struct VSVULKAN' /tmp/vsvk82.h
echo "== key symbols"
grep -in 'external\|import\|export\|VkImage\|VkSemaphore\|VkDevice\|createFrame\|frameFrom\|wrap' /tmp/vsvk82.h | head -50
