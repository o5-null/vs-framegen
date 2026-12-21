#pragma once
// Activation lifecycle for MfgVulkanBackend (split out of mfg_vulkan_backend.h). Included by
// mfg_vulkan_backend.h inside namespace vdlssg after the class declaration.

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
  // Drop any previous activation first so a failed re-activation cannot leak runtime state.
  deactivate();
  logEnabled_ = logEnabled;
  vk_ = config.vulkan;
  providerModule_ = providerModule;
  runtimeModule_ = runtimeModule;
  if (!vk_.instance || !vk_.physicalDevice || !vk_.device || !vk_.gipa || !vk_.gdpa) {
    error = "vdlssg: provider mfg: the Vulkan channel needs the session's Vulkan instance, device "
            "and entry points";
    deactivate();
    return false;
  }
  if (!provider_.resolveProvider(providerModule)) {
    error = "vdlssg: provider mfg: the provider does not export the Vulkan NGX entry points "
            "(Init_Ext2, CreateFeature(1), EvaluateFeature, ReleaseFeature, Shutdown1)";
    deactivate();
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

  const unsigned long long projectId = kMfgProjectId;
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
    deactivate();
    return false;
  }
  if (NVSDK_NGX_FAILED(r)) {
    error = "vdlssg: provider mfg: NVSDK_NGX_VULKAN_Init_Ext2 " + describeResult("Init_Ext2", r);
    deactivate();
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
      deactivate();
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
      deactivate();
      return false;
    }
  } else if (cap == &capabilities_) {
    error = "vdlssg: provider mfg: the provider does not export "
            "NVSDK_NGX_VULKAN_PopulateParameters_Impl";
    deactivate();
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
  // createParams_ and runtimeCapabilities_ were allocated through the provider's own
  // NVSDK_NGX_VULKAN_AllocateParameters export and must be freed through the matching
  // NVSDK_NGX_VULKAN_DestroyParameters export of the same provider module: the parameter object's
  // vtable/ABI belongs to that module, not to the host, so the two exports must come from one
  // module/version pair.
  if (createParams_ && provider_.destroyParameters) {
    provider_.destroyParameters(createParams_);
  } else if (createParams_ && logEnabled_) {
    logMfg("vulkan: create parameters leaked (provider has no DestroyParameters export)");
  }
  createParams_ = nullptr;
  if (runtimeCapabilities_ && provider_.destroyParameters) {
    provider_.destroyParameters(runtimeCapabilities_);
  } else if (runtimeCapabilities_ && logEnabled_) {
    logMfg("vulkan: capability parameters leaked (provider has no DestroyParameters export)");
  }
  runtimeCapabilities_ = nullptr;
  if (initialized_) {
    const MfgRuntimeScope runtimeScope(usingRuntime_ ? runtimeModule_ : nullptr);
    if (provider_.shutdown1) provider_.shutdown1(vk_.device);
    initialized_ = false;
  }
  usingRuntime_ = false;
  active_ = false;
  provider_ = Exports{};
  runtime_ = Exports{};
  providerModule_ = nullptr;
  runtimeModule_ = nullptr;
}
