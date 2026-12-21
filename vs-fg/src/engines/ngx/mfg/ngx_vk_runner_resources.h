#pragma once
// Image/buffer resources and teardown for NgxVkRunner (split out of ngx_vk_runner_device.h).
// Included by ngx_vk_runner_device.h inside namespace vdlssg after the class declaration.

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
  if (depthPtr && api_.unmapMemory) {
    api_.unmapMemory(device_, depthUp.mem);
    depthUp.mapped = false;
  }
  if (zeroPtr && api_.unmapMemory) {
    api_.unmapMemory(device_, motionZero.mem);
    motionZero.mapped = false;
  }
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
    destroyImageResource(res);
    return false;
  }
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = type;
  vr = api_.allocateMemory(device_, &ai, nullptr, &res.mem);
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkAllocateMemory failed (" + std::to_string(int(vr)) + ")";
    destroyImageResource(res);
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
    destroyImageResource(res);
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
    destroyBufferResource(res);
    return false;
  }
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = type;
  vr = api_.allocateMemory(device_, &ai, nullptr, &res.mem);
  if (vr != VK_SUCCESS) {
    error = "vdlssg: vulkan channel: vkAllocateMemory failed (" + std::to_string(int(vr)) + ")";
    destroyBufferResource(res);
    return false;
  }
  api_.bindBufferMemory(device_, res.buf, res.mem, 0);
  return true;
}

inline bool NgxVkRunner::mapPersistent(BufferRes& res, VkDeviceSize size, void*& ptr, std::string& error) {
  ptr = nullptr;
  res.mapped = false;
  if (api_.mapMemory(device_, res.mem, 0, size, 0, &ptr) != VK_SUCCESS || !ptr) {
    error = "vdlssg: vulkan channel: vkMapMemory failed";
    return false;
  }
  res.mapped = true;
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
  // Persistently mapped staging buffers must be unmapped before the memory is freed.
  if (res.mapped && res.mem && device_ && api_.unmapMemory) api_.unmapMemory(device_, res.mem);
  res.mapped = false;
  if (res.buf && device_ && api_.destroyBuffer) api_.destroyBuffer(device_, res.buf, nullptr);
  res.buf = VK_NULL_HANDLE;
  if (res.mem && device_ && api_.freeMemory) api_.freeMemory(device_, res.mem, nullptr);
  res.mem = VK_NULL_HANDLE;
}

inline void NgxVkRunner::destroy() {
  if (device_ && api_.deviceWaitIdle) {
    const VkResult vr = api_.deviceWaitIdle(device_);
    if (vr != VK_SUCCESS) {
      FGLOG_W("vdlssg", "vulkan channel: vkDeviceWaitIdle during destroy failed (%d)", int(vr));
    }
  } else if (device_) {
    FGLOG_W("vdlssg", "vulkan channel: vkDeviceWaitIdle is unavailable during destroy");
  }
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
  resColor_ = NVSDK_NGX_Resource_VK{};
  resDepth_ = NVSDK_NGX_Resource_VK{};
  resMv_ = NVSDK_NGX_Resource_VK{};
  resOut_ = NVSDK_NGX_Resource_VK{};
  resDis_ = NVSDK_NGX_Resource_VK{};
  for (int i = 0; i < kSlots; ++i) {
    if (fence_[i] && device_ && api_.destroyFence) api_.destroyFence(device_, fence_[i], nullptr);
    fence_[i] = VK_NULL_HANDLE;
    cmd_[i] = VK_NULL_HANDLE;
  }
  if (pool_ && device_ && api_.destroyCommandPool) api_.destroyCommandPool(device_, pool_, nullptr);
  pool_ = VK_NULL_HANDLE;
  queue_ = VK_NULL_HANDLE;
  bool deviceDestroyed = true;
  if (device_) {
    // A partial init can leave destroyDevice unresolved (loadDevice failed before resolving it);
    // try the device proc address directly before giving up.
    PFN_vkDestroyDevice destroyDevice = api_.destroyDevice;
    if (!destroyDevice && api_.gdpa) {
      destroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(api_.gdpa(device_, "vkDestroyDevice"));
    }
    if (destroyDevice) {
      destroyDevice(device_, nullptr);
    } else {
      deviceDestroyed = false;
      FGLOG_W("vdlssg", "vulkan channel: vkDestroyDevice is unavailable; keeping the VkInstance");
    }
  }
  device_ = VK_NULL_HANDLE;
  physical_ = VK_NULL_HANDLE;
  deviceLost_ = false;
  if (instance_) {
    // Destroying the instance while a live VkDevice still exists is undefined, so skip it if the
    // device could not be destroyed. A partial init can also leave destroyInstance unresolved
    // (loadInstance failed on its first entry point); fall back to vkGetInstanceProcAddr.
    if (deviceDestroyed) {
      PFN_vkDestroyInstance destroyInstance = api_.destroyInstance;
      if (!destroyInstance && api_.gipa) {
        destroyInstance =
            reinterpret_cast<PFN_vkDestroyInstance>(api_.gipa(instance_, "vkDestroyInstance"));
      }
      if (destroyInstance) {
        destroyInstance(instance_, nullptr);
      } else {
        FGLOG_W("vdlssg", "vulkan channel: vkDestroyInstance is unavailable; leaking the VkInstance");
      }
    } else {
      FGLOG_W("vdlssg", "vulkan channel: keeping the VkInstance because the VkDevice could not be destroyed");
    }
    instance_ = VK_NULL_HANDLE;
  }
}
