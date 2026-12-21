#include "engines/ngx/sr_session.h"
#include "engines/ngx/ngx_session.h"

#include "d3d12/d3d12_ctx.h"
#include "engines/ngx/ngx_internal.h"
#include "engines/ngx/ngx_lease.h"
#include "engines/ngx/sr_ini.h"
#include "common/vtrace.h"
#include "common/fg_log.h"

#include <d3d12.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers_d3d.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>

namespace vdlssg {
namespace {

using Microsoft::WRL::ComPtr;

// Serialises every GPU and NGX call, the same way the frame generator does: VapourSynth may call
// getFrame from several threads, and one feature handle cannot be evaluated twice at once.
std::mutex g_srLock;
SrSession* g_srSession = nullptr;
int g_srRefCount = 0;
// True while the session is kept across filters (keepSessionAcrossFilters) with nobody using it:
// the next acquire() may reuse it as it is, and a preset change may destroy it.
bool g_srIdle = false;

// ------------------------------------------------------------------ process-wide NGX lifetime
//
// NGX itself is process-wide and can only be initialised once, so the lifetime lives in ngx_lease
// and is shared with the frame generator (ngx_session.cpp). Two independent "am I initialised"
// flags was the bug: the frame generator's shutdown switched NGX off under a live SR session, and
// an SR session that initialised first made the frame generator's Init fail outright.


// The backend reads [SuperResolution] Mode on the first SR evaluation, not while the proxy loads:
// restoring the ini right after LoadLibraryW made every run fall back to NVIDIA's kernels (measured
// with VDLSSG_SR_MODE unset: no sr_family/sr_kernel_set in the log and the output matched the FP16
// path bit for bit). The raised value therefore stays in the file until the first successful
// evaluation, and srRestoreIniMode() runs there.
std::wstring g_srIniPendingPath;
// The ini is byte text ("Mode=M-INT8"); keep it as std::string end to end, a wstring
// round-trip only truncates non-ASCII on the way back.
std::string g_srIniPendingPrevious;

std::string describe(const char* stage, NVSDK_NGX_Result result) {
  char buf[256];
  std::snprintf(buf, sizeof(buf), "%s failed (NGX 0x%08x)", stage, static_cast<unsigned>(result));
  return buf;
}

// True when a failed result is one the SDK itself defines. The runtime can also end an evaluation
// with a code of its own (see the retry in evaluateUploaded); those carry a value the SDK's enum
// never names, which is how the two are told apart.
bool isSdkFailure(NVSDK_NGX_Result result) {
  constexpr unsigned kFirst = 1;  // NVSDK_NGX_Result_FAIL_FeatureNotSupported
  constexpr unsigned kLast = 18;  // NVSDK_NGX_Result_FAIL_NotImplemented
  const unsigned offset = static_cast<unsigned>(result) & 0xFFFFFu;
  return offset >= kFirst && offset <= kLast;
}



// The SR texture family, as the shared plane transfer helpers expect it.
SrTarget srTargetOn() {
  SrTarget target;
  target.on = true;
  return target;
}

}  // namespace

// ------------------------------------------------------------------ process-wide NGX lifetime

void* srInitNgx(ID3D12Device* device, const std::wstring& proxyDir, bool log, std::string& error) {
  return ngxLeaseAcquire(device, proxyDir, log, error);
}

void srLoadProxy(const std::wstring& proxyDir, bool log) {
  // The frame generator's DLL is what installs the vendor runtime (it is a proxy for the game's
  // version.dll). Without it NGX only finds the driver's own snippets -- and the DLSS SR one is
  // typically not published there, so SuperSampling.Available comes back 0. Load it before the SR
  // Init; if it is absent, Init still runs against whatever the driver offers.
  // Only skip when this pack's proxy is already loaded. GetModuleHandleW(L"version.dll") matches
  // the system version.dll that VapourSynth/Python preload by basename, so it skipped the backend
  // proxy entirely -- and with it the sm86 INT8 SR kernels. Same-basename DLLs from different
  // paths load as separate modules, so the full path is the correct check.
  const std::wstring path = proxyDir + L"\\version.dll";
  if (GetModuleHandleW(path.c_str())) return;
  if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
    if (log) FGLOG_E("vdlssg sr", "%ls not found, using the driver's snippets", path.c_str());
    return;
  }
  // The backend only intercepts SR when its ini asks for it, and that file is read when the proxy
  // loads. Off hands the runtime to its own family choice, which rejects an LDR frame on this GPU
  // with 0xbad00005 (docs/sr-capability-2026-11-30.md), so the plugin writes Bundled -- the pack's
  // shaping, NVIDIA's kernels -- before the load and puts the file back afterwards.
  const std::wstring ini = proxyDir + L"\\dlssg_sm86.ini";
  srRecoverIniMode(ini, log);
  const std::string previous = srRaiseIniMode(ini);
  const HMODULE proxy = LoadLibraryW(path.c_str());
  // Keep the raised mode until the first evaluation: the backend reads the ini there, not here, so
  // restoring now would hand SR back to NVIDIA's kernels. srRestoreIniMode() runs in evaluateUploaded.
  if (!previous.empty()) {
    g_srIniPendingPath = ini;
    g_srIniPendingPrevious = previous;
  }
  if (log) {
    FGLOG_I("vdlssg sr", "proxy %ls %s (ini mode was %s)", path.c_str(),
                 proxy ? "loaded" : "failed", previous.empty() ? "unchanged" : previous.c_str());
  }
  if (proxy == nullptr) {
    if (log) FGLOG_E("vdlssg sr", "loading %ls failed (%lu)", path.c_str(), GetLastError());
  }
}

void srShutdownNgx(void* lease) { ngxLeaseRelease(lease); }

bool srNgxReady() { return ngxLeaseReady(); }

void srPublishDevice(ID3D12Device* device) { ngxLeasePublishDevice(device); }

ID3D12Device* srSharedDevice() { return ngxLeaseDevice(); }

// ------------------------------------------------------------------ SrSession

struct SrSession::Impl {
  std::unique_ptr<Gpu> gpu;
  NVSDK_NGX_Parameter* params = nullptr;
  NVSDK_NGX_Handle* feature = nullptr;
  // Set when this session built on the frame generator's device instead of making its own; only
  // then do the two share textures (see the hand-off in runBridgeUpscale).
  bool deviceShared = false;

  uint32_t width = 0;
  uint32_t height = 0;
  // The [SuperResolution] preset the ini held when this session was built ('K' / 'M' / 'L').
  // Part of the acquire() key: another letter needs another feature, the proxy reads the pack's ini
  // only while it loads.
  char presetLetter = 0;
  // Geometry of the planes the caller uploads. The frame generator sets these to the clip's size,
  // which with sr_order 0 is smaller than width/height (the engine's size).
  uint32_t srcWidth = 0;
  uint32_t srcHeight = 0;
  uint32_t outWidth = 0;
  uint32_t outHeight = 0;
  ColorFormat format;
  int camera = 0;
  bool log = false;
  // One reference on the process-wide NGX core (ngx_lease.h); null before init and after shutdown.
  // Held for as long as the feature exists, so a frame generator that shares it is not torn down
  // underneath this session.
  void* ngxLease = nullptr;

  // One temporal history per stream. A new stream (a new clip, after a seek) drops it, so a new
  // shot is not blended into the previous one.
  uint64_t cacheStreamId = 0;
  uint64_t nextStreamId = 0;
  uint64_t hostStreamId = 0;  // the frame being generated by generate(), for readback()
  uint32_t sourceFrames = 0;  // drives the Halton sequence; a seek must not replay a pattern

  // This frame's camera description, computed by evaluate() and consumed by evaluateUploaded().
  float jitterX = 0.0f;
  float jitterY = 0.0f;

  // DLSS's own sharpening, handed to every evaluation. 0 leaves the runtime's default.
  float sharpness = 0.0f;

  bool init(const fg::Config& config, std::string& error);
  void shutdown();

  // Allocates the eval parameters and creates the SR feature on the session's Gpu (one command list,
  // submitted and waited). Kept separate because the repro variants create it at different points.
  bool srCreateFeature(NVSDK_NGX_Handle*& created, NVSDK_NGX_Parameter*& evalParams,
                       std::string& error);

  void touchStream(uint64_t streamId, bool& reset);

  // Evaluate the frame already uploaded into srIn_ / srMotion_. `gpu->begin()` is already open.
  bool evaluateUploaded(bool reset, GenerateResult& result, std::string& error);
  // One attempt at uploading and evaluating. The runtime can pause an evaluation and ask to be called
  // again; evaluate() retries through this, and only the first attempt uploads the planes.
  bool runEvaluate(const PlaneView& src, const PlaneView* mv, uint32_t fieldWidth,
                   uint32_t fieldHeight, bool reset, bool firstAttempt, GenerateResult& result,
                   std::string& error);
};

bool SrSession::Impl::init(const fg::Config& config, std::string& error) {
  width = config.width;
  height = config.height;
  // The frame generator hands the clip's own frames, so they arrive at the clip's size while the
  // SR input texture is this session's `width` x `height`. sr_order 0 puts the engine at the target,
  // and srSrcWidth then names the clip size instead: the planes walked here are the clip's.
  srcWidth = config.srSrcWidth ? config.srSrcWidth : config.width;
  srcHeight = config.srSrcHeight ? config.srSrcHeight : config.height;
  outWidth = config.srWidth ? config.srWidth : config.width;
  outHeight = config.srHeight ? config.srHeight : config.height;
  format = config.format;
  camera = config.camera;
  log = config.log;
  presetLetter = config.srPreset;

  if (outWidth < width || outHeight < height) {
    error = "vdlssg sr: the SR target " + std::to_string(outWidth) + "x" +
            std::to_string(outHeight) + " is smaller than the source " + std::to_string(width) +
            "x" + std::to_string(height) + "; super resolution only upscales";
    return false;
  }
  if (format.isYuv()) {
    // DLSS SR consumes float colour; the shared helpers convert YUV on the way in, but the reverse
    // direction (SR output back to YUV planes) is not implemented yet.
    error = "vdlssg sr: only RGBS sources are supported";
    return false;
  }

  IUnknown* rawAdapter = nullptr;
  if (!resolveAdapter(config, &rawAdapter, error)) return false;
  ComPtr<IDXGIAdapter1> adapter;
  adapter.Attach(static_cast<IDXGIAdapter1*>(rawAdapter));  // dxgi1_2.h declares the interface
  // The GPU session is created at the source size, like the frame generator's, and the SR family is
  // laid on top of it: srIn_/srDepth_/srMotion_ take the source size, srOut_ the target size.
  // The device is the frame generator's whenever that session is up: NGX binds its CUDA kernel
  // chains per device, and a second device in the same process made every evaluate fail with
  // NvAPI_D3D12_LaunchCuKernelChain status -1 (docs/sr-performance.md). So a device of its own is
  // only made when this session is the first one in the process AND nothing is shared with it.
  const auto clockInit = std::chrono::steady_clock::now();
  gpu.reset(new Gpu());
  ID3D12Device* shared = srSharedDevice();
  // DLAA (target == source) releases its source-size upload family through the resample path, and
  // that path corrupts the heap when it runs on the frame generator's device: measured 0xC0000374
  // in this process and inside srprobe, while a device of the SR session's own is clean. It is the
  // shared-device-only case below, so DLAA always makes its own device and only evicts the frame
  // generator's when that one has not published it yet (see the shutdown of the old session).
  const bool srAtSource = outWidth == width && outHeight == height;
  // The queue is a DIRECT one, like the standalone probe: NGX's kernel chain launch rejects a
  // compute queue on this driver with nvapi status -1.
  const auto makeOwnGpu = [&] {
    return gpu->init(adapter.Get(), width, height, width, height,
                     DXGI_FORMAT_R16G16B16A16_FLOAT, error, D3D12_COMMAND_LIST_TYPE_DIRECT);
  };
  // The proxy is what installs the vendor runtime and tells the backend that this process wants SR,
  // so it is always loaded before NGX is initialised -- never after, as VDLSSG_SR_VARIANT=1 once
  // tried: a device created ahead of the load changed nothing and the ini had to be raised too late.
  // The preset goes in first: srLoadProxy() writes it into the pack's ini, which the proxy reads as
  // it loads, so this session's feature is built for the letter the caller asked for.
  srSetPreset(config.srPreset);
  srLoadProxy(config.proxyDir, config.log);
  const bool ok = shared && !srAtSource
                      ? gpu->initShared(shared, width, height, width, height,
                                        DXGI_FORMAT_R16G16B16A16_FLOAT, error,
                                        D3D12_COMMAND_LIST_TYPE_DIRECT)
                      : makeOwnGpu();
  if (!ok) return false;
  deviceShared = shared != nullptr && !srAtSource;
  gpu->setProfiling(true);

  if (!gpu->enableSuperResolution(width, height, outWidth, outHeight, error)) return false;

  // Init timing matters: NGX loads its kernel set lazily on the first capability query, and the
  // filter measures its own start-up with the session's clock, so the log can tell the two apart.
  if (log) {
    FGLOG_I("vdlssg sr", "device %s in %.1f ms",
                 deviceShared ? "shared with the frame generator"
                              : "created for the SR session",
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                           clockInit)
                     .count());
  }

  // The lease is the process-wide NGX lifetime shared with the frame generator: taking it here means
  // a generator that is still running keeps NGX up for this session, and a generator that starts
  // later finds NGX already initialised on the same device instead of failing its own Init.
  ngxLease = ngxLeaseAcquire(gpu->device(), config.proxyDir, config.log, error);
  if (!ngxLease) return false;
  NVSDK_NGX_Handle* createdFeature = nullptr;
  if (!srCreateFeature(createdFeature, params, error)) return false;
  feature = createdFeature;

  // Neutral constant inputs for the SR pass: the same command list that carries the first upload must
  // also carry the depth/motion fill, so endAndWait here rather than leave them to the next pass.
  {
    if (!gpu->begin(error)) return false;
    gpu->recordSrConstantInputs();
    if (!gpu->endAndWait(error)) return false;
  }

  NVSDK_NGX_Parameter* capabilities = nullptr;
  NVSDK_NGX_Result r = NVSDK_NGX_D3D12_GetCapabilityParameters(&capabilities);
  if (NVSDK_NGX_FAILED(r) || !capabilities) {
    error = describe("GetCapabilityParameters", r);
    return false;
  }
  int available = 0;
  const NVSDK_NGX_Result capResult =
      capabilities->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available);
  if (NVSDK_NGX_FAILED(capResult) || available == 0) {
    // The error code itself is the diagnostic the driver leaves behind; report it instead of a
    // bare "not available".
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "vdlssg sr: DLSS super resolution is not available on this GPU/driver "
                  "(SuperSampling.Available=0, code 0x%08x); check the driver version and that "
                  "the DLSS runtime is installed in the plugin directory",
                  static_cast<unsigned>(capResult));
    NVSDK_NGX_D3D12_DestroyParameters(capabilities);
    error = buf;
    return false;
  }
  NVSDK_NGX_D3D12_DestroyParameters(capabilities);

  if (log) {
    FGLOG_I("vdlssg sr", "DLSS SR ready: %ux%u -> %ux%u, camera=%d", width, height,
                 outWidth, outHeight, camera);
  }
  return true;
}

bool SrSession::Impl::srCreateFeature(NVSDK_NGX_Handle*& created, NVSDK_NGX_Parameter*& evalParams,
                                      std::string& error) {
  NVSDK_NGX_Result r = NVSDK_NGX_D3D12_AllocateParameters(&evalParams);
  if (NVSDK_NGX_FAILED(r) || !evalParams) {
    error = describe("AllocateParameters", r);
    return false;
  }
  if (!gpu) {
    // The variant that creates the feature before the SR textures still needs a device; the caller
    // only reaches this path once the Gpu exists.
    error = "vdlssg sr: the SR feature needs a device";
    return false;
  }

  // The quality value is a hint about the upscale ratio; it is normally the widest tier (MaxPerf,
  // what the probe validated) and the declared target size decides what actually comes back. At the
  // render resolution itself the runtime is only reached through the DLAA tier: MaxPerf at a ratio of
  // 1.0 makes it keep working on a picture larger than the target, and the process dies on free.
  NVSDK_NGX_DLSS_Create_Params create{};
  create.Feature.InWidth = width;
  create.Feature.InHeight = height;
  create.Feature.InTargetWidth = outWidth;
  create.Feature.InTargetHeight = outHeight;
  create.Feature.InPerfQualityValue = width == outWidth && height == outHeight
                                          ? NVSDK_NGX_PerfQuality_Value_DLAA
                                          : NVSDK_NGX_PerfQuality_Value_MaxPerf;
  // The pack's INT8 cubins cover only the HDR + low-resolution-motion family
  // (int8_mvlo_hdr_res_hdr_sm_86); the LDR family is refused by design. Declaring both flags is what
  // routes the frame to that cubin set instead of the runtime's own kernels (see
  // docs/sr-capability-2026-11-30.md and the srprobe experiment). IsHDR also tells the runtime the
  // colour is linear, which the caller must present; MVLowRes must match how the motion texture is fed.
  create.InFeatureCreateFlags =
      NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
  create.InEnableOutputSubrects = false;

  if (!gpu->begin(error)) return false;
  r = NGX_D3D12_CREATE_DLSS_EXT(gpu->list(), 1, 1, &created, evalParams, &create);
  if (!gpu->endAndWait(error)) return false;
  if (NVSDK_NGX_FAILED(r) || !created) {
    error = describe("CreateDlssSrFeature", r);
    return false;
  }
  params = evalParams;
  return true;
}

void SrSession::Impl::shutdown() {
  if (feature) {
    NVSDK_NGX_D3D12_ReleaseFeature(feature);
    feature = nullptr;
  }
  if (params) {
    NVSDK_NGX_D3D12_DestroyParameters(params);
    params = nullptr;
  }
  if (ngxLease) {
    ngxLeaseRelease(ngxLease);
    ngxLease = nullptr;
  }
  gpu.reset();
  // 引擎包的 ini 还停在 srRaiseIniMode 写的 INT8 上（要等首次评估成功才恢复）。
  // 会话在评估前就被关（SR 建链失败、或用户不再跑 SR）时在这里补恢复，否则文件被永久改写。
  if (!g_srIniPendingPath.empty()) {
    srRestoreIniMode(g_srIniPendingPath, g_srIniPendingPrevious);
    g_srIniPendingPath.clear();
    g_srIniPendingPrevious.clear();
  }
}

bool SrSession::Impl::evaluateUploaded(bool reset, GenerateResult& result, std::string& error) {
  const auto clockNow = [] { return std::chrono::steady_clock::now(); };
  const auto sinceMs = [](std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
  };
  const auto wallStart = clockNow();

  NVSDK_NGX_D3D12_DLSS_Eval_Params eval{};
  eval.Feature.pInColor = gpu->srInTexture();
  eval.Feature.pInOutput = gpu->srOutTexture();
  eval.Feature.InSharpness = sharpness;
  eval.pInDepth = gpu->srDepthTexture();
  eval.pInMotionVectors = gpu->srMotionTexture();
  // Jitter only applies with a real camera: the recorded pattern is meaningless without a
  // projection that resamples.
  eval.InJitterOffsetX = jitterX;
  eval.InJitterOffsetY = jitterY;
  eval.InReset = reset ? 1 : 0;
  eval.InMVScaleX = 1.0f;
  eval.InMVScaleY = 1.0f;
  eval.InPreExposure = 1.0f;
  // A zero subrect makes the runtime treat the frame as a dynamic-resolution subrect and reject
  // the evaluation, so it always names the full input.
  eval.InRenderSubrectDimensions.Width = width;
  eval.InRenderSubrectDimensions.Height = height;

  const auto tEval = clockNow();
  // DLAA: the runtime runs at the render resolution, so its output is already the picture's size and
  // nothing is thrown away. (Asking for a scale of 1.0 as well trips an internal check of the runtime
  // and ends the process on free, measured on this pack.)
  if (outWidth == width && outHeight == height) params->Set("DLSS.Render.Preset.DLAA", 1);
  // The header helper (NGX_D3D12_EVALUATE_DLSS_EXT -> EvaluateFeature_C) is what srprobe validates
  // with on this pack. An earlier attempt to reach the runtime through the reference-callback
  // export resolved to the NGX core's own generic path instead, which is where the CUDA kernel
  // chain launch failed with nvapi status -1; on a mismatch compare against srprobe.cpp, not this.
  const NVSDK_NGX_Result r = NGX_D3D12_EVALUATE_DLSS_EXT(gpu->list(), feature, params, &eval);
  params->Set("DLSS.Render.Preset.DLAA", 0);
  const auto tEvalEnd = clockNow();
  // A result outside the SDK's own enum (0xBAD00007 .. 0xBAD0001F) is the runtime asking to be called
  // again: it paused the evaluation instead of failing and left the command list open, so `r` names
  // no failure the SDK knows -- only the frame generator's feature reports this, and only when it
  // runs short of a resource mid-evaluation. Treating it as a plain failure is what produced
  // "Close failed (0x80070057)": the list was closed while the evaluation still owned it.
  if (NVSDK_NGX_FAILED(r) && !isSdkFailure(r)) {
    result = GenerateResult{};
    result.interrupted = true;
    result.evaluateMs = std::chrono::duration<double, std::milli>(tEvalEnd - tEval).count();
    result.wallMs = sinceMs(wallStart);
    return true;
  }
  if (NVSDK_NGX_FAILED(r)) {
    error = describe("EvaluateDlssSr", r);
    return false;
  }
  gpu->recordEvaluated();

  // The first successful evaluation is when the backend read [SuperResolution] Mode; now put the
  // pack's own value back (see g_srIniPendingPath), so INT8 routing is not left behind in the file.
  if (!g_srIniPendingPath.empty()) {
    srRestoreIniMode(g_srIniPendingPath, g_srIniPendingPrevious);
    g_srIniPendingPath.clear();
    g_srIniPendingPrevious.clear();
  }
  result = GenerateResult{};
  // Set here, not by the caller: this result only ever means "the SR pass produced a frame in
  // srOut_", and the frame generator reads that as its cue to hand this session's motion field down.
  result.valid = true;
  result.evaluateMs = std::chrono::duration<double, std::milli>(tEvalEnd - tEval).count();
  result.gpuMs = gpu->timings().totalMs;
  result.wallMs = sinceMs(wallStart);
  return true;
}

void SrSession::Impl::touchStream(uint64_t streamId, bool& reset) {
  // A new stream is a new shot: the previous clip's history must not be blended into it, and the
  // caller's reset flag is the same signal for a seek inside one stream.
  if (streamId != cacheStreamId) {
    cacheStreamId = streamId;
    reset = true;
  }
}

SrSession::SrSession() : impl_(new Impl()) {}
SrSession::~SrSession() { impl_->shutdown(); }

bool srHasLiveSession() {
  std::lock_guard<std::mutex> guard(g_srLock);
  return g_srSession != nullptr;
}

// The session is a process-wide singleton released under g_srLock, so its destruction also happens
// there; a plain delete from a caller would race with acquire() on another filter's thread.
void SrSession::operator delete(void* p) { std::free(p); }

SrSession* SrSession::acquire(const fg::Config& config, std::string& error) {
  std::lock_guard<std::mutex> guard(g_srLock);
  if (mfgVulkanChannelActive()) {
    error = "vdlssg: DLSS super resolution (sr_order=1/DLAA) is not supported while the mfg Vulkan "
            "channel is active";
    return nullptr;
  }
  const uint32_t outW = config.srWidth ? config.srWidth : config.width;
  const uint32_t outH = config.srHeight ? config.srHeight : config.height;
  // The preset lives in the engine pack's ini and is read by the proxy while it loads, so a session
  // built for another letter cannot be nudged: it has to be rebuilt. The key therefore includes it,
  // which is what lets a filter rebuild (menu change / seek) switch K / M / L without restarting.
  const char preset = config.srPreset;
  if (g_srSession && g_srIdle && g_srSession->impl_->presetLetter != preset) {
    // Idle, and for another engine-pack preset: destroy it so the lines below rebuild.
    delete g_srSession;
    g_srSession = nullptr;
    g_srIdle = false;
  }
  if (g_srSession && g_srIdle) {
    // An idle session from an earlier filter that matches this one: hand it out again.
    Impl& s = *g_srSession->impl_;
    s.camera = config.camera;
    s.log = config.log;
    ++g_srRefCount;
    g_srIdle = false;
    return g_srSession;
  }
  if (g_srSession) {
    Impl& s = *g_srSession->impl_;
    if (s.width == config.width && s.height == config.height && s.outWidth == outW &&
        s.outHeight == outH && s.format.sameLayout(config.format) &&
        s.presetLetter == preset) {
      // Per-call knobs follow the filter that is now being served (they are read per evaluate).
      s.camera = config.camera;
      s.log = config.log;
      ++g_srRefCount;
      return g_srSession;
    }
    if (g_srRefCount > 0) {
      error = "vdlssg sr: only one source size, target size and pixel layout per process is "
              "supported (restart with a single configuration)";
      return nullptr;
    }
    // An idle session from an earlier filter: rebuild it, which is what happens on every seek
    // otherwise.
    delete g_srSession;
    g_srSession = nullptr;
  }
  std::unique_ptr<SrSession> session(new SrSession());
  if (!session->impl_->init(config, error)) return nullptr;
  session->impl_->sharpness = config.sharpness;
  g_srSession = session.release();
  g_srRefCount = 1;
  return g_srSession;
}

// DLAA is the same feature at the input size: the texture family is the source's, and the only knob
// left is sharpness. The filter names its own target geometry, so nothing has to be pinned here --
// acquire() already keys on (source, target, layout), and "target == source" is exactly the DLAA
// case. Sharing one implementation keeps a session reusable across the SR / DLAA switch of the same
// clip instead of tearing it down and rebuilding on every filter change.
SrSession* SrSession::acquireDlaa(const fg::Config& config, float sharpness, std::string& error) {
  SrSession* session = acquire(config, error);
  if (!session) return nullptr;
  std::lock_guard<std::mutex> guard(g_srLock);
  session->impl_->sharpness = sharpness;
  return session;
}

char SrSession::srPreset() const { return impl_->presetLetter; }

void SrSession::release(SrSession* session) {
  if (!session) return;
  std::lock_guard<std::mutex> guard(g_srLock);
  if (session != g_srSession) return;
  if (g_srRefCount > 0) --g_srRefCount;
  if (g_srRefCount > 0) return;
  if (!fg::keepSessionAcrossFilters()) {
    g_srSession = nullptr;
    delete session;
  } else {
    // Kept for the next filter: mark it idle so acquire() can reuse it without rebuilding, and so a
    // preset change may safely destroy it.
    g_srIdle = true;
  }
}

// Idle session out, on purpose: a different [SuperResolution] preset cannot be applied to a live
// feature, so the caller drops it and lets the next acquire() rebuild against the new ini value.
// g_srRefCount is 0 here, otherwise it would not be idle.
void SrSession::reset() {
  std::lock_guard<std::mutex> guard(g_srLock);
  if (!g_srSession || g_srRefCount > 0) return;
  delete g_srSession;
  g_srSession = nullptr;
  g_srIdle = false;
}

uint64_t SrSession::newStream() {
  std::lock_guard<std::mutex> guard(g_srLock);
  return ++impl_->nextStreamId;
}

uint32_t SrSession::inWidth() const { return impl_->width; }
uint32_t SrSession::inHeight() const { return impl_->height; }
uint32_t SrSession::outWidth() const { return impl_->outWidth; }
uint32_t SrSession::outHeight() const { return impl_->outHeight; }

bool SrSession::evaluate(const PlaneView& src, const PlaneView* mv, uint32_t mvWidth,
                         uint32_t mvHeight, uint64_t streamId, bool reset, const ColorFormat& fmt,
                         fg::GenerateResult& result, std::string& error) {
  std::lock_guard<std::mutex> guard(g_srLock);
  Impl& s = *impl_;
  if (!s.feature) {
    error = "vdlssg sr: the DLSS super resolution feature is not available";
    return false;
  }
  s.touchStream(streamId, reset);
  s.format = fmt;
  s.hostStreamId = streamId;

  // The field must be running before the runtime is called: a runtime that is paused mid-evaluation
  // holds the list open and has already started its own GPU work, so nothing else can be recorded
  // after it. Retrying means calling back into it with the list exactly as it left it.
  for (uint32_t attempt = 0; attempt < 8; ++attempt) {
    const uint32_t fieldWidth = mvWidth ? mvWidth : (s.srcWidth ? s.srcWidth : s.width);
    const uint32_t fieldHeight = mvHeight ? mvHeight : (s.srcWidth ? s.srcHeight : s.height);
    const bool firstAttempt = attempt == 0;
    if (!s.runEvaluate(src, mv, fieldWidth, fieldHeight, reset, firstAttempt, result, error))
      return false;
    if (!result.interrupted) return true;
    // The planes are already in srIn_/srMotion_ (the first attempt put them there); everything the
    // runtime recorded stays recorded. Only the call itself is repeated.
    reset = false;
  }
  error = "vdlssg sr: the evaluation kept interrupting itself";
  return false;
}

bool SrSession::Impl::runEvaluate(const PlaneView& src, const PlaneView* mv, uint32_t fieldWidth,
                                  uint32_t fieldHeight, bool reset, bool firstAttempt,
                                  fg::GenerateResult& result, std::string& error) {
  const auto clockNow = [] { return std::chrono::steady_clock::now(); };
  const auto sinceMs = [](std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
  };
  const auto wallStart = clockNow();

  // 打点：一整段 SR（上传 → 推理 → 结束等待）记成一条区间，进调试器的"VS 超分"组。
  // 参数只在构造时取一次，耗时由 Span 的析构补上。
  char srArgs[96];
  std::snprintf(srArgs, sizeof(srArgs), "{\"w\":%u,\"h\":%u,\"cam\":%d,\"reset\":%d}",
                width, height, camera, reset ? 1 : 0);
  const vtrace::Span srSpan("sr", "sr", srArgs);

  if (firstAttempt) {
    if (!gpu->begin(error)) return false;
    // Two ways in: a host that called begin() itself hands over planes already in the colour texture,
    // and one that did not hands over the planes to upload. `src.data[0] == nullptr` says which,
    // because a caller that has a frame always has its pixels.
    if (src.data[0]) {
      const SrTarget target = srTargetOn();
      if (!uploadColor(*gpu, src, width, height, format, error, &target, srcWidth, srcHeight))
        return false;
      if (mv && !uploadMotion(*gpu, *mv, error, &target, fieldWidth, fieldHeight)) return false;
      // The uploads above only wrote CPU-mapped staging buffers. Copy them onto the SR textures now,
      // while the list is open, or the runtime samples an all-zero colour plane. The shared-device
      // path (PlaneView{}) skips this: there `recordConvertInput` already wrote srIn_ on the GPU.
      gpu->recordSrInputsFromUploads();
    }
    if (!gpu->endAndWait(error)) return false;
    // The pre-evaluate pass just closed the list; evaluateUploaded records into the list itself, so it
    // needs a fresh one. (The upload pass above opened it; endAndWait closed it again.)
    if (!gpu->begin(error)) return false;
  }
  const double uploadMs = firstAttempt ? sinceMs(wallStart) : 0.0;

  // Camera mode 2/3 fits the frame's own motion field into a global affine and jitters with Halton;
  // mode 0/1 leaves both neutral, which the runtime reads as a static, unjittered camera.
  float affine[6] = {0, 0, 0, 0, 0, 0};
  SrCameraParams cam{};
  if (camera >= 2 && mv) fitGlobalAffine(*mv, fieldWidth, fieldHeight, width, height, affine);
  buildSrCamera(camera, width, height, affine, cam);
  jitterX = cam.jitterX;
  jitterY = cam.jitterY;
  if (camera >= 2 && firstAttempt) haltonJitter(int(sourceFrames++), jitterX, jitterY);

  // Never leave the stream marking a frame that failed: a later readback would then pull whatever
  // the previous pass left in the target.
  hostStreamId = 0;
  if (!evaluateUploaded(reset, result, error)) {
    // The runtime left the command list open on failure; closing it here keeps the next begin() from
    // inheriting a half-recorded list. Its own text is kept, since endAndWait only fails on the list.
    std::string closeError;
    gpu->endAndWait(closeError);
    return false;
  }
  result.uploadMs = uploadMs;
  result.wallMs += sinceMs(wallStart);
  if (result.interrupted) {
    // The list stays open: the runtime wants the identical call again to finish what it started.
    // SR must not insert its own barrier here: srIn_ is bound as the runtime's sampled input (NPSR),
    // and a UAV barrier on a non-UAV resource makes the command list invalid on Close (0x80070057).
    // The runtime retires its own writes; the next attempt re-evaluates against the same texture.
    return true;
  }
  if (!gpu->endAndWait(error)) return false;
  hostStreamId = cacheStreamId;
  return true;
}

bool SrSession::readback(const PlaneSink& out, uint64_t streamId, const ColorFormat& format,
                         fg::GenerateResult& result, std::string& error) {
  std::lock_guard<std::mutex> guard(g_srLock);
  Impl& s = *impl_;
  // 打点：SR 回读（GPU 拷贝 + 解包到宿主平面），与推理分开看才知道卡在哪一段。
  const vtrace::Span rbSpan("sr", "readback");
  // Polling a frame the host did not evaluate is a script error, not something to paper over with a
  // stale picture.
  if (streamId != s.hostStreamId) {
    error = "vdlssg sr: no frame was evaluated for this stream";
    return false;
  }
  const auto t = std::chrono::steady_clock::now();
  // The upscaled frame lives in srOut_. The view path (upscale-only, sr_order 1 generated frames)
  // has no frame-generator session to borrow it from, so copy it into the readback heap on the GPU
  // before the host unpacks it. The shared-device path never reaches readback() — it hands srOut_
  // straight to the generator's color_ and reads back through the engine's own output.
  if (!s.gpu->begin(error)) return false;
  s.gpu->recordSrOutputProbe();
  if (!s.gpu->endAndWait(error)) return false;
  const SrTarget target = srTargetOn();
  if (!readbackColor(*s.gpu, out, s.outWidth, s.outHeight, format, error, &target)) return false;
  result.readbackMs =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
  result.wallMs += result.readbackMs;
  return true;
}

Gpu* SrSession::gpu() { return impl_->gpu.get(); }

bool SrSession::sharesDevice() const {
  std::lock_guard<std::mutex> guard(g_srLock);
  const Impl& s = *impl_;
  return s.gpu && s.deviceShared;
}

ID3D12Resource* SrSession::inputTexture() const {
  std::lock_guard<std::mutex> guard(g_srLock);
  return impl_->gpu ? impl_->gpu->srInputTexture() : nullptr;
}

ID3D12Resource* SrSession::outputTexture() const {
  std::lock_guard<std::mutex> guard(g_srLock);
  return impl_->gpu ? impl_->gpu->srOutputTexture() : nullptr;
}

bool SrSession::upload(const PlaneView& src, const PlaneView* mv, uint32_t mvWidth,
                       uint32_t mvHeight, const ColorFormat& format, std::string& error) {
  std::lock_guard<std::mutex> guard(g_srLock);
  Impl& s = *impl_;
  if (!s.feature) {
    error = "vdlssg sr: the DLSS super resolution feature is not available";
    return false;
  }
  // The pixels go into this session's textures, not the frame generator's: the two sessions sit on
  // separate devices and only the SR one owns srIn_/srMotion_.
  const SrTarget target = srTargetOn();
  s.format = format;
  const uint32_t fieldWidth = mvWidth ? mvWidth : (s.srcWidth ? s.srcWidth : s.width);
  const uint32_t fieldHeight = mvHeight ? mvHeight : (s.srcWidth ? s.srcHeight : s.height);
  if (src.data[0] &&
      !uploadColor(*s.gpu, src, s.width, s.height, format, error, &target, s.srcWidth, s.srcHeight)) {
    return false;
  }
  if (mv && !uploadMotion(*s.gpu, *mv, error, &target, fieldWidth, fieldHeight)) return false;
  return true;
}

}  // namespace vdlssg
