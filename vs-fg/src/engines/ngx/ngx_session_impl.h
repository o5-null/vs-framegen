// The DLSS-G/XeSS-FG session's private state: shared by ngx_session.cpp (lifecycle, pass
// recording) and ngx_generate.cpp (the generate entry points). Not part of the public header --
// only these two translation units see it.
#pragma once
#include "engines/ngx/ngx_session.h"
#include "gpu/d3d12/d3d12_ctx.h"
#include "common/fg_debug_log.h"
#include "common/fg_props.h"
#include "common/color_pack.h"
#include "common/mat4.h"
#include "engines/ngx/ngx_internal.h"
#include "engines/ngx/ngx_lease.h"
#include "engines/ngx/sr_session.h"
#include "gpu/d3d12/nvof_motion.h"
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

struct NgxSession::Impl {
  std::unique_ptr<Gpu> gpu;
  std::unique_ptr<NvOfMotion> nvof;
  MotionMode motion = MotionMode::Off;
  HMODULE proxyModule = nullptr;
  Engine engine = Engine::Dlss;
  NVSDK_NGX_Parameter* capabilities = nullptr;
  NVSDK_NGX_Parameter* params = nullptr;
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

  // Async pass ring (CPU generate() path): a pass submitted ahead of the host consumption. One
  // entry at most: the next in-between of the pair whose output pass the host is about to unpack.
  struct PrefetchPass {
    bool valid = false;
    uint32_t slot = 0;
    int64_t pairIndex = -1;
    uint32_t mfIndex = 0;
    uint32_t mfCount = 0;
    ColorFormat format;
  };
  PrefetchPass prefetch;
  // Ring slot the next submitted pass is allocated from (round robin over Gpu::kRingSlots).
  uint32_t nextRingSlot = 0;
  // residentRun(..., async=true) does not report the pass's suppression flag (it is not waited yet);
  // waitResident uses this bound to decide whether the flag applies (only the 2x path obeys it).
  uint32_t residentMultiBound = 1;
  // Resident pass ring: waitResident(slot) resolves the timings and the suppression flag of the
  // async pass recorded on this slot.
  uint32_t residentNextSlot = 0;

  bool init(const Config& config, std::string& error);
  void shutdown();
  // slot < 0 keeps the synchronous shape (slot 0, submit + wait). async = true submits and returns
  // without waiting; the caller waits with Gpu::waitSlot(slot).
  bool runPass(bool reset, bool captureOutput, bool copyColor, bool copyMotion,
               uint32_t mfCount, uint32_t mfIndex, const float* cameraAffine,
               std::string& error, bool captureTexture = false, int slot = -1,
               bool async = false);
};
}  // namespace vdlssg
