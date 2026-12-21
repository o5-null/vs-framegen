#pragma once
// Dynamic Vulkan loader and low-level resource helpers for the mfg provider's Vulkan NGX channel
// (split out of vk_dyn.h).
//
// Vulkan is resolved from vulkan-1.dll at run time: the plugin does not link against the Vulkan
// loader, and the D3D12 channel still works on machines without a Vulkan runtime installed.

#include <Windows.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <cstring>
#include <string>

namespace vdlssg {
namespace vkmfg {

struct VkApi {
  HMODULE module = nullptr;
  PFN_vkGetInstanceProcAddr gipa = nullptr;
  PFN_vkGetDeviceProcAddr gdpa = nullptr;

  PFN_vkCreateInstance createInstance = nullptr;
  PFN_vkDestroyInstance destroyInstance = nullptr;
  PFN_vkEnumeratePhysicalDevices enumeratePhysicalDevices = nullptr;
  PFN_vkGetPhysicalDeviceProperties getPhysicalDeviceProperties = nullptr;
  PFN_vkGetPhysicalDeviceProperties2 getPhysicalDeviceProperties2 = nullptr;
  PFN_vkGetPhysicalDeviceFeatures2 getPhysicalDeviceFeatures2 = nullptr;
  PFN_vkGetPhysicalDeviceQueueFamilyProperties getPhysicalDeviceQueueFamilyProperties = nullptr;
  PFN_vkGetPhysicalDeviceMemoryProperties getPhysicalDeviceMemoryProperties = nullptr;
  PFN_vkEnumerateDeviceExtensionProperties enumerateDeviceExtensionProperties = nullptr;

  PFN_vkCreateDevice createDevice = nullptr;
  PFN_vkDestroyDevice destroyDevice = nullptr;
  PFN_vkGetDeviceQueue getDeviceQueue = nullptr;
  PFN_vkDeviceWaitIdle deviceWaitIdle = nullptr;
  PFN_vkCreateCommandPool createCommandPool = nullptr;
  PFN_vkDestroyCommandPool destroyCommandPool = nullptr;
  PFN_vkAllocateCommandBuffers allocateCommandBuffers = nullptr;
  PFN_vkResetCommandBuffer resetCommandBuffer = nullptr;
  PFN_vkBeginCommandBuffer beginCommandBuffer = nullptr;
  PFN_vkEndCommandBuffer endCommandBuffer = nullptr;
  PFN_vkQueueSubmit queueSubmit = nullptr;
  PFN_vkCreateFence createFence = nullptr;
  PFN_vkDestroyFence destroyFence = nullptr;
  PFN_vkWaitForFences waitForFences = nullptr;
  PFN_vkResetFences resetFences = nullptr;
  PFN_vkCreateImage createImage = nullptr;
  PFN_vkDestroyImage destroyImage = nullptr;
  PFN_vkCreateImageView createImageView = nullptr;
  PFN_vkDestroyImageView destroyImageView = nullptr;
  PFN_vkCreateBuffer createBuffer = nullptr;
  PFN_vkDestroyBuffer destroyBuffer = nullptr;
  PFN_vkGetImageMemoryRequirements getImageMemoryRequirements = nullptr;
  PFN_vkGetBufferMemoryRequirements getBufferMemoryRequirements = nullptr;
  PFN_vkAllocateMemory allocateMemory = nullptr;
  PFN_vkFreeMemory freeMemory = nullptr;
  PFN_vkBindImageMemory bindImageMemory = nullptr;
  PFN_vkBindBufferMemory bindBufferMemory = nullptr;
  PFN_vkMapMemory mapMemory = nullptr;
  PFN_vkUnmapMemory unmapMemory = nullptr;
  PFN_vkCmdPipelineBarrier cmdPipelineBarrier = nullptr;
  PFN_vkCmdCopyBufferToImage cmdCopyBufferToImage = nullptr;
  PFN_vkCmdCopyImageToBuffer cmdCopyImageToBuffer = nullptr;
  PFN_vkCmdCopyBuffer cmdCopyBuffer = nullptr;
  PFN_vkCmdFillBuffer cmdFillBuffer = nullptr;

  // Loads vulkan-1.dll and the instance-independent entry points. On failure the module handle
  // and every pointer set so far are cleared so a later retry starts from a clean state.
  bool load(std::string& error) {
    if (gipa) return true;
    module = LoadLibraryW(L"vulkan-1.dll");
    if (!module) {
      error = "vdlssg: vulkan channel: vulkan-1.dll is not installed";
      return false;
    }
    gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(module, "vkGetInstanceProcAddr"));
    if (!gipa) {
      error = "vdlssg: vulkan channel: vkGetInstanceProcAddr was not found in vulkan-1.dll";
      FreeLibrary(module);
      module = nullptr;
      return false;
    }
    createInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    if (!createInstance) {
      error = "vdlssg: vulkan channel: vkCreateInstance was not found";
      FreeLibrary(module);
      module = nullptr;
      gipa = nullptr;
      return false;
    }
    return true;
  }

  // Resolves instance-level and device-independent entry points for `instance`.
  bool loadInstance(VkInstance instance, std::string& error) {
#define VKMFG_INSTANCE(field, name)                                                                \
  field = reinterpret_cast<PFN_vk##name>(gipa(instance, "vk" #name));                              \
  if (!field) {                                                                                    \
    error = "vdlssg: vulkan channel: vk" #name " is unavailable";                                  \
    return false;                                                                                  \
  }
    VKMFG_INSTANCE(destroyInstance, DestroyInstance);
    VKMFG_INSTANCE(enumeratePhysicalDevices, EnumeratePhysicalDevices);
    VKMFG_INSTANCE(getPhysicalDeviceProperties, GetPhysicalDeviceProperties);
    VKMFG_INSTANCE(getPhysicalDeviceProperties2, GetPhysicalDeviceProperties2);
    VKMFG_INSTANCE(getPhysicalDeviceFeatures2, GetPhysicalDeviceFeatures2);
    VKMFG_INSTANCE(getPhysicalDeviceQueueFamilyProperties, GetPhysicalDeviceQueueFamilyProperties);
    VKMFG_INSTANCE(getPhysicalDeviceMemoryProperties, GetPhysicalDeviceMemoryProperties);
    VKMFG_INSTANCE(enumerateDeviceExtensionProperties, EnumerateDeviceExtensionProperties);
    VKMFG_INSTANCE(createDevice, CreateDevice);
#undef VKMFG_INSTANCE
    gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(instance, "vkGetDeviceProcAddr"));
    if (!gdpa) {
      error = "vdlssg: vulkan channel: vkGetDeviceProcAddr is unavailable";
      return false;
    }
    return true;
  }

  // Resolves device-level entry points for `device`.
  bool loadDevice(VkDevice device, std::string& error) {
    if (!gdpa) {
      error = "vdlssg: vulkan channel: vkGetDeviceProcAddr is not loaded";
      return false;
    }
#define VKMFG_DEVICE(field, name)                                                                  \
  field = reinterpret_cast<PFN_vk##name>(gdpa(device, "vk" #name));                                \
  if (!field) {                                                                                    \
    error = "vdlssg: vulkan channel: vk" #name " is unavailable";                                  \
    return false;                                                                                  \
  }
    VKMFG_DEVICE(destroyDevice, DestroyDevice);
    VKMFG_DEVICE(getDeviceQueue, GetDeviceQueue);
    VKMFG_DEVICE(deviceWaitIdle, DeviceWaitIdle);
    VKMFG_DEVICE(createCommandPool, CreateCommandPool);
    VKMFG_DEVICE(destroyCommandPool, DestroyCommandPool);
    VKMFG_DEVICE(allocateCommandBuffers, AllocateCommandBuffers);
    VKMFG_DEVICE(resetCommandBuffer, ResetCommandBuffer);
    VKMFG_DEVICE(beginCommandBuffer, BeginCommandBuffer);
    VKMFG_DEVICE(endCommandBuffer, EndCommandBuffer);
    VKMFG_DEVICE(queueSubmit, QueueSubmit);
    VKMFG_DEVICE(createFence, CreateFence);
    VKMFG_DEVICE(destroyFence, DestroyFence);
    VKMFG_DEVICE(waitForFences, WaitForFences);
    VKMFG_DEVICE(resetFences, ResetFences);
    VKMFG_DEVICE(createImage, CreateImage);
    VKMFG_DEVICE(destroyImage, DestroyImage);
    VKMFG_DEVICE(createImageView, CreateImageView);
    VKMFG_DEVICE(destroyImageView, DestroyImageView);
    VKMFG_DEVICE(createBuffer, CreateBuffer);
    VKMFG_DEVICE(destroyBuffer, DestroyBuffer);
    VKMFG_DEVICE(getImageMemoryRequirements, GetImageMemoryRequirements);
    VKMFG_DEVICE(getBufferMemoryRequirements, GetBufferMemoryRequirements);
    VKMFG_DEVICE(allocateMemory, AllocateMemory);
    VKMFG_DEVICE(freeMemory, FreeMemory);
    VKMFG_DEVICE(bindImageMemory, BindImageMemory);
    VKMFG_DEVICE(bindBufferMemory, BindBufferMemory);
    VKMFG_DEVICE(mapMemory, MapMemory);
    VKMFG_DEVICE(unmapMemory, UnmapMemory);
    VKMFG_DEVICE(cmdPipelineBarrier, CmdPipelineBarrier);
    VKMFG_DEVICE(cmdCopyBufferToImage, CmdCopyBufferToImage);
    VKMFG_DEVICE(cmdCopyImageToBuffer, CmdCopyImageToBuffer);
    VKMFG_DEVICE(cmdCopyBuffer, CmdCopyBuffer);
    VKMFG_DEVICE(cmdFillBuffer, CmdFillBuffer);
#undef VKMFG_DEVICE
    return true;
  }
};

// --- Resource helpers ---------------------------------------------------------------------------

inline uint32_t findMemoryType(const VkPhysicalDeviceMemoryProperties& memProps, uint32_t typeBits,
                               VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred = 0) {
  for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
    if ((typeBits & (1u << i)) == 0) continue;
    const VkMemoryPropertyFlags flags = memProps.memoryTypes[i].propertyFlags;
    if ((flags & required) == required && (preferred == 0 || (flags & preferred) == preferred)) {
      return i;
    }
  }
  if (preferred != 0) return findMemoryType(memProps, typeBits, required, 0);
  return UINT32_MAX;
}

// Queries the adapter LUID from VkPhysicalDeviceIDProperties (requires vulkan 1.1). This is the
// single implementation shared by the runner's adapter pick and the provider's LUID check.
inline bool queryPhysicalDeviceLuid(PFN_vkGetPhysicalDeviceProperties2 query,
                                    VkPhysicalDevice physical, LUID& luid, std::string& error) {
  if (!query) {
    error = "vdlssg: vulkan channel: vkGetPhysicalDeviceProperties2 is unavailable";
    return false;
  }
  VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
  VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
  props.pNext = &id;
  query(physical, &props);
  if (id.deviceLUIDValid == VK_FALSE) {
    error = "vdlssg: vulkan channel: the Vulkan device does not expose a valid LUID";
    return false;
  }
  luid.LowPart = 0;
  luid.HighPart = 0;
  std::memcpy(&luid.LowPart, id.deviceLUID, sizeof(luid.LowPart));
  std::memcpy(&luid.HighPart, id.deviceLUID + sizeof(luid.LowPart), sizeof(luid.HighPart));
  return true;
}

inline bool queryPhysicalDeviceLuid(const VkApi& vk, VkPhysicalDevice physical, LUID& luid,
                                    std::string& error) {
  return queryPhysicalDeviceLuid(vk.getPhysicalDeviceProperties2, physical, luid, error);
}

}  // namespace vkmfg
}  // namespace vdlssg
