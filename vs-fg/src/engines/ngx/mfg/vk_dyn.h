#pragma once
// Dynamic Vulkan loader and low-level helpers for the mfg provider's Vulkan NGX channel.
//
// Vulkan is resolved from vulkan-1.dll at run time: the plugin does not link against the Vulkan
// loader, and the D3D12 channel still works on machines without a Vulkan runtime installed. All
// helpers are header-only and inline so no shared build file (CMakeLists) has to change.

#include <Windows.h>
#include <immintrin.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace vdlssg {
namespace vkmfg {

// --- Half float ---------------------------------------------------------------------------------

inline float halfToFloat(uint16_t h) {
  const uint32_t sign = uint32_t(h & 0x8000u) << 16;
  const uint32_t exp = (h >> 10) & 0x1Fu;
  const uint32_t mant = h & 0x3FFu;
  uint32_t bits = 0;
  if (exp == 0) {
    if (mant == 0) {
      bits = sign;
    } else {
      // Subnormal half: normalize.
      uint32_t e = 127 - 15 + 1;
      uint32_t m = mant;
      while ((m & 0x400u) == 0) {
        m <<= 1;
        --e;
      }
      m &= 0x3FFu;
      bits = sign | (e << 23) | (m << 13);
    }
  } else if (exp == 0x1F) {
    bits = sign | 0x7F800000u | (mant << 13);
  } else {
    bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
  }
  float out = 0.0f;
  std::memcpy(&out, &bits, sizeof(out));
  return out;
}

inline uint16_t floatToHalf(float f) {
  uint32_t bits = 0;
  std::memcpy(&bits, &f, sizeof(bits));
  const uint16_t sign = uint16_t((bits >> 16) & 0x8000u);
  const int32_t exp = int32_t((bits >> 23) & 0xFFu) - 127 + 15;
  const uint32_t mant = bits & 0x7FFFFFu;
  if (((bits >> 23) & 0xFFu) == 0xFFu) {
    // Inf or NaN.
    if (mant == 0) return uint16_t(sign | 0x7C00u);
    return uint16_t(sign | 0x7C00u | (mant >> 13) | 1u);
  }
  if (exp <= 0) {
    if (exp < -10) return sign;
    const uint32_t m = (mant | 0x800000u) >> (1 - exp);
    return uint16_t(sign | (m >> 13));
  }
  if (exp >= 0x1F) return uint16_t(sign | 0x7C00u);
  return uint16_t(sign | (uint16_t(exp) << 10) | (mant >> 13));
}

// --- Row parallel helper ------------------------------------------------------------------------

// Persistent worker pool: the per-call thread creation of the first version cost roughly as much
// as the pack/unpack work itself on 1080p frames. The instance is intentionally leaked so its
// worker threads are never joined from a static destructor during DLL unload.
class ThreadPool {
 public:
  static ThreadPool& instance() {
    static ThreadPool* pool = new ThreadPool();
    return *pool;
  }

  // Runs fn(0..jobs-1) on the calling thread and the workers; serialised between callers.
  void run(uint32_t jobs, const std::function<void(uint32_t)>& fn) {
    if (jobs == 0) return;
    if (jobs == 1) {
      fn(0);
      return;
    }
    std::lock_guard<std::mutex> runLock(runMu_);
    {
      std::lock_guard<std::mutex> lk(mu_);
      job_ = &fn;
      jobs_ = jobs;
      active_ = jobs;
      next_ = 0;
      ++generation_;
    }
    cv_.notify_all();
    work();
    std::unique_lock<std::mutex> lk(mu_);
    cvDone_.wait(lk, [this] { return active_ == 0; });
    job_ = nullptr;
  }

 private:
  ThreadPool() {
    const uint32_t n = (std::max)(1u, (std::min)(16u, std::thread::hardware_concurrency()));
    workers_.reserve(n > 1 ? n - 1 : 0);
    for (uint32_t i = 1; i < n; ++i) workers_.emplace_back([this] { workerLoop(); });
  }

  void work() {
    for (;;) {
      uint32_t idx = 0;
      {
        std::lock_guard<std::mutex> lk(mu_);
        if (next_ >= jobs_) return;
        idx = next_++;
      }
      (*job_)(idx);
      std::lock_guard<std::mutex> lk(mu_);
      if (--active_ == 0) cvDone_.notify_all();
    }
  }

  void workerLoop() {
    uint32_t seen = 0;
    for (;;) {
      {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [this, &seen] { return generation_ != seen; });
        seen = generation_;
      }
      work();
    }
  }

  std::mutex runMu_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::condition_variable cvDone_;
  std::vector<std::thread> workers_;
  const std::function<void(uint32_t)>* job_ = nullptr;
  uint32_t jobs_ = 0;
  uint32_t active_ = 0;
  uint32_t next_ = 0;
  uint32_t generation_ = 0;
};

template <class Fn>
inline void parallelRows(uint32_t rows, Fn&& fn) {
  if (rows == 0) return;
  const uint32_t threads = (std::max)(1u, (std::min)(16u, std::thread::hardware_concurrency()));
  if (rows < 64 || threads <= 1) {
    fn(0u, rows);
    return;
  }
  const uint32_t chunk = (rows + threads - 1) / threads;
  const uint32_t chunks = (rows + chunk - 1) / chunk;
  ThreadPool::instance().run(chunks, [&fn, chunk, rows](uint32_t t) {
    const uint32_t y0 = t * chunk;
    const uint32_t y1 = (std::min)(rows, y0 + chunk);
    fn(y0, y1);
  });
}

// --- Dynamic loader -----------------------------------------------------------------------------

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
  PFN_vkFreeCommandBuffers freeCommandBuffers = nullptr;
  PFN_vkResetCommandBuffer resetCommandBuffer = nullptr;
  PFN_vkBeginCommandBuffer beginCommandBuffer = nullptr;
  PFN_vkEndCommandBuffer endCommandBuffer = nullptr;
  PFN_vkQueueSubmit queueSubmit = nullptr;
  PFN_vkQueueWaitIdle queueWaitIdle = nullptr;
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

  // Loads vulkan-1.dll and the instance-independent entry points.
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
      return false;
    }
    createInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    if (!createInstance) {
      error = "vdlssg: vulkan channel: vkCreateInstance was not found";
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
    VKMFG_DEVICE(freeCommandBuffers, FreeCommandBuffers);
    VKMFG_DEVICE(resetCommandBuffer, ResetCommandBuffer);
    VKMFG_DEVICE(beginCommandBuffer, BeginCommandBuffer);
    VKMFG_DEVICE(endCommandBuffer, EndCommandBuffer);
    VKMFG_DEVICE(queueSubmit, QueueSubmit);
    VKMFG_DEVICE(queueWaitIdle, QueueWaitIdle);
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

// Queries the adapter LUID from VkPhysicalDeviceIDProperties (requires vulkan 1.1).
inline bool queryPhysicalDeviceLuid(const VkApi& vk, VkPhysicalDevice physical, LUID& luid,
                                    std::string& error) {
  if (!vk.getPhysicalDeviceProperties2) {
    error = "vdlssg: vulkan channel: vkGetPhysicalDeviceProperties2 is unavailable";
    return false;
  }
  VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
  VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
  props.pNext = &id;
  vk.getPhysicalDeviceProperties2(physical, &props);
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

}  // namespace vkmfg
}  // namespace vdlssg
