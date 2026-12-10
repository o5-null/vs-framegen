// The frame half of the GPU-resident vvfg path: what a pair needs, and what the frame comes back as.
//
// This mirrors fg_filter.cpp's CPU pipeline step for step -- the same scene flags, the same
// thresholds, the same held slots -- but every picture stays on the device: slot 0 shares the source
// planes, a held slot is one GPU copy (its source frame was handed to the foreign side, so its planes
// cannot be shared), and an interpolated slot goes yuv -> packed RGBA -> the VFG session -> yuv.

#include "vfg_gpu_stage.h"

#include "fg_filter.h"
#include "fg_props.h"
#include "fg_scene.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace vfg {
namespace gpu {

namespace {

using fg::ColorFormat;
using fg::FB_DUPLICATE;
using fg::FB_NONE;
using fg::FB_SCENE_CUT;
using fg::FB_SUPPRESSED;
using fg::FB_TAIL;
using fg::SceneMeasure;

struct Decision {
  bool sceneCut = false;
  bool duplicate = false;
  bool external = false;
  bool duplicateAll = false;
  SceneMeasure measure;
};

// The duplicate/cut decision, decided from the GPU measurement instead of fg::measureScene. The
// order of the checks and the meaning of every value match decidePair() in fg_filter.cpp; only the
// measurement's origin differs. The imports are the caller's: a failed measurement fails the frame
// rather than quietly holding it, because it means the device path itself is broken.
bool decide(Stage& stage, FilterData* data, const VSFrame* a, const VSFrame* b,
            const ImportedFrame& ia, const ImportedFrame& ib, const ColorFormat& format,
            Decision& decision, std::string& error) {
  const VSAPI* vsapi = stage.vsapi;
  int64_t cutNext = 0, cutPrev = 0;
  const bool haveCutNext = fg::framePropInt(vsapi, a, "_SceneChangeNext", cutNext);
  const bool haveCutPrev = fg::framePropInt(vsapi, b, "_SceneChangePrev", cutPrev);
  if (haveCutNext || haveCutPrev) data->sceneMode.store(1);
  decision.external = data->sceneMode.load() == 1;

  // Duplicate flags from an outside detector; when present they own the duplicate decision and the
  // block-max measurement is skipped (k7's GPU-resident Scene stage writes them next to the cut
  // flags).
  int64_t dupNext = 0, dupPrev = 0;
  const bool haveDupNext = fg::framePropInt(vsapi, a, "_DuplicateNext", dupNext);
  const bool haveDupPrev = fg::framePropInt(vsapi, b, "_DuplicatePrev", dupPrev);
  const bool externalDuplicate = haveDupNext || haveDupPrev;

  const bool runBuiltin = !decision.external && data->sceneThreshold > 0.0;
  const bool checkDuplicate = data->duplicateThreshold > 0.0 && !externalDuplicate;
  decision.duplicateAll = checkDuplicate && data->duplicateThreshold >= 1.0;
  const bool measure = runBuiltin || (checkDuplicate && !decision.duplicateAll);
  if (measure && !measurePair(stage, ia, ib, format, decision.measure, error)) return false;

  if (decision.external) {
    decision.sceneCut = (haveCutNext && cutNext != 0) || (haveCutPrev && cutPrev != 0);
  } else if (runBuiltin) {
    if (data->sceneMode.exchange(2) == 0) {
      vsapi->logMessage(mtWarning,
                        FG_NS ": source frames carry no _SceneChangePrev/_SceneChangeNext; "
                               "falling back to the built-in scene detector (scene_threshold)",
                        stage.core);
    }
    decision.sceneCut = decision.measure.hog >= data->sceneThreshold;
  }
  decision.duplicate = externalDuplicate
                           ? ((haveDupNext && dupNext != 0) || (haveDupPrev && dupPrev != 0))
                           : (decision.duplicateAll ||
                              (checkDuplicate &&
                               decision.measure.blockMax < data->duplicateThreshold));
  return true;
}

// The GPU twin of makeSourceFrame: same picture at the node's size, properties of its own. Sharing
// the source planes costs nothing and is legal because this frame was taken with getFrameFilter, not
// handed to the foreign side.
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
  fg::markFrame(out, vsapi, 0, FB_NONE, 0, 0);
  return out;
}

// The GPU twin of makeHold for the last slot of the clip, where no frame follows to interpolate
// against. This source frame was taken with getFrameFilter and never handed to the foreign side, so
// its planes can be shared into the returned frame instead of copied; that is what newVideoFrame2
// does with several planes pointing at one frame. (fg::copyFrameWithProps cannot be used here: it
// reads the planes on the host, and these planes have no host mapping.)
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

// Finishes a returned GPU frame: timeline properties, the slot markers, and the producer pair the
// core waits for before reading it.
void finishOutput(Stage& stage, FilterData* data, VSFrame* out, const VSFrame* a, int slot,
                  int generated, int fallback, int sceneCut) {
  fg::Timeline timeline = data->timeline;
  timeline.slot = slot;
  fg::applyTimelineProps(stage.vsapi, out, a, timeline);
  fg::markFrame(out, stage.vsapi, generated, fallback, sceneCut, slot);
}

}  // namespace

const VSFrame* VS_CC getFrame(int n, int activationReason, void* instanceData, void** frameData,
                              VSFrameContext* frameCtx, VSCore* core, const VSAPI* vsapi) {
  auto* data = static_cast<FilterData*>(instanceData);
  auto* stage = static_cast<Stage*>(data->gpuStage);
  const int mult = data->multi;
  const int srcA = n / mult;
  const int slot = n % mult;

  if (activationReason == arInitial) {
    vsapi->requestFrameFilter(srcA, data->node, frameCtx);
    if (slot != 0 && (data->numFrames < 0 || srcA + 1 < data->numFrames))
      vsapi->requestFrameFilter(srcA + 1, data->node, frameCtx);
    return nullptr;
  }
  if (activationReason != arAllFramesReady) return nullptr;
  if (!stage) {
    vsapi->setFilterError(FG_NS ": GPU-resident path has no state", frameCtx);
    return nullptr;
  }

  const auto t0 = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> guard(stage->lock);
  std::string error;

  // Slot 0 is the source frame itself with a new property map. Nothing is taken from the foreign
  // side, so the output shares the source planes.
  if (slot == 0 || mult == 1) {
    const VSFrame* a = vsapi->getFrameFilter(srcA, data->node, frameCtx);
    if (!a) {
      fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the source frame");
      return nullptr;
    }
    VSFrame* out = repeatSource(vsapi, core, data, a, frameCtx);
    vsapi->freeFrame(a);
    return out;
  }

  if (!bindContext(*stage, error)) {
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }

  // The tail: there is no frame after this one to interpolate against, so the source frame is held.
  if (!(data->numFrames < 0 || srcA + 1 < data->numFrames)) {
    const VSFrame* a = vsapi->getFrameFilter(srcA, data->node, frameCtx);
    if (!a) {
      fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the source frame");
      return nullptr;
    }
    VSFrame* out = holdSource(vsapi, core, data, a, slot, frameCtx);
    vsapi->freeFrame(a);
    if (!out) return nullptr;
    fg::markFrame(out, vsapi, 1, FB_TAIL, 0, slot);
    return out;
  }

  char msg[512] = {};
  const VSFrame* a = stage->vk->getExportableFrameFilter(srcA, data->node, frameCtx, msg, sizeof msg);
  if (!a) {
    fgFrameError(vsapi, frameCtx, msg[0] ? msg : FG_NS ": getExportableFrameFilter(a) failed");
    return nullptr;
  }
  const VSFrame* b =
      stage->vk->getExportableFrameFilter(srcA + 1, data->node, frameCtx, msg, sizeof msg);
  if (!b) {
    vsapi->freeFrame(a);
    fgFrameError(vsapi, frameCtx, msg[0] ? msg : FG_NS ": getExportableFrameFilter(b) failed");
    return nullptr;
  }

  // The colour encoding is a frame property and may change mid-stream.
  const ColorFormat format = fg::applySourceColor(vsapi, a, data->format);

  // Both frames are imported once: the measurement reads the luma plane, the conversion reads all
  // three, and the held path copies them. One import covers every use.
  ImportedFrame ia, ib;
  if (!importFrame(*stage, a, ia, error) || !importFrame(*stage, b, ib, error)) {
    vsapi->freeFrame(a);
    vsapi->freeFrame(b);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }

  // Dolby Vision: the RPU/enhancement layer is not in these planes; interpolating would invent
  // pictures the renderer cannot tone map. Hold the real frame, exactly like the CPU path.
  Decision decision;
  const bool holdOnly = format.dolbyVision;
  if (!holdOnly && !decide(*stage, data, a, b, ia, ib, format, decision, error)) {
    vsapi->freeFrame(a);
    vsapi->freeFrame(b);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }

  VSFrame* out = stage->vk->newGPUVideoFrame(&data->vi.format, data->vi.width, data->vi.height, a,
                                             core);
  if (!out) {
    vsapi->freeFrame(a);
    vsapi->freeFrame(b);
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the output frame");
    return nullptr;
  }

  if (holdOnly || decision.sceneCut || decision.duplicate) {
    if (!copyFrame(*stage, ia, out, error) || !publishOutput(*stage, out, error)) {
      vsapi->freeFrame(out);
      vsapi->freeFrame(a);
      vsapi->freeFrame(b);
      fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
      return nullptr;
    }
    // The held copy is a repeat of a; it is still a picture this filter produced, so the slot markers
    // name why.
    finishFrame(*stage, a, ia, stage->value);
    finishFrame(*stage, b, ib, stage->value);
    finishOutput(*stage, data, out, a, slot, 1,
                 holdOnly ? FB_SUPPRESSED
                          : (decision.sceneCut ? FB_SCENE_CUT : FB_DUPLICATE),
                 decision.sceneCut ? 1 : 0);
    vsapi->freeFrame(a);
    vsapi->freeFrame(b);
    return out;
  }

  // The real interpolation: two source frames into the session's source surfaces, one evaluation,
  // one result out of its first output surface.
  bool prepared = toSourceSlot(*stage, ia, 0, format, error) &&
                  toSourceSlot(*stage, ib, 1, format, error) && sync(*stage, error);
  if (prepared && !data->session->generateDevice(1, error)) prepared = false;
  if (prepared && (!bindContext(*stage, error) || !fromDstSlot(*stage, out, 0, format, error) ||
                   !publishOutput(*stage, out, error)))
    prepared = false;
  if (!prepared) {
    vsapi->freeFrame(out);
    vsapi->freeFrame(a);
    vsapi->freeFrame(b);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  finishFrame(*stage, a, ia, stage->value);
  finishFrame(*stage, b, ib, stage->value);
  finishOutput(*stage, data, out, a, slot, 1, FB_NONE, 0);

  if (data->log || std::getenv("VFG_TIMING")) {
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::fprintf(stderr, "[vvfg] frame %d src %d/%d slot %d gpu-resident %.2f ms\n", n, srcA,
                 srcA + 1, slot, ms);
  }
  vsapi->freeFrame(a);
  vsapi->freeFrame(b);
  return out;
}

}  // namespace gpu
}  // namespace vfg
