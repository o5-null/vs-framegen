// The frame half of vdlssg's GPU-resident path.
//
// It runs the same sequence as fg_filter.cpp - request the pair, decide cut/duplicate, hold or
// interpolate - but the pair never reaches the host: the planes are imported where the core already
// has them, the conversion kernels write straight into the session's shared buffers, and the
// session copies those into its own textures. The generated picture comes back the same way and is
// published on the Vulkan timeline of the output frame.
//
// What differs from the CPU path is therefore only where the pixels sit, not what is decided. The
// scheduling half (cadence group, requests, held slots, trace markers) is fg_schedule's and
// gpu_filter's; this file keeps only the DLSS-G specific work: importing the motion fields, the
// two-pass resident session and the colour-buffer fence hand-off.

#include "common/profiles.h"

#include "engines/ngx/dlssg_gpu.h"

#include "engines/ngx/dlssg_gpu_stage.h"

#include "common/fg_filter.h"
#include "common/fg_log.h"
#include "common/fg_pair.h"
#include "common/fg_props.h"
#include "common/fg_schedule.h"
#include "common/vtrace.h"
#include "gpu/gpu_filter.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace dlssg {
namespace gpu {

using fg::PairDecision;
using fg::PairFrames;
using fg::decidePairFromMeasure;
using fg::releasePair;
using fg::resetHistoryOnHold;

const VSFrame* VS_CC getFrame(int n, int activationReason, void* instanceData, void** frameData,
                              VSFrameContext* frameCtx, VSCore* core, const VSAPI* vsapi) {
  auto* data = static_cast<FilterData*>(instanceData);
  const int srcA = n / data->multi;
  const int slot = n % data->multi;
  const int mult = data->multi;
  const int last = data->numFrames > 0 ? data->numFrames - 1 : -1;

  if (activationReason == arInitial) {
    fg::gpu::requestResidentFrames(vsapi, data, frameCtx, srcA, mult, data->mvNode != nullptr);
    return nullptr;
  }
  if (activationReason != arAllFramesReady) return nullptr;

  // mult=1 is "no interpolation": every frame is itself.
  if (mult == 1) {
    const VSFrame* a = vsapi->getFrameFilter(srcA, data->node, frameCtx);
    if (!a) {
      fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the source frame");
      return nullptr;
    }
    VSFrame* out = fg::repeatSourceFrame(vsapi, core, data, a, frameCtx);
    vsapi->freeFrame(a);
    return out;
  }

  auto* stage = static_cast<Stage*>(data->gpuStage);
  if (!stage) {
    vsapi->setFilterError(FG_NS ": GPU-resident path has no state", frameCtx);
    return nullptr;
  }
  std::string error;
  if (!bindContext(*stage, error)) {
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  Stage* s = stage;
  std::lock_guard<std::mutex> guard(s->lock);
  // Any path that does not hand the provider this pair's cur frame leaves its batch chain on an
  // older frame; the next interpolated pair then has to seed again.
  auto invalidateChain = [&] {
    s->chainValid = false;
    s->chainPairA = -1;
    s->chainPairB = -1;
    s->chainPos = 0;
    s->chainCount = 0;
  };

  const auto t0 = std::chrono::steady_clock::now();
  // Segment stamps for VDLSSG_TIMING: where the wall time of a resident frame goes (imports, the
  // two passes' host waits, the readback). Handy to compare against the CPU path's log line.
  const bool timing = std::getenv("VDLSSG_TIMING") != nullptr;
  std::string seg;
  auto stamp = [&](const char* name, std::chrono::steady_clock::time_point& from) {
    if (!timing) return;
    const auto now = std::chrono::steady_clock::now();
    seg += " ";
    seg += name;
    seg += "=";
    char b[32];
    std::snprintf(b, sizeof(b), "%.2f", std::chrono::duration<double, std::milli>(now - from).count());
    seg += b;
    from = now;
  };
  std::chrono::steady_clock::time_point segAt = t0;
  char pairArgs[96];
  std::snprintf(pairArgs, sizeof(pairArgs), "{\"n\":%d,\"slot\":%d,\"mult\":%d}", n, slot, mult);
  const vtrace::Span pairSpan("dlssg", "pair", pairArgs);

  // Cadence: the group's k source frames share `multi` positions, each held k times. The group is
  // interpolated from its head g to the next distinct frame g+k, so a frame inside the group that is
  // not its head is an interpolated slot even at slot 0.
  const VSFrame* plainA = vsapi->getFrameFilter(srcA, data->node, frameCtx);
  if (!plainA) {
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the source frame");
    return nullptr;
  }
  const fg::CadenceGroup group = fg::resolveCadence(vsapi, plainA, n, mult, srcA, data->numFrames);
  // A cadence stage owns the duplicate decision: any group, even of one frame, skips the built-in
  // measurement (its pair is a group span, not two adjacent frames).
  const bool haveCadence = group.fromProps;
  if (group.pos == 0) {
    VSFrame* out = fg::repeatSourceFrame(vsapi, core, data, plainA, frameCtx);
    vsapi->freeFrame(plainA);
    return out;
  }

  // The tail: no frame after this one, so the source frame is held.
  if (fg::isTailFrame(data, srcA, group)) {
    resetHistoryOnHold(data);
    invalidateChain();
    VSFrame* held = fg::holdSourceFrame(vsapi, core, data, plainA, slot, frameCtx);
    if (!held) {
      vsapi->freeFrame(plainA);
      return nullptr;
    }
    fg::finishOutputFrame(vsapi, data, held, plainA, slot, 1, fg::FB_TAIL, 0);
    vsapi->freeFrame(plainA);
    return held;
  }

  // A cut at the end of the group must not be interpolated across: hold the group head instead.
  bool ok = true;
  const bool cutEnd = fg::cadenceCutEnd(vsapi, data, plainA, srcA, group, frameCtx, ok);
  vsapi->freeFrame(plainA);
  if (!ok) return nullptr;

  PairFrames pair;
  if (!fg::gpu::fetchPairForExport(*s, data, group.pairA, group.pairB, frameCtx, pair))
    return nullptr;
  stamp("fetch", segAt);

  // The colour encoding is a frame property and may change mid-stream.
  const fg::ColorFormat format = fg::applySourceColor(vsapi, pair.a, data->format);

  ImportedFrame prev;
  ImportedFrame cur;
  ImportedFrame prevField;
  ImportedFrame curField;
  const bool haveFields = data->mvNode && pair.mvA && pair.mvB;
  // 导入是借用：每个出口都要归还（见 dlssg_gpu.cpp 的 finishImports）。
  auto releaseImports = [&] {
    finishImports(*s, prev);
    finishImports(*s, cur);
    finishImports(*s, prevField);
    finishImports(*s, curField);
  };
  if (!importFrame(*s, pair.a, prev, error) || !importFrame(*s, pair.b, cur, error)) {
    releaseImports();
    releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  if (haveFields && (!importField(*s, pair.mvA, prevField, error) ||
                     !importField(*s, pair.mvB, curField, error))) {
    releaseImports();
    releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }

  // Cut flags from an outside detector (k7's GPU_SCENE stage) own the cut decision; the device
  // measurement only runs when neither side supplied them. A cadence stage makes the pair a group
  // span, so the built-in duplicate measurement is skipped entirely.
  stamp("import", segAt);
  int64_t probe = 0;
  const bool haveExternal =
      fg::framePropInt(vsapi, pair.a, "_SceneChangeNext", probe) ||
      fg::framePropInt(vsapi, pair.b, "_SceneChangePrev", probe);
  fg::SceneMeasure measure;
  const bool builtinAllowed = !haveCadence;
  const bool needsMeasure =
      builtinAllowed &&
      ((!haveExternal && data->sceneThreshold > 0.0) || data->duplicateThreshold > 0.0);
  if (needsMeasure && !measurePair(*s, prev, cur, format, measure, error)) {
    releaseImports();
    releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }

  // The decision order and thresholds are fg_pair's, with the measurement coming from the device.
  // A cadence stage disables the built-in detectors, but the external cut flags are still read so
  // a run-1 cut on the group's pair is not lost.
  const PairDecision decision =
      decidePairFromMeasure(vsapi, data, pair.a, pair.b, s->width, s->height,
                            needsMeasure ? &measure : nullptr, core, builtinAllowed);

  auto hold = [&](int fallback, const char* what) -> VSFrame* {
    invalidateChain();
    VSFrame* out = nullptr;
    if (!fg::gpu::holdResidentFrame(*s, data, prev, pair.a, out, error)) {
      releaseImports();
      fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
      return nullptr;
    }
    fg::finishOutputFrame(vsapi, data, out, pair.a, slot, 1, fallback, 0);
    if (data->log) FGLOG_I(FG_NS, "resident %s frame %d slot %d", what, n, slot);
    // 归还本帧的导入借用：hold 用读 prev 的 copyFrame 之后就结束了，不归还会把 prev/cur 的
    // 映射钉在 VS 池块上，Imports 借用计数不归零，每帧泄漏一份，内存/显存稳定增长。
    releaseImports();
    stamp("release", segAt);
    if (timing && data->log) FGLOG_I(FG_NS, "timing held n=%d:%s", n, seg.c_str());
    return out;
  };

  // Dolby Vision: the RPU/enhancement layer is not in these planes; interpolating would invent
  // pictures the renderer cannot tone map. The real frame is copied through, as on the CPU path.
  if (format.dolbyVision) {
    resetHistoryOnHold(data);
    VSFrame* out = hold(fg::FB_SUPPRESSED, "dolby-vision");
    releasePair(vsapi, pair);
    return out;
  }

  if (cutEnd || decision.sceneCut || decision.duplicate) {
    if (decision.sceneCut) {
      fg::traceCut("dlssg", n, srcA, slot, decision);
    } else if (decision.duplicate) {
      fg::traceDuplicate("dlssg", n, srcA, slot, decision);
    } else {
      PairDecision cut = decision;
      cut.external = true;  // the group-end cut flag
      fg::traceCut("dlssg", n, srcA, slot, cut);
    }
    resetHistoryOnHold(data);
    VSFrame* out = hold(cutEnd || decision.sceneCut ? fg::FB_SCENE_CUT : fg::FB_NONE, "held");
    releasePair(vsapi, pair);
    return out;
  }

  // The provider's batch model, mirrored from the CPU path's needSeed rule (ngx_generate.cpp):
  // a seed pass (reset, count 1) stores prev as the batch's previous frame; a pair's first
  // evaluation (index 1, reset off) copies cur and pairs the two; later indices of the same pair
  // are single-output continuations of that batch. The old resident sequence seeded every output
  // frame (index clamped to 1 with reset, so each pass restarted a whole batch) and let slots >= 2
  // continue the seed's prev/prev batch instead of the pair's, which made XeMfg run a full batch
  // per generated frame and produced duplicates of prev for those slots.
  const uint32_t count = uint32_t(mult - 1);
  const uint32_t index = uint32_t(haveCadence ? group.pos : slot);
  const int64_t pairA = group.pairA;
  const int64_t pairB = group.pairB;
  const bool samePair = s->chainValid && s->chainCount == count && s->chainPairA == pairA &&
                        s->chainPairB == pairB;
  // Next intermediate index of the pair the provider already holds a batch for.
  const bool continuation = samePair && index >= 2 && index <= count && index == s->chainPos + 1;
  // First index of a new pair whose prev is the last batch's cur (already in the other slot).
  const bool chainedPair = s->chainValid && s->chainCount == count && index == 1 &&
                           s->chainPairB == pairA && s->chainPairB != s->chainPairA;
  const bool needSeed = !(continuation || chainedPair);
  uint64_t cudaValue = 0;
  const bool sendMotion = s->hasMotion && haveFields;
  fg::GenerateResult result;
  uint64_t signal1 = 0;
  // Ring slot 0 carries the asynchronous seed pass, slot 1 the awaited evaluation pass.
  if (needSeed) {
    if (!toColorBuffer(*s, prev, kColor0, format, error) ||
        (sendMotion && !packMotion(*s, prevField, kMotion0, error)) || !signalFence(*s, error)) {
      releaseImports();
      releasePair(vsapi, pair);
      fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
      return nullptr;
    }
    vdlssg::NgxSession::ResidentPass seed;
    seed.reset = true;
    seed.colorSlot = kColor0;
    seed.motionSlot = kMotion0;
    seed.copyColor = true;
    seed.copyMotion = sendMotion;
    seed.multiFrameCount = 1;
    seed.multiFrameIndex = 1;
    seed.cudaValue = s->fenceValue;
    if (!s->session->residentRun(seed, result, signal1, error, 0, true)) {
      releaseImports();
      releasePair(vsapi, pair);
      fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
      return nullptr;
    }
  }
  stamp("toColor", segAt);

  if (!toColorBuffer(*s, cur, kColor1, format, error) ||
      (sendMotion && !packMotion(*s, curField, kMotion1, error)) || !signalFence(*s, error)) {
    releaseImports();
    releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  cudaValue = s->fenceValue;

  uint64_t signal2 = 0;
  vdlssg::NgxSession::ResidentPass pass2;
  pass2.reset = false;
  pass2.colorSlot = kColor1;
  pass2.motionSlot = kMotion1;
  pass2.copyColor = true;
  pass2.copyMotion = sendMotion;
  pass2.multiFrameCount = count;
  pass2.multiFrameIndex = index;
  pass2.cudaValue = cudaValue;
  if (!s->session->residentRun(pass2, result, signal2, error, 1, false)) {
    releaseImports();
    releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  stamp("pass2", segAt);
  s->chainValid = true;
  s->chainPairA = pairA;
  s->chainPairB = pairB;
  s->chainPos = index;
  s->chainCount = count;

  if (result.suppressed) {
    resetHistoryOnHold(data);
    VSFrame* out = hold(fg::FB_SUPPRESSED, "suppressed");
    releasePair(vsapi, pair);
    return out;
  }

  VSFrame* out =
      s->vk->newGPUVideoFrame(&data->vi.format, data->vi.width, data->vi.height, pair.a, core);
  if (!out) {
    releaseImports();
    releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the output frame");
    return nullptr;
  }
  // The queue copied the result into the shared buffer before signalling it; CUDA has to wait for
  // that value before the readback kernel walks the buffer.
  if (!waitFence(*s, signal2, error) || !fromOutputBuffer(*s, out, format, error) ||
      !publishOutput(*s, out, error)) {
    vsapi->freeFrame(out);
    releaseImports();
    releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  stamp("readback", segAt);

  fg::finishOutputFrame(vsapi, data, out, pair.a, slot, 1, fg::FB_NONE, 0);
  if (data->log) {
    const double wall =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    FGLOG_I(FG_NS, "resident frame %d from %d/%d slot %d/%d: %.2f ms (gpu %.2f cp %.2f "
                 "wall %.2f)",
                 n, srcA, srcA + 1, slot, mult - 1, result.evaluateMs, result.gpuMs, result.copyMs,
                 wall);
  }
  releaseImports();
  stamp("release", segAt);
  releasePair(vsapi, pair);
  if (timing && data->log) {
    const double wall =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    char b[128];
    std::snprintf(b, sizeof(b), "%.2f", wall);
    FGLOG_I(FG_NS, "timing gen n=%d: wall=%s%s", n, b, seg.c_str());
  }
  return out;
}

}  // namespace gpu
}  // namespace dlssg
