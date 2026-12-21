// MFG-Unlocker style NGX provider: the D3D12 NGX channel (provider class and its lifecycle).
//
// This is the second NgxProvider. Unlike Sm86 (dlssg_for_sm86's version.dll proxy + dlssg_sm86
// backend, driven through the NGX core the static nvsdk_ngx_d.lib shim resolves), this provider
// drives one NVIDIA-signed nvngx_dlssg.dll directly:
//   - discovery / inspection (PE identity, version 310.x, Authenticode NVIDIA signer) lives in
//     ngx_provider_mfg_scan.cpp;
//   - runtime plumbing (logging, export resolution, runtime-caller IAT redirection, Init_Ext
//     guard) lives in ngx_provider_mfg_runtime.cpp;
//   - evaluation parameter marshalling lives in ngx_provider_mfg_params.cpp;
//   - this file holds activate()/createFeature()/evaluate()/deactivate(): loads the selected
//     provider, requires an RTX 20/30 adapter (ampere_gpu::ObserveD3D12Device), extends the
//     provider's generated-frame count gate, declares Ampere in the mapped provider image
//     (ampere_provider_arch::Declare), retargets its sm_89 descriptor table to sm_86 programs
//     (ampere_gpu::PatchProvider + BindProvider), then initialises the provider through the
//     driver runtime's NVSDK_NGX_D3D12_Init_Ext and bootstraps the extended capability maximum.
//
// The Vulkan channel (NgxChannel::Vulkan) reuses the same provider loading, Ampere declaration/gate
// and SM86 preparation, takes the adapter identity from the Vulkan physical device's LUID, and then
// drives the NVSDK_NGX_VULKAN_* exports through MfgVulkanBackend (mfg/mfg_vulkan_backend.h).
//
// Limitations (by design for now): one feature per provider, and the DLSS super-resolution session
// (sr_order 0) still wants the Sm86 runtime so a mfg session refuses SR; the provider DLL stays
// loaded for the life of the process.

#include "engines/ngx/ngx_provider.h"
#include "engines/ngx/ngx_provider_mfg.h"
#include "engines/ngx/ngx_provider_mfg_internal.h"
#include "engines/ngx/mfg/ampere_device_gate.h"
#include "engines/ngx/mfg/ampere_gpu.h"
#include "engines/ngx/mfg/ampere_provider_arch.h"
#include "engines/ngx/mfg/host_ngx_parameter.h"
#include "engines/ngx/mfg/mfg_vulkan_backend.h"
#include "common/fg_log.h"

#include <Windows.h>
#include <d3d12.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace vdlssg {
namespace {

// Same project id the stock DLSS-G session reports (ngx_lease.cpp kNgxProjectId).
constexpr unsigned long long kMfgProjectId = 0x24480451ull;  // MFG-Unlocker DirectProvider project id

std::wstring baseNameOf(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::string baseNameNarrow(const std::wstring& path) { return narrow(baseNameOf(path)); }

// Process-wide provider/runtime modules: LoadLibraryW is done once per process and the modules stay
// mapped for its lifetime (unloading NGX code that the driver runtime or patched provider may still
// reference is unsafe). A second session reuses the loaded module instead of reloading or failing.
struct MfgModuleState {
  bool attempted = false;
  bool ok = false;
  std::string error;
  HMODULE provider = nullptr;
  MfgCandidatePick selected;
  HMODULE runtime = nullptr;
  std::wstring runtimePath;
  ProviderExports effectiveExports{};
  bool usingRuntime = false;
};
MfgModuleState& mfgModuleState() {
  static MfgModuleState state;
  return state;
}
std::mutex g_mfgModuleLock;

class MfgProvider final : public NgxProvider {
 public:
  NgxProviderKind kind() const override { return NgxProviderKind::MfgUnlocker; }
  ~MfgProvider() override {
    // Guarantee runtime shutdown when activation failed partway or the caller skipped shutdown().
    deactivate();
  }

  bool activate(const NgxProviderConfig& config, std::string& error) override {
    if (config.channel != NgxChannel::D3D12 && config.channel != NgxChannel::Vulkan) {
      error = "vdlssg: provider mfg: unknown NGX channel";
      return false;
    }
    if (active_) return true;
    if (config.channel == NgxChannel::Vulkan) return activateVulkan(config, error);
    if (!config.device) {
      error = "vdlssg: NGX needs a device";
      return false;
    }
    logEnabled_ = config.log;
    device_ = config.device;
    channel_ = NgxChannel::D3D12;

    // 1. Pick and load the provider DLL (discovery + inspection + mapped identity re-check).
    if (!loadProvider(config, error)) return false;

    // 2. The adapter must be an RTX 20/30 card; this both verifies the LUID in NVAPI and feeds
    //    ampere_gpu the LUID every later program publication is bound to.
    if (logEnabled_) ampere_gpu::SetLogCallback(&ampereLog);  // FGLOG lines need g_logEnabled
    if (!ampere_gpu::ObserveD3D12Device(device_)) {
      error = "vdlssg: provider mfg: the D3D12 device is not an RTX 20/30 (SM86) adapter (" +
              describeAmpereFailure() + ")";
      return false;
    }

    // 3. Announce RTX 20/30 to the provider image, then retarget its program descriptors from
    //    Ada/sm_89 to Ampere/sm_86. The declaration rewrites NVSDK_NGX_GetGPUArchitecture and the
    //    GetFeatureRequirements record in memory; PatchProvider builds the SM86 PTX programs into
    //    fresh read-only allocations and publishes them over the provider's descriptor table.
    if (!ampere_provider_arch::DetectAndArm()) {
      error = "vdlssg: provider mfg: ampere_provider_arch could not detect an RTX 20/30 GPU "
              "via NVAPI (no RTX adapter armed)";
      return false;
    }
    const auto declared = ampere_provider_arch::Declare(module_);
    if (declared != ampere_provider_arch::Outcome::eDeclared &&
        declared != ampere_provider_arch::Outcome::eAlreadyDeclared) {
      error = std::string("vdlssg: provider mfg: Ampere provider declaration failed (") +
              ampere_provider_arch::OutcomeName(declared) + ")";
      return false;
    }
    // The provider's DLSS-G count gate rejects generated counts above 1 on non-Ada devices.
    // Extending it to the bounded 5-frame path is what makes 3x..6x possible on Ampere; a
    // provider without the known gate still runs, just limited to the native capability.
    countLimitExtended_ = ampere_device_gate::ExtendProviderCountLimit(module_);
    if (logEnabled_) {
      logMfg("device count gate: %s",
             countLimitExtended_ ? "extended to generated count 5" : "not found; keeping native max");
    }
    if (!ampere_gpu::PatchProvider(module_, selected_.path.c_str())) {
      error = "vdlssg: provider mfg: SM86 program preparation failed for " + baseNameNarrow(selected_.path) +
              " (" + describeAmpereFailure() + ")";
      return false;
    }
    if (!ampere_gpu::BindProvider(module_)) {
      error = "vdlssg: provider mfg: binding the prepared provider failed (" +
              describeAmpereFailure() + ")";
      return false;
    }

    // 4. Init the provider itself (it is the NGX runtime for this channel) on the session's
    //    device. The provider fills our host-owned capability parameter object.
    wchar_t tempPath[MAX_PATH] = {};
    const DWORD tempLen = GetTempPathW(MAX_PATH, tempPath);
    std::wstring temp = tempLen ? std::wstring(tempPath, tempLen) : std::wstring(L".");
    capabilities_.Reset();
    // Project id: the runtime sends 0x24480451 to the provider's Init_Ext (DirectProvider).
    const unsigned long long projectId = kMfgProjectId;
    NVSDK_NGX_FeatureCommonInfo common{};
    // PathListInfo tells the runtime where to look for the feature provider DLL. Without it the
    // runtime only checks the app folder and the model cache, then falls back to the DriverStore's
    // own nvngx_dlssg.dll instead of the patched provider loaded above. InternalData must point at
    // a readable wide string (the stock shim passes L"").
    std::wstring providerDir;
    if (!selected_.path.empty()) {
      const size_t slash = selected_.path.find_last_of(L"\\/");
      if (slash != std::wstring::npos) providerDir = selected_.path.substr(0, slash);
    }
    std::vector<std::wstring> searchDirs;
    if (!providerDir.empty()) searchDirs.push_back(providerDir);
    if (!config.proxyDir.empty() && config.proxyDir != providerDir) searchDirs.push_back(config.proxyDir);
    std::vector<const wchar_t*> pathPtrs;
    for (const auto& d : searchDirs) pathPtrs.push_back(d.c_str());
    static const wchar_t kInternalData[] = L"";
    common.PathListInfo.Path = pathPtrs.empty() ? nullptr : pathPtrs.data();
    common.PathListInfo.Length = unsigned(pathPtrs.size());
    common.InternalData = reinterpret_cast<NVSDK_NGX_FeatureCommonInfo_Internal*>(
        const_cast<wchar_t*>(kInternalData));
    NVSDK_NGX_Result r;
    unsigned exceptionCode = 0;
    // Calls made through the driver runtime's exports must be identified as the runtime's own
    // (the provider's Init checks the caller header). Scoped to this thread and restored after.
    {
      const MfgRuntimeScope runtimeScope(usingRuntime_ ? runtime_ : nullptr);
      r = GuardedInitExt(exports_.initExt, projectId, temp.c_str(), device_, NVSDK_NGX_Version_API,
                         &common, &exceptionCode);
    }
    if (exceptionCode) {
      {
        // Log module-relative offsets only: absolute module bases are ASLR addresses and not
        // needed to locate the fault.
        unsigned long long faultRva = 0;
        unsigned long long runtimeRva = 0;
        const PVOID faultAddress = MfgLastFaultAddress();
        if (faultAddress) {
          faultRva = reinterpret_cast<uintptr_t>(faultAddress) - reinterpret_cast<uintptr_t>(module_);
          if (runtime_) {
            runtimeRva =
                reinterpret_cast<uintptr_t>(faultAddress) - reinterpret_cast<uintptr_t>(runtime_);
          }
        }
        logMfg("Init_Ext faulted code=0x%08x moduleRva=0x%llx runtimeRva=0x%llx", exceptionCode,
               faultRva, runtimeRva);
      }
      error = "vdlssg: provider mfg: Init_Ext faulted inside the NGX runtime";
      return false;
    }
    if (NVSDK_NGX_FAILED(r)) {
      error = "vdlssg: provider mfg: NVSDK_NGX_D3D12_Init_Ext " + describeResult("Init_Ext", r);
      return false;
    }
    initialized_ = true;

    NVSDK_NGX_Parameter* cap = &capabilities_;
    if (exports_.getCapabilities) {
      // Normal host path: the runtime's GetCapabilityParameters allocates the capability object
      // and populates it itself. Provider PopulateParameters_Impl refuses non-runtime callers, so
      // this is the only supported way to fill it when the runtime is the provider's driver.
      r = exports_.getCapabilities(&cap);
      if (NVSDK_NGX_FAILED(r) || !cap) {
        error = "vdlssg: provider mfg: NVSDK_NGX_D3D12_GetCapabilityParameters " +
                describeResult("GetCapabilityParameters", r);
        return false;
      }
      runtimeCapabilities_ = cap;
    } else {
      if (exports_.allocateParameters) {
        r = exports_.allocateParameters(&cap);
        if (NVSDK_NGX_FAILED(r) || !cap) {
          error = "vdlssg: provider mfg: NVSDK_NGX_D3D12_AllocateParameters " +
                  describeResult("AllocateParameters", r);
          return false;
        }
        runtimeCapabilities_ = cap;
      }
      {
        const MfgRuntimeScope runtimeScope(usingRuntime_ ? runtime_ : nullptr);
        r = exports_.populate(cap);
      }
      if (NVSDK_NGX_FAILED(r)) {
        error = "vdlssg: provider mfg: NVSDK_NGX_D3D12_PopulateParameters_Impl " +
                describeResult("PopulateParameters_Impl", r);
        return false;
      }
    }
    // Capability bootstrap (MFG-Unlocker PublishStartupCapabilities): the runtime reports the
    // Ampere device maximum (1) even though the patched provider accepts up to 5 generated
    // frames. Publish the extended maximum on the same parameter object the host reads back.
    if (countLimitExtended_) {
      constexpr uint32_t kExtendedMaxGenerated = 5;  // 6x: 5 generated frames per real frame
      cap->Set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, kExtendedMaxGenerated);
      cap->Set(NVSDK_NGX_Parameter_FrameGeneration_Available, 1u);
    }
    int maxInterp = 1;
    if (!NVSDK_NGX_FAILED(cap->Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &maxInterp)) &&
        maxInterp > 0) {
      multiFrameCountMax_ = uint32_t(maxInterp);
    } else {
      // Optional parameter: without it only the plain 2x midpoint is safe to ask for.
      multiFrameCountMax_ = 1;
    }
    if (countLimitExtended_ && multiFrameCountMax_ < 5) {
      // The parameter object refused the bootstrap write; do not advertise what it does not hold.
      logMfg("capability bootstrap did not stick (max=%u)", unsigned(multiFrameCountMax_));
    }
    active_ = true;
    if (logEnabled_) {
      logMfg("activated %ls (version %s, LUID 0x%016llX, multiFrameCountMax=%u, ngx=0x%08x)",
             baseNameOf(selected_.path).c_str(), describeVersion(selected_.version).c_str(),
             static_cast<unsigned long long>(ampere_gpu::AdapterLuid()),
             unsigned(multiFrameCountMax_), unsigned(NVSDK_NGX_Result_Success));
    }
    return true;
  }

  void deactivate() override {
    if (channel_ == NgxChannel::Vulkan) {
      vulkan_.deactivate();
      active_ = false;
      return;
    }
    if (feature_.handle && exports_.releaseFeature) {
      exports_.releaseFeature(feature_.handle);
    }
    feature_ = NgxDlssgFeature{};
    if (createParams_ && exports_.destroyParameters) {
      exports_.destroyParameters(createParams_);
    }
    createParams_ = nullptr;
    if (runtimeCapabilities_ && exports_.destroyParameters) {
      exports_.destroyParameters(runtimeCapabilities_);
    }
    runtimeCapabilities_ = nullptr;
    if (initialized_ && exports_.shutdown1) {
      exports_.shutdown1(device_);
      initialized_ = false;
    }
    active_ = false;
  }

  uint32_t multiFrameCountMax() override {
    return channel_ == NgxChannel::Vulkan ? vulkan_.multiFrameCountMax() : multiFrameCountMax_;
  }
  NVSDK_NGX_Parameter* capabilities() override {
    if (channel_ == NgxChannel::Vulkan) return vulkan_.capabilities();
    return runtimeCapabilities_ ? runtimeCapabilities_ : &capabilities_;
  }
  bool capabilitiesHostOwned() const override { return true; }

  bool createFeature(ID3D12GraphicsCommandList* list, uint32_t width, uint32_t height,
                      DXGI_FORMAT backbufferFormat, NgxDlssgFeature& out,
                      std::string& error) override {
    out = NgxDlssgFeature{};
    if (!active_) {
      error = "vdlssg: provider mfg: activate() must run before createFeature()";
      return false;
    }
    if (feature_.handle) {
      error = "vdlssg: provider mfg: one feature per provider is supported";
      return false;
    }
    // The host-owned table carries the eval parameters later; the create parameters go through
    // the runtime's own parameter object when the runtime is the call path (its CreateFeature
    // reads keys from that object). Without a runtime the host table itself is used.
    std::unique_ptr<HostNgxParameter> host(new HostNgxParameter());
    struct KeyUI { const char* key; unsigned value; };
    const KeyUI keys[] = {
        {NVSDK_NGX_Parameter_CreationNodeMask, 1u},
        {NVSDK_NGX_Parameter_VisibilityNodeMask, 1u},
        {NVSDK_NGX_Parameter_Width, width},
        {NVSDK_NGX_Parameter_Height, height},
        {NVSDK_NGX_DLSSG_Parameter_BackbufferFormat, unsigned(backbufferFormat)},
        {NVSDK_NGX_DLSSG_Parameter_InternalWidth, width},
        {NVSDK_NGX_DLSSG_Parameter_InternalHeight, height},
        {NVSDK_NGX_DLSSG_Parameter_DynamicResolution, 0u},
    };
    for (const KeyUI& k : keys) host->Set(k.key, k.value);
    NVSDK_NGX_Parameter* useParams = host.get();
    NVSDK_NGX_Parameter* runtimeParams = nullptr;
    if (exports_.allocateParameters && runtimeCapabilities_) {
      if (!NVSDK_NGX_FAILED(exports_.allocateParameters(&runtimeParams)) && runtimeParams) {
        for (const KeyUI& k : keys) runtimeParams->Set(k.key, k.value);
        useParams = runtimeParams;
      }
    }
    NVSDK_NGX_Handle* handle = nullptr;
    NVSDK_NGX_Result r;
    {
      const MfgRuntimeScope runtimeScope(usingRuntime_ ? runtime_ : nullptr);
      r = exports_.createFeature(list, NVSDK_NGX_Feature_FrameGeneration, useParams, &handle);
    }
    if (NVSDK_NGX_FAILED(r) || !handle) {
      if (runtimeParams && exports_.destroyParameters) exports_.destroyParameters(runtimeParams);
      error = "vdlssg: provider mfg: CreateFeature " + describeResult("CreateFeature", r);
      return false;
    }
    // Keep the runtime create parameter object alive until the feature is released (the
    // provider may still reference it), and destroy it on deactivate.
    if (runtimeParams) {
      if (createParams_ && exports_.destroyParameters) exports_.destroyParameters(createParams_);
      createParams_ = runtimeParams;
    }
    feature_.handle = handle;
    feature_.params = host.release();
    out = feature_;
    return true;
  }

  void releaseFeature(NgxDlssgFeature& feature) override {
    if (channel_ == NgxChannel::Vulkan) {
      vulkan_.releaseFeature(feature);
      return;
    }
    if (feature.handle && exports_.releaseFeature) exports_.releaseFeature(feature.handle);
    if (feature.params) delete feature.params;
    if (feature_.handle && feature_.handle == feature.handle) feature_ = NgxDlssgFeature{};
    feature = NgxDlssgFeature{};
  }

  NVSDK_NGX_Result evaluate(ID3D12GraphicsCommandList* list, NgxDlssgFeature& feature,
                            NVSDK_NGX_D3D12_DLSSG_Eval_Params& eval,
                            NVSDK_NGX_DLSSG_Opt_Eval_Params& opt) override {
    if (!feature.handle || !feature.params || !exports_.evaluateFeature) {
      return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    }
    NVSDK_NGX_Parameter* p = feature.params;
    fillEvalResources(p, eval);
    fillEvalOptions(p, opt);
    return exports_.evaluateFeature(list, feature.handle, p, nullptr);
  }

  bool createFeatureVulkan(VkCommandBuffer cmd, uint32_t width, uint32_t height,
                           VkFormat backbufferFormat, NgxDlssgFeature& out,
                           std::string& error) override {
    return vulkan_.createFeature(cmd, width, height, backbufferFormat, out, error);
  }
  NVSDK_NGX_Result evaluateVulkan(VkCommandBuffer cmd, NgxDlssgFeature& feature,
                                  NVSDK_NGX_VK_DLSSG_Eval_Params& eval,
                                  NVSDK_NGX_DLSSG_Opt_Eval_Params& opt) override {
    return vulkan_.evaluate(cmd, feature, eval, opt);
  }

 private:
  // Vulkan NGX channel: same provider discovery/loading, Ampere gate and SM86 preparation as the
  // D3D12 path, but the device identity comes from the Vulkan physical device's LUID and Init /
  // capabilities / create / evaluate run through the NVSDK_NGX_VULKAN_* exports.
  bool activateVulkan(const NgxProviderConfig& config, std::string& error) {
    channel_ = NgxChannel::Vulkan;
    logEnabled_ = config.log;
    if (!loadProvider(config, error)) return false;
    LUID luid{};
    if (!QueryVulkanAdapterLuid(config.vulkan, luid, error)) return false;
    if (logEnabled_) ampere_gpu::SetLogCallback(&ampereLog);
    if (!ampere_gpu::ObserveAdapterLuid(luid, L"vulkan")) {
      error = "vdlssg: provider mfg: the Vulkan device is not an RTX 20/30 (SM86) adapter (" +
              describeAmpereFailure() + ")";
      return false;
    }
    if (!ampere_provider_arch::DetectAndArm()) {
      error = "vdlssg: provider mfg: ampere_provider_arch could not detect an RTX 20/30 GPU "
              "via NVAPI (no RTX adapter armed)";
      return false;
    }
    const auto declared = ampere_provider_arch::Declare(module_);
    if (declared != ampere_provider_arch::Outcome::eDeclared &&
        declared != ampere_provider_arch::Outcome::eAlreadyDeclared) {
      error = std::string("vdlssg: provider mfg: Ampere provider declaration failed (") +
              ampere_provider_arch::OutcomeName(declared) + ")";
      return false;
    }
    countLimitExtended_ = ampere_device_gate::ExtendProviderCountLimit(module_);
    if (logEnabled_) {
      logMfg("device count gate: %s",
             countLimitExtended_ ? "extended to generated count 5" : "not found; keeping native max");
    }
    if (!ampere_gpu::PatchProvider(module_, selected_.path.c_str())) {
      error = "vdlssg: provider mfg: SM86 program preparation failed for " + baseNameNarrow(selected_.path) +
              " (" + describeAmpereFailure() + ")";
      return false;
    }
    if (!ampere_gpu::BindProvider(module_)) {
      error = "vdlssg: provider mfg: binding the prepared provider failed (" +
              describeAmpereFailure() + ")";
      return false;
    }
    const std::string versionText = describeVersion(selected_.version);
    const std::wstring versionWide(versionText.begin(), versionText.end());
    // Mark the channel before activate(): if Vulkan Init succeeded and a later step failed, the
    // destructor/deactivate() path must still run the Vulkan Shutdown1 on this device.
    channel_ = NgxChannel::Vulkan;
    if (!vulkan_.activate(config, module_, usingRuntime_ ? runtime_ : nullptr,
                          selected_.path.c_str(), versionWide.c_str(), luid, countLimitExtended_,
                          logEnabled_, error)) {
      vulkan_.deactivate();
      active_ = false;
      return false;
    }
    active_ = true;
    return true;
  }
  bool loadProvider(const NgxProviderConfig& config, std::string& error) {
    // Process-wide module/runtime singleton: LoadLibraryW and the driver runtime alias load happen
    // once; later sessions reuse the loaded modules.
    MfgModuleState& state = mfgModuleState();
    std::lock_guard<std::mutex> guard(g_mfgModuleLock);
    if (!state.attempted) {
      state.attempted = true;
      std::vector<std::wstring> candidates;
      if (!mfgCollectProviderCandidates(config.proxyDir, candidates)) {
        state.error = "vdlssg: provider mfg: no provider candidates under " +
                      baseNameNarrow(config.proxyDir);
      } else {
        if (config.log) {
          logMfg("%u candidate(s) under %ls", unsigned(candidates.size()),
                 baseNameOf(config.proxyDir).c_str());
        }
        MfgCandidatePick pick;
        for (const std::wstring& path : candidates) {
          MfgCandidate candidate;
          if (!mfgInspectProvider(path, candidate)) continue;
          if (!pick.valid || mfgVersionRank(candidate.version) > mfgVersionRank(pick.version)) {
            pick.valid = true;
            pick.path = candidate.path;
            pick.version = candidate.version;
          }
        }
        if (!pick.valid) {
          state.error = "vdlssg: provider mfg: no candidate under " +
                        baseNameNarrow(config.proxyDir) +
                        " passed identity/version inspection";
        } else {
          if (config.log) {
            logMfg("selected %ls (version %s)", baseNameOf(pick.path).c_str(),
                   describeVersion(pick.version).c_str());
          }
          HMODULE module = LoadLibraryW(pick.path.c_str());
          if (!module) {
            char buf[256];
            std::snprintf(buf, sizeof(buf), "LoadLibraryW(%ls) failed (error %lu)",
                          baseNameOf(pick.path).c_str(),
                          static_cast<unsigned long>(GetLastError()));
            state.error = std::string("vdlssg: provider mfg: ") + buf;
          } else if (!mfgMappedProviderMatches(module, pick.version)) {
            FreeLibrary(module);
            state.error =
                "vdlssg: provider mfg: mapped provider does not match the inspected identity/version";
          } else if (!state.effectiveExports.resolve(module)) {
            FreeLibrary(module);
            state.effectiveExports = ProviderExports{};
            state.error = "vdlssg: provider mfg: provider lacks one of the D3D12 NGX exports (Init, "
                          "Init_Ext, PopulateParameters_Impl, CreateFeature, EvaluateFeature, "
                          "ReleaseFeature, Shutdown1)";
          } else {
            state.provider = module;
            state.selected = pick;
            // The provider's Init_Ext only serves calls identified as coming from NGX's runtime
            // (`_nvngx.dll`). Load the driver runtime once for the process and make its exports the
            // call path; when no runtime is installed, keep the provider's own exports and report
            // the provider's refusal.
            state.runtime = mfgLoadDriverRuntime(&state.runtimePath);
            if (config.log) {
              logMfg("driver runtime lookup: %s lastError=%lu",
                     state.runtime ? baseNameNarrow(state.runtimePath).c_str() : "(not found)",
                     static_cast<unsigned long>(GetLastError()));
            }
            if (state.runtime) {
              ProviderExports runtimeExports{};
              const bool redirected = mfgInstallRuntimeCallerRedirection(module) &&
                                      ReadRuntimeD3d12Exports(state.runtime, runtimeExports);
              if (redirected) {
                runtimeExports.populate =
                    state.effectiveExports.populate;  // the provider's own PopulateParameters_Impl
                state.effectiveExports = runtimeExports;
                if (config.log) {
                  logMfg("driver runtime %s loaded and redirected",
                         baseNameNarrow(state.runtimePath).c_str());
                }
              } else if (config.log) {
                logMfg("driver runtime %s present but the caller redirection failed; calling the "
                       "provider directly",
                       baseNameNarrow(state.runtimePath).c_str());
              }
            }
            // Same meaning as MfgVulkanBackend's runtimeModule != nullptr: the runtime is loaded
            // and passed as the caller-identity scope, even when redirection fell back to the
            // provider's own exports.
            state.usingRuntime = state.runtime != nullptr;
            state.ok = true;
          }
        }
      }
      if (!state.ok && state.provider) {
        FreeLibrary(state.provider);
        state.provider = nullptr;
        state.runtime = nullptr;
        state.runtimePath.clear();
      }
    }
    if (!state.ok) {
      error = state.error;
      return false;
    }
    module_ = state.provider;
    selected_ = state.selected;
    runtime_ = state.runtime;
    runtimePath_ = state.runtimePath;
    exports_ = state.effectiveExports;
    usingRuntime_ = state.usingRuntime;
    return true;
  }

  HMODULE module_ = nullptr;
  HMODULE runtime_ = nullptr;
  std::wstring runtimePath_;
  bool usingRuntime_ = false;
  MfgCandidatePick selected_;
  ProviderExports exports_{};
  HostNgxParameter capabilities_;
  NVSDK_NGX_Parameter* runtimeCapabilities_ = nullptr;
  NVSDK_NGX_Parameter* createParams_ = nullptr;
  ID3D12Device* device_ = nullptr;
  NgxDlssgFeature feature_{};
  uint32_t multiFrameCountMax_ = 1;
  bool countLimitExtended_ = false;
  bool logEnabled_ = false;
  bool initialized_ = false;
  bool active_ = false;
  NgxChannel channel_ = NgxChannel::D3D12;
  MfgVulkanBackend vulkan_;
};

}  // namespace

std::unique_ptr<NgxProvider> createMfgProvider() {
  return std::unique_ptr<NgxProvider>(new MfgProvider());
}

}  // namespace vdlssg
