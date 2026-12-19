// The frame half of vdlssg's GPU-resident path.
//
// It runs the same sequence as fg_filter.cpp - request the pair, decide cut/duplicate, hold or
// interpolate - but the pair never reaches the host: the planes are imported where the core already
// has them, the conversion kernels write straight into the session's shared buffers, and the
// session copies those into its own textures. The generated picture comes back the same way and is
// published on the Vulkan timeline of the output frame.
//
// What differs from the CPU path is therefore only where the pixels sit, not what is decided. The
// pair that is handed to the foreign side comes from getExportableFrameFilter, which is what allows
// its planes to be exported; the frames of the held slots are not exported and share their planes
// with the returned frame.

#include "common/profiles.h"

#include "engines/ngx/dlssg_gpu.h"

#include "engines/ngx/dlssg_gpu_stage.h"

#include "common/fg_filter.h"
#include "common/fg_pair.h"
#include "common/fg_props.h"
#include "common/vtrace.h"
#include "common/fg_log.h"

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

namespace {

// The source frame itself, with a property map of its own: nothing is exported, so the returned
// frame shares the source planes instead of copying them. (fg::makeSourceFrame reads the planes on
// the host, which these planes do not have.)
VSFrame* repeatSource(const VSAPI* vsapi, VSCore* core, FilterData* data, const VSFrame* a,
                      VSFrameContext* frameCtx) {
  const VSFrame* planes[3] = {a, a, a};
  const int indices[3] = {0, 1, 2};
  VSFrame* out = vsapi->newVideoFrame2(vsapi->getVideoFrameFormat(a), vsapi->getFrameWidth(a, 0),
                                       vsapi->getFrameHeight(a, 0), planes, indices, a, core);
  if (!out) {
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the source frame");
    return nullptr;
  }
  fg::Timeline timeline = data->timeline;
  timeline.slot = 0;
  fg::applyTimelineProps(vsapi, out, a, timeline);
  fg::markFrame(out, vsapi, 0, fg::FB_NONE, 0, 0);
  return out;
}

// The last slot of the clip: no frame follows to interpolate against, so the source frame is held.
// Its planes are shared, which is legal because this frame was never handed to the foreign side.
VSFrame* holdSource(const VSAPI* vsapi, VSCore* core, FilterData* data, const VSFrame* a, int slot,
                    VSFrameContext* frameCtx) {
  const VSFrame* planes[3] = {a, a, a};
  const int indices[3] = {0, 1, 2};
  VSFrame* out = vsapi->newVideoFrame2(vsapi->getVideoFrameFormat(a), vsapi->getFrameWidth(a, 0),
                                       vsapi->getFrameHeight(a, 0), planes, indices, a, core);
  if (!out) {
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the held frame");
    return nullptr;
  }
  fg::Timeline timeline = data->timeline;
  timeline.slot = slot;
  fg::applyTimelineProps(vsapi, out, a, timeline);
  return out;
}

// Fetches one frame with export permission. A frame that is not GPU-resident cannot be handed out
// this way, and the CPU planes of a host frame cannot be imported either, so the resident path needs
// every frame it reads to live on the GPU; the message says which clip that was.
const VSFrame* fetchExportable(Stage& stage, const VSNode* node, int n, VSFrameContext* frameCtx,
                               const char* what, char* msg, size_t msgSize) {
  const VSAPI* vsapi = stage.vsapi;
  const VSFrame* frame = stage.vk->getExportableFrameFilter(n, const_cast<VSNode*>(node), frameCtx,
                                                            msg, msgSize);
  if (frame) return frame;
  const VSFrame* plain = vsapi->getFrameFilter(n, const_cast<VSNode*>(node), frameCtx);
  if (plain) {
    const bool onGpu = vsapi->getFrameResidency(plain) == nrGPU;
    vsapi->freeFrame(plain);
    if (!onGpu) {
      msg[0] = 0;
      std::snprintf(msg, msgSize,
                    FG_NS ": the GPU-resident path needs the %s clip on the GPU as well; this frame "
                           "is host memory, whose planes cannot be imported",
                    what);
      return nullptr;
    }
  }
  if (!msg[0])
    std::snprintf(msg, msgSize, FG_NS ": getExportableFrameFilter(%s) failed", what);
  return nullptr;
}

// Fetches the frames one generated slot needs with export permission: the pair, and the motion
// fields when the clip has a motion node. Everything fetched here is imported by the kernels, so it
// all has to be exportable; on failure the pair is already released and the error is set.
bool fetchPairForExport(Stage& stage, const FilterData* data, int prevIdx, int curIdx,
                        VSFrameContext* frameCtx, PairFrames& pair) {
  const VSAPI* vsapi = stage.vsapi;
  char msg[512] = {};
  pair.a = fetchExportable(stage, data->node, prevIdx, frameCtx, "source", msg, sizeof msg);
  if (!pair.a) {
    fgFrameError(vsapi, frameCtx, msg);
    return false;
  }
  pair.b = fetchExportable(stage, data->node, curIdx, frameCtx, "source", msg, sizeof msg);
  if (!pair.b) {
    releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, msg);
    return false;
  }
  if (data->mvNode) {
    // The field belongs to the frame it describes; both passes need the one of their own frame.
    pair.mvA = fetchExportable(stage, data->mvNode, prevIdx, frameCtx, "motion", msg, sizeof msg);
    if (!pair.mvA) {
      releasePair(vsapi, pair);
      fgFrameError(vsapi, frameCtx, msg);
      return false;
    }
    pair.mvB = fetchExportable(stage, data->mvNode, curIdx, frameCtx, "motion", msg, sizeof msg);
    if (!pair.mvB) {
      releasePair(vsapi, pair);
      fgFrameError(vsapi, frameCtx, msg);
      return false;
    }
  }
  return true;
}

}  // namespace

const VSFrame* VS_CC getFrame(int n, int activationReason, void* instanceData, void** frameData,
                              VSFrameContext* frameCtx, VSCore* core, const VSAPI* vsapi) {
  (void)frameData;
  auto* data = static_cast<FilterData*>(instanceData);
  const int mult = data->multi;
  const int srcA = n / mult;
  const int slot = n % mult;

  const int last = data->numFrames > 0 ? data->numFrames - 1 : -1;
  constexpr int kSpan = 2;

  if (activationReason == arInitial) {
    if (mult == 1) {
      vsapi->requestFrameFilter(srcA, data->node, frameCtx);
      return nullptr;
    }
    // A cadence group needs the group head and the frame after it; request the plain and the
    // exportable copy of the window, plus the matching motion frames when the clip has them.
    for (int i = srcA - kSpan; i <= srcA + kSpan + 1; ++i) {
      if (i < 0) continue;
      if (last >= 0 && i > last) continue;
      vsapi->requestFrameFilter(i, data->node, frameCtx);  // plain: properties / group head
      vsapi->requestFrameFilter(i, data->node, frameCtx);  // exportable: engine pair
      if (data->mvNode) vsapi->requestFrameFilter(i, data->mvNode, frameCtx);
    }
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
    VSFrame* out = repeatSource(vsapi, core, data, a, frameCtx);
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
  int64_t groupStart = srcA;
  int64_t run = 1;
  const bool haveCadence = fg::framePropInt(vsapi, plainA, "_CadenceStart", groupStart) &&
                           fg::framePropInt(vsapi, plainA, "_CadenceRun", run);
  if (haveCadence) {
    if (groupStart < 0 || groupStart > srcA) groupStart = srcA;
    if (run < 1) run = 1;
    if (run > kSpan + 1) run = kSpan + 1;
    if (last >= 0 && groupStart + run > last) run = 1;
    if (run > 1 && groupStart + run > srcA + kSpan + 1) run = 1;
  } else {
    groupStart = srcA;
    run = 1;
  }
  const int64_t j = int64_t(n) - groupStart * mult;
  const int pos = int(j / run);
  if (pos == 0) {
    VSFrame* out = repeatSource(vsapi, core, data, plainA, frameCtx);
    vsapi->freeFrame(plainA);
    return out;
  }

  // The tail: no frame after this one, so the source frame is held.
  if (run <= 1 && !(data->numFrames < 0 || srcA + 1 < data->numFrames)) {
    resetHistoryOnHold(data);
    VSFrame* held = holdSource(vsapi, core, data, plainA, slot, frameCtx);
    vsapi->freeFrame(plainA);
    if (!held) return nullptr;
    fg::markFrame(held, vsapi, 1, fg::FB_TAIL, 0, slot);
    return held;
  }

  // A cut at the end of the group must not be interpolated across: hold the group head instead.
  bool cutEnd = false;
  if (run > 1) {
    const VSFrame* endFrame = plainA;
    bool ownEnd = false;
    if (groupStart + run - 1 != srcA) {
      endFrame = vsapi->getFrameFilter(int(groupStart + run - 1), data->node, frameCtx);
      ownEnd = true;
    }
    if (!endFrame) {
      vsapi->freeFrame(plainA);
      fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the group end frame");
      return nullptr;
    }
    int64_t cut = 0;
    cutEnd = fg::framePropInt(vsapi, endFrame, "_SceneChangeNext", cut) && cut != 0;
    if (ownEnd) vsapi->freeFrame(endFrame);
  }
  vsapi->freeFrame(plainA);

  const int pairA = int(run > 1 ? groupStart : srcA);
  const int pairB = int(run > 1 ? groupStart + run : srcA + 1);
  PairFrames pair;
  if (!fetchPairForExport(*s, data, pairA, pairB, frameCtx, pair)) return nullptr;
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
  const bool needsMeasure =
      !haveCadence && !haveExternal && (data->sceneThreshold > 0.0 || data->duplicateThreshold > 0.0);
  if (needsMeasure && !measurePair(*s, prev, cur, format, measure, error)) {
    releaseImports();
    releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }

  // The decision order and thresholds are fg_pair's, with the measurement coming from the device.
  const PairDecision decision =
      haveCadence ? PairDecision{}
                  : decidePairFromMeasure(vsapi, data, pair.a, pair.b, s->width, s->height,
                                          needsMeasure ? &measure : nullptr, core);

  auto hold = [&](int fallback, const char* what) -> VSFrame* {
    VSFrame* out = s->vk->newGPUVideoFrame(&data->vi.format, data->vi.width, data->vi.height,
                                           pair.a, core);
    if (!out) {
      releaseImports();
      fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the held frame");
      return nullptr;
    }
    if (!copyFrame(*s, prev, out, error) || !publishOutput(*s, out, error)) {
      vsapi->freeFrame(out);
      releaseImports();
      fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
      return nullptr;
    }
    fg::Timeline timeline = data->timeline;
    timeline.slot = slot;
    fg::applyTimelineProps(vsapi, out, pair.a, timeline);
    fg::markFrame(out, vsapi, 1, fallback, 0, slot);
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
    if (vtrace::enabled()) {
      char args[176];
      std::snprintf(args, sizeof(args),
                    "{\"n\":%d,\"src\":%d,\"slot\":%d,\"by\":\"%s\",\"hog\":%.4f,\"block_max\":%.5f}",
                    n, srcA, slot, decision.sceneCut ? (decision.external ? "ext" : "builtin") : "dup",
                    decision.measure.hog, decision.measure.blockMax);
      vtrace::instant("dlssg", decision.sceneCut ? "cut" : "duplicate", args);
    }
    resetHistoryOnHold(data);
    VSFrame* out = hold(cutEnd || decision.sceneCut ? fg::FB_SCENE_CUT : fg::FB_NONE, "held");
    releasePair(vsapi, pair);
    return out;
  }

  // Pass 1 seeds the history with prev, pass 2 interpolates cur against it. The two colour slots
  // exist so the buffer the queue reads in pass 1 is not the one written for pass 2.
  uint64_t cudaValue = 0;
  const bool sendMotion = s->hasMotion && haveFields;
  if (!toColorBuffer(*s, prev, kColor0, format, error) ||
      (sendMotion && !packMotion(*s, prevField, kMotion0, error)) || !signalFence(*s, error)) {
    releaseImports();
    releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  cudaValue = s->fenceValue;

  fg::GenerateResult result;
  uint64_t signal1 = 0;
  vdlssg::NgxSession::ResidentPass pass1;
  pass1.reset = true;
  pass1.colorSlot = kColor0;
  pass1.motionSlot = kMotion0;
  pass1.copyColor = true;
  pass1.copyMotion = sendMotion;
  pass1.multiFrameCount = uint32_t(mult - 1);
  pass1.multiFrameIndex = 0;
  // Slot 0 records pass 1, slot 1 pass 2. Pass 1 is submitted without waiting: the queue works
  // through it while the host prepares the current frame's shared buffers and records pass 2, so
  // only pass 2's wait remains on the host. Both slots are reused on the next pair, when
  // beginSlot() waits for the previous submission on that slot (completed long ago by then).
  pass1.cudaValue = cudaValue;
  if (!s->session->residentRun(pass1, result, signal1, error, 0, true)) {
    releaseImports();
    releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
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
  pass2.multiFrameCount = uint32_t(mult - 1);
  pass2.multiFrameIndex = uint32_t(haveCadence ? pos : slot);
  pass2.cudaValue = cudaValue;
  if (!s->session->residentRun(pass2, result, signal2, error, 1, false)) {
    releaseImports();
    releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  stamp("pass2", segAt);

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

  fg::Timeline timeline = data->timeline;
  timeline.slot = slot;
  fg::applyTimelineProps(vsapi, out, pair.a, timeline);
  fg::markFrame(out, vsapi, 1, fg::FB_NONE, 0, slot);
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
