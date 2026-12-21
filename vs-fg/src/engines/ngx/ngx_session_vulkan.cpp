// NGX session mfg Vulkan channel initialisation (private VkDevice + NgxVkRunner + provider).
// Split from ngx_session_init.cpp so the D3D12 lifecycle and the Vulkan channel stay separate.

#include "engines/ngx/ngx_session.h"

#include "engines/ngx/ngx_internal.h"
#include "engines/ngx/ngx_session_impl.h"
#include "engines/ngx/ngx_provider.h"
#if defined(FG_PLUGIN_VDLSSG)
#include "engines/ngx/sr_session.h"
#endif
#include "common/fg_log.h"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers_dlssg.h>
#include <nvsdk_ngx_helpers_dlssg_d3d.h>

#include <cstdlib>
#include <string>

namespace vdlssg {

using Microsoft::WRL::ComPtr;

// Vulkan channel of the mfg provider: no D3D12 Gpu, no proxy/preset/SR/NVOF. The private VkDevice
// is picked by adapter LUID (DXGI supplies the same adapter the D3D12 path would pick), the mfg
// provider initialises on it through the NVSDK_NGX_VULKAN_* exports, and frames cross the boundary
// as CPU frames (NgxVkRunner). A failure before the runner is built leaves nothing to release;
// after it, shutdown() releases the feature, deactivates the provider and destroys the device.
bool NgxSession::Impl::initVulkan(const Config& config, std::string& error) {
  if (config.srWidth) {
    error = "vdlssg: the mfg Vulkan channel does not support DLSS super resolution (sr=) yet";
    return false;
  }
#if defined(FG_PLUGIN_VDLSSG)
  // sr_order 1 / DLAA builds its SR session lazily on the first frame, after fg_create has already
  // zeroed srWidth (it only keeps the target when SR is in use). Refuse when an SR session is
  // already live; the SR session itself also refuses to start while this channel owns the process.
  if (srHasLiveSession()) {
    error = "vdlssg: the mfg Vulkan channel does not support DLSS super resolution (sr_order=1/DLAA) yet";
    return false;
  }
#endif
  if (motion == MotionMode::Nvof) {
    error = "vdlssg: the mfg Vulkan channel does not support NVOF motion; use motion=off or a clip";
    return false;
  }
  ComPtr<IDXGIAdapter1> adapter;
  if (!resolveAdapterLocal(config, adapter, error)) return false;
  DXGI_ADAPTER_DESC1 desc{};
  if (!adapter || FAILED(adapter->GetDesc1(&desc))) {
    error = "vdlssg: vulkan channel: could not read the adapter LUID";
    return false;
  }
  vkRunner.reset(new NgxVkRunner());
  if (!vkRunner->init(desc.AdapterLuid, width, height, motionWidth, motionHeight, error)) {
    vkRunner.reset();
    return false;
  }
  vkRunner->setColorBuffersHDR(std::getenv("VDLSSG_HDR_RGB10") != nullptr);
  provider = createNgxProvider(providerKind);
  if (!provider) {
    error = "vdlssg: provider mfg is not available in this build";
    return false;
  }
  NgxProviderConfig pc;
  pc.proxyDir = config.proxyDir;
  pc.log = config.log;
  pc.channel = NgxChannel::Vulkan;
  pc.vulkan = vkRunner->vkDevice();
  if (!provider->activate(pc, error)) return false;
  ngxLease = ngxLeaseHandle();
  capsHostOwned = provider->capabilitiesHostOwned();
  capabilities = provider->capabilities();
  int maxInterp = 1;
  if (capabilities && !NVSDK_NGX_FAILED(capabilities->Get(
                          NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &maxInterp)) &&
      maxInterp > 0) {
    multiFrameCountMax = uint32_t(maxInterp);
  } else {
    multiFrameCountMax = 1;
  }
  const uint32_t providerMax = provider->multiFrameCountMax();
  if (providerMax > 0) multiFrameCountMax = providerMax;
  NgxDlssgFeature createdFeature;
  if (!vkRunner->createFeature(*provider, width, height, VK_FORMAT_R16G16B16A16_SFLOAT,
                               createdFeature, error)) {
    return false;
  }
  if (!createdFeature.handle) {
    error = "vdlssg: provider mfg: Vulkan CreateFeature returned no handle";
    return false;
  }
  featureHandle = createdFeature;
  feature = featureHandle.handle;
  params = featureHandle.params;
  setMfgVulkanChannelActive(true);
  if (config.log) {
    FGLOG_I("vdlssg", "NGX: feature created (provider=%s, channel=vulkan, multiFrameCountMax=%u)",
            providerKindName(providerKind), unsigned(multiFrameCountMax));
  }
  return true;
}

}  // namespace vdlssg
