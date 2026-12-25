// NGX provider abstraction for the DLSS-G frame generator.
//
// A provider is the seam between the frame generator and whatever supplies NGX capabilities
// (device init, capability parameters, feature create/evaluate/release). Two providers exist:
//   - Sm86: the historical dlssg_for_sm86 pack (version.dll proxy + dlssg_sm86\backend). It is the
//     default and behaves exactly as the code before the provider split did.
//   - MfgUnlocker: an MFG-Unlocker style provider (see ngx_provider_mfg.cpp). It owns its own
//     D3D12 channel: the selected nvngx_dlssg.dll is loaded and patched directly (Ampere
//     declaration + SM86 PTX programs) and called through its exports with host-owned parameters,
//     never through the stock NGX runtime the static nvsdk_ngx_d.lib shim resolves.
//
// The public surface is deliberately narrow: the DLSS-G session uses one provider per process; the
// process-wide NGX lifetime (Init/Shutdown, shared with the DLSS SR session) stays in ngx_lease.cpp,
// which the Sm86 provider calls. A future Vulkan NGX channel can be added as a Channel value without
// reshaping this interface.
#pragma once

#include <vulkan/vulkan.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers_dlssg.h>
#include <nvsdk_ngx_vk.h>
#include <nvsdk_ngx_helpers_dlssg_vk.h>
#include <dxgiformat.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

struct ID3D12GraphicsCommandList;
struct ID3D12Device;

namespace vdlssg {

enum class NgxProviderKind {
  Sm86,        // dlssg_for_sm86 pack: version.dll proxy, default
  MfgUnlocker, // MFG-Unlocker style NGX provider (own D3D12 channel, host-owned parameters)
  XeMfg        // MFGUnlocker.dll XeSS-FG provider (vxessfg only, D3D12, host-owned parameters)
};

const char* providerKindName(NgxProviderKind kind);
// Parses "sm86"/"mfg"/"xemfg" (case-insensitive). Returns false on anything else.
bool parseProviderKind(const std::string& text, NgxProviderKind& out);

enum class NgxChannel {
  D3D12,  // session's D3D12 device/command-list model (Sm86 pack and mfg provider)
  Vulkan  // mfg provider's Vulkan NGX channel (session creates a small private VkDevice)
};

// Vulkan handles handed to a provider that runs on NgxChannel::Vulkan. The session owns the
// instance/device and keeps them alive for the whole provider lifetime.
struct NgxVulkanDevice {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  PFN_vkGetInstanceProcAddr gipa = nullptr;
  PFN_vkGetDeviceProcAddr gdpa = nullptr;
};

// Everything activate() needs: which device, which pack folder, and whether tracing is on.
struct NgxProviderConfig {
  ID3D12Device* device = nullptr;
  std::wstring proxyDir;
  bool log = false;
  NgxChannel channel = NgxChannel::D3D12;
  // Filled when channel == Vulkan (the session's Vulkan runner supplies these handles).
  NgxVulkanDevice vulkan{};
  // XeMfg only: [XeFG] key/value overrides (fg::Config::xemfgOptions) passed through the
  // provider ABI's SetOption before D3D12Init; empty leaves MFGUnlocker's own defaults.
  std::vector<std::pair<std::string, std::string>> xemfgOptions;
};

// One created DLSS-G feature. The provider owns the underlying NGX handle; the session treats it
// as opaque and only passes it back to evaluate/releaseFeature.
struct NgxDlssgFeature {
  NVSDK_NGX_Handle* handle = nullptr;
  // Evaluation-side parameters allocated alongside the feature. Kept on the feature because the
  // session sets NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID per pass. Owned by the provider.
  NVSDK_NGX_Parameter* params = nullptr;
};

class NgxProvider {
 public:
  virtual ~NgxProvider() = default;

  virtual NgxProviderKind kind() const = 0;

  // Bring the provider up on `config.device`: load its runtime, take the process-wide NGX lease
  // (which initialises NGX on first use), and report capability limits. Idempotent for the same
  // device; returns false with an English message in `error` otherwise.
  virtual bool activate(const NgxProviderConfig& config, std::string& error) = 0;
  // Drops the provider's hold on the process-wide NGX lease. The runtime itself only shuts down
  // when the last holder (this generator or a live SR session) releases.
  virtual void deactivate() = 0;

  // DLSSG.MultiFrameCountMax reported by the runtime; 1 when the parameter is absent/optional.
  virtual uint32_t multiFrameCountMax() = 0;

  // Capability parameters (the object the session reads DLSSG.MultiFrameCountMax from). The Sm86
  // provider returns the stock runtime's NVSDK_NGX_D3D12_GetCapabilityParameters object, which the
  // session still destroys through the runtime; the MfgUnlocker provider returns its own
  // host-owned parameter object, so the session must not pass it to NVSDK_NGX_D3D12_DestroyParameters.
  // Null when the provider has no capability object (the session then only uses multiFrameCountMax()).
  virtual NVSDK_NGX_Parameter* capabilities() { return nullptr; }
  // True when the object from capabilities() is owned elsewhere (do not call DestroyParameters).
  virtual bool capabilitiesHostOwned() const { return false; }

  // Creates the DLSS-G feature on the given command list, the same shape ngx_session.cpp used
  // before the split: allocate parameters, fill width/height/backbuffer format, submit the create
  // and wait. Returns false with an English error on failure; `out` is zeroed on failure.
  virtual bool createFeature(ID3D12GraphicsCommandList* list, uint32_t width, uint32_t height,
                             DXGI_FORMAT backbufferFormat, NgxDlssgFeature& out,
                             std::string& error) = 0;
  // Releases the feature and its parameters. Safe on a zeroed feature.
  virtual void releaseFeature(NgxDlssgFeature& feature) = 0;

  // Evaluates one generated frame. `eval` and `opt` are the session's per-pass structs; the
  // provider only forwards them to the runtime, no pass logic lives here.
  virtual NVSDK_NGX_Result evaluate(ID3D12GraphicsCommandList* list, NgxDlssgFeature& feature,
                                    NVSDK_NGX_D3D12_DLSSG_Eval_Params& eval,
                                    NVSDK_NGX_DLSSG_Opt_Eval_Params& opt) = 0;

  // Vulkan channel (NgxChannel::Vulkan). CreateFeature records its work into `cmd`, which the
  // caller submits and waits on. Providers without a Vulkan channel keep these defaults.
  virtual bool createFeatureVulkan(VkCommandBuffer /*cmd*/, uint32_t /*width*/,
                                   uint32_t /*height*/, VkFormat /*backbufferFormat*/,
                                   NgxDlssgFeature& /*out*/, std::string& error) {
    error = "vdlssg: provider: the Vulkan NGX channel is not implemented for this provider";
    return false;
  }
  virtual NVSDK_NGX_Result evaluateVulkan(VkCommandBuffer /*cmd*/, NgxDlssgFeature& /*feature*/,
                                          NVSDK_NGX_VK_DLSSG_Eval_Params& /*eval*/,
                                          NVSDK_NGX_DLSSG_Opt_Eval_Params& /*opt*/) {
    return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
  }
};

// Creates the provider for `kind` (not yet activated; call activate()). Null only for an unknown
// kind, which should not happen after parseProviderKind().
std::unique_ptr<NgxProvider> createNgxProvider(NgxProviderKind kind);

// Convenience factories used by the session and the tests.
std::unique_ptr<NgxProvider> createSm86Provider();
std::unique_ptr<NgxProvider> createMfgProvider();
std::unique_ptr<NgxProvider> createXeMfgProvider();

}  // namespace vdlssg
