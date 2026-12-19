// lsfg_vk.h - minimal Vulkan device + SPIR-V resource loader for the LSFG 3.1 engine.
//
// The LSFG 3.1 shaders ship as SPIR-V blobs inside the official lsfg-vk.dll (RT_RCDATA resource
// section). This module owns the Vulkan instance/device the plugin creates for itself and exposes
// the small set of helpers the pipeline needs; nothing here links the VapourSynth Vulkan API.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>
#include <vector>

namespace lsfg {

// The mipmaps shader is stored as a named resource in lsfg-vk.dll; the loader maps it to this
// synthetic id (the dll's resource entries with the high bit set are names, not numeric ids).
constexpr uint32_t kResourceMipmaps = 2147488584u;

// Returns the SPIR-V words of resource `id` from the RT_RCDATA section of `dllPath`.
bool loadShaderResource(const std::wstring& dllPath, uint32_t id, std::vector<uint32_t>& spirv,
                        std::string& error);

// Vulkan context created by the plugin itself (compute queue only, no extensions).
struct VkDeviceCtx {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  VkPhysicalDeviceMemoryProperties memProps{};
  VkPhysicalDeviceProperties props{};
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t family = 0;

  // halfPrecision enables Vulkan 1.2 shaderFloat16 (the lsfg_fp16 half-precision shader set); the
  // device is rejected with a clear error when it is requested but unsupported.
  bool init(int adapterIndex, bool adapterAuto, bool halfPrecision, std::string& error);
  void destroy();

  uint32_t findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags want) const;
  bool createImage(uint32_t w, uint32_t h, VkFormat format, uint32_t layers, VkImageUsageFlags usage,
                   VkImage& image, VkDeviceMemory& memory, std::string& error) const;
  bool createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props,
                    VkBuffer& buffer, VkDeviceMemory& memory, std::string& error) const;
  VkImageView createView(VkImage image, VkFormat format, uint32_t layers) const;
};

}  // namespace lsfg
