// NGX/DLSS-G session. The call order mirrors spike/main.cpp, which is proven against the
// dlssg_for_sm86 proxy on an sm_86 card:
//   Init -> GetCapabilityParameters -> AllocateParameters -> CREATE_DLSSG -> two Eval passes.
// Never switch to the static nvsdk_ngx_s.lib: the dynamic loader is what brings the real
// _nvngx.dll in from the DriverStore so the proxy can hook Feature creation.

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

using fg::fromLinear;
using fg::toLinear;
using fg::transferIsHdr;
using fg::YuvCoefficients;
using fg::YuvQuant;
using fg::YuvRowWriter;
using fg::yuvCoefficients;
using fg::yuvQuant;
using fg::yuvRowToRgb;
using fg::yuvStoreSample;
using fg::yuvWriteClamp;

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <emmintrin.h>
#include <wrl/client.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers_dlssg.h>
#include <nvsdk_ngx_helpers_dlssg_d3d.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <thread>
#include <vector>

namespace vdlssg {

namespace {

using Microsoft::WRL::ComPtr;

// The NGX project id and the Init call itself now live in ngx_lease.cpp, which owns the process-wide
// lifetime for both the frame generator and the SR session.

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

// Serialises every GPU and NGX call: VapourSynth may call getFrame from several threads.
NgxSession* g_session = nullptr;
int g_refCount = 0;


void NVSDK_CONV ngxLogCallbackLocal(const char* message, NVSDK_NGX_Logging_Level level,
                                    NVSDK_NGX_Feature source) {
  if (!g_logEnabled.load(std::memory_order_relaxed)) return;
  FGLOG_D("vdlssg", "ngx %s fg=%d: %s",
               level == NVSDK_NGX_LOGGING_LEVEL_VERBOSE ? "V" : "I", int(source), message);
}

}  // namespace

// Serialises every GPU and NGX call: VapourSynth may call getFrame from several threads. Also taken
// by ngx_generate.cpp, so the definition sits at namespace scope.
std::mutex g_lock;

// Trace switch; only when the caller asks for logs (Config::log).
std::atomic<bool> g_logEnabled{false};

std::string describe(const char* stage, NVSDK_NGX_Result result) {
  char buf[256];
  std::snprintf(buf, sizeof(buf), "%s failed (NGX 0x%08x)", stage, static_cast<unsigned>(result));
  return buf;
}

void NVSDK_CONV ngxLogCallback(const char* message, int level, int source) {
  ngxLogCallbackLocal(message, NVSDK_NGX_Logging_Level(level), NVSDK_NGX_Feature(source));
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

bool NgxSession::Impl::init(const Config& config, std::string& error) {
  // Resolve the provider kind first: the MfgUnlocker provider brings its own NGX runtime and must
  // not load the sm86 proxy or write the preset INI (that path is Sm86 only).
  providerKind = NgxProviderKind::Sm86;
  if (engine == Engine::Dlss && !config.provider.empty()) {
    if (!parseProviderKind(config.provider, providerKind)) {
      error = std::string("vdlssg: unknown provider \"") + config.provider + "\"";
      return false;
    }
  }
  const bool mfgProvider = engine == Engine::Dlss && providerKind == NgxProviderKind::MfgUnlocker;
  // The mfg provider prefers its Vulkan NGX channel (private VkDevice + CPU frame upload path);
  // VDLSSG_CHANNEL=d3d12 opts back to the D3D12 channel. Other engines and the sm86 provider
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

  if (!stockEngine && !mfgProvider && !loadSm86Proxy(config.proxyDir, proxyModule, error)) return false;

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
  if (mfgProvider) {
    // The MFG-Unlocker provider owns its own runtime selection: no sm86 proxy, no preset INI and
    // no shared NGX lease. Its capability object is host-owned, so only the provider's reported
    // MultiFrameCountMax is used.
    provider = createNgxProvider(providerKind);
    if (!provider) {
      error = "vdlssg: provider mfg is not available in this build";
      return false;
    }
    NgxProviderConfig pc;
    pc.device = gpu->device();
    pc.proxyDir = config.proxyDir;
    pc.log = config.log;
    pc.channel = NgxChannel::D3D12;
    if (!provider->activate(pc, error)) return false;
    ngxLease = ngxLeaseHandle();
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
  if (config.log) {
    FGLOG_I("vdlssg", "NGX: feature created (provider=%s, channel=vulkan, multiFrameCountMax=%u)",
            providerKindName(providerKind), unsigned(multiFrameCountMax));
  }
  return true;
}

void NgxSession::Impl::shutdown() {
  // Drop any prefetched pass before the feature and the GPU go away. The scheduler's reset
  // already waits the ring slot and calls hostDrain() (Gpu::drain / NgxVkRunner::drain).
  if (gpu || vkRunner) scheduler.reset(*this);
  nextHint.valid = false;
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

namespace {
#if defined(FG_PLUGIN_VDLSSG)
#endif
}  // namespace

// Pass 1 (reset) of a new pair, plus the uploads that belong to the pair: previous frame through SR
// (when it is not already in the colour texture from the previous pair), its motion field, the
// reset pass itself, then the current frame and its motion field, and finally pass 2's first
// in-between is left to hostSubmit. See the legacy block preserved in git history of this file for
// the original inline sequence (commit 6e46614).
bool NgxSession::Impl::hostPreparePair(const fg::HostRequest& req, int slot, std::string& error) {
  bool nextPair = lastPairValid && req.pairIndex == lastPairIndex + 1;
  // A look-ahead pass recorded for this very pair but then retired (mfCount/format mismatch) has
  // already overwritten the colour texture with this pair's current frame, so the "next pair"
  // reuse (the texture still holds this pair's previous frame) is no longer valid: upload the
  // previous frame again and re-run the reset pass on it.
  if (lookaheadSeeded) {
    if (req.pairIndex == lookaheadPairIndex) nextPair = false;
    lookaheadSeeded = false;
    lookaheadPairIndex = -1;
  }
  const bool samePair = pairSeeded && req.pairIndex == seededPairIndex;
  hookNextPair = nextPair;
  hookSamePair = samePair;
  hookMfCount = req.mfCount;
  hookUploadMs = 0.0;
  hookSrMs = 0.0;
  hookSrGpuMs = 0.0;
  resetSlot = -1;
  resetPassPending = false;
  resetEvalMs = resetTotalMs = resetCopyMs = 0.0;

  // mfg provider's Vulkan channel: the runner does the CPU<->GPU staging, reset pass and the
  // per-slot bookkeeping; the scheduler's slot is where its first in-between will be recorded.
  if (vkRunner) {
    if (!vkRunner->preparePair(*provider, featureHandle, *req.prev, *req.cur, hookPrevMv, hookCurMv,
                               *req.format, mvWidth, mvHeight, camera, affinePrev, affineCur, slot,
                               req.streamId, req.pairIndex, error)) {
      return false;
    }
    if (!samePair) pairSeeded = false;
    return true;
  }

#if defined(FG_PLUGIN_VDLSSG)
  const bool upscaling = srSession != nullptr;
#else
  const bool upscaling = false;
#endif
  const ColorFormat& format = *req.format;
  const PlaneView& prev = *req.prev;
  const PlaneView& cur = *req.cur;
  const PlaneView* prevMv = hookPrevMv;
  const PlaneView* curMv = hookCurMv;
  const bool async = asyncRing();
  const bool srReset = !nextPair && !samePair;

  // Two kinds of reuse, both saving an upload: the next pair (the colour texture still holds this
  // pair's previous frame) and another slot of the same pair (it holds `cur`, and the reset pass
  // already seeded the temporal history).
  if (!samePair) {
    // Pass 1: previous frame. It resets the temporal history; its output is thrown away. Its
    // picture is upscaled here too when this is not the pair that pass 2 just left behind
    // (`nextPair`).
    if (!nextPair) {
      const auto t = std::chrono::steady_clock::now();
      GenerateResult upPrev{};
      if (upscaling) {
#if defined(FG_PLUGIN_VDLSSG)
        if (prev.data[0] &&
            !srSession->upload(prev, prevMv, mvWidth, mvHeight, format, error))
          return false;
        if (!upscale(PlaneView{}, format, upPrev, srReset, error)) return false;
#else
        return false;
#endif
      } else if (!uploadColor(*gpu, prev, width, height, format, error, nullptr, srcWidth,
                               srcHeight)) {
        return false;
      }
      hookUploadMs += std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t)
                          .count();
      hookSrMs += upPrev.evaluateMs;
      hookSrGpuMs += upPrev.gpuMs;
      // Same reuse rule as the colour texture: the previous pair's pass 2 left its current
      // frame's motion field in the texture, and that frame is this pair's previous frame.
      if (prevMv && !nextPair) {
        const auto m = std::chrono::steady_clock::now();
        if (!uploadMotion(*gpu, *prevMv, error, nullptr, mvWidth, mvHeight)) return false;
        hookUploadMs += std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - m)
                            .count();
      }
    }
    // The reset pass goes on the slot after the one hostSubmit is about to use: with a two-slot
    // ring the scheduler alternates slots on every hostSubmit and reset is submitted from this
    // hook before the first hostSubmit of the pair, so the other slot is free here.
    const int nextSubmitSlot = (lastHostSubmitSlot + 1) % Gpu::kRingSlots;
    resetSlot = (nextSubmitSlot + 1) % Gpu::kRingSlots;
    if (async) {
      if (!runPass(true, false, !nextPair && !upscaling, prevMv && !nextPair, 1, 1, affinePrev,
                   error, false, resetSlot, true)) {
        return false;
      }
      resetPassPending = true;
    } else {
      if (!runPass(true, false, !nextPair && !upscaling, prevMv && !nextPair, 1, 1, affinePrev,
                   error)) {
        return false;
      }
      const GpuTimings& rt = gpu->timings();
      resetEvalMs += rt.evaluateMs;
      resetTotalMs += rt.totalMs;
      resetCopyMs += rt.copyMs;
    }

    // The current frame. With SR on it goes through the SR session; otherwise it is uploaded.
    // With the ring on this packing runs while pass 1 is on the GPU (its staging stage is the
    // other one, so the copy in flight reads untouched memory).
    const auto t = std::chrono::steady_clock::now();
    if (upscaling) {
#if defined(FG_PLUGIN_VDLSSG)
      if (cur.data[0] && !srSession->upload(cur, curMv, mvWidth, mvHeight, format, error))
        return false;
      GenerateResult upResult{};
      if (!upscale(PlaneView{}, format, upResult, srReset, error)) return false;
      hookSrGpuMs += upResult.gpuMs;
      hookSrMs += upResult.evaluateMs;
#else
      return false;
#endif
    } else if (!uploadColor(*gpu, cur, width, height, format, error, nullptr, srcWidth,
                             srcHeight)) {
      return false;
    }
    hookUploadMs += std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t)
                        .count();
    pairSeeded = false;
  }

  // Pass 2's inputs: the frame generator always uploads its own field, with or without SR.
  // Another slot of the same pair finds both textures already holding this frame.
  if (curMv && !samePair) {
    const auto m = std::chrono::steady_clock::now();
    if (!uploadMotion(*gpu, *curMv, error, nullptr, mvWidth, mvHeight)) return false;
    hookUploadMs += std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - m)
                        .count();
  }
  return true;
}

bool NgxSession::Impl::hostSubmit(uint32_t mfIndex, int slot, std::string& error) {
  if (vkRunner) {
    if (!vkRunner->submitPass(*provider, featureHandle, hookMfCount, mfIndex, slot, camera,
                              affineCur, error)) {
      return false;
    }
    lastHostSubmitSlot = slot;
    return true;
  }
  // With a two-slot ring the prefetched in-between always reuses the reset slot; read the reset
  // pass's timings out before its slot is recorded again (collectResetTimings waits that slot's
  // fence, which beginSlot() would wait for anyway).
  if (!collectResetTimings(slot, error)) return false;
  const bool firstOfPair = !hookSamePair && !pairSeeded;
  const bool copyColor = firstOfPair && !upscalingActive();
  const bool copyMotion = firstOfPair && hookCurMv != nullptr;
  const bool async = asyncRing();
  if (!runPass(false, true, copyColor, copyMotion, hookMfCount, mfIndex, affineCur, error, false,
               slot, async)) {
    return false;
  }
  // The pass's GPU durations are captured by hostWait once the slot's fence is waited (slotPass).
  lastHostSubmitSlot = slot;
  return true;
}

bool NgxSession::Impl::hostWait(int slot, std::string& error) {
  if (vkRunner) {
    bool suppressed = false;
    if (!vkRunner->waitSlot(slot, suppressed, error)) return false;
    slotSuppressed = suppressed;
    slotWaited = true;
    return true;
  }
  if (!gpu->waitSlot(uint32_t(slot), error)) return false;
  // A reset pass submitted earlier on the same queue has completed by now (FIFO): read its
  // timestamps out before its slot is reused by the prefetch that follows.
  if (resetPassPending) {
    gpu->resolveSlot(uint32_t(resetSlot));
    const GpuTimings& rt = gpu->slotTimings(uint32_t(resetSlot));
    resetEvalMs += rt.evaluateMs;
    resetTotalMs += rt.totalMs;
    resetCopyMs += rt.copyMs;
    resetPassPending = false;
  }
  gpu->readColorProbe();
  const bool suppressed = gpu->readDisable(error, uint32_t(slot));
  if (!error.empty()) return false;
  // Remember this pass's GPU durations for hostUnpack (the reset-timing read above may leave
  // Gpu::timings() holding the reset pass instead of the waited one).
  slotPass[slot] = gpu->slotTimings(uint32_t(slot));
  slotSuppressed = suppressed;
  slotWaited = true;
  return true;
}

// The reset pass is submitted asynchronously on `resetSlot`; its slot's timestamp readback is
// overwritten when that slot is recorded again (beginSlot resets its marks). Collect its timings
// when the slot about to be recorded is that slot: beginSlot would wait that pass's fence anyway.
bool NgxSession::Impl::collectResetTimings(int nextSlot, std::string& error) {
  if (!resetPassPending || nextSlot != resetSlot) return true;
  if (!gpu->waitSlot(uint32_t(resetSlot), error)) return false;
  const GpuTimings& rt = gpu->slotTimings(uint32_t(resetSlot));
  resetEvalMs += rt.evaluateMs;
  resetTotalMs += rt.totalMs;
  resetCopyMs += rt.copyMs;
  resetPassPending = false;
  return true;
}

bool NgxSession::Impl::hostUnpack(const fg::HostRequest& req, int slot, GenerateResult& result,
                                  std::string& error) {
  if (vkRunner) {
    // The Vulkan runner has no GPU timestamp queries: report zero device timings so the scheduler
    // falls back to its own wall-clock measurements.
    result.gpuMs = 0.0;
    result.copyMs = 0.0;
    result.suppressed = slotWaited && slotSuppressed && req.mfCount <= 1;
    result.srMs = hookSrMs;
    result.srGpuMs = hookSrGpuMs;
    lastPairIndex = req.pairIndex;
    lastPairValid = true;
    seededPairIndex = req.pairIndex;
    pairSeeded = true;
    if (!result.suppressed) vkRunner->unpackSlot(*req.sink, *req.format, slot);
    hookSrMs = 0.0;
    hookSrGpuMs = 0.0;
    slotWaited = false;
    slotSuppressed = false;
    result.valid = true;
    return true;
  }
  const GpuTimings& wt = slotPass[slot];
  double spent = resetEvalMs + wt.evaluateMs;
  double gpuSpent = resetTotalMs + wt.totalMs;
  double copySpent = resetCopyMs + wt.copyMs;
  result.gpuMs = gpuSpent;
  // The flag is the game's "do not present this frame" hint. Past the first slot of a pair the
  // runtime sets it even though the interpolation texture is written correctly (a slot evaluated
  // on its own matches the mid-sequence result bit for bit), so only the 2x path obeys it.
  result.suppressed = slotWaited && slotSuppressed && req.mfCount <= 1;
  result.copyMs = copySpent;
  // Super resolution runs on its own device, so its cost is reported apart from the engine's:
  // summed into evaluateMs it would look like the frame generator got slower.
  result.srMs = hookSrMs;
  result.srGpuMs = hookSrGpuMs;
  lastPairIndex = req.pairIndex;
  lastPairValid = true;
  seededPairIndex = req.pairIndex;
  pairSeeded = true;
  if (!result.suppressed) {
    if (!readbackColor(*gpu, *req.sink, width, height, *req.format, error)) return false;
  }
  // Reset the per-call accumulators for the next run; timings were consumed above.
  resetEvalMs = resetTotalMs = resetCopyMs = 0.0;
  resetSlot = -1;
  hookSrMs = 0.0;
  hookSrGpuMs = 0.0;
  slotWaited = false;
  slotSuppressed = false;
  result.valid = true;
  return true;
}

void NgxSession::Impl::hostDrain() {
  if (gpu) gpu->drain();
  if (vkRunner) vkRunner->drain();
  resetPassPending = false;
  resetEvalMs = resetTotalMs = resetCopyMs = 0.0;
  resetSlot = -1;
  hookSrMs = 0.0;
  hookSrGpuMs = 0.0;
  slotWaited = false;
  slotSuppressed = false;
  lastHostSubmitSlot = -1;
  // The colour/motion textures may have been overwritten by passes the caller abandoned: forget
  // the pair caches so the next call seeds a fresh pair.
  lastPairIndex = -1;
  lastPairValid = false;
  seededPairIndex = -1;
  pairSeeded = false;
  lookaheadSeeded = false;
  lookaheadPairIndex = -1;
}

// Look-ahead for both channels: the filter sets nextHint when it fetched the source frame of
// pairIndex + 1 as well; the scheduler consumes this pass as pairIndex + 1's first in-between.
bool NgxSession::Impl::hostCanPrefetchNextPair(const fg::HostRequest& req) const {
  if (!vkRunner && !gpu) return false;
  // VDLSSG_VK_NOSPEC (or VDLSSG_LOOKAHEAD=0) disables look-ahead, for A/B verification of the
  // pipelined path on either channel.
  if (const char* v = std::getenv("VDLSSG_LOOKAHEAD"); (v != nullptr && v[0] == '0' && v[1] == '\0') ||
                                                        std::getenv("VDLSSG_VK_NOSPEC") != nullptr) {
    return false;
  }
  if (!nextHint.valid || nextHint.streamId != req.streamId ||
      nextHint.pairIndex != req.pairIndex + 1) {
    return false;
  }
  // Camera mode 2/3 needs the look-ahead frame's own motion field to fit its affine.
  if (camera >= 2 && !nextHint.hasMv) return false;
  if (vkRunner) return true;
  // D3D12 ring: the look-ahead command list records the next pair's reset pass and its first
  // in-between on one slot, which needs the asynchronous ring (super resolution, sr_order 0, and
  // VDLSSG_ASYNC=0 keep the synchronous shape).
  if (!asyncRing()) return false;
  if (!nextHint.cur.data[0]) return false;
  // A stream that carries motion fields must hand in the look-ahead frame's field too; otherwise
  // the motion texture would keep this pair's field and the next pair would interpolate with the
  // wrong vectors.
  if (nextHint.hasMv != (hookCurMv != nullptr)) return false;
  return true;
}

bool NgxSession::Impl::hostPrefetchNextPair(const fg::HostRequest& req, int slot,
                                            std::string& error) {
  const float* nextAffine = camera >= 2 ? hintAffineCur : affineCur;
  if (vkRunner) {
    return vkRunner->prefetchNextPair(
        *provider, featureHandle, nextHint.cur, nextHint.hasMv ? &nextHint.mv : nullptr,
        *req.format, mvWidth, mvHeight, camera, affineCur, nextAffine, req.mfCount, req.streamId,
        req.pairIndex + 1, slot, error);
  }
  if (!gpu) {
    error = "vdlssg: no engine session for look-ahead prefetch";
    return false;
  }
  // The reset pass of this pair may be sitting on `slot`: its timings have to be read out before
  // the look-ahead command list reuses the slot's query readback.
  if (!collectResetTimings(slot, error)) return false;
  // Stage the next pair's current frame and motion field the same way hostPreparePair stages its
  // own pair. Its previous frame is this pair's current frame, which the colour texture holds.
  const auto tUpload = std::chrono::steady_clock::now();
  if (!uploadColor(*gpu, nextHint.cur, width, height, *req.format, error, nullptr, srcWidth,
                   srcHeight)) {
    return false;
  }
  if (nextHint.hasMv && !uploadMotion(*gpu, nextHint.mv, error, nullptr, mvWidth, mvHeight)) {
    return false;
  }
  hookUploadMs += std::chrono::duration<double, std::milli>(
                      std::chrono::steady_clock::now() - tUpload)
                      .count();
  // Reset pass of the next pair (on this pair's current frame) + its first in-between in one
  // command list on the prefetch slot.
  if (!runLookaheadPair(req.mfCount, affineCur, nextAffine, nextHint.hasMv, slot, error)) {
    return false;
  }
  hookMfCount = req.mfCount;
  hookSamePair = false;
  lookaheadSeeded = true;
  lookaheadPairIndex = req.pairIndex + 1;
  return true;
}

bool NgxSession::Impl::upscalingActive() const {
#if defined(FG_PLUGIN_VDLSSG)
  return srSession != nullptr;
#else
  return false;
#endif
}

bool NgxSession::Impl::asyncRing() const {
  // sr_order 0: the SR session's hand-off records on slot 0 through begin(), so the ring stays
  // off while super resolution is active.
  if (upscalingActive()) return false;
  return asyncEnv;
}

bool NgxSession::Impl::recordPass(bool reset, bool captureOutput, bool copyColor, bool copyMotion,
                                  uint32_t mfCount, uint32_t mfIndex, const float* cameraAffine,
                                  std::string& error, bool captureTexture) {
  const auto tRec = std::chrono::steady_clock::now();
  gpu->recordDisableReset();
  // recordPreEvaluate no longer refreshes the colour texture by itself (the super resolution pass
  // writes that texture directly), so a pass whose picture came in through uploadColor has to put it
  // on the texture here. Without this the engine keeps interpolating whatever the texture held --
  // an untouched (black) colour texture, which is what made every generated frame flat black.
  // Callers that fill the colour texture themselves (recordConvertInput on the shared-texture
  // bridge, borrowSrOutput for sr_order 0) leave copyColor false.
  if (copyColor) gpu->recordUploadColor();
  gpu->recordColorProbe();
  gpu->recordPreEvaluate(copyColor, copyMotion);

  NVSDK_NGX_DLSSG_Opt_Eval_Params opt{};
  buildEvalOptions(opt, width, height, reset, camera, cameraAffine);
  // The RGB10 HDR experiment uses the official HDR colour-buffer path. The default FP16 path keeps
  // the flag off: it is scRGB-like linear light, and turning this on changes the runtime's program
  // selection even though our pixel values are already linear.
  if (std::getenv("VDLSSG_HDR_RGB10") || rgb10) opt.colorBuffersHDR = true;
  // The engine's textures are width x height; the field may be coarser (a half-size estimator joins
  // in through uploadMotion). The runtime sizes these subrects from the textures themselves, so it
  // has to be told the field's extent or it falls back to the full render size and rejects it.
  opt.mvecsSubrectSize = {motionWidth, motionHeight};  opt.backbufferSubrectSize = {width, height};
  // No UAV barrier here: the engine binds motion_ as a shader resource, and at this point it is in
  // NON_PIXEL_SHADER_RESOURCE. A UAV barrier on a non-UAV resource makes the list fail Close with
  // 0x80070057. The runtime orders its own reads; copyUploadToTexture retires its write with a
  // transition to NON_PIXEL_SHADER_RESOURCE, so the texture is ready to bind as-is.
  // Splits the pair into mfCount equal time slots; mfIndex picks which interpolated frame this
  // pass produces (1-based). The runtime derives the position from the index alone, so one
  // index per evaluation always lands where it would mid-sequence.
  opt.multiFrameCount = mfCount;
  opt.multiFrameIndex = mfIndex;

  NVSDK_NGX_D3D12_DLSSG_Eval_Params eval{};
  eval.pBackbuffer = eval.pHudless = gpu->colorTexture();
  eval.pDepth = gpu->depthTexture();
  eval.pMVecs = gpu->motionTexture();
  // Every pass needs a real output target, including the reset pass whose result is discarded.
  eval.pOutputInterpFrame = gpu->outputTexture();
  eval.pOutputDisableInterpolation = gpu->disableTexture();

  // The provider path keeps its parameters in a host-owned object (the provider frees nothing);
  // the Sm86 path still sets the key on the runtime parameter object the runtime allocated.
  if (provider && provider->kind() == NgxProviderKind::MfgUnlocker) {
    featureHandle.params->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, frameId++);
  } else {
    params->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, frameId++);
  }
  const auto tEval = std::chrono::steady_clock::now();
  const NVSDK_NGX_Result r =
      provider ? provider->evaluate(gpu->list(), featureHandle, eval, opt)
               : NGX_D3D12_EVALUATE_DLSSG(gpu->list(), feature, params, &eval, &opt);
  const auto tEvalEnd = std::chrono::steady_clock::now();
  gpu->recordEvaluated();
  if (captureOutput) {
    if (captureTexture) {
      gpu->recordConvertOutput();
    } else {
      gpu->recordPostEvaluate();
    }
  }
  gpu->recordDisableReadback();
  const auto tSync = std::chrono::steady_clock::now();
  const auto msBetween = [](std::chrono::steady_clock::time_point a,
                            std::chrono::steady_clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
  };
  passRecMs = msBetween(tRec, tEval);
  passEvalMs = msBetween(tEval, tEvalEnd);
  passPostMs = msBetween(tEvalEnd, tSync);
  if (NVSDK_NGX_FAILED(r)) {
    error = describe("EvaluateDlssg", r);
    return false;
  }
  return true;
}

// Look-ahead for the D3D12 ring: the next pair's reset pass and its first in-between share one
// command list on `slot` (the scheduler's prefetched slot), so no reset fence is waited in between.
// Both passes write the slot's timestamp queries; the pair pass's marks land last and are what the
// slot reports.
bool NgxSession::Impl::runLookaheadPair(uint32_t mfCount, const float* affineForReset,
                                        const float* affineForPair, bool copyMotion, int slot,
                                        std::string& error) {
  const uint32_t ringSlot = uint32_t(slot);
  if (!gpu->beginSlot(ringSlot, error)) return false;
  // Reset pass: re-initialises the temporal history on this pair's previous frame (the colour and
  // motion textures already hold it from the previous pair) without touching the staged upload.
  if (!recordPass(true, false, false, false, 1, 1, affineForReset, error, false)) return false;
  // First in-between: copies the staged next frame (and motion field) into the textures, then
  // evaluates mfIndex 1.
  if (!recordPass(false, true, true, copyMotion, mfCount, 1, affineForPair, error, false)) {
    return false;
  }
  return gpu->submit(error);
}

bool NgxSession::Impl::runPass(bool reset, bool captureOutput, bool copyColor, bool copyMotion,
                               uint32_t mfCount, uint32_t mfIndex, const float* cameraAffine,
                               std::string& error, bool captureTexture, int slot, bool async) {
  const uint32_t ringSlot = slot < 0 ? 0u : uint32_t(slot);
  if (slot < 0) async = false;
  if (!gpu->beginSlot(ringSlot, error)) return false;
  if (!recordPass(reset, captureOutput, copyColor, copyMotion, mfCount, mfIndex, cameraAffine,
                  error, captureTexture)) {
    return false;
  }
  const auto tSync = std::chrono::steady_clock::now();
  if (!gpu->submit(error)) return false;
  if (!async) {
    if (!gpu->waitSlot(ringSlot, error)) return false;
    gpu->readColorProbe();
    passSyncMs = std::chrono::duration<double, std::milli>(
                     std::chrono::steady_clock::now() - tSync)
                     .count();
    passGpuEvalMs = gpu->timings().evaluateMs;
    passGpuTotalMs = gpu->timings().totalMs;
  } else {
    // Timings of a deferred pass are resolved when its fence is waited (Gpu::slotTimings).
    passSyncMs = 0.0;
    passGpuEvalMs = 0.0;
    passGpuTotalMs = 0.0;
  }
  return true;
}

NgxSession::NgxSession() : impl_(new Impl()) {}
NgxSession::~NgxSession() { impl_->shutdown(); }

uint32_t NgxSession::width() const { return impl_->width; }
uint32_t NgxSession::height() const { return impl_->height; }

NgxSession* NgxSession::acquire(const Config& config, std::string& error) {
  std::lock_guard<std::mutex> guard(g_lock);
  if (g_session) {
    const uint32_t mvW = config.motionWidth ? config.motionWidth : config.width;
    const uint32_t mvH = config.motionHeight ? config.motionHeight : config.height;
    // The proxy pinned one preset when this process loaded it; another value would need a restart.
    if (config.preset != 0 && g_session->impl_->preset != config.preset) {
      error = std::string("vdlssg: the DLSS-G preset is fixed for the process (pinned ") +
              presetName(g_session->impl_->preset) + "), but this filter asked for " +
              presetName(config.preset) + "; restart with a single preset";
      return nullptr;
    }
    if (g_refCount > 0 && g_session->impl_->rgb10 != config.rgb10Backbuffer) {
      // One feature per process, and its colour model is baked into the texture formats at create
      // time: a resident filter (10-bit UNORM back buffer) and a CPU filter (RGBA16F) cannot share
      // it, and the second one would otherwise silently write into the wrong layout.
      error = std::string("vdlssg: this process already runs DLSS-G with the ") +
              (g_session->impl_->rgb10 ? "10-bit (GPU-resident)" : "float (CPU)") +
              " back buffer; a filter that needs the other one has to run in its own process";
      return nullptr;
    }
    if (g_session->impl_->width == config.width && g_session->impl_->height == config.height &&
        g_session->impl_->motionWidth == mvW && g_session->impl_->motionHeight == mvH &&
        g_session->impl_->engine == config.engine &&
        g_session->impl_->format.sameLayout(config.format)) {
      // Per-call knobs are not part of the shape: take the new filter's values so a kept session
      // follows the script it is now serving (they are read on every generate, under this lock).
      g_session->impl_->camera = config.camera;
      g_session->impl_->motion = config.motion;
      // ABI 5 thresholds: mpv keeps the session across a filter reconfiguration, so a new desc must
      // reach the kept session as well, not just the one that created it.
      g_session->impl_->sceneThreshold = config.sceneThreshold;
      g_session->impl_->duplicateThreshold = config.duplicateThreshold;
      g_session->impl_->quiet = config.quiet;
      ++g_refCount;
      return g_session;
    }
    if (g_refCount > 0) {
      error = "vdlssg: only one frame size, pixel layout and engine per process is supported "
              "(restart with a single size)";
      return nullptr;
    }
    // An idle session from an earlier filter (mpv keeps it across a seek) and this filter asks for a
    // different shape: rebuild it, which is what the process did on every seek before the session
    // was kept.
    delete g_session;
    g_session = nullptr;
  }
  std::unique_ptr<NgxSession> session(new NgxSession());
  if (!session->impl_->init(config, error)) return nullptr;
  g_session = session.release();
  g_refCount = 1;
  return g_session;
}

void NgxSession::release(NgxSession* session, bool keep) {
  if (!session) return;
  std::lock_guard<std::mutex> guard(g_lock);
  if (session != g_session) return;
  if (--g_refCount > 0) return;
  // 原生桥传 keep=false：close 之后滤镜不会再要会话，宿主 D3D11 设备也马上要销毁，
  // 这时保留 D3D12 设备会让 proxy 在退出阶段碰到失效的共享资源（sm86_backend 崩溃）。
  if (!keep || !fg::keepSessionAcrossFilters()) {
    g_session = nullptr;
    delete session;
  }
}

uint64_t NgxSession::newStream() {
  std::lock_guard<std::mutex> guard(g_lock);
  return ++impl_->nextStreamId;
}

ID3D12Device* NgxSession::device() const {
  return impl_->gpu ? impl_->gpu->device() : nullptr;
}

ID3D12CommandQueue* NgxSession::queue() const {
  return impl_->gpu ? impl_->gpu->queue() : nullptr;
}

void NgxSession::resetHistory() {
  std::lock_guard<std::mutex> guard(g_lock);
  Impl& s = *impl_;
  // Wait out / drop whatever the scheduler still holds, then forget the pair caches. The Vulkan
  // channel's prefetched submission and texture-pair record go with them (hostDrain -> drain).
  if (s.gpu || s.vkRunner) s.scheduler.reset(s);
  s.nextHint.valid = false;
  s.lastPairIndex = -1;
  s.lastPairValid = false;
  s.seededPairIndex = -1;
  s.pairSeeded = false;
  s.lastHostSubmitSlot = -1;
}

void NgxSession::setNextPairHint(uint64_t streamId, int64_t pairIndex, const fg::PlaneView* cur,
                                 const fg::PlaneView* mv) {
  std::lock_guard<std::mutex> guard(g_lock);
  Impl& s = *impl_;
  if ((!s.vkRunner && !s.gpu) || !cur) {
    s.nextHint.valid = false;
    return;
  }
  s.nextHint.valid = true;
  s.nextHint.streamId = streamId;
  s.nextHint.pairIndex = pairIndex;
  s.nextHint.cur = *cur;
  s.nextHint.hasMv = mv != nullptr;
  if (mv) s.nextHint.mv = *mv;
}

void NgxSession::releaseSharedResources() {
  std::lock_guard<std::mutex> guard(g_lock);
  if (impl_->gpu) impl_->gpu->dropSharedResources();
}


}  // namespace vdlssg
