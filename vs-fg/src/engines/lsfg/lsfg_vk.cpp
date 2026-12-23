// lsfg_vk.cpp - Vulkan context and PE resource loader for the LSFG 3.1 engine.

#include "engines/lsfg/lsfg_vk.h"

#include <cstring>
#include <fstream>

namespace lsfg {
namespace {

uint16_t rd16(const uint8_t* p) { return uint16_t(p[0] | (uint16_t(p[1]) << 8)); }
uint32_t rd32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

struct PeSection {
  uint32_t va, vs, ro, rs;
};

// Maps an RVA inside a loaded PE image to its file offset via the section table.
bool rvaToOffset(const std::vector<PeSection>& secs, uint32_t rva, uint32_t& off) {
  for (const auto& s : secs) {
    const uint32_t span = s.vs > s.rs ? s.vs : s.rs;
    if (rva >= s.va && rva < s.va + span) {
      off = rva - s.va + s.ro;
      return true;
    }
  }
  return false;
}

std::string narrowPath(const std::wstring& wide) {
  if (wide.empty()) return std::string();
  const int n = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), int(wide.size()), nullptr, 0,
                                    nullptr, nullptr);
  if (n <= 0) return std::string();
  std::string out(size_t(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), int(wide.size()), out.data(), n, nullptr, nullptr);
  return out;
}

}  // namespace

bool loadPeResource(const std::wstring& dllPath, uint32_t type, uint32_t id,
                    std::vector<uint8_t>& data, std::string& error) {
  data.clear();
  std::ifstream file(dllPath, std::ios::binary | std::ios::ate);
  if (!file) {
    error = "cannot open " + narrowPath(dllPath);
    return false;
  }
  const std::streamoff len = file.tellg();
  if (len < 64) {
    error = "file too small";
    return false;
  }
  std::vector<uint8_t> d(static_cast<size_t>(len));
  file.seekg(0);
  file.read(reinterpret_cast<char*>(d.data()), len);
  if (d[0] != 'M' || d[1] != 'Z') {
    error = "not a PE file";
    return false;
  }
  // All PE offsets and sizes are computed in size_t so a corrupt header cannot wrap past the
  // bounds checks below.
  const size_t size = d.size();
  const uint32_t pe = rd32(d.data() + 0x3c);
  if (size_t(pe) > size || size - size_t(pe) < 24 ||
      std::memcmp(d.data() + pe, "PE\0\0", 4) != 0) {
    error = "bad PE header";
    return false;
  }
  const uint16_t nsect = rd16(d.data() + pe + 6);
  const uint16_t optsz = rd16(d.data() + pe + 20);
  const size_t opt = size_t(pe) + 24;
  // The PE32+ optional header must contain DataDirectory[2] (resource table) at offset 112+2*8.
  if (optsz < 132 || size - opt < 132) {
    error = "bad PE optional header";
    return false;
  }
  const size_t secBase = opt + size_t(optsz);
  if (secBase > size || size - secBase < size_t(nsect) * 40) {
    error = "section table out of bounds";
    return false;
  }
  std::vector<PeSection> secs(static_cast<size_t>(nsect));
  for (size_t i = 0; i < secs.size(); i++) {
    const uint8_t* s = d.data() + secBase + i * 40;
    secs[i] = {rd32(s + 12), rd32(s + 8), rd32(s + 20), rd32(s + 16)};
  }
  // DataDirectory[2] (resource table) starts at optional header offset 112 for PE32+.
  const uint32_t rsrcRva = rd32(d.data() + opt + 112 + 2 * 8);
  uint32_t base = 0;
  if (!rvaToOffset(secs, rsrcRva, base)) {
    error = "no resource table";
    return false;
  }
  auto fits = [&](size_t off, size_t need) { return off <= size && need <= size - off; };
  // Iterates the directory entries of one IMAGE_RESOURCE_DIRECTORY, yielding (key, offset).
  auto forEachEntry = [&](uint32_t dirOff, auto&& fn) -> bool {
    const size_t dir = size_t(base) + size_t(dirOff);
    if (!fits(dir, 16)) return false;
    const uint16_t named = rd16(d.data() + dir + 12);
    const uint16_t ids = rd16(d.data() + dir + 14);
    const size_t count = size_t(named) + ids;
    if (!fits(dir + 16, count * 8)) return false;
    for (size_t i = 0; i < count; i++) {
      const uint8_t* e = d.data() + dir + 16 + i * 8;
      const uint32_t nid = rd32(e);
      const uint32_t offs = rd32(e + 4);
      uint32_t key = nid;
      if (nid & 0x80000000u) key = kResourceMipmaps;  // the only named shader resource
      fn(key, offs);
    }
    return true;
  };

  bool found = false;
  uint32_t dataEntryOff = 0;
  forEachEntry(0, [&](uint32_t entryType, uint32_t typeOffs) {
    if (found || entryType != type || !(typeOffs & 0x80000000u)) return;
    const uint32_t dirOff = typeOffs & 0x7fffffffu;
    forEachEntry(dirOff, [&](uint32_t key, uint32_t keyOffs) {
      if (found || key != id || !(keyOffs & 0x80000000u)) return;
      const uint32_t langDir = keyOffs & 0x7fffffffu;
      forEachEntry(langDir, [&](uint32_t, uint32_t langOffs) {
        if (!found) {
          found = true;
          dataEntryOff = langOffs & 0x7fffffffu;
        }
      });
    });
  });
  const size_t dataEntry = size_t(base) + size_t(dataEntryOff);
  if (!found || !fits(dataEntry, 8)) {
    error = "resource " + std::to_string(id) + " not found";
    return false;
  }
  const uint32_t dataRva = rd32(d.data() + dataEntry);
  const uint32_t dataSize = rd32(d.data() + dataEntry + 4);
  uint32_t dataOff = 0;
  if (!rvaToOffset(secs, dataRva, dataOff) || !fits(size_t(dataOff), dataSize) || dataSize < 4) {
    error = "resource " + std::to_string(id) + " has invalid bounds";
    return false;
  }
  data.assign(d.begin() + dataOff, d.begin() + dataOff + dataSize);
  return true;
}

bool loadShaderResource(const std::wstring& dllPath, uint32_t id, std::vector<uint32_t>& spirv,
                        std::string& error) {
  std::vector<uint8_t> bytes;
  if (!loadPeResource(dllPath, 10u, id, bytes, error)) return false;
  if ((bytes.size() & 3u) != 0) {
    error = "resource " + std::to_string(id) + " is not 32-bit aligned";
    return false;
  }
  spirv.resize(bytes.size() / 4);
  std::memcpy(spirv.data(), bytes.data(), bytes.size());
  if (spirv.empty() || spirv[0] != 0x07230203u) {
    error = "resource " + std::to_string(id) + " is not SPIR-V";
    return false;
  }
  return true;
}

bool VkDeviceCtx::init(int adapterIndex, bool adapterAuto, bool halfPrecision,
                       const uint8_t* matchUuid, bool exportMemory, bool requireFormatlessStorage,
                       bool requireImageGatherExtended, std::string& error) {
  VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  ai.pApplicationName = "vlsfg";
  // 1.2 is needed for VkPhysicalDeviceVulkan12Features::shaderFloat16 (the half-precision shader
  // set). An old loader/driver that refuses 1.2 still gets the 1.1 path (fp16 then unrequestable).
  ai.apiVersion = VK_API_VERSION_1_2;
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &ai;
  VkResult instRes = vkCreateInstance(&ici, nullptr, &instance);
  if (instRes == VK_ERROR_INCOMPATIBLE_DRIVER) {
    ai.apiVersion = VK_API_VERSION_1_1;
    instRes = vkCreateInstance(&ici, nullptr, &instance);
  }
  if (instRes != VK_SUCCESS) {
    error = "vkCreateInstance failed";
    return false;
  }
  uint32_t count = 0;
  if (vkEnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS || count == 0) {
    error = "no Vulkan physical devices";
    destroy();
    return false;
  }
  std::vector<VkPhysicalDevice> devs(count);
  vkEnumeratePhysicalDevices(instance, &count, devs.data());

  auto findComputeFamily = [](VkPhysicalDevice pd, uint32_t& out) -> bool {
    uint32_t n = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, nullptr);
    std::vector<VkQueueFamilyProperties> fams(n);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, fams.data());
    for (uint32_t i = 0; i < n; i++) {
      if (fams[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
        out = i;
        return true;
      }
    }
    return false;
  };

  int best = -1;
  int bestScore = -1;
  if (matchUuid) {
    // GPU-resident mode: the shared buffers live on the VapourSynth core's Vulkan device, so the
    // pipeline has to run on that same physical device (matched by deviceUUID, like CUDA does).
    for (uint32_t i = 0; i < count; i++) {
      uint32_t fam = 0;
      if (!findComputeFamily(devs[i], fam)) continue;
      VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
      VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
      p2.pNext = &id;
      vkGetPhysicalDeviceProperties2(devs[i], &p2);
      if (std::memcmp(id.deviceUUID, matchUuid, 16) == 0) {
        best = int(i);
        break;
      }
    }
    if (best < 0) {
      error = "no Vulkan physical device matches the VapourSynth core's device UUID; the GPU-resident "
              "path needs the core and the LSFG pipeline on the same GPU";
      destroy();
      return false;
    }
  } else if (!adapterAuto && adapterIndex >= 0 && uint32_t(adapterIndex) < count) {
    uint32_t fam = 0;
    if (findComputeFamily(devs[size_t(adapterIndex)], fam)) best = adapterIndex;
  }
  if (best < 0) {
    for (uint32_t i = 0; i < count; i++) {
      uint32_t fam = 0;
      if (!findComputeFamily(devs[i], fam)) continue;
      VkPhysicalDeviceProperties p{};
      vkGetPhysicalDeviceProperties(devs[i], &p);
      int score = 1;
      if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score += 100;
      if (p.vendorID == 0x10DE) score += 50;
      if (score > bestScore) {
        bestScore = score;
        best = int(i);
      }
    }
  }
  if (best < 0) {
    error = "no Vulkan device with a compute queue";
    destroy();
    return false;
  }
  phys = devs[size_t(best)];
  vkGetPhysicalDeviceProperties(phys, &props);
  vkGetPhysicalDeviceMemoryProperties(phys, &memProps);
  if (!findComputeFamily(phys, family)) {
    error = "compute queue family not found";
    destroy();
    return false;
  }

  VkPhysicalDeviceFeatures avail{};
  vkGetPhysicalDeviceFeatures(phys, &avail);
  VkPhysicalDeviceVulkan12Features avail12{};
  avail12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  if (props.apiVersion >= VK_API_VERSION_1_2) {
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.pNext = &avail12;
    vkGetPhysicalDeviceFeatures2(phys, &f2);
  }
  VkPhysicalDeviceFeatures want{};
  // R8_UNORM / RGBA8_UNORM / RGBA16_SFLOAT storage images need the extended formats feature.
  want.shaderStorageImageExtendedFormats = avail.shaderStorageImageExtendedFormats;
  if (!avail.shaderStorageImageExtendedFormats) {
    error = std::string("Vulkan device '") + props.deviceName +
            "' lacks shaderStorageImageExtendedFormats";
    destroy();
    return false;
  }
  // LSFG 4.0 writes storage images without a SPIR-V format qualifier.
  if (requireFormatlessStorage && !avail.shaderStorageImageWriteWithoutFormat) {
    error = std::string("Vulkan device '") + props.deviceName +
            "' lacks shaderStorageImageWriteWithoutFormat, required by lsfg_model=4.0";
    destroy();
    return false;
  }
  want.shaderStorageImageWriteWithoutFormat = avail.shaderStorageImageWriteWithoutFormat;
  formatlessStorage = want.shaderStorageImageWriteWithoutFormat == VK_TRUE;
  // The official LSFG 4.0 shaders use image gather (alpha0 and the motion shaders).
  if (requireImageGatherExtended && !avail.shaderImageGatherExtended) {
    error = std::string("Vulkan device '") + props.deviceName +
            "' lacks shaderImageGatherExtended, required by lsfg_model=4.0";
    destroy();
    return false;
  }
  want.shaderImageGatherExtended = avail.shaderImageGatherExtended;
  imageGatherExtended = want.shaderImageGatherExtended == VK_TRUE;
  VkPhysicalDeviceVulkan12Features want12{};
  want12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  if (halfPrecision) {
    // The +48 shader set declares Float16 arithmetic (OpCapability Float16); the images stay 8-bit
    // UNORM / RGBA16F, so shaderFloat16 is the only feature it needs.
    if (props.apiVersion < VK_API_VERSION_1_2 || !avail12.shaderFloat16) {
      error = std::string("Vulkan device '") + props.deviceName +
              "' lacks shaderFloat16 (Vulkan 1.2), required by lsfg_fp16=1";
      destroy();
      return false;
    }
    want12.shaderFloat16 = VK_TRUE;
  }
  if (exportMemory) {
    uint32_t extCount = 0;
    vkEnumerateDeviceExtensionProperties(phys, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> exts(extCount);
    vkEnumerateDeviceExtensionProperties(phys, nullptr, &extCount, exts.data());
    bool hasWin32 = false;
    for (const auto& e : exts)
      if (std::strcmp(e.extensionName, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) == 0)
        hasWin32 = true;
    if (!hasWin32) {
      error = std::string("Vulkan device '") + props.deviceName +
              "' lacks " VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME
              ", needed to share the LSFG buffers with CUDA";
      destroy();
      return false;
    }
  }

  const float priority = 1.0f;
  VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qci.queueFamilyIndex = family;
  qci.queueCount = 1;
  qci.pQueuePriorities = &priority;
  const char* deviceExts[] = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME};
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;
  dci.pEnabledFeatures = &want;
  if (halfPrecision) dci.pNext = &want12;
  if (exportMemory) {
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = deviceExts;
  }
  if (vkCreateDevice(phys, &dci, nullptr, &device) != VK_SUCCESS) {
    error = "vkCreateDevice failed";
    destroy();
    return false;
  }
  vkGetDeviceQueue(device, family, 0, &queue);
  if (exportMemory) {
    getMemoryWin32Handle = reinterpret_cast<PFN_vkGetMemoryWin32HandleKHR>(
        vkGetDeviceProcAddr(device, "vkGetMemoryWin32HandleKHR"));
    if (!getMemoryWin32Handle) {
      error = "vkGetMemoryWin32HandleKHR is not available";
      destroy();
      return false;
    }
  }
  exportable = exportMemory;
  return true;
}

void VkDeviceCtx::destroy() {
  getMemoryWin32Handle = nullptr;
  exportable = false;
  formatlessStorage = false;
  imageGatherExtended = false;
  if (device) {
    vkDestroyDevice(device, nullptr);
    device = VK_NULL_HANDLE;
  }
  if (instance) {
    vkDestroyInstance(instance, nullptr);
    instance = VK_NULL_HANDLE;
  }
  phys = VK_NULL_HANDLE;
  queue = VK_NULL_HANDLE;
  family = 0;
}

uint32_t VkDeviceCtx::findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags want) const {
  for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
    if ((typeBits & (1u << i)) &&
        (memProps.memoryTypes[i].propertyFlags & want) == want) {
      return i;
    }
  }
  return UINT32_MAX;
}

bool VkDeviceCtx::createImage(uint32_t w, uint32_t h, VkFormat format, uint32_t layers,
                              VkImageUsageFlags usage, VkImage& image, VkDeviceMemory& memory,
                              std::string& error) const {
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = format;
  ci.extent = {w, h, 1};
  ci.mipLevels = 1;
  ci.arrayLayers = layers;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = usage;
  ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (vkCreateImage(device, &ci, nullptr, &image) != VK_SUCCESS) {
    error = "vkCreateImage failed (" + std::to_string(w) + "x" + std::to_string(h) + ", format " +
            std::to_string(int(format)) + ", layers " + std::to_string(layers) + ")";
    return false;
  }
  VkMemoryRequirements req{};
  vkGetImageMemoryRequirements(device, image, &req);
  uint32_t type = findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (type == UINT32_MAX) type = findMemoryType(req.memoryTypeBits, 0);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = type;
  if (type == UINT32_MAX || vkAllocateMemory(device, &ai, nullptr, &memory) != VK_SUCCESS) {
    error = "VkAllocateMemory for image failed";
    vkDestroyImage(device, image, nullptr);
    image = VK_NULL_HANDLE;
    return false;
  }
  vkBindImageMemory(device, image, memory, 0);
  return true;
}

bool VkDeviceCtx::createBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                               VkMemoryPropertyFlags props, VkBuffer& buffer,
                               VkDeviceMemory& memory, std::string& error) const {
  VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  ci.size = size;
  ci.usage = usage;
  ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (vkCreateBuffer(device, &ci, nullptr, &buffer) != VK_SUCCESS) {
    error = "vkCreateBuffer failed";
    return false;
  }
  VkMemoryRequirements req{};
  vkGetBufferMemoryRequirements(device, buffer, &req);
  const uint32_t type = findMemoryType(req.memoryTypeBits, props);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = type;
  if (type == UINT32_MAX || vkAllocateMemory(device, &ai, nullptr, &memory) != VK_SUCCESS) {
    error = "vkAllocateMemory for buffer failed";
    vkDestroyBuffer(device, buffer, nullptr);
    buffer = VK_NULL_HANDLE;
    return false;
  }
  vkBindBufferMemory(device, buffer, memory, 0);
  return true;
}

bool VkDeviceCtx::createExportableBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                                         VkBuffer& buffer, VkDeviceMemory& memory,
                                         std::string& error) const {
  VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
  ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
  VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  ci.pNext = &ext;
  ci.size = size;
  ci.usage = usage;
  ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (vkCreateBuffer(device, &ci, nullptr, &buffer) != VK_SUCCESS) {
    error = "vkCreateBuffer(exportable) failed";
    return false;
  }
  VkMemoryRequirements req{};
  vkGetBufferMemoryRequirements(device, buffer, &req);
  uint32_t type = findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (type == UINT32_MAX) type = findMemoryType(req.memoryTypeBits, 0);
  // Exporting a Win32 handle needs a dedicated allocation, and CUDA imports the same allocation.
  VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
  ded.buffer = buffer;
  VkExportMemoryAllocateInfo exp{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
  exp.pNext = &ded;
  exp.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.pNext = &exp;
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = type;
  if (type == UINT32_MAX || vkAllocateMemory(device, &ai, nullptr, &memory) != VK_SUCCESS) {
    error = "vkAllocateMemory(exportable) failed";
    vkDestroyBuffer(device, buffer, nullptr);
    buffer = VK_NULL_HANDLE;
    return false;
  }
  if (vkBindBufferMemory(device, buffer, memory, 0) != VK_SUCCESS) {
    error = "vkBindBufferMemory(exportable) failed";
    vkDestroyBuffer(device, buffer, nullptr);
    vkFreeMemory(device, memory, nullptr);
    buffer = VK_NULL_HANDLE;
    memory = VK_NULL_HANDLE;
    return false;
  }
  return true;
}

bool VkDeviceCtx::exportMemoryHandle(VkDeviceMemory memory, uint64_t& handle,
                                     std::string& error) const {
  handle = 0;
  if (!getMemoryWin32Handle) {
    error = "vkGetMemoryWin32HandleKHR is not loaded";
    return false;
  }
  VkMemoryGetWin32HandleInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
  info.memory = memory;
  info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
  HANDLE h = nullptr;
  const VkResult res = getMemoryWin32Handle(device, &info, &h);
  if (res != VK_SUCCESS || !h) {
    error = "vkGetMemoryWin32HandleKHR failed (" + std::to_string(int(res)) + ")";
    return false;
  }
  handle = reinterpret_cast<uint64_t>(h);
  return true;
}

VkImageView VkDeviceCtx::createView(VkImage image, VkFormat format, uint32_t layers) const {
  VkImageViewCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  ci.image = image;
  ci.viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
  ci.format = format;
  ci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  ci.subresourceRange.baseMipLevel = 0;
  ci.subresourceRange.levelCount = 1;
  ci.subresourceRange.baseArrayLayer = 0;
  ci.subresourceRange.layerCount = layers;
  VkImageView view = VK_NULL_HANDLE;
  if (vkCreateImageView(device, &ci, nullptr, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
  return view;
}

}  // namespace lsfg
