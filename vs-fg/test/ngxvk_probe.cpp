// ngxvk_probe.cpp - minimal Vulkan-NGX probe for the ANR provider.
//
// Question this answers: can the OptiScaler "custom provider" nvngx_dlssg.dll (the Apex Neural
// Rendering pack) initialise through the NGX *Vulkan* surface on a device we create ourselves,
// with no game / renderdoc / DXGI-mirrored textures around? If Init succeeds we can rewrite the ANR
// generator to run on VS R83 GPU frames and skip the host readback entirely.
//
// It deliberately stops at Init + PopulateParameters: the point is to learn whether the provider
// accepts our VkInstance/VkDevice, not to evaluate a frame yet. See docs/anr-multi-frame-... and
// the plan in docs (P2) for what comes after a pass.
//
// The provider does not export the parameter allocator, so (like anr_session.cpp) the host owns the
// NVSDK_NGX_Parameter object. AnrParameter below is that object: vtable order must match
// nvsdk_ngx_params.h exactly.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>

#include <vulkan/vulkan.h>
#include <vulkan/vulkan_win32.h>

// nvsdk_ngx_vk.h uses VkInstance/VkDevice/PFN_vkGetInstanceProcAddr, so vulkan.h must come first.
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssg.h>
#include <nvsdk_ngx_params.h>
#include <nvsdk_ngx_vk.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#ifndef VK_API_VERSION_1_4
#define VK_API_VERSION_1_4 VK_MAKE_API_VERSION(0, 1, 4, 0)
#endif

namespace {

constexpr unsigned long long kAppId = 102100511;  // same id as the D3D12 ANR session

// ---------------------------------------------------------------------------------------------
// NVSDK_NGX_Parameter (copied from anr_session.cpp; the provider reads its inputs back out of it)
// ---------------------------------------------------------------------------------------------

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
    if (!lookup(n, o, v)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *o = static_cast<ID3D11Resource*>(v.pointer);
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result Get(const char* n, ID3D12Resource** o) const override {
    Value v;
    if (!lookup(n, o, v)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *o = static_cast<ID3D12Resource*>(v.pointer);
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result Get(const char* n, void** o) const override {
    Value v;
    if (!lookup(n, o, v)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *o = v.pointer;
    return NVSDK_NGX_Result_Success;
  }
  void Reset() override { values_.clear(); }

 private:
  void store(const char* n, unsigned long long v) {
    if (!n) return;
    Value& s = values_[n];
    s.type = Value::Type::U64;
    s.bits = v;
    s.number = static_cast<double>(v);
    s.pointer = nullptr;
  }
  void storeReal(const char* n, double v, Value::Type t) {
    if (!n) return;
    Value& s = values_[n];
    s.type = t;
    s.number = v;
    s.pointer = nullptr;
  }
  void storePtr(const char* n, void* p, Value::Type t) {
    if (!n) return;
    Value& s = values_[n];
    s.type = t;
    s.pointer = p;
  }
  bool lookup(const char* n, const void* out, Value& v) const {
    if (!n || !out) return false;
    const auto it = values_.find(n);
    if (it == values_.end() || it->second.type == Value::Type::None) return false;
    v = it->second;
    return true;
  }
  static unsigned long long integral(const Value& v) {
    switch (v.type) {
      case Value::Type::U64: return v.bits;
      case Value::Type::Float:
      case Value::Type::Double: return static_cast<unsigned long long>(v.number < 0.0 ? 0.0 : v.number + 0.5);
      default: return 0;
    }
  }
  static double real(const Value& v) {
    switch (v.type) {
      case Value::Type::U64: return static_cast<double>(v.bits);
      case Value::Type::Float:
      case Value::Type::Double: return v.number;
      default: return 0.0;
    }
  }
  NVSDK_NGX_Result getU64(const char* n, unsigned long long* o) const {
    Value v;
    if (!lookup(n, o, v)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *o = integral(v);
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result getF(const char* n, float* o) const {
    Value v;
    if (!lookup(n, o, v)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *o = static_cast<float>(real(v));
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result getD(const char* n, double* o) const {
    Value v;
    if (!lookup(n, o, v)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *o = real(v);
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result getUI(const char* n, unsigned int* o) const {
    Value v;
    if (!lookup(n, o, v)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *o = static_cast<unsigned int>(integral(v));
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result getI(const char* n, int* o) const {
    Value v;
    if (!lookup(n, o, v)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *o = static_cast<int>(integral(v));
    return NVSDK_NGX_Result_Success;
  }
  std::map<std::string, Value> values_;
};

// ---------------------------------------------------------------------------------------------
// Provider exports (the Vulkan half of the NGX surface)
// ---------------------------------------------------------------------------------------------

using PfnInit = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, VkInstance,
                                              VkPhysicalDevice, VkDevice, NVSDK_NGX_Version);
using PfnInitExt = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, VkInstance,
                                                 VkPhysicalDevice, VkDevice, NVSDK_NGX_Version,
                                                 const NVSDK_NGX_Parameter*);
using PfnInitExt2 = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, VkInstance,
                                                  VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr,
                                                  PFN_vkGetDeviceProcAddr, NVSDK_NGX_Version,
                                                  const NVSDK_NGX_Parameter*);
using PfnPopulate = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
using PfnCreateFeature = NVSDK_NGX_Result(NVSDK_CONV*)(VkCommandBuffer, NVSDK_NGX_Feature,
                                                       const NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using PfnCreateFeature1 = NVSDK_NGX_Result(NVSDK_CONV*)(VkDevice, VkCommandBuffer, NVSDK_NGX_Feature,
                                                        const NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using PfnReleaseFeature = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
using PfnShutdownDev = NVSDK_NGX_Result(NVSDK_CONV*)(VkDevice);
using PfnShutdown = NVSDK_NGX_Result(NVSDK_CONV*)();

struct Exports {
  HMODULE module = nullptr;
  PfnInit init = nullptr;
  PfnInitExt initExt = nullptr;
  PfnInitExt2 initExt2 = nullptr;
  PfnPopulate populate = nullptr;
  PfnCreateFeature createFeature = nullptr;
  PfnCreateFeature1 createFeature1 = nullptr;
  PfnReleaseFeature releaseFeature = nullptr;
  PfnShutdownDev shutdownDev = nullptr;
  PfnShutdown shutdown = nullptr;

  template <typename T>
  static T resolve(HMODULE m, const char* name) {
    return reinterpret_cast<T>(::GetProcAddress(m, name));
  }
};

// ---------------------------------------------------------------------------------------------
// small file helpers: the provider reads nr_fg.ini next to its own DLL; for a Vulkan probe the
// "path" key must name a vulkan backend, so we swap it for the run and put the original back.
// ---------------------------------------------------------------------------------------------

std::string readFile(const std::wstring& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return {};
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool writeFile(const std::wstring& path, const std::string& body) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) return false;
  out.write(body.data(), static_cast<std::streamsize>(body.size()));
  return static_cast<bool>(out);
}

// Replace (or append) "path = <value>" and leave every other line untouched.
std::string withPath(const std::string& ini, const std::string& value) {
  std::string out;
  bool found = false;
  size_t start = 0;
  while (start <= ini.size()) {
    size_t nl = ini.find('\n', start);
    if (nl == std::string::npos) nl = ini.size();
    std::string line = ini.substr(start, nl - start);
    std::string body = line;
    if (!body.empty() && body.back() == '\r') body.pop_back();
    size_t eq = body.find('=');
    if (!found && eq != std::string::npos) {
      std::string key = body.substr(0, eq);
      const size_t b = key.find_first_not_of(" \t");
      const size_t e = key.find_last_not_of(" \t");
      key = b == std::string::npos ? std::string() : key.substr(b, e - b + 1);
      if (_stricmp(key.c_str(), "path") == 0) {
        out += "path = " + value + (line.size() > body.size() ? "\r" : "");
        found = true;
        if (nl < ini.size()) out += "\n";
        start = nl + 1;
        continue;
      }
    }
    out += line;
    if (nl < ini.size()) out += "\n";
    start = nl + 1;
  }
  if (!found) {
    if (!out.empty() && out.back() != '\n') out += "\n";
    out += "path = " + value + "\n";
  }
  return out;
}

// ---------------------------------------------------------------------------------------------
// Vulkan setup: an instance and a device with what the pack plausibly needs. We only enable what
// the physical device reports, so a missing feature degrades gracefully instead of failing here;
// if Init still refuses, the printout says which features were available.
// ---------------------------------------------------------------------------------------------

struct VkCtx {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t family = 0;
  PFN_vkGetInstanceProcAddr gipa = nullptr;
  PFN_vkGetDeviceProcAddr gdpa = nullptr;
  VkPhysicalDeviceVulkan12Features features12{};
};

bool hasInstanceExtension(const char* name) {
  uint32_t n = 0;
  vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
  std::vector<VkExtensionProperties> exts(n);
  vkEnumerateInstanceExtensionProperties(nullptr, &n, exts.data());
  for (const auto& e : exts) {
    if (std::strcmp(e.extensionName, name) == 0) return true;
  }
  return false;
}

bool hasDeviceExtension(VkPhysicalDevice pd, const char* name) {
  uint32_t n = 0;
  vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr);
  std::vector<VkExtensionProperties> exts(n);
  vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, exts.data());
  for (const auto& e : exts) {
    if (std::strcmp(e.extensionName, name) == 0) return true;
  }
  return false;
}

bool createVk(VkCtx& ctx) {
  uint32_t loader = VK_API_VERSION_1_2;
  if (vkEnumerateInstanceVersion(&loader) != VK_SUCCESS) loader = VK_API_VERSION_1_2;
  const uint32_t want = loader >= VK_API_VERSION_1_4   ? VK_API_VERSION_1_4
                        : loader >= VK_API_VERSION_1_3 ? VK_API_VERSION_1_3
                                                       : VK_API_VERSION_1_2;
  std::printf("[probe] loader 0x%08x, requesting 0x%08x\n", loader, want);

  std::vector<const char*> instExt;
  for (const char* e : {VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
                        VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
                        VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME}) {
    if (hasInstanceExtension(e)) instExt.push_back(e);
    else std::printf("[probe] instance extension missing: %s\n", e);
  }

  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.apiVersion = want;
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &app;
  ici.enabledExtensionCount = static_cast<uint32_t>(instExt.size());
  ici.ppEnabledExtensionNames = instExt.data();
  if (vkCreateInstance(&ici, nullptr, &ctx.instance) != VK_SUCCESS) {
    std::printf("[probe] vkCreateInstance failed\n");
    return false;
  }

  uint32_t count = 0;
  vkEnumeratePhysicalDevices(ctx.instance, &count, nullptr);
  std::vector<VkPhysicalDevice> devices(count);
  vkEnumeratePhysicalDevices(ctx.instance, &count, devices.data());
  if (count == 0) {
    std::printf("[probe] no Vulkan physical devices\n");
    return false;
  }
  for (uint32_t i = 0; i < count; ++i) {
    VkPhysicalDeviceProperties p{};
    vkGetPhysicalDeviceProperties(devices[i], &p);
    std::printf("[probe] device %u: %s (api 0x%08x)\n", i, p.deviceName, p.apiVersion);
    const bool nvidia = std::strstr(p.deviceName, "NVIDIA") != nullptr;
    if (ctx.physical == VK_NULL_HANDLE || nvidia) ctx.physical = devices[i];
  }

  uint32_t famCount = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(ctx.physical, &famCount, nullptr);
  std::vector<VkQueueFamilyProperties> fams(famCount);
  vkGetPhysicalDeviceQueueFamilyProperties(ctx.physical, &famCount, fams.data());
  bool haveQueue = false;
  for (uint32_t i = 0; i < famCount && !haveQueue; ++i) {
    if (fams[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
      ctx.family = i;
      haveQueue = true;
    }
  }
  if (!haveQueue) {
    std::printf("[probe] no compute queue family\n");
    return false;
  }

  // Query features, then request exactly what is supported.
  VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
  VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  void* tail = &f12;
  if (want >= VK_API_VERSION_1_3) {
    f12.pNext = &f13;
    tail = &f13;  // keep a pointer to the last link only for the chain head
    tail = nullptr;  // f13 is chained through f12
  }
  f2.pNext = &f12;
  (void)tail;
  vkGetPhysicalDeviceFeatures2(ctx.physical, &f2);
  f2.pNext = &f12;
  ctx.features12 = f12;
  if (want < VK_API_VERSION_1_3) {
    f12.pNext = nullptr;
  }

  std::vector<const char*> devExt;
  for (const char* e : {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
                        VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
                        VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
                        VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME,
                        VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
                        VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME}) {
    // Core in 1.2; still request the KHR name when the device lists it.
    if (hasDeviceExtension(ctx.physical, e)) devExt.push_back(e);
  }

  float priority = 1.0f;
  VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  q.queueFamilyIndex = ctx.family;
  q.queueCount = 1;
  q.pQueuePriorities = &priority;
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.pNext = &f12;
  dci.pEnabledFeatures = &f2.features;
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &q;
  dci.enabledExtensionCount = static_cast<uint32_t>(devExt.size());
  dci.ppEnabledExtensionNames = devExt.data();
  if (vkCreateDevice(ctx.physical, &dci, nullptr, &ctx.device) != VK_SUCCESS) {
    std::printf("[probe] vkCreateDevice failed\n");
    return false;
  }
  vkGetDeviceQueue(ctx.device, ctx.family, 0, &ctx.queue);
  std::printf("[probe] device created (timeline=%d bda=%d f16=%d int8=%d s8=%d)\n",
              f12.timelineSemaphore, f12.bufferDeviceAddress, f12.shaderFloat16,
              f12.shaderInt8, f12.storageBuffer8BitAccess);

  ctx.gipa = vkGetInstanceProcAddr;
  ctx.gdpa = vkGetDeviceProcAddr;
  return true;
}

void destroyVk(VkCtx& ctx) {
  if (ctx.device) vkDestroyDevice(ctx.device, nullptr);
  if (ctx.instance) vkDestroyInstance(ctx.instance, nullptr);
}

}  // namespace

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::setvbuf(stderr, nullptr, _IONBF, 0);
  std::string provider = "..\\bin\\anr\\nvngx_dlssg.dll";
  std::string pathValue;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--path" && i + 1 < argc) pathValue = argv[++i];
    else provider = a;
  }

  VkCtx ctx;
  if (!createVk(ctx)) {
    destroyVk(ctx);
    return 1;
  }

  // The provider resolves kernels/ini relative to its module, so load it with its own directory on
  // the dependency search path.
  const std::wstring wide(provider.begin(), provider.end());
  HMODULE module = ::LoadLibraryExW(wide.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (!module) {
    std::printf("[probe] LoadLibraryExW(%s) failed: %lu\n", provider.c_str(), ::GetLastError());
    destroyVk(ctx);
    return 1;
  }
  std::printf("[probe] provider loaded: %s\n", provider.c_str());

  Exports ex;
  ex.module = module;
  ex.init = Exports::resolve<PfnInit>(module, "NVSDK_NGX_VULKAN_Init");
  ex.initExt = Exports::resolve<PfnInitExt>(module, "NVSDK_NGX_VULKAN_Init_Ext");
  ex.initExt2 = Exports::resolve<PfnInitExt2>(module, "NVSDK_NGX_VULKAN_Init_Ext2");
  ex.populate = Exports::resolve<PfnPopulate>(module, "NVSDK_NGX_VULKAN_PopulateParameters_Impl");
  ex.createFeature = Exports::resolve<PfnCreateFeature>(module, "NVSDK_NGX_VULKAN_CreateFeature");
  ex.createFeature1 = Exports::resolve<PfnCreateFeature1>(module, "NVSDK_NGX_VULKAN_CreateFeature1");
  ex.releaseFeature = Exports::resolve<PfnReleaseFeature>(module, "NVSDK_NGX_VULKAN_ReleaseFeature");
  ex.shutdownDev = Exports::resolve<PfnShutdownDev>(module, "NVSDK_NGX_VULKAN_Shutdown1");
  ex.shutdown = Exports::resolve<PfnShutdown>(module, "NVSDK_NGX_VULKAN_Shutdown");
  std::printf("[probe] exports: Init=%d Init_Ext=%d Init_Ext2=%d Populate=%d Shutdown1=%d\n",
              ex.init != nullptr, ex.initExt != nullptr, ex.initExt2 != nullptr,
              ex.populate != nullptr, ex.shutdownDev != nullptr);
  if (!ex.initExt2 && !ex.initExt && !ex.init) {
    std::printf("[probe] provider exports no Vulkan Init\n");
    ::FreeLibrary(module);
    destroyVk(ctx);
    return 1;
  }

  // nr_fg.ini's "path" must name a vulkan backend for this probe; restore it afterwards.
  std::wstring iniPath;
  std::string iniOriginal;
  {
    std::wstring dir = wide;
    const size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) dir.resize(slash);
    iniPath = dir + L"\\nr_fg.ini";
    iniOriginal = readFile(iniPath);
    if (!pathValue.empty() && !iniOriginal.empty()) {
      writeFile(iniPath, withPath(iniOriginal, pathValue));
      std::printf("[probe] nr_fg.ini path -> %s\n", pathValue.c_str());
    } else if (!iniOriginal.empty()) {
      std::printf("[probe] nr_fg.ini left as-is (pass --path vulkan-packed to switch)\n");
    }
  }

  Parameter params;
  wchar_t temp[MAX_PATH] = {};
  ::GetTempPathW(MAX_PATH, temp);
  NVSDK_NGX_Result r = NVSDK_NGX_Result_FAIL_NotInitialized;
  if (ex.initExt2) {
    std::printf("[probe] calling NVSDK_NGX_VULKAN_Init_Ext2\n");
    r = ex.initExt2(kAppId, temp, ctx.instance, ctx.physical, ctx.device, ctx.gipa, ctx.gdpa,
                    NVSDK_NGX_Version_API, &params);
  } else if (ex.initExt) {
    std::printf("[probe] calling NVSDK_NGX_VULKAN_Init_Ext\n");
    r = ex.initExt(kAppId, temp, ctx.instance, ctx.physical, ctx.device, NVSDK_NGX_Version_API, &params);
  } else {
    std::printf("[probe] calling NVSDK_NGX_VULKAN_Init\n");
    r = ex.init(kAppId, temp, ctx.instance, ctx.physical, ctx.device, NVSDK_NGX_Version_API);
  }
  std::printf("[probe] Init result = 0x%08x (%s)\n", static_cast<unsigned>(r),
              NVSDK_NGX_FAILED(r) ? "FAILED" : "SUCCESS");

  int maxInterp = -1;
  if (!NVSDK_NGX_FAILED(r) && ex.populate) {
    const NVSDK_NGX_Result p = ex.populate(&params);
    std::printf("[probe] PopulateParameters = 0x%08x\n", static_cast<unsigned>(p));
    if (!NVSDK_NGX_FAILED(p)) {
      if (params.Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &maxInterp) ==
          NVSDK_NGX_Result_Success) {
        std::printf("[probe] MultiFrameCountMax = %d\n", maxInterp);
      } else {
        std::printf("[probe] MultiFrameCountMax not reported\n");
      }
    }
  }

  // The step that actually exercises the pack's Vulkan backend: create the frame-generation
  // feature on a command buffer of ours. A pass here is the real green light for the P2 rewrite
  // (until now the D3D12 build only ever saw the D3D12 surface).
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  NVSDK_NGX_Handle* handle = nullptr;
  if (!NVSDK_NGX_FAILED(r) && ex.createFeature) {
    params.Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    params.Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
    params.Set(NVSDK_NGX_Parameter_Width, 1920u);
    params.Set(NVSDK_NGX_Parameter_Height, 1080u);
    unsigned bbFormat = 97u;  // VK_FORMAT_R16G16B16A16_SFLOAT (the Vulkan half wants a VkFormat)
    if (const char* e = std::getenv("PROBE_BB")) bbFormat = static_cast<unsigned>(std::atoi(e));
    params.Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFormat, bbFormat);
    params.Set(NVSDK_NGX_DLSSG_Parameter_InternalWidth, 1920u);
    params.Set(NVSDK_NGX_DLSSG_Parameter_InternalHeight, 1080u);
    params.Set(NVSDK_NGX_DLSSG_Parameter_DynamicResolution, 0u);

    {
      unsigned long long bb = 0, w = 0, h = 0;
      params.Get(NVSDK_NGX_DLSSG_Parameter_BackbufferFormat, &bb);
      params.Get(NVSDK_NGX_Parameter_Width, &w);
      params.Get(NVSDK_NGX_Parameter_Height, &h);
      std::printf("[probe] params readback: backbufferFormat=%llu width=%llu height=%llu\n",
                  bb, w, h);
    }

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = ctx.family;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    bool recorded = vkCreateCommandPool(ctx.device, &pci, nullptr, &pool) == VK_SUCCESS;
    if (recorded) {
      VkCommandBufferAllocateInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      cbi.commandPool = pool;
      cbi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      cbi.commandBufferCount = 1;
      recorded = vkAllocateCommandBuffers(ctx.device, &cbi, &cmd) == VK_SUCCESS;
    }
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (recorded) recorded = vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS;

    NVSDK_NGX_Result cr = NVSDK_NGX_Result_FAIL_NotInitialized;
    if (recorded) {
      std::printf("[probe] calling NVSDK_NGX_VULKAN_CreateFeature (1920x1080, VkFormat %u)\n",
                  bbFormat);
      if (ex.createFeature1) {
        cr = ex.createFeature1(ctx.device, cmd, NVSDK_NGX_Feature_FrameGeneration, &params, &handle);
        std::printf("[probe] CreateFeature1 record result = 0x%08x\n", static_cast<unsigned>(cr));
      } else {
        cr = ex.createFeature(cmd, NVSDK_NGX_Feature_FrameGeneration, &params, &handle);
        std::printf("[probe] CreateFeature record result = 0x%08x\n", static_cast<unsigned>(cr));
      }
      if (!NVSDK_NGX_FAILED(cr)) {
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        const VkResult sub = vkQueueSubmit(ctx.queue, 1, &si, nullptr);
        const VkResult idle = sub == VK_SUCCESS ? vkQueueWaitIdle(ctx.queue) : sub;
        std::printf("[probe] CreateFeature submit=%d idle=%d\n", static_cast<int>(sub),
                    static_cast<int>(idle));
        if (handle != nullptr) std::printf("[probe] feature handle = %p\n", static_cast<void*>(handle));
      }
    } else {
      std::printf("[probe] could not set up a command buffer for CreateFeature\n");
    }
    r = cr;  // the exit code reports CreateFeature too, not only Init
  } else if (!NVSDK_NGX_FAILED(r)) {
    std::printf("[probe] provider exports no Vulkan CreateFeature\n");
  }

  // Tidy up only once the device is idle; the pack keeps references to the command buffer that
  // created the feature, so a pool destroyed under it is a hard crash.
  if (!NVSDK_NGX_FAILED(r)) {
    std::printf("[probe] cleanup: device idle\n");
    vkDeviceWaitIdle(ctx.device);
    if (handle != nullptr && ex.releaseFeature && std::getenv("PROBE_NOREL") == nullptr) {
      std::printf("[probe] cleanup: release feature\n");
      ex.releaseFeature(handle);
    }
    if (std::getenv("PROBE_NOSHUT") == nullptr) {
      std::printf("[probe] cleanup: provider shutdown\n");
      if (ex.shutdownDev) ex.shutdownDev(ctx.device);
      else if (ex.shutdown) ex.shutdown();
    }
    std::printf("[probe] cleanup: device idle again\n");
    vkDeviceWaitIdle(ctx.device);
  }
  if (std::getenv("PROBE_NOKILL") == nullptr) {
    std::printf("[probe] cleanup: destroy pool\n");
    if (pool) vkDestroyCommandPool(ctx.device, pool, nullptr);
    std::printf("[probe] cleanup: free library\n");
    ::FreeLibrary(module);
    std::printf("[probe] cleanup: destroy device\n");
    destroyVk(ctx);
  }

  std::printf("[probe] cleanup: restore ini\n");
  if (!iniOriginal.empty()) writeFile(iniPath, iniOriginal);  // restore the D3D12 path value
  std::printf("[probe] done\n");
  return NVSDK_NGX_FAILED(r) ? 2 : 0;
}
