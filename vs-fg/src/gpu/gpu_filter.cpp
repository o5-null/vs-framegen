// GPU-resident filter scheduling shared by the resident entry points.
#include "gpu/gpu_filter.h"

#include "common/fg_props.h"
#include "common/fg_schedule.h"

#include <cstdio>

namespace fg {
namespace gpu {

void requestResidentFrames(const VSAPI* vsapi, const FilterData* data, VSFrameContext* frameCtx,
                           int srcA, int mult, bool motion) {
  if (mult == 1) {
    vsapi->requestFrameFilter(srcA, data->node, frameCtx);
    return;
  }
  // A cadence group needs the group head and the frame after it; request the plain and the
  // exportable copy of the window, plus the matching motion frames when the clip has them.
  requestCadenceWindow(vsapi, data, frameCtx, srcA, 2, motion);
}

const VSFrame* fetchExportable(StageBase& stage, const VSNode* node, int n,
                               VSFrameContext* frameCtx, const char* what, char* msg,
                               size_t msgSize) {
  const VSAPI* vsapi = stage.vsapi;
  const VSFrame* frame = stage.vk->getExportableFrameFilter(n, const_cast<VSNode*>(node), frameCtx,
                                                            msg, int(msgSize));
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

bool fetchPairForExport(StageBase& stage, const FilterData* data, int prevIdx, int curIdx,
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

bool holdResidentFrame(StageBase& stage, const FilterData* data, const ImportedFrame& src,
                       const VSFrame* propSrc, VSFrame*& out, std::string& error) {
  out = nullptr;
  const VSAPI* vsapi = stage.vsapi;
  out = stage.vk->newGPUVideoFrame(&data->vi.format, data->vi.width, data->vi.height, propSrc,
                                   stage.core);
  if (!out) {
    error = "failed to allocate the held frame";
    return false;
  }
  if (!copyFrame(stage, src, out, error) || !publishOutput(stage, out, error)) {
    vsapi->freeFrame(out);
    out = nullptr;
    return false;
  }
  return true;
}

}  // namespace gpu
}  // namespace fg
