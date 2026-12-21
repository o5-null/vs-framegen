// The frame half of the GPU-resident LSFG path: what a pair needs, and what the frame comes back
// as. Mirrors vfg_gpu_filter.cpp step for step (cadence groups, held slots, the built-in scene
// measurement, finishOutputFrame markers); the device work is CUDA converts + the session's
// Vulkan passes, host-synchronised for now.

#include "engines/lsfg/lsfg_gpu_stage.h"

#include "common/fg_filter.h"
#include "common/fg_log.h"
#include "common/fg_pair.h"
#include "common/fg_props.h"
#include "common/fg_scene.h"
#include "common/fg_schedule.h"
#include "gpu/gpu_filter.h"
#include "gpu/gpu_filter_helpers.h"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace lsfg {
namespace gpu {

namespace {

using fg::ColorFormat;
using fg::FB_DUPLICATE;
using fg::FB_NONE;
using fg::FB_SCENE_CUT;
using fg::FB_SUPPRESSED;
using fg::FB_TAIL;
using fg::PairDecision;

}  // namespace

const VSFrame* VS_CC getFrame(int n, int activationReason, void* instanceData, void** frameData,
                              VSFrameContext* frameCtx, VSCore* core, const VSAPI* vsapi) {
  (void)frameData;
  auto* data = static_cast<FilterData*>(instanceData);
  auto* stage = static_cast<Stage*>(data->gpuStage);
  const int mult = data->multi;
  const int srcA = n / mult;
  const int slot = n % mult;

  if (activationReason == arInitial) {
    fg::gpu::requestResidentFrames(vsapi, data, frameCtx, srcA, mult, false);
    return nullptr;
  }
  if (activationReason != arAllFramesReady) return nullptr;
  if (!stage) {
    vsapi->setFilterError(FG_NS ": GPU-resident path has no state", frameCtx);
    return nullptr;
  }

  std::lock_guard<std::mutex> guard(stage->lock);
  std::string error;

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

  if (!bindContext(*stage, error)) {
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }

  // Cadence: read the repeat group this frame belongs to. Absent properties mean "no cadence
  // stage" and every frame is its own group.
  const VSFrame* plainA = vsapi->getFrameFilter(srcA, data->node, frameCtx);
  if (!plainA) {
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the source frame");
    return nullptr;
  }
  const fg::CadenceGroup group = fg::resolveCadence(vsapi, plainA, n, mult, srcA, data->numFrames);
  const bool haveCadence = group.fromProps;
  if (group.pos == 0) {
    // The group head, repeated for the first k output frames.
    VSFrame* out = fg::repeatSourceFrame(vsapi, core, data, plainA, frameCtx);
    vsapi->freeFrame(plainA);
    return out;
  }

  // The tail: there is no frame after this one to interpolate against, so the source frame is held.
  if (fg::isTailFrame(data, srcA, group)) {
    VSFrame* out = fg::holdSourceFrame(vsapi, core, data, plainA, slot, frameCtx);
    if (!out) {
      vsapi->freeFrame(plainA);
      return nullptr;
    }
    fg::finishOutputFrame(vsapi, data, out, plainA, slot, 1, FB_TAIL, 0);
    vsapi->freeFrame(plainA);
    return out;
  }

  // A cut at the end of the group must not be interpolated across: hold the group head instead.
  bool ok = true;
  const bool cutEnd = fg::cadenceCutEnd(vsapi, data, plainA, srcA, group, frameCtx, ok);
  vsapi->freeFrame(plainA);
  if (!ok) return nullptr;

  const int pairA = group.pairA;
  const int pairB = group.pairB;
  fg::PairFrames pair;
  if (!fg::gpu::fetchPairForExport(*stage, data, pairA, pairB, frameCtx, pair)) return nullptr;
  const VSFrame* a = pair.a;
  const VSFrame* b = pair.b;

  const ColorFormat format = fg::applySourceColor(vsapi, a, data->format);

  ImportedFrame ia, ib;
  auto releaseImports = [&] {
    finishImports(*stage, ia);
    finishImports(*stage, ib);
  };
  if (!importFrame(*stage, a, ia, error) || !importFrame(*stage, b, ib, error)) {
    releaseImports();
    fg::releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }

  PairDecision decision;
  const bool holdOnly = format.dolbyVision || cutEnd;
  // On the GPU path the built-in cut/duplicate measurement runs on the device (the host cannot read
  // GPU frame planes); the same shared GPU measurement vdlssg/vvfg use.
  if (!fg::gpu::decideResidentPair(*stage, stage->kernels.sceneMeasure, data, ia, ib, a, b, format,
                                   holdOnly, haveCadence, core, decision, error)) {
    releaseImports();
    fg::releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  if (cutEnd) decision.sceneCut = true;

  if (holdOnly || decision.sceneCut || decision.duplicate) {
    if (decision.sceneCut) {
      fg::traceCut("vlsfg", n, srcA, slot, decision);
    } else if (decision.duplicate) {
      fg::traceDuplicate("vlsfg", n, srcA, slot, decision);
    }
    VSFrame* out = nullptr;
    if (!fg::gpu::holdResidentFrame(*stage, data, ia, a, out, error)) {
      releaseImports();
      fg::releasePair(vsapi, pair);
      fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
      return nullptr;
    }
    finishFrame(*stage, a, ia, stage->value);
    finishFrame(*stage, b, ib, stage->value);
    fg::finishOutputFrame(vsapi, data, out, a, slot, 1,
                          holdOnly ? FB_SUPPRESSED
                                   : (decision.sceneCut ? FB_SCENE_CUT : FB_DUPLICATE),
                          decision.sceneCut ? 1 : 0);
    releaseImports();
    fg::releasePair(vsapi, pair);
    return out;
  }

  VSFrame* out = stage->vk->newGPUVideoFrame(&data->vi.format, data->vi.width, data->vi.height, a,
                                             core);
  if (!out) {
    releaseImports();
    fg::releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the output frame");
    return nullptr;
  }

  // Cadence: a group's k source frames share one timeline of `mult` positions; every output frame
  // of the group asks for position group.pos between pairA and pairB. Without cadence run=1 and
  // pos is the output slot, so the same formula covers both. The source conversions are cached
  // per frame number, and the generated frame is cached per (pair, position).
  const uint32_t dstCount = uint32_t(mult - 1);
  const uint32_t dstPos = uint32_t(group.pos);
  // slot 0 is the pair's earlier frame (prev, offset frameBytes), slot 1 the later one (cur,
  // offset 0).
  bool prepared =
      fg::gpu::convertSourceCached(*stage, ia, 0, pairA, format, stage->uploadPrevPtr, error) &&
      fg::gpu::convertSourceCached(*stage, ib, 1, pairB, format, stage->uploadPtr, error);
  fg::GenerateResult result;
  if (prepared) {
    const bool cached = stage->resultPair == pairA && stage->resultPairB == pairB &&
                        stage->resultPos == dstPos && stage->resultCount == dstCount &&
                        stage->resultStream == data->streamId &&
                        stage->resultFormat.matches(format);
    if (!cached) {
      // Host sync at the API boundary: the CUDA conversion must finish before the Vulkan pipeline
      // reads the upload buffer. generateDevice also waits for the main pass on its single exported
      // readback slot (see LsfgSession::generateDevice) before fromDstSlot reads it.
      prepared = sync(*stage, error) &&
                 data->session->generateDevice(data->streamId, pairA, pairB, dstCount, dstPos,
                                               format, result, error);
      if (prepared) {
        stage->resultPair = pairA;
        stage->resultPairB = pairB;
        stage->resultPos = dstPos;
        stage->resultCount = dstCount;
        stage->resultStream = data->streamId;
        stage->resultFormat = format;
      }
    }
  }
  if (prepared && (!bindContext(*stage, error) || !fromDstSlot(*stage, out, format, error) ||
                   !publishOutput(*stage, out, error)))
    prepared = false;
  if (!prepared) {
    stage->resultPair = -1;
    releaseImports();
    vsapi->freeFrame(out);
    fg::releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  finishFrame(*stage, a, ia, stage->value);
  finishFrame(*stage, b, ib, stage->value);
  fg::finishOutputFrame(vsapi, data, out, a, slot, 1, FB_NONE, 0);
  releaseImports();

  if (data->log || std::getenv("VFG_TIMING")) {
    FGLOG_I("vlsfg", "frame %d src %d/%d slot %d group %d/%d gpu-resident pend %d wait %d", n,
            srcA, srcA + 1, slot, int(group.start), int(group.run), stage->pendingCount,
            stage->pendingWaits);
  }
  fg::releasePair(vsapi, pair);
  return out;
}

}  // namespace gpu
}  // namespace lsfg
