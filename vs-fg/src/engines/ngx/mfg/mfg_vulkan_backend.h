#pragma once
// Vulkan NGX channel for the MFG-Unlocker style provider (vdlssg).
//
// Mirrors the D3D12 channel of ngx_provider_mfg.cpp, but talks to the NVSDK_NGX_VULKAN_* exports of
// the driver runtime (_nvngx.dll) or of the patched feature provider (nvngx_dlssg.dll). The module
// loading, Ampere gate, IAT redirection and device/LUID checks stay in ngx_provider_mfg.cpp, shared with the D3D12 path; this header only
// does Init / capabilities / create / evaluate / shutdown on the Vulkan API. The implementation is
// split into mfg_vulkan_backend_lifecycle.h (activation/deactivation) and
// mfg_vulkan_backend_eval.h (feature create/evaluate).

#include <Windows.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "engines/ngx/mfg/host_ngx_parameter.h"
#include "engines/ngx/mfg/mfg_constants.h"
#include "engines/ngx/mfg/vk_dyn.h"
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
  return vkmfg::queryPhysicalDeviceLuid(query, vk.physicalDevice, luid, error);
}

class MfgVulkanBackend {
 public:
  ~MfgVulkanBackend() { deactivate(); }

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
  // Capability parameters allocated through the provider's NVSDK_NGX_VULKAN_AllocateParameters;
  // owned by that provider and destroyed through its matching DestroyParameters export (see
  // deactivate()). Null when the provider has no allocator (the host-owned capabilities_ is used).
  NVSDK_NGX_Parameter* runtimeCapabilities_ = nullptr;
  NVSDK_NGX_Parameter* createParams_ = nullptr;
  NgxDlssgFeature feature_{};
};

#include "engines/ngx/mfg/mfg_vulkan_backend_lifecycle.h"
#include "engines/ngx/mfg/mfg_vulkan_backend_eval.h"

}  // namespace vdlssg
