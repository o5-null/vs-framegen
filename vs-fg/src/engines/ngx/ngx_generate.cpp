// The generate entry points: the frame pair the filter hands in, the resident-texture shape, and
// the SR bridge that upscales before interpolating. Split out of ngx_session.cpp.
#include "engines/ngx/ngx_session.h"
#include "d3d12/d3d12_ctx.h"
#include "common/fg_debug_log.h"
#include "common/fg_props.h"
#include "common/color_pack.h"
#include "common/mat4.h"
#include "engines/ngx/ngx_internal.h"
#include "engines/ngx/ngx_lease.h"
#include "engines/ngx/sr_session.h"
#include "nvof/nvof_motion.h"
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

  // The pair caches decide whether the pair's uploads/reset can be reused. The shared scheduler
  // keys its prefetched pass by stream/pair/count/format itself; a stale prefetch (different clip,
  // seek, out-of-order request) is waited out inside HostScheduler::run before the buffers are
  // overwritten. `nextPair`/`samePair` are recomputed in hostPreparePair from these caches, so the
  // stream change below must clear them first.
  if (streamId != s.cacheStreamId) {
    s.cacheStreamId = streamId;
    s.lastPairValid = false;
    s.pairSeeded = false;
    s.lastPairIndex = -1;
    s.seededPairIndex = -1;
  }
  // Request fields the HostSession hooks read (HostRequest carries no motion fields, and the
  // request pointer is only valid for the duration of scheduler.run()).
  s.hookPrevMv = prevMv;
  s.hookCurMv = curMv;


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

  // mfg provider's Vulkan channel: CPU planes only (RGBS or planar YUV; the runner converts YUV to
  // and from float RGB on the host). The runner owns which pair the textures hold (a discarded
  // speculative submission can have moved them) and pipelines the next request; the filter's
  // look-ahead hint is used only when it names the pair after this one.
  if (s.vkRunner) {
    const PlaneView* hintCur = nullptr;
    const PlaneView* hintMv = nullptr;
    const float* hintAffine = nullptr;
    if (s.nextHint.valid && s.nextHint.streamId == streamId &&
        s.nextHint.pairIndex == pairIndex + 1) {
      hintCur = &s.nextHint.cur;
      hintMv = s.nextHint.hasMv ? &s.nextHint.mv : nullptr;
      if (s.camera >= 2 && hintMv) {
        for (int i = 0; i < 6; ++i) s.hintAffineCur[i] = 0.0f;
        fitGlobalAffineLocal(*hintMv, s.mvWidth, s.mvHeight, s.hintAffineCur);
        hintAffine = s.hintAffineCur;
      }
    }
    const bool ok = s.vkRunner->generate(
        *s.provider, s.featureHandle, prev, cur, prevMv, curMv, format, s.mvWidth, s.mvHeight,
        s.camera, s.affinePrev, s.affineCur, multiFrameCount, multiFrameIndex, streamId,
        pairIndex, hintCur, hintMv, hintAffine, out, result, s.frameId, error);
    s.nextHint.valid = false;
    if (!ok) return false;
    s.lastPairIndex = pairIndex;
    s.lastPairValid = true;
    s.seededPairIndex = pairIndex;
    s.pairSeeded = true;
    return true;
  }

  // The packed layout is fixed, but the matrix/range can change with the source frame's properties.
  // Refresh the shader constants before either pass so pass 2 uses this frame's encoding.
  if (s.gpu->yuv420Enabled()) s.gpu->setYuvColor(format);

  // Run the CPU path through the shared host scheduler (common/cpu_schedule.h): hostPreparePair
  // (ngx_session.cpp) uploads the pair and submits the reset pass, hostSubmit records the
  // requested in-between and the next one as a prefetch, hostWait/hostUnpack collect its timings,
  // readback and suppression flag. The scheduler also fills uploadMs/evaluateMs/readbackMs/wallMs
  // from its own wall-clock points (evaluateMs is therefore the eval0->wait1 wall span, not just
  // the GPU timestamps; gpuMs/copyMs/srMs come from the hooks).
  fg::HostRequest req;
  req.prev = &prev;
  req.cur = &cur;
  req.streamId = streamId;
  req.pairIndex = pairIndex;
  req.mfCount = multiFrameCount;
  req.mfIndex = multiFrameIndex;
  req.format = &format;
  req.sink = &out;
  const bool ok = s.scheduler.run(s, req, result, error);
  s.hookPrevMv = nullptr;
  s.hookCurMv = nullptr;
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
  if (!s.gpu) {
    error = "vdlssg: the mfg Vulkan channel does not support shared texture generation (CPU frames only)";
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
  if (!s.gpu) {
    error = "vdlssg: the mfg Vulkan channel does not support shared texture generation (CPU frames only)";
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
