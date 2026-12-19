// The generate entry points: the frame pair the filter hands in, the resident-texture shape, and
// the SR bridge that upscales before interpolating. Split out of ngx_session.cpp.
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
#include "common/fg_log.h"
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
#include "engines/ngx/ngx_session_impl.h"

namespace vdlssg {

namespace {
using Microsoft::WRL::ComPtr;
}  // namespace


bool NgxSession::generate(const PlaneView& prev, const PlaneView& cur, const PlaneView* prevMv,
                          const PlaneView* curMv, uint64_t streamId, int64_t pairIndex,
                          uint32_t multiFrameCount, uint32_t multiFrameIndex,
                          const ColorFormat& format, const PlaneSink& out, GenerateResult& result,
                          std::string& error) {
  std::lock_guard<std::mutex> guard(g_lock);
  Impl& s = *impl_;
  if (!s.feature) {
    error = std::string("vdlssg: ") + engineName(s.engine) + " feature is not available";
    return false;
  }
  if (multiFrameCount < 1) multiFrameCount = 1;
  if (multiFrameIndex < 1) multiFrameIndex = 1;
  if (multiFrameIndex > multiFrameCount) multiFrameIndex = multiFrameCount;
  if (multiFrameCount > s.multiFrameCountMax) {
    error = "vdlssg: multiFrameCount " + std::to_string(multiFrameCount) +
            " exceeds DLSSG.MultiFrameCountMax " + std::to_string(s.multiFrameCountMax);
    return false;
  }

  // A different filter means different frames. Both caches describe a pair of the previous clip
  // and their indices collide, because every clip starts at pair 0; keeping them would make the
  // new clip skip its reset pass and interpolate from the old clip's history and colours.
  if (streamId != s.cacheStreamId) {
    s.cacheStreamId = streamId;
    s.lastPairValid = false;
    s.pairSeeded = false;
    s.lastPairIndex = -1;
    s.seededPairIndex = -1;
    // The prefetched pass belongs to the old clip; its slot is waited when the ring reuses it.
    s.prefetch.valid = false;
  }

  // Two kinds of reuse, both saving an upload: the next pair (the colour texture still holds this
  // pair's previous frame) and another slot of the same pair (it holds `cur`, and the reset pass
  // already seeded the temporal history). The second one is what makes multi>2 cost a single
  // reset pass per pair instead of one per generated frame.
  const bool nextPair = s.lastPairValid && pairIndex == s.lastPairIndex + 1;
  const bool samePair = s.pairSeeded && pairIndex == s.seededPairIndex;

  // Camera mode 2/3 needs the camera motion between the two frames; the field that belongs to each
  // pass's own frame describes exactly that, so fit one per pass. A failed fit falls back to the
  // identity rather than to the previous pair's numbers.
  if (s.camera >= 2) {
    // The field's own geometry, not the engine's: the clip may be half size, and with sr_order 0 the
    // engine runs at the target while the field describes the source.
    const auto refit = [&s](const PlaneView* mv, float dst[6]) {
      for (int i = 0; i < 6; ++i) dst[i] = 0.0f;
      if (mv) fitGlobalAffineLocal(*mv, s.mvWidth, s.mvHeight, dst);
    };
    refit(prevMv, s.affinePrev);
    refit(curMv, s.affineCur);
  }

  // The packed layout is fixed, but the matrix/range can change with the source frame's properties.
  // Refresh the shader constants before either pass so pass 2 uses this frame's encoding.
  if (s.gpu->yuv420Enabled()) s.gpu->setYuvColor(format);

  // Host-side split: uploads, the readback (map + conversion + plane writes) and the whole call.
  // evaluateMs alone made the engine look like the bottleneck when most of the frame was spent
  // moving pixels on the CPU.
  const auto clockNow = [] { return std::chrono::steady_clock::now(); };
  const auto sinceMs = [](std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
  };
  const auto wallStart = clockNow();
  double uploadMs = 0.0;
  double readbackMs = 0.0;

  // Async pass ring (see Gpu::beginSlot/submit/waitSlot): the reset pass and the output pass of a
  // pair are submitted back to back, the next in-between is submitted before the host unpacks the
  // current one, and the host readback overlaps the GPU work of the next frame. VDLSSG_ASYNC=0
  // restores the old submit-and-wait-every-pass shape (also the reference for output comparisons).
  static const bool asyncEnv = [] {
    const char* v = std::getenv("VDLSSG_ASYNC");
    return !(v && *v && *v == '0');
  }();
  const auto allocSlot = [&s]() -> int {
    const int slot = int(s.nextRingSlot);
    s.nextRingSlot = (s.nextRingSlot + 1) % Gpu::kRingSlots;
    return slot;
  };
#if defined(FG_PLUGIN_VDLSSG)
  const bool upscaling = s.srSession != nullptr;
#else
  const bool upscaling = false;
#endif

  // sr_order 0: the engine works at the target size, so each picture the filter hands in has to be
  // reconstructed through DLSS SR first, and the motion field the filter supplies goes to the SR
  // session with it (stageUpscale). This session keeps its own motion texture too: uploadMotion
  // resamples the clip-sized field into the target-sized texture, and the SR session uploads the
  // field from the same planes independently. The two Never share a texture -- each Gpu tracks its
  // own resource state and runs its own queue, so a cross-session write desynchronises the states
  // and leaves the command list invalid at Close (0x80070057).
  //
  // The SR session is not compiled into the other engines (see FG_PLUGIN_VDLSSG).
  // `fromPlanes` copies the caller's planes in first; otherwise the frame is already in this
  // session's colour texture and only has to be handed to the SR side. Either way the SR result ends
  // up in this session's colour texture, ready for the pass that follows. An empty result means no
  // upscale ran.
  // `resetSr` restarts the super resolution history on this evaluation; the caller decides from the
  // frame generator's own reset rule so both sides forget the past at the same frame.
  // When the upscale runs, its SR pass is also the pass that uploads the picture and its motion
  // field, so the planes are handed over here once and no other pass carries them.
  const auto stageUpscale = [&s, &format, &error, upscaling](const PlaneView& src, bool fromPlanes,
                                                            const PlaneView* mv, uint32_t mvWidth,
                                                            uint32_t mvHeight,
                                                            GenerateResult& srResult,
                                                            bool resetSr) {
    if (upscaling) {
      // The picture enters through the SR session. There are two shapes, decided by the caller, not
      // by this session's sizes: sr_order 0 (the plugin's path) runs the engine at the target, so
      // every frame it is handed still has to be reconstructed by DLSS SR before it can be used,
      // and the filter hands the *clip* frames -- smaller than this session's colour texture. That
      // is why the planes are uploaded rather than copied out of the colour texture. The motion
      // field goes with them: DLSS SR reconstructs the picture with it, and it is the same field the
      // frame generator's passes describe with the camera metadata.
#if defined(FG_PLUGIN_VDLSSG)
      if (src.data[0] && !s.srSession->upload(src, mv, mvWidth, mvHeight, format, error)) return false;
#endif
      if (!s.upscale(PlaneView{}, format, srResult, resetSr, error)) return false;
    }
    if (!fromPlanes) {
      // The frame is already in this session's colour texture: it was upscaled on the way in, or
      // another slot of the same pair left both textures ready.
      return true;
    }
    // `src` is the caller's own frame, so its size is not necessarily this session's: sr_order 0
    // runs the engine at the target while the filter still hands clip-sized planes. Walk the source
    // with its own geometry (srcWidth/srcHeight) and write the destination at this session's size --
    // reading a 640-wide picture as 1280 wide is what ran off the end of the buffer.
    return uploadColor(*s.gpu, src, s.width, s.height, format, error, nullptr, s.srcWidth,
                       s.srcHeight);
  };

  double spent = 0.0;
  double gpuSpent = 0.0;
  double copySpent = 0.0;
  // The SR evaluations of this call, so the numbers they produced join this call's totals instead of
  // being reported as engine time.
  GenerateResult upResult{};
  double srSpent = 0.0;
  double srGpuSpent = 0.0;
  // sr_order 0 hands SR the picture the frame generator is about to interpolate from, so its history
  // is only meaningful while that picture is the same chain of frames. A pair the engine starts over
  // (a new clip, a seek, or any pair that is not the immediate successor of the last one) starts the
  // SR history over as well; dropping it mid-chain is what produced the first NVSDK_NGX_Result_Fail.
  // The SR session's hand-off (upscaleOnce) records on slot 0 through begin(), so the ring stays
  // off while super resolution is active.
  const bool asyncRing = asyncEnv && !upscaling;
  const bool srReset = !nextPair && !samePair;

  // A prefetched pass only serves the call it was recorded for; anything else (out-of-order slot
  // request, a cut, a different clip or a changed count) waits it out and drops it.
  int prefetchedSlot = -1;
  if (s.prefetch.valid) {
    const Impl::PrefetchPass& pf = s.prefetch;
    if (asyncRing && samePair && pf.pairIndex == pairIndex && pf.mfIndex == multiFrameIndex &&
        pf.mfCount == multiFrameCount && pf.format.matches(format)) {
      prefetchedSlot = int(pf.slot);
    } else if (!s.gpu->waitSlot(pf.slot, error)) {
      return false;
    }
    s.prefetch.valid = false;
  }

  // Slot holding this pair's reset pass (pair start only), and the slot holding the output pass.
  int resetSlot = -1;
  if (!samePair) {
    // Pass 1: previous frame. It resets the temporal history; its output is thrown away. Its picture
    // is upscaled here too when this is not the pair that pass 2 just left behind (`nextPair`).
    if (!nextPair) {
      const auto t = clockNow();
      GenerateResult upPrev{};
      if (!stageUpscale(prev, true, prevMv, s.mvWidth, s.mvHeight, upPrev, srReset)) return false;
      uploadMs += sinceMs(t);
      srSpent += upPrev.evaluateMs;
      srGpuSpent += upPrev.gpuMs;
      // Same reuse rule as the colour texture: the previous pair's pass 2 left its current frame's
      // motion field in the texture, and that frame is this pair's previous frame. Upload the field
      // here, resampled from the clip's geometry to the engine-sized texture -- the same path with or
      // without SR. SR must not write this session's texture: the two Gpu instances track resource
      // states independently and sit on different queues, so a cross-session copy desynchronises the
      // state and leaves the command list invalid on Close.
      if (prevMv && !nextPair) {
        const auto m = clockNow();
        if (!uploadMotion(*s.gpu, *prevMv, error, nullptr, s.mvWidth, s.mvHeight)) return false;
        uploadMs += sinceMs(m);
      }
    }
    if (asyncRing) {
      resetSlot = allocSlot();
      if (!s.runPass(true, false, !nextPair && !upscaling, prevMv && !nextPair, 1, 1, s.affinePrev,
                     error, false, resetSlot, true)) {
        return false;
      }
    } else {
      if (!s.runPass(true, false, !nextPair && !upscaling, prevMv && !nextPair, 1, 1, s.affinePrev,
                     error)) {
        return false;
      }
      spent += s.gpu->timings().evaluateMs;
      gpuSpent += s.gpu->timings().totalMs;
      copySpent += s.gpu->timings().copyMs;
    }

    // The current frame. With SR on it is already in the colour texture from the shared-texture
    // host; otherwise it has to be uploaded. With the ring on this packing runs while pass 1 is on
    // the GPU (its staging stage is the other one, so the copy in flight reads untouched memory).
    const auto t = clockNow();
    if (!stageUpscale(cur, true, curMv, s.mvWidth, s.mvHeight, upResult, srReset)) return false;
    uploadMs += sinceMs(t);
    srGpuSpent += upResult.gpuMs;
    srSpent += upResult.evaluateMs;
    s.pairSeeded = false;
  }

  // Pass 2: current frame, whose interpolation result is what we read back. Another slot of the
  // same pair finds both the colour and the motion texture already holding this frame.
  // The frame generator always uploads its own field, with or without SR. Under SR the same field
  // also went to the SR session with the picture above; the two sessions keep separate textures and
  // separate Gpu state tracking, so neither writes the other's motion field.
  const bool uploadCurMv = curMv && !samePair;
  if (uploadCurMv) {
    const auto m = clockNow();
    if (!uploadMotion(*s.gpu, *curMv, error, nullptr, s.mvWidth, s.mvHeight)) return false;
    uploadMs += sinceMs(m);
  }
  // With SR the picture reached the colour texture through borrowSrOutput, so there is no upload to
  // put on it; only the plain path (uploadColor above) has to copy its staging buffer in.
  if (!asyncRing) {
    if (!s.runPass(false, true, !samePair && !upscaling, uploadCurMv, multiFrameCount,
                   multiFrameIndex, s.affineCur, error)) {
      return false;
    }
    spent += s.gpu->timings().evaluateMs;
    gpuSpent += s.gpu->timings().totalMs;
    copySpent += s.gpu->timings().copyMs;
  } else {
    int outSlot = prefetchedSlot;
    if (!samePair) {
      outSlot = allocSlot();
      if (!s.runPass(false, true, !samePair && !upscaling, uploadCurMv, multiFrameCount,
                     multiFrameIndex, s.affineCur, error, false, outSlot, true)) {
        return false;
      }
    } else if (outSlot < 0) {
      // No prefetched pass matched: record this slot now and wait for it below.
      outSlot = allocSlot();
      if (!s.runPass(false, true, false, false, multiFrameCount, multiFrameIndex, s.affineCur,
                     error, false, outSlot, true)) {
        return false;
      }
    }
    if (!s.gpu->waitSlot(uint32_t(outSlot), error)) return false;
    const GpuTimings outTimings = s.gpu->slotTimings(uint32_t(outSlot));
    spent += outTimings.evaluateMs;
    gpuSpent += outTimings.totalMs;
    copySpent += outTimings.copyMs;
    if (resetSlot >= 0) {
      // The queue runs in order, so this pass completed before the output pass above did; its
      // timestamps only need to be read out.
      s.gpu->resolveSlot(uint32_t(resetSlot));
      const GpuTimings resetTimings = s.gpu->slotTimings(uint32_t(resetSlot));
      spent += resetTimings.evaluateMs;
      gpuSpent += resetTimings.totalMs;
      copySpent += resetTimings.copyMs;
    }
  }
  s.lastPairIndex = pairIndex;
  s.lastPairValid = true;
  s.seededPairIndex = pairIndex;
  s.pairSeeded = true;
  result.evaluateMs = spent;

  const bool suppressed = s.gpu->readDisable(error);
  if (!error.empty()) return false;
  // The flag is the game's "do not present this frame" hint. Past the first slot of a pair the
  // runtime sets it even though the interpolation texture is written correctly (a slot evaluated
  // on its own matches the mid-sequence result bit for bit), so only the 2x path obeys it.
  result.suppressed = suppressed && multiFrameCount <= 1;
  result.uploadMs = uploadMs;
  result.gpuMs = gpuSpent;
  result.copyMs = copySpent;
  // Super resolution runs on its own device, so its cost is reported apart from the engine's: summed
  // into evaluateMs it would look like the frame generator got slower.
  result.srMs = srSpent;
  result.srGpuMs = srGpuSpent;
  if (result.suppressed) {
    result.wallMs = sinceMs(wallStart);
    return true;
  }

  // Submit the next in-between of this pair before unpacking this one so the GPU works while the
  // host converts the readback. Skipped for the last slot (and for the 2x path, count == 1).
  if (asyncRing && multiFrameIndex < multiFrameCount) {
    const int nextSlot = allocSlot();
    if (!s.runPass(false, true, false, false, multiFrameCount, multiFrameIndex + 1, s.affineCur,
                   error, false, nextSlot, true)) {
      return false;
    }
    s.prefetch.valid = true;
    s.prefetch.slot = uint32_t(nextSlot);
    s.prefetch.pairIndex = pairIndex;
    s.prefetch.mfIndex = multiFrameIndex + 1;
    s.prefetch.mfCount = multiFrameCount;
    s.prefetch.format = format;
  }

  const auto rb = clockNow();
  const bool ok = readbackColor(*s.gpu, out, s.width, s.height, format, error);
  readbackMs = sinceMs(rb);
  result.readbackMs = readbackMs;
  result.wallMs = sinceMs(wallStart);
  return ok;
}

bool NgxSession::generateTextures(void* prev, void* cur, uint64_t streamId, int64_t pairIndex,
                                  uint32_t multiFrameCount, uint32_t multiFrameIndex,
                                  const ColorFormat& format, void* out, GenerateResult& result,
                                  std::string& error) {
  std::lock_guard<std::mutex> guard(g_lock);
  Impl& s = *impl_;
  if (!s.feature) {
    error = std::string("vdlssg: ") + engineName(s.engine) + " feature is not available";
    return false;
  }
  if (!prev || !cur || !out) {
    error = "vdlssg: shared texture handles are null";
    return false;
  }
  if (multiFrameCount < 1) multiFrameCount = 1;
  if (multiFrameIndex < 1) multiFrameIndex = 1;
  if (multiFrameIndex > multiFrameCount) multiFrameIndex = multiFrameCount;
  if (multiFrameCount > s.multiFrameCountMax) {
    error = "vdlssg: multiFrameCount " + std::to_string(multiFrameCount) +
            " exceeds DLSSG.MultiFrameCountMax " + std::to_string(s.multiFrameCountMax);
    return false;
  }
  if (streamId != s.cacheStreamId) {
    s.cacheStreamId = streamId;
    s.lastPairValid = false;
    s.pairSeeded = false;
    s.lastPairIndex = -1;
    s.seededPairIndex = -1;
  }
  // Two things constrain this path once super resolution is on: the bridge writes the host's
  // textures straight into the engine's colour texture, so the clip and the engine must agree on a
  // size, and the SR session must take exactly that same picture. Keeping the clip at the target
  // size (sr_order 0) satisfies both; the engine's colour texture is then filled by the SR pass
  // rather than by the bridge's convert.
#if defined(FG_PLUGIN_VDLSSG)
  if (s.srSession && (s.srSession->inWidth() != s.width || s.srSession->inHeight() != s.height)) {
    // sr_order 0 must upscale the very picture the engine interpolates, so the SR session works at
    // the clip's size; a mismatch means the SR target was set up for a different clip.
    error = "vdlssg: sr source size does not match the clip size";
    return false;
  }
#endif
  if (!s.gpu->enableSharedTextures(format, error)) return false;
  if (!s.gpu->openSharedInput(prev, 0, error)) return false;
  if (!s.gpu->openSharedInput(cur, 1, error)) return false;
  if (!s.gpu->openSharedOutput(out, error)) return false;

  const auto wallStart = std::chrono::steady_clock::now();
  const auto clockNow = [] { return std::chrono::steady_clock::now(); };
  const auto sinceMs = [](std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
  };
  double convCurMs = 0.0;
  // SR work is timed apart from the engine passes: it runs on its own device and would otherwise be
  // charged to the generator in the reported numbers.
  double srMs = 0.0;
  double srGpuMs = 0.0;
  double seedMs = 0.0;
#if defined(FG_PLUGIN_VDLSSG)
  if (s.srSession) {
    // sr_order 0 with the bridge: the previous frame has to be upscaled before the seed pass and
    // the current one before the interpolation pass.
    const auto tSrPrev = wallStart;
    GenerateResult srResult;
    if (!runBridgeUpscale(s, prev, format, srResult, error)) return false;
    srMs += srResult.evaluateMs;
    srGpuMs += srResult.gpuMs;
    if (!s.runPass(true, false, false, false, 1, 1, nullptr, error)) return false;
    seedMs = sinceMs(tSrPrev);

    const auto tSrCur = clockNow();
    srResult = GenerateResult{};
    if (!runBridgeUpscale(s, cur, format, srResult, error)) return false;
    srMs += srResult.evaluateMs;
    srGpuMs += srResult.gpuMs;
    convCurMs = sinceMs(tSrCur);
  } else
#endif
  {
    // Pass 1: previous frame into colour, reset the temporal history. Pass 2: current frame and the
    // requested intermediate index. The texture bridge skips PlaneView and the readback entirely.
    if (!s.gpu->begin(error)) return false;
    s.gpu->recordConvertInput(0);
    if (!s.gpu->endAndWait(error)) return false;
    if (!s.runPass(true, false, false, false, 1, 1, nullptr, error)) return false;

    if (!s.gpu->begin(error)) return false;
    s.gpu->recordConvertInput(1);
    if (!s.gpu->endAndWait(error)) return false;
  }
  // Both inputs are on the GPU now. The cut check only matters for the pass that follows, so it runs
  // whichever way the colour texture was filled.
  if (!s.runPass(false, true, false, false, multiFrameCount, multiFrameIndex, nullptr, error, true)) {
    return false;
  }

  s.lastPairIndex = pairIndex;
  s.lastPairValid = true;
  s.seededPairIndex = pairIndex;
  s.pairSeeded = true;
  result = GenerateResult{};
  result.wallMs = std::chrono::duration<double, std::milli>(
                      std::chrono::steady_clock::now() - wallStart)
                      .count();
  result.srMs = srMs;
  result.srGpuMs = srGpuMs;
  return true;
}

bool NgxSession::generateTexturesMulti(void* prev, void* cur, uint64_t streamId,
                                       int64_t pairIndex, uint32_t multiFrameCount,
                                       void* const* outs, uint32_t outCount,
                                       const ColorFormat& format, GenerateResult& result,
                                       std::string& error) {
  std::lock_guard<std::mutex> guard(g_lock);
  Impl& s = *impl_;
  if (!s.feature) {
    error = std::string("vdlssg: ") + engineName(s.engine) + " feature is not available";
    return false;
  }
  if (!prev || !cur || !outs || outCount == 0) {
    error = "vdlssg: shared texture arguments are invalid";
    return false;
  }
  // One intermediate frame is a legal request: multiFrameCount = 1 puts index 1 at the midpoint.
  // Clamping it up to 2 silently asked for the third-point instead, and the runtime then never
  // completes the pair (its output stayed at the first frame for the rest of the stream).
  if (multiFrameCount < 1) multiFrameCount = 1;
  if (multiFrameCount > s.multiFrameCountMax) {
    error = "vdlssg: multiFrameCount " + std::to_string(multiFrameCount) +
            " exceeds DLSSG.MultiFrameCountMax " + std::to_string(s.multiFrameCountMax);
    return false;
  }
  if (outCount > multiFrameCount) {
    error = "vdlssg: too many output textures for this multiFrameCount";
    return false;
  }
  for (uint32_t i = 0; i < outCount; ++i) {
    if (!outs[i]) {
      error = "vdlssg: shared output handle is null";
      return false;
    }
  }
  if (streamId != s.cacheStreamId) {
    s.cacheStreamId = streamId;
    s.lastPairValid = false;
    s.pairSeeded = false;
    s.lastPairIndex = -1;
    s.seededPairIndex = -1;
  }
  // The zero-copy bridge writes the host's textures straight into the engine's colour texture, which
  // only works while both are the same size. sr_order 0 keeps the clip at the target size, so the
  // bridge still applies; the engine's colour texture is then filled by the SR pass rather than by
  // the bridge's convert, and the shares are only opened here.
#if defined(FG_PLUGIN_VDLSSG)
  if (s.srSession && (s.srSession->inWidth() != s.width || s.srSession->inHeight() != s.height)) {
    // sr_order 0 must upscale the very picture the engine interpolates, so the SR session works at
    // the clip's size; a mismatch means the SR target was set up for a different clip.
    error = "vdlssg: sr source size does not match the clip size";
    return false;
  }
#endif
  if (!s.gpu->enableSharedTextures(format, error)) return false;
  if (!s.gpu->openSharedInput(prev, 0, error)) return false;
  if (!s.gpu->openSharedInput(cur, 1, error)) return false;
  // The shared path has no CPU colour upload, so initialize the mandatory depth/motion
  // textures like generate() does.  Otherwise their contents are undefined and DLSS-G can
  // suppress every intermediate frame (all outputs then equal cur).
  if (!fillConstantInputs(*s.gpu, s.width, s.height, error)) return false;

  // Run NVOF on the shared luma planes and leave the result in the motion upload buffer. It has
  // to happen after fillConstantInputs (which clears the field) and before the seed passes.
  bool useMotion = s.nvof != nullptr;
  if (useMotion) {
    if (!s.gpu->begin(error)) return false;
    s.gpu->recordLuma(0, s.nvof->luma(0));
    s.gpu->recordLuma(1, s.nvof->luma(1));
    if (!s.gpu->endAndWait(error)) return false;
    if (!s.nvof->execute(*s.gpu, error)) {
      if (s.motion == MotionMode::Nvof) return false;
      FGLOG_I("vdlssg", "NVOF disabled: %s", error.c_str());
      s.nvof.reset();
      useMotion = false;
    }
  }

  // Stage timing for the texture bridge: the shared path is dominated by submit-and-wait round
  // trips, so PLAYKIT-style numbers need a per-stage split to show where the wall time goes.
  // Diagnostic: skip the per-pass conversion into the shared output textures, so a run shows what
  // the evaluate call itself costs when no shared resource is written between passes.
  const bool skipConvert = getenv("VDLSSG_SKIP_CONVERT") != nullptr;
  const bool trace = getenv("VDLSSG_TIMING") != nullptr;
  const auto clockNow = [] { return std::chrono::steady_clock::now(); };
  const auto sinceMs = [](std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
  };
  double convPrevMs = 0.0, seedMs = 0.0, convCurMs = 0.0, evalMs = 0.0;
  double recMs = 0.0, waitMs = 0.0, gpuEvalMs = 0.0, gpuTotalMs = 0.0;
  double srTotalMs = 0.0;
  GenerateResult srResult;

  const auto wallStart = std::chrono::steady_clock::now();
  // The seed is only needed when the history does not already end with this pair's prev: after the
  // last pass of a pair the runtime's newest frame IS cur, which is exactly the next pair's prev,
  // so re-seeding with a whole extra evaluate is wasted work.
  const bool needSeed = !(s.pairSeeded && s.lastPairIndex + 1 == pairIndex);
  if (needSeed) {
    const auto tConvPrev = clockNow();
#if defined(FG_PLUGIN_VDLSSG)
    if (s.srSession) {
      srResult = GenerateResult{};
      if (!runBridgeUpscale(s, prev, format, srResult, error)) return false;
      srTotalMs += srResult.evaluateMs;
    } else {
      if (!s.gpu->begin(error)) return false;
      s.gpu->recordConvertInput(0);
      if (!s.gpu->endAndWait(error)) return false;
    }
#else
    if (!s.gpu->begin(error)) return false;
    s.gpu->recordConvertInput(0);
    if (!s.gpu->endAndWait(error)) return false;
#endif
    convPrevMs = sinceMs(tConvPrev);
    const auto tSeed = clockNow();
    if (!s.runPass(true, false, false, false, 1, 1, nullptr, error)) return false;
    seedMs = sinceMs(tSeed);
  }

  const auto tConvCur = clockNow();
#if defined(FG_PLUGIN_VDLSSG)
  if (s.srSession) {
    srResult = GenerateResult{};
    if (!runBridgeUpscale(s, cur, format, srResult, error)) return false;
    srTotalMs += srResult.evaluateMs;
  } else {
    if (!s.gpu->begin(error)) return false;
    s.gpu->recordConvertInput(1);
    if (!s.gpu->endAndWait(error)) return false;
  }
#else
  if (!s.gpu->begin(error)) return false;
  s.gpu->recordConvertInput(1);
  if (!s.gpu->endAndWait(error)) return false;
#endif
  convCurMs = sinceMs(tConvCur);
  // Both inputs are on the GPU now: the engine interpolates between the two current frames, so it
  // has to know how far apart they are. A cut pair must not be interpolated, or every generated
  // frame blends two different shots.
  double cutMean = 0.0;
  double cutMax = 0.0;
  bool measured = false;
  if (s.gpu->begin(error)) {
    s.gpu->recordLumaDiff();
    if (!s.gpu->endAndWait(error)) return false;
    if (!s.gpu->readCut(cutMean, error, &cutMax)) {
      cutMean = 0.0;
      cutMax = 0.0;
    } else {
      measured = true;
    }
  }
  // ABI 5: the filter passes the thresholds in the desc; the env vars stay as a debug override.
  double cutThreshold = s.sceneThreshold;
  if (const char* env = std::getenv("VDLSSG_CUT")) cutThreshold = std::atof(env);
  double dupThreshold = s.duplicateThreshold;
  if (const char* env = std::getenv("VDLSSG_DUP")) dupThreshold = std::atof(env);
  if (!s.quiet && std::getenv("VDLSSG_HASH_OUT")) {
    std::fprintf(fglog::debug_stream(), "[vdlssg] thr pair=%lld cut=%.3f dup=%.3f mean=%.4f max=%.4f\n",
                 static_cast<long long>(pairIndex), cutThreshold, dupThreshold, cutMean, cutMax);
  }
  const bool cut = measured && cutThreshold > 0.0 && cutMean > cutThreshold;
  // Duplicate uses the max tile mean, not the frame mean: moving content sits around 0.005 on the
  // frame mean (compression noise), so a mean test at the VS blockMax threshold would freeze motion.
  const bool duplicate = measured && !cut && dupThreshold > 0.0 && cutMax < dupThreshold;
  if (cut || duplicate) {
    const auto tSkip = clockNow();
    if (duplicate) {
      // Identical pair: copying prev is both cheaper and exact, the engine never runs.
      std::vector<void*> copyOuts(outs, outs + outCount);
      if (!s.gpu->begin(error)) return false;
      if (!s.gpu->copySharedInputToOutputs(prev, copyOuts, error)) return false;
      if (!s.gpu->endAndWait(error)) return false;
    }
    // The engine's history never saw cur, so the next pair has to seed again.
    s.pairSeeded = false;
    s.seededPairIndex = -1;
    s.lastPairIndex = pairIndex;
    s.lastPairValid = true;
    result = GenerateResult{};
    result.cutDiff = cutMean;
    result.sceneCut = cut;
    result.copyMs = duplicate ? sinceMs(tSkip) : 0.0;
    result.wallMs = sinceMs(wallStart);
    if (!s.quiet && std::getenv("VDLSSG_HASH_OUT")) {
      std::fprintf(fglog::debug_stream(), "[vdlssg] skip pair=%lld diff=%.4f cut=%d dup=%d\n",
                   static_cast<long long>(pairIndex), cutMean, cut ? 1 : 0, duplicate ? 1 : 0);
    }
    return true;
  }
  const auto tEval = clockNow();
  for (uint32_t i = 0; i < outCount; ++i) {
    if (!s.gpu->openSharedOutput(outs[i], error)) return false;
    // One reset per pair, then evaluate each intermediate index against the same cur frame.
    // (Deferring the wait and batching the passes into one list was tried and is wrong: the
    // conversion dispatch reads output_ after the following evaluate has overwritten it.)
    if (!s.runPass(false, !skipConvert, false, useMotion, multiFrameCount, i + 1, nullptr,
                   error, !skipConvert)) {
      return false;
    }
    if (!s.quiet && std::getenv("VDLSSG_HASH_OUT")) {
      const bool sup = s.gpu->readDisable(error);
      std::fprintf(fglog::debug_stream(), "[vdlssg] disable pair=%lld idx=%u sup=%d\n",
                   static_cast<long long>(pairIndex), i + 1, sup ? 1 : 0);
    }
    recMs += s.passRecMs;
    waitMs += s.passSyncMs;
    gpuEvalMs += s.passGpuEvalMs;
    gpuTotalMs += s.passGpuTotalMs;
  }
  evalMs = sinceMs(tEval);
  if (trace) {
    std::fprintf(fglog::debug_stream(),
                 "[vdlssg] multi timing n=%u conv_prev=%.2f sr=%.2f seed=%.2f conv_cur=%.2f "
                 "eval=%.2f "
                 "(%0.2f/eval) rec=%.2f wait=%.2f gpu_eval=%.2f gpu_total=%.2f total=%.2f\n",
                 outCount, convPrevMs, srTotalMs, seedMs, convCurMs, evalMs,
                 outCount ? evalMs / outCount : 0.0, recMs, waitMs, gpuEvalMs, gpuTotalMs,
                 sinceMs(wallStart));
  }

  s.lastPairIndex = pairIndex;
  s.lastPairValid = true;
  s.seededPairIndex = pairIndex;
  s.pairSeeded = true;
  result = GenerateResult{};
  result.cutDiff = cutMean;
  result.sceneCut = false;  // a cut pair returned above without running the engine
  if (!s.quiet && std::getenv("VDLSSG_HASH_OUT")) {
    std::fprintf(fglog::debug_stream(), "[vdlssg] cut pair=%lld diff=%.4f thr=%.3f cut=0\n",
                 static_cast<long long>(pairIndex), cutMean, cutThreshold);
  }
  result.wallMs = std::chrono::duration<double, std::milli>(
                      std::chrono::steady_clock::now() - wallStart)
                      .count();
  // GPU 侧耗时（毫秒），来自每帧 evaluate pass 的 D3D12 timestamp query，不是 CPU 侧估算：
  //   evaluateMs = 所有 evaluate pass 里 NGX 推理本身的 GPU 时间之和（mark(1) → mark(2)）；
  //   gpuMs      = 同一批 pass 的整段 GPU 时间之和（mark(0) → mark(3)，含颜色转换、
  //                推理和写回共享纹理），因此 gpuMs >= evaluateMs。
  // 只统计 evaluate pass，reset / 输入转换 pass 不计；除以 outCount 即单帧值。
  result.evaluateMs = gpuEvalMs;
  result.gpuMs = gpuTotalMs;
  result.srMs = srTotalMs;
  return true;
}



}  // namespace vdlssg
