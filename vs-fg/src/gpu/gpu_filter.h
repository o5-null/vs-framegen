// GPU-resident filter scheduling shared by the GPU-resident entry points (dlssg, vfg).
//
// The engine filter files keep only their engine-specific steps (imports of extra fields, kernels,
// fences); everything about *which* frames to request and export, and how a held output frame is
// built and published, is the same for every engine and lives here.
#pragma once

#include "common/fg_filter.h"
#include "common/fg_pair.h"
#include "gpu/gpu_stage.h"

namespace fg {
namespace gpu {

// Requests the source window the resident path reads: the current frame when there is no
// interpolation, otherwise the cadence window (two copies of each source frame, plus the motion
// clip when the filter uses one).
void requestResidentFrames(const VSAPI* vsapi, const FilterData* data, VSFrameContext* frameCtx,
                           int srcA, int mult, bool motion);

// Fetches a source frame with export permission. A frame that is not GPU-resident cannot be handed
// out this way, and the CPU planes of a host frame cannot be imported either, so the resident path
// needs every frame it reads to live on the GPU; the message says which clip that was.
const VSFrame* fetchExportable(StageBase& stage, const VSNode* node, int n, VSFrameContext* frameCtx,
                               const char* what, char* msg, size_t msgSize);

// Fetches the frames one generated slot needs with export permission: the pair, and the motion
// fields when the clip has a motion node. Everything fetched here is imported by the kernels, so it
// all has to be exportable; on failure the pair is already released and the filter error is set.
bool fetchPairForExport(StageBase& stage, const FilterData* data, int prevIdx, int curIdx,
                        VSFrameContext* frameCtx, PairFrames& pair);

// Builds and publishes a held output frame: a new GPU frame copying the imported source planes,
// signalled on the stage timeline. On failure `out` is null and `error` says why.
bool holdResidentFrame(StageBase& stage, const FilterData* data, const ImportedFrame& src,
                       const VSFrame* propSrc, VSFrame*& out, std::string& error);

}  // namespace gpu
}  // namespace fg
