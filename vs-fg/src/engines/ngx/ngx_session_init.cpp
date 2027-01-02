// NGX/DLSS-G session lifecycle (D3D12 + mfg Vulkan channel): init, shutdown, proxy/preset setup.
// Split out of ngx_session.cpp to keep each translation unit focused; the public singleton and
// generate entry points live in ngx_session.cpp / ngx_generate.cpp.

#include "engines/ngx/ngx_session.h"

#include "d3d12/d3d12_ctx.h"
#include "common/fg_debug_log.h"
#include "common/fg_props.h"
#include "common/color_pack.h"
#include "common/mat4.h"
#include "engines/ngx/ngx_internal.h"
#include "engines/ngx/ngx_session_impl.h"
#include "engines/ngx/ngx_lease.h"
#include "engines/ngx/ngx_provider.h"
#if defined(FG_PLUGIN_VDLSSG)
#include "engines/ngx/sr_session.h"
#endif
#include "nvof/nvof_motion.h"
#include "common/yuv.h"
#include "common/fg_log.h"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers_dlssg.h>
#include <nvsdk_ngx_helpers_dlssg_d3d.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace vdlssg {

namespace {

using Microsoft::WRL::ComPtr;

// The back buffer the feature is created with. XeSS-FG checks this and refuses a float format
// (logged as xefg_feature_refused); 10 bits per channel keeps the float pipeline's precision far
// better than RGBA8 would.
DXGI_FORMAT colorFormatFor(Engine engine, bool residentRgb10) {
  // Experimental: DLSS-G's HDR guidance is RGB10 + HDR10/BT.2100, not FP16. The env switch lets a
  // test compare the two paths without changing the default that the existing pipeline validated.
  // The GPU-resident path asks for it explicitly: its shared mid-buffers are 10-bit UNORM words.
  const bool dlssRgb10 =
      engine == Engine::Dlss && (residentRgb10 || std::getenv("VDLSSG_HDR_RGB10") != nullptr);
  return (engine == Engine::Xess || dlssRgb10) ? DXGI_FORMAT_R10G10B10A2_UNORM
                                               : DXGI_FORMAT_R16G16B16A16_FLOAT;
}

// The proxy is a normal DLL proxy for version.dll; it must be pulled in explicitly before NGX
// initialises, otherwise nothing intercepts the real runtime. Renamed from loadProxy when the
// provider seam went in: it is the Sm86 provider's proxy loader, still a session concern because
// the preset INI and VDLSSG_NO_PROXY diagnostic live here.
bool loadSm86Proxy(const std::wstring& proxyDir, HMODULE& module, std::string& error) {
  const std::wstring dll = proxyDir + L"\\version.dll";
  if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
    error = "proxy version.dll not found in the plugin directory";
    return false;
  }
  // The proxy writes its log next to itself; make sure the folder exists before it starts.
  CreateDirectoryW((proxyDir + L"\\dlssg_sm86").c_str(), nullptr);
  CreateDirectoryW((proxyDir + L"\\dlssg_sm86\\logs").c_str(), nullptr);

  // The proxy forwards everything it does not intercept to the real version.dll and resolves that
  // one through its own module name. A host that already imports version.dll (mpv does) gives it the
  // system copy to chain to; a host that does not (the interop build imports neither) would make the
  // forwarder find itself and jump into its own data. Pulling the system copy in first makes both
  // hosts look the same.
  //
  // Off by default: the preload changes what the proxy finds on its own, and the MPV host that works
  // today already has the system copy. A host without the import opts in with VDLSSG_VERSION_PRELOAD=1.
  const bool preloadSystemVersion =
      std::getenv("VDLSSG_VERSION_PRELOAD") && std::string(std::getenv("VDLSSG_VERSION_PRELOAD")) != "0";
  if (!GetModuleHandleW(L"version.dll") && preloadSystemVersion) {
    HMODULE systemVersion = LoadLibraryExW(L"version.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!systemVersion) {
      error = "could not load the system version.dll that the proxy forwards to";
      return false;
    }
  }

  module = LoadLibraryW(dll.c_str());
  if (!module) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), "LoadLibraryW(version.dll) failed (error %lu)",
                  static_cast<unsigned long>(GetLastError()));
    error = buf;
    return false;
  }
  if (g_logEnabled.load(std::memory_order_relaxed)) {
    // The pack's proxy only installs its hooks in some hosts; knowing whether the module even made
    // it into the process is the first split when it stays silent.
    FGLOG_I("vdlssg", "proxy version.dll loaded at %p (GetFileVersionInfoSizeW=%p)",
                 static_cast<void*>(module),
                 reinterpret_cast<void*>(GetProcAddress(module, "GetFileVersionInfoSizeW")));
  }
  return true;
}

}  // namespace

bool NgxSession::Impl::init(const Config& config, std::string& error) {
  // Resolve the provider kind first: the MfgUnlocker providers bring their own NGX runtime and
  // must not load the sm86 proxy or write the preset INI (that path is Sm86 only). DLSS-G takes
  // sm86/mfg (default sm86); XeSS-FG takes xemfg/sm86 (default xemfg).
  // The Impl's `engine` member is assigned further down; the provider rules must look at the
  // requested engine from the config, otherwise every engine looks like DLSS here.
  const Engine requestedEngine = config.engine;
  providerKind =
      requestedEngine == Engine::Xess ? NgxProviderKind::XeMfg : NgxProviderKind::Sm86;
  if (!config.provider.empty()) {
    if (!parseProviderKind(config.provider, providerKind)) {
      error = std::string("vdlssg: unknown provider \"") + config.provider + "\"";
      return false;
    }
    if (requestedEngine == Engine::Xess && providerKind != NgxProviderKind::XeMfg &&
        providerKind != NgxProviderKind::Sm86) {
      error = std::string("vxessfg: provider \"") + config.provider +
              "\" is not supported for XeSS-FG (use \"xemfg\" or \"sm86\")";
      return false;
    }
    if (requestedEngine == Engine::Dlss && providerKind == NgxProviderKind::XeMfg) {
      error = "vdlssg: provider \"xemfg\" only applies to vxessfg (XeSS-FG)";
      return false;
    }
  }
  const bool mfgProvider =
      requestedEngine == Engine::Dlss && providerKind == NgxProviderKind::MfgUnlocker;
  const bool xemfgProvider =
      requestedEngine == Engine::Xess && providerKind == NgxProviderKind::XeMfg;
  // The mfg provider prefers its Vulkan NGX channel (private VkDevice + CPU frame upload path);
  // VDLSSG_CHANNEL=d3d12 opts back to the D3D12 channel. Other engines and the sm86/xemfg providers
  // stay on D3D12.
  channel = NgxChannel::D3D12;
  if (mfgProvider) {
    const char* channelEnv = std::getenv("VDLSSG_CHANNEL");
    const bool wantD3d12 = channelEnv && (channelEnv[0] == 'd' || channelEnv[0] == 'D');
    channel = wantD3d12 ? NgxChannel::D3D12 : NgxChannel::Vulkan;
  }

  // VDLSSG_ASYNC=0 restores the old submit-and-wait-every-pass shape (output reference).
  const char* asyncEnvValue = std::getenv("VDLSSG_ASYNC");
  asyncEnv = !(asyncEnvValue && *asyncEnvValue && *asyncEnvValue == '0');
  width = config.width;
  height = config.height;
  format = config.format;
  // srWidth/srHeight are the super resolution *target*, never the source. The planes the caller
  // hands in are the clip's own size, which sr_order 0 no longer carries in width/height (fg_create
  // raises those to the target), so fg_create passes it separately as srSrcWidth/srSrcHeight.
  srcWidth = config.srSrcWidth ? config.srSrcWidth : config.width;
  srcHeight = config.srSrcHeight ? config.srSrcHeight : config.height;
  // The session owns one motion texture size for its lifetime, so two clips that disagree on it
  // cannot share the singleton.
  motionWidth = config.motionWidth ? config.motionWidth : config.width;
  motionHeight = config.motionHeight ? config.motionHeight : config.height;
  // The MFGUnlocker XeSS-FG provider rejects a depth/motion size mismatch (its
  // ChooseDepthMotionRects refuses differing extents); fail early with a clear message.
  if (xemfgProvider && (motionWidth != width || motionHeight != height)) {
    error = "vxessfg: provider xemfg: the motion field must be full resolution (motion " +
            std::to_string(motionWidth) + "x" + std::to_string(motionHeight) + " vs frame " +
            std::to_string(width) + "x" + std::to_string(height) + ")";
    return false;
  }
  mvWidth = motionWidth;
  mvHeight = motionHeight;
  camera = config.camera;
  engine = config.engine;
  // The GPU-resident path's shared buffers are 10-bit UNORM words, so the engine's own colour and
  // output textures are created in the matching format; the CPU path keeps RGBA16F.
  rgb10 = config.rgb10Backbuffer;
  motion = config.motion;
  sceneThreshold = config.sceneThreshold;
  duplicateThreshold = config.duplicateThreshold;
  quiet = config.quiet;
  g_logEnabled.store(config.log, std::memory_order_relaxed);
  if (!ngxLeaseClaimSlot(engine, error)) return false;
  if (channel == NgxChannel::Vulkan) return initVulkan(config, error);

  // The preset is not an NGX parameter: the proxy reads it from the pack's INI while it installs and
  // pins it for the rest of the process, so the file has to say what this process wants before
  // version.dll is in memory. The lock stays held through feature creation, the last point the
  // runtime could read the file.
  // Diagnostic switch: leave the sm_86 pack's version.dll out of the process and let the runtime load
  // the driver's own _nvngx/dlssg pair. The pack is what makes DLSS-G run before Ada, so a stock run
  // is expected to fail feature creation; what it tells us is *how* it fails (clean error vs the
  // proxy's .rdata fault), and that is what decides whether a crash lives in the proxy or the runtime.
  const bool stockEngine = std::getenv("VDLSSG_NO_PROXY") != nullptr;
  PresetLock presetLock;
  if (engine == Engine::Dlss && !stockEngine && !mfgProvider) {
    if (!presetLock.acquire(error)) return false;
    preset = applyPreset(config.proxyDir, config.preset, error);
    if (!error.empty()) return false;
    if (config.log) {
      FGLOG_I("vdlssg", "DLSS-G preset %s%s", presetName(preset),
                   config.preset != 0 ? " (written to the engine pack's dlssg_sm86.ini)"
                                      : " (from the engine pack; preset= not given)");
    }
  }

  if (!stockEngine && !mfgProvider && !xemfgProvider &&
      !loadSm86Proxy(config.proxyDir, proxyModule, error)) {
    return false;
  }

  if (stockEngine && config.log) {
    FGLOG_I("vdlssg", "VDLSSG_NO_PROXY: running on the stock engine (no sm_86 pack)");
  }

  ComPtr<IDXGIAdapter1> adapter;
  if (!resolveAdapterLocal(config, adapter, error)) return false;

  gpu.reset(new Gpu());
  gpu->setQuiet(config.quiet);
  // The engine works at the SR target when upscaling (sr_order 0 puts the clip size in srWidth), so
  // the colour texture has to be created at that size -- not at the clip's.
  const uint32_t engineWidth = width;
  const uint32_t engineHeight = height;
  // Pass the resolved sizes: config.motionWidth is 0 when the caller did not supply a motion clip.
  if (!gpu->init(adapter.Get(), engineWidth, engineHeight, motionWidth, motionHeight,
                 colorFormatFor(engine, config.rgb10Backbuffer), error)) {
    return false;
  }
  // sr_order 0: the frame generator works at the target size, so the SR feature has to exist before
  // any pass runs. sr_order 1 leaves width/height at the clip size and the filter upscales after
  // interpolation, so nothing is acquired here.
  // sr_order 0 builds the SR session further down, once this session's device is published: the two
  // must share it (see srPublishDevice), and that is only possible after Gpu exists.
  Config srConfig = config;
  std::string srError;
  if (config.srWidth) {
    // srWidth/srHeight are the *target* (fg_create's `sr` argument). The SR session takes the planes
    // the filter hands in, so its source is the clip size; the engine's own width/height stay the
    // target for sr_order 0 and are untouched by this copy.
    srConfig.width = config.srSrcWidth ? config.srSrcWidth : config.width;
    srConfig.height = config.srSrcHeight ? config.srSrcHeight : config.height;
    srConfig.srSrcWidth = srConfig.width;
    srConfig.srSrcHeight = srConfig.height;
  }

  // DLSS-G returns RGBA16F; when the host wants planar 4:2:0 we can convert on the GPU and read
  // back only the packed YUV buffer, instead of pulling 16.6 MB of half floats over PCIe.
  if (engine == Engine::Dlss && format.isYuv()) {
    // The packed layout is fixed for the session. 8-bit packs four luma samples per uint and is
    // selected for 8-bit sources, or forced for wider sources; 10-bit keeps one sample per 16-bit
    // lane. The output frame still uses the caller's format either way.
    ColorFormat packed = format;
    packed.bits = (config.force8Bit || format.bits <= 8) ? 8 : 10;
    std::string yuvError;
    if (!gpu->enableYuv420(packed, yuvError)) {
      if (config.log) {
        FGLOG_I("vdlssg", "GPU YUV readback disabled: %s", yuvError.c_str());
      }
    } else if (config.log) {
      FGLOG_I("vdlssg", "GPU YUV readback: %d-bit packed, %llu bytes/frame%s",
              gpu->yuvBits(), static_cast<unsigned long long>(gpu->yuv420Bytes()),
              config.force8Bit ? " (forced)" : "");
    }
    // GPU-side YUV upload (VDLSSG_GPU_UPLOAD=1): CPU memcpys the planes to a staging buffer and
    // the GPU converts them into the colour texture (same math as the host yuvRowToRgb).
    if (!format.isYuv() || format.subW != 2 || format.subH != 2) {
      if (config.log) FGLOG_I("vdlssg", "GPU YUV upload: not 4:2:0, keeping the CPU path");
    } else if (!gpu->enableGpuYuvUpload(format, yuvError)) {
      if (config.log) FGLOG_I("vdlssg", "GPU YUV upload disabled: %s", yuvError.c_str());
    } else if (config.log) {
      FGLOG_I("vdlssg", "GPU YUV upload: %llu bytes/frame",
              static_cast<unsigned long long>(gpu->yuvInBytes()));
    }
  }
  gpu->setProfiling(true);

  // Announce this device first: the super resolution session built below borrows it rather than
  // making a second one (see srPublishDevice).
#if defined(FG_PLUGIN_VDLSSG)
  srPublishDevice(gpu->device());
  if (config.srWidth) {
    // Now that the device is known, the SR session can be laid on top of it: one device for both is
    // what lets an upscaled frame reach the engine as a texture it already owns, and it is also what
    // NGX needs -- its CUDA kernel chains are bound per device, and a second device in this process
    // made every SR evaluate fail with NvAPI_D3D12_LaunchCuKernelChain status -1.
    srSession = SrSession::acquire(srConfig, srError);
    if (!srSession) {
      error = srError;
      return false;
    }
    if (!srSession->sharesDevice()) {
      error = "vdlssg: the super resolution session could not use the frame generator's device";
      return false;
    }
    srStreamId = srSession->newStream();
  }
#endif

  // NVOF is only useful on the shared-texture bridge, and only the DLSS engine consumes an
  // external motion field. Auto quietly keeps the zero field when the driver/runtime is absent.
  if (engine == Engine::Dlss && motion != MotionMode::Off) {
    std::unique_ptr<NvOfMotion> nv(new NvOfMotion());
    std::string nvError;
    if (!nv->init(gpu->device(), width, height, 4, nullptr, nvError)) {
      if (motion == MotionMode::Nvof) {
        error = "NVOF: " + nvError;
        return false;
      }
      if (config.log) FGLOG_I("vdlssg", "NVOF disabled: %s", nvError.c_str());
    } else {
      nvof = std::move(nv);
      if (config.log) FGLOG_I("vdlssg", "NVOF enabled (grid 4)");
    }
  }

  // The caller-supplied motion clip overrides the zero plane once a field has been uploaded: every
  // evaluation after that carries a fresh field through recordPreEvaluate(copyMotion).
  if (!fillConstantInputs(*gpu, width, height, error,
                          /*motion=*/config.motion == fg::MotionMode::Off)) {
    return false;
  }

  // The provider seam: capability query + feature create go through it instead of calling
  // ngxLeaseAcquire + NVSDK_NGX_D3D12_GetCapabilityParameters + NGX_D3D12_CREATE_DLSSG inline. The
  // default Sm86 provider performs exactly the calls that used to be here.
  if (mfgProvider || xemfgProvider) {
    // The MFG-Unlocker providers own their runtime selection: no sm86 proxy, no preset INI and
    // no shared NGX lease. Their capability object is host-owned, so only the provider's reported
    // MultiFrameCountMax is used.
    provider = createNgxProvider(providerKind);
    if (!provider) {
      error = std::string("vdlssg: provider ") + providerKindName(providerKind) +
              " is not available in this build";
      return false;
    }
    NgxProviderConfig pc;
    pc.device = gpu->device();
    pc.proxyDir = config.proxyDir;
    pc.log = config.log;
    pc.channel = NgxChannel::D3D12;
    pc.xemfgOptions = config.xemfgOptions;
    if (!provider->activate(pc, error)) return false;
    ngxLease = mfgProvider ? ngxLeaseHandle() : nullptr;
  } else {
    // NGX's process-wide lifetime is the lease, shared with the SR session: this Init is a no-op
    // acquisition when the SR session came up first, and the SR session later adopts this device.
    // The search paths, project id and log sink all live there, so the two paths cannot drift.
    ngxLease = ngxLeaseAcquire(gpu->device(), config.proxyDir, config.log, error);
    if (!ngxLease) return false;
    provider = createNgxProvider(providerKind);
    if (!provider) {
      error = "vdlssg: the NGX provider could not be created";
      return false;
    }
    NgxProviderConfig pc;
    pc.device = gpu->device();
    pc.proxyDir = config.proxyDir;
    pc.log = config.log;
    pc.channel = NgxChannel::D3D12;
    pc.xemfgOptions = config.xemfgOptions;
    if (!provider->activate(pc, error)) return false;
  }

  capsHostOwned = provider && provider->capabilitiesHostOwned();
  if (capsHostOwned) {
    // The provider owns its capability parameter object (host-owned, never destroyed by the
    // runtime's DestroyParameters); the session only reads its max frame count back from it.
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
  } else {
    NVSDK_NGX_Result r = NVSDK_NGX_D3D12_GetCapabilityParameters(&capabilities);
    if (NVSDK_NGX_FAILED(r)) {
      error = describe("GetCapabilityParameters", r);
      return false;
    }
    int maxInterp = 1;
    if (!NVSDK_NGX_FAILED(capabilities->Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax,
                                            &maxInterp)) &&
        maxInterp > 0) {
      multiFrameCountMax = uint32_t(maxInterp);
    } else {
      // The parameter is optional; without it only the plain 2x midpoint is safe to ask for.
      multiFrameCountMax = 1;
    }
    const uint32_t providerMax = provider ? provider->multiFrameCountMax() : 0;
    if (providerMax > 0) multiFrameCountMax = providerMax;
  }

  if (!gpu->begin(error)) return false;
  NgxDlssgFeature createdFeature;
  const bool created = provider->createFeature(gpu->list(), width, height,
                                               colorFormatFor(engine, rgb10), createdFeature, error);
  if (!gpu->endAndWait(error)) return false;
  if (!created || !createdFeature.handle) {
    // 0xbad0000b: the snippet arch check rejected the runtime -- the proxy did not patch
    // dlssg_sm86\runtime\nvngx_dlssg.dll in this process. 0xbad00002: the feature was created on a
    // device the proxy did not patch (see proxyInstallLuid).
    if (config.log) FGLOG_I("vdlssg", "NGX: created=%s", error.c_str());
    if (error.find("0xbad00002") != std::string::npos && !config.adapterAuto) {
      error += ": the sm86 proxy patches one card only, and gpu=" +
               std::to_string(config.adapterIndex) +
               " is not it - drop gpu= to follow the proxy, or try another index";
    }
    return false;
  }
  featureHandle = createdFeature;
  feature = featureHandle.handle;
  params = featureHandle.params;
  if (config.log) FGLOG_I("vdlssg", "NGX: feature created (provider=%s)", providerKindName(providerKind));
  return true;
}
void NgxSession::Impl::shutdown() {
  // Drop any prefetched pass before the feature and the GPU go away. The scheduler's reset
  // already waits the ring slot and calls hostDrain() (Gpu::drain / NgxVkRunner::drain).
  if (gpu || vkRunner) scheduler.reset(*this);
  nextHint.valid = false;
  for (float& v : hintAffineCur) v = 0.0f;
  if (channel == NgxChannel::Vulkan) setMfgVulkanChannelActive(false);
#if defined(FG_PLUGIN_VDLSSG)
  if (srSession) {
    SrSession::release(srSession);
    srSession = nullptr;
  }
#endif
  // Order matters for DLSS-G: the feature owns the snippet's queue state, so it goes before the
  // parameters it was created with (NVIDIA's samples release the feature first).
  if (provider && featureHandle.handle) {
    provider->releaseFeature(featureHandle);
    feature = nullptr;
    params = nullptr;
  } else if (feature) {
    // XeSS-FG and other non-DLSS engines never create a DLSS-G provider feature; keep the direct
    // release for that path.
    NVSDK_NGX_D3D12_ReleaseFeature(feature);
    feature = nullptr;
  }
  if (params) NVSDK_NGX_D3D12_DestroyParameters(params);
  if (capabilities && !capsHostOwned) NVSDK_NGX_D3D12_DestroyParameters(capabilities);
  params = nullptr;
  capabilities = nullptr;
  capsHostOwned = false;
  // Release this session's reference. NGX itself only comes down when the last holder (this
  // generator or a live SR session) lets go, so neither can strand the other's runtime.
  if (provider) {
    provider->deactivate();
    provider.reset();
  }
  // Destroy the private Vulkan device only after the provider's Vulkan Shutdown1 ran on it.
  vkRunner.reset();
  if (ngxLease) {
    ngxLeaseRelease(ngxLease);
    ngxLease = nullptr;
  }
  gpu.reset();
  // The proxy stays loaded on purpose: unloading it while NGX still holds pointers is unsafe,
  // and it is re-used by any later session in the same process.
}

}  // namespace vdlssg
