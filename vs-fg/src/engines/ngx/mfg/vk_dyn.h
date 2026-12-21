#pragma once
// Dynamic Vulkan loader and low-level helpers for the mfg provider's Vulkan NGX channel.
//
// Vulkan is resolved from vulkan-1.dll at run time: the plugin does not link against the Vulkan
// loader, and the D3D12 channel still works on machines without a Vulkan runtime installed. The
// implementation is split by responsibility into vk_pack.h (half-float conversion and the row
// worker pool) and vk_api.h (dynamic loader, memory type and LUID helpers); this header keeps the
// original include point and stays header-only so no shared build file has to change.

#include "engines/ngx/mfg/vk_pack.h"
#include "engines/ngx/mfg/vk_api.h"
