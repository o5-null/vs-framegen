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
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_win32.h>

#include <cstdint>
#include <string>
#include <vector>

namespace lsfg {

// The mipmaps shader is stored as a named resource in lsfg-vk.dll; the loader maps it to this
// synthetic id (the dll's resource entries with the high bit set are names, not numeric ids).
constexpr uint32_t kResourceMipmaps = 2147488584u;

// Returns the raw bytes of resource (type, id) from the PE resource table of `dllPath`.
bool loadPeResource(const std::wstring& dllPath, uint32_t type, uint32_t id,
                    std::vector<uint8_t>& data, std::string& error);

// Returns the SPIR-V words of resource `id` from the RT_RCDATA section of `dllPath`.
bool loadShaderResource(const std::wstring& dllPath, uint32_t id, std::vector<uint32_t>& spirv,
                        std::string& error);

// Vulkan context created by the plugin itself (compute queue). In GPU-resident mode it follows the
// VapourSynth core's Vulkan device by UUID and enables Win32 external-memory export so the CUDA
// stage can share the pipeline's upload/readback buffers with this device.
struct VkDeviceCtx {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  VkPhysicalDeviceMemoryProperties memProps{};
  VkPhysicalDeviceProperties props{};
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t family = 0;
  bool exportable = false;
  // LSFG 4.0 writes storage images without a format qualifier (shaderStorageImageWriteWithoutFormat).
  bool formatlessStorage = false;
  // LSFG 4.0 shaders use OpImageGather (shaderImageGatherExtended, Vulkan 1.0).
  bool imageGatherExtended = false;
  PFN_vkGetMemoryWin32HandleKHR getMemoryWin32Handle = nullptr;

  // halfPrecision enables Vulkan 1.2 shaderFloat16 (the lsfg_fp16 half-precision shader set); the
  // device is rejected with a clear error when it is requested but unsupported.
  // formatlessStorage requires shaderStorageImageWriteWithoutFormat (the MAKO LSFG 4.0 shader set);
  // requireImageGatherExtended requires shaderImageGatherExtended (the official lsfg-vk 4.0 set).
  // Both are enabled whenever the device offers them so all engines can share the context creation.
  // matchUuid, when non-null, is the 16-byte deviceUUID of the VapourSynth core's Vulkan device: the
  // physical device is chosen by it and the Win32 external-memory extension is enabled.
  bool init(int adapterIndex, bool adapterAuto, bool halfPrecision, const uint8_t* matchUuid,
            bool exportMemory, bool formatlessStorage, bool requireImageGatherExtended,
            std::string& error);
  void destroy();

  uint32_t findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags want) const;
  bool createImage(uint32_t w, uint32_t h, VkFormat format, uint32_t layers, VkImageUsageFlags usage,
                   VkImage& image, VkDeviceMemory& memory, std::string& error) const;
  bool createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props,
                    VkBuffer& buffer, VkDeviceMemory& memory, std::string& error) const;
  // Device-local buffer backed by a dedicated exportable allocation (VK_KHR_external_memory_win32).
  bool createExportableBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer& buffer,
                              VkDeviceMemory& memory, std::string& error) const;
  // Returns a new Win32 NT handle for an exportable allocation; the caller closes it.
  bool exportMemoryHandle(VkDeviceMemory memory, uint64_t& handle, std::string& error) const;
  VkImageView createView(VkImage image, VkFormat format, uint32_t layers) const;
};

}  // namespace lsfg
