// NGX session host-facing scheduler hooks (prepare/submit/wait/unpack/drain/look-ahead) for both
// the D3D12 channel and the mfg Vulkan channel (NgxVkRunner).

#include "engines/ngx/ngx_session.h"

#include "engines/ngx/ngx_internal.h"
#include "engines/ngx/ngx_session_impl.h"
#include "engines/ngx/ngx_provider.h"

#include <Windows.h>
#include <d3d12.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers_dlssg.h>
#include <nvsdk_ngx_helpers_dlssg_d3d.h>

#include <chrono>
#include <cstdlib>
#include <string>

namespace vdlssg {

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
  result.suppressed = slotWaited && slotSuppressed && req.mfCount <= 1 && providerReportsSuppression();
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
  // These two checks apply to both channels: a look-ahead frame without pixels cannot be staged,
  // and a stream that carries motion fields must hand in the look-ahead frame's field too;
  // otherwise the motion texture would keep this pair's field and the next pair would interpolate
  // with the wrong vectors.
  if (!nextHint.cur.data[0]) return false;
  if (nextHint.hasMv != (hookCurMv != nullptr)) return false;
  // Vulkan channel: the runner owns the staging and the prefetched submission, so there is no
  // D3D12 ring shape to check here.
  if (vkRunner) return true;
  // D3D12 ring: the look-ahead command list records the next pair's reset pass and its first
  // in-between on one slot, which needs the asynchronous ring (super resolution, sr_order 0, and
  // VDLSSG_ASYNC=0 keep the synchronous shape).
  if (!asyncRing()) return false;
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

}  // namespace vdlssg
