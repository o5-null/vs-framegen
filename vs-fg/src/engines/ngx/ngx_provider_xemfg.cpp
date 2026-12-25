// MFG-Unlocker XeSS-FG provider (NgxProviderKind::XeMfg): drives MFGUnlocker.dll's
// MfgXeMFGProviderGetApi() D3D12 channel for the vxessfg (XeSS-FG) engine.
//
// MFGUnlocker.dll is a self-contained provider: it owns its XeSS-FG runtime (libxess_fg.dll +
// libxell.dll found next to itself / in its RTXMFG-XeSS folder), takes the D3D12 device through
// D3D12Init, and reads the same DLSSG.* parameter keys the session already fills in
// (ngx_provider_mfg_params.cpp). Two differences from the DLSS-G providers drive the adapter:
//   - resource states: the provider assumes Depth/MVecs arrive in COPY_DEST (it transitions them
//     to COPY_SOURCE itself and back to COPY_DEST), while the session leaves them in
//     NON_PIXEL_SHADER_RESOURCE; the session calls Gpu::recordXeMfgInputs() before evaluate().
//   - motion scale: the provider interprets DLSSG.MvecScale as the XeSS-FG pixel-space scale, so
//     pixel-valued motion textures use 1.0 (the session's NGX-normalized 1/size would shrink it).
// HUDLess is deliberately not passed: the session's hudless texture aliases the backbuffer, and
// the provider would barrier the same resource from two assumed states. Motion fields must be
// full-resolution for now (the provider rejects a motion/depth size mismatch), checked at init.

#include "engines/ngx/ngx_provider.h"
#include "engines/ngx/ngx_provider_mfg_internal.h"
#include "engines/ngx/mfg/host_ngx_parameter.h"
#include "common/fg_log.h"

#include <Windows.h>
#include <d3d12.h>

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>

namespace vdlssg {
namespace {

// ABI published by MFGUnlocker.dll (source/native/xess/vulkan/mfg_xemfg_provider.h,
// MFG_XEMFG_PROVIDER_API_VERSION = 1). Same layout as the provider's struct; Vulkan entries are
// kept as opaque pointers because this adapter only uses the D3D12 half.
struct XeMfgProviderApi {
  uint32_t size;
  uint32_t version;
  int32_t (*VulkanInit)(void*, void*, void*, void*, void*);
  int32_t (*VulkanCreateFeature)(void*, void*, NVSDK_NGX_Parameter*, void**);
  int32_t (*VulkanEvaluate)(void*, void*, NVSDK_NGX_Parameter*);
  int32_t (*ReleaseFeature)(void*);
  int32_t (*Shutdown)(void);
  uint32_t (*MaxGeneratedFrames)(void);
  uint32_t (*Refusal)(char*, uint32_t);
  int32_t (*D3D12Init)(ID3D12Device*);
  int32_t (*D3D12CreateFeature)(ID3D12GraphicsCommandList*, NVSDK_NGX_Parameter*, void**);
  int32_t (*D3D12Evaluate)(ID3D12GraphicsCommandList*, void*, NVSDK_NGX_Parameter*);
  int32_t (*D3D12ReleaseFeature)(void*);
  int32_t (*D3D12Shutdown)(void);
  // xemfg.opt.1 (fork): override one OptiScaler.ini [XeFG] setting before D3D12Init.
  int32_t (*SetOption)(const char*, const char*);
};
static_assert(offsetof(XeMfgProviderApi, Refusal) == 56, "provider ABI: Refusal offset");
static_assert(offsetof(XeMfgProviderApi, D3D12Init) == 64, "provider ABI: D3D12Init offset");
static_assert(offsetof(XeMfgProviderApi, D3D12CreateFeature) == 72, "provider ABI: CreateFeature offset");
static_assert(offsetof(XeMfgProviderApi, D3D12Evaluate) == 80, "provider ABI: Evaluate offset");
static_assert(offsetof(XeMfgProviderApi, D3D12ReleaseFeature) == 88, "provider ABI: ReleaseFeature offset");
static_assert(offsetof(XeMfgProviderApi, D3D12Shutdown) == 96, "provider ABI: Shutdown offset");
static_assert(offsetof(XeMfgProviderApi, SetOption) == 104, "provider ABI: SetOption offset");
constexpr uint32_t kXeMfgApiVersion = 1;
constexpr uint32_t kXeMfgMaxGenerated = 5;
// Bytes of the ABI this adapter needs (through D3D12Shutdown); SetOption is optional and checked
// through `size` before use.
constexpr uint32_t kXeMfgApiNeeded = uint32_t(offsetof(XeMfgProviderApi, D3D12Shutdown) + sizeof(void*));

std::wstring baseNameOf(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"\\/");
  return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::string resultText(NVSDK_NGX_Result r) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "0x%08x", unsigned(r));
  return buf;
}

// Process-wide module state: MFGUnlocker.dll stays mapped for the life of the process (it starts
// a runtime and driver work that cannot be safely unloaded), so a second session reuses it.
struct XeMfgModuleState {
  bool attempted = false;
  bool ok = false;
  bool preloaded = false;  // another component loaded MFGUnlocker.dll before us
  std::string error;
  HMODULE module = nullptr;
  std::wstring path;
  std::wstring statusPath;  // where MFGUnlocker publishes its status JSON (RTX_MFG_STATUS_PATH)
  XeMfgProviderApi api{};
};
XeMfgModuleState& xemfgModuleState() {
  static XeMfgModuleState state;
  return state;
}
std::mutex g_xemfgModuleLock;

class XeMfgProvider final : public NgxProvider {
 public:
  NgxProviderKind kind() const override { return NgxProviderKind::XeMfg; }
  ~XeMfgProvider() override { deactivate(); }

  bool activate(const NgxProviderConfig& config, std::string& error) override {
    if (config.channel != NgxChannel::D3D12) {
      error = "vxessfg: provider xemfg: only the D3D12 NGX channel is supported";
      return false;
    }
    if (!config.device) {
      error = "vxessfg: provider xemfg: NGX needs a device";
      return false;
    }
    if (active_) return true;
    logEnabled_ = config.log;
    if (!loadModule(config.proxyDir, error)) return false;

    // MFGUnlocker.dll brings its XeSS route up on a worker thread after load (PatchWorker ->
    // xess_mod::InstallImports); the first D3D12Init before that fails with runtime_route_rejected
    // and latches a process-wide refusal, so wait for the worker's first status publication
    // (xessAvailable:true) before initializing.
    if (!waitForRouteReady(error)) return false;
    // Options must be in place before D3D12Init: MFGUnlocker reads the [XeFG] settings once, while
    // it prepares the provider (model choice, tensor cores, scene detector, ...).
    if (!config.xemfgOptions.empty()) {
      if (!api_.SetOption) {
        error = "vxessfg: provider xemfg: this MFGUnlocker.dll build does not take SetOption "
                "(xemfg.opt.1); rebuild it from the fork to use xemfg_* options";
        return false;
      }
      for (const auto& option : config.xemfgOptions) {
        if (api_.SetOption(option.first.c_str(), option.second.c_str()) != 0) {
          error = "vxessfg: provider xemfg: MFGUnlocker rejected option " + option.first +
                  "=\"" + option.second + "\"";
          return false;
        }
      }
    }
    // The provider reports why it refuses to serve (missing/unsupported XeSS-FG pair, ...) before
    // any device work; surface that reason instead of a bare init failure.
    char reason[96] = {};
    if (api_.Refusal && api_.Refusal(reason, sizeof(reason)) != 0) {
      error = std::string("vxessfg: provider xemfg: MFGUnlocker refused (") +
              (reason[0] ? reason : "unknown") + ")";
      return false;
    }
    const NVSDK_NGX_Result initResult = static_cast<NVSDK_NGX_Result>(api_.D3D12Init(config.device));
    if (initResult != NVSDK_NGX_Result_Success) {
      error = "vxessfg: provider xemfg: D3D12Init failed (" + resultText(initResult) + ")";
      return false;
    }
    initialized_ = true;
    device_ = config.device;

    uint32_t maxGenerated = api_.MaxGeneratedFrames ? api_.MaxGeneratedFrames() : 0;
    if (maxGenerated == 0) {
      api_.D3D12Shutdown();
      initialized_ = false;
      error = "vxessfg: provider xemfg: the provider reports 0 generated frames (refused)";
      return false;
    }
    if (maxGenerated > kXeMfgMaxGenerated) maxGenerated = kXeMfgMaxGenerated;
    multiFrameCountMax_ = maxGenerated;

    // Host-owned capability object: the session reads DLSSG.MultiFrameCountMax back from it and
    // must not destroy it through the NGX runtime.
    capabilities_.Reset();
    capabilities_.Set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, unsigned(multiFrameCountMax_));
    capabilities_.Set(NVSDK_NGX_Parameter_FrameGeneration_Available, 1u);
    active_ = true;
    if (logEnabled_) {
      FGLOG_I("vxessfg", "xemfg: activated %ls (maxGenerated=%u)", baseNameOf(modulePath_).c_str(),
                   unsigned(multiFrameCountMax_));
    }
    return true;
  }

  void deactivate() override {
    if (feature_.handle && api_.D3D12ReleaseFeature) api_.D3D12ReleaseFeature(feature_.handle);
    if (feature_.params) delete feature_.params;
    feature_ = NgxDlssgFeature{};
    if (initialized_ && api_.D3D12Shutdown) {
      api_.D3D12Shutdown();
      initialized_ = false;
    }
    active_ = false;
  }

  uint32_t multiFrameCountMax() override { return multiFrameCountMax_; }
  NVSDK_NGX_Parameter* capabilities() override { return &capabilities_; }
  bool capabilitiesHostOwned() const override { return true; }

  bool createFeature(ID3D12GraphicsCommandList* list, uint32_t width, uint32_t height,
                      DXGI_FORMAT backbufferFormat, NgxDlssgFeature& out,
                      std::string& error) override {
    out = NgxDlssgFeature{};
    if (!active_) {
      error = "vxessfg: provider xemfg: activate() must run before createFeature()";
      return false;
    }
    if (feature_.handle) {
      error = "vxessfg: provider xemfg: one feature per provider is supported";
      return false;
    }
    // The provider ignores create parameters (its context comes with the first evaluation); the
    // host-owned table is still needed as the per-pass evaluation parameter object.
    std::unique_ptr<HostNgxParameter> params(new HostNgxParameter());
    params->Set(NVSDK_NGX_Parameter_Width, width);
    params->Set(NVSDK_NGX_Parameter_Height, height);
    params->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFormat, unsigned(backbufferFormat));
    void* handle = nullptr;
    const NVSDK_NGX_Result r =
        static_cast<NVSDK_NGX_Result>(api_.D3D12CreateFeature(list, params.get(), &handle));
    if (r != NVSDK_NGX_Result_Success || !handle) {
      error = "vxessfg: provider xemfg: D3D12CreateFeature failed (" + resultText(r) + ")";
      return false;
    }
    feature_.handle = reinterpret_cast<NVSDK_NGX_Handle*>(handle);
    feature_.params = params.release();
    out = feature_;
    return true;
  }

  void releaseFeature(NgxDlssgFeature& feature) override {
    if (feature.handle && api_.D3D12ReleaseFeature) api_.D3D12ReleaseFeature(feature.handle);
    if (feature.params) delete feature.params;
    if (feature_.handle && feature_.handle == feature.handle) feature_ = NgxDlssgFeature{};
    feature = NgxDlssgFeature{};
  }

  NVSDK_NGX_Result evaluate(ID3D12GraphicsCommandList* list, NgxDlssgFeature& feature,
                            NVSDK_NGX_D3D12_DLSSG_Eval_Params& eval,
                            NVSDK_NGX_DLSSG_Opt_Eval_Params& opt) override {
    if (!feature.handle || !feature.params || !api_.D3D12Evaluate) {
      return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    }
    NVSDK_NGX_Parameter* p = feature.params;
    fillEvalOptions(p, opt);
    // The session's motion texture holds pixel displacements and its opt.mvecScale is the NGX
    // normalized 1/size convention; XeSS-FG multiplies the scale into the pixel values, so pass
    // 1.0 for the full-resolution field (motion size == frame size is enforced at init).
    p->Set(NVSDK_NGX_DLSSG_Parameter_MvecScaleX, 1.0f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_MvecScaleY, 1.0f);
    // Only the resources the provider reads. HUDLess/UI/UIAlpha/BDF stay unset (HUDLess would
    // alias the backbuffer and make the provider barrier it from two assumed states); OutputReal
    // stays unset too (the session passes none), which keeps the provider from copying the real
    // frame a second time.
    p->Set(NVSDK_NGX_DLSSG_Parameter_Backbuffer, eval.pBackbuffer);
    p->Set(NVSDK_NGX_DLSSG_Parameter_Depth, eval.pDepth);
    p->Set(NVSDK_NGX_DLSSG_Parameter_MVecs, eval.pMVecs);
    p->Set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolated, eval.pOutputInterpFrame);
    if (eval.pOutputRealFrame) {
      p->Set(NVSDK_NGX_DLSSG_Parameter_OutputReal, eval.pOutputRealFrame);
    }
    const NVSDK_NGX_Result r =
        static_cast<NVSDK_NGX_Result>(api_.D3D12Evaluate(list, feature.handle, p));
    // Fail means no generated frame was available for this index: the provider copied the real
    // frame (the backbuffer) into OutputInterpolated before reporting it, so the pass output is
    // still valid and generation can continue. Report Success and remember the fallback.
    if (r == NVSDK_NGX_Result_Fail) {
      if (logEnabled_ && !fallbackLogged_) {
        fallbackLogged_ = true;
        FGLOG_I("vxessfg", "xemfg: provider returned Fail (no generated frame); output carries the real frame");
      }
      return NVSDK_NGX_Result_Success;
    }
    return r;
  }

 private:
  // Waits for MFGUnlocker's worker to publish its first status JSON, which happens after its
  // XeSS route (InstallImports) has started. Returns false on timeout unless the module was
  // already loaded by another component (then its status file is not ours to observe).
  bool waitForRouteReady(std::string& error) {
    const XeMfgModuleState& state = xemfgModuleState();
    if (state.statusPath.empty()) return true;
    const ULONGLONG deadline = GetTickCount64() + 15000;
    bool logged = false;
    while (GetTickCount64() < deadline) {
      std::ifstream in(state.statusPath, std::ios::binary);
      if (in) {
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        if (text.find("\"xessAvailable\":true") != std::string::npos) return true;
      }
      if (!logged) {
        logged = true;
        if (logEnabled_) FGLOG_I("vxessfg", "xemfg: waiting for MFGUnlocker XeSS route");
      }
      Sleep(50);
    }
    if (state.preloaded) return true;
    error = "vxessfg: provider xemfg: MFGUnlocker XeSS route did not become ready within 15 s";
    return false;
  }

  bool loadModule(const std::wstring& proxyDir, std::string& error) {
    XeMfgModuleState& state = xemfgModuleState();
    std::lock_guard<std::mutex> guard(g_xemfgModuleLock);
    if (!state.attempted) {
      state.attempted = true;
      const wchar_t* relatives[] = {L"\\RTXMFG-XeSS\\MFGUnlocker.dll", L"\\MFGUnlocker.dll",
                                    L"\\xemfg\\MFGUnlocker.dll"};
      std::wstring found;
      for (const wchar_t* rel : relatives) {
        const std::wstring candidate = proxyDir + rel;
        if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
          found = candidate;
          break;
        }
      }
      if (found.empty()) {
        state.error =
            "MFGUnlocker.dll not found in the plugin directory (expected RTXMFG-XeSS\\MFGUnlocker.dll)";
      } else {
        // Tell MFGUnlocker where to publish its status JSON (it reads RTX_MFG_STATUS_PATH at
        // worker start), so activate() can wait for the asynchronously started XeSS route.
        wchar_t tempDir[MAX_PATH] = {};
        const DWORD tempLen = GetTempPathW(MAX_PATH, tempDir);
        if (tempLen > 0 && tempLen < MAX_PATH) {
          state.statusPath = std::wstring(tempDir) + L"vxessfg-xemfg-" +
                             std::to_wstring(GetCurrentProcessId()) + L".status.json";
          DeleteFileW(state.statusPath.c_str());
          SetEnvironmentVariableW(L"RTX_MFG_STATUS_PATH", state.statusPath.c_str());
        }
        state.preloaded = GetModuleHandleW(found.c_str()) != nullptr;
        HMODULE module = LoadLibraryW(found.c_str());
        if (!module) {
          state.error = "LoadLibraryW(MFGUnlocker.dll) failed (error " +
                        std::to_string(static_cast<unsigned long>(GetLastError())) + ")";
        } else {
          using GetApiFn = const XeMfgProviderApi* (*)(uint32_t);
          const GetApiFn getApi =
              reinterpret_cast<GetApiFn>(GetProcAddress(module, "MfgXeMFGProviderGetApi"));
          const XeMfgProviderApi* api = getApi ? getApi(kXeMfgApiVersion) : nullptr;
          if (!getApi) {
            state.error = "MFGUnlocker.dll does not export MfgXeMFGProviderGetApi";
          } else if (!api) {
            state.error = "MFGUnlocker.dll does not provide provider API version 1";
          } else if (api->version != kXeMfgApiVersion || api->size < kXeMfgApiNeeded) {
            state.error = "MFGUnlocker provider API layout mismatch (version " +
                          std::to_string(api->version) + ", size " + std::to_string(api->size) +
                          ", need " + std::to_string(kXeMfgApiNeeded) + ")";
          } else if (!api->D3D12Init || !api->D3D12CreateFeature || !api->D3D12Evaluate ||
                     !api->D3D12ReleaseFeature || !api->D3D12Shutdown) {
            state.error = "MFGUnlocker provider lacks a D3D12 entry point";
          } else {
            state.module = module;
            state.path = found;
            // Copy only what the loaded DLL's ABI actually has: an older MFGUnlocker.dll (size 104)
            // lacks the appended SetOption tail, which must stay null rather than read past it.
            state.api = XeMfgProviderApi{};
            const size_t apiBytes = api->size < sizeof(XeMfgProviderApi) ? api->size
                                                                         : sizeof(XeMfgProviderApi);
            std::memcpy(&state.api, api, apiBytes);
            state.ok = true;
          }
          if (!state.ok) FreeLibrary(module);
        }
      }
    }
    if (!state.ok) {
      error = "vxessfg: provider xemfg: " + state.error;
      return false;
    }
    api_ = state.api;
    modulePath_ = state.path;
    return true;
  }

  XeMfgProviderApi api_{};
  std::wstring modulePath_;
  HostNgxParameter capabilities_;
  ID3D12Device* device_ = nullptr;
  NgxDlssgFeature feature_{};
  uint32_t multiFrameCountMax_ = 1;
  bool logEnabled_ = false;
  bool initialized_ = false;
  bool active_ = false;
  bool fallbackLogged_ = false;
};

}  // namespace

std::unique_ptr<NgxProvider> createXeMfgProvider() {
  return std::unique_ptr<NgxProvider>(new XeMfgProvider());
}

}  // namespace vdlssg
