#pragma once
// Feature creation and evaluation for MfgVulkanBackend (split out of mfg_vulkan_backend.h).
// Included by mfg_vulkan_backend.h inside namespace vdlssg after the class declaration.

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
  unsigned nativeFormat = 0;
  switch (backbufferFormat) {
    case VK_FORMAT_R16G16B16A16_SFLOAT:
      nativeFormat = static_cast<unsigned>(DXGI_FORMAT_R16G16B16A16_FLOAT);
      break;
    case VK_FORMAT_R8G8B8A8_UNORM:
      nativeFormat = static_cast<unsigned>(DXGI_FORMAT_R8G8B8A8_UNORM);
      break;
    case VK_FORMAT_R8G8B8A8_SRGB:
      nativeFormat = static_cast<unsigned>(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
      break;
    case VK_FORMAT_B8G8R8A8_UNORM:
      nativeFormat = static_cast<unsigned>(DXGI_FORMAT_B8G8R8A8_UNORM);
      break;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      nativeFormat = static_cast<unsigned>(DXGI_FORMAT_R10G10B10A2_UNORM);
      break;
    default:
      error = "vdlssg: provider mfg: unsupported Vulkan backbuffer format " +
              std::to_string(unsigned(backbufferFormat));
      return false;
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
  // Optional resources are only written when present: writing a null pointer would create a key
  // the provider sees as present but empty.
  if (e.pUI) NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_UI, e.pUI);
  if (e.pUIAlpha) NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_UIAlpha, e.pUIAlpha);
  if (e.pBidirectionalDistortionField) {
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField,
                                       e.pBidirectionalDistortionField);
  }
  NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_OutputInterpolated,
                                     e.pOutputInterpFrame);
  if (e.pOutputRealFrame) {
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_OutputReal, e.pOutputRealFrame);
  }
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
