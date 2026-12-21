#pragma once
// Device setup and resource lifetime for NgxVkRunner (split out of ngx_vk_runner.h).
// Included by ngx_vk_runner.h inside namespace vdlssg after the class declaration.

#include <Windows.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "common/fg_types.h"
#include "engines/ngx/mfg/vk_dyn.h"
#include "engines/ngx/ngx_internal.h"
#include "engines/ngx/ngx_provider.h"

inline bool NgxVkRunner::init(const LUID& adapterLuid, uint32_t width, uint32_t height,
                              uint32_t motionWidth, uint32_t motionHeight, std::string& error) {
  if (device_) {
    error = "vdlssg: vulkan channel: the runner is already initialised";
    return false;
  }
  width_ = width;
  height_ = height;
  motionWidth_ = motionWidth ? motionWidth : width;
  motionHeight_ = motionHeight ? motionHeight : height;
  if (!api_.load(error)) return false;

  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "vdlssg";
  app.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
  app.pEngineName = "vdlssg";
  app.engineVersion = VK_MAKE_VERSION(1, 0, 0);
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &app;
  // Try 1.2 first (needed for the 1.2 feature chain), fall back for older loaders.
  const uint32_t apiVersions[] = {VK_API_VERSION_1_2, VK_API_VERSION_1_1, VK_API_VERSION_1_0};
  VkResult vr = VK_ERROR_INCOMPATIBLE_DRIVER;
  for (uint32_t apiVersion : apiVersions) {
    app.apiVersion = apiVersion;
    vr = api_.createInstance(&ici, nullptr, &instance_);
    if (vr == VK_SUCCESS) break;
    instance_ = VK_NULL_HANDLE;
  }
  if (vr != VK_SUCCESS || !instance_) {
    error = "vdlssg: vulkan channel: vkCreateInstance failed";
    destroy();
    return false;
  }
  if (!api_.loadInstance(instance_, error)) {
    destroy();
    return false;
  }

  // Pick the physical device with the same LUID as the adapter the Ampere gate verified.
  uint32_t count = 0;
  if (api_.enumeratePhysicalDevices(instance_, &count, nullptr) != VK_SUCCESS || count == 0) {
    error = "vdlssg: vulkan channel: no Vulkan physical device was found";
    destroy();
    return false;
  }
  std::vector<VkPhysicalDevice> devices(count);
  api_.enumeratePhysicalDevices(instance_, &count, devices.data());
  LUID matchedLuid{};
  for (VkPhysicalDevice pd : devices) {
    LUID luid{};
    std::string ignored;
    if (vkmfg::queryPhysicalDeviceLuid(api_, pd, luid, ignored) && luid.LowPart == adapterLuid.LowPart &&
        luid.HighPart == adapterLuid.HighPart) {
      physical_ = pd;
      matchedLuid = luid;
      break;
    }
  }
  if (!physical_) {
    error = "vdlssg: vulkan channel: no Vulkan physical device matches the adapter LUID";
    destroy();
    return false;
  }
  VkPhysicalDeviceProperties props{};
  api_.getPhysicalDeviceProperties(physical_, &props);
  api_.getPhysicalDeviceMemoryProperties(physical_, &memProps_);

  uint32_t familyCount = 0;
  api_.getPhysicalDeviceQueueFamilyProperties(physical_, &familyCount, nullptr);
  std::vector<VkQueueFamilyProperties> families(familyCount);
  api_.getPhysicalDeviceQueueFamilyProperties(physical_, &familyCount, families.data());
  uint32_t queueFamily = UINT32_MAX;
  for (uint32_t i = 0; i < familyCount; ++i) {
    const VkQueueFlags need = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
    if ((families[i].queueFlags & need) == need) {
      queueFamily = i;
      break;
    }
  }
  if (queueFamily == UINT32_MAX) {
    for (uint32_t i = 0; i < familyCount; ++i) {
      if (families[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
        queueFamily = i;
        break;
      }
    }
  }
  if (queueFamily == UINT32_MAX) {
    error = "vdlssg: vulkan channel: the physical device has no graphics/compute queue";
    destroy();
    return false;
  }

  // Enable every core feature the device offers, plus the Vulkan 1.2 feature set when available:
  // the NGX provider expects a normally provisioned gaming device (storage images, atomics, int64,
  // timeline semaphore, buffer device address).
  VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  VkPhysicalDeviceFeatures2 feats{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  if (props.apiVersion >= VK_API_VERSION_1_2) feats.pNext = &v12;
  api_.getPhysicalDeviceFeatures2(physical_, &feats);

  // Extension list: enable the ones NGX may look for when the device offers them.
  std::vector<std::string> enabledExts;
  {
    uint32_t extCount = 0;
    api_.enumerateDeviceExtensionProperties(physical_, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> exts(extCount);
    if (extCount) api_.enumerateDeviceExtensionProperties(physical_, nullptr, &extCount, exts.data());
    const char* wanted[] = {"VK_KHR_external_memory",
                            "VK_KHR_external_memory_win32",
                            "VK_KHR_external_semaphore",
                            "VK_KHR_external_semaphore_win32",
                            "VK_KHR_external_fence",
                            "VK_KHR_external_fence_win32",
                            "VK_KHR_timeline_semaphore",
                            "VK_KHR_buffer_device_address",
                            "VK_KHR_win32_keyed_mutex",
                            "VK_KHR_synchronization2",
                            "VK_KHR_dedicated_allocation",
                            "VK_KHR_get_memory_requirements2",
                            "VK_KHR_bind_memory2",
                            "VK_KHR_sampler_ycbcr_conversion",
                            "VK_KHR_shader_float16_int8"};
    for (const char* w : wanted) {
      for (const VkExtensionProperties& e : exts) {
        if (std::strcmp(e.extensionName, w) == 0) {
          enabledExts.push_back(w);
          break;
        }
      }
    }
    // Enable every remaining device extension the physical device offers: the NGX provider
    // records its own commands on this device and uses extensions it expects a game device to
    // have (validation showed it needs VK_KHR_push_descriptor). This device is private to the
    // session, so enabling the whole supported set is safe.
    for (const VkExtensionProperties& e : exts) {
      bool already = false;
      for (const std::string& s : enabledExts) {
        if (s == e.extensionName) {
          already = true;
          break;
        }
      }
      if (!already) enabledExts.push_back(e.extensionName);
    }
  }
  std::vector<const char*> extPtrs;
  for (const std::string& e : enabledExts) extPtrs.push_back(e.c_str());

  const float priority = 1.0f;
  VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qci.queueFamilyIndex = queueFamily;
  qci.queueCount = 1;
  qci.pQueuePriorities = &priority;
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.pNext = &feats;
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;
  dci.enabledExtensionCount = uint32_t(extPtrs.size());
  dci.ppEnabledExtensionNames = extPtrs.empty() ? nullptr : extPtrs.data();
  vr = api_.createDevice(physical_, &dci, nullptr, &device_);
  if (vr != VK_SUCCESS || !device_) {
    error = "vdlssg: vulkan channel: vkCreateDevice failed (" + std::to_string(int(vr)) + ")";
    destroy();
    return false;
  }
  if (!api_.loadDevice(device_, error)) {
    destroy();
    return false;
  }
  api_.getDeviceQueue(device_, queueFamily, 0, &queue_);

  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = queueFamily;
  if (api_.createCommandPool(device_, &pci, nullptr, &pool_) != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkCreateCommandPool failed";
    destroy();
    return false;
  }
  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = pool_;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = kSlots;
  if (api_.allocateCommandBuffers(device_, &cai, cmd_) != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkAllocateCommandBuffers failed";
    destroy();
    return false;
  }
  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  for (int i = 0; i < kSlots; ++i) {
    if (api_.createFence(device_, &fci, nullptr, &fence_[i]) != VK_SUCCESS) {
      error = "vdlssg: vulkan channel: vkCreateFence failed";
      destroy();
      return false;
    }
  }
  const bool ok = createDeviceResources(error);
  if (!ok) {
    destroy();
    return false;
  }
  (void)matchedLuid;
  return true;
}

inline bool NgxVkRunner::createDeviceResources(std::string& error) {
  const VkImageUsageFlags colorUsage =
      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
      VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  const VkImageUsageFlags outUsage =
      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  const VkImageUsageFlags depthUsage =
      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  const VkImageUsageFlags motionUsage =
      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
      VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  if (!createImageResource(color_, width_, height_, VK_FORMAT_R16G16B16A16_SFLOAT, colorUsage, error)) return false;
  if (!createImageResource(out_, width_, height_, VK_FORMAT_R16G16B16A16_SFLOAT, outUsage, error)) return false;
  if (!createImageResource(depth_, width_, height_, VK_FORMAT_R32_SFLOAT, depthUsage, error)) return false;
  if (!createImageResource(motion_, motionWidth_, motionHeight_, VK_FORMAT_R16G16_SFLOAT, motionUsage, error)) return false;

  const VkBufferUsageFlags storage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                     VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  if (!createBufferResource(disable_, 4, storage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, error)) return false;
  const VkMemoryPropertyFlags hostProps =
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  // The large staging buffers are read/written byte-wise by the CPU. Without
  // HOST_CACHED the driver may place them in uncached/BAR memory, where the
  // per-frame pack/unpack takes tens of milliseconds instead of a few.
  const VkMemoryPropertyFlags cachedHost = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  // One command buffer, fence, result buffer and staging buffer per slot (kSlots): the host
  // unpacks one slot's result while the GPU still evaluates the other slot's submission.
  for (int i = 0; i < kSlots; ++i) {
    if (!createBufferResource(disableRead_[i], 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, hostProps, error)) return false;
    if (!createBufferResource(colorUp_[i], VkDeviceSize(width_) * height_ * 8,
                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT, hostProps, error, cachedHost)) return false;
    if (!createBufferResource(motionUp_[i], VkDeviceSize(motionWidth_) * motionHeight_ * 4,
                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT, hostProps, error, cachedHost)) return false;
    if (!createBufferResource(readBuf_[i], VkDeviceSize(width_) * height_ * 8,
                              VK_BUFFER_USAGE_TRANSFER_DST_BIT, hostProps, error, cachedHost)) return false;
    if (!mapPersistent(disableRead_[i], 4, disableReadPtr_[i], error)) return false;
    if (!mapPersistent(colorUp_[i], VkDeviceSize(width_) * height_ * 8, colorUpPtr_[i], error)) return false;
    if (!mapPersistent(motionUp_[i], VkDeviceSize(motionWidth_) * motionHeight_ * 4, motionUpPtr_[i], error)) return false;
    if (!mapPersistent(readBuf_[i], VkDeviceSize(width_) * height_ * 8, readPtr_[i], error)) return false;
  }

  // One-time initialisation: layouts -> GENERAL, depth = 0.5, motion = 0, disable = 0.
  BufferRes depthUp;
  BufferRes motionZero;
  if (!createBufferResource(depthUp, VkDeviceSize(width_) * height_ * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            hostProps, error)) {
    return false;
  }
  if (!createBufferResource(motionZero, VkDeviceSize(motionWidth_) * motionHeight_ * 4,
                            VK_BUFFER_USAGE_TRANSFER_SRC_BIT, hostProps, error)) {
    destroyBufferResource(depthUp);
    return false;
  }
  void* depthPtr = nullptr;
  void* zeroPtr = nullptr;
  bool ok = mapPersistent(depthUp, VkDeviceSize(width_) * height_ * 4, depthPtr, error) &&
            mapPersistent(motionZero, VkDeviceSize(motionWidth_) * motionHeight_ * 4, zeroPtr, error);
  if (ok) {
    auto* d = static_cast<uint32_t*>(depthPtr);
    for (size_t i = 0, n = size_t(width_) * height_; i < n; ++i) d[i] = 0x3f000000u;  // 0.5f
    std::memset(zeroPtr, 0, size_t(motionWidth_) * motionHeight_ * 4);
  }
  if (depthPtr) api_.unmapMemory(device_, depthUp.mem);
  if (zeroPtr) api_.unmapMemory(device_, motionZero.mem);
  if (ok) ok = beginCommand(0, error);
  if (ok) {
    VkCommandBuffer cmd = cmd_[0];
    transitionToGeneral(cmd, color_.image);
    transitionToGeneral(cmd, out_.image);
    transitionToGeneral(cmd, depth_.image);
    transitionToGeneral(cmd, motion_.image);
    memoryBarrier(cmd, VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    copyBufferToImage(cmd, depthUp.buf, depth_.image, width_, height_);
    copyBufferToImage(cmd, motionZero.buf, motion_.image, motionWidth_, motionHeight_);
    memoryBarrier(cmd, VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    api_.cmdFillBuffer(cmd, disable_.buf, 0, 4, 0u);
    memoryBarrier(cmd, VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    ok = submitSlot(0, error) && waitSlotFence(0, error);
  }
  destroyBufferResource(depthUp);
  destroyBufferResource(motionZero);
  return ok;
}

inline bool NgxVkRunner::createImageResource(ImageRes& res, uint32_t w, uint32_t h, VkFormat fmt,
                                             VkImageUsageFlags usage, std::string& error) {
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = fmt;
  ci.extent = {w, h, 1};
  ci.mipLevels = 1;
  ci.arrayLayers = 1;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = usage;
  ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkResult vr = api_.createImage(device_, &ci, nullptr, &res.image);
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkCreateImage failed (" + std::to_string(int(vr)) + ")";
    return false;
  }
  VkMemoryRequirements req{};
  api_.getImageMemoryRequirements(device_, res.image, &req);
  const uint32_t type =
      vkmfg::findMemoryType(memProps_, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (type == UINT32_MAX) {
    error = "vdlssg: vulkan channel: no device-local memory type for an image";
    return false;
  }
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = type;
  vr = api_.allocateMemory(device_, &ai, nullptr, &res.mem);
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkAllocateMemory failed (" + std::to_string(int(vr)) + ")";
    return false;
  }
  api_.bindImageMemory(device_, res.image, res.mem, 0);
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = res.image;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = fmt;
  vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  vi.subresourceRange.baseMipLevel = 0;
  vi.subresourceRange.levelCount = 1;
  vi.subresourceRange.baseArrayLayer = 0;
  vi.subresourceRange.layerCount = 1;
  vr = api_.createImageView(device_, &vi, nullptr, &res.view);
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkCreateImageView failed (" + std::to_string(int(vr)) + ")";
    return false;
  }
  return true;
}

inline bool NgxVkRunner::createBufferResource(BufferRes& res, VkDeviceSize size, VkBufferUsageFlags usage,
                                              VkMemoryPropertyFlags props, std::string& error,
                                              VkMemoryPropertyFlags preferred) {
  VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  ci.size = size;
  ci.usage = usage;
  ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  VkResult vr = api_.createBuffer(device_, &ci, nullptr, &res.buf);
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkCreateBuffer failed (" + std::to_string(int(vr)) + ")";
    return false;
  }
  VkMemoryRequirements req{};
  api_.getBufferMemoryRequirements(device_, res.buf, &req);
  const uint32_t type = vkmfg::findMemoryType(memProps_, req.memoryTypeBits, props, preferred);
  if (type == UINT32_MAX) {
    error = "vdlssg: vulkan channel: no memory type for a buffer";
    return false;
  }
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = type;
  vr = api_.allocateMemory(device_, &ai, nullptr, &res.mem);
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkAllocateMemory failed (" + std::to_string(int(vr)) + ")";
    return false;
  }
  api_.bindBufferMemory(device_, res.buf, res.mem, 0);
  return true;
}

inline bool NgxVkRunner::mapPersistent(BufferRes& res, VkDeviceSize size, void*& ptr, std::string& error) {
  ptr = nullptr;
  if (api_.mapMemory(device_, res.mem, 0, size, 0, &ptr) != VK_SUCCESS || !ptr) {
    error = "vdlssg: vulkan channel: vkMapMemory failed";
    return false;
  }
  return true;
}

inline void NgxVkRunner::destroyImageResource(ImageRes& res) {
  if (res.view && device_ && api_.destroyImageView) api_.destroyImageView(device_, res.view, nullptr);
  res.view = VK_NULL_HANDLE;
  if (res.image && device_ && api_.destroyImage) api_.destroyImage(device_, res.image, nullptr);
  res.image = VK_NULL_HANDLE;
  if (res.mem && device_ && api_.freeMemory) api_.freeMemory(device_, res.mem, nullptr);
  res.mem = VK_NULL_HANDLE;
}

inline void NgxVkRunner::destroyBufferResource(BufferRes& res) {
  if (res.buf && device_ && api_.destroyBuffer) api_.destroyBuffer(device_, res.buf, nullptr);
  res.buf = VK_NULL_HANDLE;
  if (res.mem && device_ && api_.freeMemory) api_.freeMemory(device_, res.mem, nullptr);
  res.mem = VK_NULL_HANDLE;
}

inline void NgxVkRunner::destroy() {
  if (device_ && api_.deviceWaitIdle) api_.deviceWaitIdle(device_);
  destroyBufferResource(disable_);
  for (int i = 0; i < kSlots; ++i) {
    destroyBufferResource(disableRead_[i]);
    destroyBufferResource(colorUp_[i]);
    destroyBufferResource(motionUp_[i]);
    destroyBufferResource(readBuf_[i]);
    colorUpPtr_[i] = motionUpPtr_[i] = readPtr_[i] = disableReadPtr_[i] = nullptr;
    inFlight_[i] = false;
  }
  curSlot_ = -1;
  curHasMv_ = false;
  texValid_ = false;
  texStreamId_ = 0;
  texPairIndex_ = -1;
  destroyImageResource(color_);
  destroyImageResource(out_);
  destroyImageResource(depth_);
  destroyImageResource(motion_);
  for (int i = 0; i < kSlots; ++i) {
    if (fence_[i] && device_ && api_.destroyFence) api_.destroyFence(device_, fence_[i], nullptr);
    fence_[i] = VK_NULL_HANDLE;
    cmd_[i] = VK_NULL_HANDLE;
  }
  if (pool_ && device_ && api_.destroyCommandPool) api_.destroyCommandPool(device_, pool_, nullptr);
  pool_ = VK_NULL_HANDLE;
  queue_ = VK_NULL_HANDLE;
  if (device_ && api_.destroyDevice) api_.destroyDevice(device_, nullptr);
  device_ = VK_NULL_HANDLE;
  physical_ = VK_NULL_HANDLE;
  if (instance_ && api_.destroyInstance) api_.destroyInstance(instance_, nullptr);
  instance_ = VK_NULL_HANDLE;
}


