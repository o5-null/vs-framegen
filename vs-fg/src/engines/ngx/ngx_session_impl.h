// The DLSS-G/XeSS-FG session's private state: shared by ngx_session.cpp (singleton/locking),
// ngx_session_init.cpp (init/shutdown), ngx_session_host.cpp (scheduler hooks),
// ngx_session_pass.cpp (D3D12 pass recording) and ngx_generate.cpp (generate entry points).
// Not part of the public header -- only these translation units see it.
#pragma once
#include "engines/ngx/ngx_session.h"
#include "d3d12/d3d12_ctx.h"
#include "common/fg_debug_log.h"
#include "common/fg_props.h"
#include "common/color_pack.h"
#include "common/mat4.h"
#include "engines/ngx/ngx_internal.h"
#include "engines/ngx/ngx_lease.h"
#include "engines/ngx/ngx_provider.h"
#include "engines/ngx/mfg/ngx_vk_runner.h"
#include "engines/ngx/sr_session.h"
#include "common/cpu_schedule.h"
#include "nvof/nvof_motion.h"
#include "common/yuv.h"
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

// Serialises every GPU and NGX call: VapourSynth may call getFrame from several threads. Shared
// with ngx_generate.cpp, which takes it around each entry point.
extern std::mutex g_lock;

// "stage failed (NGX 0x...)" -- used by both translation units in logged errors.
std::string describe(const char* stage, NVSDK_NGX_Result result);
#if defined(FG_PLUGIN_VDLSSG)
// Super resolution over the zero-copy bridge. The host's shared texture becomes the engine's colour
// texture, gets upscaled by the SR session, and the result is copied back into that colour texture
// so the engine pass that follows interpolates an upscaled picture. Declared here and defined after
// Impl, because it drives a session that Impl owns.
struct Impl;
bool runBridgeUpscale(NgxSession::Impl& s, void* shared, const ColorFormat& format,
                      GenerateResult& srResult, std::string& error);
#else
struct Impl;
#endif

struct NgxSession::Impl : fg::HostSession {
  std::unique_ptr<Gpu> gpu;
  // mfg provider's Vulkan channel (VDLSSG_CHANNEL=vulkan): owns the private VkDevice and the
  // CPU<->GPU staging bridge. Null on the D3D12 channel; gpu is null when this is set.
  std::unique_ptr<NgxVkRunner> vkRunner;
  NgxChannel channel = NgxChannel::D3D12;
  std::unique_ptr<NvOfMotion> nvof;
  MotionMode motion = MotionMode::Off;
  HMODULE proxyModule = nullptr;
  Engine engine = Engine::Dlss;
  NVSDK_NGX_Parameter* capabilities = nullptr;
  // NGX provider selection: "sm86" (default for vdlssg, historical dlssg_for_sm86 version.dll
  // proxy) / "mfg" (MFG-Unlocker style provider) for vdlssg; "xemfg" (default for vxessfg,
  // MFGUnlocker.dll XeSS-FG provider) / "sm86" (stock XeSS-FG pack) for vxessfg. Resolved in
  // init() from config.provider or the VDLSSG_PROVIDER / VXESSFG_PROVIDER environment variable.
  std::unique_ptr<NgxProvider> provider;
  NgxProviderKind providerKind = NgxProviderKind::Sm86;
  // True when capabilities points at a provider-owned parameter object (MfgUnlocker/XeMfg): the
  // session must not destroy it via NVSDK_NGX_D3D12_DestroyParameters.
  bool capsHostOwned = false;
  // The created DLSS-G feature's parameters; owned by the feature, mirrored here for the per-pass
  // BackbufferFrameID update. The NGX handle itself lives inside featureHandle.
  NVSDK_NGX_Parameter* params = nullptr;
  NgxDlssgFeature featureHandle;
  // Kept for the existing feature-null checks and the resident path's s.feature access.
  NVSDK_NGX_Handle* feature = nullptr;
  uint32_t width = 0;
  uint32_t height = 0;
  // The size of the frames the caller hands in. The same as width/height except with sr_order 0,
  // where the engine runs at the target and the clip stays at its own size; the SR upload needs the
  // planes' geometry to walk them.
  uint32_t srcWidth = 0;
  uint32_t srcHeight = 0;
  // Pixel layout the caller hands in and expects back (RGBS or planar YUV). Only the layout part is
  // fixed per session; the colour encoding arrives with each generate() call, read from the source
  // frame's own properties.
  ColorFormat format;
  uint32_t motionWidth = 0;
  uint32_t motionHeight = 0;
  // Geometry of the planes the filter hands in for the motion texture. Same as motionWidth/Height
  // unless the caller resamples them on the way in (sr_order 0: the field is the clip's while the
  // engine runs at the target).
  uint32_t mvWidth = 0;
  uint32_t mvHeight = 0;
  unsigned long long frameId = 0;
  // Split of the last runPass wall time: recording the command list on the CPU, then submitting it
  // and waiting for the fence. The gap between the two tells whether a pass is GPU-bound or paying
  // submit-and-wait overhead.
  double passRecMs = 0.0;
  double passEvalMs = 0.0;
  double passPostMs = 0.0;
  double passSyncMs = 0.0;
  // GPU-side spans the same pass reported through its timestamp queries.
  double passGpuEvalMs = 0.0;
  double passGpuTotalMs = 0.0;
  // Pair whose current frame still sits in the colour texture, or -1 when unknown. Frames are
  // usually generated in order, so pass 1 of the next pair needs no upload at all.
  int64_t lastPairIndex = -1;
  bool lastPairValid = false;
  // Pair whose reset pass already ran and whose current frame sits in the colour texture: the
  // remaining slots of that pair only need their own pass 2.
  int64_t seededPairIndex = -1;
  bool pairSeeded = false;
  // ABI 5 settings from the bridge desc; 0 disables the corresponding check.
  float sceneThreshold = 0.10f;
  float duplicateThreshold = 0.0f;
  bool quiet = false;
  // Which filter instance's frames the two caches above belong to. The session is process-wide,
  // so a second clip would otherwise inherit the first clip's "pair 0 already seeded" state and
  // skip its own reset pass.
  uint64_t cacheStreamId = 0;
  uint64_t nextStreamId = 0;
  // DLSSG.MultiFrameCountMax reported by the runtime; indexes above it are rejected up front.
  uint32_t multiFrameCountMax = 0;
  // Camera description handed to every pass, and the per-pass global motion fitted from the field
  // belonging to that pass's frame (identity = all zeros when unset or when the fit fails).
  int camera = 0;
  // DLSS-G preset the engine pack was left at when this process loaded the proxy (1 = A, 3 = C,
  // 0 = the pack had no Preset key). Fixed for the process, so a second filter must match it.
  int preset = 0;
  // The colour model of this session: the engine's colour/output textures are R10G10B10A2 when the
  // GPU-resident path owns them, RGBA16F otherwise (see colorFormatFor).
  bool rgb10 = false;
  // Reference on the process-wide NGX lifetime (ngx_lease.h). The lease, not this session, decides
  // when NGX is shut down, so a live SR session keeps the runtime up for this generator and vice
  // versa. Null until init() takes it and after shutdown() drops it.
  void* ngxLease = nullptr;
  float affinePrev[6] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
  float affineCur[6] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
  // sr_order 0: every frame that reaches DLSS-G is upscaled first, so this generator's textures are
  // created at the target size by then. The SR session is acquired in init() and released in
  // shutdown(); it stays null when super resolution is off or when sr_order 1 leaves the upscale to
  // the filter's own pass.
#if defined(FG_PLUGIN_VDLSSG)
  SrSession* srSession = nullptr;
#endif
  uint64_t srStreamId = 0;

  // sr_order 0 only: run the SR evaluation for a frame the host already uploaded into the SR
  // session's own textures. The upscaled picture stays on the GPU, in the SR output texture, which
  // the frame generator's colour texture is filled from afterwards (Gpu::recordColorToPassColor).
  // `src` is empty by design: the upload happened one step earlier, next to the motion field, so the
  // pixels were still where the caller had them.
  bool upscale(const fg::PlaneView& src, const ColorFormat& fmt, GenerateResult& srResult, bool reset,
               std::string& error);
  // One attempt at the hand-off above. The runtime can stop in the middle of its evaluation (it
  // reports an interruption) and the caller re-runs it; everything else goes through upscale().
  bool upscaleOnce(const fg::PlaneView& src, const ColorFormat& fmt, GenerateResult& srResult,
                   bool reset, std::string& error);

  // CPU generate() host scheduler state (guarded by g_lock): the shared HostScheduler decides when
  // a pair is prepared, which in-between is prefetched and when to wait. The fields below are what
  // the hooks serve; batching (generateTextures/generateTexturesMulti) and the resident path do not
  // use the scheduler, they read/write the pair caches above directly.
  fg::HostScheduler scheduler;
  // Reset pass of the pair currently being prepared (pair start only; -1 when none). It is
  // submitted from hostPreparePair without waiting and its timings are collected before the slot
  // is reused -- with a two-slot ring the prefetched in-between always reuses it, and beginSlot()
  // would overwrite the slot's timestamp query readback.
  int resetSlot = -1;
  bool resetPassPending = false;
  double resetEvalMs = 0.0;
  double resetTotalMs = 0.0;
  double resetCopyMs = 0.0;
  // Last slot hostSubmit was given (scheduler alternates 0,1); picks the reset slot below.
  int lastHostSubmitSlot = -1;
  // Per-generate() inputs the hooks need: the motion fields only live in HostRequest's caller for
  // the duration of the call, and the reset pass (in hostPreparePair) needs them. Valid until
  // scheduler.run() returns.
  const PlaneView* hookPrevMv = nullptr;
  const PlaneView* hookCurMv = nullptr;
  // Look-ahead hint for the pipelined mfg Vulkan channel: the source frame that is the current
  // frame of pair `pairIndex` (the pair after the request's pair) and its motion field, set by the
  // filter before generate(). Labelled with stream and pair so a call interleaved from another
  // frame thread never uses the wrong frame; consumed (cleared) by the matching generate().
  struct NextHint {
    bool valid = false;
    uint64_t streamId = 0;
    int64_t pairIndex = -1;
    bool hasMv = false;
    PlaneView cur{};
    PlaneView mv{};
  } nextHint;
  // Camera affine of the look-ahead frame (fitted from nextHint.mv when camera >= 2).
  float hintAffineCur[6] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
  // Pair the scheduler hooks are preparing (set by hostPreparePair from the pair caches before the
  // hooks clear them) and the request fields hostSubmit needs.
  bool hookNextPair = false;
  bool hookSamePair = false;
  uint32_t hookMfCount = 1;
  // Timing accumulators for the current scheduler.run() call.
  double hookUploadMs = 0.0;
  double hookSrMs = 0.0;
  double hookSrGpuMs = 0.0;
  // hostWait leaves the waited slot's suppression flag here for hostUnpack.
  bool slotSuppressed = false;
  bool slotWaited = false;
  // hostPreparePair/hostSubmit/hostWait/hostUnpack/hostDrain: fg::HostSession hooks (CPU path).
  // The Vulkan channel serves the same hooks from NgxVkRunner (the runner is its per-slot engine).
  bool hostPreparePair(const fg::HostRequest& req, int slot, std::string& error) override;
  bool hostSubmit(uint32_t mfIndex, int slot, std::string& error) override;
  bool hostWait(int slot, std::string& error) override;
  bool hostUnpack(const fg::HostRequest& req, int slot, GenerateResult& result,
                  std::string& error) override;
  void hostDrain() override;
  // Reads the async reset pass's GPU timings out before its slot (nextSlot) is recorded again.
  bool collectResetTimings(int nextSlot, std::string& error);
  // Look-ahead for the Vulkan channel: the filter's hint names pairIndex + 1 (when it was fetched).
  bool hostCanPrefetchNextPair(const fg::HostRequest& req) const override;
  bool hostPrefetchNextPair(const fg::HostRequest& req, int slot, std::string& error) override;
  // residentRun(..., async=true) does not report the pass's suppression flag (it is not waited yet);
  // waitResident uses this bound to decide whether the flag applies (only the 2x path obeys it).
  uint32_t residentMultiBound = 1;
  // Resident pass ring: waitResident(slot) resolves the timings and the suppression flag of the
  // async pass recorded on this slot.
  uint32_t residentNextSlot = 0;
  // Async ring for the CPU path: on unless VDLSSG_ASYNC=0 (which restores the old
  // submit-and-wait-every-pass shape, kept as the output reference).
  bool asyncEnv = true;
  bool upscalingActive() const;
  bool asyncRing() const;
  // The NVIDIA runtime writes OutputDisableInterpolation on every pass; the XeMfg provider
  // (MFGUnlocker) ignores that parameter, so the texture keeps the fail-closed initial 1 and
  // must not be read as a suppression request (it held the previous frame on the 2x path).
  bool providerReportsSuppression() const {
    return providerKind != NgxProviderKind::XeMfg;
  }
  // Engine pass duration (gpuMs/copyMs) per ring slot of the last pass recorded there. The slot's
  // timestamp readback can be overwritten by hostSubmit's reset-timing wait of the same slot.
  GpuTimings slotPass[Gpu::kRingSlots];
  // D3D12 look-ahead: pair seeded by hostPrefetchNextPair (its reset pass and first in-between were
  // recorded together). If the scheduler retires that pass instead of consuming it, preparing the
  // same pair again needs a full reset and upload.
  bool lookaheadSeeded = false;
  int64_t lookaheadPairIndex = -1;


  bool init(const Config& config, std::string& error);
  bool initVulkan(const Config& config, std::string& error);
  void shutdown();
  // Records one evaluation pass into the command list gpu->beginSlot() just opened (no begin,
  // submit or wait here), so runPass and the look-ahead pair can share it.
  bool recordPass(bool reset, bool captureOutput, bool copyColor, bool copyMotion,
                  uint32_t mfCount, uint32_t mfIndex, const float* cameraAffine,
                  std::string& error, bool captureTexture);
  // D3D12 look-ahead: records the next pair's reset pass and its first in-between into one command
  // list on `slot` and submits it. The next pair's previous frame is this pair's current frame
  // (already the engine's backbuffer); its current frame was uploaded into staging by the caller.
  bool runLookaheadPair(uint32_t mfCount, const float* affineForReset, const float* affineForPair,
                        bool copyMotion, int slot, std::string& error);
  // slot < 0 keeps the synchronous shape (slot 0, submit + wait). async = true submits and returns
  // without waiting; the caller waits with Gpu::waitSlot(slot).
  bool runPass(bool reset, bool captureOutput, bool copyColor, bool copyMotion,
               uint32_t mfCount, uint32_t mfIndex, const float* cameraAffine,
               std::string& error, bool captureTexture = false, int slot = -1,
               bool async = false);
};
}  // namespace vdlssg
