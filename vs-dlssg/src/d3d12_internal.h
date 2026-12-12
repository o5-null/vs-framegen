// What the d3d12_ctx translation units share: the two formats the motion/depth path always uses,
// the heap helper, the HRESULT formatter, and the debug-layer drain that owns the info queue.
// The functions are inline so a TU can use them without linking against d3d12_ctx.cpp.
#pragma once

#include <d3d12.h>

#include <cstdio>
#include <string>

namespace vdlssg {

// Depth and motion are fixed formats across the whole pipeline; the plane views in fg_types.h
// assume them.
inline constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_R32_FLOAT;
inline constexpr DXGI_FORMAT kMotionFormat = DXGI_FORMAT_R16G16_FLOAT;

inline D3D12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE type) {
  D3D12_HEAP_PROPERTIES p{};
  p.Type = type;
  p.CreationNodeMask = 1;
  p.VisibleNodeMask = 1;
  return p;
}

inline std::string hr(const char* stage, HRESULT r) {
  char buf[256];
  std::snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08lx)", stage, static_cast<unsigned long>(r));
  return buf;
}

// Defined in d3d12_ctx.cpp, which owns the debug-layer queue. Prints and clears what the validation
// layer stored, so a dropped dispatch shows up instead of failing silently.
void drainDebugMessages(const char* where);

}  // namespace vdlssg
