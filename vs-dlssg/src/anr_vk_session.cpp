// Apex Neural Rendering (ANR) frame generation session, Vulkan backend. See anr_vk_session.h for the
// rationale; short version: drive the pack through its Vulkan NGX exports on a VkDevice we own, so
// one pair is one command buffer, one submit and one staging readback - instead of the D3D12 bridge
// that evaluates, submits and Maps once per multi-frame slot.
//
// The pack still writes CPU frames here (fg::PlaneSink): the plugin declares CPU output, so this
// file needs no VapourSynth Vulkan API. Handing the staging copy to VS as a GPU frame is a later
// change on the generator side only.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <d3d11.h>
#include <d3d12.h>

#include <vulkan/vulkan.h>
#include <vulkan/vulkan_win32.h>

#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssg.h>
#include <nvsdk_ngx_defs_vk.h>
#include <nvsdk_ngx_params.h>
#include <nvsdk_ngx_vk.h>

#include "anr_vk_session.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace anrvk {
namespace {

using clock_now = std::chrono::steady_clock;

double msSince(clock_now::time_point t0) {
  return std::chrono::duration<double, std::milli>(clock_now::now() - t0).count();
}

double ms(clock_now::time_point a, clock_now::time_point b) {
  return std::chrono::duration<double, std::milli>(b - a).count();
}

constexpr uint32_t kMaxOutputs = 6;
constexpr uint64_t kAppId = 102100511;  // the ANR pack's app id (same as the D3D12 session)
const VkFormat kColorFormat = VK_FORMAT_R16G16B16A16_SFLOAT;  // the pack runs on an RGBA16F backbuffer
const VkFormat kDepthFormat = VK_FORMAT_R32_SFLOAT;
const VkFormat kMotionFormat = VK_FORMAT_R16G16_SFLOAT;

// --- half <-> float ---------------------------------------------------------------------------

float halfToFloat(uint16_t h) {
  const uint32_t sign = (h >> 15) & 1u;
  const uint32_t exp = (h >> 10) & 0x1f;
  const uint32_t mant = h & 0x3ff;
  uint32_t bits;
  if (exp == 0) {
    bits = (mant == 0) ? (sign << 31) : ((sign << 31) | (((127 - 15 + 1) << 23) + (mant << 13)));
  } else if (exp == 0x1f) {
    bits = (sign << 31) | (0xffu << 23) | (mant << 13);
  } else {
    bits = (sign << 31) | ((exp + (127 - 15)) << 23) | (mant << 13);
  }
  float f;
  std::memcpy(&f, &bits, sizeof(f));
  return f;
}

uint16_t floatToHalf(float f) {
  uint32_t x;
  std::memcpy(&x, &f, sizeof(x));
  const uint32_t sign = (x >> 16) & 0x8000;
  int32_t exp = static_cast<int32_t>((x >> 23) & 0xff) - 127 + 15;
  uint32_t mant = x & 0x7fffff;
  if (exp <= 0) return static_cast<uint16_t>(sign);
  if (exp >= 0x1f) return static_cast<uint16_t>(sign | 0x7c00);
  return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

// Split a row range across hardware threads. Packing/unpacking is pure CPU work and was the
// dominant per-pair cost for high multipliers (one slot at a time otherwise).
template <class Fn>
void parallelRows(uint32_t rows, Fn&& fn) {
  static const uint32_t hw = [] {
    const unsigned n = std::thread::hardware_concurrency();
    return std::max(1u, std::min(n == 0 ? 1u : n, 16u));
  }();
  const uint32_t threads = std::min(hw, std::max(1u, rows));
  if (threads <= 1) {
    fn(0u, rows);
    return;
  }
  const uint32_t chunk = (rows + threads - 1) / threads;
  std::vector<std::thread> pool;
  pool.reserve(threads - 1);
  for (uint32_t i = 1; i < threads; ++i) {
    const uint32_t b = i * chunk;
    const uint32_t e = std::min(rows, b + chunk);
    if (b < e) pool.emplace_back([&fn, b, e] { fn(b, e); });
  }
  fn(0u, std::min(rows, chunk));
  for (auto& t : pool) t.join();
}

// --- Vulkan resource helpers ------------------------------------------------------------------

uint32_t findMemoryType(VkPhysicalDevice phys, uint32_t typeBits, VkMemoryPropertyFlags want,
                        VkMemoryPropertyFlags prefer = 0) {
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(phys, &mp);
  uint32_t fallback = UINT32_MAX;
  for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
    const VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
    if ((typeBits & (1u << i)) && (f & want) == want) {
      if ((f & prefer) == prefer) return i;
      if (fallback == UINT32_MAX) fallback = i;
    }
  }
  return fallback == UINT32_MAX ? 0 : fallback;
}

bool createImage(VkDevice dev, VkPhysicalDevice phys, uint32_t w, uint32_t h, VkFormat fmt,
                 VkImageUsageFlags usage, VkImage& img, VkDeviceMemory& mem, std::string& error) {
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
  if (vkCreateImage(dev, &ci, nullptr, &img) != VK_SUCCESS) {
    error = "vanrvk: vkCreateImage failed";
    return false;
  }
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(dev, img, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = findMemoryType(phys, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (vkAllocateMemory(dev, &ai, nullptr, &mem) != VK_SUCCESS ||
      vkBindImageMemory(dev, img, mem, 0) != VK_SUCCESS) {
    error = "vanrvk: image memory allocation failed";
    return false;
  }
  return true;
}

VkImageView createView(VkDevice dev, VkImage img, VkFormat fmt) {
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = img;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = fmt;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkImageView view = VK_NULL_HANDLE;
  vkCreateImageView(dev, &vi, nullptr, &view);
  return view;
}

bool createBuffer(VkDevice dev, VkPhysicalDevice phys, VkDeviceSize size, VkBufferUsageFlags usage,
                  VkMemoryPropertyFlags props, VkBuffer& buf, VkDeviceMemory& mem, std::string& error,
                  VkMemoryPropertyFlags prefer = 0) {
  VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bi.size = size;
  bi.usage = usage;
  bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (vkCreateBuffer(dev, &bi, nullptr, &buf) != VK_SUCCESS) {
    error = "vanrvk: vkCreateBuffer failed";
    return false;
  }
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(dev, buf, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = findMemoryType(phys, req.memoryTypeBits, props, prefer);
  if (vkAllocateMemory(dev, &ai, nullptr, &mem) != VK_SUCCESS ||
      vkBindBufferMemory(dev, buf, mem, 0) != VK_SUCCESS) {
    error = "vanrvk: buffer memory allocation failed";
    return false;
  }
  return true;
}

void transitionToGeneral(VkCommandBuffer c, VkImage img) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  b.srcAccessMask = 0;
  b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
  vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                       nullptr, 0, nullptr, 1, &b);
}

void memoryBarrier(VkCommandBuffer c, VkAccessFlags src, VkAccessFlags dst) {
  VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  b.srcAccessMask = src;
  b.dstAccessMask = dst;
  vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b,
                       0, nullptr, 0, nullptr);
}

void copyBufferToImage(VkCommandBuffer c, VkBuffer buf, VkImage img, uint32_t w, uint32_t h) {
  VkBufferImageCopy r{};
  r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  r.imageExtent = {w, h, 1};
  vkCmdCopyBufferToImage(c, buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
}

void copyImageToBuffer(VkCommandBuffer c, VkImage img, VkBuffer buf, VkDeviceSize offset, uint32_t w,
                       uint32_t h) {
  VkBufferImageCopy r{};
  r.bufferOffset = offset;
  r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  r.imageExtent = {w, h, 1};
  vkCmdCopyImageToBuffer(c, img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &r);
}

// --- NGX parameter surface --------------------------------------------------------------------
// The provider reads its inputs back out of an NVSDK_NGX_Parameter we own; same typed map as the
// D3D12 session (anr_session.cpp).

struct Value {
  enum class Type { None, U64, Integer, Float, Double, Resource11, Resource12, Pointer };
  Type type = Type::None;
  unsigned long long bits = 0;
  double number = 0.0;
  void* pointer = nullptr;
};

class Parameter final : public NVSDK_NGX_Parameter {
 public:
  void Set(const char* n, unsigned long long v) override { store(n, v); }
  void Set(const char* n, float v) override { storeReal(n, v, Value::Type::Float); }
  void Set(const char* n, double v) override { storeReal(n, v, Value::Type::Double); }
  void Set(const char* n, unsigned int v) override { store(n, v); }
  void Set(const char* n, int v) override { store(n, static_cast<unsigned long long>(v)); }
  void Set(const char* n, ID3D11Resource* v) override { storePtr(n, v, Value::Type::Resource11); }
  void Set(const char* n, ID3D12Resource* v) override { storePtr(n, v, Value::Type::Resource12); }
  void Set(const char* n, void* v) override { storePtr(n, v, Value::Type::Pointer); }

  NVSDK_NGX_Result Get(const char* n, unsigned long long* o) const override { return getU64(n, o); }
  NVSDK_NGX_Result Get(const char* n, float* o) const override { return getF(n, o); }
  NVSDK_NGX_Result Get(const char* n, double* o) const override { return getD(n, o); }
  NVSDK_NGX_Result Get(const char* n, unsigned int* o) const override { return getUI(n, o); }
  NVSDK_NGX_Result Get(const char* n, int* o) const override { return getI(n, o); }
  NVSDK_NGX_Result Get(const char* n, ID3D11Resource** o) const override {
    Value v;
    if (!lookup(n, v)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *o = static_cast<ID3D11Resource*>(v.pointer);
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result Get(const char* n, ID3D12Resource** o) const override {
    Value v;
    if (!lookup(n, v)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *o = static_cast<ID3D12Resource*>(v.pointer);
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result Get(const char* n, void** o) const override {
    Value v;
    if (!lookup(n, v)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *o = v.pointer;
    return NVSDK_NGX_Result_Success;
  }
  void Reset() override { values_.clear(); }

 private:
  void store(const char* n, unsigned long long v) {
    Value& x = values_[n];
    x.type = Value::Type::U64;
    x.bits = v;
  }
  void storeReal(const char* n, double v, Value::Type t) {
    Value& x = values_[n];
    x.type = t;
    x.number = v;
  }
  void storePtr(const char* n, void* p, Value::Type t) {
    Value& x = values_[n];
    x.type = t;
    x.pointer = p;
  }
  bool lookup(const char* n, Value& out) const {
    auto it = values_.find(n);
    if (it == values_.end()) return false;
    out = it->second;
    return true;
  }
  unsigned long long integral(const Value& v) const {
    switch (v.type) {
      case Value::Type::U64: return v.bits;
      case Value::Type::Integer: return static_cast<unsigned long long>(v.bits);
      case Value::Type::Float: return static_cast<unsigned long long>(v.number);
      case Value::Type::Double: return static_cast<unsigned long long>(v.number);
      default: return 0;
    }
  }
  NVSDK_NGX_Result getU64(const char* n, unsigned long long* o) const {
    Value v;
    if (!lookup(n, v)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *o = integral(v);
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result getF(const char* n, float* o) const {
    Value v;
    if (!lookup(n, v)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *o = static_cast<float>(v.type == Value::Type::Float || v.type == Value::Type::Double
                                ? v.number
                                : static_cast<double>(integral(v)));
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result getD(const char* n, double* o) const {
    Value v;
    if (!lookup(n, v)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *o = (v.type == Value::Type::Float || v.type == Value::Type::Double) ? v.number
                                                                        : static_cast<double>(integral(v));
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result getUI(const char* n, unsigned int* o) const {
    Value v;
    if (!lookup(n, v)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *o = static_cast<unsigned int>(integral(v));
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result getI(const char* n, int* o) const {
    Value v;
    if (!lookup(n, v)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *o = static_cast<int>(integral(v));
    return NVSDK_NGX_Result_Success;
  }

  std::map<std::string, Value> values_;
};

using PfnInit = NVSDK_NGX_Result(NVSDK_CONV*)(uint64_t, const wchar_t*, VkInstance,
                                                             VkPhysicalDevice, VkDevice,
                                                             NVSDK_NGX_Version);
using PfnInitExt2 = NVSDK_NGX_Result(NVSDK_CONV*)(uint64_t, const wchar_t*, VkInstance, VkPhysicalDevice,
                                                  VkDevice, PFN_vkGetInstanceProcAddr,
                                                  PFN_vkGetDeviceProcAddr, NVSDK_NGX_Version,
                                                  const NVSDK_NGX_Parameter*);
using PfnPopulate = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
using PfnCreateFeature = NVSDK_NGX_Result(NVSDK_CONV*)(VkCommandBuffer, NVSDK_NGX_Feature,
                                                       const NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using PfnCreateFeature1 = NVSDK_NGX_Result(NVSDK_CONV*)(VkDevice, VkCommandBuffer, NVSDK_NGX_Feature,
                                                        const NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using PfnEvaluate = NVSDK_NGX_Result(NVSDK_CONV*)(VkCommandBuffer, const NVSDK_NGX_Handle*,
                                                  const NVSDK_NGX_Parameter*, void*);
using PfnReleaseFeature = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
using PfnShutdown1 = NVSDK_NGX_Result(NVSDK_CONV*)(VkDevice);
using PfnShutdown = NVSDK_NGX_Result(NVSDK_CONV*)();

struct VkExports {
  HMODULE module = nullptr;
  PfnInit init = nullptr;
  PfnInitExt2 initExt2 = nullptr;
  PfnPopulate populate = nullptr;
  PfnCreateFeature createFeature = nullptr;
  PfnCreateFeature1 createFeature1 = nullptr;
  PfnEvaluate evaluateFeature = nullptr;
  PfnReleaseFeature releaseFeature = nullptr;
  PfnShutdown1 shutdownDev = nullptr;
  PfnShutdown shutdown = nullptr;
};

bool failed(NVSDK_NGX_Result r) { return r != NVSDK_NGX_Result_Success; }

template <typename T>
T resolveExport(HMODULE m, const char* name) {
  return reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(m, name)));
}

std::wstring getEnvW(const wchar_t* name) {
  wchar_t buf[MAX_PATH * 4];
  const DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
  return n ? std::wstring(buf, n) : std::wstring();
}

bool fileExists(const std::wstring& p) {
  const DWORD a = GetFileAttributesW(p.c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool loadProvider(const std::wstring& proxyDir, VkExports& ex, std::string& error) {
  std::wstring candidates[3];
  int n = 0;
  candidates[n++] = proxyDir + L"\\Apex Neural Rendering FG\\dlssg\\nvngx_dlssg.dll";
  const std::wstring env = getEnvW(L"VDLSSG_NGX_DLL");
  if (!env.empty()) candidates[n++] = env;
  candidates[n++] = proxyDir + L"\\nvngx_dlssg.dll";
  for (int i = 0; i < n; ++i) {
    if (!fileExists(candidates[i])) continue;
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS |
                             LOAD_LIBRARY_SEARCH_SYSTEM32);
    ex.module = LoadLibraryExW(candidates[i].c_str(), nullptr,
                               LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (ex.module) break;
  }
  if (!ex.module) {
    char narrow[MAX_PATH * 4] = {};
    WideCharToMultiByte(CP_UTF8, 0, proxyDir.c_str(), -1, narrow, sizeof(narrow), nullptr, nullptr);
    char msg[512];
    snprintf(msg, sizeof(msg), "vanrvk: cannot load nvngx_dlssg.dll (proxyDir=%s, lastError=%lu)",
             narrow, static_cast<unsigned long>(GetLastError()));
    error = msg;
    return false;
  }
  ex.initExt2 = resolveExport<PfnInitExt2>(ex.module, "NVSDK_NGX_VULKAN_Init_Ext2");
  ex.init = resolveExport<PfnInit>(ex.module, "NVSDK_NGX_VULKAN_Init");
  ex.populate = resolveExport<PfnPopulate>(ex.module, "NVSDK_NGX_VULKAN_PopulateParameters_Impl");
  ex.createFeature = resolveExport<PfnCreateFeature>(ex.module, "NVSDK_NGX_VULKAN_CreateFeature");
  ex.createFeature1 = resolveExport<PfnCreateFeature1>(ex.module, "NVSDK_NGX_VULKAN_CreateFeature1");
  ex.evaluateFeature = resolveExport<PfnEvaluate>(ex.module, "NVSDK_NGX_VULKAN_EvaluateFeature");
  ex.releaseFeature = resolveExport<PfnReleaseFeature>(ex.module, "NVSDK_NGX_VULKAN_ReleaseFeature");
  ex.shutdownDev = resolveExport<PfnShutdown1>(ex.module, "NVSDK_NGX_VULKAN_Shutdown1");
  ex.shutdown = resolveExport<PfnShutdown>(ex.module, "NVSDK_NGX_VULKAN_Shutdown");
  if (!ex.evaluateFeature) {
    ex.evaluateFeature = resolveExport<PfnEvaluate>(ex.module, "NVSDK_NGX_VULKAN_EvaluateFeature_C");
  }
  if (!ex.populate || !ex.evaluateFeature || (!ex.createFeature1 && !ex.createFeature) ||
      (!ex.initExt2 && !ex.init)) {
    error = "vanrvk: the provider does not export the Vulkan NGX entry points";
    return false;
  }
  return true;
}

std::string readFile(const std::wstring& path) {
  std::ifstream in(std::filesystem::path(path), std::ios::binary);
  if (!in) return {};
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

bool writeFile(const std::wstring& path, const std::string& data) {
  std::ofstream out(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
  if (!out) return false;
  out.write(data.data(), static_cast<std::streamsize>(data.size()));
  return static_cast<bool>(out);
}

// Replace the ini's 'path' value with |backend|, keeping every other line. Returns false when the
// file is missing or has no path line, which the caller treats as "leave the pack alone".
bool patchIniPath(const std::wstring& iniPath, const char* backend, std::string& /*out*/, bool& changed) {
  changed = false;
  std::string text = readFile(iniPath);
  if (text.empty()) return false;
  const std::string key = "path";
  size_t bestKey = std::string::npos;
  int depth = 0;
  std::string bestIndent;
  for (size_t i = 0; i < text.size();) {
    const size_t lineEnd = text.find('\n', i);
    const size_t end = lineEnd == std::string::npos ? text.size() : lineEnd;
    std::string line = text.substr(i, end - i);
    size_t k = 0;
    while (k < line.size() && (line[k] == ' ' || line[k] == '\t')) ++k;
    const size_t keyStart = k;
    if (k < line.size() && line[k] != ']' && line[k] != ';' && line[k] != '#') {
      size_t s = line.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-",
                                        k);
      if (s != std::string::npos && s < line.size() && (line[s] == '=' || line[s] == ' ')) {
        std::string name = line.substr(k, s - k);
        if (name == key) {
          size_t v = s;
          while (v < line.size() && line[v] != '=') ++v;
          if (v < line.size()) {
            size_t ve = v + 1;
            while (ve < line.size() && (line[ve] == ' ' || line[ve] == '\t')) ++ve;
            size_t vend = ve;
            while (vend < line.size() && line[vend] != ' ' && line[vend] != '\t' && line[vend] != '\r') ++vend;
            std::string value = line.substr(ve, vend - ve);
            if (value.rfind("d3d12-", 0) == 0 || value.rfind("vulkan-", 0) == 0) {
              line = line.substr(0, ve) + backend + line.substr(vend);
              std::string rebuilt = text.substr(0, i) + line;
              if (lineEnd != std::string::npos) rebuilt += text.substr(lineEnd);
              text = rebuilt;
              changed = true;
              if (depth == 0) break;
              bestKey = keyStart;
            }
          }
        }
      }
    }
    if (line.find('[') != std::string::npos) ++depth;
    if (line.find(']') != std::string::npos && depth > 0) --depth;
    i = end + 1;
  }
  if (!changed) return false;
  (void)bestKey;
  (void)bestIndent;
  changed = writeFile(iniPath, text);
  return changed;
}

}  // namespace

struct AnrVkSession::Impl {
  fg::Config config;
  uint32_t width = 0, height = 0, motionWidth = 0, motionHeight = 0;
  uint32_t multiMax = 1;

  VkExports ex;
  Parameter params;
  NVSDK_NGX_Handle* feature = nullptr;

  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t queueFamily = 0;
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;

  VkImage colorImg = VK_NULL_HANDLE, realImg = VK_NULL_HANDLE, depthImg = VK_NULL_HANDLE,
          motionImg = VK_NULL_HANDLE;
  VkImageView colorView = VK_NULL_HANDLE, realView = VK_NULL_HANDLE, depthView = VK_NULL_HANDLE,
              motionView = VK_NULL_HANDLE;
  VkDeviceMemory colorMem = VK_NULL_HANDLE, realMem = VK_NULL_HANDLE, depthMem = VK_NULL_HANDLE,
                 motionMem = VK_NULL_HANDLE;
  VkImage outImg[kMaxOutputs] = {};
  VkImageView outView[kMaxOutputs] = {};
  VkDeviceMemory outMem[kMaxOutputs] = {};

  VkBuffer colorUp = VK_NULL_HANDLE, motionUp = VK_NULL_HANDLE, depthUp = VK_NULL_HANDLE,
           disableBuf = VK_NULL_HANDLE, disableRead = VK_NULL_HANDLE, readBuf = VK_NULL_HANDLE;
  VkDeviceMemory colorUpMem = VK_NULL_HANDLE, motionUpMem = VK_NULL_HANDLE, depthUpMem = VK_NULL_HANDLE,
                 disableMem = VK_NULL_HANDLE, disableReadMem = VK_NULL_HANDLE, readMem = VK_NULL_HANDLE;
  void* colorUpPtr = nullptr;
  void* motionUpPtr = nullptr;
  void* depthUpPtr = nullptr;
  void* disableReadPtr = nullptr;
  void* readPtr = nullptr;

  NVSDK_NGX_Resource_VK resBb{}, resMv{}, resDepth{}, resReal{}, resDis{};
  NVSDK_NGX_Resource_VK resOut[kMaxOutputs]{};
  float ident[16];

  std::wstring iniPath;
  std::string iniBackupText;
  bool iniPatched = false;

  bool batchValid = false;
  int64_t batchPair = -1;
  uint64_t batchStream = 0;
  uint32_t batchCount = 0;
  size_t batchStride = 0;
  std::vector<uint8_t> batchBytes;

  uint64_t curStream = 0;
  bool streamSeeded = false;
  int64_t seededPair = -1;
  bool pairSeeded = false;
  uint64_t pushedFrames = 0;
  uint64_t frameId = 0;
  uint64_t pushFrameId = 0;
  bool resetRequested = false;

  std::string lastError;

  bool init(std::string& error);
  bool createInstance(std::string& error);
  bool pickPhysical(std::string& error);
  bool createDevice(std::string& error);
  bool createResources(std::string& error);
  bool createFeature(std::string& error);
  void destroyResources();
  void shutdownProvider();
  bool runBatch(bool reset, bool copyColor, bool copyMotion, uint32_t count, std::string& error);
  bool evaluateOne(uint32_t count, uint32_t index, bool reset, std::string& error);
  void packColor(const PlaneView& cur);
  void packMotion(const PlaneView& mv);
  void fillConstants();
  bool readDisable() const;
  void unpackColor16(const uint8_t* raw, size_t pitch, const PlaneSink& out) const;
};

// ------------------------------------------------------------------------------------------------
// Vulkan bring-up
// ------------------------------------------------------------------------------------------------
bool AnrVkSession::Impl::createInstance(std::string& error) {
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "vapoursynth-vanrvk";
  app.pEngineName = "vapoursynth";
  app.apiVersion = VK_API_VERSION_1_4;
  VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ci.pApplicationInfo = &app;
  VkResult r = vkCreateInstance(&ci, nullptr, &instance);
  if (r != VK_SUCCESS) {
    app.apiVersion = VK_API_VERSION_1_3;
    r = vkCreateInstance(&ci, nullptr, &instance);
  }
  if (r != VK_SUCCESS) {
    app.apiVersion = VK_API_VERSION_1_2;
    r = vkCreateInstance(&ci, nullptr, &instance);
  }
  if (r != VK_SUCCESS) {
    error = "vanrvk: vkCreateInstance failed";
    return false;
  }
  return true;
}

bool AnrVkSession::Impl::pickPhysical(std::string& error) {
  uint32_t n = 0;
  vkEnumeratePhysicalDevices(instance, &n, nullptr);
  std::vector<VkPhysicalDevice> devs(n);
  vkEnumeratePhysicalDevices(instance, &n, devs.data());
  for (VkPhysicalDevice d : devs) {
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(d, &p);
    if (p.vendorID == 0x10DE) {  // NVIDIA
      phys = d;
      break;
    }
    if (phys == VK_NULL_HANDLE) phys = d;
  }
  if (phys == VK_NULL_HANDLE) {
    error = "vanrvk: no Vulkan physical device";
    return false;
  }
  uint32_t families = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(phys, &families, nullptr);
  std::vector<VkQueueFamilyProperties> q(families);
  vkGetPhysicalDeviceQueueFamilyProperties(phys, &families, q.data());
  for (uint32_t i = 0; i < families; ++i) {
    if (q[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
      queueFamily = i;
      break;
    }
  }
  return true;
}

bool AnrVkSession::Impl::createDevice(std::string& error) {
  uint32_t extCount = 0;
  vkEnumerateDeviceExtensionProperties(phys, nullptr, &extCount, nullptr);
  std::vector<VkExtensionProperties> exts(extCount);
  vkEnumerateDeviceExtensionProperties(phys, nullptr, &extCount, exts.data());
  auto has = [&exts](const char* name) {
    for (const auto& e : exts) {
      if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
  };
  std::vector<const char*> wanted = {"VK_KHR_external_memory", "VK_KHR_external_memory_win32",
                                     "VK_KHR_external_semaphore", "VK_KHR_external_semaphore_win32",
                                     "VK_KHR_timeline_semaphore", "VK_KHR_buffer_device_address"};
  std::vector<const char*> extensions;
  for (const char* w : wanted) {
    if (has(w)) extensions.push_back(w);
  }

  VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  f12.timelineSemaphore = VK_TRUE;
  f12.bufferDeviceAddress = VK_TRUE;
  f12.shaderFloat16 = VK_TRUE;
  VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
  f11.storageBuffer16BitAccess = VK_TRUE;
  f11.uniformAndStorageBuffer16BitAccess = VK_TRUE;
  f12.storageBuffer8BitAccess = VK_TRUE;
  f12.pNext = &f11;
  VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
  f13.pNext = &f12;
  f13.synchronization2 = VK_TRUE;
  f13.dynamicRendering = VK_TRUE;
  VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  f2.pNext = &f13;
  vkGetPhysicalDeviceFeatures2(phys, &f2);

  const float prio = 1.0f;
  VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  q.queueFamilyIndex = queueFamily;
  q.queueCount = 1;
  q.pQueuePriorities = &prio;
  VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  di.pNext = &f13;
  di.queueCreateInfoCount = 1;
  di.pQueueCreateInfos = &q;
  di.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
  di.ppEnabledExtensionNames = extensions.data();
  if (vkCreateDevice(phys, &di, nullptr, &device) != VK_SUCCESS) {
    error = "vanrvk: vkCreateDevice failed";
    return false;
  }
  vkGetDeviceQueue(device, queueFamily, 0, &queue);

  VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pi.queueFamilyIndex = queueFamily;
  if (vkCreateCommandPool(device, &pi, nullptr, &pool) != VK_SUCCESS) {
    error = "vanrvk: vkCreateCommandPool failed";
    return false;
  }
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = pool;
  ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ai.commandBufferCount = 1;
  if (vkAllocateCommandBuffers(device, &ai, &cmd) != VK_SUCCESS) {
    error = "vanrvk: vkAllocateCommandBuffers failed";
    return false;
  }
  VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  if (vkCreateFence(device, &fi, nullptr, &fence) != VK_SUCCESS) {
    error = "vanrvk: vkCreateFence failed";
    return false;
  }
  return true;
}

bool AnrVkSession::Impl::createResources(std::string& error) {
  const VkImageUsageFlags inUsage =
      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
      VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  const VkImageUsageFlags outUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  if (!createImage(device, phys, width, height, kColorFormat, inUsage, colorImg, colorMem, error) ||
      !createImage(device, phys, width, height, kColorFormat, inUsage, realImg, realMem, error) ||
      !createImage(device, phys, width, height, kDepthFormat, inUsage, depthImg, depthMem, error) ||
      !createImage(device, phys, motionWidth, motionHeight, kMotionFormat, inUsage, motionImg, motionMem,
                   error)) {
    return false;
  }
  for (uint32_t i = 0; i < kMaxOutputs; ++i) {
    if (!createImage(device, phys, width, height, kColorFormat, outUsage, outImg[i], outMem[i], error))
      return false;
  }
  colorView = createView(device, colorImg, kColorFormat);
  realView = createView(device, realImg, kColorFormat);
  depthView = createView(device, depthImg, kDepthFormat);
  motionView = createView(device, motionImg, kMotionFormat);
  for (uint32_t i = 0; i < kMaxOutputs; ++i) outView[i] = createView(device, outImg[i], kColorFormat);

  const VkDeviceSize colorBytes = static_cast<VkDeviceSize>(width) * height * 8;
  const VkDeviceSize motionBytes = static_cast<VkDeviceSize>(motionWidth) * motionHeight * 4;
  const VkDeviceSize depthBytes = static_cast<VkDeviceSize>(width) * height * 4;
  const VkMemoryPropertyFlags host =
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  if (!createBuffer(device, phys, colorBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                    host, colorUp, colorUpMem, error) ||
      !createBuffer(device, phys, motionBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                    host, motionUp, motionUpMem, error) ||
      !createBuffer(device, phys, depthBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                    host, depthUp, depthUpMem, error) ||
      !createBuffer(device, phys, 4,
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                        VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, disableBuf, disableMem, error) ||
      !createBuffer(device, phys, 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host, disableRead, disableReadMem,
                    error, VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ||
      !createBuffer(device, phys, static_cast<VkDeviceSize>(kMaxOutputs) * colorBytes,
                    VK_BUFFER_USAGE_TRANSFER_DST_BIT, host, readBuf, readMem, error,
                    VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) {
    return false;
  }
  vkMapMemory(device, colorUpMem, 0, colorBytes, 0, &colorUpPtr);
  vkMapMemory(device, motionUpMem, 0, motionBytes, 0, &motionUpPtr);
  vkMapMemory(device, depthUpMem, 0, depthBytes, 0, &depthUpPtr);
  vkMapMemory(device, disableReadMem, 0, 4, 0, &disableReadPtr);
  vkMapMemory(device, readMem, 0, static_cast<VkDeviceSize>(kMaxOutputs) * colorBytes, 0, &readPtr);

  batchStride = static_cast<size_t>(colorBytes);
  batchBytes.assign(batchStride * kMaxOutputs, 0);
  fillConstants();

  vkResetCommandBuffer(cmd, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(cmd, &bi);
  transitionToGeneral(cmd, colorImg);
  transitionToGeneral(cmd, realImg);
  transitionToGeneral(cmd, depthImg);
  transitionToGeneral(cmd, motionImg);
  for (uint32_t i = 0; i < kMaxOutputs; ++i) transitionToGeneral(cmd, outImg[i]);
  memoryBarrier(cmd, VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
  copyBufferToImage(cmd, depthUp, depthImg, width, height);
  copyBufferToImage(cmd, motionUp, motionImg, motionWidth, motionHeight);
  vkCmdFillBuffer(cmd, disableBuf, 0, 4, 0);
  memoryBarrier(cmd, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
  vkEndCommandBuffer(cmd);

  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  if (vkQueueSubmit(queue, 1, &si, fence) != VK_SUCCESS ||
      vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
    error = "vanrvk: initial upload submit failed";
    return false;
  }
  vkResetFences(device, 1, &fence);
  return true;
}

bool AnrVkSession::Impl::createFeature(std::string& error) {
  NVSDK_NGX_Result r = NVSDK_NGX_Result_FAIL_OutOfDate;
  if (ex.initExt2) {
    r = ex.initExt2(kAppId, L"vapoursynth-vdlssg", instance, phys, device, vkGetInstanceProcAddr,
                    vkGetDeviceProcAddr, NVSDK_NGX_Version_API, nullptr);
  } else if (ex.init) {
    r = ex.init(kAppId, L"vapoursynth-vdlssg", instance, phys, device, NVSDK_NGX_Version_API);
  }
  if (failed(r)) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "vanrvk: Init returned 0x%08x", static_cast<unsigned>(r));
    error = buf;
    return false;
  }
  ex.populate(&params);
  unsigned int mm = 0;
  params.Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &mm);
  multiMax = mm ? mm : 1;

  params.Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
  params.Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
  params.Set(NVSDK_NGX_Parameter_Width, static_cast<unsigned int>(width));
  params.Set(NVSDK_NGX_Parameter_Height, static_cast<unsigned int>(height));
  params.Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFormat, static_cast<unsigned int>(kColorFormat));
  params.Set(NVSDK_NGX_DLSSG_Parameter_InternalWidth, static_cast<unsigned int>(width));
  params.Set(NVSDK_NGX_DLSSG_Parameter_InternalHeight, static_cast<unsigned int>(height));
  params.Set(NVSDK_NGX_DLSSG_Parameter_DynamicResolution, 0u);

  vkResetCommandBuffer(cmd, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(cmd, &bi);
  NVSDK_NGX_Result cr;
  if (ex.createFeature1) {
    cr = ex.createFeature1(device, cmd, NVSDK_NGX_Feature_FrameGeneration, &params, &feature);
  } else {
    cr = ex.createFeature(cmd, NVSDK_NGX_Feature_FrameGeneration, &params, &feature);
  }
  vkEndCommandBuffer(cmd);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  if (vkQueueSubmit(queue, 1, &si, fence) != VK_SUCCESS) {
    error = "vanrvk: feature creation submit failed";
    return false;
  }
  vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
  vkResetFences(device, 1, &fence);
  if (failed(cr)) {
    char buf[112];
    std::snprintf(buf, sizeof(buf), "vanrvk: CreateFeature returned 0x%08x", static_cast<unsigned>(cr));
    error = buf;
    return false;
  }
  return true;
}

void AnrVkSession::Impl::destroyResources() {
  if (device) {
    for (uint32_t i = 0; i < kMaxOutputs; ++i) {
      if (outView[i]) vkDestroyImageView(device, outView[i], nullptr);
      if (outImg[i]) vkDestroyImage(device, outImg[i], nullptr);
      if (outMem[i]) vkFreeMemory(device, outMem[i], nullptr);
    }
    if (colorView) vkDestroyImageView(device, colorView, nullptr);
    if (realView) vkDestroyImageView(device, realView, nullptr);
    if (depthView) vkDestroyImageView(device, depthView, nullptr);
    if (motionView) vkDestroyImageView(device, motionView, nullptr);
    if (colorImg) vkDestroyImage(device, colorImg, nullptr);
    if (realImg) vkDestroyImage(device, realImg, nullptr);
    if (depthImg) vkDestroyImage(device, depthImg, nullptr);
    if (motionImg) vkDestroyImage(device, motionImg, nullptr);
    if (colorMem) vkFreeMemory(device, colorMem, nullptr);
    if (realMem) vkFreeMemory(device, realMem, nullptr);
    if (depthMem) vkFreeMemory(device, depthMem, nullptr);
    if (motionMem) vkFreeMemory(device, motionMem, nullptr);
    for (VkBuffer b : {colorUp, motionUp, depthUp, disableBuf, disableRead, readBuf}) {
      if (b) vkDestroyBuffer(device, b, nullptr);
    }
    for (VkDeviceMemory m : {colorUpMem, motionUpMem, depthUpMem, disableMem, disableReadMem, readMem}) {
      if (m) vkFreeMemory(device, m, nullptr);
    }
    colorView = realView = depthView = motionView = VK_NULL_HANDLE;
    colorImg = realImg = depthImg = motionImg = VK_NULL_HANDLE;
    colorMem = realMem = depthMem = motionMem = VK_NULL_HANDLE;
    colorUp = motionUp = depthUp = disableBuf = disableRead = readBuf = VK_NULL_HANDLE;
    colorUpMem = motionUpMem = depthUpMem = disableMem = disableReadMem = readMem = VK_NULL_HANDLE;
  }
}

void AnrVkSession::Impl::shutdownProvider() {
  if (ex.releaseFeature && feature) ex.releaseFeature(feature);
  feature = nullptr;
  if (ex.shutdownDev && device) ex.shutdownDev(device);
}

bool AnrVkSession::Impl::init(std::string& error) {
  if (config.format.space != fg::ColorSpace::Rgb || config.format.bits < 16) {
    error = "vanrvk: only RGB 16-bit input is supported";
    return false;
  }
  width = config.width;
  height = config.height;
  motionWidth = config.motionWidth;
  motionHeight = config.motionHeight;

  if (!loadProvider(config.proxyDir, ex, error)) return false;
  iniPath = config.proxyDir + L"\\nr_fg.ini";

  if (!createInstance(error) || !pickPhysical(error) || !createDevice(error) || !createResources(error))
    return false;

  iniBackupText = readFile(iniPath);
  bool changed = false;
  if (!iniBackupText.empty()) {
    std::string backup = iniBackupText;
    if (patchIniPath(iniPath, "vulkan-packed", backup, changed)) {
      iniPatched = true;
    }
  }
  const bool ok = createFeature(error);
  if (iniPatched) {
    writeFile(iniPath, iniBackupText);
    iniPatched = false;
  }
  if (!ok) return false;
  return true;
}

// ------------------------------------------------------------------------------------------------
// Per-pair work
// ------------------------------------------------------------------------------------------------
void AnrVkSession::Impl::fillConstants() {
  float* depth = static_cast<float*>(depthUpPtr);
  for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i) depth[i] = 0.5f;
  std::memset(motionUpPtr, 0, static_cast<size_t>(motionWidth) * motionHeight * 4);
}

void AnrVkSession::Impl::packColor(const PlaneView& cur) {
  uint8_t* dst = static_cast<uint8_t*>(colorUpPtr);
  parallelRows(height, [&](uint32_t y0, uint32_t y1) {
    const uint16_t one = floatToHalf(1.0f);
    for (uint32_t y = y0; y < y1; ++y) {
      const float* r = reinterpret_cast<const float*>(cur.data[0] + y * cur.stride[0]);
      const float* g = reinterpret_cast<const float*>(cur.data[1] + y * cur.stride[1]);
      const float* b = reinterpret_cast<const float*>(cur.data[2] + y * cur.stride[2]);
      uint16_t* row = reinterpret_cast<uint16_t*>(dst + static_cast<size_t>(y) * width * 8);
      for (uint32_t x = 0; x < width; ++x) {
        row[x * 4 + 0] = floatToHalf(r[x]);
        row[x * 4 + 1] = floatToHalf(g[x]);
        row[x * 4 + 2] = floatToHalf(b[x]);
        row[x * 4 + 3] = one;
      }
    }
  });
}

void AnrVkSession::Impl::packMotion(const PlaneView& mv) {
  uint8_t* dst = static_cast<uint8_t*>(motionUpPtr);
  parallelRows(motionHeight, [&](uint32_t y0, uint32_t y1) {
    for (uint32_t y = y0; y < y1; ++y) {
      const float* u = reinterpret_cast<const float*>(mv.data[0] + y * mv.stride[0]);
      const float* v = reinterpret_cast<const float*>(mv.data[1] + y * mv.stride[1]);
      uint16_t* row = reinterpret_cast<uint16_t*>(dst + static_cast<size_t>(y) * motionWidth * 4);
      for (uint32_t x = 0; x < motionWidth; ++x) {
        row[x * 2 + 0] = floatToHalf(u[x]);
        row[x * 2 + 1] = floatToHalf(v[x]);
      }
    }
  });
}

bool AnrVkSession::Impl::evaluateOne(uint32_t count, uint32_t index, bool reset, std::string& error) {
  auto imageRes = [](VkImageView view, VkImage img, VkFormat fmt, uint32_t w, uint32_t h, bool rw) {
    NVSDK_NGX_Resource_VK r{};
    r.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
    r.ReadWrite = rw;
    r.Resource.ImageViewInfo.ImageView = view;
    r.Resource.ImageViewInfo.Image = img;
    r.Resource.ImageViewInfo.SubresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    r.Resource.ImageViewInfo.Format = fmt;
    r.Resource.ImageViewInfo.Width = w;
    r.Resource.ImageViewInfo.Height = h;
    return r;
  };
  resBb = imageRes(colorView, colorImg, kColorFormat, width, height, false);
  resMv = imageRes(motionView, motionImg, kMotionFormat, motionWidth, motionHeight, false);
  resDepth = imageRes(depthView, depthImg, kDepthFormat, width, height, false);
  resReal = imageRes(realView, realImg, kColorFormat, width, height, true);
  resOut[index - 1] = imageRes(outView[index - 1], outImg[index - 1], kColorFormat, width, height, true);
  resDis = NVSDK_NGX_Resource_VK{};
  resDis.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_BUFFER;
  resDis.ReadWrite = true;
  resDis.Resource.BufferInfo.Buffer = disableBuf;
  resDis.Resource.BufferInfo.SizeInBytes = 4;

  params.Set(NVSDK_NGX_DLSSG_Parameter_Backbuffer, static_cast<void*>(&resBb));
  params.Set(NVSDK_NGX_DLSSG_Parameter_MVecs, static_cast<void*>(&resMv));
  params.Set(NVSDK_NGX_DLSSG_Parameter_Depth, static_cast<void*>(&resDepth));
  params.Set(NVSDK_NGX_DLSSG_Parameter_HUDLess, static_cast<void*>(nullptr));
  params.Set(NVSDK_NGX_DLSSG_Parameter_UI, static_cast<void*>(nullptr));
  params.Set(NVSDK_NGX_DLSSG_Parameter_UIAlpha, static_cast<void*>(nullptr));
  params.Set(NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField, static_cast<void*>(nullptr));
  params.Set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolated, static_cast<void*>(&resOut[index - 1]));
  params.Set(NVSDK_NGX_DLSSG_Parameter_OutputReal, static_cast<void*>(&resReal));
  params.Set(NVSDK_NGX_DLSSG_Parameter_OutputDisableInterpolation, static_cast<void*>(&resDis));

  std::memset(ident, 0, sizeof(ident));
  ident[0] = ident[5] = ident[10] = ident[15] = 1.0f;
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraViewToClip, static_cast<void*>(ident));
  params.Set(NVSDK_NGX_DLSSG_Parameter_ClipToCameraView, static_cast<void*>(ident));
  params.Set(NVSDK_NGX_DLSSG_Parameter_ClipToLensClip, static_cast<void*>(ident));
  params.Set(NVSDK_NGX_DLSSG_Parameter_ClipToPrevClip, static_cast<void*>(ident));
  params.Set(NVSDK_NGX_DLSSG_Parameter_PrevClipToClip, static_cast<void*>(ident));

  params.Set(NVSDK_NGX_DLSSG_Parameter_JitterOffsetX, 0.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_JitterOffsetY, 0.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_MvecScaleX, 1.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_MvecScaleY, 1.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetX, 0.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetY, 0.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraPosX, 0.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraPosY, 0.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraPosZ, 0.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraUpX, 0.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraUpY, 1.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraUpZ, 0.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraRightX, 1.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraRightY, 0.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraRightZ, 0.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraFwdX, 0.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraFwdY, 0.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraFwdZ, 1.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraNear, 0.1f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraFar, 100.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraFOV, 1.04719755f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraAspectRatio,
             static_cast<float>(width) / static_cast<float>(height));

  params.Set(NVSDK_NGX_DLSSG_Parameter_ColorBuffersHDR, 1u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_DepthInverted, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_CameraMotionIncluded, 1u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_OrthoProjection, 1u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_MvecDilated, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_MenuDetectionEnabled, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_NotRenderingGameFrames, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_AutomodeOverrideReset, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_Reset, reset ? 1u : 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_MvecInvalidValue, 65504.0f);
  params.Set(NVSDK_NGX_DLSSG_Parameter_MinRelativeLinearDepthObjectSeparation, 0.0f);

  // D3D12 host passes the generated-frame count straight through as MultiFrameCount
  // (anr_session.cpp:920); index is 1-based. Keep the two backends identical.
  params.Set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, count);
  params.Set(NVSDK_NGX_DLSSG_Parameter_MultiFrameIndex, index);
  params.Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID,
             static_cast<unsigned long long>(pushFrameId));

  const uint32_t w = width, h = height;
  params.Set(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectBaseX, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectBaseY, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectWidth, motionWidth);
  params.Set(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectHeight, motionHeight);
  params.Set(NVSDK_NGX_DLSSG_Parameter_DepthSubrectBaseX, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_DepthSubrectBaseY, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_DepthSubrectWidth, w);
  params.Set(NVSDK_NGX_DLSSG_Parameter_DepthSubrectHeight, h);
  params.Set(NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectBaseX, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectBaseY, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectWidth, w);
  params.Set(NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectHeight, h);
  params.Set(NVSDK_NGX_DLSSG_Parameter_UISubrectBaseX, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_UISubrectBaseY, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_UISubrectWidth, w);
  params.Set(NVSDK_NGX_DLSSG_Parameter_UISubrectHeight, h);
  params.Set(NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectBaseX, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectBaseY, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectWidth, w);
  params.Set(NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectHeight, h);
  params.Set(NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectBaseX, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectBaseY, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectWidth, w);
  params.Set(NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectHeight, h);
  params.Set(NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectBaseX, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectBaseY, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectWidth, w);
  params.Set(NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectHeight, h);
  params.Set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectBaseX, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectBaseY, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectWidth, w);
  params.Set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectHeight, h);
  params.Set(NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectBaseX, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectBaseY, 0u);
  params.Set(NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectWidth, w);
  params.Set(NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectHeight, h);

  const NVSDK_NGX_Result r = ex.evaluateFeature(cmd, feature, &params, nullptr);
  if (failed(r)) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "vanrvk: EvaluateFeature returned 0x%08x", static_cast<unsigned>(r));
    error = buf;
    return false;
  }
  return true;
}

bool AnrVkSession::Impl::runBatch(bool reset, bool copyColor, bool copyMotion, uint32_t count,
                                  std::string& error) {
  if (count == 0) count = 1;
  if (count > kMaxOutputs) {
    error = "vanrvk: multi-frame count exceeds the Vulkan output set";
    return false;
  }
  const auto tRec0 = clock_now::now();
  vkResetCommandBuffer(cmd, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(cmd, &bi);
  if (copyColor) copyBufferToImage(cmd, colorUp, colorImg, width, height);
  if (copyMotion) copyBufferToImage(cmd, motionUp, motionImg, motionWidth, motionHeight);
  vkCmdFillBuffer(cmd, disableBuf, 0, 4, 0);
  memoryBarrier(cmd, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
  for (uint32_t i = 0; i < count; ++i) {
    if (!evaluateOne(count, i + 1, reset && i == 0, error)) {
      vkEndCommandBuffer(cmd);
      return false;
    }
  }
  memoryBarrier(cmd, VK_ACCESS_MEMORY_WRITE_BIT,
                VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_MEMORY_READ_BIT);
  VkBufferCopy bc{};
  bc.size = 4;
  vkCmdCopyBuffer(cmd, disableBuf, disableRead, 1, &bc);
  for (uint32_t i = 0; i < count; ++i) {
    copyImageToBuffer(cmd, outImg[i], readBuf, static_cast<VkDeviceSize>(i) * batchStride, width, height);
  }
  memoryBarrier(cmd, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
  vkEndCommandBuffer(cmd);
  const auto tRec1 = clock_now::now();

  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  if (vkQueueSubmit(queue, 1, &si, fence) != VK_SUCCESS ||
      vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
    error = "vanrvk: batch submit failed";
    return false;
  }
  vkResetFences(device, 1, &fence);
  const auto tGpu1 = clock_now::now();

  // The staging buffer is mapped host-cached memory; unpack directly from it instead
  // of copying to a second CPU buffer. All slots of a pair are consumed before the
  // next batch overwrites the mapping.
  if (config.log) {
    const double rec = std::chrono::duration<double, std::milli>(tRec1 - tRec0).count();
    const double gpu = std::chrono::duration<double, std::milli>(tGpu1 - tRec1).count();
    std::fprintf(stderr, "[vanrvk] count=%u rec=%.2f gpu=%.2f ms\n", count, rec, gpu);
  }
  batchValid = true;
  batchCount = count;
  return true;
}

bool AnrVkSession::Impl::readDisable() const {
  return disableReadPtr && *static_cast<const uint8_t*>(disableReadPtr) != 0;
}

void AnrVkSession::Impl::unpackColor16(const uint8_t* raw, size_t pitch, const PlaneSink& out) const {
  parallelRows(height, [&](uint32_t y0, uint32_t y1) {
    for (uint32_t y = y0; y < y1; ++y) {
      const uint16_t* src = reinterpret_cast<const uint16_t*>(raw + y * pitch);
      float* r = reinterpret_cast<float*>(out.data[0] + static_cast<ptrdiff_t>(y) * out.stride[0]);
      float* g = reinterpret_cast<float*>(out.data[1] + static_cast<ptrdiff_t>(y) * out.stride[1]);
      float* b = reinterpret_cast<float*>(out.data[2] + static_cast<ptrdiff_t>(y) * out.stride[2]);
      for (uint32_t x = 0; x < width; ++x) {
        r[x] = halfToFloat(src[x * 4 + 0]);
        g[x] = halfToFloat(src[x * 4 + 1]);
        b[x] = halfToFloat(src[x * 4 + 2]);
      }
    }
  });
}

// ------------------------------------------------------------------------------------------------
// Public surface
// ------------------------------------------------------------------------------------------------
AnrVkSession::AnrVkSession() : impl_(new Impl()) {}

AnrVkSession::~AnrVkSession() {
  if (impl_) {
    impl_->shutdownProvider();
    impl_->destroyResources();
    if (impl_->device) {
      if (impl_->fence) vkDestroyFence(impl_->device, impl_->fence, nullptr);
      if (impl_->pool) vkDestroyCommandPool(impl_->device, impl_->pool, nullptr);
      vkDestroyDevice(impl_->device, nullptr);
    }
    if (impl_->instance) vkDestroyInstance(impl_->instance, nullptr);
    if (impl_->ex.module) {
      // The pack keeps worker threads and static state; skip FreeLibrary on purpose so the module
      // is not unloaded while a stray thread still touches it. Process exit reclaims it.
    }
  }
}

namespace {
AnrVkSession* g_session = nullptr;
int g_refCount = 0;
}  // namespace

AnrVkSession* AnrVkSession::acquire(const Config& config, std::string& error) {
  if (g_session) {
    ++g_refCount;
    return g_session;
  }
  std::unique_ptr<AnrVkSession> s(new AnrVkSession());
  s->impl_->config = config;
  if (!s->impl_->init(error)) return nullptr;
  g_session = s.release();
  g_refCount = 1;
  return g_session;
}

void AnrVkSession::release(AnrVkSession* session, bool keep) {
  if (!session || session != g_session) return;
  if (--g_refCount > 0) return;
  if (!keep) {
    delete g_session;
  }
  g_session = nullptr;
  g_refCount = 0;
}

uint64_t AnrVkSession::newStream() { return ++impl_->frameId; }

void AnrVkSession::resetHistory() { impl_->resetRequested = true; }

uint32_t AnrVkSession::width() const { return impl_->width; }
uint32_t AnrVkSession::height() const { return impl_->height; }
void* AnrVkSession::device() const { return nullptr; }
void* AnrVkSession::queue() const { return nullptr; }

bool AnrVkSession::generate(const PlaneView& /*prev*/, const PlaneView& cur, const PlaneView* prevMv,
                            const PlaneView* curMv, uint64_t streamId, int64_t pairIndex,
                            uint32_t multiFrameCount, uint32_t multiFrameIndex, const ColorFormat& format,
                            const PlaneSink& out, GenerateResult& result, std::string& error) {
  Impl& d = *impl_;
  const auto t0 = clock_now::now();
  if (format.isYuv() || format.bits < 16) {
    error = "vanrvk: only RGB 16-bit output is supported";
    return false;
  }

  if (!d.streamSeeded || streamId != d.curStream) {
    d.curStream = streamId;
    d.streamSeeded = true;
    d.pairSeeded = false;
    d.batchValid = false;
    d.pushedFrames = 0;
  }
  const bool samePair = d.pairSeeded && pairIndex == d.seededPair;
  const bool newFrame = !samePair;
  const bool resetNow = d.resetRequested || (newFrame && d.pushedFrames == 0);
  const bool hasMotion = prevMv && curMv;

  const auto tPack0 = clock_now::now();
  if (newFrame) {
    d.packColor(cur);
    if (hasMotion) d.packMotion(*curMv);
    d.pushFrameId = d.frameId++;
    ++d.pushedFrames;
    d.seededPair = pairIndex;
    d.pairSeeded = true;
  }
  const auto tPack1 = clock_now::now();

  if (!d.batchValid || d.batchPair != pairIndex || d.batchStream != streamId ||
      d.batchCount != multiFrameCount || newFrame) {
    if (!d.runBatch(resetNow, newFrame, hasMotion, multiFrameCount, error)) {
      d.resetRequested = false;
      return false;
    }
    d.batchPair = pairIndex;
    d.batchStream = streamId;
    d.batchValid = true;
    d.resetRequested = false;
  }

  const auto tBatch1 = clock_now::now();
  const bool suppressed = d.readDisable();
  const bool primed = d.pushedFrames > 2;
  result.suppressed = !primed || (suppressed && multiFrameCount <= 1);
  if (d.config.log) {
    std::fprintf(stderr, "[vanrvk] pair=%lld pack=%.2f batch=%.2f suppressed=%d primed=%d pushed=%llu ms\n",
                 static_cast<long long>(pairIndex), ms(tPack0, tPack1), ms(tPack1, tBatch1),
                 result.suppressed ? 1 : 0, primed ? 1 : 0,
                 static_cast<unsigned long long>(d.pushedFrames));
  }
  if (result.suppressed) {
    result.wallMs = msSince(t0);
    result.valid = true;
    return true;
  }

  uint32_t slot = multiFrameIndex < 1 ? 1 : multiFrameIndex;
  if (slot > d.batchCount) slot = d.batchCount;
  const auto tUnpack0 = clock_now::now();
  const uint8_t* raw = static_cast<const uint8_t*>(d.readPtr) +
                       static_cast<size_t>(slot - 1) * d.batchStride;
  d.unpackColor16(raw, static_cast<size_t>(d.width) * 8, out);
  result.wallMs = msSince(t0);
  result.valid = true;
  if (d.config.log) {
    std::fprintf(stderr, "[vanrvk] pair=%lld unpack=%.2f wall=%.2f ms\n",
                 static_cast<long long>(pairIndex), ms(tUnpack0, clock_now::now()), result.wallMs);
  }
  return true;
}

}  // namespace anrvk
