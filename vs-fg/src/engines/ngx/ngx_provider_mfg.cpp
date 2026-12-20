// MFG-Unlocker style NGX provider (skeleton).
//
// What MFG-Unlocker does (github.com/dashdogy/MFG-Unlocker, MIT, source/native/), which this
// provider mirrors conceptually:
//   - The stock nvngx_dlssg provider is an NGX provider DLL signed by NVIDIA. MFG-Unlocker picks a
//     supported 310.x build from the NGX OTA models directory, checks it exposes
//     NVSDK_NGX_D3D12_PopulateDeviceParameters_Impl (and NOT NVSDK_NGX_DirectSR_Create, which is a
//     DLSS 5 SR provider), verifies the embedded VS_FIXEDFILEINFO version is in its 16-version table
//     (310.1.0 .. 310.9.16), verifies the Authenticode signer is "NVIDIA Corporation", then patches
//     the provider image in memory for Ampere (0x190 Ada -> 0x170 Ampere in the GPU-architecture
//     query, PTX sm_89 -> sm_86 in the kernel descriptor tables) and hooks the NGX entry points.
//   - vs-fg is itself the NGX caller, so there is no game to hook: the session asks this provider
//     for Init/feature create/evaluate/release directly.
//
// This first iteration implements what can be verified offline and leaves the mutation path out of
// the default:
//   [done]   candidate discovery + inspection (export identity, embedded version, NVIDIA signer)
//            in ngx_provider_mfg_scan.cpp
//   [done]   activate() loads the selected provider DLL, re-checks identity on the mapped module
//            and reports an English error when anything is missing
//   [TODO]   D3D12 NGX channel: the provider DLL is loaded, but the runtime the session drives is
//            still whatever NGX resolves (nvngx.dll/_nvngx.dll). Wiring the selected provider as
//            NGX's provider means either loading it as nvngx.dll's stand-in before
//            NVSDK_NGX_D3D12_Init, or resolving the provider's NVSDK_NGX_D3D12_* exports directly.
//            Until that is in place activate() reports "not implemented" and the session fails
//            with a clear error rather than silently falling back to the stock runtime.
//   [TODO]   Ampere mutation (GPU-architecture declaration patch, PTX target rewrite, kernel
//            descriptor tables, optional CUDA validation) from MFG-Unlocker's ampere_gpu.cpp /
//            ampere_provider_arch.cpp. Deliberately NOT in this commit: unverified byte patterns
//            must not run by default.
//   [TODO]   feature create/evaluate/release through the provider: share the session's command
//            list submit/wait once the channel above exists.
//   [TODO]   Vulkan channel: NGX itself is a D3D12/Vulkan-surface API; the session is D3D12 only
//            today. NgxChannel::Vulkan is reserved and refused here with an English error.

#include "engines/ngx/ngx_provider.h"
#include "engines/ngx/ngx_provider_mfg.h"
#include "common/fg_log.h"

#include <Windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace vdlssg {
namespace {

std::string narrow(const std::wstring& wide) {
  if (wide.empty()) return std::string();
  const int need = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), int(wide.size()), nullptr, 0,
                                       nullptr, nullptr);
  std::string out(size_t(need > 0 ? need : 0), '\0');
  if (need > 0) {
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), int(wide.size()), &out[0], need, nullptr, nullptr);
  }
  return out;
}

std::string describeVersion(const MfgProviderVersion& version) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%u.%u.%u", unsigned(version.major), unsigned(version.minor),
                unsigned(version.build));
  return buf;
}

class MfgProvider final : public NgxProvider {
 public:
  NgxProviderKind kind() const override { return NgxProviderKind::MfgUnlocker; }

  bool activate(const NgxProviderConfig& config, std::string& error) override {
    if (config.channel != NgxChannel::D3D12) {
      error = "vdlssg: provider mfg: the Vulkan NGX channel is not implemented (only D3D12)";
      return false;
    }
    if (!config.device) {
      error = "vdlssg: NGX needs a device";
      return false;
    }
    if (module_) return true;  // already up for this process

    std::vector<std::wstring> candidates;
    if (!mfgCollectProviderCandidates(config.proxyDir, candidates)) {
      error = "vdlssg: provider mfg: no MFG-Unlocker provider package found under " +
              narrow(config.proxyDir) +
              " (expected nvngx_dlssg.dll beside the engine pack, or <proxyDir>\\mfg\\*.dll";
      if (candidates.empty()) error += ")";
      return false;
    }
    if (config.log) {
      FGLOG_I("vdlssg", "provider mfg: %u candidate(s) under %ls", unsigned(candidates.size()),
              config.proxyDir.c_str());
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
      error = "vdlssg: provider mfg: no candidate under " + narrow(config.proxyDir) +
              " passed identity/version inspection (need NVSDK_NGX_D3D12_PopulateDeviceParameters_Impl"
              " export, no NVSDK_NGX_DirectSR_Create, embedded version 310.x from the supported"
              " table)";
      return false;
    }
    if (config.log) {
      FGLOG_I("vdlssg", "provider mfg: selected %ls (version %s)", pick.path.c_str(),
              describeVersion(pick.version).c_str());
    }

    module_ = LoadLibraryW(pick.path.c_str());
    if (!module_) {
      char buf[256];
      std::snprintf(buf, sizeof(buf), "LoadLibraryW(%ls) failed (error %lu)", pick.path.c_str(),
                    static_cast<unsigned long>(GetLastError()));
      error = std::string("vdlssg: provider mfg: ") + buf;
      return false;
    }
    if (!mfgMappedProviderMatches(module_, pick.version)) {
      FreeLibrary(module_);
      module_ = nullptr;
      error = "vdlssg: provider mfg: the mapped provider image does not match the inspected "
              "identity/version (could the file have changed?)";
      return false;
    }
    selected_ = pick;

    // TODO(next): drive NGX through this provider. Until the D3D12 provider channel exists the
    // stock runtime is all NVSDK_NGX_* calls reach, so refuse loudly instead of quietly producing
    // a different engine than the script asked for.
    error = "vdlssg: provider mfg: provider loaded (" + narrow(pick.path) + ", version " +
            describeVersion(pick.version) +
            ") but the D3D12 NGX provider channel/feature create is not implemented yet";
    return false;
  }

  void deactivate() override {
    // The DLL stays loaded on purpose, like the sm86 proxy: NGX pointers live in it and unloading
    // while the process may still hold them is unsafe.
    module_ = nullptr;
  }

  uint32_t multiFrameCountMax() override { return multiFrameCountMax_; }

  bool createFeature(ID3D12GraphicsCommandList*, uint32_t, uint32_t, DXGI_FORMAT, NgxDlssgFeature& out,
                      std::string& error) override {
    out = NgxDlssgFeature{};
    error = "vdlssg: provider mfg: CreateDlssgFeature is not implemented yet";
    return false;
  }

  void releaseFeature(NgxDlssgFeature& feature) override { feature = NgxDlssgFeature{}; }

  NVSDK_NGX_Result evaluate(ID3D12GraphicsCommandList*, NgxDlssgFeature&,
                            NVSDK_NGX_D3D12_DLSSG_Eval_Params&,
                            NVSDK_NGX_DLSSG_Opt_Eval_Params&) override {
    return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
  }

 private:
  HMODULE module_ = nullptr;
  MfgCandidatePick selected_;
  uint32_t multiFrameCountMax_ = 1;
};

}  // namespace

std::unique_ptr<NgxProvider> createMfgProvider() {
  return std::unique_ptr<NgxProvider>(new MfgProvider());
}

}  // namespace vdlssg
