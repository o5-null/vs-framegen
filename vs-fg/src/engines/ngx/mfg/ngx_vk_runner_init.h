#pragma once
// Device setup for NgxVkRunner (split out of ngx_vk_runner_device.h). Included by
// ngx_vk_runner_device.h inside namespace vdlssg after the class declaration.

inline bool NgxVkRunner::init(const LUID& adapterLuid, uint32_t width, uint32_t height,
                              uint32_t motionWidth, uint32_t motionHeight, std::string& error) {
  if (device_) {
    error = "vdlssg: vulkan channel: the runner is already initialised";
    return false;
  }
  if (width == 0 || height == 0) {
    error = "vdlssg: vulkan channel: frame dimensions must be non-zero";
    return false;
  }
  const uint32_t mvWidth = motionWidth ? motionWidth : width;
  const uint32_t mvHeight = motionHeight ? motionHeight : height;
  if (mvWidth == 0 || mvHeight == 0) {
    error = "vdlssg: vulkan channel: motion field dimensions must be non-zero";
    return false;
  }
  width_ = width;
  height_ = height;
  motionWidth_ = mvWidth;
  motionHeight_ = mvHeight;
  if (!api_.load(error)) return false;

  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "vdlssg";
  app.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
  app.pEngineName = "vdlssg";
  app.engineVersion = VK_MAKE_VERSION(1, 0, 0);
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &app;
  // Try 1.2 first (needed for the 1.2 feature chain); the runner resolves 1.1 entry points
  // (vkGetPhysicalDeviceProperties2 / vkGetPhysicalDeviceFeatures2), so 1.1 is the minimum.
  const uint32_t apiVersions[] = {VK_API_VERSION_1_2, VK_API_VERSION_1_1};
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
  for (VkPhysicalDevice pd : devices) {
    LUID luid{};
    std::string ignored;
    if (vkmfg::queryPhysicalDeviceLuid(api_, pd, luid, ignored) && luid.LowPart == adapterLuid.LowPart &&
        luid.HighPart == adapterLuid.HighPart) {
      physical_ = pd;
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
  initResourceDescriptors();
  return true;
}
