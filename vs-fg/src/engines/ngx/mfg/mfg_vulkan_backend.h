#pragma once
// Vulkan NGX channel for the MFG-Unlocker style provider (vdlssg).
//
// Mirrors the D3D12 channel of ngx_provider_mfg.cpp, but talks to the NVSDK_NGX_VULKAN_* exports of
// the driver runtime (_nvngx.dll) or of the patched feature provider (nvngx_dlssg.dll). The module
// loading, Ampere gate, IAT redirection and device/LUID checks stay in ngx_provider_mfg.cpp, shared with the D3D12 path; this header only
// does Init / capabilities / create / evaluate / shutdown on the Vulkan API.

#include <Windows.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "engines/ngx/mfg/host_ngx_parameter.h"
#include "engines/ngx/ngx_provider.h"
#include "engines/ngx/ngx_provider_mfg_internal.h"

namespace vdlssg {

// Reads the adapter LUID from the Vulkan physical device (VkPhysicalDeviceIDProperties). The
// adapter selection and the Ampere gate are keyed on this LUID, same as the D3D12 channel.
inline bool QueryVulkanAdapterLuid(const NgxVulkanDevice& vk, LUID& luid, std::string& error) {
  if (!vk.gipa || !vk.instance || !vk.physicalDevice) {
    error = "vdlssg: provider mfg: the Vulkan channel needs the session's instance, physical device "
            "and vkGetInstanceProcAddr";
    return false;
  }
  const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
      vk.gipa(vk.instance, "vkGetPhysicalDeviceProperties2"));
  if (!query) {
    error = "vdlssg: vulkan channel: vkGetPhysicalDeviceProperties2 is unavailable";
    return false;
  }
  VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
  VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
  props.pNext = &id;
  query(vk.physicalDevice, &props);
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

class MfgVulkanBackend {
 public:
  // Function pointer types for the Vulkan exports. Signatures follow nvsdk_ngx_vk.h; the last
  // Init argument is typed `const void*` so the runtime can be handed a NVSDK_NGX_FeatureCommonInfo
  // (the driver runtime misreads its parameters as the common info, same quirk as D3D12 Init_Ext).
  using PfnInitExt2 = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, VkInstance,
                                                   VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr,
                                                   PFN_vkGetDeviceProcAddr, NVSDK_NGX_Version, const void*);
  using PfnInitExt = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, VkInstance,
                                                  VkPhysicalDevice, VkDevice, NVSDK_NGX_Version, const void*);
  using PfnPopulate = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
  using PfnAllocateParameters = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
  using PfnGetCapabilityParameters = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
  using PfnDestroyParameters = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
  using PfnCreateFeature = NVSDK_NGX_Result(NVSDK_CONV*)(VkCommandBuffer, NVSDK_NGX_Feature,
                                                        const NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
  using PfnCreateFeature1 = NVSDK_NGX_Result(NVSDK_CONV*)(VkDevice, VkCommandBuffer, NVSDK_NGX_Feature,
                                                         const NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
  using PfnEvaluateFeature = NVSDK_NGX_Result(NVSDK_CONV*)(VkCommandBuffer, const NVSDK_NGX_Handle*,
                                                          const NVSDK_NGX_Parameter*,
                                                          PFN_NVSDK_NGX_ProgressCallback);
  using PfnReleaseFeature = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
  using PfnShutdown = NVSDK_NGX_Result(NVSDK_CONV*)(VkDevice);

  struct Exports {
    PfnInitExt2 initExt2 = nullptr;
    PfnInitExt initExt = nullptr;
    PfnPopulate populate = nullptr;
    PfnAllocateParameters allocateParameters = nullptr;
    PfnGetCapabilityParameters getCapabilities = nullptr;
    PfnDestroyParameters destroyParameters = nullptr;
    PfnCreateFeature createFeature = nullptr;
    PfnCreateFeature1 createFeature1 = nullptr;
    PfnEvaluateFeature evaluateFeature = nullptr;
    PfnReleaseFeature releaseFeature = nullptr;
    PfnShutdown shutdown1 = nullptr;

    // Provider exports: Init_Ext2 + CreateFeature(1) + EvaluateFeature + ReleaseFeature + Shutdown1.
    bool resolveProvider(HMODULE module);
    // Runtime exports: same core set plus optional parameter management; requires Init_Ext2.
    bool resolveRuntime(HMODULE module);
  };

  // providerDir/proxyDir feed the FeatureCommonInfo path list exactly like the D3D12 channel;
  // versionText is only used for the activation log line.
  bool activate(const NgxProviderConfig& config, HMODULE providerModule, HMODULE runtimeModule,
                const wchar_t* providerPath, const wchar_t* versionText, const LUID& adapterLuid,
                bool countLimitExtended, bool logEnabled, std::string& error);
  void deactivate();
  bool active() const { return active_; }
  uint32_t multiFrameCountMax() const { return multiFrameCountMax_; }
  NVSDK_NGX_Parameter* capabilities() {
    return runtimeCapabilities_ ? runtimeCapabilities_ : &capabilities_;
  }

  bool createFeature(VkCommandBuffer cmd, uint32_t width, uint32_t height, VkFormat backbufferFormat,
                     NgxDlssgFeature& out, std::string& error);
  void releaseFeature(NgxDlssgFeature& feature);
  NVSDK_NGX_Result evaluate(VkCommandBuffer cmd, NgxDlssgFeature& feature,
                            NVSDK_NGX_VK_DLSSG_Eval_Params& eval,
                            NVSDK_NGX_DLSSG_Opt_Eval_Params& opt);

 private:
  static NVSDK_NGX_Result GuardedInitExt2(PfnInitExt2 fn, unsigned long long projectId,
                                          const wchar_t* temp, VkInstance instance,
                                          VkPhysicalDevice physical, VkDevice device,
                                          PFN_vkGetInstanceProcAddr gipa,
                                          PFN_vkGetDeviceProcAddr gdpa, const void* last,
                                          unsigned* exceptionCode);
  static NVSDK_NGX_Result GuardedInitExt(PfnInitExt fn, unsigned long long projectId,
                                         const wchar_t* temp, VkInstance instance,
                                         VkPhysicalDevice physical, VkDevice device, const void* last,
                                         unsigned* exceptionCode);
  void fillResources(NVSDK_NGX_Parameter* params, NVSDK_NGX_VK_DLSSG_Eval_Params& eval);

  NgxVulkanDevice vk_{};
  HMODULE providerModule_ = nullptr;
  HMODULE runtimeModule_ = nullptr;
  Exports provider_;
  Exports runtime_;
  bool usingRuntime_ = false;
  bool active_ = false;
  bool initialized_ = false;
  bool logEnabled_ = false;
  uint32_t multiFrameCountMax_ = 1;
  HostNgxParameter capabilities_;
  NVSDK_NGX_Parameter* runtimeCapabilities_ = nullptr;
  NVSDK_NGX_Parameter* createParams_ = nullptr;
  NgxDlssgFeature feature_{};
};

inline bool MfgVulkanBackend::Exports::resolveProvider(HMODULE module) {
  if (!module) return false;
  auto get = [module](const char* name) -> FARPROC { return GetProcAddress(module, name); };
  initExt2 = reinterpret_cast<PfnInitExt2>(get("NVSDK_NGX_VULKAN_Init_Ext2"));
  initExt = reinterpret_cast<PfnInitExt>(get("NVSDK_NGX_VULKAN_Init_Ext"));
  populate = reinterpret_cast<PfnPopulate>(get("NVSDK_NGX_VULKAN_PopulateParameters_Impl"));
  if (!populate) {
    populate = reinterpret_cast<PfnPopulate>(get("NVSDK_NGX_VULKAN_PopulateDeviceParameters_Impl"));
  }
  allocateParameters = reinterpret_cast<PfnAllocateParameters>(get("NVSDK_NGX_VULKAN_AllocateParameters"));
  destroyParameters = reinterpret_cast<PfnDestroyParameters>(get("NVSDK_NGX_VULKAN_DestroyParameters"));
  getCapabilities =
      reinterpret_cast<PfnGetCapabilityParameters>(get("NVSDK_NGX_VULKAN_GetCapabilityParameters"));
  createFeature = reinterpret_cast<PfnCreateFeature>(get("NVSDK_NGX_VULKAN_CreateFeature"));
  createFeature1 = reinterpret_cast<PfnCreateFeature1>(get("NVSDK_NGX_VULKAN_CreateFeature1"));
  evaluateFeature = reinterpret_cast<PfnEvaluateFeature>(get("NVSDK_NGX_VULKAN_EvaluateFeature"));
  releaseFeature = reinterpret_cast<PfnReleaseFeature>(get("NVSDK_NGX_VULKAN_ReleaseFeature"));
  shutdown1 = reinterpret_cast<PfnShutdown>(get("NVSDK_NGX_VULKAN_Shutdown1"));
  if (!shutdown1) shutdown1 = reinterpret_cast<PfnShutdown>(get("NVSDK_NGX_VULKAN_Shutdown"));
  const bool hasInit = initExt2 || initExt;
  const bool hasCreate = createFeature1 || createFeature;
  return hasInit && hasCreate && evaluateFeature && releaseFeature && shutdown1;
}

inline bool MfgVulkanBackend::Exports::resolveRuntime(HMODULE module) {
  if (!module) return false;
  auto get = [module](const char* name) -> FARPROC { return GetProcAddress(module, name); };
  initExt2 = reinterpret_cast<PfnInitExt2>(get("NVSDK_NGX_VULKAN_Init_Ext2"));
  initExt = reinterpret_cast<PfnInitExt>(get("NVSDK_NGX_VULKAN_Init_Ext"));
  allocateParameters = reinterpret_cast<PfnAllocateParameters>(get("NVSDK_NGX_VULKAN_AllocateParameters"));
  getCapabilities =
      reinterpret_cast<PfnGetCapabilityParameters>(get("NVSDK_NGX_VULKAN_GetCapabilityParameters"));
  destroyParameters = reinterpret_cast<PfnDestroyParameters>(get("NVSDK_NGX_VULKAN_DestroyParameters"));
  createFeature = reinterpret_cast<PfnCreateFeature>(get("NVSDK_NGX_VULKAN_CreateFeature"));
  createFeature1 = reinterpret_cast<PfnCreateFeature1>(get("NVSDK_NGX_VULKAN_CreateFeature1"));
  evaluateFeature = reinterpret_cast<PfnEvaluateFeature>(get("NVSDK_NGX_VULKAN_EvaluateFeature"));
  releaseFeature = reinterpret_cast<PfnReleaseFeature>(get("NVSDK_NGX_VULKAN_ReleaseFeature"));
  shutdown1 = reinterpret_cast<PfnShutdown>(get("NVSDK_NGX_VULKAN_Shutdown1"));
  if (!shutdown1) shutdown1 = reinterpret_cast<PfnShutdown>(get("NVSDK_NGX_VULKAN_Shutdown"));
  const bool hasCreate = createFeature1 || createFeature;
  return initExt2 && hasCreate && evaluateFeature && releaseFeature && shutdown1;
}

inline NVSDK_NGX_Result MfgVulkanBackend::GuardedInitExt2(
    PfnInitExt2 fn, unsigned long long projectId, const wchar_t* temp, VkInstance instance,
    VkPhysicalDevice physical, VkDevice device, PFN_vkGetInstanceProcAddr gipa,
    PFN_vkGetDeviceProcAddr gdpa, const void* last, unsigned* exceptionCode) {
  *exceptionCode = 0;
  NVSDK_NGX_Result result = NVSDK_NGX_Result_FAIL_OutOfDate;
  __try {
    result = fn(projectId, temp, instance, physical, device, gipa, gdpa, NVSDK_NGX_Version_API, last);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    *exceptionCode = static_cast<unsigned>(GetExceptionCode());
  }
  return result;
}

inline NVSDK_NGX_Result MfgVulkanBackend::GuardedInitExt(
    PfnInitExt fn, unsigned long long projectId, const wchar_t* temp, VkInstance instance,
    VkPhysicalDevice physical, VkDevice device, const void* last, unsigned* exceptionCode) {
  *exceptionCode = 0;
  NVSDK_NGX_Result result = NVSDK_NGX_Result_FAIL_OutOfDate;
  __try {
    result = fn(projectId, temp, instance, physical, device, NVSDK_NGX_Version_API, last);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    *exceptionCode = static_cast<unsigned>(GetExceptionCode());
  }
  return result;
}

inline bool MfgVulkanBackend::activate(const NgxProviderConfig& config, HMODULE providerModule,
                                       HMODULE runtimeModule, const wchar_t* providerPath,
                                       const wchar_t* versionText, const LUID& adapterLuid,
                                       bool countLimitExtended, bool logEnabled, std::string& error) {
  active_ = false;
  logEnabled_ = logEnabled;
  vk_ = config.vulkan;
  providerModule_ = providerModule;
  runtimeModule_ = runtimeModule;
  if (!vk_.instance || !vk_.physicalDevice || !vk_.device || !vk_.gipa || !vk_.gdpa) {
    error = "vdlssg: provider mfg: the Vulkan channel needs the session's Vulkan instance, device "
            "and entry points";
    return false;
  }
  if (!provider_.resolveProvider(providerModule)) {
    error = "vdlssg: provider mfg: the provider does not export the Vulkan NGX entry points "
            "(Init_Ext2, CreateFeature(1), EvaluateFeature, ReleaseFeature, Shutdown1)";
    return false;
  }
  // The reference Vulkan provider path (VulkanDirectProvider in dlss5_provider.cpp) calls the
  // provider's own Vulkan exports directly while the driver runtime module is scoped on the thread
  // (MfgRuntimeScope). The runtime's own Vulkan CreateFeature1 returned FAIL_PlatformError
  // (0xBAD00002) for a patched provider, so the provider is the call path here too.
  usingRuntime_ = runtimeModule != nullptr;
  wchar_t tempPath[MAX_PATH] = {};
  const DWORD tempLen = GetTempPathW(MAX_PATH, tempPath);
  const std::wstring temp = tempLen ? std::wstring(tempPath, tempLen) : std::wstring(L".");
  // Same path list as D3D12: the runtime looks for the feature provider DLL there.
  std::wstring providerDir;
  if (providerPath) {
    const std::wstring full(providerPath);
    const size_t slash = full.find_last_of(L"\\/");
    if (slash != std::wstring::npos) providerDir = full.substr(0, slash);
  }
  std::vector<std::wstring> searchDirs;
  if (!providerDir.empty()) searchDirs.push_back(providerDir);
  if (!config.proxyDir.empty() && config.proxyDir != providerDir) searchDirs.push_back(config.proxyDir);
  std::vector<const wchar_t*> pathPtrs;
  for (const auto& d : searchDirs) pathPtrs.push_back(d.c_str());
  static const wchar_t kInternalData[] = L"";
  NVSDK_NGX_FeatureCommonInfo common{};
  common.PathListInfo.Path = pathPtrs.empty() ? nullptr : pathPtrs.data();
  common.PathListInfo.Length = unsigned(pathPtrs.size());
  common.InternalData = reinterpret_cast<NVSDK_NGX_FeatureCommonInfo_Internal*>(
      const_cast<wchar_t*>(kInternalData));

  const unsigned long long projectId = 0x24480451ull;  // same project id as the D3D12 channel
  unsigned exceptionCode = 0;
  NVSDK_NGX_Result r = NVSDK_NGX_Result_FAIL_OutOfDate;
  {
    const MfgRuntimeScope runtimeScope(runtimeModule);
    // The provider's Vulkan Init_Ext2 takes a NVSDK_NGX_Parameter* (the reference passes the
    // runtime's parameter object or null), not the D3D12 FeatureCommonInfo blob.
    if (provider_.initExt2) {
      r = GuardedInitExt2(provider_.initExt2, projectId, temp.c_str(), vk_.instance,
                          vk_.physicalDevice, vk_.device, vk_.gipa, vk_.gdpa, nullptr,
                          &exceptionCode);
    } else {
      r = GuardedInitExt(provider_.initExt, projectId, temp.c_str(), vk_.instance,
                         vk_.physicalDevice, vk_.device, nullptr, &exceptionCode);
    }
  }
  if (exceptionCode) {
    error = "vdlssg: provider mfg: NVSDK_NGX_VULKAN_Init_Ext2 faulted inside the NGX provider";
    return false;
  }
  if (NVSDK_NGX_FAILED(r)) {
    error = "vdlssg: provider mfg: NVSDK_NGX_VULKAN_Init_Ext2 " + describeResult("Init_Ext2", r);
    return false;
  }
  initialized_ = true;

  // Capability parameters come from the provider's own Vulkan parameter object (AllocateParameters
  // + PopulateParameters_Impl), same shape as the D3D12 provider path.
  NVSDK_NGX_Parameter* cap = &capabilities_;
  if (provider_.allocateParameters) {
    NVSDK_NGX_Parameter* allocated = nullptr;
    {
      const MfgRuntimeScope runtimeScope(runtimeModule);
      r = provider_.allocateParameters(&allocated);
    }
    if (NVSDK_NGX_FAILED(r) || !allocated) {
      error = "vdlssg: provider mfg: NVSDK_NGX_VULKAN_AllocateParameters " +
              describeResult("AllocateParameters", r);
      return false;
    }
    runtimeCapabilities_ = allocated;
    cap = allocated;
  }
  if (provider_.populate) {
    const MfgRuntimeScope runtimeScope(runtimeModule);
    r = provider_.populate(cap);
    if (NVSDK_NGX_FAILED(r)) {
      error = "vdlssg: provider mfg: NVSDK_NGX_VULKAN_PopulateParameters_Impl " +
              describeResult("PopulateParameters_Impl", r);
      return false;
    }
  } else if (cap == &capabilities_) {
    error = "vdlssg: provider mfg: the provider does not export "
            "NVSDK_NGX_VULKAN_PopulateParameters_Impl";
    return false;
  }
  // Capability bootstrap: same 6x unlock as the D3D12 channel.
  if (countLimitExtended) {
    constexpr uint32_t kExtendedMaxGenerated = 5;
    cap->Set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, kExtendedMaxGenerated);
    cap->Set(NVSDK_NGX_Parameter_FrameGeneration_Available, 1u);
  }
  int maxInterp = 1;
  if (!NVSDK_NGX_FAILED(cap->Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &maxInterp)) &&
      maxInterp > 0) {
    multiFrameCountMax_ = uint32_t(maxInterp);
  } else {
    multiFrameCountMax_ = 1;
  }
  if (countLimitExtended && multiFrameCountMax_ < 5 && logEnabled_) {
    logMfg("vulkan: capability bootstrap did not stick (max=%u)", unsigned(multiFrameCountMax_));
  }
  active_ = true;
  if (logEnabled_) {
    logMfg("activated vulkan %ls (version %s, LUID 0x%016llX, multiFrameCountMax=%u, runtime=%d)",
           providerPath ? providerPath : L"", versionText ? versionText : L"",
           static_cast<unsigned long long>(adapterLuid.LowPart) |
               (static_cast<unsigned long long>(adapterLuid.HighPart) << 32),
           unsigned(multiFrameCountMax_), int(usingRuntime_));
  }
  return true;
}

inline void MfgVulkanBackend::deactivate() {
  if (feature_.handle) {
    NgxDlssgFeature tmp = feature_;
    releaseFeature(tmp);
  }
  if (createParams_ && provider_.destroyParameters) {
    provider_.destroyParameters(createParams_);
  }
  createParams_ = nullptr;
  if (runtimeCapabilities_ && provider_.destroyParameters) {
    provider_.destroyParameters(runtimeCapabilities_);
  }
  runtimeCapabilities_ = nullptr;
  if (initialized_) {
    const MfgRuntimeScope runtimeScope(usingRuntime_ ? runtimeModule_ : nullptr);
    if (provider_.shutdown1) provider_.shutdown1(vk_.device);
    initialized_ = false;
  }
  usingRuntime_ = false;
  active_ = false;
}

inline bool MfgVulkanBackend::createFeature(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                                            VkFormat backbufferFormat, NgxDlssgFeature& out,
                                            std::string& error) {
  out = NgxDlssgFeature{};
  if (!active_) {
    error = "vdlssg: provider mfg: activate() must run before createFeature()";
    return false;
  }
  if (feature_.handle) {
    error = "vdlssg: provider mfg: one feature per provider is supported";
    return false;
  }
  std::unique_ptr<HostNgxParameter> host(new HostNgxParameter());
  struct KeyUI {
    const char* key;
    unsigned value;
  };
  // The helper NGX_VK_CREATE_DLSSG sets exactly these four keys (plus the node masks); the
  // BackbufferFormat key still carries a DXGI_FORMAT value (NativeBackbufferFormat) on Vulkan.
  unsigned nativeFormat = 10u;  // DXGI_FORMAT_R16G16B16A16_FLOAT
  switch (backbufferFormat) {
    case VK_FORMAT_R16G16B16A16_SFLOAT: nativeFormat = 10u; break;
    case VK_FORMAT_R8G8B8A8_UNORM: nativeFormat = 28u; break;
    case VK_FORMAT_R8G8B8A8_SRGB: nativeFormat = 29u; break;
    case VK_FORMAT_B8G8R8A8_UNORM: nativeFormat = 87u; break;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: nativeFormat = 24u; break;
    default: break;
  }
  const KeyUI keys[] = {
      {NVSDK_NGX_Parameter_CreationNodeMask, 1u},
      {NVSDK_NGX_Parameter_VisibilityNodeMask, 1u},
      {NVSDK_NGX_Parameter_Width, width},
      {NVSDK_NGX_Parameter_Height, height},
      {NVSDK_NGX_DLSSG_Parameter_BackbufferFormat, nativeFormat},
  };
  for (const KeyUI& k : keys) host->Set(k.key, k.value);
  NVSDK_NGX_Parameter* useParams = host.get();
  NVSDK_NGX_Parameter* runtimeParams = nullptr;
  if (provider_.allocateParameters) {
    NVSDK_NGX_Result ar = NVSDK_NGX_Result_FAIL_OutOfDate;
    {
      const MfgRuntimeScope runtimeScope(usingRuntime_ ? runtimeModule_ : nullptr);
      ar = provider_.allocateParameters(&runtimeParams);
    }
    if (!NVSDK_NGX_FAILED(ar) && runtimeParams) {
      for (const KeyUI& k : keys) runtimeParams->Set(k.key, k.value);
      useParams = runtimeParams;
    } else {
      runtimeParams = nullptr;
    }
  }
  NVSDK_NGX_Handle* handle = nullptr;
  NVSDK_NGX_Result r = NVSDK_NGX_Result_FAIL_OutOfDate;
  {
    const MfgRuntimeScope runtimeScope(usingRuntime_ ? runtimeModule_ : nullptr);
    if (provider_.createFeature1) {
      r = provider_.createFeature1(vk_.device, cmd, NVSDK_NGX_Feature_FrameGeneration, useParams,
                                   &handle);
    } else {
      r = provider_.createFeature(cmd, NVSDK_NGX_Feature_FrameGeneration, useParams, &handle);
    }
  }
  if (NVSDK_NGX_FAILED(r) || !handle) {
    if (runtimeParams && provider_.destroyParameters) provider_.destroyParameters(runtimeParams);
    error = "vdlssg: provider mfg: Vulkan CreateFeature " + describeResult("CreateFeature", r);
    return false;
  }
  if (runtimeParams) {
    if (createParams_ && provider_.destroyParameters) provider_.destroyParameters(createParams_);
    createParams_ = runtimeParams;
  }
  feature_.handle = handle;
  feature_.params = host.release();
  out = feature_;
  return true;
}

inline void MfgVulkanBackend::releaseFeature(NgxDlssgFeature& feature) {
  if (feature.handle && provider_.releaseFeature) {
    const MfgRuntimeScope runtimeScope(usingRuntime_ ? runtimeModule_ : nullptr);
    provider_.releaseFeature(feature.handle);
  }
  if (feature.params) delete feature.params;
  if (feature_.handle == feature.handle) {
    feature_.handle = nullptr;
    feature_.params = nullptr;
  }
  feature = NgxDlssgFeature{};
}

inline void MfgVulkanBackend::fillResources(NVSDK_NGX_Parameter* p,
                                            NVSDK_NGX_VK_DLSSG_Eval_Params& e) {
  NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_Backbuffer, e.pBackbuffer);
  NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_MVecs, e.pMVecs);
  NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_Depth, e.pDepth);
  NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_HUDLess, e.pHudless);
  NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_UI, e.pUI);
  NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_UIAlpha, e.pUIAlpha);
  NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField,
                                     e.pBidirectionalDistortionField);
  NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_OutputInterpolated,
                                     e.pOutputInterpFrame);
  NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_OutputReal, e.pOutputRealFrame);
  NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_OutputDisableInterpolation,
                                     e.pOutputDisableInterpolation);
}

inline NVSDK_NGX_Result MfgVulkanBackend::evaluate(VkCommandBuffer cmd, NgxDlssgFeature& feature,
                                                   NVSDK_NGX_VK_DLSSG_Eval_Params& eval,
                                                   NVSDK_NGX_DLSSG_Opt_Eval_Params& opt) {
  if (!feature.handle || !feature.params) return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
  const MfgRuntimeScope runtimeScope(usingRuntime_ ? runtimeModule_ : nullptr);
  fillResources(feature.params, eval);
  fillEvalOptions(feature.params, opt);
  return provider_.evaluateFeature(cmd, feature.handle, feature.params, nullptr);
}

}  // namespace vdlssg
